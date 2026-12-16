#!/usr/bin/env bash
set -euo pipefail

# Iteration 32w verification (Claude Round 105 items 1-6):
# (1) [cs3f8800-out]: stats of cs:0x71d03f8800's two outputs (0x716fa20000 & 0x716da40000) in their own 2560x1440 region.
# (2) [hdr-tsharp-cmp]: raw 8-dword T# words side by side for writer_img0/1 and comp_tex0 at 0x716da40000.
# (3) [hdr-cache-entries]: every RT and GTEX cache entry overlapping [0x716da40000, +0x3FC0000).
# (4) [cs3f8800-t0]: 512x512 input raw T#, format, and local PNG dump.
# (5) [savedata-io]: every open/read/write to /savedata0/ (game.save, prefs.save, settings.save).
# (6) Keyboard input ON by default; absurd V# ranges (>256MB / <0x100000000) dropped from census.
# Usage: bash /Users/DAG294/my-ps5-emu/scripts/run_32w_verify.sh
MANIFEST="/Users/DAG294/my-ps5-emu/build/bbcpu-release/build_manifest.txt"
BUILD_BIN="/Users/DAG294/my-ps5-emu/build/bbcpu-release/src/app/my_ps5_emu"
APP_BIN="/Users/DAG294/my-ps5-emu/build/games/Marvel's Wolverine.app/Contents/MacOS/GameRuntime"

MANIFEST_LABEL=$(grep '^label=' "$MANIFEST" | head -1 | cut -d= -f2-)
MANIFEST_SHA=$(grep '^sha256=' "$MANIFEST" | head -1 | cut -d= -f2-)
ACTUAL_BUILD_SHA=$(shasum -a 256 "$BUILD_BIN" | awk '{print $1}')

if [ "$MANIFEST_LABEL" != "gemini-32w" ] || [ "$ACTUAL_BUILD_SHA" != "$MANIFEST_SHA" ]; then
  echo "ERROR: Manifest mismatch (expected gemini-32w, got $MANIFEST_LABEL)" >&2
  exit 3
fi
echo "Verified build manifest: label=$MANIFEST_LABEL sha256=$ACTUAL_BUILD_SHA"

ctest --test-dir /Users/DAG294/my-ps5-emu/build/bbcpu-release --output-on-failure

INSTALL_TS=$(date +%Y%m%d-%H%M%S)
INSTALL_BK="/Users/DAG294/my-ps5-emu-backups/gemini-32w-install-${INSTALL_TS}"
mkdir -p "$INSTALL_BK"
cp "$BUILD_BIN" "$INSTALL_BK/GameRuntime.gemini-32w"
codesign --force --sign - "$INSTALL_BK/GameRuntime.gemini-32w"
rm -f "$APP_BIN"
cp "$INSTALL_BK/GameRuntime.gemini-32w" "$APP_BIN"
cmp "$INSTALL_BK/GameRuntime.gemini-32w" "$APP_BIN"
INSTALLED_SHA=$(shasum -a 256 "$APP_BIN" | awk '{print $1}')
echo "Installed 32w -> $APP_BIN"
echo "BUILD_BIN_SHA256=$ACTUAL_BUILD_SHA"
echo "INSTALLED_BIN_SHA256=$INSTALLED_SHA"

TS=$(date +%Y%m%d-%H%M%S)
BK="/Users/DAG294/my-ps5-emu-backups/gemini-32w-hdr_diag-${TS}"
mkdir -p "$BK/run"
LAUNCH_ENV="PS5_BINDLESS_TEX=1 PS5_CLEAR_714C6C=1 PS5_PAD_AUTOPRESS=0x4000,85000,4000,400 PS5_VM_RESERVE_OVERWRITE=1 PS5_USER_LOGIN_EVENT=1 PS5_HLE_ERR_LOG=1 PS5_TEX3D_ENABLE=1(default) PS5_TEX_RESIDENT_MIPS=1(default) PS5_TEX_RETRY_NIL=1(default) PS5_AUDIO_OUT=1 PS5_LEAD1_WRITEBACK=0 PS5_MUBUF_ATOMICS=1 PS5_MIMG_ATOMICS=0 PS5_INDIRECT_CAP=65536 PS5_SKIP_DRAW_PS=0x71d0ed1f00"
{
  echo "label=gemini-32w"
  echo "tag=hdr_diag"
  echo "timestamp=$(date)"
  echo "BUILD_BIN_SHA256=$ACTUAL_BUILD_SHA"
  echo "INSTALLED_BIN_SHA256=$INSTALLED_SHA"
  echo "LAUNCH_ENV=$LAUNCH_ENV"
} > "$BK/run/provenance.txt"

echo "================================================================"
echo "=== 32w RUN: hdr_diag (180s, Round 105 items 1-6, keyboard live) ==="
cat "$BK/run/provenance.txt"
echo "================================================================"

rm -f /tmp/wolv-32u-*.ppm /tmp/wolv-32v-hdr-*.ppm /tmp/wolv-32w-*.ppm /tmp/wolv-cs-3f8800.metal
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

[ -f /tmp/wolv-cs-3f8800.metal ] && cp /tmp/wolv-cs-3f8800.metal "$BK/run/wolv-cs-3f8800.metal"
for ppm in /tmp/wolv-32u-*.ppm /tmp/wolv-32v-hdr-*.ppm /tmp/wolv-32w-*.ppm; do
  [ -f "$ppm" ] || continue
  base=$(basename "$ppm" .ppm)
  mv "$ppm" "$BK/run/${base}.ppm"
  sips -s format png "$BK/run/${base}.ppm" --out "$BK/run/${base}.png" >/dev/null 2>&1 || true
done

echo "=== 32w SUMMARY ($BK/run) ==="
echo "--- PROGRESS ---"
grep '\[PROGRESS\]' "$BK/run/console.log" | tail -n 2
echo "--- KEYBOARD INPUT ---"
grep '\[kbd-pad\]' "$BK/run/console.log" | head -n 12 || echo "(no key presses)"
echo "--- (1) CS 0x71d03f8800 TWO OUTPUTS IN 2560x1440 ---"
grep '\[cs3f8800-out\]' "$BK/run/console.log" || echo "(none)"
echo "--- (2) RAW T# SIDE-BY-SIDE (WRITER vs COMP_TEX0) ---"
grep '\[hdr-tsharp-cmp\]' "$BK/run/console.log" || echo "(none)"
echo "--- (3) CACHE ENTRIES FOR 0x716da40000 RANGE ---"
grep '\[hdr-cache-entries\]' "$BK/run/console.log" || echo "(none)"
echo "--- (4) 512x512 t0 INPUT DUMP ---"
grep '\[cs3f8800-t0\]' "$BK/run/console.log" || echo "(none)"
echo "--- (5) SAVEDATA IO & PERSISTENCE ---"
grep -E '\[savedata-io\]|\[savedata\]' "$BK/run/console.log" | head -n 24 || echo "(none)"
ls -la /Users/DAG294/my-ps5-emu-savedata/default 2>/dev/null || echo "(no savedata dir)"
echo "--- HDR FLOOD WRITERS & PASS STATS ---"
grep -E '\[hdr-flood-w\]|\[hdr-pass-stat\]' "$BK/run/console.log" | head -n 24 || echo "(none)"
echo "DONE 32w: $BK/run"
