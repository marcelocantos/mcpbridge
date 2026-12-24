#!/bin/sh
# Copyright 2026 Marcelo Cantos
# SPDX-License-Identifier: Apache-2.0
#
# End-to-end: session recovery is bounded and always recovers, against
# an agent that answers every list_changed notification with the
# matching list request, as a real MCP client does.
#
# The backend in A, B and C keeps sessions strictly: a request with no
# session id gets a plain 400, so a wrapper that ever sends one is
# stuck. Each subtest asserts one answer per request id, a bound on the
# HTTP requests the backend saw, and that a request made once the
# backend is healthy succeeds.
#
#   A (always refused) — every tools/list is answered 404. The wrapper
#   used to re-initialise, announce list_changed, get asked for the
#   lists, and be refused again, for ever. Now: an error for each
#   tools/list, no announcement, and the other methods keep working.
#
#   B (refused twice, then healthy) — the wrapper used to answer the
#   first request with an error and then send every later request with
#   no session id: all failed with "HTTP 400" until it was restarted.
#
#   C (a real session loss) — refused once, accepted on the new
#   session. One re-initialise, one announcement, and the agent's three
#   list requests are answered and end it.
#
#   F, G — D with the wrapper's stderr closed, and a pipe with no reader.
#
#   D, E (connection reset) — the backend resets the connection while
#   tools/call's response is being read, before and after one event.
#   The wrapper used to exit with the request unanswered.
#
# Every wait is on a condition, apart from the 0.2 s quiet window that
# ends each subtest (see settle): about 1 s of the run in all.

set -eu

WRAPPER=./mcpbridge
HTTP_SERVER=./tests/fake_http_mcp

for bin in "$WRAPPER" "$HTTP_SERVER"; do
    if [ ! -x "$bin" ]; then
        echo "http session recovery e2e: $bin not built" >&2
        exit 1
    fi
done

DIR=$(mktemp -d -t mcpbridge-session-recovery.XXXXXX)
PIDS=""
cleanup() {
    for pid in $PIDS; do
        kill -TERM "$pid" 2>/dev/null || true
    done
    wait 2>/dev/null || true
    if [ "${MCPBRIDGE_KEEP_E2E_LOGS:-}" = "1" ]; then
        echo "http session recovery e2e: logs preserved at $DIR" >&2
        return
    fi
    rm -rf "$DIR"
}
trap cleanup EXIT

INIT='{"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2024-11-05","capabilities":{},"clientInfo":{"name":"session-recovery-e2e","version":"1"}}}'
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

fail() {
    echo "http session recovery e2e ($1): $2" >&2
    echo "--- wrapper stdout (first 40 lines) ---" >&2; head -n 40 "$OUT" >&2
    echo "--- wrapper stderr (last 40 lines) ---" >&2;  tail -n 40 "$ERR" >&2
    echo "--- server stderr (last 40 lines) ---" >&2;   tail -n 40 "$SRV_ERR" >&2
    exit 1
}

# The reactive agent: for each list_changed notification the wrapper
# writes, send the matching list request. Ids start at 100; each id
# sent is appended to $SENT.
react() {
    seen=0
    rid=100
    while :; do
        total=$(wc -l <"$OUT")
        while [ "$seen" -lt "$total" ]; do
            seen=$((seen+1))
            line=$(sed -n "${seen}p" "$OUT")
            case "$line" in
            *'"method":"notifications/'*'/list_changed"'*)
                kind=${line#*notifications/}
                kind=${kind%%/list_changed*}
                echo "$rid" >>"$SENT"
                printf '{"jsonrpc":"2.0","id":%d,"method":"%s/list"}\n' \
                    "$rid" "$kind" >&3
                rid=$((rid+1))
                ;;
            esac
        done
        sleep 0.02
    done
}

