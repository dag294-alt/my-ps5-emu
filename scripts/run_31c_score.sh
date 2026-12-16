#!/usr/bin/env bash
set -euo pipefail

export PATH="/opt/homebrew/opt/llvm/bin:/opt/homebrew/bin:/usr/local/bin:$PATH"
REPO="/Users/DAG294/my-ps5-emu"
APP_BIN="$REPO/build/games/Marvel's Wolverine.app/Contents/MacOS/GameRuntime"
SAFE_31C="/Users/DAG294/my-ps5-emu-backups/gemini-31c-verify-20261204-212610/GameRuntime.gemini-31c"
TS="$(date '+%Y%m%d-%H%M%S')"
BK="/Users/DAG294/my-ps5-emu-backups/gemini-31c-score-$TS"
mkdir -p "$BK"

CAPTURE_FLIP="${1:-1555}"
STOP_MS="${2:-360000}"
TRACE_PATH="$HOME/Desktop/wolv-myemu-31c-f${CAPTURE_FLIP}.gputrace"

# Verify 31c is the installed GameRuntime
cmp -s "$SAFE_31C" "$APP_BIN" || {
  echo "ERROR: Installed GameRuntime does not match GameRuntime.gemini-31c" >&2
  exit 1
}
echo "Confirmed installed binary: GameRuntime.gemini-31c"

# Remove any stale trace at target path
rm -rf "$TRACE_PATH"

OUT="$BK/run_score"
~/grokie-tools/run.sh "$OUT" "$STOP_MS" \
  MTL_CAPTURE_ENABLED=1 \
  "PS5_GPU_CAPTURE_FLIP=$CAPTURE_FLIP" \
  "PS5_GPU_CAPTURE_PATH=$TRACE_PATH" \
  PS5_AUDIO_OUT=1 \
  PS5_SINGLE_CMD_FROM_FLIP=1600 \
  PS5_PAD_AUTOPRESS=0x4000,40000,8000,2000 \
  PS5_DUMP_FRAME_AT=20,880,950,1150,1300,1450,1555,1570,1620 \
  "PS5_DUMP_FRAME=$OUT/wolv"

echo "Waiting for 31c scoring run ($((STOP_MS/1000))s) + f${CAPTURE_FLIP} .gputrace capture to finish..."
while [ ! -f "$OUT/end.txt" ]; do sleep 2; done

echo "=== PROGRESS / ERRORS / CAPTURE ==="
grep -E "\[PROGRESS\]|metal_errors|\[gpu-deadline\]|\[gpu-watchdog\]|\[gpu-capture\]" "$OUT/console.log" | tail -n 20 || true
echo "=== LIGHTING PASS ([light-pass:]) ==="
grep -E "\[light-pass:" "$OUT/console.log" | head -n 30 || echo "(none)"
echo "=== HDR STATS & WRITERS ==="
grep -E "\[hdr-stats\]|\[hdr-writers\]" "$OUT/console.log" | head -n 30 || echo "(none)"
echo "=== EXPOSURE (EV per segment) ==="
grep -E "\[exposure\] (flip=|  buf3=)" "$OUT/console.log" | tail -n 30 || echo "(none)"
echo "=== SLOW DRAWS / CB PROF ==="
grep -E "\[slow-draw|\[cb-prof\]" "$OUT/console.log" | tail -n 20 || echo "(none)"
echo "=== WHITE LAYER ([alias-714c6c]) ==="
grep -E "\[alias-714c6c\]" "$OUT/console.log" | head -n 15 || echo "(none)"
echo "=== GPUTRACE & DUMPED FRAMES ==="
ls -ld "$TRACE_PATH" 2>/dev/null || echo "gputrace not found"
ls -lh "$OUT"/wolv-f* 2>/dev/null || true
echo "DONE: $OUT"
