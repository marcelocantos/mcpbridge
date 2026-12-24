/* Copyright 2026 Marcelo Cantos
 * SPDX-License-Identifier: Apache-2.0 */

/* Unit tests for wrapper/src/dispatch.c. Uses a fake sink that
 * records every call in arrays so each test can assert the exact
 * output sequence. No forks, no pipes. */

#include "../src/dispatch.h"
#include "../src/fsm.h"
#include "../src/log.h"
#include "../src/mcp.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fail_count = 0;

#define CHECK(cond, msg)                                                   \
    do {                                                                   \
        if (!(cond)) {                                                     \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);  \
            fail_count++;                                                  \
        }                                                                  \
    } while (0)

/* ---------- Recording sink ---------- */

#define FAKE_BUF_CAP (16 * 1024)

struct fake_sink_state {
    char   up_buf[FAKE_BUF_CAP];
    size_t up_len;

    char   child_buf[FAKE_BUF_CAP];
    size_t child_len;

    enum fsm_event events[32];
    int            event_count;

    /* When non-zero, the next N calls to fake_send_child return
     * DISPATCH_SEND_STALE instead of OK. Used to simulate the upstream
     * having invalidated our session — without this hook, dispatch's
     * stale-recovery pathway is unreachable from a unit test. */
    int            stale_returns_remaining;

    /* When non-zero, the next N calls to fake_send_child return
     * DISPATCH_SEND_UPSTREAM_ERROR — a per-request upstream failure on
     * a still-usable transport (HTTP 5xx / truncated body). Used to
     * exercise the survive-and-surface-error path (🎯T17). */
    int            upstream_error_returns_remaining;

    /* When non-zero, the next N calls to fake_send_child return
     * DISPATCH_SEND_TIMEOUT. */
    int            timeout_returns_remaining;
};

static void fake_send_upstream(void *ctx, const void *bytes, size_t n) {
    struct fake_sink_state *s = ctx;
    if (s->up_len + n > FAKE_BUF_CAP) {
        return;
    }
    memcpy(s->up_buf + s->up_len, bytes, n);
    s->up_len += n;
}

static int fake_send_child(void *ctx, const void *bytes, size_t n) {
    struct fake_sink_state *s = ctx;
    if (s->stale_returns_remaining > 0) {
        s->stale_returns_remaining--;
        return DISPATCH_SEND_STALE;
    }
    if (s->upstream_error_returns_remaining > 0) {
        s->upstream_error_returns_remaining--;
        return DISPATCH_SEND_UPSTREAM_ERROR;
    }
    if (s->timeout_returns_remaining > 0) {
        s->timeout_returns_remaining--;
        return DISPATCH_SEND_TIMEOUT;
    }
    if (s->child_len + n > FAKE_BUF_CAP) {
        return DISPATCH_SEND_OK;
    }
    memcpy(s->child_buf + s->child_len, bytes, n);
    s->child_len += n;
    return DISPATCH_SEND_OK;
}

static void fake_emit_event(void *ctx, enum fsm_event ev) {
    struct fake_sink_state *s = ctx;
    if (s->event_count < (int)(sizeof(s->events) / sizeof(s->events[0]))) {
        s->events[s->event_count++] = ev;
    }
}

/* ---------- Parse helper ---------- */

static struct mcp_msg parse_or_die(const char *bytes) {
    struct mcp_msg m = {0};
    int rc = mcp_msg_parse(bytes, strlen(bytes), &m);
    if (rc != MCP_PARSE_OK) {
        fprintf(stderr, "parse_or_die: rc=%d for %s\n", rc, bytes);
        exit(99);
    }
    return m;
}

/* ---------- Tests ---------- */

/* Helper: drive the FSM into a target state via a scripted sequence
 * of events. Keeps tests readable. */
static void fsm_to_running(struct fsm *f) {
    fsm_init(f);
    fsm_step(f, FSM_EV_INITIALIZE_OK);
}

static void test_round_trip_running(void) {
    struct fsm f;
    fsm_to_running(&f);

    struct fake_sink_state sink_state = {0};
    struct dispatch_sink sink = {
        .send_upstream = fake_send_upstream,
        .send_child    = fake_send_child,
        .emit_event    = fake_emit_event,
        .ctx           = &sink_state,
    };

    struct dispatch *d = dispatch_new(&f, &sink);
    CHECK(d != NULL, "dispatch_new");

    /* Upstream sends a request. */
    struct mcp_msg req = parse_or_die(
        "{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"tools/call\","
        "\"params\":{\"name\":\"foo\"}}");
    dispatch_on_upstream(d, &req);
    CHECK(dispatch_in_flight(d) == 1, "in_flight incremented to 1");
    CHECK(sink_state.child_len > 0, "request forwarded to child");
    CHECK(sink_state.child_buf[sink_state.child_len - 1] == '\n',
          "newline appended");

    /* Child responds. */
    struct mcp_msg resp = parse_or_die(
        "{\"jsonrpc\":\"2.0\",\"id\":7,"
        "\"result\":{\"content\":[],\"isError\":false}}");
    dispatch_on_child(d, &resp);
    CHECK(dispatch_in_flight(d) == 0, "in_flight back to 0");
    CHECK(sink_state.up_len > 0, "response forwarded upstream");
    CHECK(sink_state.up_buf[sink_state.up_len - 1] == '\n',
          "newline appended to upstream");

    mcp_msg_free(&req);
    mcp_msg_free(&resp);
    dispatch_free(d);
}

static void test_queue_while_starting_drain_on_running(void) {
    struct fsm f;
    fsm_init(&f); /* state = STARTING */

    struct fake_sink_state sink_state = {0};
    struct dispatch_sink sink = {
        .send_upstream = fake_send_upstream,
        .send_child    = fake_send_child,
        .emit_event    = fake_emit_event,
        .ctx           = &sink_state,
    };
    struct dispatch *d = dispatch_new(&f, &sink);

    /* Upstream sends a request while we are STARTING. It must be
     * queued — nothing goes to the child yet. */
    struct mcp_msg req1 = parse_or_die(
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"ping\"}");
    dispatch_on_upstream(d, &req1);
    CHECK(sink_state.child_len == 0, "nothing sent to child during STARTING");

    /* Another one. */
    struct mcp_msg req2 = parse_or_die(
        "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/list\"}");
    dispatch_on_upstream(d, &req2);
    CHECK(sink_state.child_len == 0, "still nothing forwarded");

    /* FSM now transitions to RUNNING (initialize came back). The
     * event loop calls dispatch_on_state_change, which drains the
     * queue in FIFO order. */
    fsm_step(&f, FSM_EV_INITIALIZE_OK);
    dispatch_on_state_change(d, f.state);

    CHECK(sink_state.child_len > 0, "queue drained to child on RUNNING");
    /* Both messages should appear in order. */
    const char *ping = strstr(sink_state.child_buf, "ping");
    const char *list = strstr(sink_state.child_buf, "tools/list");
    CHECK(ping != NULL && list != NULL, "both queued messages forwarded");
    CHECK(ping < list, "FIFO order preserved");

    mcp_msg_free(&req1);
    mcp_msg_free(&req2);
    dispatch_free(d);
}

static void test_initialize_handshake_intercept(void) {
    /* The real protocol flow: FSM starts in STARTING, upstream sends
     * initialize, dispatch forwards it immediately (bypassing the
     * queue), child responds, dispatch emits INITIALIZE_OK, event
     * loop steps FSM to RUNNING. */
    struct fsm f;
    fsm_init(&f); /* STARTING */

    struct fake_sink_state sink_state = {0};
    struct dispatch_sink sink = {
        .send_upstream = fake_send_upstream,
        .send_child    = fake_send_child,
        .emit_event    = fake_emit_event,
        .ctx           = &sink_state,
    };
    struct dispatch *d = dispatch_new(&f, &sink);

    /* Initialize request from upstream while in STARTING. */
    struct mcp_msg req = parse_or_die(
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\","
        "\"params\":{\"protocolVersion\":\"2024-11-05\","
        "\"capabilities\":{},\"clientInfo\":{\"name\":\"x\",\"version\":\"y\"}}}");
    dispatch_on_upstream(d, &req);

    CHECK(sink_state.child_len > 0, "initialize forwarded during STARTING");
    CHECK(dispatch_in_flight(d) == 1, "in_flight=1 after request");
    CHECK(!dispatch_initialized(d), "not yet initialized");

    /* Child response arrives. */
    struct mcp_msg resp = parse_or_die(
        "{\"jsonrpc\":\"2.0\",\"id\":1,"
        "\"result\":{\"protocolVersion\":\"2024-11-05\","
        "\"serverInfo\":{\"name\":\"x\",\"version\":\"1\"},"
        "\"capabilities\":{}}}");
    dispatch_on_child(d, &resp);

    CHECK(dispatch_initialized(d), "initialized flag set");
    CHECK(dispatch_in_flight(d) == 0, "in_flight decremented");
    CHECK(sink_state.event_count == 1, "one event emitted");
    CHECK(sink_state.events[0] == FSM_EV_INITIALIZE_OK,
          "INITIALIZE_OK emitted");
    CHECK(sink_state.up_len > 0, "response forwarded upstream");

    /* Event loop would now step the FSM to RUNNING and call
     * dispatch_on_state_change, draining any queued messages. */
    fsm_step(&f, FSM_EV_INITIALIZE_OK);
    dispatch_on_state_change(d, f.state);

    /* A subsequent non-handshake request goes through the normal
     * RUNNING path. */
    struct mcp_msg req2 = parse_or_die(
        "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"ping\"}");
    struct mcp_msg resp2 = parse_or_die(
        "{\"jsonrpc\":\"2.0\",\"id\":2,\"result\":{}}");
    dispatch_on_upstream(d, &req2);
    dispatch_on_child(d, &resp2);
    CHECK(sink_state.event_count == 1, "no second INITIALIZE_OK");

    mcp_msg_free(&req);
    mcp_msg_free(&resp);
    mcp_msg_free(&req2);
    mcp_msg_free(&resp2);
    dispatch_free(d);
}

