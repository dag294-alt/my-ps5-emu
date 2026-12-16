#!/usr/bin/env bash
set -euo pipefail

# Clean labeled .gputrace capture on already-installed SAFE GameRuntime.gemini-31h
TS="$(date '+%Y%m%d-%H%M%S')"
OUT="/Users/DAG294/my-ps5-emu-backups/gemini-31h-capture-$TS/run"
mkdir -p "$OUT"

CAPTURE_FLIP="${1:-1300}"
STOP_MS="${2:-220000}"
TRACE_PATH="$HOME/Desktop/wolv-myemu-31h-f${CAPTURE_FLIP}.gputrace"

echo "Capturing labeled 31h .gputrace at flip=${CAPTURE_FLIP} (${STOP_MS}ms) -> $TRACE_PATH"
~/grokie-tools/run.sh "$OUT" "$STOP_MS" \
  MTL_CAPTURE_ENABLED=1 \
  "PS5_GPU_CAPTURE_FLIP=$CAPTURE_FLIP" \
  "PS5_GPU_CAPTURE_PATH=$TRACE_PATH" \
  PS5_AUDIO_OUT=1 \
  PS5_SINGLE_CMD_FROM_FLIP=1600 \
  PS5_PAD_AUTOPRESS=0x4000,40000,8000,2000 \
  "PS5_DUMP_FRAME_AT=20,880,$CAPTURE_FLIP" \
  "PS5_DUMP_FRAME=$OUT/wolv"

echo "Waiting for run ($((STOP_MS/1000))s) to finish..."
while [ ! -f "$OUT/end.txt" ]; do sleep 2; done

echo "=== PROGRESS / ERRORS ==="
grep -E "\[PROGRESS\]|metal_errors|\[gpu-deadline\]|\[gpu-capture\]" "$OUT/console.log" | tail -n 12 || true
echo "=== GPUTRACE FILE ==="
ls -ld "$TRACE_PATH" 2>/dev/null || echo "gputrace not found"
echo "DONE: $OUT"
