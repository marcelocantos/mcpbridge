# Defect hunt — mcpbridge — 2026-12-02

Read-only. No build, no test, no race detector, no reproduction was run. The machine is above its load limit. Every defect below is argued from the code and marked **confirmed by reading**, or listed under Unconfirmed with the command that would decide it.

Branch `filler/defect-hunt-2026-12-02`, cut from local `master` `fd4e5b2`. The installed LaunchAgent, its socket, config, and state were not touched. Product code and existing tests were not edited.

Tonight's test-honesty and ledger audits, and the targets they filed (🎯T31–🎯T46), are not repeated. That includes the bare `in_flight--` on `DISPATCH_SEND_UPSTREAM_ERROR`, `drain_queue` forgetting requests, bracketed `[::1]` rejected by `http_url_parse`, the blocking HTTP wake-pipe write, a second reload dropped while one is pending, `reload_ack` of `"ok"` after a failed replay, `stdio_stop` clearing `pid` when `waitpid` has not reaped, the 32 KiB bufio cap versus `MaxLineBytes`, and the daemon envelope left buffered after `DAEMON_EV_NONE`.

Worst outcome used for ranking: an MCP client hangs, or keeps talking to a stale or wrong server, or a child outlives the wrapper and the daemon still treats that connection as live.

## Confirmed by reading

### 1. An HTTP call ends within `tool_call_timeout_ms`, and SIGINT/SIGTERM abort a stuck read

Severity: **high**. The documented bound is the only thing that stops a localhost peer from pinning the single-threaded event loop. While that read sits in `http_post_once`, the agent gets no JSON-RPC error, stdin is not polled, and a daemon reload is not read. The default budget is five minutes and it does not apply once TCP connect has succeeded. A signal during the read is discarded.

**Confirmed by reading.**

`tool_call_timeout_ms` is defined as a bound on the whole call, connect retries included (`wrapper/src/config.h` lines 42–49, default `300000` at line 57). `http_post_once` computes `deadline_ms` and passes it only to `tcp_connect_with_backoff` (`wrapper/src/transport_http.c` lines 946–955 and 886–939). After the fd is connected, `read_until_headers_done` (lines 296–327) and `read_response_body` (lines 795–872) call `read_some` (lines 242–247) with no deadline and no `SO_RCVTIMEO`. `read_some` retries `EINTR` until the read returns data or a hard error. The signal handler only sets `shutdown_requested` (`wrapper/src/main.c` lines 103–116) and does not use `SA_RESTART`, so the kernel does deliver `EINTR`. `read_some` swallows it. `run_loop` checks the flag only at the top of the iteration (lines 592–594), which is not reached until `sink_send_child` returns. A peer that `accept`s and then sends nothing holds the wrapper until the peer closes. `Content-Length` is taken from `strtol` with no cap (lines 366–370 and 827–851), so a huge length is the same stuck read, still outside the deadline.

Smallest fix: arm the same `deadline_ms` on the header and body reads (`poll` or `SO_RCVTIMEO` shrunk to the remaining budget). On `EINTR`, return a distinct errno if `shutdown_requested` is set instead of looping. Map that errno to a clean exit in `run_loop`, and map a budget expiry to the existing `ETIMEDOUT` path.

Reproduction, paste into `wrapper/tests/transport_http_test.c`. It fails today by blocking past the watchdog; with the fix, `transport_send` returns `-1` and `errno == ETIMEDOUT` well inside the alarm.

```c
#include <signal.h>
#include <unistd.h>
/* peer thread: listen on 127.0.0.1:0, accept one fd, then pause(). */
static void test_read_is_inside_the_call_budget(void) {
    int port = start_accept_and_pause(); /* prints the bound port */
    char url[64];
    snprintf(url, sizeof(url), "http://127.0.0.1:%d/mcp", port);
    struct transport *t = transport_http_new(url);
    transport_http_set_call_timeout(t, 200);
    CHECK(transport_start(t) == 0, "start");
    const char body[] = "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"ping\"}\n";
    alarm(2); /* if send ignores the 200 ms budget, the process dies here */
    int rc = transport_send(t, body, sizeof(body) - 1);
    alarm(0);
    CHECK(rc == -1 && errno == ETIMEDOUT,
          "a peer that accepts and stays silent hits the call budget");
    transport_destroy(t);
}
```

Command that would run it, not run here:

```
cd wrapper && make tests/transport_http_test && ./tests/transport_http_test
```