static void test_non_handshake_queued_in_starting(void) {
    /* Non-handshake messages must still queue while STARTING. */
    struct fsm f;
    fsm_init(&f);

    struct fake_sink_state sink_state = {0};
    struct dispatch_sink sink = {
        .send_upstream = fake_send_upstream,
        .send_child    = fake_send_child,
        .emit_event    = fake_emit_event,
        .ctx           = &sink_state,
    };
    struct dispatch *d = dispatch_new(&f, &sink);

    /* A random ping during STARTING should be queued, not forwarded. */
    struct mcp_msg ping = parse_or_die(
        "{\"jsonrpc\":\"2.0\",\"id\":99,\"method\":\"ping\"}");
    dispatch_on_upstream(d, &ping);
    CHECK(sink_state.child_len == 0, "ping queued during STARTING");

    mcp_msg_free(&ping);
    dispatch_free(d);
}

static void test_initialized_notification_passes_through(void) {
    /* notifications/initialized is part of the handshake and must
     * bypass the queue just like the initialize request. */
    struct fsm f;
    fsm_init(&f);

    struct fake_sink_state sink_state = {0};
    struct dispatch_sink sink = {
        .send_upstream = fake_send_upstream,
        .send_child    = fake_send_child,
        .emit_event    = fake_emit_event,
        .ctx           = &sink_state,
    };
    struct dispatch *d = dispatch_new(&f, &sink);

    struct mcp_msg n = parse_or_die(
        "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}");
    dispatch_on_upstream(d, &n);
    CHECK(sink_state.child_len > 0,
          "initialized notification forwarded during STARTING");
    /* Notifications have no id; in_flight must NOT be incremented. */
    CHECK(dispatch_in_flight(d) == 0, "notifications do not count as in-flight");

    mcp_msg_free(&n);
    dispatch_free(d);
}

static void test_initialize_failed_emitted(void) {
    struct fsm f;
    fsm_init(&f);
    fsm_step(&f, FSM_EV_INITIALIZE_OK); /* RUNNING */

    struct fake_sink_state sink_state = {0};
    struct dispatch_sink sink = {
        .send_upstream = fake_send_upstream,
        .send_child    = fake_send_child,
        .emit_event    = fake_emit_event,
        .ctx           = &sink_state,
    };
    struct dispatch *d = dispatch_new(&f, &sink);

    struct mcp_msg req = parse_or_die(
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\"}");
    dispatch_on_upstream(d, &req);

    struct mcp_msg err = parse_or_die(
        "{\"jsonrpc\":\"2.0\",\"id\":1,"
        "\"error\":{\"code\":-32000,\"message\":\"nope\"}}");
    CHECK(err.is_error, "parser tagged error response");
    dispatch_on_child(d, &err);

    CHECK(sink_state.event_count == 1, "one event emitted");
    CHECK(sink_state.events[0] == FSM_EV_INITIALIZE_FAILED,
          "INITIALIZE_FAILED emitted on error response");

    mcp_msg_free(&req);
    mcp_msg_free(&err);
    dispatch_free(d);
}

static void test_drain_emits_in_flight_zero(void) {
    struct fsm f;
    fsm_init(&f);
    fsm_step(&f, FSM_EV_INITIALIZE_OK); /* RUNNING */

    struct fake_sink_state sink_state = {0};
    struct dispatch_sink sink = {
        .send_upstream = fake_send_upstream,
        .send_child    = fake_send_child,
        .emit_event    = fake_emit_event,
        .ctx           = &sink_state,
    };
    struct dispatch *d = dispatch_new(&f, &sink);

    /* Simulate the initial initialize so the "initialized" flag is
     * set and subsequent responses don't trigger INITIALIZE_OK. */
    struct mcp_msg init_req = parse_or_die(
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\"}");
    struct mcp_msg init_resp = parse_or_die(
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{}}");
    dispatch_on_upstream(d, &init_req);
    dispatch_on_child(d, &init_resp);
    CHECK(dispatch_initialized(d), "initialized");

    /* Two in-flight requests. */
    struct mcp_msg req_a = parse_or_die(
        "{\"jsonrpc\":\"2.0\",\"id\":10,\"method\":\"tools/call\"}");
    struct mcp_msg req_b = parse_or_die(
        "{\"jsonrpc\":\"2.0\",\"id\":11,\"method\":\"tools/call\"}");
    dispatch_on_upstream(d, &req_a);
    dispatch_on_upstream(d, &req_b);
    CHECK(dispatch_in_flight(d) == 2, "in_flight=2");

    /* FSM: reload requested -> DRAINING. */
    fsm_step(&f, FSM_EV_RELOAD_REQUESTED);
    dispatch_on_state_change(d, f.state);

    /* Reset event recording so we can assert the next event cleanly. */
    int events_before = sink_state.event_count;

    /* First response comes back; in_flight now 1; no event yet. */
    struct mcp_msg resp_a = parse_or_die(
        "{\"jsonrpc\":\"2.0\",\"id\":10,\"result\":{}}");
    dispatch_on_child(d, &resp_a);
    CHECK(dispatch_in_flight(d) == 1, "in_flight=1 after first response");
    CHECK(sink_state.event_count == events_before,
          "no event yet");

    /* Second response — drops to zero, emit IN_FLIGHT_ZERO. */
    struct mcp_msg resp_b = parse_or_die(
        "{\"jsonrpc\":\"2.0\",\"id\":11,\"result\":{}}");
    dispatch_on_child(d, &resp_b);
    CHECK(dispatch_in_flight(d) == 0, "in_flight=0 after second response");
    CHECK(sink_state.event_count == events_before + 1,
          "one event after drain");
    CHECK(sink_state.events[events_before] == FSM_EV_IN_FLIGHT_ZERO,
          "IN_FLIGHT_ZERO emitted");

    mcp_msg_free(&init_req);
    mcp_msg_free(&init_resp);
    mcp_msg_free(&req_a);
    mcp_msg_free(&req_b);
    mcp_msg_free(&resp_a);
    mcp_msg_free(&resp_b);
    dispatch_free(d);
}

static void test_initialize_cached_on_first_sighting(void) {
    struct fsm f;
    fsm_init(&f);

    struct fake_sink_state sink_state = {0};
    struct dispatch_sink sink = {
        .send_upstream = fake_send_upstream,
        .send_child    = fake_send_child,
        .emit_event    = fake_emit_event,
        .ctx           = &sink_state,
    };
    struct dispatch *d = dispatch_new(&f, &sink);

    CHECK(!dispatch_has_cached_init(d), "nothing cached initially");

    struct mcp_msg req = parse_or_die(
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\","
        "\"params\":{\"protocolVersion\":\"2024-11-05\","
        "\"capabilities\":{},\"clientInfo\":{\"name\":\"x\",\"version\":\"y\"}}}");
    dispatch_on_upstream(d, &req);

    CHECK(dispatch_has_cached_init(d),
          "initialize cached after first upstream sighting");

    /* notifications/initialized also gets cached. */
    struct mcp_msg inited = parse_or_die(
        "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}");
    dispatch_on_upstream(d, &inited);

    /* Still cached, and also able to replay now. */
    CHECK(dispatch_has_cached_init(d), "still cached after initialized");

    mcp_msg_free(&req);
    mcp_msg_free(&inited);
    dispatch_free(d);
}

