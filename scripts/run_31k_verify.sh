#!/usr/bin/env bash
set -euo pipefail

# Iteration 31k verify (Claude Round 31 matched arms):
#   Usage: bash scripts/run_31k_verify.sh [mubuf|off|mimg]
#   Default arm: mubuf (PS5_MUBUF_ATOMICS=1, PS5_MIMG_ATOMICS=0)
#   All arms share the exact same 31k binary, f1150/f1300 dumps, PS5_SKIP_DRAW_PS=0x71d0ed1f00
#   quarantine, PS5_INDIRECT_CAP=65536, and PS5_LEAD1_PROBE=1.
ARM="${1:-mubuf}"
case "$ARM" in
  off)   AT_ENV=(PS5_MUBUF_ATOMICS=0 PS5_MIMG_ATOMICS=0) ;;
  mubuf) AT_ENV=(PS5_MUBUF_ATOMICS=1 PS5_MIMG_ATOMICS=0) ;;
  mimg)  AT_ENV=(PS5_MUBUF_ATOMICS=1 PS5_MIMG_ATOMICS=1) ;;
  *) echo "Usage: $0 [mubuf|off|mimg]"; exit 2 ;;
esac

TS=$(date +%Y%m%d-%H%M%S)
BK="/Users/DAG294/my-ps5-emu-backups/gemini-31k-${ARM}-${TS}"
mkdir -p "$BK/run"

ctest --test-dir /Users/DAG294/my-ps5-emu/build/bbcpu-release --output-on-failure

cp /Users/DAG294/my-ps5-emu/build/bbcpu-release/src/app/my_ps5_emu "$BK/GameRuntime.gemini-31k"
codesign --force --sign - "$BK/GameRuntime.gemini-31k"
rm -f "/Users/DAG294/my-ps5-emu/build/games/Marvel's Wolverine.app/Contents/MacOS/GameRuntime"
cp "$BK/GameRuntime.gemini-31k" "/Users/DAG294/my-ps5-emu/build/games/Marvel's Wolverine.app/Contents/MacOS/GameRuntime"
cmp "$BK/GameRuntime.gemini-31k" "/Users/DAG294/my-ps5-emu/build/games/Marvel's Wolverine.app/Contents/MacOS/GameRuntime"
echo "Installed 31k (arm=$ARM) -> /Users/DAG294/my-ps5-emu/build/games/Marvel's Wolverine.app/Contents/MacOS/GameRuntime"

bash /Users/DAG294/grokie-tools/run.sh "$BK/run" 200000 \
  "${AT_ENV[@]}" \
  PS5_INDIRECT_CAP=65536 \
  PS5_SKIP_DRAW_PS=0x71d0ed1f00 \
  PS5_LEAD1_PROBE=1 \
  PS5_NGG_PROBE=1 \
  PS5_DUMP_FRAME="$BK/run/wolv" \
  PS5_DUMP_FRAME_AT=1150,1300 \
  PS5_DUMP_HDR_AT=1150,1300

echo "Waiting for run (arm=$ARM, 200s) to finish..."
while [ ! -f "$BK/run/end.txt" ]; do sleep 2; done

echo "=== PROGRESS / ERRORS (arm=$ARM) ==="
grep -E '\[PROGRESS\]|\[gpu-watchdog\]|\[gpu-deadline\]|metal_errors=[1-9]' "$BK/run/console.log" | tail -n 10
echo "=== LEAD 1 PROBE AT FLIP ([lead1-probe-flip]) ==="
grep '\[lead1-probe-flip\]' "$BK/run/console.log" || echo "(none)"
echo "=== LEAD 2 IMPOSSIBLE / CAPPED INDIRECT DISPATCHES (GPU) ==="
grep '\[disp-ind-gpu-log\]' "$BK/run/console.log" | head -n 20 || echo "(none)"
echo "=== NGG ARGS (NONZERO) ==="
grep '\[ngg-args\]' "$BK/run/console.log" | grep -v 'pre=(0,1,0,0,0)' | head -n 20 || echo "(none)"
echo "=== HDR / EXPOSURE ==="
grep -E '\[hdr-stats\]|\[exposure\].*buf3=' "$BK/run/console.log" | tail -n 12 || echo "(none)"
echo "DONE (arm=$ARM): $BK/run"
