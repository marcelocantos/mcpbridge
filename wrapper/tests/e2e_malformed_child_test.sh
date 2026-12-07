#!/bin/sh
# Copyright 2026 Marcelo Cantos
# SPDX-License-Identifier: Apache-2.0
#
# 🎯T52. A child line that does not parse still answers the one
# in-flight request. A later well-formed line for a different id is
# still delivered. A garbage line on the agent's own stdin is not
# settled as if it were a child reply.

set -eu

BIN=./mcpbridge
CHILD=./tests/fake_mcp

if [ ! -x "$BIN" ] || [ ! -x "$CHILD" ]; then
    echo "malformed-child e2e: binaries not built" >&2
    exit 1
fi

OUT=$(mktemp -t mcpbridge-badchild.XXXXXX)
ERR=$(mktemp -t mcpbridge-badchild.XXXXXX)
CFG=$(mktemp -t mcpbridge-badchild.XXXXXX.json)
INPUT_FIFO=$(mktemp -u -t mcpbridge-badchild.XXXXXX)
mkfifo "$INPUT_FIFO"

CHILD_ABS=$(cd "$(dirname "$CHILD")" && pwd)/$(basename "$CHILD")
cat >"$CFG" <<EOF
{
  "schema": 2,
  "name": "fake-mcp",
  "command": "$CHILD_ABS",
  "args": []
}
EOF

cleanup() {
    [ -n "${WRAPPER_PID:-}" ] && kill -TERM "$WRAPPER_PID" 2>/dev/null || true
    wait 2>/dev/null || true
    rm -f "$OUT" "$ERR" "$CFG" "$INPUT_FIFO"
}
trap cleanup EXIT

fail() {
    echo "malformed-child e2e: $1" >&2
    echo "--- wrapper stdout ---" >&2
    cat "$OUT" >&2
    echo "--- wrapper stderr ---" >&2
    cat "$ERR" >&2
    exit 1
}

# Absent socket: this test must not dial the installed daemon.
FAKE_MCP_GARBAGE_REQUESTS=1 \
MCPBRIDGE_SOCKET="/tmp/mcpb-badchild-$$.sock" \
    "$BIN" -v connect "$CFG" <"$INPUT_FIFO" >"$OUT" 2>"$ERR" &
WRAPPER_PID=$!

exec 3<>"$INPUT_FIFO"

# The agent's own unparseable line must not be answered as a child reply.
printf '%s\n' '{not json}' >&3

INIT='{"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2024-11-05","capabilities":{},"clientInfo":{"name":"bad-child","version":"1"}}}'
INITED='{"jsonrpc":"2.0","method":"notifications/initialized"}'
PING='{"jsonrpc":"2.0","id":9,"method":"ping"}'
LIST='{"jsonrpc":"2.0","id":10,"method":"tools/list"}'

printf '%s\n' "$INIT" >&3
printf '%s\n' "$INITED" >&3

i=0
while [ $i -lt 50 ]; do
    if grep -q '"id":1' "$OUT" 2>/dev/null; then
        break
    fi
    i=$((i + 1))
    sleep 0.05
done
grep -q '"id":1' "$OUT" || fail "initialize never completed"
grep -q '"error"' "$OUT" && fail "agent stdin garbage was settled as a child reply"

# One outstanding request. The child writes {not json}.
printf '%s\n' "$PING" >&3
i=0
while [ $i -lt 50 ]; do
    if grep -q '"id":9' "$OUT" 2>/dev/null; then
        break
    fi
    i=$((i + 1))
    sleep 0.05
done
grep -q '"id":9' "$OUT" || fail "id 9 never appears"
grep -q '"error"' "$OUT" || fail "id 9 was not an error"

# A following request is still served.
printf '%s\n' "$LIST" >&3
i=0
while [ $i -lt 50 ]; do
    if grep -q '"id":10' "$OUT" 2>/dev/null; then
        break
    fi
    i=$((i + 1))
    sleep 0.05
done
grep -q '"id":10' "$OUT" || fail "id 10 was not delivered"
grep -q '"tools"' "$OUT" || fail "id 10 was not a tools/list result"

echo "e2e_malformed_child_test: ok"