### 2. A wrapper crash or SIGKILL does not leave the stdio child holding the daemon socket

Severity: **high**. The child is the MCP server the user thinks has exited with the client. It keeps running, and the fd it inherited is the wrapper's daemon connection, so the daemon's registration stays up. `ReloadName` writes that socket on the timer goroutine (`daemon/internal/socket/server.go` lines 287–297, `conn.send` at lines 510–523). A peer that never reads fills the socket buffer and `send` blocks, so a later reload for a live wrapper queued behind that conn is not delivered. The live client keeps the old server.

**Confirmed by reading.**

`daemon_client_new` opens `socket(AF_UNIX, SOCK_STREAM, 0)` and never sets `FD_CLOEXEC` (`wrapper/src/daemon_client.c` lines 145–159). `stdio_start` forks and, in the child, closes only the four pipe ends (`wrapper/src/transport_stdio.c` lines 105–139). The daemon fd is still open across `execvp`. `transport_stop` runs only on the normal return from `run_loop` (`wrapper/src/main.c` lines 943–951). `SIGKILL` and a fatal signal that does not return through that path skip it. Nothing in the child uses a parent-death pipe or `NOTE_EXIT`. The kernel reparents the child to launchd and the inherited socket keeps the daemon's `serve` loop blocked in `readEnvelope` (`daemon/internal/socket/server.go` lines 463–471), so `OnDeregister` never runs and the watcher keeps the name.

Smallest fix: `socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0)` (and the same on any other long-lived wrapper fd opened before `fork`). That stops the daemon hang. Reaping the child after a crash needs a monitor that is the server's parent and whose write-end of a pipe is held by the wrapper: when the wrapper dies the pipe closes, the monitor `SIGTERM`s the process group and `waitpid`s. `stdio_stop` alone cannot run after `SIGKILL`.

Reproduction, paste as `wrapper/tests/cloexec_inherit_repro.c`. Link it with `daemon_client.c` if you drive the real constructor; the assertion that matters is on the fd flags, which needs no daemon.

```c
/* After daemon_client_new() against a bound unix socket in a temp dir: */
int fd = daemon_client_fd(dc);
int flags = fcntl(fd, F_GETFD);
CHECK(flags != -1 && (flags & FD_CLOEXEC),
      "daemon socket is close-on-exec before any stdio fork");

pid_t pid = fork();
if (pid == 0) {
    /* What stdio_start's child does: exec a program that prints
       whether fd is still open. */
    char path[32];
    snprintf(path, sizeof(path), "/dev/fd/%d", fd);
    execl("/usr/bin/test", "test", "-e", path, (char *)NULL);
    _exit(127);
}
int st = 0;
waitpid(pid, &st, 0);
CHECK(WIFEXITED(st) && WEXITSTATUS(st) != 0,
      "child must not see the daemon socket");
```

Today `FD_CLOEXEC` is clear, `test -e /dev/fd/N` succeeds, and the child exits 0. Command, not run here:

```
cd wrapper && cc -I src -I vendor/cjson -o /tmp/cloexec-repro tests/cloexec_inherit_repro.c src/daemon_client.c src/mcp.c src/util.c src/log.c vendor/cjson/cJSON.c && /tmp/cloexec-repro
```

### 3. A Streamable HTTP request always produces a JSON-RPC response or a structured error

Severity: **high**. `main.c` line 17 calls this backend "localhost MCP Streamable HTTP". The streamable transport lets the server answer a POST with `202` and an empty body, and deliver the JSON-RPC result, or a sampling request, on a GET SSE stream that this process never opens. `dispatch` has already counted the request. Nothing ever decrements it. The agent waits.

**Confirmed by reading.**

There is no `GET` anywhere in `wrapper/src/transport_http.c`. `http_post_once` treats every status in `[200, 300)` as success (lines 1009–1036), including `202`. A non-SSE body is enqueued only when `json_len > 0` (lines 1070–1079). An empty 202 leaves the queue empty, `http_send` returns 0 (lines 1152–1166), and `dispatch_on_upstream` has already done `inflight_push` ( `wrapper/src/dispatch.c` lines 376–380). `http_pump` then pops nothing (lines 1137–1149). No error is synthesised. A server that holds the POST open as SSE until a sampling round-trip finishes on the GET stream deadlocks the same way: the GET does not exist, the POST does not finish, and the call sits in `read_some` under defect 1.

