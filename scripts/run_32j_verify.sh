#!/usr/bin/env bash
set -euo pipefail

# Iteration 32j verification (1 x 100 s run; PS5_PS_DEBUG_4K_UI=1):
# Captures pixel (1920,1080) CFG trail, p0/p1/f1, SPI_PS_INPUT_CNTL, v0..63, s0..63, and
# out=(r,g,b,a) for Renoir UI draws op=4, op=5, op=6 at f813.
# Usage: bash /Users/DAG294/my-ps5-emu/scripts/run_32j_verify.sh
MANIFEST="/Users/DAG294/my-ps5-emu/build/bbcpu-release/build_manifest.txt"
BUILD_BIN="/Users/DAG294/my-ps5-emu/build/bbcpu-release/src/app/my_ps5_emu"
APP_BIN="/Users/DAG294/my-ps5-emu/build/games/Marvel's Wolverine.app/Contents/MacOS/GameRuntime"

MANIFEST_LABEL=$(grep '^label=' "$MANIFEST" | head -1 | cut -d= -f2-)
MANIFEST_SHA=$(grep '^sha256=' "$MANIFEST" | head -1 | cut -d= -f2-)
ACTUAL_BUILD_SHA=$(shasum -a 256 "$BUILD_BIN" | awk '{print $1}')

if [ "$MANIFEST_LABEL" != "gemini-32j" ] || [ "$ACTUAL_BUILD_SHA" != "$MANIFEST_SHA" ]; then
  echo "ERROR: Manifest mismatch (expected gemini-32j, got $MANIFEST_LABEL)" >&2
  exit 3
fi
echo "Verified build manifest: label=$MANIFEST_LABEL sha256=$ACTUAL_BUILD_SHA"

ctest --test-dir /Users/DAG294/my-ps5-emu/build/bbcpu-release --output-on-failure

INSTALL_TS=$(date +%Y%m%d-%H%M%S)
INSTALL_BK="/Users/DAG294/my-ps5-emu-backups/gemini-32j-install-${INSTALL_TS}"
mkdir -p "$INSTALL_BK"
cp "$BUILD_BIN" "$INSTALL_BK/GameRuntime.gemini-32j"
codesign --force --sign - "$INSTALL_BK/GameRuntime.gemini-32j"
rm -f "$APP_BIN"
cp "$INSTALL_BK/GameRuntime.gemini-32j" "$APP_BIN"
cmp "$INSTALL_BK/GameRuntime.gemini-32j" "$APP_BIN"
INSTALLED_SHA=$(shasum -a 256 "$APP_BIN" | awk '{print $1}')
echo "Installed 32j -> $APP_BIN"
echo "BUILD_BIN_SHA256=$ACTUAL_BUILD_SHA"
echo "INSTALLED_BIN_SHA256=$INSTALLED_SHA"

TS=$(date +%Y%m%d-%H%M%S)
BK="/Users/DAG294/my-ps5-emu-backups/gemini-32j-psdbg-${TS}"
mkdir -p "$BK/run"
LAUNCH_ENV="PS5_PS_DEBUG_4K_UI=1 PS5_PS_DEBUG_FROM=812 PS5_PS_DEBUG_MAX=10 PS5_TEX3D_ENABLE=1(default) PS5_TEX_RESIDENT_MIPS=1(default) PS5_TEX_RETRY_NIL=1(default) PS5_AUDIO_OUT=1 PS5_LEAD1_WRITEBACK=0 PS5_MUBUF_ATOMICS=1 PS5_MIMG_ATOMICS=0 PS5_INDIRECT_CAP=65536 PS5_SKIP_DRAW_PS=0x71d0ed1f00"
{
  echo "label=gemini-32j"
  echo "timestamp=$(date)"
  echo "BUILD_BIN_SHA256=$ACTUAL_BUILD_SHA"
  echo "INSTALLED_BIN_SHA256=$INSTALLED_SHA"
  echo "LAUNCH_ENV=$LAUNCH_ENV"
} > "$BK/run/provenance.txt"

echo "================================================================"
echo "=== 32j RUN: psdbg-4k-ui (100s, PS5_PS_DEBUG_4K_UI=1) ==="
cat "$BK/run/provenance.txt"
echo "================================================================"

bash /Users/DAG294/grokie-tools/run.sh "$BK/run" 100000 \
  PS5_PS_DEBUG_4K_UI=1 \
  PS5_PS_DEBUG_FROM=812 \
  PS5_PS_DEBUG_MAX=10 \
  PS5_AUDIO_OUT=1 \
  PS5_LEAD1_WRITEBACK=0 \
  PS5_MUBUF_ATOMICS=1 \
  PS5_MIMG_ATOMICS=0 \
  PS5_INDIRECT_CAP=65536 \
  PS5_SKIP_DRAW_PS=0x71d0ed1f00

while [ ! -f "$BK/run/end.txt" ]; do sleep 2; done

echo "=== 32j SUMMARY ($BK/run) ==="
echo "--- PROGRESS ---"
grep '\[PROGRESS\]' "$BK/run/console.log" | tail -n 2
echo "--- FLIP-FREEZE ---"
grep -E '\[flip-freeze\]|\[gpu-watchdog\]' "$BK/run/console.log" | head -n 6 || echo "(no freeze/errors)"
echo "--- PS-DEBUG PIXEL (1920,1080) TRACE ---"
grep -E '\[ps-debug-pso\]|\[ps-debug\]' "$BK/run/console.log" | head -n 96 || echo "(none)"
echo "--- UI4K DRAWS + AFTER ---"
grep -E '\[ui4k-draw\]|\[ui4k-after\]' "$BK/run/console.log" | head -n 24 || echo "(none)"
echo "DONE 32j: $BK/run"
