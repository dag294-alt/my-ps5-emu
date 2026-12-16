#!/usr/bin/env bash
set -euo pipefail

# Iteration 31l verify (Claude Round 29 Lead 1 + Round 30 Step 5 + Round 31):
#   Usage: bash scripts/run_31l_verify.sh [ondemand|eager]
#   Default mode: ondemand (PS5_LEAD1_WRITEBACK=1)
#   All modes keep Round 31 quarantine (PS5_SKIP_DRAW_PS=0x71d0ed1f00),
#   PS5_MUBUF_ATOMICS=1, PS5_MIMG_ATOMICS=0, PS5_INDIRECT_CAP=65536, PS5_LEAD1_PROBE=1.
MODE="${1:-ondemand}"
case "$MODE" in
  ondemand) WB_VAL=1 ;;
  eager)    WB_VAL=2 ;;
  *) echo "Usage: $0 [ondemand|eager]"; exit 2 ;;
esac

TS=$(date +%Y%m%d-%H%M%S)
BK="/Users/DAG294/my-ps5-emu-backups/gemini-31l-${MODE}-${TS}"
mkdir -p "$BK/run"

ctest --test-dir /Users/DAG294/my-ps5-emu/build/bbcpu-release --output-on-failure

cp /Users/DAG294/my-ps5-emu/build/bbcpu-release/src/app/my_ps5_emu "$BK/GameRuntime.gemini-31l"
codesign --force --sign - "$BK/GameRuntime.gemini-31l"
rm -f "/Users/DAG294/my-ps5-emu/build/games/Marvel's Wolverine.app/Contents/MacOS/GameRuntime"
cp "$BK/GameRuntime.gemini-31l" "/Users/DAG294/my-ps5-emu/build/games/Marvel's Wolverine.app/Contents/MacOS/GameRuntime"
cmp "$BK/GameRuntime.gemini-31l" "/Users/DAG294/my-ps5-emu/build/games/Marvel's Wolverine.app/Contents/MacOS/GameRuntime"
echo "Installed 31l (mode=$MODE, PS5_LEAD1_WRITEBACK=$WB_VAL) -> /Users/DAG294/my-ps5-emu/build/games/Marvel's Wolverine.app/Contents/MacOS/GameRuntime"

bash /Users/DAG294/grokie-tools/run.sh "$BK/run" 200000 \
  PS5_LEAD1_WRITEBACK="$WB_VAL" \
  PS5_MUBUF_ATOMICS=1 \
  PS5_MIMG_ATOMICS=0 \
  PS5_INDIRECT_CAP=65536 \
  PS5_SKIP_DRAW_PS=0x71d0ed1f00 \
  PS5_LEAD1_PROBE=1 \
  PS5_NGG_PROBE=1 \
  PS5_DUMP_FRAME="$BK/run/wolv" \
  PS5_DUMP_FRAME_AT=1150,1300 \
  PS5_DUMP_HDR_AT=1150,1300

echo "Waiting for run (mode=$MODE, 200s) to finish..."
while [ ! -f "$BK/run/end.txt" ]; do sleep 2; done

echo "=== PROGRESS / ERRORS (mode=$MODE) ==="
grep -E '\[PROGRESS\]|\[gpu-watchdog\]|\[gpu-deadline\]|metal_errors=[1-9]' "$BK/run/console.log" | tail -n 10
echo "=== GPU SAFETY STATS (LAST 3) ==="
grep '\[gpu-safety-stats\]' "$BK/run/console.log" | tail -n 3 || echo "(none)"
echo "=== LEAD 1 WRITE-BACK BLITS ([lead1-wb]) ==="
grep '\[lead1-wb\]' "$BK/run/console.log" | head -n 32 || echo "(none)"
echo "=== LEAD 1 PROBE AT FLIP ([lead1-probe-flip]) ==="
grep '\[lead1-probe-flip\]' "$BK/run/console.log" || echo "(none)"
echo "=== LEAD 2 IMPOSSIBLE / CAPPED INDIRECT DISPATCHES (GPU) ==="
grep '\[disp-ind-gpu-log\]' "$BK/run/console.log" | head -n 12 || echo "(none)"
echo "=== NGG ARGS (NONZERO) ==="
grep '\[ngg-args\]' "$BK/run/console.log" | grep -v 'pre=(0,1,0,0,0)' | head -n 12 || echo "(none)"
echo "=== HDR / EXPOSURE ==="
grep -E '\[hdr-stats\]|\[exposure\].*buf3=' "$BK/run/console.log" | tail -n 12 || echo "(none)"
echo "DONE (mode=$MODE): $BK/run"
