#!/bin/sh
# Installs deploy/MCU2-Hongguo into persistent /home/thirdparty/hongguo
set -eu

SRC_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
DST="/home/thirdparty/hongguo"

mkdir -p "$DST/bin" "$DST/scripts" "$DST/webapp/tesla.hongguo" "$DST/state"
cp -f "$SRC_DIR/bin/hongguod" "$DST/bin/hongguod"
cp -f "$SRC_DIR/bin/hongguo-shell" "$DST/bin/hongguo-shell"
cp -f "$SRC_DIR/protocol.js" "$DST/protocol.js"
cp -a "$SRC_DIR/scripts/." "$DST/scripts/"
cp -a "$SRC_DIR/webapp/tesla.hongguo/." "$DST/webapp/tesla.hongguo/"
chmod 755 "$DST/scripts/"*.sh

echo "Installed Hongguo Drama Native to $DST"
echo "Start with: sh $DST/scripts/start-hongguo.sh"
