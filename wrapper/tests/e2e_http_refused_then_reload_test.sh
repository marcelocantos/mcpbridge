#!/bin/sh
# Copyright 2026 Marcelo Cantos
# SPDX-License-Identifier: Apache-2.0
#
# One response per request id, across a refusal followed by a reload.
#
# A tools/call the upstream refuses (401) is answered with -32003. That
# answer used to leave the id on the wrapper's in-flight list, so the
# next backend reload "settled" it and the agent received a second,
# different answer for a call it already had one for ("backend cycled
# during call; please retry").
#
# Sequence (each step waits for its own response):
#   1. initialize, initialized, tools/list (id 2)       -> success
#   2. credential made wrong; tools/call (id 3)         -> -32003, HTTP 401
#   3. credential restored; server session rotated;
#      tools/call (id 4)                                -> -32002, and a reload
#   4. tools/list (id 5), sent during the reload        -> success afterwards
#   5. every id has exactly one response; no "backend cycled" answer;
#      neither credential value appears in the wrapper's output, though
#      the server's 401 repeats the value it was sent.

set -eu

WRAPPER=./mcpbridge
HTTP_SERVER=./tests/fake_http_mcp
NAME="http refused-then-reload e2e"

for bin in "$WRAPPER" "$HTTP_SERVER"; do
    if [ ! -x "$bin" ]; then
        echo "$NAME: $bin not built" >&2
        exit 1
    fi
done

TMPDIR_E2E=$(mktemp -d -t mcpbridge-rtr.XXXXXX)
WRAPPER_OUT="$TMPDIR_E2E/wrapper.out"
WRAPPER_ERR="$TMPDIR_E2E/wrapper.err"
SERVER_OUT="$TMPDIR_E2E/server.out"
SERVER_ERR="$TMPDIR_E2E/server.err"
INPUT_FIFO="$TMPDIR_E2E/input.fifo"
CONFIG_FILE="$TMPDIR_E2E/config.json"
CRED="$TMPDIR_E2E/local-auth"
SOCK="/tmp/mcpb-rtr-$$.sock"
SECRET="FAKE-E2E-SECRET-0123456789-not-real"
WRONG="FAKE-WRONG-VALUE-not-real"
mkfifo "$INPUT_FIFO"

cleanup() {
    [ -n "${WRAPPER_PID:-}" ] && kill -TERM "$WRAPPER_PID" 2>/dev/null || true
    [ -n "${SERVER_PID:-}" ]  && kill -TERM "$SERVER_PID"  2>/dev/null || true
    wait 2>/dev/null || true
    if [ "${MCPBRIDGE_KEEP_E2E_LOGS:-}" = "1" ]; then
        echo "$NAME: logs preserved in $TMPDIR_E2E" >&2
        return
    fi
    rm -rf "$TMPDIR_E2E" "$SOCK"
}
trap cleanup EXIT

"$HTTP_SERVER" --port 0 --require-header "X-Fake-Local-Auth=$SECRET" -v \
    >"$SERVER_OUT" 2>"$SERVER_ERR" &
SERVER_PID=$!

PORT=""
i=0
while [ $i -lt 100 ]; do
    if [ -s "$SERVER_OUT" ]; then
        PORT=$(head -n 1 "$SERVER_OUT")
        [ -n "$PORT" ] && break
    fi
    i=$((i+1))
    sleep 0.05
done
if [ -z "$PORT" ]; then
    echo "$NAME: fake server did not report a port" >&2
    cat "$SERVER_ERR" >&2
    exit 1
fi

printf '%s\n' "$SECRET" >"$CRED"
chmod 0600 "$CRED"
cat >"$CONFIG_FILE" <<CFG
{
  "schema": 2,
  "name": "fake-http-mcp",
  "url": "http://127.0.0.1:$PORT/mcp",
  "headers_from_file": { "X-Fake-Local-Auth": "$CRED" }
}
CFG

MCPBRIDGE_SOCKET="$SOCK" "$WRAPPER" -v connect "$CONFIG_FILE" \
    <"$INPUT_FIFO" >"$WRAPPER_OUT" 2>"$WRAPPER_ERR" &
WRAPPER_PID=$!
exec 3<>"$INPUT_FIFO"

