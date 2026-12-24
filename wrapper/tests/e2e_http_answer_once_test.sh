#!/bin/sh
# Copyright 2026 Marcelo Cantos
# SPDX-License-Identifier: Apache-2.0
#
# End-to-end: every request gets exactly one answer, and a backend
# cannot make the wrapper retry without end.
#
#   Subtest A (bounded replay) — the backend accepts initialize, then
#   answers 404 to every tools/list that carries a session id. The
#   wrapper used to re-initialise and re-send for ever: thousands of
#   HTTP requests and list_changed notifications a second, and the
#   request never answered. It must re-initialise once, replay once,
#   then answer -32002, and still serve the next request.
#
#   Subtest B (truncated stream) — the backend answers tools/call with
#   an event stream that carries the result and is cut before its final
#   chunk. The agent used to get a -32003 error and then the real
#   result. It must get the real result, once, and no error.
#
# Both wait on a condition, not a fixed sleep; A then holds for a
# further window so a flood would show.

set -eu

WRAPPER=./mcpbridge
HTTP_SERVER=./tests/fake_http_mcp

for bin in "$WRAPPER" "$HTTP_SERVER"; do
    if [ ! -x "$bin" ]; then
        echo "http answer once e2e: $bin not built" >&2
        exit 1
    fi
done

DIR=$(mktemp -d -t mcpbridge-answer-once.XXXXXX)
PIDS=""
cleanup() {
    for pid in $PIDS; do
        kill -TERM "$pid" 2>/dev/null || true
    done
    wait 2>/dev/null || true
    if [ "${MCPBRIDGE_KEEP_E2E_LOGS:-}" = "1" ]; then
        echo "http answer once e2e: logs preserved at $DIR" >&2
        return
    fi
    rm -rf "$DIR"
}
trap cleanup EXIT

INIT='{"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2024-11-05","capabilities":{},"clientInfo":{"name":"answer-once-e2e","version":"1"}}}'
INITED='{"jsonrpc":"2.0","method":"notifications/initialized"}'

# wait_for FILE PATTERN: up to 5 s for PATTERN to appear in FILE.
wait_for() {
    i=0
    while [ $i -lt 100 ]; do
        if grep -q "$2" "$1" 2>/dev/null; then
            return 0
        fi
        i=$((i+1))
        sleep 0.05
    done
    return 1
}

# start NAME SERVER_ARGS...: fake backend plus wrapper for one subtest.
# Sets OUT, ERR, SRV_ERR, WRAPPER_PID; the wrapper's stdin is fd 3.
start() {
    name=$1; shift
    OUT=$DIR/$name.out; ERR=$DIR/$name.err
    SRV_OUT=$DIR/$name.srv-out; SRV_ERR=$DIR/$name.srv-err
    FIFO=$DIR/$name.fifo
    mkfifo "$FIFO"
    "$HTTP_SERVER" --port 0 -v "$@" >"$SRV_OUT" 2>"$SRV_ERR" &
    PIDS="$PIDS $!"
    if ! wait_for "$SRV_OUT" '^[0-9]'; then
        echo "http answer once e2e ($name): fake server did not report a port" >&2
        cat "$SRV_ERR" >&2
        exit 1
    fi
    PORT=$(head -n 1 "$SRV_OUT")
    cat >"$DIR/$name.json" <<CFG
{
  "schema": 2,
  "name": "fake-http-mcp",
  "url": "http://127.0.0.1:$PORT/mcp",
  "tool_call_timeout_ms": 5000,
  "source": {"type": "brew", "formula": "x/y/fake-http-mcp"}
}
CFG
    MCPBRIDGE_SOCKET="$DIR/$name.sock" "$WRAPPER" -v connect "$DIR/$name.json" \
        <"$FIFO" >"$OUT" 2>"$ERR" &
    WRAPPER_PID=$!
    PIDS="$PIDS $WRAPPER_PID"
    exec 3<>"$FIFO"
    printf '%s\n' "$INIT"   >&3
    printf '%s\n' "$INITED" >&3
    if ! wait_for "$OUT" '"serverInfo"'; then
        fail "$name" "no initialize response"
    fi
}

