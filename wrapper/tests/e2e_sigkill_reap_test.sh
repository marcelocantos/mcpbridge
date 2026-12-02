#!/bin/sh
# Copyright 2026 Marcelo Cantos
# SPDX-License-Identifier: Apache-2.0
#
# 🎯T49. SIGKILL of the wrapper must close the daemon connection
# (serve returns, and its cleanup runs OnDeregister) and must reap
# the stdio child. The child under test is the one spawned after a
# reload, while the daemon socket is already open. stdio_stop does
# not run on SIGKILL, so a surviving child is a failure.
#
# FAKE_MCP_IGNORE_EOF makes that child ignore stdin EOF and SIGPIPE.
# Closing the pipe when the wrapper dies must not be what reaps it;
# only the monitor's SIGTERM/SIGKILL does.
#
# The daemon is a private process on a temp socket. This does not
# touch the installed LaunchAgent.

set -eu

WRAPPER=./mcpbridge
DAEMON=../daemon/mcpbridge-daemon
CHILD=./tests/fake_mcp

for bin in "$WRAPPER" "$DAEMON" "$CHILD"; do
    if [ ! -x "$bin" ]; then
        echo "sigkill reap e2e: $bin not built" >&2
        exit 1
    fi
done

SOCK="/tmp/mcpb-sigkill-$$.sock"
CFGDIR=$(mktemp -d -t mcpb-sigkill-cfg.XXXXXX)
PIDFILE=$(mktemp -t mcpb-sigkill-pid.XXXXXX)
LAUNCHER=$(mktemp -t mcpb-sigkill-launch.XXXXXX)
WRAPPER_OUT=$(mktemp -t mcpb-sigkill-out.XXXXXX)
WRAPPER_ERR=$(mktemp -t mcpb-sigkill-err.XXXXXX)
DAEMON_ERR=$(mktemp -t mcpb-sigkill-daemon.XXXXXX)
INPUT_FIFO=$(mktemp -u -t mcpb-sigkill-fifo.XXXXXX)
CONFIG_FILE=$(mktemp -t mcpb-sigkill.XXXXXX.json)
CHILD_PID=""
mkfifo "$INPUT_FIFO"

CHILD_ABS=$(cd "$(dirname "$CHILD")" && pwd)/$(basename "$CHILD")
LAUNCHER_ABS=$(cd "$(dirname "$LAUNCHER")" && pwd)/$(basename "$LAUNCHER")
cat >"$LAUNCHER" <<'EOF'
#!/bin/sh
printf '%s\n' "$$" > "$1"
exec "$2"
EOF
chmod +x "$LAUNCHER"

cat >"$CONFIG_FILE" <<EOF
{
  "schema": 2,
  "name": "sigkill-reap",
  "command": "$LAUNCHER_ABS",
  "args": ["$PIDFILE", "$CHILD_ABS"],
  "source": {"type": "brew", "formula": "x/y/fake-mcp"}
}
EOF

cleanup() {
    if [ -n "${CHILD_PID:-}" ]; then
        kill -TERM "$CHILD_PID" 2>/dev/null || true
    fi
    if [ -n "${WRAPPER_PID:-}" ]; then
        kill -TERM "$WRAPPER_PID" 2>/dev/null || true
    fi
    if [ -n "${DAEMON_PID:-}" ]; then
        kill -TERM "$DAEMON_PID" 2>/dev/null || true
    fi
    wait 2>/dev/null || true
    rm -f "$WRAPPER_OUT" "$WRAPPER_ERR" "$DAEMON_ERR" "$INPUT_FIFO" \
          "$SOCK" "$CONFIG_FILE" "$PIDFILE" "$LAUNCHER"
    rm -rf "$CFGDIR"
}
trap cleanup EXIT

MCPBRIDGE_CONFIG_DIR="$CFGDIR" MCPBRIDGE_SOCKET="$SOCK" \
    "$DAEMON" -v 2>"$DAEMON_ERR" &
