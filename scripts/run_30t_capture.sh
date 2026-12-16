#!/usr/bin/env bash
set -euo pipefail

export PATH="/opt/homebrew/opt/llvm/bin:/opt/homebrew/bin:/usr/local/bin:$PATH"
REPO="/Users/DAG294/my-ps5-emu"
APP_BIN="$REPO/build/games/Marvel's Wolverine.app/Contents/MacOS/GameRuntime"
TS="$(date '+%Y%m%d-%H%M%S')"
BK="/Users/DAG294/my-ps5-emu-backups/gemini-30t-verify-$TS"
mkdir -p "$BK"

CAPTURE_FLIP="${1:-1555}"

# 1. Full 10/10 Metal CTest
ctest --test-dir "$REPO/build/bbcpu-release" --output-on-failure

# 2. Backup installed GameRuntime + sign copy outside bundle + atomic install
cp "$APP_BIN" "$BK/GameRuntime.prev"
cp "$REPO/build/bbcpu-release/src/app/my_ps5_emu" "$BK/GameRuntime.gemini-30t"
codesign --force --sign - "$BK/GameRuntime.gemini-30t"
rm -f "$APP_BIN"
cp "$BK/GameRuntime.gemini-30t" "$APP_BIN"
cmp "$BK/GameRuntime.gemini-30t" "$APP_BIN"
echo "Installed 30t -> $APP_BIN"

# 3. 300 s protected run with MTL_CAPTURE_ENABLED=1 & PS5_GPU_CAPTURE_FLIP=$CAPTURE_FLIP
OUT="$BK/run300"
~/grokie-tools/run.sh "$OUT" 300000 \
  MTL_CAPTURE_ENABLED=1 \
  "PS5_GPU_CAPTURE_FLIP=$CAPTURE_FLIP" \
  PS5_AUDIO_OUT=1 \
  PS5_SINGLE_CMD_FROM_FLIP=1600 \
  PS5_PAD_AUTOPRESS=0x4000,40000,8000,2000 \
  PS5_DUMP_FRAME_AT=20,880,1555,1570 \
  "PS5_DUMP_FRAME=$OUT/wolv"

echo "Waiting for run300 to finish (capturing ~/Desktop/wolv-myemu-f${CAPTURE_FLIP}.gputrace)..."
while [ ! -f "$OUT/end.txt" ]; do sleep 2; done

echo "=== PROGRESS / ERRORS ==="
grep -E "\[PROGRESS\]|metal_errors|\[gpu-deadline\]|\[gpu-capture\]" "$OUT/console.log" | tail -n 15 || true
echo "=== LIGHTING BINDLESS ([bindless-tex] / [light-pass]) ==="
grep -E "\[bindless-tex\].*(71d3701400|71d2e75700)|\[light-pass:" "$OUT/console.log" | head -n 30 || true
echo "=== GPUTRACE FILE ==="
ls -ld "$HOME/Desktop/wolv-myemu-f${CAPTURE_FLIP}.gputrace" 2>/dev/null || echo "gputrace not found"
echo "DONE: $OUT"