static void test_replay_sends_cached_bytes_to_child(void) {
    struct fsm f;
    fsm_init(&f);
    fsm_step(&f, FSM_EV_INITIALIZE_OK); /* RUNNING */

    struct fake_sink_state sink_state = {0};
    struct dispatch_sink sink = {
        .send_upstream = fake_send_upstream,
        .send_child    = fake_send_child,
        .emit_event    = fake_emit_event,
        .ctx           = &sink_state,
    };
    struct dispatch *d = dispatch_new(&f, &sink);

    /* Drive the first handshake so the init request is cached. */
    struct mcp_msg req = parse_or_die(
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\","
        "\"params\":{\"protocolVersion\":\"2024-11-05\","
        "\"capabilities\":{},\"clientInfo\":{\"name\":\"x\",\"version\":\"y\"}}}");
    struct mcp_msg resp = parse_or_die(
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{}}");
    struct mcp_msg inited = parse_or_die(
        "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}");
    dispatch_on_upstream(d, &req);
    dispatch_on_child(d, &resp);
    dispatch_on_upstream(d, &inited);

    /* Clear the sink state so we only observe the replay. */
    memset(&sink_state, 0, sizeof(sink_state));

    int rc = dispatch_replay_initialize(d);
    CHECK(rc == 1, "replay_initialize reported bytes sent");
    CHECK(sink_state.child_len > 0, "replay wrote to child");
    /* Should contain both the initialize request and the initialized
     * notification. */
    CHECK(strstr(sink_state.child_buf, "\"initialize\"") != NULL,
          "replay payload includes initialize");
    CHECK(strstr(sink_state.child_buf, "notifications/initialized") != NULL,
          "replay payload includes initialized notification");
    CHECK(dispatch_in_flight(d) == 1,
          "in_flight incremented by replay (initialize request)");

    mcp_msg_free(&req);
    mcp_msg_free(&resp);
    mcp_msg_free(&inited);
    dispatch_free(d);
}

static void test_replay_response_consumed_not_forwarded(void) {
    struct fsm f;
    fsm_init(&f);
    fsm_step(&f, FSM_EV_INITIALIZE_OK); /* RUNNING */

    struct fake_sink_state sink_state = {0};
    struct dispatch_sink sink = {
        .send_upstream = fake_send_upstream,
        .send_child    = fake_send_child,
        .emit_event    = fake_emit_event,
        .ctx           = &sink_state,
    };
    struct dispatch *d = dispatch_new(&f, &sink);

    /* Prime the cache via the first real handshake. */
    struct mcp_msg req = parse_or_die(
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\"}");
    struct mcp_msg first_resp = parse_or_die(
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{}}");
    dispatch_on_upstream(d, &req);
    dispatch_on_child(d, &first_resp);

    /* Reset recording so we only see replay-era activity. */
    memset(&sink_state, 0, sizeof(sink_state));

    /* Trigger the replay. */
    dispatch_replay_initialize(d);
    CHECK(dispatch_in_flight(d) == 1, "in_flight=1 after replay");

    /* The new child responds to the replayed initialize. */
    struct mcp_msg replay_resp = parse_or_die(
        "{\"jsonrpc\":\"2.0\",\"id\":1,"
        "\"result\":{\"serverInfo\":{\"name\":\"x\",\"version\":\"2\"}}}");
    dispatch_on_child(d, &replay_resp);

    /* The init response bytes themselves (the distinguishing
     * "serverInfo" marker) must NOT appear upstream — the agent
     * already has an initialize response from the first child. */
    sink_state.up_buf[sink_state.up_len < FAKE_BUF_CAP
                         ? sink_state.up_len : FAKE_BUF_CAP - 1] = '\0';
    CHECK(strstr(sink_state.up_buf, "serverInfo") == NULL,
          "replay response bytes NOT forwarded upstream");
    /* But three list_changed notifications MUST have been emitted
     * so the agent refetches tools / prompts / resources from the
     * new child. */
    CHECK(strstr(sink_state.up_buf, "notifications/tools/list_changed") != NULL,
          "tools/list_changed emitted on successful replay");
    CHECK(strstr(sink_state.up_buf, "notifications/prompts/list_changed") != NULL,
          "prompts/list_changed emitted on successful replay");
    CHECK(strstr(sink_state.up_buf, "notifications/resources/list_changed") != NULL,
          "resources/list_changed emitted on successful replay");

    CHECK(dispatch_in_flight(d) == 0, "in_flight decremented to 0");
    CHECK(sink_state.event_count == 1, "one event emitted by replay consume");
    CHECK(sink_state.events[0] == FSM_EV_INITIALIZE_OK,
          "INITIALIZE_OK emitted");

    /* After the replay completes, a subsequent real request/response
     * still flows normally upstream. */
    memset(&sink_state, 0, sizeof(sink_state));
    struct mcp_msg ping = parse_or_die(
        "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"ping\"}");
    struct mcp_msg pong = parse_or_die(
        "{\"jsonrpc\":\"2.0\",\"id\":2,\"result\":{}}");
    dispatch_on_upstream(d, &ping);
    dispatch_on_child(d, &pong);
    CHECK(sink_state.up_len > 0, "normal response still flows after replay");

    mcp_msg_free(&req);
    mcp_msg_free(&first_resp);
    mcp_msg_free(&replay_resp);
    mcp_msg_free(&ping);
    mcp_msg_free(&pong);
    dispatch_free(d);
}

static void test_replay_error_no_list_changed(void) {
    /* If the replayed initialize comes back as an error, the
     * wrapper must emit INITIALIZE_FAILED and must NOT emit any
     * list_changed notifications — there's no new surface to
     * refetch, the session is about to die. */
    struct fsm f;
    fsm_init(&f);
    fsm_step(&f, FSM_EV_INITIALIZE_OK); /* RUNNING */

    struct fake_sink_state sink_state = {0};
    struct dispatch_sink sink = {
        .send_upstream = fake_send_upstream,
        .send_child    = fake_send_child,
        .emit_event    = fake_emit_event,
        .ctx           = &sink_state,
    };
    struct dispatch *d = dispatch_new(&f, &sink);

    /* Prime the cache. */
    struct mcp_msg req = parse_or_die(
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\"}");
    struct mcp_msg first_resp = parse_or_die(
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{}}");
    dispatch_on_upstream(d, &req);
    dispatch_on_child(d, &first_resp);

    memset(&sink_state, 0, sizeof(sink_state));
    dispatch_replay_initialize(d);

    /* Error response on the replay. */
    struct mcp_msg err_resp = parse_or_die(
        "{\"jsonrpc\":\"2.0\",\"id\":1,"
        "\"error\":{\"code\":-32000,\"message\":\"child refused\"}}");
    dispatch_on_child(d, &err_resp);

    sink_state.up_buf[sink_state.up_len < FAKE_BUF_CAP
                         ? sink_state.up_len : FAKE_BUF_CAP - 1] = '\0';
    CHECK(strstr(sink_state.up_buf, "list_changed") == NULL,
          "no list_changed notifications on replay error");
    CHECK(sink_state.event_count == 1, "one event emitted");
    CHECK(sink_state.events[0] == FSM_EV_INITIALIZE_FAILED,
          "INITIALIZE_FAILED emitted");

    mcp_msg_free(&req);
    mcp_msg_free(&first_resp);
    mcp_msg_free(&err_resp);
    dispatch_free(d);
}

static void test_stale_send_requeues_and_triggers_reload(void) {
    /* When send_child returns STALE while RUNNING for an idempotent
     * read (here: tools/list), dispatch must:
     *   - undo the in-flight increment (the request never landed)
     *   - put the message bytes back in the queue
     *   - emit RELOAD_REQUESTED so the wrapper transitions through
     *     DRAINING -> SWAPPING and re-handshakes the upstream
     * After RUNNING is restored, the queued message drains under the
     * new session id without the agent ever seeing an error. */
    struct fsm f;
    fsm_init(&f);
    fsm_step(&f, FSM_EV_INITIALIZE_OK); /* RUNNING */

    struct fake_sink_state sink_state = {0};
    struct dispatch_sink sink = {
        .send_upstream = fake_send_upstream,
        .send_child    = fake_send_child,
        .emit_event    = fake_emit_event,
        .ctx           = &sink_state,
    };
    struct dispatch *d = dispatch_new(&f, &sink);

    /* Drive the first handshake so the cache is populated. */
    struct mcp_msg init_req = parse_or_die(
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\"}");
    struct mcp_msg init_resp = parse_or_die(
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{}}");
    dispatch_on_upstream(d, &init_req);
    dispatch_on_child(d, &init_resp);
    CHECK(dispatch_initialized(d), "initialized");

    memset(&sink_state, 0, sizeof(sink_state));

    /* Arm the fake sink to return STALE on the next send. */
    sink_state.stale_returns_remaining = 1;

    /* Upstream issues an idempotent tools/list — safe to replay. */
    struct mcp_msg req = parse_or_die(
        "{\"jsonrpc\":\"2.0\",\"id\":42,\"method\":\"tools/list\"}");
    dispatch_on_upstream(d, &req);

    /* The send was rejected → dispatch must not have left in_flight
     * incremented, must have queued the bytes, and must have emitted
     * RELOAD_REQUESTED. */
    CHECK(dispatch_in_flight(d) == 0,
          "in_flight rolled back after STALE");
    CHECK(sink_state.child_len == 0,
          "no bytes recorded as forwarded (the STALE attempt failed)");
    CHECK(sink_state.up_len == 0,
          "no error response surfaced for replay-safe method");
    CHECK(sink_state.event_count == 1, "one event emitted");
    CHECK(sink_state.events[0] == FSM_EV_RELOAD_REQUESTED,
          "RELOAD_REQUESTED emitted on STALE");

    /* Simulate the wrapper running the reload pathway: FSM moves
     * RUNNING -> DRAINING -> SWAPPING -> STARTING -> RUNNING.
     * dispatch_on_state_change(RUNNING) must drain the requeued
     * message. */
    fsm_step(&f, FSM_EV_RELOAD_REQUESTED); /* RUNNING -> DRAINING */
    fsm_step(&f, FSM_EV_IN_FLIGHT_ZERO);   /* DRAINING -> SWAPPING */
    fsm_step(&f, FSM_EV_TRANSPORT_STARTED); /* SWAPPING -> STARTING */
    CHECK(dispatch_replay_initialize(d) == 1, "handshake replayed");
    dispatch_on_child(d, &init_resp);      /* the new session's answer */
    fsm_step(&f, FSM_EV_INITIALIZE_OK);    /* STARTING -> RUNNING */
    dispatch_on_state_change(d, f.state);

    CHECK(strstr(sink_state.child_buf, "tools/list") != NULL,
          "queued tools/list drained to child after recovery");

    mcp_msg_free(&init_req);
    mcp_msg_free(&init_resp);
    mcp_msg_free(&req);
    dispatch_free(d);
}

