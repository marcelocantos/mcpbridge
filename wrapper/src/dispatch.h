/* Copyright 2026 Marcelo Cantos
 * SPDX-License-Identifier: Apache-2.0 */

#ifndef MCPBRIDGE_DISPATCH_H
#define MCPBRIDGE_DISPATCH_H

/* Dispatch layer.
 *
 * Sits between the event loop (which owns the fds) and the FSM +
 * parser. Takes parsed MCP messages in, produces "send this" calls
 * out, and raises FSM events when something state-relevant happens.
 *
 * Responsibilities in this minimum-viable slice (🎯T1.6):
 *
 *   - Forward MCP messages between upstream (agent) and child based
 *     on the FSM's current state.
 *   - Track in-flight requests so the DRAINING state can eventually
 *     reach IN_FLIGHT_ZERO.
 *   - Queue upstream messages while the FSM is not RUNNING so the
 *     agent never sees its requests lost or out-of-order across a
 *     child restart.
 *   - Detect the first initialize response from the child and emit
 *     INITIALIZE_OK (or INITIALIZE_FAILED on an error response).
 *
 * Explicitly NOT in this slice (deferred to 🎯T1.6a):
 *   - Cached initialize replay on child restart (so the new child
 *     can be re-initialised without upstream involvement).
 *   - tools/list caching, diffing, and notifications/tools/list_changed
 *     emission.
 *
 * The dispatch module is pure with respect to I/O: it takes a sink
 * (three callbacks) at construction time and invokes them instead
 * of performing reads or writes itself. This makes it unit-testable
 * without forks, pipes, or temp files. */

#include "fsm.h"

#include <stddef.h>

struct mcp_msg;

/* send_child return codes. The to-child path can fail in two
 * fundamentally different ways: a recoverable session-loss (the
 * upstream MCP server's session id is no longer recognised — typical
 * after the upstream restarts) or a fatal transport error. The two
 * cases need different handling: stale triggers a transparent re-init,
 * fatal kills the wrapper. */
#define DISPATCH_SEND_OK      0
#define DISPATCH_SEND_STALE  -1
#define DISPATCH_SEND_FATAL  -2
#define DISPATCH_SEND_TIMEOUT -3
/* A single upstream request failed (HTTP 5xx, a truncated/reset
 * response body, malformed framing, or a refused connection to a
 * restarting localhost backend), but the transport itself remains
 * usable for the next request. Like TIMEOUT, this is per-request and
 * recoverable: dispatch synthesises a JSON-RPC error for the failing
 * request and the wrapper stays alive. Only FATAL — a genuinely
 * unusable transport, e.g. a dead stdio child — tears the wrapper
 * down. */
#define DISPATCH_SEND_UPSTREAM_ERROR -4

/* Callbacks the dispatch layer uses to emit its decisions. The ctx
 * pointer is passed back unchanged on every call. */
struct dispatch_sink {
    /* Write bytes to the upstream agent (the MCP client). */
    void (*send_upstream)(void *ctx, const void *bytes, size_t n);
    /* Write bytes to the current child transport. Returns one of the
     * DISPATCH_SEND_* codes. STALE means "the upstream rejected this
     * request because its session id is no longer valid, and I have
     * dropped that id". dispatch re-initialises through the existing
     * reload pathway, at most once per agent message; the rule is in
     * dispatch.c under "Session recovery". FATAL aborts the wrapper. */
    int  (*send_child)(void *ctx, const void *bytes, size_t n);
    /* Raise an FSM event (e.g. INITIALIZE_OK, IN_FLIGHT_ZERO). */
    void (*emit_event)(void *ctx, enum fsm_event ev);
    /* Optional. After send_child returns DISPATCH_SEND_UPSTREAM_ERROR,
     * returns a short reason worth showing the agent (for example an
     * unreadable credential file), or NULL. Never a secret. */
    const char *(*error_detail)(void *ctx);
    void *ctx;
};

struct dispatch;