Smallest fix: on a 2xx with an empty body for a request (not a notification), return `EPROTO` so the existing `-32003` path answers the id. Opening a real GET stream is the protocol fix; the empty-body error is the part that stops the hang if that stream is still absent.

Reproduction, against the existing HTTP transport test harness: a localhost peer that accepts one POST and replies `HTTP/1.1 202 Accepted\r\nContent-Length: 0\r\nConnection: close\r\n\r\n`.

```c
static void test_empty_202_fails_the_request(void) {
    int port = start_202_empty();
    char url[64];
    snprintf(url, sizeof(url), "http://127.0.0.1:%d/mcp", port);
    struct transport *t = transport_http_new(url);
    transport_http_set_call_timeout(t, 1000);
    CHECK(transport_start(t) == 0, "start");
    const char body[] =
        "{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"tools/call\"}\n";
    int rc = transport_send(t, body, sizeof(body) - 1);
    CHECK(rc == -1 && errno == EPROTO,
          "202 with an empty body is not a completed tool call");
    /* pump must not invent a message either */
    int n = 0;
    transport_pump(t, count_msg, &n);
    CHECK(n == 0, "no JSON-RPC result was delivered");
    transport_destroy(t);
}
```

Today `transport_send` returns 0 and `n` stays 0, so a wrapper built on it leaves id 7 outstanding. Command, not run here:

```
cd wrapper && make tests/transport_http_test && ./tests/transport_http_test
```

### 4. The initialize id leaves the outstanding list when its response is forwarded

Severity: **high**. The next reload calls `dispatch_settle_in_flight`, which walks that list and writes a JSON-RPC error for every id still on it. The agent already has a successful `initialize` result. A second message for the same id is a protocol break; clients that treat it as fatal drop the session the reload was supposed to preserve.

**Confirmed by reading.**

`dispatch_on_upstream` pushes every request, including `initialize`, onto `inflight_head` and increments `in_flight` (`wrapper/src/dispatch.c` lines 376–378 and 137–146). The first child response takes the `!d->initialized` branch (lines 552–570): it forwards the raw response, then `d->in_flight--`, and returns. It does not call `inflight_remove`. The comment on the struct (lines 37–41) says `in_flight` is the length of that list. After a normal handshake the count is 0 and the list still holds the initialize id. `perform_swap` always settles before stopping the old transport (`wrapper/src/main.c` lines 450–452). `dispatch_settle_in_flight` (lines 594–608) emits `-32003` for that id. The replay path is not this bug: replay increments the count without a list node (lines 732–733) and the matching decrement is intentional. The upstream-error bare decrement filed last night is a different site (lines 416–417).

Smallest fix: call `inflight_remove(d, &m->id)` in the first-response branch, and only then fall back to a floored decrement if the id was not on the list.

Reproduction, paste beside `test_upstream_error_surfaces_error_and_survives` in `wrapper/tests/dispatch_test.c`:

```c
static void test_initialize_id_is_not_settled_again(void) {
    struct fsm fsm;
    fsm_init(&fsm);
    struct dispatch *d = dispatch_new(&fsm, &sink);
    feed_upstream(d,
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{}}");
    feed_child(d,
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{\"protocolVersion\":\"2025-11-25\"}}");
    CHECK(dispatch_initialized(d) == 1, "handshake completed");
    CHECK(dispatch_in_flight(d) == 0, "count is zero");
    sink_state.up_len = 0;
    dispatch_settle_in_flight(d, "reload");
    CHECK(strstr(sink_state.up_buf, "\"id\":1") == NULL,
          "settle must not answer initialize a second time");
    dispatch_free(d);
}
```

Today the second `strstr` finds `"id":1`. Command, not run here:

```
cd wrapper && make tests/dispatch_test && ./tests/dispatch_test
```

### 5. A child payload that fails to parse still completes or fails the in-flight request

Severity: **high**. The bytes are the response the agent is waiting on. Dropping them on the floor leaves `in_flight` above zero. A later reload that needs `IN_FLIGHT_ZERO` waits until something else decrements the count, and the agent waits for the rest of the session.

**Confirmed by reading.**

