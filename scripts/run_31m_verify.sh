#!/usr/bin/env bash
set -euo pipefail

# Iteration 31m verify (Codex bounded write-back, Claude Rounds 34/35):
#   Usage: bash scripts/run_31m_verify.sh [ondemand|eager]
#   Default mode: ondemand (PS5_LEAD1_WRITEBACK=1)
#   Conditions intentionally IDENTICAL to the failed 31l run (quarantine ON,
#   PS5_MUBUF_ATOMICS=1, PS5_MIMG_ATOMICS=0, PS5_INDIRECT_CAP=65536,
#   PS5_LEAD1_PROBE=1) so the only changed variable is the write-back bound.
#   The script stops before installing if any CTest fails (set -e + ctest first).
MODE="${1:-ondemand}"
case "$MODE" in
  ondemand) WB_VAL=1 ;;
  eager)    WB_VAL=2 ;;
  *) echo "Usage: $0 [ondemand|eager]"; exit 2 ;;
esac

TS=$(date +%Y%m%d-%H%M%S)
BK="/Users/DAG294/my-ps5-emu-backups/codex-31m-${MODE}-${TS}"
mkdir -p "$BK/run"

ctest --test-dir /Users/DAG294/my-ps5-emu/build/bbcpu-release --output-on-failure

cp /Users/DAG294/my-ps5-emu/build/bbcpu-release/src/app/my_ps5_emu "$BK/GameRuntime.codex-31m"
codesign --force --sign - "$BK/GameRuntime.codex-31m"
rm -f "/Users/DAG294/my-ps5-emu/build/games/Marvel's Wolverine.app/Contents/MacOS/GameRuntime"
cp "$BK/GameRuntime.codex-31m" "/Users/DAG294/my-ps5-emu/build/games/Marvel's Wolverine.app/Contents/MacOS/GameRuntime"
cmp "$BK/GameRuntime.codex-31m" "/Users/DAG294/my-ps5-emu/build/games/Marvel's Wolverine.app/Contents/MacOS/GameRuntime"
echo "Installed 31m (mode=$MODE, PS5_LEAD1_WRITEBACK=$WB_VAL) -> /Users/DAG294/my-ps5-emu/build/games/Marvel's Wolverine.app/Contents/MacOS/GameRuntime"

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

# Stall watcher (Claude Round 38): if flips stop for 15 s while GameRuntime is
# alive, snapshot all threads with `sample` once, into the run dir.
(
  last_flips=-1; stall_secs=0
  while [ ! -f "$BK/run/end.txt" ]; do
    sleep 5
    cur=$(grep -o 'flips=[0-9]*' "$BK/run/console.log" 2>/dev/null | tail -1 | cut -d= -f2)
    [ -z "$cur" ] && continue
    if [ "$cur" = "$last_flips" ]; then
      stall_secs=$((stall_secs+5))
    else
      stall_secs=0; last_flips=$cur
    fi
    if [ "$stall_secs" -ge 15 ]; then
      pid=$(pgrep -x GameRuntime | head -1)
      if [ -n "$pid" ]; then
        sample "$pid" 5 -file "$BK/run/stall-sample-flips${cur}.txt" >/dev/null 2>&1 || true
        echo "[stall-watcher] flips stuck at $cur for ${stall_secs}s; sample saved to stall-sample-flips${cur}.txt"
      fi
      break
    fi
  done
) &

echo "Waiting for run (mode=$MODE, 200s) to finish..."
while [ ! -f "$BK/run/end.txt" ]; do sleep 2; done

echo "=== PROGRESS / ERRORS (mode=$MODE) ==="
grep -E '\[PROGRESS\]|\[gpu-watchdog\]|\[gpu-deadline\]|metal_errors=[1-9]' "$BK/run/console.log" | tail -n 10
echo "=== GPU SAFETY STATS (LAST 3) ==="
grep '\[gpu-safety-stats\]' "$BK/run/console.log" | tail -n 3 || echo "(none)"
echo "=== LEAD 1 WRITE-BACK BLITS ([lead1-wb]) ==="
grep '\[lead1-wb\]' "$BK/run/console.log" | head -n 32 || echo "(none)"
echo "=== LEAD 1 WRITE-BACK SKIPS ([lead1-wb-skip]) ==="
grep '\[lead1-wb-skip\]' "$BK/run/console.log" | head -n 32 || echo "(none)"
echo "=== LEAD 1 PROBE AT FLIP ([lead1-probe-flip]) ==="
grep '\[lead1-probe-flip\]' "$BK/run/console.log" || echo "(none)"
echo "=== LEAD 2 IMPOSSIBLE / CAPPED INDIRECT DISPATCHES (GPU) ==="
grep '\[disp-ind-gpu-log\]' "$BK/run/console.log" | head -n 12 || echo "(none)"
echo "=== NGG ARGS (NONZERO) ==="
grep '\[ngg-args\]' "$BK/run/console.log" | grep -v 'pre=(0,1,0,0,0)' | head -n 12 || echo "(none)"
echo "=== HDR / EXPOSURE ==="
grep -E '\[hdr-stats\]|\[exposure\].*buf3=' "$BK/run/console.log" | tail -n 12 || echo "(none)"
echo "DONE (mode=$MODE): $BK/run"
