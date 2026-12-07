#!/bin/sh
# Copyright 2026 Marcelo Cantos
# SPDX-License-Identifier: Apache-2.0
#
# 🎯T52. A 200 HTTP body that is not JSON fails that request and does
# not leave it outstanding. A later call on the same session still
# gets a result.

set -eu

WRAPPER=./mcpbridge
HTTP_SERVER=./tests/fake_http_mcp

for bin in "$WRAPPER" "$HTTP_SERVER"; do
    if [ ! -x "$bin" ]; then
        echo "http malformed body e2e: $bin not built" >&2
        exit 1
    fi
done

WRAPPER_OUT=$(mktemp -t mcpbridge-http-bad.XXXXXX)
WRAPPER_ERR=$(mktemp -t mcpbridge-http-bad.XXXXXX)
SERVER_OUT=$(mktemp -t mcpbridge-http-bad.XXXXXX)
SERVER_ERR=$(mktemp -t mcpbridge-http-bad.XXXXXX)
INPUT_FIFO=$(mktemp -u -t mcpbridge-http-bad.XXXXXX)
CONFIG_FILE=$(mktemp -t mcpbridge-http-bad.XXXXXX.json)
SOCK="/tmp/mcpb-http-bad-$$.sock"
mkfifo "$INPUT_FIFO"

cleanup() {
    [ -n "${WRAPPER_PID:-}" ] && kill -TERM "$WRAPPER_PID" 2>/dev/null || true
    [ -n "${SERVER_PID:-}" ]  && kill -TERM "$SERVER_PID"  2>/dev/null || true
    wait 2>/dev/null || true
    rm -f "$WRAPPER_OUT" "$WRAPPER_ERR" "$SERVER_OUT" "$SERVER_ERR" \
        "$INPUT_FIFO" "$CONFIG_FILE" "$SOCK"
}
trap cleanup EXIT

"$HTTP_SERVER" --port 0 --garbage-method ping \
    >"$SERVER_OUT" 2>"$SERVER_ERR" &
SERVER_PID=$!

PORT=""
i=0
while [ $i -lt 100 ]; do
    if [ -s "$SERVER_OUT" ]; then
        PORT=$(head -n 1 "$SERVER_OUT")
        [ -n "$PORT" ] && break
    fi
    i=$((i + 1))
    sleep 0.05
done
if [ -z "$PORT" ]; then
    echo "http malformed body e2e: fake server did not report a port" >&2
    cat "$SERVER_ERR" >&2
    exit 1
fi

cat >"$CONFIG_FILE" <<EOF
{
  "schema": 2,
  "name": "fake-http-mcp",
  "url": "http://127.0.0.1:$PORT/mcp"
}
EOF

MCPBRIDGE_SOCKET="$SOCK" "$WRAPPER" -v connect "$CONFIG_FILE" \
    <"$INPUT_FIFO" >"$WRAPPER_OUT" 2>"$WRAPPER_ERR" &
WRAPPER_PID=$!

exec 3<>"$INPUT_FIFO"

INIT='{"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2024-11-05","capabilities":{},"clientInfo":{"name":"http-bad","version":"1"}}}'
INITED='{"jsonrpc":"2.0","method":"notifications/initialized"}'
PING='{"jsonrpc":"2.0","id":9,"method":"ping"}'
LIST='{"jsonrpc":"2.0","id":10,"method":"tools/list"}'

printf '%s\n' "$INIT" "$INITED" >&3

i=0
while [ $i -lt 50 ]; do
    if grep -q '"id":1' "$WRAPPER_OUT" 2>/dev/null; then
        break
    fi
    i=$((i + 1))
    sleep 0.05
done

# Ping goes out while RUNNING, so it is in flight when the body arrives.
printf '%s\n' "$PING" >&3
i=0
while [ $i -lt 50 ]; do
    if grep -q '"id":9' "$WRAPPER_OUT" 2>/dev/null; then
        break
    fi
    i=$((i + 1))
    sleep 0.05
done

printf '%s\n' "$LIST" >&3
i=0
while [ $i -lt 50 ]; do
    if grep -q '"id":10' "$WRAPPER_OUT" 2>/dev/null; then
        break
    fi
    i=$((i + 1))
    sleep 0.05
done

fail() {
    echo "http malformed body e2e: $1" >&2
    echo "--- wrapper stdout ---" >&2
    cat "$WRAPPER_OUT" >&2
    echo "--- wrapper stderr ---" >&2
    cat "$WRAPPER_ERR" >&2
    echo "--- server stderr ---" >&2
    cat "$SERVER_ERR" >&2
    exit 1
}

grep -q '"id":9' "$WRAPPER_OUT" || fail "id 9 never appears"
grep '"id":9' "$WRAPPER_OUT" | grep -q '"error"' || fail "id 9 was not an error"
grep -q '"id":10' "$WRAPPER_OUT" || fail "id 10 was not delivered"
grep -q '"tools"' "$WRAPPER_OUT" || fail "id 10 was not a tools/list result"

echo "e2e_http_malformed_body_test: ok"
