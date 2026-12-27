#!/bin/bash
# Cross-compile Tesla MCU2 (Ubuntu 24.04 x86_64, zero-AVX2, glibc 2.39/2.41 compatible)
# binaries and stage deploy/MCU2-Hongguo/ ready to copy onto the car.

set -euo pipefail

REPO_ROOT="$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)"
HG_DIR="$REPO_ROOT"
STAGE_DIR="$REPO_ROOT/deploy/MCU2-Hongguo"

echo "=== 1. Ensuring protocol.js is up to date ==="
if [ ! -f "$HG_DIR/protocol/dist/protocol.js" ]; then
    (cd "$HG_DIR/protocol" && npm run build)
fi

echo "=== 2. Building hongguod, hongguo-shell, test_decode in Ubuntu 24.04 x86_64 Docker ==="
BUILDER="${MCU2_BUILDER_CONTAINER:-}"
if [ -n "$BUILDER" ] && docker ps --format '{{.ID}} {{.Names}}' | grep -q "$BUILDER"; then
    echo "Reusing running builder container: $BUILDER"
    docker exec "$BUILDER" rm -rf /tmp/hg-src /tmp/hg-build
    docker exec "$BUILDER" mkdir -p /tmp/hg-src
    tar -C "$HG_DIR" \
        --exclude=.git --exclude=deploy --exclude=protocol/node_modules --exclude=protocol/dist \
        -cf - . | docker exec -i "$BUILDER" tar -xf - -C /tmp/hg-src
    docker exec -e HONGGUO_LIVE_TEST="${HONGGUO_LIVE_TEST:-0}" "$BUILDER" bash -lc '
set -euo pipefail
cmake -S /tmp/hg-src -B /tmp/hg-build -DCMAKE_BUILD_TYPE=Release -DBUILD_CAR_DAEMON=ON
cmake --build /tmp/hg-build -j"$(nproc)"
AVX_HITS=$(objdump -d /tmp/hg-build/hongguod | grep -E "\bv(mov|add|sub|mul|xor|and|or|pbroadcast|pshuf|perm|fmadd)" | wc -l || true)
echo "AVX/AVX2 instruction count: $AVX_HITS"
test "$AVX_HITS" -eq 0
if [ "${HONGGUO_LIVE_TEST:-0}" = "1" ]; then
    /tmp/hg-build/test_decode /tmp/hg-src/protocol/dist/protocol.js
else
    echo "Skipping live network decode test (set HONGGUO_LIVE_TEST=1 to enable)"
