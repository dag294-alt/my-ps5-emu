#!/usr/bin/env bash
set -euo pipefail

# Iteration 32h verification (1 x 100 s run; PS5_TEX3D_ENABLE=1 and PS5_TEX_RESIDENT_MIPS=1 now default ON):
# Captures every draw (and non-blocking center pixel snapshot right after each draw) targeting any
# 3840x2160 RGBA8Unorm UI RT (!= 0x714c6c0000) in f800..f816 to pinpoint which of the 6 writes turns
# the 4K UI RT from transparent (0,0,0,0) to opaque black (0,0,0,1).
# Usage: bash /Users/DAG294/my-ps5-emu/scripts/run_32h_verify.sh
MANIFEST="/Users/DAG294/my-ps5-emu/build/bbcpu-release/build_manifest.txt"
BUILD_BIN="/Users/DAG294/my-ps5-emu/build/bbcpu-release/src/app/my_ps5_emu"
APP_BIN="/Users/DAG294/my-ps5-emu/build/games/Marvel's Wolverine.app/Contents/MacOS/GameRuntime"

MANIFEST_LABEL=$(grep '^label=' "$MANIFEST" | head -1 | cut -d= -f2-)
MANIFEST_SHA=$(grep '^sha256=' "$MANIFEST" | head -1 | cut -d= -f2-)
ACTUAL_BUILD_SHA=$(shasum -a 256 "$BUILD_BIN" | awk '{print $1}')

if [ "$MANIFEST_LABEL" != "gemini-32h" ] || [ "$ACTUAL_BUILD_SHA" != "$MANIFEST_SHA" ]; then
  echo "ERROR: Manifest mismatch (expected gemini-32h, got $MANIFEST_LABEL)" >&2
  exit 3
fi
echo "Verified build manifest: label=$MANIFEST_LABEL sha256=$ACTUAL_BUILD_SHA"

ctest --test-dir /Users/DAG294/my-ps5-emu/build/bbcpu-release --output-on-failure

INSTALL_TS=$(date +%Y%m%d-%H%M%S)
INSTALL_BK="/Users/DAG294/my-ps5-emu-backups/gemini-32h-install-${INSTALL_TS}"
mkdir -p "$INSTALL_BK"
cp "$BUILD_BIN" "$INSTALL_BK/GameRuntime.gemini-32h"
codesign --force --sign - "$INSTALL_BK/GameRuntime.gemini-32h"
rm -f "$APP_BIN"
cp "$INSTALL_BK/GameRuntime.gemini-32h" "$APP_BIN"
cmp "$INSTALL_BK/GameRuntime.gemini-32h" "$APP_BIN"
INSTALLED_SHA=$(shasum -a 256 "$APP_BIN" | awk '{print $1}')
echo "Installed 32h -> $APP_BIN"
echo "BUILD_BIN_SHA256=$ACTUAL_BUILD_SHA"
echo "INSTALLED_BIN_SHA256=$INSTALLED_SHA"

TS=$(date +%Y%m%d-%H%M%S)
BK="/Users/DAG294/my-ps5-emu-backups/gemini-32h-ui4k-${TS}"
mkdir -p "$BK/run"
LAUNCH_ENV="PS5_TEX3D_ENABLE=1(default) PS5_TEX_RESIDENT_MIPS=1(default) PS5_TEX_RETRY_NIL=1(default) PS5_AUDIO_OUT=1 PS5_LEAD1_WRITEBACK=0 PS5_MUBUF_ATOMICS=1 PS5_MIMG_ATOMICS=0 PS5_INDIRECT_CAP=65536 PS5_SKIP_DRAW_PS=0x71d0ed1f00"
{
  echo "label=gemini-32h"
  echo "timestamp=$(date)"
  echo "BUILD_BIN_SHA256=$ACTUAL_BUILD_SHA"
  echo "INSTALLED_BIN_SHA256=$INSTALLED_SHA"
  echo "LAUNCH_ENV=$LAUNCH_ENV"
} > "$BK/run/provenance.txt"

echo "================================================================"
echo "=== 32h RUN: ui4k (100s, defaults ON) ==="
cat "$BK/run/provenance.txt"
echo "================================================================"

bash /Users/DAG294/grokie-tools/run.sh "$BK/run" 100000 \
  PS5_AUDIO_OUT=1 \
  PS5_LEAD1_WRITEBACK=0 \
  PS5_MUBUF_ATOMICS=1 \
  PS5_MIMG_ATOMICS=0 \
  PS5_INDIRECT_CAP=65536 \
  PS5_SKIP_DRAW_PS=0x71d0ed1f00

while [ ! -f "$BK/run/end.txt" ]; do sleep 2; done

echo "=== 32h SUMMARY ($BK/run) ==="
echo "--- PROGRESS ---"
grep '\[PROGRESS\]' "$BK/run/console.log" | tail -n 2
echo "--- FLIP-FREEZE ---"
grep -E '\[flip-freeze\]|\[gpu-watchdog\]' "$BK/run/console.log" | head -n 6 || echo "(no freeze/errors)"
echo "--- 4K UI RT DRAWS + PER-DRAW CENTER PIXEL (f800..f816) ---"
grep -E '\[ui4k-draw\]|\[ui4k-after\]|\[ui-rt-f812\]' "$BK/run/console.log" | head -n 80 || echo "(none)"
echo "--- COMPOSITE + RESIDENT MIPS ---"
grep -E '\[comp-f950-full\]|\[tex-resident-mip\]|\[comp-f950-tex3\]|\[comp-f950-nil-census\]' "$BK/run/console.log" | head -n 24 || echo "(none)"
echo "DONE 32h: $BK/run"
