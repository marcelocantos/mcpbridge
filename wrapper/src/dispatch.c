/* Copyright 2026 Marcelo Cantos
 * SPDX-License-Identifier: Apache-2.0 */

#include "dispatch.h"

#include <stdio.h>

#include "fsm.h"
#include "log.h"
#include "mcp.h"
#include "util.h"

#include "cJSON.h"

#include <stdlib.h>
#include <string.h>

/* A queued upstream message, retained as raw bytes (plus a trailing
 * newline when we emit it). Kept simple: singly-linked FIFO. */
struct queued_msg {
    struct queued_msg *next;
    char              *bytes;  /* owned; raw message body, no newline */
    size_t             len;
    int                reinit_spent; /* 1 once a re-initialise was run for
                                        this message (see below) */
};

/* Session recovery: the whole rule.
 *
 * An HTTP backend can refuse a request because it no longer knows the
 * session (DISPATCH_SEND_STALE). The transport has then dropped the
 * session id, and only a fresh initialize gets a new one.
 *
 *   1. Each message from the agent buys at most one re-initialise.
 *      reinit_for() is the only place a session re-initialise is asked
 *      for. It runs only for a message whose reinit_spent is 0, and
 *      marks the message spent as it queues it. Nothing ever clears the
 *      mark. So the number of re-initialises is at most the number of
 *      messages the agent sent, whatever the backend answers.
 *
 *   2. A message is sent at most twice: once fresh and, if that send
 *      was refused as stale and the method is safe to replay, once more
 *      after its re-initialise. A spent message that is refused again
 *      is answered with an error and nothing more is done for it.
 *
 *   3. While there is no session (session_lost), nothing is sent
 *      without one. The next message from the agent spends its
 *      re-initialise first, then is sent once. (A message used to be
 *      sent with no session id; a backend that answers that with a
 *      plain 4xx was never re-initialised again, and every later
 *      request failed until the agent restarted the wrapper.)
 *
 *   4. A re-initialise started here announces nothing by itself. The
 *      agent is told its lists may have changed (list_changed) only
 *      when a method the backend refused as stale is later accepted:
 *      that is the evidence the backend really did lose the session,
 *      and not that it refuses that request whatever the session. A
 *      refusal that survives a re-initialise withdraws the claim. So
 *      the wrapper announces at most once per such change of mind by
 *      the backend, and never for a backend that answers a request the
 *      same way every time. This is what stops a loop through the
 *      agent: a client answers each list_changed with list requests,
 *      and against a backend that always refuses one of those, an
 *      announcement per re-initialise never ends.
 *
 * A reload the daemon asks for is a different thing (the backend
 * binary changed) and always announces. */

/* One request forwarded to the child and not yet answered. We keep
 * the id, not just a count, because a backend that goes away owes the
 * agent a response for each of these and we cannot write one without
 * knowing which id to address it to (🎯T21). */
struct inflight_req {
    struct inflight_req *next;
    struct mcp_id        id;
};

struct dispatch {
    struct fsm          *fsm;
    struct dispatch_sink sink;

    /* The outstanding-request list, and its length. The length is
     * changed only by inflight_push, inflight_remove and
     * inflight_clear, so it cannot drift from the list: an id that is
     * no longer counted is no longer there to be answered again. */
    struct inflight_req *inflight_head;
    struct inflight_req *inflight_tail;
    int inflight_len;
    int initialized;        /* 1 once we've seen an initialize response */
    int replay_pending;     /* 1 while we're waiting for the response to
                               a replayed initialize request — that
                               response is consumed, not forwarded */

    /* Session recovery state (see "Session recovery" above). */
    int   session_lost;     /* 1 while the backend has no session: set by
                               a stale send or a failed re-initialise,
                               cleared when a replayed initialize is
                               accepted */
    int   self_reinit;      /* 1 while the reload in progress was started
                               by reinit_for, so its handshake announces
                               nothing */
    char *refused_method;   /* owned; a method refused as stale and not
                               yet seen accepted or refused again on a
                               fresh session. NULL when there is none */

    /* Cached handshake messages, owned. Captured on first sighting
     * from upstream; replayed verbatim to a new child after a swap. */
    char  *cached_init_req;
    size_t cached_init_req_len;
    char  *cached_initialized_notif;
    size_t cached_initialized_notif_len;

    struct queued_msg *queue_head;
    struct queued_msg *queue_tail;