/* Construct a dispatch module bound to an FSM and a sink. Neither
 * pointer is copied; both must outlive the returned dispatch. */
struct dispatch *dispatch_new(struct fsm *fsm,
                              const struct dispatch_sink *sink);

void dispatch_free(struct dispatch *d);

/* Handle a complete message received from the upstream agent. */
void dispatch_on_upstream(struct dispatch *d, const struct mcp_msg *m);

/* Handle a complete message received from the child. */
void dispatch_on_child(struct dispatch *d, const struct mcp_msg *m);

/* Inform the dispatch layer that the FSM has just transitioned. The
 * event loop calls this after every fsm_step. Used to drain queued
 * upstream messages on a transition into RUNNING. */
void dispatch_on_state_change(struct dispatch *d, enum fsm_state new_state);

/* Replay the cached initialize handshake to the current child. The
 * event loop calls this after spawning a fresh child (typically at
 * SWAPPING -> STARTING) so the new child becomes operational without
 * the upstream agent being told anything changed. Sends the cached
 * initialize request followed by the cached notifications/initialized
 * (if one was captured), and sets an internal flag so the response
 * to the replayed initialize is consumed by the wrapper rather than
 * forwarded upstream.
 *
 * Returns:
 *   1  bytes sent; the wrapper should wait for the response and
 *      transition the FSM to RUNNING when it arrives.
 *   0  no initialize has been cached yet — the caller should fall
 *      back to whatever first-time initialization flow it knows.
 *  -1  the send was attempted but the upstream stayed unreachable
 *      past the per-tool-call timeout (🎯T7.1). dispatch has
 *      already drained any queued requests with synthesised
 *      JSON-RPC error responses so the agent saw a normal failure
 *      for each waiting call. The caller MUST keep the wrapper
 *      alive — transition the FSM back to RUNNING so the next
 *      agent request can trigger a fresh recovery, and treat the
 *      cached session id as gone (which it already is). */
int dispatch_replay_initialize(struct dispatch *d);

/* Answer every request that was forwarded to a backend which is now
 * gone, with a JSON-RPC error carrying that request's id, and reset
 * the in-flight bookkeeping (🎯T21).
 *
 * The event loop calls this whenever the backend is about to be
 * replaced. Two things go wrong without it, and the second is worse:
 *
 *   1. The agent waits forever for a response no one will ever send,
 *      because the process that owed it the answer is gone.
 *   2. The in-flight count never returns to zero, so every LATER
 *      reload parks the FSM in DRAINING permanently — IN_FLIGHT_ZERO
 *      can no longer be reached — and every subsequent request is
 *      queued behind it. The whole session is dead until the agent
 *      restarts, which is exactly the failure this wrapper exists to
 *      prevent.
 *
 * reason may be NULL for a sensible default. Safe to call when
 * nothing is in flight (it does nothing). */
void dispatch_settle_in_flight(struct dispatch *d, const char *reason);

/* Current in-flight request count, for tests and observability. */
int dispatch_in_flight(const struct dispatch *d);

/* Whether the first initialize response has been observed. */
int dispatch_initialized(const struct dispatch *d);

/* Whether an initialize request has been captured for replay. */
int dispatch_has_cached_init(const struct dispatch *d);

/* Tell dispatch that a reload was asked for from outside (the daemon:
 * the backend itself was replaced). The handshake of the reload now in
 * progress, or of the next one, then announces list_changed to the
 * agent even if dispatch had started that reload on its own account to
 * recover a session, which announces nothing. */
void dispatch_note_external_reload(struct dispatch *d);

/* Store the backend identity for inclusion in synthesised -32001 error
 * envelopes (🎯T10). Both pointers are borrowed — they must remain
 * valid for the lifetime of the dispatch object (typically the cfg
 * struct, which outlives dispatch). Only called for HTTP backends;
 * stdio backends leave the identity as NULL (no data field emitted). */
void dispatch_set_backend_id(struct dispatch *d,
                             const char *name,
                             const char *url);

#endif /* MCPBRIDGE_DISPATCH_H */