# start NAME SERVER_ARGS...: fake backend, wrapper and reactive agent.
start() {
    name=$1; shift
    OUT=$DIR/$name.out; ERR=$DIR/$name.err; SENT=$DIR/$name.sent
    SRV_OUT=$DIR/$name.srv-out; SRV_ERR=$DIR/$name.srv-err
    FIFO=$DIR/$name.fifo
    : >"$SENT"
    mkfifo "$FIFO"
    "$HTTP_SERVER" --port 0 -v "$@" >"$SRV_OUT" 2>"$SRV_ERR" &
    PIDS="$PIDS $!"
    if ! wait_for "$SRV_OUT" '^[0-9]'; then
        echo "http session recovery e2e ($name): fake server did not report a port" >&2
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
    # STDERR_MODE: where the wrapper's stderr goes. "closed" is
    # `2>&-`; "pipe" is a pipe whose only reader is gone, so every
    # write fails with EPIPE. Either must leave a failed request
    # answered: a log line never changes the errno the failure carried.
    case "${STDERR_MODE:-file}" in
    closed)
        MCPBRIDGE_SOCKET="$DIR/$name.sock" "$WRAPPER" -v connect "$DIR/$name.json" \
            <"$FIFO" >"$OUT" 2>&- &
        WRAPPER_PID=$!
        ERR=/dev/null
        ;;
    pipe)
        # A reader that opens the FIFO and leaves: the wrapper's open
        # for writing succeeds, then no reader remains, so every write
        # fails with EPIPE. (A subshell holding the FIFO open does not
        # work: bash 3.2 keeps a saved copy of the fd across exec.)
        mkfifo "$DIR/$name.efifo"
        : <"$DIR/$name.efifo" &
        MCPBRIDGE_SOCKET="$DIR/$name.sock" "$WRAPPER" -v connect \
            "$DIR/$name.json" <"$FIFO" >"$OUT" 2>"$DIR/$name.efifo" &
        WRAPPER_PID=$!
        ERR=/dev/null
        ;;
    *)
        MCPBRIDGE_SOCKET="$DIR/$name.sock" "$WRAPPER" -v connect "$DIR/$name.json" \
            <"$FIFO" >"$OUT" 2>"$ERR" &
        WRAPPER_PID=$!
        ;;
    esac
    PIDS="$PIDS $WRAPPER_PID"
    exec 3<>"$FIFO"
    printf '%s\n' "$INIT"   >&3
    printf '%s\n' "$INITED" >&3
    if ! wait_for "$OUT" '"serverInfo"'; then
        fail "$name" "no initialize response"
    fi
    react &
    REACT_PID=$!
    PIDS="$PIDS $REACT_PID"
}

# ask NAME ID METHOD: send a request and wait for its answer.
ask() {
    printf '{"jsonrpc":"2.0","id":%d,"method":"%s","params":{}}\n' "$2" "$3" >&3
    if ! wait_for "$OUT" "\"id\":$2[,}]"; then
        fail "$1" "$3 (id $2) was never answered"
    fi
}

http_requests() { grep -c 'request: method=' "$SRV_ERR" || true; }
initializes()   { grep -c 'request: method=initialize' "$SRV_ERR" || true; }

# settle NAME: wait until the backend has seen no new request for a
# 0.2 s window, then stop everything. Every assertion's evidence is on
# disk after this. The window is the one fixed wait in a subtest, and
# it is the check: a loop through the agent (which polls every 20 ms)
# adds requests in every window and never gets past here.
settle() {
    before=$(http_requests)
    tries=0
    while :; do
        sleep 0.2
        now=$(http_requests)
        [ "$now" = "$before" ] && break
        tries=$((tries+1))
        [ $tries -le 20 ] || fail "$1" "the backend is still receiving requests ($now so far): a loop"
        before=$now
    done
    kill -0 "$WRAPPER_PID" 2>/dev/null || fail "$1" "the wrapper exited"
    kill -TERM "$REACT_PID" 2>/dev/null || true
    wait "$REACT_PID" 2>/dev/null || true
    kill -TERM "$WRAPPER_PID" 2>/dev/null || true
    wait "$WRAPPER_PID" 2>/dev/null || true
    exec 3>&-
}

# one_answer NAME ID: exactly one response line for ID.
one_answer() {
    n=$(grep -c "\"id\":$2[,}]" "$OUT" || true)
    [ "$n" = "1" ] || fail "$1" "expected 1 answer for id=$2, saw $n"
}
is_result() {
    one_answer "$1" "$2"
    grep "\"id\":$2[,}]" "$OUT" | jq -e 'has("result")' >/dev/null \
        || fail "$1" "id=$2 is not a result: $(grep "\"id\":$2[,}]" "$OUT")"
}
is_error() {
    one_answer "$1" "$2"
    code=$(grep "\"id\":$2[,}]" "$OUT" | jq -r '.error.code')
    [ "$code" = "$3" ] || fail "$1" "id=$2: expected error $3, got $code"
}
# reactive NAME COUNT: the agent sent COUNT list requests, each answered once.
reactive() {
    n=$(wc -l <"$SENT" | tr -d ' ')
    [ "$n" = "$2" ] || fail "$1" "expected the agent to be prompted for $2 list requests, saw $n"
    while read -r rid; do
        is_result "$1" "$rid"
    done <"$SENT"
}
notes() { grep -c 'list_changed' "$OUT" || true; }

