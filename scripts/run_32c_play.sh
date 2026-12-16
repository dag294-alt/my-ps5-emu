#!/usr/bin/env bash
set -euo pipefail

# Iteration 32c run:
# - PS5_POS_INVARIANT ON by default (freeze fixed)
# - PS5_CLEAR_714C6C=1 A/B test: clears stale opaque-black (0xff000000) UI layer 0x714c6c0000
#   to transparent (0,0,0,0) at f>=805 so the lit 3D HDR scene (0x716da40000) composites through!
# - Logs [ui-950] (any draw/DMA hitting 0x714c6c0000 or its CMASK/DCC at f949..f950) so we can
#   replace the A/B switch with the general GFX10 RT fast-clear fix right away.
# Usage: bash /Users/DAG294/my-ps5-emu/scripts/run_32c_play.sh
MANIFEST="/Users/DAG294/my-ps5-emu/build/bbcpu-release/build_manifest.txt"
BUILD_BIN="/Users/DAG294/my-ps5-emu/build/bbcpu-release/src/app/my_ps5_emu"
APP_BIN="/Users/DAG294/my-ps5-emu/build/games/Marvel's Wolverine.app/Contents/MacOS/GameRuntime"

MANIFEST_LABEL=$(grep '^label=' "$MANIFEST" | head -1 | cut -d= -f2-)
MANIFEST_SHA=$(grep '^sha256=' "$MANIFEST" | head -1 | cut -d= -f2-)
ACTUAL_BUILD_SHA=$(shasum -a 256 "$BUILD_BIN" | awk '{print $1}')

if [ "$MANIFEST_LABEL" != "gemini-32c" ] || [ "$ACTUAL_BUILD_SHA" != "$MANIFEST_SHA" ]; then
  echo "ERROR: Manifest mismatch (expected gemini-32c, got $MANIFEST_LABEL)" >&2
  exit 3
fi
echo "Verified build manifest: label=$MANIFEST_LABEL sha256=$ACTUAL_BUILD_SHA"

ctest --test-dir /Users/DAG294/my-ps5-emu/build/bbcpu-release --output-on-failure

INSTALL_TS=$(date +%Y%m%d-%H%M%S)
INSTALL_BK="/Users/DAG294/my-ps5-emu-backups/gemini-32c-install-${INSTALL_TS}"
mkdir -p "$INSTALL_BK"
cp "$BUILD_BIN" "$INSTALL_BK/GameRuntime.gemini-32c"
codesign --force --sign - "$INSTALL_BK/GameRuntime.gemini-32c"
rm -f "$APP_BIN"
cp "$INSTALL_BK/GameRuntime.gemini-32c" "$APP_BIN"
cmp "$INSTALL_BK/GameRuntime.gemini-32c" "$APP_BIN"
INSTALLED_SHA=$(shasum -a 256 "$APP_BIN" | awk '{print $1}')
echo "Installed 32c -> $APP_BIN"
echo "BUILD_BIN_SHA256=$ACTUAL_BUILD_SHA"
echo "INSTALLED_BIN_SHA256=$INSTALLED_SHA"

TS=$(date +%Y%m%d-%H%M%S)
BK="/Users/DAG294/my-ps5-emu-backups/gemini-32c-play-${TS}"
mkdir -p "$BK/run"

LAUNCH_ENV="PS5_CLEAR_714C6C=1 PS5_AUDIO_OUT=1 PS5_LEAD1_WRITEBACK=0 PS5_MUBUF_ATOMICS=1 PS5_MIMG_ATOMICS=0 PS5_INDIRECT_CAP=65536 PS5_SKIP_DRAW_PS=0x71d0ed1f00"
{
  echo "label=gemini-32c"
  echo "timestamp=$(date)"
  echo "BUILD_BIN_SHA256=$ACTUAL_BUILD_SHA"
  echo "INSTALLED_BIN_SHA256=$INSTALLED_SHA"
  echo "LAUNCH_ENV=$LAUNCH_ENV"
} > "$BK/run/provenance.txt"

echo "================================================================"
echo "=== 32c PLAY TEST (200s, pos-invariant ON, PS5_CLEAR_714C6C=1, audio ON) ==="
cat "$BK/run/provenance.txt"
echo "================================================================"

bash /Users/DAG294/grokie-tools/run.sh "$BK/run" 200000 \
  PS5_CLEAR_714C6C=1 \
  PS5_AUDIO_OUT=1 \
  PS5_LEAD1_WRITEBACK=0 \
  PS5_MUBUF_ATOMICS=1 \
  PS5_MIMG_ATOMICS=0 \
  PS5_INDIRECT_CAP=65536 \
  PS5_SKIP_DRAW_PS=0x71d0ed1f00

echo "Waiting for 32c run (200s) to finish..."
while [ ! -f "$BK/run/end.txt" ]; do sleep 2; done

echo "=== 32c SUMMARY ($BK/run) ==="
echo "--- STARTUP POS-INVARIANT ---"
grep '\[pos-invariant\]' "$BK/run/console.log" | head -n 2 || true
echo "--- PROGRESS ---"
grep '\[PROGRESS\]' "$BK/run/console.log" | tail -n 3
echo "--- FLIP-FREEZE ---"
grep '\[flip-freeze\]' "$BK/run/console.log" | head -n 2 || echo "(no flip-freeze)"
echo "--- COMPOSITE f950 (whole-image stats, tex3 descriptor, slots) ---"
grep -E '\[comp-f950\]|\[comp-f950-full\]|\[comp-f950-tex3\]' "$BK/run/console.log" | head -n 25 || echo "(none)"
echo "--- UI 0x714c6c0000 OPS AT f949..f950 ---"
grep '\[ui-950\]' "$BK/run/console.log" | head -n 25 || echo "(none)"
echo "DONE 32c: $BK/run"
