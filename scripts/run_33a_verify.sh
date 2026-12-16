#!/usr/bin/env bash
set -euo pipefail

# Iteration 33a verification:
# Fixes the 8.2 GB bindless_nd_textures memory bomb caught by 32z [mem-prof] (probing guest
# readability BEFORE allocating Cube/2DArray/3D Metal textures, checking 3D RTs first, and
# bounding per-texture <=16 MB & total ND cache <=512 MB), plus RT variant pool & full-hash.
# Usage: bash /Users/DAG294/my-ps5-emu/scripts/run_33a_verify.sh
MANIFEST="/Users/DAG294/my-ps5-emu/build/bbcpu-release/build_manifest.txt"
BUILD_BIN="/Users/DAG294/my-ps5-emu/build/bbcpu-release/src/app/my_ps5_emu"
APP_BIN="/Users/DAG294/my-ps5-emu/build/games/Marvel's Wolverine.app/Contents/MacOS/GameRuntime"

MANIFEST_LABEL=$(grep '^label=' "$MANIFEST" | head -1 | cut -d= -f2-)
MANIFEST_SHA=$(grep '^sha256=' "$MANIFEST" | head -1 | cut -d= -f2-)
ACTUAL_BUILD_SHA=$(shasum -a 256 "$BUILD_BIN" | awk '{print $1}')

if [ "$MANIFEST_LABEL" != "gemini-33a" ] || [ "$ACTUAL_BUILD_SHA" != "$MANIFEST_SHA" ]; then
  echo "ERROR: Manifest mismatch (expected gemini-33a, got $MANIFEST_LABEL)" >&2
  exit 3
fi
echo "Verified build manifest: label=$MANIFEST_LABEL sha256=$ACTUAL_BUILD_SHA"

ctest --test-dir /Users/DAG294/my-ps5-emu/build/bbcpu-release --output-on-failure

INSTALL_TS=$(date +%Y%m%d-%H%M%S)
INSTALL_BK="/Users/DAG294/my-ps5-emu-backups/gemini-33a-install-${INSTALL_TS}"
mkdir -p "$INSTALL_BK"
cp "$BUILD_BIN" "$INSTALL_BK/GameRuntime.gemini-33a"
codesign --force --sign - "$INSTALL_BK/GameRuntime.gemini-33a"
rm -f "$APP_BIN"
cp "$INSTALL_BK/GameRuntime.gemini-33a" "$APP_BIN"
cmp "$INSTALL_BK/GameRuntime.gemini-33a" "$APP_BIN"
INSTALLED_SHA=$(shasum -a 256 "$APP_BIN" | awk '{print $1}')
echo "Installed 33a -> $APP_BIN"
echo "BUILD_BIN_SHA256=$ACTUAL_BUILD_SHA"
echo "INSTALLED_BIN_SHA256=$INSTALLED_SHA"

TS=$(date +%Y%m%d-%H%M%S)
BK="/Users/DAG294/my-ps5-emu-backups/gemini-33a-nd_cap_pool-${TS}"
mkdir -p "$BK/run"
LAUNCH_ENV="PS5_BINDLESS_ND_MAX_MB=512(default) PS5_CS_RT_RECREATE=1(default) PS5_TEX_FULL_HASH=1(default) PS5_BINDLESS_TEX=1 PS5_CLEAR_714C6C=1 PS5_PAD_AUTOPRESS=0x4000,85000,4000,400 PS5_VM_RESERVE_OVERWRITE=1 PS5_USER_LOGIN_EVENT=1 PS5_HLE_ERR_LOG=1 PS5_TEX3D_ENABLE=1(default) PS5_TEX_RESIDENT_MIPS=1(default) PS5_TEX_RETRY_NIL=1(default) PS5_AUDIO_OUT=1 PS5_LEAD1_WRITEBACK=0 PS5_MUBUF_ATOMICS=1 PS5_MIMG_ATOMICS=0 PS5_INDIRECT_CAP=65536 PS5_SKIP_DRAW_PS=0x71d0ed1f00"
{
  echo "label=gemini-33a"
  echo "tag=nd_cap_pool"
  echo "timestamp=$(date)"
  echo "BUILD_BIN_SHA256=$ACTUAL_BUILD_SHA"
  echo "INSTALLED_BIN_SHA256=$INSTALLED_SHA"
  echo "LAUNCH_ENV=$LAUNCH_ENV"
} > "$BK/run/provenance.txt"

echo "================================================================"
echo "=== 33a RUN: nd_cap_pool (180s, 512MB ND cap + RT pool + full hash) ==="
cat "$BK/run/provenance.txt"
echo "================================================================"

rm -f /tmp/wolv-32u-*.ppm /tmp/wolv-32v-hdr-*.ppm /tmp/wolv-32w-*.ppm
bash /Users/DAG294/grokie-tools/run.sh "$BK/run" 180000 \
  PS5_BINDLESS_TEX=1 \
  PS5_CLEAR_714C6C=1 \
  PS5_PAD_AUTOPRESS=0x4000,85000,4000,400 \
  PS5_VM_RESERVE_OVERWRITE=1 \
  PS5_USER_LOGIN_EVENT=1 \
  PS5_HLE_ERR_LOG=1 \
  PS5_AUDIO_OUT=1 \
  PS5_LEAD1_WRITEBACK=0 \
  PS5_MUBUF_ATOMICS=1 \
  PS5_MIMG_ATOMICS=0 \
  PS5_INDIRECT_CAP=65536 \
  PS5_SKIP_DRAW_PS=0x71d0ed1f00

while [ ! -f "$BK/run/end.txt" ]; do sleep 2; done

for ppm in /tmp/wolv-32u-*.ppm /tmp/wolv-32v-hdr-*.ppm /tmp/wolv-32w-*.ppm; do
  [ -f "$ppm" ] || continue
  base=$(basename "$ppm" .ppm)
  mv "$ppm" "$BK/run/${base}.ppm"
  sips -s format png "$BK/run/${base}.ppm" --out "$BK/run/${base}.png" >/dev/null 2>&1 || true
done

echo "=== 33a SUMMARY ($BK/run) ==="
echo "--- PROGRESS ---"
grep '\[PROGRESS\]' "$BK/run/console.log" | tail -n 2
echo "--- WATCHDOG / FLIP-FREEZE ---"
grep -E '\[gpu-watchdog\]|\[gpu-deadline\]|\[flip-freeze\]' "$BK/run/console.log" | tail -n 8 || echo "(none)"
echo "--- MEMORY BREAKDOWN (EVERY 5s, FIRST 4 + LAST 8) ---"
grep '\[mem-prof\]' "$BK/run/console.log" | head -n 4 || echo "(none)"
echo "..."
grep '\[mem-prof\]' "$BK/run/console.log" | tail -n 8 || echo "(none)"
echo "--- RT VARIANT ALLOCATIONS ---"
grep '\[rt-variant-alloc\]' "$BK/run/console.log" | head -n 24 || echo "(none)"
echo "--- RAW T# SIDE-BY-SIDE (WRITER vs COMP_TEX0) ---"
grep '\[hdr-tsharp-cmp\]' "$BK/run/console.log" || echo "(none)"
echo "--- CS 0x71d03f8800 TWO OUTPUTS IN 2560x1440 ---"
grep '\[cs3f8800-out\]' "$BK/run/console.log" || echo "(none)"
echo "--- HDR PASS STATS ---"
grep '\[hdr-pass-stat\]' "$BK/run/console.log" | head -n 16 || echo "(none)"
echo "DONE 33a: $BK/run"