static void test_stale_send_surfaces_error_for_side_effecting(void) {
    /* When send_child returns STALE for a side-effecting request
     * (tools/call, sampling/createMessage — anything not on the
     * replay-safe whitelist), dispatch must:
     *   - undo the in-flight increment
     *   - synthesise a structured -32002 error response to the agent
     *   - NOT queue the bytes for replay (no silent re-issue)
     *   - still emit RELOAD_REQUESTED so the next call lands cleanly
     * This is the at-most-once-delivery contract for tool calls under
     * upstream session loss. */
    struct fsm f;
    fsm_init(&f);
    fsm_step(&f, FSM_EV_INITIALIZE_OK);

    struct fake_sink_state sink_state = {0};
    struct dispatch_sink sink = {
        .send_upstream = fake_send_upstream,
        .send_child    = fake_send_child,
        .emit_event    = fake_emit_event,
        .ctx           = &sink_state,
    };
    struct dispatch *d = dispatch_new(&f, &sink);

    struct mcp_msg init_req = parse_or_die(
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\"}");
    struct mcp_msg init_resp = parse_or_die(
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{}}");
    dispatch_on_upstream(d, &init_req);
    dispatch_on_child(d, &init_resp);

    memset(&sink_state, 0, sizeof(sink_state));
    sink_state.stale_returns_remaining = 1;

    struct mcp_msg req = parse_or_die(
        "{\"jsonrpc\":\"2.0\",\"id\":42,\"method\":\"tools/call\","
        "\"params\":{\"name\":\"launch_app\"}}");
    dispatch_on_upstream(d, &req);

    CHECK(dispatch_in_flight(d) == 0,
          "in_flight rolled back after STALE");
    sink_state.up_buf[sink_state.up_len < FAKE_BUF_CAP
                          ? sink_state.up_len : FAKE_BUF_CAP - 1] = '\0';
    CHECK(strstr(sink_state.up_buf, "\"id\":42") != NULL,
          "error response carries the original request id");
    CHECK(strstr(sink_state.up_buf, "\"error\"") != NULL,
          "structured error surfaced to agent");
    CHECK(strstr(sink_state.up_buf, "-32002") != NULL,
          "session-reset error code present");
    CHECK(sink_state.event_count == 1, "RELOAD_REQUESTED still emitted");
    CHECK(sink_state.events[0] == FSM_EV_RELOAD_REQUESTED,
          "cycle is still triggered for next-call recovery");

    /* Run the cycle and confirm the side-effecting call is NOT
     * replayed to the new child. */
    sink_state.child_len = 0;
    fsm_step(&f, FSM_EV_RELOAD_REQUESTED);
    fsm_step(&f, FSM_EV_IN_FLIGHT_ZERO);
    fsm_step(&f, FSM_EV_TRANSPORT_STARTED);
    fsm_step(&f, FSM_EV_INITIALIZE_OK);
    dispatch_on_state_change(d, f.state);
    CHECK(strstr(sink_state.child_buf, "tools/call") == NULL,
          "side-effecting call NOT silently replayed after cycle");

    mcp_msg_free(&init_req);
    mcp_msg_free(&init_resp);
    mcp_msg_free(&req);
    dispatch_free(d);
}

static void test_upstream_error_surfaces_error_and_survives(void) {
    /* When send_child returns DISPATCH_SEND_UPSTREAM_ERROR for a
     * request (e.g. the HTTP backend answered 503, or reset the body
     * mid-stream), dispatch must:
     *   - undo the in-flight increment
     *   - synthesise a structured -32003 error carrying the request id
     *   - emit NO FSM event (no reload, no exit) so the wrapper stays
     *     alive and keeps serving the same session. 🎯T17. */
    struct fsm f;
    fsm_init(&f);
    fsm_step(&f, FSM_EV_INITIALIZE_OK);

    struct fake_sink_state sink_state = {0};
    struct dispatch_sink sink = {
        .send_upstream = fake_send_upstream,
        .send_child    = fake_send_child,
        .emit_event    = fake_emit_event,
        .ctx           = &sink_state,
    };
    struct dispatch *d = dispatch_new(&f, &sink);

    struct mcp_msg init_req = parse_or_die(
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\"}");
    struct mcp_msg init_resp = parse_or_die(
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{}}");
    dispatch_on_upstream(d, &init_req);
    dispatch_on_child(d, &init_resp);

    memset(&sink_state, 0, sizeof(sink_state));
    sink_state.upstream_error_returns_remaining = 1;

    struct mcp_msg req = parse_or_die(
        "{\"jsonrpc\":\"2.0\",\"id\":77,\"method\":\"tools/call\","
        "\"params\":{\"name\":\"do_thing\"}}");
    dispatch_on_upstream(d, &req);

    CHECK(dispatch_in_flight(d) == 0,
          "in_flight rolled back after upstream error");
    sink_state.up_buf[sink_state.up_len < FAKE_BUF_CAP
                          ? sink_state.up_len : FAKE_BUF_CAP - 1] = '\0';
    CHECK(strstr(sink_state.up_buf, "\"id\":77") != NULL,
          "error response carries the original request id");
    CHECK(strstr(sink_state.up_buf, "\"error\"") != NULL,
          "structured error surfaced to agent");
    CHECK(strstr(sink_state.up_buf, "-32003") != NULL,
          "upstream-request-failed error code present");
    CHECK(sink_state.event_count == 0,
          "no FSM event emitted — wrapper survives (no reload, no exit)");

    mcp_msg_free(&init_req);
    mcp_msg_free(&init_resp);
    mcp_msg_free(&req);
    dispatch_free(d);
}

static void test_replay_noop_without_cache(void) {
    struct fsm f;
    fsm_init(&f);

    struct fake_sink_state sink_state = {0};
    struct dispatch_sink sink = {
        .send_upstream = fake_send_upstream,
        .send_child    = fake_send_child,
        .emit_event    = fake_emit_event,
        .ctx           = &sink_state,
    };
    struct dispatch *d = dispatch_new(&f, &sink);

    int rc = dispatch_replay_initialize(d);
    CHECK(rc == 0, "replay_initialize returns 0 with empty cache");
    CHECK(sink_state.child_len == 0, "no bytes sent");
    CHECK(sink_state.event_count == 0, "no events emitted");

    dispatch_free(d);
}

/* 🎯T21. Requests outstanding against a backend that is going away
 * must be answered, addressed to their own ids, and the in-flight
 * bookkeeping must return to zero — otherwise the next drain waits
 * on a count that can never reach zero and the session is dead. */
