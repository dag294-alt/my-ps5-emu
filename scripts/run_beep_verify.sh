#!/usr/bin/env bash
set -euo pipefail
export PATH="/opt/homebrew/bin:/usr/local/bin:$PATH"
cd /Users/DAG294/my-ps5-emu

# Memory guard: a loaded local model (~19 GB for qwen3-coder:30b) shares the
# 36 GB unified memory with the game and can skew a run. Unload first.
ollama stop qwen3-coder:30b 2>/dev/null || true
ollama ps || true

cmake --build build/bbcpu-release
ctest --test-dir build/bbcpu-release --output-on-failure
pgrep -x GameRuntime && { echo "ERROR: GameRuntime already running"; exit 1; } || true

OUT="/Users/DAG294/my-ps5-emu-backups/beep-verify-$(date +%Y%m%d-%H%M%S)"
mkdir -p "$OUT/run90"
cp build/bbcpu-release/src/app/my_ps5_emu "$OUT/GameRuntime.beep"
codesign --force --sign - "$OUT/GameRuntime.beep"
codesign --verify --strict "$OUT/GameRuntime.beep"

DST="/Users/DAG294/my-ps5-emu/build/games/Marvel's Wolverine.app/Contents/MacOS/GameRuntime"
cp "$OUT/GameRuntime.beep" "$DST.tmp" && mv -f "$DST.tmp" "$DST" && cmp "$OUT/GameRuntime.beep" "$DST"
echo "Installed beep build -> $DST"
echo "LISTEN NOW: 1-second 440 Hz tone should play at startup."

/Users/DAG294/grokie-tools/run.sh "$OUT/run90" 90000 \
  PS5_AUDIO_TEST_TONE=1

while [ ! -f "$OUT/run90/end.txt" ]; do sleep 3; done

LOG="$OUT/run90/console.log"
echo "=== PROGRESS / ERRORS ==="
grep -E "\[PROGRESS\]|gpu-deadline|gpu-watchdog|Render PSO error" "$LOG" | tail -8 || true
echo "=== AUDIO ==="
grep -i -E "audio|tone|coreaudio" "$LOG" | head -30 || true
echo "DONE: $OUT/run90"
