#!/usr/bin/env bash
set -euo pipefail

export PATH="/opt/homebrew/opt/llvm/bin:/opt/homebrew/bin:/usr/local/bin:$PATH"
REPO="/Users/DAG294/my-ps5-emu"
APP_BIN="$REPO/build/games/Marvel's Wolverine.app/Contents/MacOS/GameRuntime"
TS="$(date '+%Y%m%d-%H%M%S')"
BK="/Users/DAG294/my-ps5-emu-backups/gemini-30v-verify-$TS"
mkdir -p "$BK"

# 1. Full 10/10 Metal CTest
ctest --test-dir "$REPO/build/bbcpu-release" --output-on-failure

# 2. Backup installed GameRuntime + sign copy outside bundle + atomic install
cp "$APP_BIN" "$BK/GameRuntime.prev"
cp "$REPO/build/bbcpu-release/src/app/my_ps5_emu" "$BK/GameRuntime.gemini-30v"
codesign --force --sign - "$BK/GameRuntime.gemini-30v"
rm -f "$APP_BIN"
cp "$BK/GameRuntime.gemini-30v" "$APP_BIN"
cmp "$BK/GameRuntime.gemini-30v" "$APP_BIN"
echo "Installed 30v -> $APP_BIN"

# 3. 300 s protected verify run (no MTL_CAPTURE_ENABLED overhead)
OUT="$BK/run300"
~/grokie-tools/run.sh "$OUT" 300000 \
  PS5_AUDIO_OUT=1 \
  PS5_SINGLE_CMD_FROM_FLIP=1600 \
  PS5_PAD_AUTOPRESS=0x4000,40000,8000,2000 \
  PS5_DUMP_FRAME_AT=20,880,1555,1570 \
  "PS5_DUMP_FRAME=$OUT/wolv"

echo "Waiting for run300 to finish..."
while [ ! -f "$OUT/end.txt" ]; do sleep 2; done

echo "=== PROGRESS / ERRORS ==="
grep -E "\[PROGRESS\]|metal_errors|\[gpu-deadline\]" "$OUT/console.log" | tail -n 15 || true
echo "=== COHERENCE ITEM 3 ([nocopy-fallback] WITH SHADER OWNER) ==="
grep -E "\[nocopy-fallback\]" "$OUT/console.log" | head -n 24 || echo "(none)"
echo "=== NGG EXP_PRIM CENSUS ([ngg-prim]) ==="
grep -E "\[ngg-prim\]" "$OUT/console.log" | head -n 24 || echo "(none)"
echo "=== LIGHTING PASS & HDR STATS ==="
grep -E "\[light-pass:|\[hdr-stats\]|\[hdr-writers\]" "$OUT/console.log" | head -n 35 || true
echo "DONE: $OUT"
