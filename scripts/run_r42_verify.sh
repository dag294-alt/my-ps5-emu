#!/usr/bin/env bash
set -euo pipefail

# Round 42 Steps 2+3 verify (PS5_LEAD1_WRITEBACK=0 by default — 31o write-back stays HELD):
#   - Step 2: wall-clock (120s, 160s auto-fallback during freeze or PS5_DUMP_SEC_AT) +
#             DCB-count (PS5_DUMP_DCB_AT=65000,85000) Lead 1 probe + HDR stats.
#   - Step 3: [flip-freeze] sceVideoOutSubmitFlip vs flip-done rates + [freeze-cs-top10].
#   Usage: bash scripts/run_r42_verify.sh [nowb|wb]
MODE="${1:-nowb}"
case "$MODE" in
  nowb) WB_VAL=0 ;;
  wb)   WB_VAL=1 ;;
  *) echo "Usage: $0 [nowb|wb]"; exit 2 ;;
esac

TS=$(date +%Y%m%d-%H%M%S)
BK="/Users/DAG294/my-ps5-emu-backups/gemini-r42-${MODE}-${TS}"
mkdir -p "$BK/run"

ctest --test-dir /Users/DAG294/my-ps5-emu/build/bbcpu-release --output-on-failure

cp /Users/DAG294/my-ps5-emu/build/bbcpu-release/src/app/my_ps5_emu "$BK/GameRuntime.gemini-r42"
codesign --force --sign - "$BK/GameRuntime.gemini-r42"
rm -f "/Users/DAG294/my-ps5-emu/build/games/Marvel's Wolverine.app/Contents/MacOS/GameRuntime"
cp "$BK/GameRuntime.gemini-r42" "/Users/DAG294/my-ps5-emu/build/games/Marvel's Wolverine.app/Contents/MacOS/GameRuntime"
cmp "$BK/GameRuntime.gemini-r42" "/Users/DAG294/my-ps5-emu/build/games/Marvel's Wolverine.app/Contents/MacOS/GameRuntime"
echo "Installed r42 (mode=$MODE, PS5_LEAD1_WRITEBACK=$WB_VAL) -> /Users/DAG294/my-ps5-emu/build/games/Marvel's Wolverine.app/Contents/MacOS/GameRuntime"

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
  PS5_DUMP_HDR_AT=1150,1300 \
  PS5_DUMP_DCB_AT=65000,85000

(
  last_flips=-1; stall_secs=0
  while [ ! -f "$BK/run/end.txt" ]; do
    sleep 5
    cur=$(tail -c 262144 "$BK/run/console.log" 2>/dev/null | grep -o 'flips=[0-9]*' | tail -1 | cut -d= -f2 || true)
    [ -z "$cur" ] && continue
    if [ "$cur" = "$last_flips" ]; then
      stall_secs=$((stall_secs+5))
    else
      stall_secs=0; last_flips=$cur
    fi
    if [ "$stall_secs" -ge 15 ]; then
      pid=$(cat "$BK/run/pid" 2>/dev/null || pgrep -x GameRuntime | head -1 || true)
      if [ -n "$pid" ] && kill -0 "$pid" 2>/dev/null; then
        sample "$pid" 5 -file "$BK/run/stall-sample-flips${cur}.txt" 2>"$BK/run/stall-sample.err" || true
        echo "[stall-watcher] flips stuck at $cur for ${stall_secs}s; sample saved"
      fi
      break
    fi
  done
) &

echo "Waiting for run (mode=$MODE, 200s) to finish..."
while [ ! -f "$BK/run/end.txt" ]; do sleep 2; done

echo "=== LOG SIZE ==="
ls -lh "$BK/run/console.log"
echo "=== PROGRESS / ERRORS ==="
grep -E '\[PROGRESS\]|\[gpu-watchdog\]|\[gpu-deadline\]|metal_errors=[1-9]' "$BK/run/console.log" | tail -n 8
echo "=== FLIP-FREEZE RATES ([flip-freeze]) ==="
grep '\[flip-freeze\]' "$BK/run/console.log" | tail -n 8 || echo "(none - no flip freeze!)"
echo "=== POST-FREEZE TOP COMPUTE ([freeze-cs-top10]) ==="
grep '\[freeze-cs-top10\]' "$BK/run/console.log" | tail -n 10 || echo "(none)"
echo "=== ALT-TRIGGERED PROBES ([alt-probe] / [lead1-probe-alt] / [hdr-stats-alt]) ==="
grep -E '\[alt-probe\]|\[lead1-probe-alt\]|\[hdr-stats-alt\]' "$BK/run/console.log" | tail -n 20 || echo "(none)"
echo "=== FLIP-TRIGGERED PROBES ([lead1-probe-flip] / [hdr-stats]) ==="
grep -E '\[lead1-probe-flip\]|\[hdr-stats\]' "$BK/run/console.log" | tail -n 14 || echo "(none)"
echo "DONE (mode=$MODE): $BK/run"