fail() {
    echo "http answer once e2e ($1): $2" >&2
    echo "--- wrapper stdout (first 40 lines) ---" >&2; head -n 40 "$OUT" >&2
    echo "--- wrapper stderr (last 40 lines) ---" >&2;  tail -n 40 "$ERR" >&2
    echo "--- server stderr (last 40 lines) ---" >&2;   tail -n 40 "$SRV_ERR" >&2
    exit 1
}

# Every assertion's evidence is already on disk when this runs, so stop
# the wrapper with a signal: it notices a closed stdin FIFO only on its
# next one-second poll tick.
finish() {
    kill -TERM "$WRAPPER_PID" 2>/dev/null || true
    wait "$WRAPPER_PID" 2>/dev/null || true
    exec 3>&-
}

# ========== Subtest A: a backend that is always stale ==========
echo "--- subtest A: stale replay is bounded ---" >&2
start A --stale-method tools/list
printf '%s\n' '{"jsonrpc":"2.0","id":2,"method":"tools/list"}' >&3
if ! wait_for "$OUT" '"id":2'; then
    fail A "tools/list was never answered"
fi
# The session is gone after the second refusal. The next request must
# be served on a new one. (A backend that wants a session id on every
# request is covered in e2e_http_session_recovery_test.sh.)
printf '%s\n' '{"jsonrpc":"2.0","id":3,"method":"prompts/list"}' >&3
if ! wait_for "$OUT" '"id":3'; then
    fail A "the request after the -32002 was never answered"
fi
# Hold: an unbounded loop made about two thousand requests in this
# window.
sleep 0.5
kill -0 "$WRAPPER_PID" 2>/dev/null || fail A "the wrapper exited"
finish

answers=$(grep -c '"id":2' "$OUT" || true)
[ "$answers" = "1" ] || fail A "expected 1 answer for id=2, saw $answers"
code=$(grep '"id":2' "$OUT" | jq -r '.error.code')
[ "$code" = "-32002" ] || fail A "expected error.code=-32002, got $code"
answers=$(grep -c '"id":3' "$OUT" || true)
[ "$answers" = "1" ] || fail A "expected 1 answer for id=3, saw $answers"
grep '"id":3' "$OUT" | jq -e 'has("result")' >/dev/null \
    || fail A "the request after the -32002 did not recover: $(grep '"id":3' "$OUT")"
# initialize, initialized, tools/list; the same three once more; then a
# third handshake and prompts/list.
requests=$(grep -c 'request: method=' "$SRV_ERR" || true)
[ "$requests" = "9" ] || fail A "expected 9 HTTP requests, saw $requests"
lists=$(grep -c 'request: method=tools/list' "$SRV_ERR" || true)
[ "$lists" = "2" ] || fail A "expected tools/list sent twice (once replayed), saw $lists"
# A refusal that survives a re-initialise is not a session loss, so
# nothing is announced.
notes=$(grep -c 'list_changed' "$OUT" || true)
[ "$notes" = "0" ] || fail A "expected no list_changed notifications, saw $notes"
echo "subtest A: ok ($requests HTTP requests, $notes notifications)" >&2

# ========== Subtest B: a stream cut after the answer ==========
echo "--- subtest B: truncated stream is answered once ---" >&2
start B --truncate-method tools/call
printf '%s\n' '{"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"x"}}' >&3
if ! wait_for "$OUT" '"id":2'; then
    fail B "tools/call was never answered"
fi
# A later request proves the session survived, and orders the output:
# any second answer for id=2 was written before this one.
printf '%s\n' '{"jsonrpc":"2.0","id":3,"method":"tools/list"}' >&3
if ! wait_for "$OUT" '"id":3'; then
    fail B "the request after the truncated one was never answered"
fi
finish

answers=$(grep -c '"id":2' "$OUT" || true)
[ "$answers" = "1" ] || fail B "expected 1 answer for id=2, saw $answers"
got=$(grep '"id":2' "$OUT" | jq -r '.result.method // empty')
[ "$got" = "tools/call" ] || fail B "id=2 is not the backend's result: $(grep '"id":2' "$OUT")"
if grep -q '"error"' "$OUT"; then
    fail B "the agent was sent an error"
fi
echo "subtest B: ok" >&2

echo "e2e_http_answer_once_test: ok"
