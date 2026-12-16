#!/usr/bin/env bash
set -euo pipefail

# Round 49/50 r42-only repeat runner:
#   - Verifies installed GameRuntime sha256 == r42 baseline (2e6f4e52...) before EVERY run.
#   - NEVER touches build/bbcpu-release (refuses to run on sha256 mismatch).
#   - Captures a host-level `sample` of GameRuntime's own threads if flips stall >= 15 s.
# Usage:
#   bash /Users/DAG294/my-ps5-emu/scripts/run_r42_repeat.sh wb 3
#   bash /Users/DAG294/my-ps5-emu/scripts/run_r42_repeat.sh nowb 1

MODE="${1:-wb}"
REPS="${2:-1}"
case "$MODE" in
  wb)   WB_VAL=1 ;;
  nowb) WB_VAL=0 ;;
  *) echo "Usage: $0 [wb|nowb] [repeats]"; exit 2 ;;
esac

EXPECTED_SHA="2e6f4e520a596c47b226e009fc4963fcfe0de48ff50ad7fd50062b6b9966b9db"
APP_BIN="/Users/DAG294/my-ps5-emu/build/games/Marvel's Wolverine.app/Contents/MacOS/GameRuntime"

for i in $(seq 1 "$REPS"); do
  if pgrep -x GameRuntime >/dev/null 2>&1; then
    echo "REFUSED: existing GameRuntime process is still running:"
    pgrep -lf GameRuntime
    exit 1
  fi

  ACTUAL_SHA=$(shasum -a 256 "$APP_BIN" | awk '{print $1}')
  if [ "$ACTUAL_SHA" != "$EXPECTED_SHA" ]; then
    echo "REFUSED (Round 47/49 provenance guard): installed GameRuntime sha256 mismatch!"
    echo "  expected (r42): $EXPECTED_SHA"
    echo "  actual:         $ACTUAL_SHA"
    echo "Restore r42 from /Users/DAG294/my-ps5-emu-backups/gemini-r42-wb-20261205-113604/GameRuntime.gemini-r42 first."
    exit 1
  fi

  TS=$(date +%Y%m%d-%H%M%S)
  BK="/Users/DAG294/my-ps5-emu-backups/gemini-r42-rep${i}-${MODE}-${TS}"
  mkdir -p "$BK/run"

  echo "================================================================"
  echo "=== r42 REPEAT $i/$REPS (mode=$MODE, PS5_LEAD1_WRITEBACK=$WB_VAL) ==="
  date
  echo "INSTALLED_BIN_SHA256=$ACTUAL_SHA (VERIFIED r42)"
  echo "LAUNCH_ENV: PS5_LEAD1_WRITEBACK=$WB_VAL PS5_MUBUF_ATOMICS=1 PS5_MIMG_ATOMICS=0 PS5_INDIRECT_CAP=65536 PS5_SKIP_DRAW_PS=0x71d0ed1f00 PS5_LEAD1_PROBE=1 PS5_NGG_PROBE=1 PS5_DUMP_FRAME=$BK/run/wolv PS5_DUMP_FRAME_AT=1150,1300 PS5_DUMP_HDR_AT=1150,1300 PS5_DUMP_DCB_AT=65000,85000"
  echo "================================================================"

  {
    echo "date=$(date -Iseconds)"
    echo "mode=$MODE"
    echo "repeat=$i/$REPS"
    echo "binary=$APP_BIN"
    echo "sha256=$ACTUAL_SHA"
    echo "env=PS5_LEAD1_WRITEBACK=$WB_VAL PS5_MUBUF_ATOMICS=1 PS5_MIMG_ATOMICS=0 PS5_INDIRECT_CAP=65536 PS5_SKIP_DRAW_PS=0x71d0ed1f00 PS5_LEAD1_PROBE=1 PS5_NGG_PROBE=1 PS5_DUMP_FRAME=$BK/run/wolv PS5_DUMP_FRAME_AT=1150,1300 PS5_DUMP_HDR_AT=1150,1300 PS5_DUMP_DCB_AT=65000,85000"
  } > "$BK/run/provenance.txt"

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
      if [ -z "$cur" ]; then continue; fi
      if [ "$cur" = "$last_flips" ]; then
        stall_secs=$((stall_secs+5))
      else
        stall_secs=0; last_flips=$cur
      fi
      if [ "$stall_secs" -ge 15 ]; then
        pid=$(cat "$BK/run/pid" 2>/dev/null || pgrep -x GameRuntime | head -1 || true)
        if [ -n "$pid" ] && kill -0 "$pid" 2>/dev/null; then
          OUT="$BK/run/host-sample-flips${cur}.txt"
          sample "$pid" 5 -file "$OUT" 2>"$BK/run/host-sample.err" || true
          echo "[stall-watcher] flips stuck at $cur for ${stall_secs}s; host thread sample saved -> $OUT"
        fi
        break
      fi
    done
  ) &
  WATCHER_PID=$!

  echo "Waiting for r42 repeat $i/$REPS (mode=$MODE, 200s) to finish..."
  while [ ! -f "$BK/run/end.txt" ]; do sleep 2; done
  wait "$WATCHER_PID" 2>/dev/null || true

  echo "=== REPEAT $i/$REPS SUMMARY ($BK/run) ==="
  ls -lh "$BK/run/console.log"
  grep -E '\[PROGRESS\]|\[gpu-watchdog\]|\[gpu-deadline\]|metal_errors=[1-9]' "$BK/run/console.log" | tail -n 6
  echo "--- [gpu-safety-stats] ---"
  grep '\[gpu-safety-stats\]' "$BK/run/console.log" | tail -n 2 || echo "(none)"
  echo "--- [flip-freeze] ---"
  grep '\[flip-freeze\]' "$BK/run/console.log" | tail -n 6 || echo "(none - no flip freeze!)"
  echo "--- [lead1-probe-flip] & [lead1-probe-alt] (0x7164a00000 & 0x713efd0000) ---"
  grep -E '\[lead1-probe-(flip|alt)\].*(0x7164a00000|0x713efd0000)' "$BK/run/console.log" | tail -n 12 || echo "(none)"
  echo "--- [hdr-stats] & [hdr-stats-alt] ---"
  grep -E '\[hdr-stats(-alt)?\]' "$BK/run/console.log" | tail -n 6 || echo "(none)"
  echo "--- HOST THREAD SAMPLES ---"
  ls -lh "$BK/run/"host-sample*.txt 2>/dev/null || echo "(none - no freeze sample needed)"
  echo "DONE repeat $i/$REPS: $BK/run"
  sleep 3
done
