#!/usr/bin/env bash
set -euo pipefail

# Iteration 31n AUDIO stall test (Claude Round 43, test 1 of 2):
#   Usage: bash scripts/run_31n_audio_verify.sh
#   IDENTICAL to run_31n_verify.sh cap64k (31n binary, mubuf, cap 65536,
#   PS5_LEAD1_WRITEBACK=1, quarantine ON) plus ONE added variable:
#   PS5_AUDIO_OUT=1 - the launch setting every 30-series run had and every
#   31-series run dropped. Two runs of this + two of cap64k-nowb are the
#   Round 43 stall A/B. Launch env is printed in full at the end (Round 43:
#   every scored result states its settings).
TS=$(date +%Y%m%d-%H%M%S)
BK="/Users/DAG294/my-ps5-emu-backups/gemini-31n-cap64k-audio-${TS}"
mkdir -p "$BK/run"

ctest --test-dir /Users/DAG294/my-ps5-emu/build/bbcpu-release --output-on-failure

cp /Users/DAG294/my-ps5-emu/build/bbcpu-release/src/app/my_ps5_emu "$BK/GameRuntime.gemini-31n"
codesign --force --sign - "$BK/GameRuntime.gemini-31n"
rm -f "/Users/DAG294/my-ps5-emu/build/games/Marvel's Wolverine.app/Contents/MacOS/GameRuntime"
cp "$BK/GameRuntime.gemini-31n" "/Users/DAG294/my-ps5-emu/build/games/Marvel's Wolverine.app/Contents/MacOS/GameRuntime"
cmp "$BK/GameRuntime.gemini-31n" "/Users/DAG294/my-ps5-emu/build/games/Marvel's Wolverine.app/Contents/MacOS/GameRuntime"
echo "Installed 31n (arm=cap64k + PS5_AUDIO_OUT=1) -> /Users/DAG294/my-ps5-emu/build/games/Marvel's Wolverine.app/Contents/MacOS/GameRuntime"

bash /Users/DAG294/grokie-tools/run.sh "$BK/run" 200000 \
  PS5_MUBUF_ATOMICS=1 \
  PS5_MIMG_ATOMICS=0 \
  PS5_INDIRECT_CAP=65536 \
  PS5_LEAD1_WRITEBACK=1 \
  PS5_AUDIO_OUT=1 \
  PS5_SKIP_DRAW_PS=0x71d0ed1f00 \
  PS5_LEAD1_PROBE=1 \
  PS5_NGG_PROBE=1 \
  PS5_DUMP_FRAME="$BK/run/wolv" \
  PS5_DUMP_FRAME_AT=1150,1300 \
  PS5_DUMP_HDR_AT=1150,1300

# Fixed stall watcher (same as run_31n_verify.sh): tail last 256 KB, PID from run dir.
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

echo "Waiting for run (arm=cap64k+audio, 200s) to finish..."
while [ ! -f "$BK/run/end.txt" ]; do sleep 2; done

echo "=== LAUNCH ENV (Round 43: record with every scored result) ==="
cat "$BK/run/start.txt"
echo "=== BINARY FINGERPRINT (Round 47: the label must match the binary) ==="
shasum -a 256 "$BK/GameRuntime.gemini-31n"
echo "=== LOG SIZE ==="
ls -lh "$BK/run/console.log"
echo "=== AUDIO BRIDGE ==="
grep '\[audio-bridge\]' "$BK/run/console.log" || echo "(none)"
echo "=== PROGRESS / ERRORS ==="
grep -E '\[PROGRESS\]|\[gpu-watchdog\]|\[gpu-deadline\]|metal_errors=[1-9]' "$BK/run/console.log" | tail -n 10
echo "=== GPU SAFETY STATS (LAST 3) ==="
grep '\[gpu-safety-stats\]' "$BK/run/console.log" | tail -n 3 || echo "(none)"
echo "=== LOOPCAP TOP-10 (LAST SNAPSHOT) ==="
grep '\[loopcap-top10\]' "$BK/run/console.log" | tail -n 10 || echo "(none)"
echo "=== LEAD 1 PROBE AT FLIP ==="
grep '\[lead1-probe-flip\]' "$BK/run/console.log" || echo "(none)"
echo "=== HDR / EXPOSURE ==="
grep -E '\[hdr-stats\]|\[exposure\].*buf3=' "$BK/run/console.log" | tail -n 10 || echo "(none)"
echo "DONE (arm=cap64k+audio): $BK/run"
