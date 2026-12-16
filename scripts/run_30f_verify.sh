#!/usr/bin/env bash
set -euo pipefail
export PATH="/opt/homebrew/bin:/usr/local/bin:$PATH"
cd /Users/DAG294/my-ps5-emu

ctest --test-dir build/bbcpu-release --output-on-failure
pgrep -x GameRuntime && { echo "ERROR: GameRuntime already running"; exit 1; } || true

OUT="/Users/DAG294/my-ps5-emu-backups/gemini-30f-verify-$(date +%Y%m%d-%H%M%S)"
mkdir -p "$OUT/run300"
cp build/bbcpu-release/src/app/my_ps5_emu "$OUT/GameRuntime.gemini-30f"
codesign --force --sign - "$OUT/GameRuntime.gemini-30f"
codesign --verify --strict "$OUT/GameRuntime.gemini-30f"

DST="/Users/DAG294/my-ps5-emu/build/games/Marvel's Wolverine.app/Contents/MacOS/GameRuntime"
cp "$OUT/GameRuntime.gemini-30f" "$DST.tmp" && mv -f "$DST.tmp" "$DST" && cmp "$OUT/GameRuntime.gemini-30f" "$DST"
echo "Installed 30f -> $DST"

/Users/DAG294/grokie-tools/run.sh "$OUT/run300" 300000 \
  PS5_PAD_AUTOPRESS=0x4000,40000,8000,2000 \
  PS5_DUMP_FRAME_AT=880,950,1150,1570,1620 \
  "PS5_DUMP_FRAME=$OUT/run300/wolv"

while [ ! -f "$OUT/run300/end.txt" ]; do sleep 3; done

LOG="$OUT/run300/console.log"
echo "=== PROGRESS / ERRORS ==="
grep -E "\[PROGRESS\]|gpu-deadline|gpu-watchdog|Render PSO error|\[mrt\] PSO failed" "$LOG" | tail -8 || true
echo "=== STENCIL-INIT & STENCIL-CLR-CHG ==="
grep -E "\[stencil-init\]|\[stencil-clr-chg\]" "$LOG" || true
echo "=== DRAW-CENSUS (tail) ==="
grep "\[draw-census\]" "$LOG" | tail -5 || true
echo "=== PM4-MESH ==="
grep "\[pm4-mesh\]" "$LOG" || true
echo "=== SLOW-DRAW (count + tail 10) ==="
grep -c "\[slow-draw\]" "$LOG" || true
grep "\[slow-draw\]" "$LOG" | tail -10 || true

for f in "$OUT/run300"/wolv-f*_presented.ppm; do
  [ -f "$f" ] && sips -s format png "$f" --out "${f%.ppm}.png" >/dev/null && echo "PNG: ${f%.ppm}.png"
done
echo "DONE: $OUT/run300"