# ========== A: a backend that always refuses tools/list ==========
echo "--- subtest A: always refused ---" >&2
start A --require-session --stale-method tools/list
ask A 2 prompts/list
ask A 3 tools/list
ask A 4 resources/list
ask A 5 tools/list
ask A 6 prompts/list
settle A
is_result A 2; is_result A 4; is_result A 6
is_error A 3 -32002; is_error A 5 -32002
[ "$(notes)" = "0" ] || fail A "expected no list_changed, saw $(notes)"
reactive A 0
# Each tools/list: sent, one re-initialise (two requests), sent again.
# Each request after one: one re-initialise, then sent.
[ "$(initializes)" -le 6 ] || fail A "expected at most 6 initializes (one per request), saw $(initializes)"
[ "$(http_requests)" -le 22 ] || fail A "expected at most 22 HTTP requests, saw $(http_requests)"
if grep -q 'no session id' "$SRV_ERR"; then
    fail A "a request was sent with no session id"
fi
echo "subtest A: ok ($(http_requests) HTTP requests, $(initializes) initializes)" >&2

# ========== B: refused twice, then healthy ==========
echo "--- subtest B: refused twice, then recovers ---" >&2
start B --require-session --stale-method tools/list --stale-count 2
ask B 2 tools/list
ask B 3 tools/list
ask B 4 tools/call
ask B 5 tools/list
settle B
is_error B 2 -32002
is_result B 3; is_result B 4; is_result B 5
[ "$(notes)" = "0" ] || fail B "expected no list_changed, saw $(notes)"
reactive B 0
[ "$(initializes)" = "3" ] || fail B "expected 3 initializes, saw $(initializes)"
[ "$(http_requests)" -le 12 ] || fail B "expected at most 12 HTTP requests, saw $(http_requests)"
if grep -q 'no session id' "$SRV_ERR"; then
    fail B "a request was sent with no session id"
fi
echo "subtest B: ok ($(http_requests) HTTP requests)" >&2

# ========== C: a real session loss ==========
echo "--- subtest C: refused once: announced once ---" >&2
start C --require-session --stale-method tools/list --stale-count 1
ask C 2 tools/list
if ! wait_for "$OUT" '"id":102[,}]'; then
    fail C "the agent's list requests were not all answered"
fi
ask C 3 tools/call
settle C
is_result C 2; is_result C 3
[ "$(notes)" = "3" ] || fail C "expected 3 list_changed (one announcement), saw $(notes)"
reactive C 3
[ "$(initializes)" = "2" ] || fail C "expected 2 initializes, saw $(initializes)"
[ "$(http_requests)" -le 10 ] || fail C "expected at most 10 HTTP requests, saw $(http_requests)"
echo "subtest C: ok ($(http_requests) HTTP requests)" >&2

# ========== D, E: the connection is reset mid-response ==========
# F, G: the same reset as D, with the wrapper's stderr closed (F) or a
# pipe nobody reads (G). The failed log write used to replace the
# errno of the reset, and the wrapper exited with the request unanswered.
for sub in D E F G; do
    STDERR_MODE=file
    case $sub in
    D)
        echo "--- subtest D: reset after the headers ---" >&2
        start D --reset-method tools/call
        ;;
    E)
        echo "--- subtest E: reset after one event ---" >&2
        start E --reset-method tools/call --reset-after-event
        ;;
    F)
        echo "--- subtest F: reset, stderr closed ---" >&2
        STDERR_MODE=closed
        start F --reset-method tools/call
        ;;
    G)
        echo "--- subtest G: reset, stderr a pipe with no reader ---" >&2
        STDERR_MODE=pipe
        start G --reset-method tools/call
        ;;
    esac
    STDERR_MODE=file
    ask $sub 2 tools/call
    ask $sub 3 tools/list
    ask $sub 4 tools/call
    ask $sub 5 prompts/list
    settle $sub
    is_error $sub 2 -32003; is_error $sub 4 -32003
    is_result $sub 3; is_result $sub 5
    reactive $sub 0
    [ "$(initializes)" = "1" ] || fail $sub "expected 1 initialize, saw $(initializes)"
    [ "$(http_requests)" = "6" ] || fail $sub "expected 6 HTTP requests, saw $(http_requests)"
    echo "subtest $sub: ok" >&2
done

echo "e2e_http_session_recovery_test: ok"