static void test_settle_answers_abandoned_requests(void) {
    struct fsm f;
    fsm_to_running(&f);

    struct fake_sink_state sink_state = {0};
    struct dispatch_sink sink = {
        .send_upstream = fake_send_upstream,
        .send_child    = fake_send_child,
        .emit_event    = fake_emit_event,
        .ctx           = &sink_state,
    };
    struct dispatch *d = dispatch_new(&f, &sink);
    CHECK(d != NULL, "dispatch_new");

    /* Two outstanding requests: one integer id, one string id. */
    struct mcp_msg r1 = parse_or_die(
        "{\"jsonrpc\":\"2.0\",\"id\":11,\"method\":\"tools/call\","
        "\"params\":{\"name\":\"slow\"}}");
    struct mcp_msg r2 = parse_or_die(
        "{\"jsonrpc\":\"2.0\",\"id\":\"abc\",\"method\":\"tools/list\"}");
    dispatch_on_upstream(d, &r1);
    dispatch_on_upstream(d, &r2);
    CHECK(dispatch_in_flight(d) == 2, "two requests in flight");

    sink_state.up_len = 0;
    dispatch_settle_in_flight(d, "mcpbridge: backend cycled during call");

    CHECK(dispatch_in_flight(d) == 0,
          "in_flight reset to zero after settling");
    CHECK(strstr(sink_state.up_buf, "\"id\":11") != NULL,
          "error response addressed to the integer id");
    CHECK(strstr(sink_state.up_buf, "\"id\":\"abc\"") != NULL,
          "error response addressed to the string id");
    CHECK(strstr(sink_state.up_buf, "\"error\"") != NULL,
          "responses are JSON-RPC errors");

    /* The whole point: a subsequent drain must be able to finish. */
    sink_state.event_count = 0;
    fsm_step(&f, FSM_EV_RELOAD_REQUESTED);
    dispatch_on_state_change(d, f.state);
    int saw_zero = 0;
    for (int i = 0; i < sink_state.event_count; i++) {
        if (sink_state.events[i] == FSM_EV_IN_FLIGHT_ZERO) {
            saw_zero = 1;
        }
    }
    CHECK(saw_zero, "a later drain reaches IN_FLIGHT_ZERO");

    mcp_msg_free(&r1);
    mcp_msg_free(&r2);
    dispatch_free(d);
}

/* Settling with nothing outstanding must be silent and harmless —
 * it runs on every swap, including the orderly ones. */
/* 🎯T51. The first child response used to decrement in_flight and
 * leave the initialize id on the outstanding list, so the next
 * settle wrote a second answer for an id the agent already has. */
