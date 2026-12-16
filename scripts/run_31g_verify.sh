#!/usr/bin/env bash
set -euo pipefail

export PATH="/opt/homebrew/opt/llvm/bin:/opt/homebrew/bin:/usr/local/bin:$PATH"
REPO="/Users/DAG294/my-ps5-emu"
APP_BIN="$REPO/build/games/Marvel's Wolverine.app/Contents/MacOS/GameRuntime"
TS="$(date '+%Y%m%d-%H%M%S')"
BK="/Users/DAG294/my-ps5-emu-backups/gemini-31g-verify-$TS"
mkdir -p "$BK"

STOP_MS="${1:-200000}"

# 1. Full 10/10 Metal CTest (includes new 31g MUBUF atomic + multi-UAV CTest)
ctest --test-dir "$REPO/build/bbcpu-release" --output-on-failure

# 2. Backup installed GameRuntime + sign copy outside bundle + atomic install
cp "$APP_BIN" "$BK/GameRuntime.prev"
cp "$REPO/build/bbcpu-release/src/app/my_ps5_emu" "$BK/GameRuntime.gemini-31g"
codesign --force --sign - "$BK/GameRuntime.gemini-31g"
rm -f "$APP_BIN"
cp "$BK/GameRuntime.gemini-31g" "$APP_BIN"
cmp "$BK/GameRuntime.gemini-31g" "$APP_BIN"
echo "Installed 31g -> $APP_BIN"

# 3. Protected run (200 s with PS5_NGG_PROBE=1 to verify nonzero indirect vertex_count + 0x713f230000 rasterization)
OUT="$BK/run"
~/grokie-tools/run.sh "$OUT" "$STOP_MS" \
  PS5_NGG_PROBE=1 \
  PS5_AUDIO_OUT=1 \
  PS5_SINGLE_CMD_FROM_FLIP=850 \
  PS5_PAD_AUTOPRESS=0x4000,40000,8000,2000 \
  PS5_DUMP_FRAME_AT=20,880,1150,1300 \
  "PS5_DUMP_FRAME=$OUT/wolv"

echo "Waiting for run ($((STOP_MS/1000))s) to finish..."
while [ ! -f "$OUT/end.txt" ]; do sleep 2; done

echo "=== PROGRESS / ERRORS ==="
grep -E "\[PROGRESS\]|metal_errors|\[gpu-deadline\]|\[gpu-watchdog\]" "$OUT/console.log" | tail -n 10 || true
echo "=== CULLING CS DEPTH/HIZ TEXTURE TWINS ([cull-tex]) ==="
grep -E "\[cull-tex\]" "$OUT/console.log" | head -n 20 || echo "(none)"
echo "=== NGG ARGS (FIRST 20) ==="
grep -E "\[ngg-args\]" "$OUT/console.log" | head -n 20 || echo "(none)"
echo "=== NGG PROBE ==="
grep -E "\[ngg-probe\]" "$OUT/console.log" | head -n 20 || echo "(none)"
echo "=== G-BUFFER / HDR DUMPS ==="
ls -lh "$OUT"/wolv_*.ppm "$OUT"/wolv-f1300*.ppm 2>/dev/null || true
echo "DONE: $OUT"