`child_on_message` logs and returns on any `mcp_msg_parse` failure (`wrapper/src/main.c` lines 571–578). `dispatch_on_child` is not called, so neither `inflight_remove` nor the drain-complete event runs. The same hole exists for a 200 body that is not JSON: `http_post_once` enqueues the raw body (lines 1070–1079), `http_pump` hands it to `child_on_message`, the parse fails, and the id pushed before `http_send` returned stays on the list. A later well-formed line for a different id is unaffected, which is why a stderr-style warning line is harmless and a corrupt result line is not. Nothing in `dispatch_test` feeds a corrupt child line through `child_on_message`; the unit tests call `dispatch_on_child` with an already parsed message.

Smallest fix: if parse fails and `dispatch_in_flight(d) > 0`, call `dispatch_settle_in_flight` with a "malformed upstream response" reason when the transport has no further buffered message, or at least when the failed bytes were the entire HTTP body for that POST. Do not `continue` in `drain_reader` for the child side the way the upstream side does (lines 556–559); upstream is the agent's own bytes, the child side is the reply.

Reproduction: drive `child_on_message` through a one-request stdio fake that prints `{not json}` and then closes.

```c
/* After the wrapper has forwarded {"jsonrpc":"2.0","id":9,"method":"ping"}
   and the child has written "{not json}\n" and exited: */
CHECK(strstr(agent_stdout, "\"id\":9") != NULL,
      "the agent is answered even though the child line did not parse");
CHECK(strstr(agent_stdout, "\"error\"") != NULL, "the answer is an error");
```

Today id 9 never appears and the wrapper sits in `RUNNING` with `in_flight == 1` until the child fd hits EOF, at which point unexpected death exits without settling (`main.c` lines 693–705). Command, not run here: the same shape as `wrapper/tests/e2e_wrapper_test.sh`, with the fake changed to one bad line.

```
cd wrapper && make test
```

### 6. An SSE event that ends at EOF is still delivered

Severity: **medium**. Streamable HTTP responses are often one `data:` line. The parser emits only when it sees a blank line (`wrapper/src/transport_http.c` lines 570–579). `read_response_body` returns on a zero chunk, a satisfied content-length, or EOF (lines 799–870) and `http_post_once` never flushes a trailing event (lines 1057–1085). A body of `data: {"jsonrpc":"2.0","id":3,"result":{}}\n` with no extra blank line sets `data_len` and then frees the parser. The queue stays empty. Combined with defect 5's accounting, id 3 hangs. A body that includes the blank line (`\n\n`) works, which is why the current SSE tests stay green.

**Confirmed by reading.**

Smallest fix: when `read_response_body` returns 0 and `body.is_sse` and `body.sse.data_len > 0` and `!body.sse.overflow`, call the same emit path the blank line uses, then free the parser.

Reproduction:

```c
static void test_sse_event_flushed_at_eof(void) {
    /* Peer writes this and closes, no trailing blank line:
         HTTP/1.1 200 OK\r\n
         Content-Type: text/event-stream\r\n
         Connection: close\r\n
         \r\n
         data: {"jsonrpc":"2.0","id":3,"result":{}}\n
    */
    int n = 0;
    char last[1024] = {0};
    transport_send(t, ping_id_3, sizeof(ping_id_3) - 1);
    transport_pump(t, capture_last, &last);
    CHECK(strstr(last, "\"id\":3") != NULL,
          "a data line closed by EOF is still one MCP message");
}
```

Command, not run here:

```
cd wrapper && make tests/transport_http_test && ./tests/transport_http_test
```

### 7. An fsnotify overflow rescans every watched path

Severity: **medium**. Overflow means events were dropped. The daemon's only reaction is a warning and `continue` (`daemon/internal/watcher/watcher.go` lines 120–128). It does not stat the watched paths and does not call `ReloadName`. `changedLocked` runs only from `handleEvent` after a matching `Write|Create|Rename` (lines 299–321). A dropped rename of a Homebrew symlink is a silent stale binary until some later event happens to land. The coalesce window does not help, because no timer is armed.

**Confirmed by reading.** Whether kqueue on this macOS version ever returns `fsnotify.ErrEventOverflow` is a property of the library under load. The branch that mishandles it is present either way.

Smallest fix: on `ErrEventOverflow`, under `w.mu`, copy the watched `(name, abs)` pairs, `statSig` each path outside the lock or under it, and `scheduleReload` for every path whose signature changed or whose stat fails. That is the same comparison `changedLocked` already makes.

Reproduction: this cannot be forced without the fsnotify backend returning the error. A unit test can call the overflow branch if it is split out, or inject a watcher whose `Errors` channel is a test double. Paste-level assertion:

