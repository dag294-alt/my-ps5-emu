#!/bin/zsh
# 30e verification: CTest, sign + install 30e, P1/P2 stencil captures, slow300.
# Prepared by Muse 2026-12-03 from Gemini's spec, with the paste
# corruption fixed: straight quotes only, env passed as run.sh
# arguments (run.sh takes ENV=VAL as trailing args), one
# self-contained file (no state shared across shell calls).
# RUN THIS FROM DARNELL'S OWN TERMINAL WINDOW, not an agent shell:
# the 19:18 launch from a sandboxed agent shell died in AppKit
# process registration before any emulator code ran.
set -e
setopt NULL_GLOB
cd /Users/DAG294/my-ps5-emu

ctest --test-dir build/bbcpu-release --output-on-failure

if pgrep -x GameRuntime >/dev/null; then echo "GameRuntime already running - stop"; exit 1; fi
OUT="/Users/DAG294/my-ps5-emu-backups/gemini-30e-verify-$(date +%Y%m%d-%H%M%S)"
mkdir -p "$OUT/p1" "$OUT/p2" "$OUT/slow300"
cp build/bbcpu-release/src/app/my_ps5_emu "$OUT/GameRuntime.gemini-30e"
codesign --force --sign - "$OUT/GameRuntime.gemini-30e"
codesign --verify --strict "$OUT/GameRuntime.gemini-30e"
DST="/Users/DAG294/my-ps5-emu/build/games/Marvel's Wolverine.app/Contents/MacOS/GameRuntime"
cp "$OUT/GameRuntime.gemini-30e" "$DST.tmp"
mv -f "$DST.tmp" "$DST"
cmp "$OUT/GameRuntime.gemini-30e" "$DST"
echo "installed 30e, captures in $OUT"

/Users/DAG294/grokie-tools/run.sh "$OUT/p1" 110000 PS5_PAD_AUTOPRESS=0x4000,40000,8000,2000 PS5_STENCIL_FORCE_ZERO=1 PS5_DUMP_FRAME_AT=1150 "PS5_DUMP_FRAME=$OUT/p1/wolv"
while [ ! -f "$OUT/p1/end.txt" ]; do sleep 3; done

/Users/DAG294/grokie-tools/run.sh "$OUT/p2" 110000 PS5_PAD_AUTOPRESS=0x4000,40000,8000,2000 PS5_STENCIL_FRONT_BOTH=1 PS5_DUMP_FRAME_AT=1150 "PS5_DUMP_FRAME=$OUT/p2/wolv"
while [ ! -f "$OUT/p2/end.txt" ]; do sleep 3; done

echo "=== STENCIL-REG (P1) ==="
grep "[stencil-reg]" "$OUT/p1/console.log" || true
echo "=== STENCIL-REG (P2) ==="
grep "[stencil-reg]" "$OUT/p2/console.log" || true
for f in "$OUT"/p1/wolv-f*_presented.ppm "$OUT"/p2/wolv-f*_presented.ppm; do
  [ -f "$f" ] || continue
  sips -s format png "$f" --out "${f%.ppm}.png" >/dev/null
  echo "PNG: ${f%.ppm}.png"
done

if pgrep -x GameRuntime >/dev/null; then echo "GameRuntime already running - stop"; exit 1; fi
/Users/DAG294/grokie-tools/run.sh "$OUT/slow300" 300000 PS5_PAD_AUTOPRESS=0x4000,40000,8000,2000 PS5_DUMP_FRAME_AT=1300,1535,1570,1600 "PS5_DUMP_FRAME=$OUT/slow300/wolv"
while [ ! -f "$OUT/slow300/end.txt" ]; do sleep 3; done
echo "=== SLOW-DRAW ==="
grep "[slow-draw]" "$OUT/slow300/console.log" || true
for f in "$OUT"/slow300/wolv-f*_presented.ppm; do
  [ -f "$f" ] || continue
  sips -s format png "$f" --out "${f%.ppm}.png" >/dev/null
  echo "PNG: ${f%.ppm}.png"
done
echo "DONE $OUT"