static void test_initialize_id_is_not_settled_again(void) {
    struct fsm fsm;
    fsm_init(&fsm);
    struct fake_sink_state sink_state = {0};
    struct dispatch_sink sink = {
        .send_upstream = fake_send_upstream,
        .send_child    = fake_send_child,
        .emit_event    = fake_emit_event,
        .ctx           = &sink_state,
    };
    struct dispatch *d = dispatch_new(&fsm, &sink);
    struct mcp_msg req = parse_or_die(
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{}}");
    struct mcp_msg resp = parse_or_die(
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{\"protocolVersion\":\"2025-11-25\"}}");
    dispatch_on_upstream(d, &req);
    dispatch_on_child(d, &resp);
    CHECK(dispatch_initialized(d) == 1, "handshake completed");
    CHECK(dispatch_in_flight(d) == 0, "count is zero");
    sink_state.up_len = 0;
    dispatch_settle_in_flight(d, "reload");
    sink_state.up_buf[sink_state.up_len < FAKE_BUF_CAP
                          ? sink_state.up_len : FAKE_BUF_CAP - 1] = '\0';
    CHECK(strstr(sink_state.up_buf, "\"id\":1") == NULL,
          "settle must not answer initialize a second time");

    /* A later response still removes its own id. */
    fsm_step(&fsm, FSM_EV_INITIALIZE_OK);
    struct mcp_msg later = parse_or_die(
        "{\"jsonrpc\":\"2.0\",\"id\":8,\"method\":\"tools/list\"}");
    struct mcp_msg later_resp = parse_or_die(
        "{\"jsonrpc\":\"2.0\",\"id\":8,\"result\":{}}");
    dispatch_on_upstream(d, &later);
    CHECK(dispatch_in_flight(d) == 1, "later request counted");
    dispatch_on_child(d, &later_resp);
    CHECK(dispatch_in_flight(d) == 0, "later response removed its id");

    /* Replay counts an initialize with no list node. Settle must
     * still clear that count (🎯T21). */
    dispatch_replay_initialize(d);
    CHECK(dispatch_in_flight(d) == 1, "replay counted without a list node");
    dispatch_settle_in_flight(d, "reload");
    CHECK(dispatch_in_flight(d) == 0, "settle clears the replay count");

    mcp_msg_free(&req);
    mcp_msg_free(&resp);
    mcp_msg_free(&later);
    mcp_msg_free(&later_resp);
    dispatch_free(d);
}

static void test_settle_noop_when_idle(void) {
    struct fsm f;
    fsm_to_running(&f);

    struct fake_sink_state sink_state = {0};
    struct dispatch_sink sink = {
        .send_upstream = fake_send_upstream,
        .send_child    = fake_send_child,
        .emit_event    = fake_emit_event,
        .ctx           = &sink_state,
    };
    struct dispatch *d = dispatch_new(&f, &sink);

    dispatch_settle_in_flight(d, NULL);
    CHECK(sink_state.up_len == 0, "no bytes sent upstream when idle");
    CHECK(dispatch_in_flight(d) == 0, "in_flight still zero");

    dispatch_free(d);
}

/* ---------- Exactly one answer per request id ---------- */

/* Count the newline-terminated lines in the upstream buffer that
 * carry `needle` (an `"id":N` fragment). */
static int count_up_lines(const struct fake_sink_state *s, const char *needle) {
    int n = 0;
    size_t start = 0;
    size_t nlen = strlen(needle);
    for (size_t i = 0; i < s->up_len; i++) {
        if (s->up_buf[i] != '\n') {
            continue;
        }
        for (size_t j = start; j + nlen <= i; j++) {
            if (memcmp(s->up_buf + j, needle, nlen) == 0) {
                n++;
                break;
            }
        }
        start = i + 1;
    }
    return n;
}

static struct dispatch_sink sink_for(struct fake_sink_state *state) {
    struct dispatch_sink sink = {
        .send_upstream = fake_send_upstream,
        .send_child    = fake_send_child,
        .emit_event    = fake_emit_event,
        .ctx           = state,
    };
    return sink;
}

/* Every way a send can fail answers the request once and takes it off
 * the in-flight list, so the settle at the next backend swap has
 * nothing left to answer. The refused (upstream error) case used to
 * decrement the count and leave the id listed: the agent then got a
 * second, contradictory answer for it at the next reload. */
static void test_failed_send_is_answered_exactly_once(void) {
    enum { STALE, UPSTREAM_ERROR, TIMEOUT, NKINDS };
    static const char *const label[NKINDS] = {
        "stale", "upstream error", "timeout" };
    static const char *const code[NKINDS] = {
        "-32002", "-32003", "-32001" };
    for (int kind = 0; kind < NKINDS; kind++) {
        struct fsm f;
        fsm_to_running(&f);
        struct fake_sink_state st = {0};
        struct dispatch_sink sink = sink_for(&st);
        struct dispatch *d = dispatch_new(&f, &sink);

        /* A healthy call stays outstanding throughout, so the settle
         * has real work and the failed id would stand out beside it. */
        struct mcp_msg ok = parse_or_die(
            "{\"jsonrpc\":\"2.0\",\"id\":40,\"method\":\"tools/call\","
            "\"params\":{\"name\":\"slow\"}}");
        dispatch_on_upstream(d, &ok);
        mcp_msg_free(&ok);

        if (kind == STALE)          st.stale_returns_remaining = 1;
        if (kind == UPSTREAM_ERROR) st.upstream_error_returns_remaining = 1;
        if (kind == TIMEOUT)        st.timeout_returns_remaining = 1;
        struct mcp_msg bad = parse_or_die(
            "{\"jsonrpc\":\"2.0\",\"id\":41,\"method\":\"tools/call\","
            "\"params\":{\"name\":\"refused\"}}");
        dispatch_on_upstream(d, &bad);
        mcp_msg_free(&bad);

        char msg[128];
        snprintf(msg, sizeof(msg), "%s: the failed call is answered once", label[kind]);
        CHECK(count_up_lines(&st, "\"id\":41") == 1, msg);
        st.up_buf[st.up_len < FAKE_BUF_CAP ? st.up_len : FAKE_BUF_CAP - 1] = '\0';
        snprintf(msg, sizeof(msg), "%s: with its own error code", label[kind]);
        CHECK(strstr(st.up_buf, code[kind]) != NULL, msg);
        snprintf(msg, sizeof(msg), "%s: only the healthy call is still in flight", label[kind]);
        CHECK(dispatch_in_flight(d) == 1, msg);

        /* The backend is swapped (a reload). */
        dispatch_settle_in_flight(d, NULL);
        snprintf(msg, sizeof(msg), "%s: the settle does not answer the failed call again", label[kind]);
        CHECK(count_up_lines(&st, "\"id\":41") == 1, msg);
        snprintf(msg, sizeof(msg), "%s: the settle answers the healthy call once", label[kind]);
        CHECK(count_up_lines(&st, "\"id\":40") == 1, msg);
        CHECK(dispatch_in_flight(d) == 0, "nothing in flight after the settle");

        /* A second settle (another reload) is silent. */
        size_t before = st.up_len;
        dispatch_settle_in_flight(d, NULL);
        CHECK(st.up_len == before, "a second settle answers nothing");
        dispatch_free(d);
    }
}

/* A request queued during a reload is tracked like any other when the
 * queue drains: if its send is refused it is answered (the drain used
 * to ignore the send result, so the agent waited forever), and if it is
 * sent it is in flight and settled if the backend goes away. */
static void test_drained_request_is_tracked_and_answered(void) {
    struct fsm f;
    fsm_init(&f); /* STARTING: requests queue */
    struct fake_sink_state st = {0};
    struct dispatch_sink sink = sink_for(&st);
    struct dispatch *d = dispatch_new(&f, &sink);

    struct mcp_msg a = parse_or_die(
        "{\"jsonrpc\":\"2.0\",\"id\":51,\"method\":\"tools/list\"}");
    struct mcp_msg b = parse_or_die(
        "{\"jsonrpc\":\"2.0\",\"id\":52,\"method\":\"tools/call\","
        "\"params\":{\"name\":\"x\"}}");
    dispatch_on_upstream(d, &a);
    dispatch_on_upstream(d, &b);
    mcp_msg_free(&a);
    mcp_msg_free(&b);
    CHECK(dispatch_in_flight(d) == 0, "queued requests are not in flight yet");
    CHECK(st.child_len == 0, "nothing sent while starting");

    /* The backend comes up; the first drained send is refused. */
    st.upstream_error_returns_remaining = 1;
    fsm_step(&f, FSM_EV_INITIALIZE_OK);
    dispatch_on_state_change(d, FSM_RUNNING);

    CHECK(count_up_lines(&st, "\"id\":51") == 1,
          "a queued request whose send is refused is answered");
    CHECK(count_up_lines(&st, "\"id\":52") == 0,
          "the queued request that was sent awaits its real answer");
    CHECK(dispatch_in_flight(d) == 1, "the sent request is in flight");

    dispatch_settle_in_flight(d, NULL);
    CHECK(count_up_lines(&st, "\"id\":51") == 1, "still one answer for the refused request");
    CHECK(count_up_lines(&st, "\"id\":52") == 1, "the abandoned request is settled once");
    dispatch_free(d);
}

/* ---------- Session recovery: a model of the whole loop ----------
 *
 * The tests above use a sink that records events without acting on
 * them. Session recovery is a loop through the FSM, the swap, the
 * backend and the agent, so these tests run all four: a sink that
 * steps the real FSM the way main.c does, a swap that replays the
 * handshake, a scripted backend, and an agent that answers every
 * list_changed with the matching list request, as a real MCP client
 * does. What they check is counted by the model, not read off logs. */

#define LIVE_UP_CAP   (256 * 1024)
#define LIVE_MAX_IDS  4096

struct live {
    struct fsm       f;
    struct dispatch *d;

    /* Backend script. A method named here is refused as stale while
     * its budget lasts (-1: always). */
    const char *refuse_method;
    int         refuse_budget;
    /* Fuzz: refuse any request with this chance in 256, while
     * refusals_left lasts. */
    int         refuse_chance;
    int         refusals_left;
    unsigned    rng;
    int         fail_initialize;   /* next N initializes fail (5xx) */

    /* Backend state and counters. */
    int  has_session;
    int  initializes;        /* initialize requests accepted */
    int  first_init_seen;
    int  sends;              /* non-handshake messages received */
    int  refusals;           /* of those, refused as stale */
    int  sessionless_sends;  /* of those, sent with no session */
    int  accepted_ids[LIVE_MAX_IDS];
    int  accepted_count;
    int  delivered;          /* accepted_ids answered so far */

    /* Agent. */
    int  reactive;
    int  next_id;
    int  agent_messages;     /* every message the agent sent */
    int  list_changed;       /* list_changed notifications received */
    int  answers[LIVE_MAX_IDS];   /* responses seen, by id */
    int  errors[LIVE_MAX_IDS];    /* of those, errors */
    char pending[64][160];        /* reactive messages to send */
    int  pending_count;

    char   up[LIVE_UP_CAP];
    size_t up_len;
    size_t up_seen;
    int    events_swallowed;
};

static void live_send_upstream(void *ctx, const void *bytes, size_t n) {
    struct live *l = ctx;
    if (l->up_len + n <= LIVE_UP_CAP) {
        memcpy(l->up + l->up_len, bytes, n);
        l->up_len += n;
    }
}

static unsigned live_rand(struct live *l) {
    l->rng = l->rng * 1103515245u + 12345u;
    return (l->rng >> 16) & 0xff;
}

static int live_send_child(void *ctx, const void *bytes, size_t n) {
    struct live *l = ctx;
    struct mcp_msg m = {0};
    if (mcp_msg_parse(bytes, n > 0 ? n - 1 : 0, &m) != MCP_PARSE_OK) {
        return DISPATCH_SEND_OK;
    }
    int rc = DISPATCH_SEND_OK;
    if (mcp_msg_is_request(&m, "initialize")) {
        if (l->fail_initialize > 0) {
            l->fail_initialize--;
            rc = DISPATCH_SEND_UPSTREAM_ERROR;
        } else {
            l->has_session = 1;
            l->initializes++;
        }
    } else if (mcp_msg_is_notification(&m, "notifications/initialized")) {
        /* accepted */
    } else {
        l->sends++;
        int refuse = 0;
        if (l->refuse_method != NULL && m.method != NULL
            && strcmp(m.method, l->refuse_method) == 0
            && l->refuse_budget != 0) {
            refuse = 1;
            if (l->refuse_budget > 0) l->refuse_budget--;
        }
        if (!refuse && l->refusals_left > 0
            && (int)live_rand(l) < l->refuse_chance) {
            refuse = 1;
            l->refusals_left--;
        }
        if (!l->has_session) {
            /* What the wedge looked like: a request with no session id,
             * which a real backend answers with a plain 400. */
            l->sessionless_sends++;
            rc = DISPATCH_SEND_UPSTREAM_ERROR;
        } else if (refuse) {
            l->refusals++;
            l->has_session = 0;   /* the transport drops the id */
            rc = DISPATCH_SEND_STALE;
        } else if (m.kind == MCP_KIND_REQUEST && m.id.tag == MCP_ID_INT
                   && l->accepted_count < LIVE_MAX_IDS) {
            l->accepted_ids[l->accepted_count++] = (int)m.id.v.i;
        }
    }
    mcp_msg_free(&m);
    return rc;
}

/* What main.c's sink_emit_event does: step the FSM, tell dispatch. */
static void live_emit_event(void *ctx, enum fsm_event ev) {
    struct live *l = ctx;
    enum fsm_state old = l->f.state;
    enum fsm_state now = fsm_step(&l->f, ev);
    if (now != old) {
        dispatch_on_state_change(l->d, now);
    } else {
        l->events_swallowed++;
    }
}

static void live_agent_send(struct live *l, const char *json) {
    struct mcp_msg m = parse_or_die(json);
    l->agent_messages++;
    dispatch_on_upstream(l->d, &m);
    mcp_msg_free(&m);
}

/* The agent sends a request for `method` with a fresh id; returns it. */
static int live_request(struct live *l, const char *method) {
    char json[160];
    int id = l->next_id++;
    snprintf(json, sizeof(json),
             "{\"jsonrpc\":\"2.0\",\"id\":%d,\"method\":\"%s\"}", id, method);
    live_agent_send(l, json);
    return id;
}

/* What main.c's perform_swap does. */
static void live_swap(struct live *l) {
    dispatch_settle_in_flight(l->d, NULL);
    l->has_session = 0;                      /* transport_stop/start */
    live_emit_event(l, FSM_EV_TRANSPORT_STARTED);
    int rc = dispatch_replay_initialize(l->d);
    if (rc < 0) {
        live_emit_event(l, FSM_EV_INITIALIZE_OK);
        return;
    }
    struct mcp_msg resp = parse_or_die(
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{}}");
    dispatch_on_child(l->d, &resp);
    mcp_msg_free(&resp);
}

/* The agent reads what the wrapper wrote: count answers, and queue a
 * list request for each list_changed when reactive. */
static void live_agent_read(struct live *l) {
    while (l->up_seen < l->up_len) {
        char *nl = memchr(l->up + l->up_seen, '\n', l->up_len - l->up_seen);
        if (nl == NULL) {
            break;
        }
        size_t len = (size_t)(nl - (l->up + l->up_seen));
        struct mcp_msg m = {0};
        if (mcp_msg_parse(l->up + l->up_seen, len, &m) == MCP_PARSE_OK) {
            if (m.kind == MCP_KIND_RESPONSE && m.id.tag == MCP_ID_INT
                && m.id.v.i >= 0 && m.id.v.i < LIVE_MAX_IDS) {
                l->answers[m.id.v.i]++;
                if (m.is_error) l->errors[m.id.v.i]++;
            } else if (m.kind == MCP_KIND_NOTIFICATION && m.method != NULL
                       && strstr(m.method, "/list_changed") != NULL) {
                l->list_changed++;
                char kind[32] = "";
                sscanf(m.method, "notifications/%31[^/]", kind);
                if (l->reactive && l->pending_count < 64) {
                    snprintf(l->pending[l->pending_count++],
                             sizeof(l->pending[0]), "%s/list", kind);
                }
            }
        }
        mcp_msg_free(&m);
        l->up_seen += len + 1;
    }
}

/* Run until nothing is left to do. Returns 0 if it did not settle
 * within `max_steps`: a loop. */
static int live_settle(struct live *l, int max_steps) {
    for (int step = 0; step < max_steps; step++) {
        int busy = 0;
        if (l->f.state == FSM_SWAPPING) {
            live_swap(l);
            busy = 1;
        }
        while (l->delivered < l->accepted_count) {
            char json[96];
            snprintf(json, sizeof(json),
                     "{\"jsonrpc\":\"2.0\",\"id\":%d,\"result\":{}}",
                     l->accepted_ids[l->delivered++]);
            struct mcp_msg resp = parse_or_die(json);
            dispatch_on_child(l->d, &resp);
            mcp_msg_free(&resp);
            busy = 1;
        }
        live_agent_read(l);
        if (l->pending_count > 0) {
            char methods[64][160];
            int n = l->pending_count;
            memcpy(methods, l->pending, sizeof(methods));
            l->pending_count = 0;
            for (int i = 0; i < n; i++) {
                live_request(l, methods[i]);
            }
            busy = 1;
        }
        if (!busy) {
            return 1;
        }
    }
    return 0;
}

static struct live *live_new(int reactive) {
    struct live *l = calloc(1, sizeof(*l));
    l->reactive = reactive;
    l->next_id  = 2;
    l->rng      = 1;
    fsm_init(&l->f);
    struct dispatch_sink sink = {
        .send_upstream = live_send_upstream,
        .send_child    = live_send_child,
        .emit_event    = live_emit_event,
        .ctx           = l,
    };
    l->d = dispatch_new(&l->f, &sink);
    /* The first handshake, as the agent drives it. */
    live_agent_send(l,
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\"}");
    struct mcp_msg resp = parse_or_die(
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{}}");
    dispatch_on_child(l->d, &resp);
    mcp_msg_free(&resp);
    live_agent_send(l,
        "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}");
    live_agent_read(l);
    l->agent_messages = 0;
    return l;
}

static void live_free(struct live *l) {
    dispatch_free(l->d);
    free(l);
}

/* The invariants, checked after every scenario. `what` names it. */
static void live_check_invariants(struct live *l, const char *what) {
    char msg[200];
    int reinits = l->initializes - 1;
    snprintf(msg, sizeof(msg), "%s: at most one re-initialise per agent "
             "message (%d for %d)", what, reinits, l->agent_messages);
    CHECK(reinits <= l->agent_messages, msg);
    snprintf(msg, sizeof(msg), "%s: a message is sent at most twice "
             "(%d sends for %d)", what, l->sends, l->agent_messages);
    CHECK(l->sends <= 2 * l->agent_messages, msg);
    snprintf(msg, sizeof(msg), "%s: nothing is sent without a session "
             "(%d)", what, l->sessionless_sends);
    CHECK(l->sessionless_sends == 0, msg);
    snprintf(msg, sizeof(msg), "%s: at most one announcement per stale "
             "refusal (%d list_changed, %d refusals)", what,
             l->list_changed, l->refusals);
    CHECK(l->list_changed <= 3 * l->refusals, msg);
    int bad = 0;
    for (int id = 2; id < l->next_id; id++) {
        if (l->answers[id] != 1) bad++;
    }
    snprintf(msg, sizeof(msg), "%s: every request is answered exactly "
             "once (%d of %d are not)", what, bad, l->next_id - 2);
    CHECK(bad == 0, msg);
    CHECK(dispatch_in_flight(l->d) == 0, "nothing left in flight");
    CHECK(l->f.state == FSM_RUNNING, "the wrapper is RUNNING, not failed");
}

/* A backend that refuses one method as stale whatever the session,
 * against an agent that answers every list_changed. The old rule
 * (announce on every re-initialise) never ends here: tools/list is
 * refused, re-initialise, announce, the agent asks for the lists, and
 * tools/list is refused again. Interleaving a method that does work
 * (prompts/list) is what kept "only if the last session had answered"
 * looping too, so the agent sends those. */
static void test_recovery_always_refused_never_loops(void) {
    struct live *l = live_new(1 /* reactive */);
    l->refuse_method = "tools/list";
    l->refuse_budget = -1;
    int ids[12];
    for (int round = 0; round < 4; round++) {
        ids[round * 3]     = live_request(l, "prompts/list");
        ids[round * 3 + 1] = live_request(l, "tools/list");
        ids[round * 3 + 2] = live_request(l, "resources/list");
        CHECK(live_settle(l, 1000), "always refused: settles (no loop)");
    }
    live_check_invariants(l, "always refused");
    CHECK(l->list_changed == 0,
          "a refusal that survives a re-initialise announces nothing");
    for (int round = 0; round < 4; round++) {
        CHECK(l->errors[ids[round * 3]] == 0
              && l->errors[ids[round * 3 + 2]] == 0,
              "the methods the backend accepts are answered for real");
        CHECK(l->errors[ids[round * 3 + 1]] == 1,
              "the refused method is answered with an error");
    }
    CHECK(l->next_id - 2 == 12, "the agent was provoked into no extra request");
    live_free(l);
}

/* A real session loss: refused once, accepted on the new session. One
 * re-initialise, one announcement, and the reactive agent's three list
 * requests end it. */
static void test_recovery_real_loss_announces_once(void) {
    struct live *l = live_new(1);
    l->refuse_method = "tools/list";
    l->refuse_budget = 1;
    int id = live_request(l, "tools/list");
    CHECK(live_settle(l, 1000), "real loss: settles");
    live_check_invariants(l, "real loss");
    CHECK(l->initializes == 2, "one re-initialise");
    CHECK(l->errors[id] == 0, "the replayed request gets its real answer");
    CHECK(l->list_changed == 3, "one announcement: three list_changed");
    CHECK(l->next_id - 2 == 4, "and the agent's three list requests");
    live_free(l);
}

/* Refused, re-initialised, refused again, then healthy: the wedge. The
 * first request ends with an error and there is no session; the next
 * request must get one before it is sent, and succeed. */
static void test_recovery_after_second_refusal(void) {
    struct live *l = live_new(1);
    l->refuse_method = "tools/list";
    l->refuse_budget = 2;
    int first = live_request(l, "tools/list");
    CHECK(live_settle(l, 1000), "flap: settles");
    CHECK(l->errors[first] == 1, "the twice-refused request is an error");
    CHECK(l->initializes == 2, "one re-initialise for it, not two");
    int later[4];
    for (int i = 0; i < 4; i++) {
        later[i] = live_request(l, i % 2 ? "tools/call" : "tools/list");
        CHECK(live_settle(l, 1000), "flap: settles");
    }
    live_check_invariants(l, "flap");
    for (int i = 0; i < 4; i++) {
        CHECK(l->errors[later[i]] == 0, "every later request succeeds");
    }
    CHECK(l->initializes == 3, "the next request re-initialised once more");
    CHECK(l->list_changed == 0, "nothing announced: the refusal was not a session loss");
    live_free(l);
}

/* A side-effecting call is never replayed. Refused as stale it is
 * answered with an error and the session is re-made at once; the
 * agent's retry is then accepted, and that is when the change is
 * announced. A backend that refuses every call announces nothing. */
static void test_recovery_side_effecting_call(void) {
    struct live *l = live_new(1);
    l->refuse_method = "tools/call";
    l->refuse_budget = 1;
    int call = live_request(l, "tools/call");
    CHECK(live_settle(l, 1000), "call: settles");
    CHECK(l->errors[call] == 1, "the refused call is an error, not replayed");
    CHECK(l->sends == 1, "it reached the backend once");
    CHECK(l->initializes == 2, "the session is re-made without waiting");
    CHECK(l->list_changed == 0, "nothing announced yet");
    int retry = live_request(l, "tools/call");
    CHECK(live_settle(l, 1000), "call: settles");
    CHECK(l->errors[retry] == 0, "the retry succeeds");
    CHECK(l->list_changed == 3, "its acceptance is announced once");
    live_check_invariants(l, "call");
    live_free(l);

    l = live_new(1);
    l->refuse_method = "tools/call";
    l->refuse_budget = -1;
    for (int i = 0; i < 6; i++) {
        live_request(l, "tools/call");
        live_request(l, "ping");
        CHECK(live_settle(l, 1000), "call always refused: settles");
    }
    live_check_invariants(l, "call always refused");
    CHECK(l->list_changed == 0, "call always refused: nothing announced");
    live_free(l);
}

/* The handshake of a re-initialise fails (backend down). The waiting
 * request is answered, the wrapper stays up with no session, and the
 * next request re-initialises. It used to be sent with no session. */
static void test_recovery_after_failed_reinit(void) {
    struct live *l = live_new(0);
    l->refuse_method   = "tools/list";
    l->refuse_budget   = 1;
    l->fail_initialize = 1;
    int first = live_request(l, "tools/list");
    CHECK(live_settle(l, 1000), "failed reinit: settles");
    CHECK(l->answers[first] == 1 && l->errors[first] == 1,
          "the request waiting on the failed handshake is answered");
    int next = live_request(l, "tools/call");
    CHECK(live_settle(l, 1000), "failed reinit: settles");
    CHECK(l->errors[next] == 0, "the next request succeeds");
    live_check_invariants(l, "failed reinit");
    live_free(l);
}

/* Several requests arrive while the session is being re-made, and the
 * backend refuses every tools/list. Each is answered once, in order,
 * and each buys at most one re-initialise. */
static void test_recovery_burst_is_bounded(void) {
    struct live *l = live_new(1);
    l->refuse_method = "tools/list";
    l->refuse_budget = -1;
    for (int i = 0; i < 20; i++) {
        live_request(l, "tools/list");
    }
    CHECK(live_settle(l, 1000), "burst: settles");
    live_check_invariants(l, "burst");
    CHECK(l->initializes - 1 <= 20, "at most one re-initialise each");
    CHECK(l->list_changed == 0, "burst: nothing announced");
    live_free(l);
}

/* An external reload whose handshake fails (the backend is down) leaves
 * the wrapper with no session. The next request must re-initialise
 * before it is sent: with dispatch.c's `session_lost = 1` on a failed
 * handshake removed, it goes out with no session id (a plain 400). */
static void test_failed_handshake_on_reload_marks_session_lost(void) {
    struct live *l = live_new(0);
    l->fail_initialize = 1;
    live_emit_event(l, FSM_EV_RELOAD_REQUESTED);
    CHECK(live_settle(l, 1000), "failed reload handshake: settles");
    int id = live_request(l, "tools/call");
    CHECK(live_settle(l, 1000), "failed reload handshake: settles after request");
    CHECK(l->sessionless_sends == 0,
          "a request after a failed reload handshake is never sent sessionless");
    CHECK(l->answers[id] == 1 && l->errors[id] == 0,
          "a request after a failed reload handshake gets a result");
    live_check_invariants(l, "failed reload handshake");
    live_free(l);
}

/* A reload asked for from outside announces, as it always has, even
 * when it lands on a session re-initialise already under way. */
static void test_external_reload_still_announces(void) {
    struct live *l = live_new(0);
    live_emit_event(l, FSM_EV_RELOAD_REQUESTED);
    CHECK(live_settle(l, 1000), "external reload: settles");
    CHECK(l->list_changed == 3, "a daemon reload announces list_changed");

    l->refuse_method = "tools/call";
    l->refuse_budget = 1;
    live_request(l, "tools/call");          /* starts a self re-init */
    CHECK(l->f.state == FSM_SWAPPING, "a session re-initialise is under way");
    dispatch_note_external_reload(l->d);    /* the daemon's reload lands */
    live_emit_event(l, FSM_EV_RELOAD_REQUESTED);
    CHECK(live_settle(l, 1000), "external reload: settles");
    CHECK(l->list_changed == 6, "it announces through the cycle in progress");
    live_free(l);
}

/* Any backend, any mix of requests: the invariants hold. The backend
 * refuses at random, for a bounded number of refusals so every run
 * ends; the agent is reactive. 300 seeds. */
static void test_recovery_invariants_hold_under_random_refusals(void) {
    static const char *const methods[] = {
        "tools/list", "prompts/list", "resources/list", "tools/call",
        "ping", "resources/read",
    };
    /* Tens of thousands of routine log lines otherwise. */
    log_set_level(LOG_ERROR);
    for (unsigned seed = 1; seed <= 300; seed++) {
        struct live *l = live_new(1);
        l->rng           = seed;
        l->refuse_chance = 32 + (int)(seed % 7) * 32;   /* 1/8 .. 7/8 */
        l->refusals_left = 40;
        if (seed % 3 == 0) {
            l->refuse_method = methods[seed % 4];
            l->refuse_budget = -1;
        }
        int settled = 1;
        for (int i = 0; i < 30 && settled; i++) {
            int burst = 1 + (int)(live_rand(l) % 3);
            for (int j = 0; j < burst; j++) {
                live_request(l, methods[live_rand(l) % 6]);
            }
            settled = live_settle(l, 5000);
        }
        char what[32];
        snprintf(what, sizeof(what), "seed %u", seed);
        CHECK(settled, what);
        CHECK(l->next_id < LIVE_MAX_IDS, "ids fit the model");
        live_check_invariants(l, what);
        live_free(l);
        if (fail_count > 0) {
            break;
        }
    }
    log_set_level(LOG_INFO);
}

/* A response that matches no outstanding request must not shrink the
 * count: the old floor-at-zero decrement let a stray response announce
 * IN_FLIGHT_ZERO while a real call was still outstanding. */
static void test_unmatched_response_does_not_change_in_flight(void) {
    struct fsm f;
    fsm_to_running(&f);
    struct fake_sink_state st = {0};
    struct dispatch_sink sink = sink_for(&st);
    struct dispatch *d = dispatch_new(&f, &sink);

    /* Mark initialized so the stray response is not taken for the
     * initialize response. */
    struct mcp_msg init = parse_or_die(
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{}}");
    dispatch_on_upstream(d, &init);
    mcp_msg_free(&init);
    struct mcp_msg init_resp = parse_or_die(
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{}}");
    dispatch_on_child(d, &init_resp);
    mcp_msg_free(&init_resp);
    CHECK(dispatch_in_flight(d) == 0, "initialize answered");

    struct mcp_msg req = parse_or_die(
        "{\"jsonrpc\":\"2.0\",\"id\":71,\"method\":\"tools/call\","
        "\"params\":{\"name\":\"x\"}}");
    dispatch_on_upstream(d, &req);
    mcp_msg_free(&req);

    fsm_step(&f, FSM_EV_RELOAD_REQUESTED);
    dispatch_on_state_change(d, FSM_DRAINING);
    int events_before = st.event_count;

    struct mcp_msg stray = parse_or_die(
        "{\"jsonrpc\":\"2.0\",\"id\":999,\"result\":{}}");
    dispatch_on_child(d, &stray);
    mcp_msg_free(&stray);
    CHECK(dispatch_in_flight(d) == 1, "a stray response leaves the count alone");
    CHECK(st.event_count == events_before, "and does not announce IN_FLIGHT_ZERO");

    struct mcp_msg resp = parse_or_die(
        "{\"jsonrpc\":\"2.0\",\"id\":71,\"result\":{}}");
    dispatch_on_child(d, &resp);
    mcp_msg_free(&resp);
    CHECK(dispatch_in_flight(d) == 0, "the real response clears it");
    CHECK(st.event_count == events_before + 1 &&
          st.events[st.event_count - 1] == FSM_EV_IN_FLIGHT_ZERO,
          "and announces IN_FLIGHT_ZERO");
    dispatch_free(d);
}

int main(void) {
    test_round_trip_running();
    test_queue_while_starting_drain_on_running();
    test_initialize_handshake_intercept();
    test_non_handshake_queued_in_starting();
    test_initialized_notification_passes_through();
    test_initialize_failed_emitted();
    test_drain_emits_in_flight_zero();
    test_initialize_cached_on_first_sighting();
    test_replay_sends_cached_bytes_to_child();
    test_replay_response_consumed_not_forwarded();
    test_replay_error_no_list_changed();
    test_stale_send_requeues_and_triggers_reload();
    test_stale_send_surfaces_error_for_side_effecting();
    test_upstream_error_surfaces_error_and_survives();
    test_replay_noop_without_cache();
    test_settle_answers_abandoned_requests();
    test_settle_noop_when_idle();
    test_initialize_id_is_not_settled_again();
    test_failed_send_is_answered_exactly_once();
    test_drained_request_is_tracked_and_answered();
    test_recovery_always_refused_never_loops();
    test_recovery_real_loss_announces_once();
    test_recovery_after_second_refusal();
    test_recovery_side_effecting_call();
    test_recovery_after_failed_reinit();
    test_recovery_burst_is_bounded();
    test_failed_handshake_on_reload_marks_session_lost();
    test_external_reload_still_announces();
    test_recovery_invariants_hold_under_random_refusals();
    test_unmatched_response_does_not_change_in_flight();

    if (fail_count > 0) {
        fprintf(stderr, "%d dispatch_test assertion(s) failed\n", fail_count);
        return 1;
    }
    puts("dispatch_test: ok");
    return 0;
}