```go
func TestOverflowRescans(t *testing.T) {
    // After writing a new symlink target and then delivering
    // fsnotify.ErrEventOverflow with no accompanying Event:
    if bcast.count.Load() == 0 {
        t.Fatal("overflow dropped a real binary change")
    }
}
```

Command, not run here:

```
cd daemon && go test -count=1 -run TestOverflowRescans ./internal/watcher/
```

### 8. A session id is stored and sent whole

Severity: **medium**. The id is an opaque string. Both copies truncate at 127 bytes with `snprintf` and no check of the return value: the parsed header (`wrapper/src/transport_http.c` lines 265 and 380–383) and the live copy (line 716, copied again at lines 1040–1042). The next POST sends the truncated value (lines 972–974). A server that minted a longer id, which a JWT-shaped id is, answers 4xx. That 4xx is `ESTALE` because a session id is already set (lines 1020–1028), which requests a reload, which clears the id, which replays `initialize`, which stores the truncated id again. Every later `tools/call` takes the not-replay-safe branch and the agent sees `-32002`. Read-only methods replay forever. The session never stabilises.

**Confirmed by reading.** UUID-sized ids (36 bytes) are unaffected. The cap is still shorter than the spec's opaque string.

Smallest fix: if the header value does not fit, fail that response with `EPROTO` (so the agent gets one error) instead of storing a prefix. A correct fix is a heap copy with no 128-byte cap.

Reproduction:

```c
static void test_long_session_id_is_not_truncated(void) {
    /* Initialize response header:
         MCP-Session-Id: <200 bytes of 'a'>
       then a tools/call. Capture the second POST. */
    CHECK(strstr(second_post, "MCP-Session-Id: ") != NULL, "session sent");
    const char *v = strstr(second_post, "MCP-Session-Id: ") + strlen("MCP-Session-Id: ");
    CHECK(strcspn(v, "\r") == 200, "session id was not truncated to 127");
}
```

Today the captured header is 127 `a`s. Command, not run here:

```
cd wrapper && make tests/transport_http_test && ./tests/transport_http_test
```

### 9. `stdio_stop` signals the child's process group

Severity: **medium**. `kill(s->pid, SIGTERM)` and `kill(s->pid, SIGKILL)` (`wrapper/src/transport_stdio.c` lines 211 and 219) name one pid. The child never calls `setpgid` (the child block is lines 117–139). A server that has already spawned workers leaves them running after the wrapper reaps the parent pid. Those workers are reparented and keep whatever fds they inherited, including a copy of the daemon socket if they were forked before defect 2 is fixed. This is the grandchild half of the leak. The direct-child `SIGKILL` abandonment (pid cleared while `waitpid` still returns 0) is the one already filed with 🎯T46 and is not restated here.

**Confirmed by reading.**

Smallest fix: `setpgid(0, 0)` in the child before `execvp`, and `kill(-s->pid, sig)` in `stdio_stop`, with `waitpid(-s->pid, ...)` so the group is reaped.

Reproduction:

```c
/* Child command: fork a grandchild that sleeps, then the child exits.
   After transport_stop returns, kill(grandchild, 0) must fail with ESRCH. */
CHECK(kill(grandchild, 0) == -1 && errno == ESRCH,
      "stop reaps the process group, not only the direct pid");
```

Command, not run here:

```
cd wrapper && make tests/transport_stdio_test && ./tests/transport_stdio_test
```

## Unconfirmed

One suspicion. A run has to decide it. Not run here.

**A large stdio request and a large child write deadlock the event loop.** `stdio_send` is a blocking `write` of the whole frame on the loop thread (`wrapper/src/transport_stdio.c` lines 293–314). The loop cannot `read` the child's stdout until that write returns (`wrapper/src/main.c` lines 685–692). If the child writes more than the pipe buffer to stdout before it finishes reading the request line, both sides block. A child that reads a full line before it writes, which is the normal MCP server, does not hit this. The code permits it; a specific child is required to show it.

Command, after pasting a fake that writes 1 MiB to stdout then reads stdin, and a driver that sends a 1 MiB one-line request. Outer alarm so a deadlock is a failure rather than a hung agent:

```
cd /tmp && perl -e 'alarm 5; exec @ARGV' -- /tmp/stdio-deadlock-repro
```

Exit 0 with both sides unblocked would retire the suspicion. Exit 142 (alarm) would confirm it.

## Coverage