    /* Backend identity for -32001 error envelopes (🎯T10). Borrowed
     * pointers; lifetime tied to the cfg object (outlives dispatch).
     * NULL for stdio backends — no data field is emitted in that case. */
    const char *backend_name;
    const char *backend_url;
};

/* Returns DISPATCH_SEND_OK / _STALE / _FATAL when to_child is set;
 * always DISPATCH_SEND_OK for the upstream direction (failures there
 * abort the wrapper synchronously inside the sink and never surface
 * as a return code). */
static int send_raw_with_newline(const struct dispatch_sink *sink,
                                 int to_child,
                                 const void *bytes, size_t n) {
    /* The parser strips the trailing newline from the raw bytes.
     * When we forward, we need to re-append it so the downstream
     * framing is correct. We deliver the whole message (bytes +
     * newline) in a SINGLE sink call — the HTTP backend treats
     * each send as one complete POST and would otherwise fire a
     * spurious one-byte POST for the trailing newline. A scratch
     * copy is cheap; localhost throughput is not the bottleneck. */
    char *scratch = xmalloc(n + 1);
    memcpy(scratch, bytes, n);
    scratch[n] = '\n';
    int rc = DISPATCH_SEND_OK;
    if (to_child) {
        rc = sink->send_child(sink->ctx, scratch, n + 1);
    } else {
        sink->send_upstream(sink->ctx, scratch, n + 1);
    }
    free(scratch);
    return rc;
}

static void enqueue(struct dispatch *d, const void *bytes, size_t n,
                    int reinit_spent) {
    struct queued_msg *q = xmalloc(sizeof(*q));
    q->next  = NULL;
    q->bytes = xmalloc(n);
    memcpy(q->bytes, bytes, n);
    q->len   = n;
    q->reinit_spent = reinit_spent;
    if (d->queue_tail == NULL) {
        d->queue_head = q;
    } else {
        d->queue_tail->next = q;
    }
    d->queue_tail = q;
}

static struct queued_msg *dequeue(struct dispatch *d) {
    struct queued_msg *q = d->queue_head;
    if (q == NULL) {
        return NULL;
    }
    d->queue_head = q->next;
    if (d->queue_head == NULL) {
        d->queue_tail = NULL;
    }
    return q;
}

static void queued_msg_free(struct queued_msg *q) {
    if (q == NULL) {
        return;
    }
    free(q->bytes);
    free(q);
}

/* ---------- In-flight request tracking ---------- */

/* Deep-copy an id into freshly owned storage. */
static void id_copy(struct mcp_id *dst, const struct mcp_id *src) {
    dst->tag = src->tag;
    if (src->tag == MCP_ID_STRING && src->v.s != NULL) {
        dst->v.s = xstrdup(src->v.s);
    } else {
        dst->v = src->v;
    }
}

static void inflight_push(struct dispatch *d, const struct mcp_id *id) {
    struct inflight_req *r = xcalloc(1, sizeof(*r));
    id_copy(&r->id, id);
    if (d->inflight_tail == NULL) {
        d->inflight_head = r;
    } else {
        d->inflight_tail->next = r;
    }
    d->inflight_tail = r;
    d->inflight_len++;
}

static void inflight_req_free(struct inflight_req *r) {
    if (r == NULL) {
        return;
    }
    mcp_id_free(&r->id);
    free(r);
}

/* Drop the entry matching id, if present. Returns 1 if one was
 * removed. An unmatched response is not an error and changes nothing:
 * every request forwarded for the agent is on the list, so a response
 * that matches none of them was not owed to the agent's count. */
static int inflight_remove(struct dispatch *d, const struct mcp_id *id) {
    struct inflight_req *prev = NULL;
    for (struct inflight_req *r = d->inflight_head; r != NULL; r = r->next) {
        if (mcp_id_eq(&r->id, id)) {
            if (prev == NULL) {
                d->inflight_head = r->next;
            } else {
                prev->next = r->next;
            }
            if (d->inflight_tail == r) {
                d->inflight_tail = prev;
            }
            inflight_req_free(r);
            d->inflight_len--;
            return 1;
        }
        prev = r;
    }
    return 0;
}

static void inflight_clear(struct dispatch *d) {
    struct inflight_req *r = d->inflight_head;
    while (r != NULL) {
        struct inflight_req *next = r->next;
        inflight_req_free(r);
        r = next;
    }
    d->inflight_head = NULL;
    d->inflight_tail = NULL;
    d->inflight_len = 0;
}

