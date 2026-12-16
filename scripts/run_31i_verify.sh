#!/usr/bin/env bash
set -euo pipefail

export PATH="/opt/homebrew/opt/llvm/bin:/opt/homebrew/bin:/usr/local/bin:$PATH"
REPO="/Users/DAG294/my-ps5-emu"
APP_BIN="$REPO/build/games/Marvel's Wolverine.app/Contents/MacOS/GameRuntime"
TS="$(date '+%Y%m%d-%H%M%S')"
BK="/Users/DAG294/my-ps5-emu-backups/gemini-31i-verify-$TS"
mkdir -p "$BK"

STOP_MS="${1:-160000}"

# 1. Full 10/10 Metal CTest
ctest --test-dir "$REPO/build/bbcpu-release" --output-on-failure

# 2. Backup installed GameRuntime + sign copy outside bundle + atomic install
cp "$APP_BIN" "$BK/GameRuntime.prev"
cp "$REPO/build/bbcpu-release/src/app/my_ps5_emu" "$BK/GameRuntime.gemini-31i"
codesign --force --sign - "$BK/GameRuntime.gemini-31i"
rm -f "$APP_BIN"
cp "$BK/GameRuntime.gemini-31i" "$APP_BIN"
cmp "$BK/GameRuntime.gemini-31i" "$APP_BIN"
echo "Installed 31i -> $APP_BIN"

# 3. Short SAFE capped atomics run:
#    - PS5_INDIRECT_CAP=4096 enforced on Mesh + Compute + ALL non-mesh indirect draws
#    - PS5_SKIP_DRAW_PS=0x71d0ed1f00 logs exact args of the hanging PS and skips it cleanly
OUT="$BK/run"
~/grokie-tools/run.sh "$OUT" "$STOP_MS" \
  PS5_MUBUF_ATOMICS=1 \
  PS5_INDIRECT_CAP=4096 \
  PS5_SKIP_DRAW_PS=0x71d0ed1f00 \
  PS5_NGG_PROBE=1 \
  PS5_AUDIO_OUT=1 \
  PS5_SINGLE_CMD_FROM_FLIP=890 \
  PS5_PAD_AUTOPRESS=0x4000,40000,8000,2000 \
  PS5_DUMP_FRAME_AT=920,1050,1150,1300 \
  "PS5_DUMP_FRAME=$OUT/wolv"

echo "Waiting for run ($((STOP_MS/1000))s) to finish..."
while [ ! -f "$OUT/end.txt" ]; do sleep 2; done

echo "=== PROGRESS / ERRORS ==="
grep -E "\[PROGRESS\]|metal_errors|\[gpu-deadline\]|\[gpu-watchdog\]" "$OUT/console.log" | tail -n 12 || true
echo "=== SKIPPED PS ARGS ([draw-skip-ps]) ==="
grep -E "\[draw-skip-ps\]" "$OUT/console.log" | head -n 32 || echo "(none)"
echo "=== NON-MESH INDIRECT CAP SKIPS ([ind-cap-skip-draw]) ==="
grep -E "\[ind-cap-skip-draw\]" "$OUT/console.log" | head -n 20 || echo "(none)"
echo "=== MESH INDIRECT CAP SKIPS ([ind-cap-skip]) ==="
grep -E "\[ind-cap-skip\]" "$OUT/console.log" | head -n 20 || echo "(none)"
echo "=== NGG ARGS ([ngg-args]) ==="
grep -E "\[ngg-args\]" "$OUT/console.log" | head -n 20 || echo "(none)"
echo "DONE: $OUT"