Read in full, as the session path:

- `wrapper/src/fsm.c`, `wrapper/src/fsm.h`
- `wrapper/src/dispatch.c`, `wrapper/src/dispatch.h`
- `wrapper/src/main.c`
- `wrapper/src/transport_stdio.c`, `wrapper/src/transport_stdio.h`
- `wrapper/src/transport_http.c`, `wrapper/src/transport_http.h`
- `wrapper/src/daemon_client.c`, `wrapper/src/daemon_client.h`
- `wrapper/src/config.c`, `wrapper/src/config.h`
- `daemon/cmd/mcpbridge-daemon/main.go`
- `daemon/internal/socket/server.go`, `daemon/internal/socket/protocol.go`, `daemon/internal/socket/path.go`
- `daemon/internal/watcher/watcher.go`
- `daemon/internal/config/config.go`
- `github.com/fsnotify/fsnotify@v1.9.0` kqueue `addWatch`, `readEvents`, `watchDirectoryFiles` (module cache), enough to see that a directory watch also watches the files in it and that `open` follows symlinks

Read in part:

- `wrapper/src/mcp.c` and `wrapper/src/mcp.h`: id equality, the scanner's id/method classification, `mcp_reader_feed` / `mcp_reader_pop`, and the two builders. The rest of the hand scanner (string and number primitives) was sampled, not line-audited.
- `wrapper/src/util.c`, `wrapper/src/log.c`: only where a callee's failure mode mattered (`xmalloc` aborts; log does not affect the session).
- `wrapper/src/transport.h`: the vtable contract.

Not read on this pass: `wrapper/vendor/cjson/` (vendored), the existing test sources beyond the spots cited above, `docs/` other than to avoid repeating tonight's audits, packaging, launchd scripts, and the stability doc. Those were in scope for the ledger and test-honesty passes, not for this hunt.

Subsystems ranked and taken: HTTP transport, dispatch and the in-flight list, the wrapper event loop, stdio process lifetime, the daemon connection, the daemon accept loop, the fsnotify watcher. Config validation was read because it is the gate in front of the dialer; the validator/dialer split on `[::1]` is the already-filed one.

## Intake

Read against the tree on this branch. No defect was rejected, and none was already an existing target. 🎯T17, 🎯T21, 🎯T25, 🎯T26, 🎯T35, 🎯T3.2, and 🎯T46 sit next to these sites and do not state the outcomes below. `bullseye_query` view `validate` reports no errors (pre-existing advisory warnings only).

1. **Confirmed.** `deadline_ms` is passed only to `tcp_connect_with_backoff`, and `read_some` retries `EINTR` with no deadline. Filed 🎯T47.
2. **Partly confirmed.** The daemon socket is not close-on-exec, and `OnDeregister` runs only when `serve` returns. A blocked `ReloadName` send stalls other connections of that same call; each `scheduleReload` runs in its own `AfterFunc` goroutine, so it does not stall every later name. Filed 🎯T49.
3. **Partly confirmed.** An empty 202 is a successful send and leaves the id outstanding. There is no GET in `transport_http.c` because achieved 🎯T3.2 cut the standing GET stream; the target is the missing error, not a new GET. Filed 🎯T50.
4. **Confirmed.** The first child response decrements `in_flight` and does not call `inflight_remove`, so `dispatch_settle_in_flight` answers that id again. Filed 🎯T51.
5. **Partly confirmed.** `child_on_message` returns on a parse failure and leaves the id outstanding, including a non-JSON 200 body. `drain_reader` is the upstream side only, not a second child path. Filed 🎯T52.
6. **Confirmed.** An SSE event is emitted only on a blank line, and the parser is freed at EOF with `data_len` still set. Filed 🎯T53.
7. **Confirmed.** `ErrEventOverflow` is logged and skipped, so a dropped rename never calls `changedLocked`. Filed 🎯T54.
8. **Confirmed.** Both session-id copies are `snprintf` into 128 bytes, and a later 4xx on that prefix is `ESTALE`, which replays read-only methods and returns `-32002` for `tools/call`. Filed 🎯T55.
9. **Confirmed.** `stdio_stop` signals and waits on one pid, and the child never calls `setpgid`. Filed 🎯T56.

The unconfirmed suspicion is confirmed by reading and filed as 🎯T48. `stdio_send` writes the whole frame on the loop thread before `transport_pump` reads the child, and that pipe is blocking. No reproduction was run.