fi
strip --strip-unneeded /tmp/hg-build/hongguod /tmp/hg-build/hongguo-shell
'
    mkdir -p "$STAGE_DIR/bin" "$STAGE_DIR/scripts" "$STAGE_DIR/webapp/tesla.hongguo"
    docker cp "$BUILDER:/tmp/hg-build/hongguod" "$STAGE_DIR/bin/hongguod"
    docker cp "$BUILDER:/tmp/hg-build/hongguo-shell" "$STAGE_DIR/bin/hongguo-shell"
    cp -f "$HG_DIR/protocol/dist/protocol.js" "$STAGE_DIR/protocol.js"
    cp -f "$HG_DIR/scripts/install.sh" "$STAGE_DIR/install.sh"
    cp -f "$HG_DIR/scripts/mount-webapp.sh" "$STAGE_DIR/scripts/mount-webapp.sh"
    cp -f "$HG_DIR/scripts/start-hongguo.sh" "$STAGE_DIR/scripts/start-hongguo.sh"
    cp -f "$HG_DIR/scripts/stop-hongguo.sh" "$STAGE_DIR/scripts/stop-hongguo.sh"
    cp -a "$HG_DIR/webapp/tesla.hongguo/." "$STAGE_DIR/webapp/tesla.hongguo/"
    chmod 755 "$STAGE_DIR/install.sh" "$STAGE_DIR/bin/hongguod" "$STAGE_DIR/bin/hongguo-shell" "$STAGE_DIR/scripts/"*.sh
    (cd "$STAGE_DIR" && shasum -a 256 bin/hongguod bin/hongguo-shell protocol.js install.sh scripts/*.sh webapp/tesla.hongguo/* > SHA256SUMS)
    docker exec "$BUILDER" rm -rf /tmp/hg-src /tmp/hg-build
    echo "=== DONE: Staged at $STAGE_DIR ==="
    exit 0
fi

docker run --rm --platform linux/amd64 \
    -v "$HG_DIR:/src" \
    -v "$STAGE_DIR:/stage" \
    -e HONGGUO_LIVE_TEST="${HONGGUO_LIVE_TEST:-0}" \
    ubuntu:24.04 bash -lc '
set -euo pipefail
export DEBIAN_FRONTEND=noninteractive
apt-get update -qq
apt-get install -y -qq --no-install-recommends \
    build-essential cmake pkg-config ca-certificates \
    libssl-dev zlib1g-dev libasound2-dev \
    libavcodec-dev libavutil-dev libswresample-dev \
    libva-dev libx11-dev libxext-dev libegl-dev libgles-dev libfreetype-dev \
    binutils

cmake -S /src -B /tmp/build -DCMAKE_BUILD_TYPE=Release -DBUILD_CAR_DAEMON=ON
cmake --build /tmp/build -j"$(nproc)"

echo "=== 3. Auditing ELF dynamic libraries (ldd) ==="
ldd /tmp/build/hongguod
ldd /tmp/build/hongguo-shell

echo "=== 4. Auditing Zero-AVX2 (Intel Atom MCU2 safety) ==="
AVX_HITS=$(objdump -d /tmp/build/hongguod | grep -E "\bv(mov|add|sub|mul|xor|and|or|pbroadcast|pshuf|perm|fmadd)" | wc -l || true)
echo "AVX/AVX2 instruction count in hongguod: $AVX_HITS"
if [ "$AVX_HITS" -gt 0 ]; then
    echo "ERROR: Found AVX/AVX2 instructions in hongguod!" >&2
    exit 1
fi

echo "=== 5. Running live end-to-end FFmpeg decode verification (test_decode) ==="
if [ "${HONGGUO_LIVE_TEST:-0}" = "1" ]; then
    /tmp/build/test_decode /src/protocol/dist/protocol.js
else
    echo "Skipping live network test; set HONGGUO_LIVE_TEST=1 to enable."
fi

echo "=== 6. Staging deployment package ==="
strip --strip-unneeded /tmp/build/hongguod /tmp/build/hongguo-shell
mkdir -p /stage/bin /stage/scripts /stage/webapp/tesla.hongguo
cp -f /tmp/build/hongguod /stage/bin/hongguod
cp -f /tmp/build/hongguo-shell /stage/bin/hongguo-shell
cp -f /src/protocol/dist/protocol.js /stage/protocol.js
cp -f /src/scripts/install.sh /stage/install.sh
cp -f /src/scripts/mount-webapp.sh /stage/scripts/mount-webapp.sh
cp -f /src/scripts/start-hongguo.sh /stage/scripts/start-hongguo.sh
cp -f /src/scripts/stop-hongguo.sh /stage/scripts/stop-hongguo.sh
cp -a /src/webapp/tesla.hongguo/. /stage/webapp/tesla.hongguo/
chmod 755 /stage/install.sh /stage/bin/hongguod /stage/bin/hongguo-shell /stage/scripts/*.sh
(cd /stage && sha256sum bin/hongguod bin/hongguo-shell protocol.js install.sh scripts/*.sh webapp/tesla.hongguo/* > SHA256SUMS)
ls -lh /stage/bin/hongguod /stage/bin/hongguo-shell /stage/protocol.js
'

echo "=== DONE: Staged at $STAGE_DIR ==="