/* Requests the backend still owes an answer for: the agent's (the
 * list) plus the wrapper's own replayed initialize, which has no list
 * entry because its answer is consumed, never forwarded. */
static int in_flight_count(const struct dispatch *d) {
    return d->inflight_len + (d->replay_pending ? 1 : 0);
}

struct dispatch *dispatch_new(struct fsm *fsm,
                              const struct dispatch_sink *sink) {
    if (fsm == NULL || sink == NULL ||
        sink->send_upstream == NULL ||
        sink->send_child == NULL ||
        sink->emit_event == NULL) {
        return NULL;
    }
    struct dispatch *d = xcalloc(1, sizeof(*d));
    d->fsm  = fsm;
    d->sink = *sink;
    return d;
}

void dispatch_free(struct dispatch *d) {
    if (d == NULL) {
        return;
    }
    struct queued_msg *q = d->queue_head;
    while (q != NULL) {
        struct queued_msg *next = q->next;
        queued_msg_free(q);
        q = next;
    }
    inflight_clear(d);
    free(d->cached_init_req);
    free(d->cached_initialized_notif);
    free(d->refused_method);
    free(d);
}

int dispatch_in_flight(const struct dispatch *d) {
    return (d == NULL) ? 0 : in_flight_count(d);
}

int dispatch_initialized(const struct dispatch *d) {
    return (d == NULL) ? 0 : d->initialized;
}

int dispatch_has_cached_init(const struct dispatch *d) {
    return (d == NULL) ? 0 : (d->cached_init_req != NULL);
}

void dispatch_note_external_reload(struct dispatch *d) {
    if (d != NULL) {
        d->self_reinit = 0;
    }
}

void dispatch_set_backend_id(struct dispatch *d,
                             const char *name,
                             const char *url) {
    if (d == NULL) {
        return;
    }
    d->backend_name = name;
    d->backend_url  = url;
}

/* Build the error.data object for a -32001 envelope (🎯T10).
 * Returns NULL if the dispatch has no backend identity (stdio), or if
 * both name and url are NULL/empty (defensive). Caller passes the
 * returned pointer to mcp_build_error_response, which takes ownership. */
static cJSON *build_backend_data(const struct dispatch *d) {
    if (d->backend_name == NULL && d->backend_url == NULL) {
        return NULL;
    }
    cJSON *backend = cJSON_CreateObject();
    if (backend == NULL) {
        return NULL;
    }
    if (d->backend_name != NULL && d->backend_name[0] != '\0') {
        cJSON_AddStringToObject(backend, "name", d->backend_name);
    }
    if (d->backend_url != NULL && d->backend_url[0] != '\0') {
        cJSON_AddStringToObject(backend, "url", d->backend_url);
    }
    /* If both fields ended up empty/NULL, free the partial object. */
    if (cJSON_GetArraySize(backend) == 0) {
        cJSON_Delete(backend);
        return NULL;
    }
    cJSON *data = cJSON_CreateObject();
    if (data == NULL) {
        cJSON_Delete(backend);
        return NULL;
    }
    cJSON_AddItemToObject(data, "backend", backend);
    return data;
}

/* The message for a -32003 "upstream request failed" error: the base
 * text, plus the transport's reason when it has one. Caller frees. */
static char *upstream_error_message(const struct dispatch *d, const char *base) {
    const char *detail = d->sink.error_detail != NULL
        ? d->sink.error_detail(d->sink.ctx) : NULL;
    if (detail == NULL) {
        return xstrdup(base);
    }
    size_t n = strlen(base) + strlen(detail) + 3;
    char *msg = xmalloc(n);
    snprintf(msg, n, "%s: %s", base, detail);
    return msg;
}

/* The one way dispatch answers a request on the backend's behalf.
 * Sending the answer and taking the id off the in-flight list happen
 * together here and nowhere else, so an id answered once cannot be
 * found and answered again by a later settle (a refused request used
 * to stay listed and got a second answer at the next reload). Takes
 * ownership of `data`. `id` may point into the list entry: the
 * response is built before the entry is freed. */
static void answer_with_error(struct dispatch *d, const struct mcp_id *id,
                              int code, const char *message, cJSON *data) {
    size_t elen = 0;
    char *err = mcp_build_error_response(id, code, message, data, &elen);
    inflight_remove(d, id);
    if (err != NULL) {
        d->sink.send_upstream(d->sink.ctx, err, elen);
        free(err);
    }
}

