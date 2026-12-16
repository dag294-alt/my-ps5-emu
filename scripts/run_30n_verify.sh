#!/usr/bin/env bash
set -euo pipefail

export PATH="/opt/homebrew/opt/llvm/bin:/opt/homebrew/bin:/usr/local/bin:$PATH"
REPO="/Users/DAG294/my-ps5-emu"
APP_BIN="$REPO/build/games/Marvel's Wolverine.app/Contents/MacOS/GameRuntime"
TS="$(date '+%Y%m%d-%H%M%S')"
BK="/Users/DAG294/my-ps5-emu-backups/gemini-30n-verify-$TS"
mkdir -p "$BK"

# 1. Full 10/10 Metal CTest
ctest --test-dir "$REPO/build/bbcpu-release" --output-on-failure

# 2. Backup installed GameRuntime + sign copy outside bundle + atomic install
cp "$APP_BIN" "$BK/GameRuntime.prev"
cp "$REPO/build/bbcpu-release/src/app/my_ps5_emu" "$BK/GameRuntime.gemini-30n"
codesign --force --sign - "$BK/GameRuntime.gemini-30n"
rm -f "$APP_BIN"
cp "$BK/GameRuntime.gemini-30n" "$APP_BIN"
cmp "$BK/GameRuntime.gemini-30n" "$APP_BIN"
echo "Installed 30n -> $APP_BIN"

# 3. 300 s protected run with live audio + pre-roll (3072 frames default) + levels + Round 11 probes
OUT="$BK/run300"
~/grokie-tools/run.sh "$OUT" 300000 \
  PS5_AUDIO_OUT=1 \
  PS5_AUDIO_LEVELS=1 \
  PS5_SINGLE_CMD_FROM_FLIP=1645 \
  PS5_PAD_AUTOPRESS=0x4000,40000,8000,2000 \
  PS5_DUMP_FRAME_AT=880,950,1150,1570,1620 \
  "PS5_DUMP_FRAME=$OUT/wolv"

echo "Waiting for run300 to finish (auto-presses X to reach prologue)..."
while [ ! -f "$OUT/end.txt" ]; do sleep 2; done

echo "=== PROGRESS / ERRORS ==="
grep -E "\[PROGRESS\]|metal_errors|\[gpu-deadline\]|\[gpu-cb-slow\]" "$OUT/console.log" | tail -n 15 || true
echo "=== AUDIO LEVELS (Port 1 & Port 2) ==="
grep "\[audio-level\]" "$OUT/console.log" | head -n 30 || true
echo "=== PROBE (a) UI-RT (4K Renoir RT at f1568) ==="
grep "\[ui-rt\]" "$OUT/console.log" | head -n 90 || true
echo "=== PROBE (b2) S64-CHAIN (with VOP1_RFL) ==="
grep "\[s64-chain\]" "$OUT/console.log" | head -n 30 || true
echo "=== PROBE (c) SLOW-DRAW-INFO ==="
grep "\[slow-draw-info\]" "$OUT/console.log" | head -n 20 || true
echo "=== PROBE (d) STENCIL-DIFF & STENCIL-ORIGIN ==="
grep -E "\[stencil-diff\]|\[stencil-origin\]" "$OUT/console.log" | head -n 30 || true
echo "DONE: $OUT"
