#!/usr/bin/env bash
set -euo pipefail

export PATH="/opt/homebrew/opt/llvm/bin:/opt/homebrew/bin:/usr/local/bin:$PATH"
REPO="/Users/DAG294/my-ps5-emu"
APP_BIN="$REPO/build/games/Marvel's Wolverine.app/Contents/MacOS/GameRuntime"
TS="$(date '+%Y%m%d-%H%M%S')"
BK="/Users/DAG294/my-ps5-emu-backups/gemini-31h-verify-$TS"
mkdir -p "$BK"

STOP_MS="${1:-200000}"

# 1. Full 10/10 Metal CTest (includes 31h MUBUF atomics default-OFF + opt-in-ON unit tests)
ctest --test-dir "$REPO/build/bbcpu-release" --output-on-failure

# 2. Backup installed GameRuntime + sign copy outside bundle + atomic install
cp "$APP_BIN" "$BK/GameRuntime.prev"
cp "$REPO/build/bbcpu-release/src/app/my_ps5_emu" "$BK/GameRuntime.gemini-31h"
codesign --force --sign - "$BK/GameRuntime.gemini-31h"
rm -f "$APP_BIN"
cp "$BK/GameRuntime.gemini-31h" "$APP_BIN"
cmp "$BK/GameRuntime.gemini-31h" "$APP_BIN"
echo "Installed 31h -> $APP_BIN"

# 3. Safe default 31h run (PS5_MUBUF_ATOMICS OFF, PS5_UNIFY_MIPS OFF — 31f safety + labels + Round 26 probes)
OUT="$BK/run"
~/grokie-tools/run.sh "$OUT" "$STOP_MS" \
  PS5_NGG_PROBE=1 \
  PS5_AUDIO_OUT=1 \
  PS5_SINGLE_CMD_FROM_FLIP=1600 \
  PS5_PAD_AUTOPRESS=0x4000,40000,8000,2000 \
  PS5_DUMP_FRAME_AT=20,880,1150,1300 \
  "PS5_DUMP_FRAME=$OUT/wolv"

echo "Waiting for run ($((STOP_MS/1000))s) to finish..."
while [ ! -f "$OUT/end.txt" ]; do sleep 2; done

echo "=== PROGRESS / ERRORS ==="
grep -E "\[PROGRESS\]|metal_errors|\[gpu-deadline\]|\[gpu-watchdog\]" "$OUT/console.log" | tail -n 10 || true
echo "=== CULLING CS TEXTURES + MIP LEVELS ([cull-tex]) ==="
grep -E "\[cull-tex\]" "$OUT/console.log" | head -n 40 || echo "(none)"
echo "=== 0x713ab20000 CB_COLOR0_VIEW MIP PROBE ([cb-mip-713ab2]) ==="
grep -E "\[cb-mip-713ab2\]" "$OUT/console.log" | head -n 40 || echo "(none)"
echo "=== NGG ARGS ([ngg-args]) ==="
grep -E "\[ngg-args\]" "$OUT/console.log" | head -n 20 || echo "(none)"
echo "DONE: $OUT"