/* Store a copy of the given bytes in *dst / *dst_len, replacing any
 * prior content. Used to cache the initialize request and the
 * initialized notification on first sighting. */
static void capture_raw(char **dst, size_t *dst_len,
                        const void *bytes, size_t n) {
    free(*dst);
    *dst = xmalloc(n);
    memcpy(*dst, bytes, n);
    *dst_len = n;
}

/* Send a list_changed notification of the given kind to upstream.
 * Silently no-ops on allocation failure or an unknown kind — the agent
 * will still see correct output on its next explicit fetch; the
 * notification is a best-effort prompt, not a correctness
 * requirement. */
static void emit_list_changed_upstream(struct dispatch *d, const char *kind) {
    size_t len = 0;
    char *buf = mcp_build_list_changed(kind, &len);
    if (buf == NULL) {
        return;
    }
    d->sink.send_upstream(d->sink.ctx, buf, len);
    free(buf);
}

/* Tell the agent every list may have changed. The new backend may
 * expose a different tools / prompts / resources surface than the one
 * the agent saw; MCP has a notification for each, and the agent reacts
 * by re-fetching, which is cheap and saves the wrapper keeping its own
 * view to diff. Changes to capabilities or protocolVersion have no MCP
 * notification to carry them and are documented as unsupported across
 * a reload — see STABILITY.md. */
static void announce_lists_changed(struct dispatch *d) {
    emit_list_changed_upstream(d, "tools");
    emit_list_changed_upstream(d, "prompts");
    emit_list_changed_upstream(d, "resources");
}

/* ---------- Session recovery ---------- */

static void set_refused_method(struct dispatch *d, const char *method) {
    free(d->refused_method);
    d->refused_method = (method != NULL) ? xstrdup(method) : NULL;
}

static int is_refused_method(const struct dispatch *d, const char *method) {
    return d->refused_method != NULL && method != NULL
        && strcmp(d->refused_method, method) == 0;
}

/* Ask for one session re-initialise on behalf of `m`, and queue `m`
 * (already marked spent) to be sent once the new session is up. The
 * only caller of FSM_EV_RELOAD_REQUESTED in dispatch; callers check
 * that `m` has not spent its re-initialise and that the FSM is RUNNING,
 * the one state that acts on the event. `m` may be NULL when the
 * message has already been answered. */
static void reinit_for(struct dispatch *d, const struct mcp_msg *m) {
    if (m != NULL) {
        enqueue(d, m->raw, m->raw_len, 1 /* reinit_spent */);
    }
    d->self_reinit = 1;
    d->sink.emit_event(d->sink.ctx, FSM_EV_RELOAD_REQUESTED);
}

/* ---------- Upstream (agent -> wrapper -> child) ---------- */

/* MCP methods that are safe to replay against a freshly re-handshaken
 * upstream. ESTALE only fires when the upstream rejected the request
 * with a 4xx before processing it — but mcpbridge cannot prove that
 * property in general for arbitrary servers, so it limits automatic
 * replay to methods whose contract is explicitly read-only. Side-
 * effecting requests (notably tools/call and sampling/createMessage)
 * are surfaced to the agent as a structured recoverable error so the
 * agent can decide whether retrying is appropriate. */
static int is_replay_safe_method(const char *method) {
    if (method == NULL) {
        return 0;
    }
    static const char *const safe[] = {
        "initialize",
        "notifications/initialized",
        "ping",
        "tools/list",
        "prompts/list",
        "prompts/get",
        "resources/list",
        "resources/read",
        "resources/templates/list",
        "resources/subscribe",
        "resources/unsubscribe",
        "roots/list",
        "logging/setLevel",
        "completion/complete",
    };
    size_t n = sizeof(safe) / sizeof(safe[0]);
    for (size_t i = 0; i < n; i++) {
        if (strcmp(method, safe[i]) == 0) {
            return 1;
        }
    }
    return 0;
}

/* The initialize handshake is special: the client always sends
 * `initialize` first, and the FSM is in STARTING precisely until
 * that round-trip completes. If we queued it like any other request
 * we would deadlock — the child would never receive it, never
 * respond, and the FSM would never reach RUNNING. So initialize
 * requests bypass the queue regardless of state. The companion
 * `notifications/initialized` notification that the spec requires
 * immediately after initialize gets the same treatment so both
 * halves of the handshake complete before normal flow resumes. */
