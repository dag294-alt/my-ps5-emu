#!/usr/bin/env bash
set -euo pipefail

export PATH="/opt/homebrew/opt/llvm/bin:/opt/homebrew/bin:/usr/local/bin:$PATH"
REPO="/Users/DAG294/my-ps5-emu"
APP_BIN="$REPO/build/games/Marvel's Wolverine.app/Contents/MacOS/GameRuntime"
TS="$(date '+%Y%m%d-%H%M%S')"
BK="/Users/DAG294/my-ps5-emu-backups/gemini-30s-verify-$TS"
mkdir -p "$BK"

# 1. Full 10/10 Metal CTest
ctest --test-dir "$REPO/build/bbcpu-release" --output-on-failure

# 2. Backup installed GameRuntime + sign copy outside bundle + atomic install
cp "$APP_BIN" "$BK/GameRuntime.prev"
cp "$REPO/build/bbcpu-release/src/app/my_ps5_emu" "$BK/GameRuntime.gemini-30s"
codesign --force --sign - "$BK/GameRuntime.gemini-30s"
rm -f "$APP_BIN"
cp "$BK/GameRuntime.gemini-30s" "$APP_BIN"
cmp "$BK/GameRuntime.gemini-30s" "$APP_BIN"
echo "Installed 30s -> $APP_BIN"

# 3. 300 s protected run (GPU-timeline labels ON by default, PS5_EARLY_LABELS=1 A/B switch)
OUT="$BK/run300"
~/grokie-tools/run.sh "$OUT" 300000 \
  PS5_AUDIO_OUT=1 \
  PS5_SINGLE_CMD_FROM_FLIP=1600 \
  PS5_PAD_AUTOPRESS=0x4000,40000,8000,2000 \
  PS5_DUMP_FRAME_AT=20,60,880,950,1150,1570,1620 \
  "PS5_DUMP_FRAME=$OUT/wolv"

echo "Waiting for run300 to finish (watch for SIE opening card + prologue HDR)..."
while [ ! -f "$OUT/end.txt" ]; do sleep 2; done

echo "=== PROGRESS / ERRORS ==="
grep -E "\[PROGRESS\]|metal_errors|\[gpu-deadline\]|\[gpu-cb-slow\]|Render PSO error" "$OUT/console.log" | tail -n 15 || true
echo "=== HDR WRITERS (f1570) ==="
grep "\[hdr-writers\]" "$OUT/console.log" | head -n 30 || true
echo "=== LIGHT PASS (f1550+) ==="
grep -E "\[light-pass:|\[hdr-stats\]|\[exposure\]" "$OUT/console.log" | tail -n 45 || true
echo "DONE: $OUT"