dump_and_exit() {
    echo "--- wrapper stdout ---" >&2
    cat "$WRAPPER_OUT" >&2
    echo "--- wrapper stderr ---" >&2
    cat "$WRAPPER_ERR" >&2
    echo "--- server stderr ---" >&2
    cat "$SERVER_ERR" >&2
    exit 1
}

# wait_for ID: wait up to 5 s for a response line carrying "id":ID.
wait_for() {
    n=0
    while [ $n -lt 100 ]; do
        if grep -q "\"id\":$1[,}]" "$WRAPPER_OUT"; then
            return 0
        fi
        n=$((n+1))
        sleep 0.05
    done
    echo "$NAME: no response for id=$1" >&2
    dump_and_exit
}

# wait_log TEXT: wait up to 5 s for a wrapper log line.
wait_log() {
    n=0
    while [ $n -lt 100 ]; do
        if grep -q "$1" "$WRAPPER_ERR"; then
            return 0
        fi
        n=$((n+1))
        sleep 0.05
    done
    echo "$NAME: the wrapper never logged '$1'" >&2
    dump_and_exit
}

response() { grep "\"id\":$1[,}]" "$WRAPPER_OUT" | head -n 1; }

expect_in() {  # ID TEXT WHAT
    case "$(response "$1")" in
        *"$2"*) ;;
        *) echo "$NAME: id=$1 $3: $(response "$1")" >&2; dump_and_exit ;;
    esac
}

send() { printf '%s\n' "$1" >&3; }

# 1. Handshake and a first call, with the right credential.
send '{"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2024-11-05","capabilities":{},"clientInfo":{"name":"rtr-e2e","version":"1"}}}'
wait_for 1
send '{"jsonrpc":"2.0","method":"notifications/initialized"}'
send '{"jsonrpc":"2.0","id":2,"method":"tools/list"}'
wait_for 2
expect_in 2 '"result"' "should succeed"

# 2. The credential goes wrong; the upstream refuses the tool call.
printf '%s\n' "$WRONG" >"$CRED"
send '{"jsonrpc":"2.0","id":3,"method":"tools/call","params":{"name":"x","arguments":{}}}'
wait_for 3
expect_in 3 '-32003' "should be the upstream-request-failed error"
expect_in 3 'HTTP 401 Unauthorized' "should name the status"

# 3. Credential restored; the server forgets the session. The next tool
#    call finds it stale, is answered -32002, and the wrapper reloads.
printf '%s\n' "$SECRET" >"$CRED"
kill -USR1 "$SERVER_PID"
sleep 0.1
send '{"jsonrpc":"2.0","id":4,"method":"tools/call","params":{"name":"y","arguments":{}}}'
wait_for 4
expect_in 4 '-32002' "should be the session-reset error"

# 4. A read sent while the reload is under way is held and then served.
send '{"jsonrpc":"2.0","id":5,"method":"tools/list"}'
wait_for 5
expect_in 5 '"result"' "should succeed after the reload"
wait_log 'upstream: cycling.*complete'

exec 3>&-
wait "$WRAPPER_PID" 2>/dev/null || true

# 5. Exactly one response per id.
for id in 1 2 3 4 5; do
    count=$(grep -c "\"id\":$id[,}]" "$WRAPPER_OUT" || true)
    if [ "$count" != "1" ]; then
        echo "$NAME: id=$id has $count responses, want exactly 1" >&2
        dump_and_exit
    fi
done
if grep -q 'backend cycled' "$WRAPPER_OUT"; then
    echo "$NAME: a call that was already answered was settled again at the reload" >&2
    dump_and_exit
fi
# The reload must really have happened, or the check above proves nothing.
if ! grep -q 'swap: starting new child' "$WRAPPER_ERR"; then
    echo "$NAME: the reload did not happen" >&2
    dump_and_exit
fi

# The server's 401 repeated the wrong value; neither value may surface.
if ! grep -q 'response: 401' "$SERVER_ERR"; then
    echo "$NAME: the server never refused a request" >&2
    dump_and_exit
fi
if grep -q -e "$SECRET" -e "$WRONG" -e 'bad token' "$WRAPPER_OUT" "$WRAPPER_ERR"; then
    echo "$NAME: a credential or the upstream's reason phrase leaked into wrapper output" >&2
    dump_and_exit
fi

echo "e2e_http_refused_then_reload_test: ok"