static int is_handshake_message(const struct mcp_msg *m) {
    if (m == NULL || m->method == NULL) {
        return 0;
    }
    if (mcp_msg_is_request(m, "initialize")) {
        return 1;
    }
    if (mcp_msg_is_notification(m, "notifications/initialized")) {
        return 1;
    }
    return 0;
}

/* Forward one agent message to the backend, or queue it when the
 * backend is not ready. Used for a message as it arrives and again for
 * each queued message when the backend comes back, so a queued request
 * is tracked, and answered when its send fails, exactly like a fresh
 * one. (The drain used to ignore the send result: a queued request
 * whose replay was refused was never answered at all.)
 *
 * `reinit_spent` is 1 when a re-initialise has already been run for
 * this message: 0 for a fresh message, the queue entry's mark for a
 * drained one. */
static void route_upstream(struct dispatch *d, const struct mcp_msg *m,
                           int reinit_spent) {
    int handshake = is_handshake_message(m);
    if (d->fsm->state != FSM_RUNNING && !handshake) {
        /* Queue for the next drain. Responses from the agent (to a
         * request the child issued, e.g. sampling) are queued too and
         * flow in order after the drain. */
        log_debug("dispatch: queuing upstream message (state %s, method=%s)",
                  fsm_state_name(d->fsm->state),
                  m->method != NULL ? m->method : "(none)");
        enqueue(d, m->raw, m->raw_len, reinit_spent);
        return;
    }

    int is_request = (m->kind == MCP_KIND_REQUEST);

    if (d->session_lost && !handshake) {
        /* No session, so nothing to send on (rule 3). */
        if (!reinit_spent) {
            log_info("upstream: cycling — session stale; re-initialising "
                     "before sending %s",
                     m->method != NULL ? m->method : "(message)");
            reinit_for(d, m);
            return;
        }
        /* Its re-initialise is spent and there is still no session
         * (an earlier message in the same drain lost it again). */
        if (is_request) {
            answer_with_error(d, &m->id, -32002,
                              "mcpbridge: upstream session could not be "
                              "re-established; please retry",
                              NULL);
        } else {
            log_warn("dispatch: dropped %s notification (no upstream "
                     "session after re-init)",
                     m->method != NULL ? m->method : "(unknown)");
        }
        return;
    }

    if (is_request) {
        inflight_push(d, &m->id);
    }
    int rc = send_raw_with_newline(&d->sink, 1 /* to_child */,
                                   m->raw, m->raw_len);
    switch (rc) {
    case DISPATCH_SEND_OK:
        if (is_refused_method(d, m->method)) {
            /* A method the backend refused as stale has now been
             * accepted: the session really was replaced, and with it
             * perhaps the backend (rule 4). */
            log_info("upstream: %s accepted after a stale refusal; "
                     "announcing list_changed", m->method);
            set_refused_method(d, NULL);
            announce_lists_changed(d);
        }
        return;

    case DISPATCH_SEND_TIMEOUT:
        /* The upstream stayed unreachable past the per-tool-call
         * timeout. The agent gets a JSON-RPC error for THIS call and
         * the wrapper stays alive; the next call resumes normal flow
         * as soon as the upstream comes back (🎯T7.1). */
        if (is_request) {
            answer_with_error(d, &m->id, -32001,
                              "mcpbridge: upstream unreachable past timeout",
                              build_backend_data(d));
        } else {
            log_warn("dispatch: dropped %s notification (upstream "
                     "unreachable past timeout)",
                     m->method != NULL ? m->method : "(unknown)");
        }
        return;

    case DISPATCH_SEND_UPSTREAM_ERROR:
        /* A single upstream request failed but the transport is still
         * usable (HTTP 401/403/5xx, truncated/reset body, malformed
         * framing, or a refused connection to a restarting backend).
         * Answer THIS request and keep the wrapper alive so a later
         * call reaches the recovered backend (🎯T17). */
        if (is_request) {
            char *emsg = upstream_error_message(
                d, "mcpbridge: upstream request failed");
            answer_with_error(d, &m->id, -32003, emsg, build_backend_data(d));
            free(emsg);
        } else {
            log_warn("dispatch: dropped %s notification (upstream "
                     "request failed)",
                     m->method != NULL ? m->method : "(unknown)");
        }
        return;

    case DISPATCH_SEND_STALE: {
        /* The backend refused the session id (e.g. it restarted and
         * no longer knows it). The transport has dropped the id. */
        d->session_lost = 1;

        /* This message may start a re-initialise only if it has not
         * had one, and only from RUNNING: the FSM ignores the request
         * in any other state (a handshake message sent while STARTING
         * gets here), and the next message would then wait on a reload
         * that never happens. */
        int may_reinit = !reinit_spent && d->fsm->state == FSM_RUNNING;

        if (!may_reinit) {
            /* Refused on a session initialised for this very message:
             * the backend refuses the request, not a stale session.
             * One answer, no reload, and no list_changed owed for this
             * method (rule 4). The next message from the agent
             * re-initialises (rule 3). */
            if (reinit_spent && is_refused_method(d, m->method)) {
                set_refused_method(d, NULL);
            }
            if (is_request) {
                log_warn("upstream: %s refused as stale on a fresh "
                         "session; answering with an error, not "
                         "reloading again",
                         m->method != NULL ? m->method : "(request)");
                answer_with_error(d, &m->id, -32002,
                                  "mcpbridge: upstream rejected the request "
                                  "on a freshly initialised session; "
                                  "please retry",
                                  NULL);
            } else {
                log_warn("dispatch: dropped %s notification (refused as "
                         "stale on a fresh session)",
                         m->method != NULL ? m->method : "(unknown)");
            }
            return;
        }

        set_refused_method(d, m->method);

        /* Idempotent reads (tools/list, resources/read, etc.) are
         * replayed once after the new handshake. Side-effecting
         * requests (tools/call, sampling/createMessage, anything
         * mcpbridge can't prove read-only) get a structured
         * recoverable error rather than being silently re-issued:
         * mcpbridge cannot guarantee across arbitrary backends that
         * the 4xx means "not processed", and silently retrying writes
         * violates at-most-once delivery for tool calls. Either way
         * the session is re-initialised now, so the agent's next
         * request does not wait for it. */
        if (!is_request || is_replay_safe_method(m->method)) {
            log_info("upstream: cycling — session stale; queuing %s "
                     "for replay after re-init",
                     m->method != NULL ? m->method : "(notification)");
            if (is_request) {
                /* Off the list while it waits in the queue; the drain
                 * lists it again when it is re-sent. */
                inflight_remove(d, &m->id);
            }
            reinit_for(d, m);
        } else {
            log_info("upstream: cycling — session stale; surfacing "
                     "recoverable error for %s (not safe to replay)",
                     m->method);
            answer_with_error(d, &m->id, -32002,
                              "mcpbridge: upstream session reset during call; "
                              "please retry",
                              NULL);
            reinit_for(d, NULL);
        }
        return;
    }

    default:
        /* DISPATCH_SEND_FATAL: the sink has already asked the wrapper
         * to exit; there is no one left to answer. */
        return;
    }
}

