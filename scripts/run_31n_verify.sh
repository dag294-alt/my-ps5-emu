#!/usr/bin/env bash
set -euo pipefail

# Iteration 31n verify (Claude Round 38 order: loopcap-top10 + overlap/dedup wb-skip + fixed stall sampler):
#   Usage: bash scripts/run_31n_verify.sh [cap64k|cap2m|off]
#   Default arm: cap64k (PS5_MUBUF_ATOMICS=1, PS5_INDIRECT_CAP=65536, PS5_LEAD1_WRITEBACK=1)
#   Optional cap2m: Claude Round 38 mubuf run with PS5_INDIRECT_CAP=2097152 (quarantine still ON)
#   Optional off: atomics OFF baseline for loopcap-top10 comparison
ARM="${1:-cap64k}"
case "$ARM" in
  cap64k)      RUN_ENV=(PS5_MUBUF_ATOMICS=1 PS5_MIMG_ATOMICS=0 PS5_INDIRECT_CAP=65536   PS5_LEAD1_WRITEBACK=1) ;;
  cap64k-nowb) RUN_ENV=(PS5_MUBUF_ATOMICS=1 PS5_MIMG_ATOMICS=0 PS5_INDIRECT_CAP=65536   PS5_LEAD1_WRITEBACK=0) ;;
  cap2m)       RUN_ENV=(PS5_MUBUF_ATOMICS=1 PS5_MIMG_ATOMICS=0 PS5_INDIRECT_CAP=2097152 PS5_LEAD1_WRITEBACK=1) ;;
  off)         RUN_ENV=(PS5_MUBUF_ATOMICS=0 PS5_MIMG_ATOMICS=0 PS5_INDIRECT_CAP=65536   PS5_LEAD1_WRITEBACK=0) ;;
  *) echo "Usage: $0 [cap64k|cap64k-nowb|cap2m|off]"; exit 2 ;;
esac

TS=$(date +%Y%m%d-%H%M%S)
BK="/Users/DAG294/my-ps5-emu-backups/gemini-31n-${ARM}-${TS}"
mkdir -p "$BK/run"

ctest --test-dir /Users/DAG294/my-ps5-emu/build/bbcpu-release --output-on-failure

cp /Users/DAG294/my-ps5-emu/build/bbcpu-release/src/app/my_ps5_emu "$BK/GameRuntime.gemini-31n"
codesign --force --sign - "$BK/GameRuntime.gemini-31n"
rm -f "/Users/DAG294/my-ps5-emu/build/games/Marvel's Wolverine.app/Contents/MacOS/GameRuntime"
cp "$BK/GameRuntime.gemini-31n" "/Users/DAG294/my-ps5-emu/build/games/Marvel's Wolverine.app/Contents/MacOS/GameRuntime"
cmp "$BK/GameRuntime.gemini-31n" "/Users/DAG294/my-ps5-emu/build/games/Marvel's Wolverine.app/Contents/MacOS/GameRuntime"
echo "Installed 31n (arm=$ARM) -> /Users/DAG294/my-ps5-emu/build/games/Marvel's Wolverine.app/Contents/MacOS/GameRuntime"

bash /Users/DAG294/grokie-tools/run.sh "$BK/run" 200000 \
  "${RUN_ENV[@]}" \
  PS5_SKIP_DRAW_PS=0x71d0ed1f00 \
  PS5_LEAD1_PROBE=1 \
  PS5_NGG_PROBE=1 \
  PS5_DUMP_FRAME="$BK/run/wolv" \
  PS5_DUMP_FRAME_AT=1150,1300 \
  PS5_DUMP_HDR_AT=1150,1300

# Fixed stall watcher: tail only the last 256 KB (instant even on large logs)
# and read PID from $BK/run/pid (fallback pgrep), logging sample stderr if any.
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
        echo "[stall-watcher] flips stuck at $cur for ${stall_secs}s; sample saved to $BK/run/stall-sample-flips${cur}.txt"
      fi
      break
    fi
  done
) &

echo "Waiting for run (arm=$ARM, 200s) to finish..."
while [ ! -f "$BK/run/end.txt" ]; do sleep 2; done

echo "=== LOG SIZE ==="
ls -lh "$BK/run/console.log"
echo "=== PROGRESS / ERRORS (arm=$ARM) ==="
grep -E '\[PROGRESS\]|\[gpu-watchdog\]|\[gpu-deadline\]|metal_errors=[1-9]' "$BK/run/console.log" | tail -n 10
echo "=== GPU SAFETY STATS (LAST 3) ==="
grep '\[gpu-safety-stats\]' "$BK/run/console.log" | tail -n 3 || echo "(none)"
echo "=== LOOPCAP TOP-10 (LAST SNAPSHOT) ==="
grep '\[loopcap-top10\]' "$BK/run/console.log" | tail -n 10 || echo "(none)"
echo "=== LEAD 1 WRITE-BACK BLITS ([lead1-wb]) ==="
grep '\[lead1-wb\]' "$BK/run/console.log" | head -n 32 || echo "(none)"
echo "=== LEAD 1 WRITE-BACK SKIPS ([lead1-wb-skip]) ==="
grep '\[lead1-wb-skip\]' "$BK/run/console.log" | head -n 32 || echo "(none)"
echo "=== LEAD 1 PROBE AT FLIP ([lead1-probe-flip]) ==="
grep '\[lead1-probe-flip\]' "$BK/run/console.log" || echo "(none)"
echo "=== HDR / EXPOSURE ==="
grep -E '\[hdr-stats\]|\[exposure\].*buf3=' "$BK/run/console.log" | tail -n 10 || echo "(none)"
echo "DONE (arm=$ARM): $BK/run"
