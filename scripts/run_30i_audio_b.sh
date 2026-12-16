#!/usr/bin/env bash
set -euo pipefail
export PATH="/opt/homebrew/bin:/usr/local/bin:$PATH"
cd /Users/DAG294/my-ps5-emu

pgrep -x GameRuntime && { echo "ERROR: GameRuntime already running"; exit 1; } || true

OUT="/Users/DAG294/my-ps5-emu-backups/gemini-30i-audio-b-$(date +%Y%m%d-%H%M%S)"
mkdir -p "$OUT/run90"

/Users/DAG294/grokie-tools/run.sh "$OUT/run90" 90000 \
  PS5_AUDIO_OUT=1 \
  PS5_AUDIO_LEVELS=1 \
  PS5_PAD_AUTOPRESS=0x4000,40000,8000,2000

while [ ! -f "$OUT/run90/end.txt" ]; do sleep 2; done

LOG="$OUT/run90/console.log"
echo "=== PROGRESS ==="
grep "\[PROGRESS\]" "$LOG" | tail -5 || true
echo "=== AUDIO-LEVEL (first 30 + last 20) ==="
grep -c "\[audio-level\]" "$LOG" || true
grep "\[audio-level\]" "$LOG" | head -30 || true
echo "---"
grep "\[audio-level\]" "$LOG" | tail -20 || true
echo "DONE: $OUT/run90"