void dispatch_on_upstream(struct dispatch *d, const struct mcp_msg *m) {
    if (d == NULL || m == NULL || m->raw == NULL) {
        return;
    }

    /* Cache the handshake messages on first sighting so we can
     * replay them to a freshly spawned child after a reload. The
     * first sighting wins — if the agent ever re-sends initialize
     * (unusual but legal) we keep the earlier copy. */
    if (d->cached_init_req == NULL && mcp_msg_is_request(m, "initialize")) {
        capture_raw(&d->cached_init_req, &d->cached_init_req_len,
                    m->raw, m->raw_len);
    }
    if (d->cached_initialized_notif == NULL &&
        mcp_msg_is_notification(m, "notifications/initialized")) {
        capture_raw(&d->cached_initialized_notif,
                    &d->cached_initialized_notif_len,
                    m->raw, m->raw_len);
    }

    route_upstream(d, m, 0);
}

/* ---------- Child (child -> wrapper -> agent) ---------- */

void dispatch_on_child(struct dispatch *d, const struct mcp_msg *m) {
    if (d == NULL || m == NULL || m->raw == NULL) {
        return;
    }

    /* Replay-response consumption. After a swap, the wrapper sends
     * the cached initialize to the new child; the first response we
     * see on this new connection is that replayed init's answer.
     * The agent already has an initialize response from the previous
     * child, so we DO NOT forward the new one — we just emit
     * INITIALIZE_OK (or _FAILED) to advance the FSM.
     *
     * A reload asked for from outside (the daemon: the backend was
     * replaced) announces list_changed here. A session re-initialise
     * that dispatch started does not: see "Session recovery", rule 4. */
    if (d->replay_pending && m->kind == MCP_KIND_RESPONSE) {
        d->replay_pending = 0;
        int announce = !m->is_error && !d->self_reinit;
        d->self_reinit = 0;
        if (announce) {
            announce_lists_changed(d);
        }
        enum fsm_event ev = m->is_error
            ? FSM_EV_INITIALIZE_FAILED
            : FSM_EV_INITIALIZE_OK;
        d->sink.emit_event(d->sink.ctx, ev);
        return;
    }

    /* First initialize response promotes us from STARTING -> RUNNING. */
    if (!d->initialized && m->kind == MCP_KIND_RESPONSE) {
        /* We treat the first response we see as "the initialize
         * response" because at this point no other request could
         * have completed yet — the only upstream request that flows
         * during STARTING is the initialize handshake. */
        d->initialized = 1;
        enum fsm_event ev = m->is_error
            ? FSM_EV_INITIALIZE_FAILED
            : FSM_EV_INITIALIZE_OK;
        /* Forward the response upstream before emitting the event
         * so the agent sees its answer promptly. */
        send_raw_with_newline(&d->sink, 0 /* to upstream */,
                              m->raw, m->raw_len);
        /* The id was pushed with the request; left on the list, the
         * next settle would answer an initialize the agent already
         * has (🎯T51). */
        inflight_remove(d, &m->id);
        d->sink.emit_event(d->sink.ctx, ev);
        return;
    }

    /* All other messages forward verbatim. */
    send_raw_with_newline(&d->sink, 0, m->raw, m->raw_len);

    if (m->kind == MCP_KIND_RESPONSE) {
        inflight_remove(d, &m->id);
        if (in_flight_count(d) == 0 && d->fsm->state == FSM_DRAINING) {
            d->sink.emit_event(d->sink.ctx, FSM_EV_IN_FLIGHT_ZERO);
        }
    }
}

