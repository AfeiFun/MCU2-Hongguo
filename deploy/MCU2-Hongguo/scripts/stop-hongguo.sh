#!/bin/sh
set -eu
RUN="/run/thirdparty/hongguo"
PIDFILE="$RUN/hongguod.pid"
if [ -f "$PIDFILE" ]; then
    PID=$(cat "$PIDFILE" 2>/dev/null || true)
    if [ -n "$PID" ] && kill -0 "$PID" 2>/dev/null; then
        kill -TERM "$PID" 2>/dev/null || true
        sleep 1
        kill -KILL "$PID" 2>/dev/null || true
    fi
    rm -f "$PIDFILE"
fi
echo "[hongguo] stopped"
