#!/usr/bin/env bash
set -euo pipefail
export PATH="/opt/homebrew/bin:/usr/local/bin:$PATH"
cd /Users/DAG294/my-ps5-emu

ctest --test-dir build/bbcpu-release --output-on-failure
pgrep -x GameRuntime && { echo "ERROR: GameRuntime already running"; exit 1; } || true

OUT="/Users/DAG294/my-ps5-emu-backups/gemini-30k-verify-$(date +%Y%m%d-%H%M%S)"
mkdir -p "$OUT/run300"
cp build/bbcpu-release/src/app/my_ps5_emu "$OUT/GameRuntime.gemini-30k"
codesign --force --sign - "$OUT/GameRuntime.gemini-30k"
codesign --verify --strict "$OUT/GameRuntime.gemini-30k"

DST="/Users/DAG294/my-ps5-emu/build/games/Marvel's Wolverine.app/Contents/MacOS/GameRuntime"
cp "$OUT/GameRuntime.gemini-30k" "$DST.tmp" && mv -f "$DST.tmp" "$DST" && cmp "$OUT/GameRuntime.gemini-30k" "$DST"
echo "Installed 30k -> $DST"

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
echo "=== PM4-UNKNOWN (at f857) ==="
grep "\[pm4-unknown\]" "$LOG" || true
echo "=== WHITE-CS (f1570) ==="
grep "\[white-cs:" "$LOG" || true
echo "=== TILE-WRITER (f1569..1571) ==="
grep "\[tile-writer\]" "$LOG" || true
echo "=== PS-TEX-ZERO (f1610) ==="
grep "\[ps-tex-zero\]" "$LOG" || true
echo "=== DRAW-CENSUS (tail) ==="
grep "\[draw-census\]" "$LOG" | tail -3 || true
echo "DONE: $OUT/run300"