void dispatch_settle_in_flight(struct dispatch *d, const char *reason) {
    if (d == NULL) {
        return;
    }
    int n = 0;
    while (d->inflight_head != NULL) {
        struct inflight_req *head = d->inflight_head;
        n++;
        answer_with_error(d, &head->id, -32003,
                          reason != NULL ? reason
                                         : "mcpbridge: backend cycled during "
                                           "call; please retry",
                          build_backend_data(d));
        if (d->inflight_head == head) {
            /* The id did not compare equal to itself; never loop. */
            inflight_clear(d);
        }
    }
    /* The replayed initialize is the wrapper's own request: nobody is
     * waiting on it, but it still counts as in flight, so a swap
     * landing while one is outstanding must clear it or every later
     * drain waits forever for IN_FLIGHT_ZERO. */
    d->replay_pending = 0;
    if (n > 0) {
        log_info("dispatch: answered %d abandoned request(s) with an "
                 "error so the agent is not left waiting", n);
    }
}

/* ---------- State changes ---------- */

static void drain_queue(struct dispatch *d) {
    /* Detach the queue first. Routing a message can queue it again
     * (it asked for a session re-initialise); it must wait for the
     * next RUNNING, not be re-sent by this loop. Once that happens the
     * state is no longer RUNNING and route_upstream queues the rest
     * behind it, in order. */
    struct queued_msg *q = d->queue_head;
    d->queue_head = NULL;
    d->queue_tail = NULL;
    while (q != NULL) {
        struct queued_msg *next = q->next;
        struct mcp_msg m = {0};
        if (mcp_msg_parse(q->bytes, q->len, &m) == MCP_PARSE_OK) {
            route_upstream(d, &m, q->reinit_spent);
        } else {
            /* Cannot happen: only parsed messages are queued. */
            log_warn("dispatch: dropping an unparseable queued message");
        }
        mcp_msg_free(&m);
        queued_msg_free(q);
        q = next;
    }
}

void dispatch_on_state_change(struct dispatch *d, enum fsm_state new_state) {
    if (d == NULL) {
        return;
    }
    if (new_state == FSM_RUNNING) {
        drain_queue(d);
        return;
    }
    if (new_state == FSM_DRAINING && in_flight_count(d) == 0) {
        /* Entering DRAINING with nothing already in flight: there is
         * literally nothing to drain, so post IN_FLIGHT_ZERO
         * immediately. Without this the wrapper sits in DRAINING
         * forever because IN_FLIGHT_ZERO is otherwise only emitted
         * by dispatch_on_child when the last response decrements
         * in_flight to zero. */
        d->sink.emit_event(d->sink.ctx, FSM_EV_IN_FLIGHT_ZERO);
        return;
    }
}

