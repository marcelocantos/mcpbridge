#!/bin/sh
# Copyright 2026 Marcelo Cantos
# SPDX-License-Identifier: Apache-2.0
#
# A config with headers_from_file sends the file's contents as a request
# header, read before every request, and a credential problem reaches
# the agent as a -32003 error that says why, without killing the
# session or echoing the value.
#
# The fake server answers 401 to any request that lacks
# X-Fake-Local-Auth: <secret> (the shape of spyder's local-auth gate),
# and its 401 repeats the value it was sent in the reason phrase, a
# header and the body. None of that may reach the agent or the log:
# the wrapper names the status with its own phrase.
#
# Sequence (each step waits for its own response):
#   1. credential file missing              -> -32003 naming file+header
#   2. file written (0600) with the secret  -> success
#   3. file chmod 0644                      -> -32003 naming "mode 0644"
#   4. file 0600 with a wrong value         -> -32003 naming "HTTP 401 Unauthorized"
#   5. file rotated to the secret           -> success
#   6. the secret never appears in wrapper output

set -eu

WRAPPER=./mcpbridge
HTTP_SERVER=./tests/fake_http_mcp

for bin in "$WRAPPER" "$HTTP_SERVER"; do
    if [ ! -x "$bin" ]; then
        echo "http headers_from_file e2e: $bin not built" >&2
        exit 1
    fi
done

TMPDIR_E2E=$(mktemp -d -t mcpbridge-hff.XXXXXX)
WRAPPER_OUT="$TMPDIR_E2E/wrapper.out"
WRAPPER_ERR="$TMPDIR_E2E/wrapper.err"
SERVER_OUT="$TMPDIR_E2E/server.out"
SERVER_ERR="$TMPDIR_E2E/server.err"
INPUT_FIFO="$TMPDIR_E2E/input.fifo"
CONFIG_FILE="$TMPDIR_E2E/config.json"
CRED="$TMPDIR_E2E/local-auth"
SOCK="/tmp/mcpb-hff-$$.sock"
SECRET="FAKE-E2E-SECRET-0123456789-not-real"
mkfifo "$INPUT_FIFO"

cleanup() {
    [ -n "${WRAPPER_PID:-}" ] && kill -TERM "$WRAPPER_PID" 2>/dev/null || true
    [ -n "${SERVER_PID:-}" ]  && kill -TERM "$SERVER_PID"  2>/dev/null || true
    wait 2>/dev/null || true
    if [ "${MCPBRIDGE_KEEP_E2E_LOGS:-}" = "1" ]; then
        echo "http headers_from_file e2e: logs preserved in $TMPDIR_E2E" >&2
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
    echo "http headers_from_file e2e: fake server did not report a port" >&2
    cat "$SERVER_ERR" >&2
    exit 1
fi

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

# wait_for ID: wait up to 5 s for the response line carrying "id":ID.
wait_for() {
    n=0
    while [ $n -lt 100 ]; do
        if grep -q "\"id\":$1[,}]" "$WRAPPER_OUT"; then
            return 0
        fi
        n=$((n+1))
        sleep 0.05
    done
    echo "http headers_from_file e2e: no response for id=$1" >&2
    dump_and_exit
}

response() { grep "\"id\":$1[,}]" "$WRAPPER_OUT" | head -n 1; }

expect_error() {  # ID TEXT
    wait_for "$1"
    line=$(response "$1")
    case "$line" in
        *'"error"'*-32003*|*-32003*'"error"'*) ;;
        *) echo "http headers_from_file e2e: id=$1 should be a -32003 error: $line" >&2; dump_and_exit ;;
    esac
    case "$line" in
        *"$2"*) ;;
        *) echo "http headers_from_file e2e: id=$1 error should mention '$2': $line" >&2; dump_and_exit ;;
    esac
}

expect_ok() {  # ID
    wait_for "$1"
    line=$(response "$1")
    case "$line" in
        *'"result"'*) ;;
        *) echo "http headers_from_file e2e: id=$1 should succeed: $line" >&2; dump_and_exit ;;
    esac
}

send() { printf '%s\n' "$1" >&3; }
init() {
    send "{\"jsonrpc\":\"2.0\",\"id\":$1,\"method\":\"initialize\",\"params\":{\"protocolVersion\":\"2024-11-05\",\"capabilities\":{},\"clientInfo\":{\"name\":\"hff-e2e\",\"version\":\"1\"}}}"
}

# 1. Credential file missing.
init 1
expect_error 1 "X-Fake-Local-Auth"
response 1 | grep -q "$CRED" || {
    echo "http headers_from_file e2e: the error should name the file" >&2; dump_and_exit; }

# 2. File present with the right secret.
printf '%s\n' "$SECRET" >"$CRED"
chmod 0600 "$CRED"
init 2
expect_ok 2

# 3. Loosened mode.
chmod 0644 "$CRED"
init 3
expect_error 3 "mode 0644"
chmod 0600 "$CRED"

# 4. Wrong value: the upstream refuses with "401 bad token <value>".
#    The agent sees the status with the wrapper's own phrase.
printf '%s\n' "FAKE-WRONG-VALUE-not-real" >"$CRED"
init 4
expect_error 4 "HTTP 401 Unauthorized"
if response 4 | grep -q "bad token"; then
    echo "http headers_from_file e2e: the upstream's reason phrase reached the agent" >&2
    dump_and_exit
fi

# 5. Rotated to the right secret, no restart.
printf '%s\n' "$SECRET" >"$CRED"
init 5
expect_ok 5

exec 3>&-
wait "$WRAPPER_PID" 2>/dev/null || true

# 6. The credential never reaches the agent or the log.
if grep -q "$SECRET" "$WRAPPER_OUT" "$WRAPPER_ERR"; then
    echo "http headers_from_file e2e: the credential leaked into wrapper output" >&2
    dump_and_exit
fi
if grep -q "FAKE-WRONG-VALUE" "$WRAPPER_OUT" "$WRAPPER_ERR"; then
    echo "http headers_from_file e2e: a credential leaked into wrapper output" >&2
    dump_and_exit
fi

echo "e2e_http_headers_from_file_test: ok"