DAEMON_PID=$!

i=0
while [ "$i" -lt 100 ]; do
    [ -S "$SOCK" ] && break
    i=$((i + 1))
    sleep 0.05
done
if [ ! -S "$SOCK" ]; then
    echo "sigkill reap e2e: daemon did not create socket" >&2
    cat "$DAEMON_ERR" >&2
    exit 1
fi

FAKE_MCP_IGNORE_EOF=1 MCPBRIDGE_SOCKET="$SOCK" "$WRAPPER" -v connect "$CONFIG_FILE" \
    <"$INPUT_FIFO" >"$WRAPPER_OUT" 2>"$WRAPPER_ERR" &
WRAPPER_PID=$!
exec 3<>"$INPUT_FIFO"

INIT='{"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2024-11-05","capabilities":{},"clientInfo":{"name":"sigkill-e2e","version":"1"}}}'
INITED='{"jsonrpc":"2.0","method":"notifications/initialized"}'
LIST='{"jsonrpc":"2.0","id":2,"method":"tools/list"}'
printf '%s\n' "$INIT" >&3
printf '%s\n' "$INITED" >&3
printf '%s\n' "$LIST" >&3

i=0
while [ "$i" -lt 80 ]; do
    if grep -q '"id":2' "$WRAPPER_OUT"; then
        break
    fi
    i=$((i + 1))
    sleep 0.05
done
if ! grep -q '"id":2' "$WRAPPER_OUT"; then
    echo "sigkill reap e2e: session did not come up" >&2
    cat "$WRAPPER_ERR" >&2
    cat "$DAEMON_ERR" >&2
    exit 1
fi
pid1=$(cat "$PIDFILE")

kill -HUP "$DAEMON_PID"

i=0
pid2=""
while [ "$i" -lt 80 ]; do
    if grep -q "reload complete" "$WRAPPER_ERR" && [ -f "$PIDFILE" ]; then
        pid2=$(cat "$PIDFILE")
        if [ -n "$pid2" ] && [ "$pid2" != "$pid1" ]; then
            break
        fi
    fi
    i=$((i + 1))
    sleep 0.05
done
if [ -z "$pid2" ] || [ "$pid2" = "$pid1" ]; then
    echo "sigkill reap e2e: reload did not spawn a new child" >&2
    echo "pid1=$pid1 pid2=$pid2" >&2
    cat "$WRAPPER_ERR" >&2
    cat "$DAEMON_ERR" >&2
    exit 1
fi
CHILD_PID=$pid2

kill -KILL "$WRAPPER_PID" 2>/dev/null || true
WRAPPER_PID=""

# The child must die quickly: that is the monitor's signal, and a
# child that ignores EOF would still be here if the monitor did not
# kill it. The daemon's "conn: wrapper closed" line is written only
# after OnRegister returns and the read loop sees EOF, which under
# load can lag the kill by more than a couple of seconds.
i=0
child_dead=0
while [ "$i" -lt 60 ]; do
    if ! kill -0 "$pid2" 2>/dev/null; then
        child_dead=1
        break
    fi
    i=$((i + 1))
    sleep 0.05
done
if [ "$child_dead" -ne 1 ]; then
    echo "sigkill reap e2e: stdio child $pid2 still alive after wrapper SIGKILL" >&2
    exit 1
fi
CHILD_PID=""

i=0
daemon_closed=0
while [ "$i" -lt 400 ]; do
    if grep -q "conn: wrapper closed" "$DAEMON_ERR"; then
        daemon_closed=1
        break
    fi
    i=$((i + 1))
    sleep 0.05
done

if [ "$daemon_closed" -ne 1 ]; then
    echo "sigkill reap e2e: daemon serve did not return (no 'conn: wrapper closed')" >&2
    cat "$DAEMON_ERR" >&2
    exit 1
fi

echo "e2e_sigkill_reap_test: ok"