/* Drain every queued upstream message, synthesising a JSON-RPC
 * error for each REQUEST and dropping notifications. Used when a
 * recovery cycle gives up because the upstream is unreachable past
 * the per-call timeout — the agent sees a structured failure for
 * each call that was waiting on the recovery, and the wrapper stays
 * up so subsequent calls can try again.
 *
 * The error message is opaque to dispatch; the caller supplies it
 * because the *reason* differs by recovery path (timeout vs failed
 * handshake). */
static void drain_queue_with_error(struct dispatch *d,
                                   int code,
                                   const char *message) {
    struct queued_msg *q;
    while ((q = dequeue(d)) != NULL) {
        struct mcp_msg m = {0};
        if (mcp_msg_parse(q->bytes, q->len, &m) == MCP_PARSE_OK
         && m.kind == MCP_KIND_REQUEST) {
            /* For -32001 envelopes, include backend identity so the
             * agent knows which backend failed (🎯T10). */
            cJSON *data = (code == -32001) ? build_backend_data(d) : NULL;
            answer_with_error(d, &m.id, code, message, data);
        } else {
            log_warn("dispatch: dropping queued %s during error drain",
                     m.method != NULL ? m.method : "(unparseable)");
        }
        mcp_msg_free(&m);
        queued_msg_free(q);
    }
}

int dispatch_replay_initialize(struct dispatch *d) {
    if (d == NULL || d->cached_init_req == NULL) {
        return 0;
    }
    /* Send the cached initialize request. We count this as one
     * in-flight request so the bookkeeping stays consistent with
     * how we handle real requests. */
    int rc = send_raw_with_newline(&d->sink, 1 /* to_child */,
                                   d->cached_init_req,
                                   d->cached_init_req_len);
    if (rc != DISPATCH_SEND_OK && rc != DISPATCH_SEND_FATAL) {
        /* The re-initialize handshake itself failed: either the
         * upstream stayed unreachable past the per-call timeout
         * (🎯T7.1) or the backend returned a per-request failure such
         * as a 5xx / truncated body (🎯T17). Either way the transport
         * survives, so abort the recovery cleanly: synthesise a
         * structured error for every queued upstream request (the
         * calls waiting on this recovery) and let the caller drive the
         * FSM back to RUNNING. The wrapper stays alive, with no
         * session: the next agent message re-initialises before it is
         * sent ("Session recovery", rule 3). */
        d->session_lost = 1;
        d->self_reinit  = 0;
        int code = (rc == DISPATCH_SEND_TIMEOUT) ? -32001 : -32003;
        char *upstream_msg = (rc == DISPATCH_SEND_TIMEOUT)
            ? xstrdup("mcpbridge: upstream unreachable past timeout during reinit")
            : upstream_error_message(
                  d, "mcpbridge: upstream request failed during reinit");
        const char *msg = upstream_msg;
        log_warn("dispatch: replay initialize failed (%s); "
                 "draining %s queue with errors",
                 rc == DISPATCH_SEND_TIMEOUT ? "timeout" : "upstream error",
                 d->queue_head != NULL ? "non-empty" : "empty");
        drain_queue_with_error(d, code, msg);
        free(upstream_msg);
        /* No bytes landed, so no response is coming: replay_pending
         * stays clear. */
        return -1;
    }
    d->replay_pending = 1;
    /* The backend took the initialize: there is a session again. */
    d->session_lost = 0;

    /* Follow up with the initialized notification if we captured
     * one. Notifications don't count as in-flight and don't have a
     * response. */
    if (d->cached_initialized_notif != NULL) {
        int nrc = send_raw_with_newline(&d->sink, 1,
                                        d->cached_initialized_notif,
                                        d->cached_initialized_notif_len);
        if (nrc == DISPATCH_SEND_STALE) {
            /* Refused on the session just made: the transport has
             * dropped it again. */
            log_warn("dispatch: the initialized notification was refused "
                     "as stale; the new session is already gone");
            d->session_lost = 1;
        }
    }
    return 1;
}
