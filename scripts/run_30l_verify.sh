#!/usr/bin/env bash
set -euo pipefail
export PATH="/opt/homebrew/bin:/usr/local/bin:$PATH"
cd /Users/DAG294/my-ps5-emu

ctest --test-dir build/bbcpu-release --output-on-failure
pgrep -x GameRuntime && { echo "ERROR: GameRuntime already running"; exit 1; } || true

OUT="/Users/DAG294/my-ps5-emu-backups/gemini-30l-verify-$(date +%Y%m%d-%H%M%S)"
mkdir -p "$OUT/run300"
cp build/bbcpu-release/src/app/my_ps5_emu "$OUT/GameRuntime.gemini-30l"
codesign --force --sign - "$OUT/GameRuntime.gemini-30l"
codesign --verify --strict "$OUT/GameRuntime.gemini-30l"

DST="/Users/DAG294/my-ps5-emu/build/games/Marvel's Wolverine.app/Contents/MacOS/GameRuntime"
cp "$OUT/GameRuntime.gemini-30l" "$DST.tmp" && mv -f "$DST.tmp" "$DST" && cmp "$OUT/GameRuntime.gemini-30l" "$DST"
echo "Installed 30l -> $DST"

/Users/DAG294/grokie-tools/run.sh "$OUT/run300" 300000 \
  PS5_AUDIO_OUT=1 \
  PS5_SINGLE_CMD_FROM_FLIP=1645 \
  PS5_PAD_AUTOPRESS=0x4000,40000,8000,2000 \
  PS5_DUMP_FRAME_AT=880,950,1150,1570,1620 \
  "PS5_DUMP_FRAME=$OUT/run300/wolv"

while [ ! -f "$OUT/run300/end.txt" ]; do sleep 3; done

LOG="$OUT/run300/console.log"
echo "=== PROGRESS / ERRORS ==="
grep -E "\[PROGRESS\]|gpu-deadline|gpu-watchdog|Render PSO error|\[mrt\] PSO failed" "$LOG" | tail -8 || true
echo "=== PROBE (a) UI-RT 0xb113060000 (f1568) ==="
grep "\[ui-rt\]" "$LOG" | head -80 || true
echo "=== PROBE (b1) TILE-INPUTS (f1570) ==="
grep "\[tile-inputs:" "$LOG" || true
echo "=== PROBE (b2) S64-CHAIN ==="
grep "\[s64-chain\]" "$LOG" || true
echo "=== PROBE (c) SLOW-DRAW 0x71d3145000 ==="
grep "\[slow-draw-3145000\]" "$LOG" || true
echo "=== PROBE (d) STENCIL-DIFF (f880 vs f1150) ==="
grep "\[stencil-diff\]" "$LOG" || true
echo "DONE: $OUT/run300"
