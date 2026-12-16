#!/usr/bin/env bash
set -euo pipefail

# Short SAFE capped atomics test on already-installed GameRuntime.gemini-31h
# Safety rule (Claude Round 27): NEVER run PS5_MUBUF_ATOMICS=1 without PS5_INDIRECT_CAP; keep first run short.
TS="$(date '+%Y%m%d-%H%M%S')"
OUT="/Users/DAG294/my-ps5-emu-backups/gemini-31h-atomics-safe-$TS/run"
mkdir -p "$OUT"

STOP_MS="${1:-135000}"
CAP="${2:-4096}"

echo "Running short SAFE atomics test (${STOP_MS}ms, PS5_INDIRECT_CAP=${CAP}) on installed 31h..."
~/grokie-tools/run.sh "$OUT" "$STOP_MS" \
  PS5_MUBUF_ATOMICS=1 \
  "PS5_INDIRECT_CAP=$CAP" \
  PS5_NGG_PROBE=1 \
  PS5_AUDIO_OUT=1 \
  PS5_SINGLE_CMD_FROM_FLIP=890 \
  PS5_PAD_AUTOPRESS=0x4000,40000,8000,2000 \
  PS5_DUMP_FRAME_AT=920,1050,1150 \
  "PS5_DUMP_FRAME=$OUT/wolv"

echo "Waiting for run ($((STOP_MS/1000))s) to finish..."
while [ ! -f "$OUT/end.txt" ]; do sleep 2; done

echo "=== PROGRESS / ERRORS ==="
grep -E "\[PROGRESS\]|metal_errors|\[gpu-deadline\]|\[gpu-watchdog\]" "$OUT/console.log" | tail -n 12 || true
echo "=== GPU INDIRECT CAP SKIPS ([ind-cap-skip]) ==="
grep -E "\[ind-cap-skip\]" "$OUT/console.log" | head -n 40 || echo "(none)"
echo "=== NGG ARGS ([ngg-args]) ==="
grep -E "\[ngg-args\]" "$OUT/console.log" | head -n 20 || echo "(none)"
echo "DONE: $OUT"
