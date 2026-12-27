#!/bin/sh
# Coexists cleanly with MCU2-CarPlay (/usr/tesla/UI/assets/web-apps bind-mount).
# Zero writes to read-only rootfs; cold reboot reverts cleanly to stock.

set -eu

PERSIST_APP="/home/thirdparty/hongguo/webapp/tesla.hongguo"
STAGE_DIR="/run/thirdparty/hongguo/web-apps"
TARGET="/usr/tesla/UI/assets/web-apps"

is_mounted() {
    grep -q " $TARGET " /proc/mounts 2>/dev/null
}

restart_qtcar_safely() {
    echo "[hongguo-webapp] Restarting /service/qtcar..."
    sv restart /service/qtcar
    sleep 10
    NEW_PID=$(pidof QtCar 2>/dev/null || true)
    if [ -z "$NEW_PID" ]; then
        echo "[hongguo-webapp] ERROR: QtCar did not come up; rolling back!" >&2
        rm -rf "$TARGET/tesla.hongguo" 2>/dev/null || true
        sv restart /service/qtcar || true
        exit 1
    fi
    echo "[hongguo-webapp] QtCar healthy (PID=$NEW_PID)"
}

do_mount() {
    NO_RESTART=0
    if [ "${1:-}" = "--no-restart" ]; then NO_RESTART=1; fi

    if [ ! -f "$PERSIST_APP/webapp.json" ] || [ ! -f "$PERSIST_APP/config" ]; then
        echo "[hongguo-webapp] ERROR: Missing assets in $PERSIST_APP" >&2
        exit 1
    fi

    if is_mounted; then
        echo "[hongguo-webapp] Updating tesla.hongguo in-place on existing bind-mount (preserving tesla.carplay & siblings)..."
        rm -rf "$TARGET/tesla.hongguo.new"
        cp -a "$PERSIST_APP" "$TARGET/tesla.hongguo.new"
        chmod -R a+rX "$TARGET/tesla.hongguo.new"
        rm -rf "$TARGET/tesla.hongguo"
        mv "$TARGET/tesla.hongguo.new" "$TARGET/tesla.hongguo"
    else
        rm -rf "$STAGE_DIR"
        mkdir -p "$STAGE_DIR"
        cp -a "$TARGET/." "$STAGE_DIR/"
        cp -a "$PERSIST_APP" "$STAGE_DIR/tesla.hongguo"
        chmod -R a+rX "$STAGE_DIR"
        mount --bind "$STAGE_DIR" "$TARGET"
        echo "[hongguo-webapp] Bind-mounted $STAGE_DIR -> $TARGET"
    fi

    if [ "$NO_RESTART" -eq 0 ]; then
        restart_qtcar_safely
    fi
}

do_umount() {
    if is_mounted; then
        rm -rf "$TARGET/tesla.hongguo" 2>/dev/null || true
        # Only umount if our own stage dir is mounted (do not disturb CarPlay's bind-mount)
        if grep -q "$STAGE_DIR $TARGET " /proc/mounts 2>/dev/null; then
            umount "$TARGET" || true
            rm -rf "$STAGE_DIR"
        fi
    fi
    restart_qtcar_safely
}

case "${1:-mount}" in
    mount)  do_mount "${2:-}" ;;
    umount) do_umount ;;
    *) echo "Usage: $0 {mount [--no-restart]|umount}" >&2; exit 2 ;;
esac
