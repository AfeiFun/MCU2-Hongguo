#!/bin/sh
# Car-side launcher for native Tesla MCU2 Hongguo Drama (hongguod)
# Coexists with carplayd; pins strictly to CPU 0,2,3 (isolcpus=1 untouched) and outside /udevd memcg.

set -eu

PERSIST="/home/thirdparty/hongguo"
RUN="/run/thirdparty/hongguo"
PIDFILE="$RUN/hongguod.pid"
LOGFILE="$RUN/hongguod.log"

REFRESH_ICON=0
EXTRA_ARGS=""
while [ $# -gt 0 ]; do
    case "$1" in
        --refresh-icon) REFRESH_ICON=1 ;;
        *) EXTRA_ARGS="$EXTRA_ARGS $1" ;;
    esac
    shift
done

# 1. Stop previous hongguod cleanly
if [ -f "$PIDFILE" ]; then
    OLD_PID=$(cat "$PIDFILE" 2>/dev/null || true)
    if [ -n "$OLD_PID" ] && kill -0 "$OLD_PID" 2>/dev/null; then
        echo "[hongguo] Stopping previous hongguod (PID=$OLD_PID)..."
        kill -TERM "$OLD_PID" 2>/dev/null || true
        n=0
        while kill -0 "$OLD_PID" 2>/dev/null && [ "$n" -lt 25 ]; do
            n=$((n + 1))
            sleep 0.2
        done
        kill -KILL "$OLD_PID" 2>/dev/null || true
    fi
    rm -f "$PIDFILE"
fi

# 2. Ensure native Hongguo icon is mounted (coexists with CarPlay bind-mount)
if [ "$REFRESH_ICON" -eq 1 ] || [ ! -d "/usr/tesla/UI/assets/web-apps/tesla.hongguo" ]; then
    sh "$PERSIST/scripts/mount-webapp.sh" mount
fi

# 3. Stage executable binaries into tmpfs /run/thirdparty/hongguo (since /home is noexec)
mkdir -p "$RUN" "$PERSIST/state"
chmod 755 "$RUN"
chmod 700 "$PERSIST/state"
cp -f "$PERSIST/bin/hongguod" "$RUN/hongguod"
chmod 755 "$RUN/hongguod"
cp -f "$PERSIST/bin/hongguo-shell" "$RUN/hongguo-shell"
chmod 755 "$RUN/hongguo-shell"

# 4. Launch hongguod pinned to CPU 0,2,3 and moved out of /udevd memcg
export DISPLAY=":0"
export MESA_SHADER_CACHE_DISABLE="true"
if [ -f "/home/tesla/.Xauthority" ]; then
    export XAUTHORITY="/home/tesla/.Xauthority"
fi

if [ -s "$LOGFILE" ]; then
    mv -f "$LOGFILE" "$LOGFILE.1" 2>/dev/null || true
fi
: > "$LOGFILE"

setsid sh -c '
    echo $$ > /sys/fs/cgroup/memory/tasks 2>/dev/null || true
    renice -n 0 $$ >/dev/null 2>&1 || true
    exec taskset -c 0,2,3 "$@"
' hongguod-launcher "$RUN/hongguod" \
    --protocol "$PERSIST/protocol.js" \
    --state-dir "$PERSIST/state" \
    --geom-file "/opt/games/run/i2v/chromium.touch-WebApp.tesla.hongguo-cid.geometry" \
    --shell-sock "$RUN/shell.sock" \
    --touch-dev "/dev/input/event1" \
    --font "/usr/share/fonts/noto/NotoSansCJKsc-Regular.otf" \
    --webapp-json "$PERSIST/webapp/tesla.hongguo/webapp.json" \
    $EXTRA_ARGS </dev/null >>"$LOGFILE" 2>&1 &

NEW_PID=$!
echo "$NEW_PID" > "$PIDFILE"
sleep 1
if kill -0 "$NEW_PID" 2>/dev/null; then
    echo "[hongguo] STARTED hongguod PID=$NEW_PID (log: $LOGFILE)"
    head -n 15 "$LOGFILE"
else
    echo "[hongguo] FAILED to start hongguod!" >&2
    cat "$LOGFILE" >&2
    exit 1
fi
