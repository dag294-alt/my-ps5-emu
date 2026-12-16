#!/usr/bin/env bash
set -euo pipefail

export PATH="/opt/homebrew/opt/llvm/bin:/opt/homebrew/bin:/usr/local/bin:$PATH"
REPO="/Users/DAG294/my-ps5-emu"
APP_BIN="$REPO/build/games/Marvel's Wolverine.app/Contents/MacOS/GameRuntime"
TS="$(date '+%Y%m%d-%H%M%S')"
BK="/Users/DAG294/my-ps5-emu-backups/gemini-31e-verify-$TS"
mkdir -p "$BK"

STOP_MS="${1:-200000}"

# 1. Full 10/10 Metal CTest (including new Phase 0 §4 NGG Object+Mesh CTests)
ctest --test-dir "$REPO/build/bbcpu-release" --output-on-failure

# 2. Backup installed GameRuntime + sign copy outside bundle + atomic install
cp "$APP_BIN" "$BK/GameRuntime.prev"
cp "$REPO/build/bbcpu-release/src/app/my_ps5_emu" "$BK/GameRuntime.gemini-31e"
codesign --force --sign - "$BK/GameRuntime.gemini-31e"
rm -f "$APP_BIN"
cp "$BK/GameRuntime.gemini-31e" "$APP_BIN"
cmp "$BK/GameRuntime.gemini-31e" "$APP_BIN"
echo "Installed 31e -> $APP_BIN"

# 3. Protected run (default 200 s short safety run with PS5_NGG_PROBE=1; pass 300000 for full prologue)
OUT="$BK/run"
~/grokie-tools/run.sh "$OUT" "$STOP_MS" \
  PS5_NGG_PROBE=1 \
  PS5_AUDIO_OUT=1 \
  PS5_SINGLE_CMD_FROM_FLIP=1600 \
  PS5_PAD_AUTOPRESS=0x4000,40000,8000,2000 \
  PS5_DUMP_FRAME_AT=20,880,1150,1300,1555,1570 \
  "PS5_DUMP_FRAME=$OUT/wolv"

echo "Waiting for run ($((STOP_MS/1000))s) to finish..."
while [ ! -f "$OUT/end.txt" ]; do sleep 2; done

echo "=== PROGRESS / ERRORS ==="
grep -E "\[PROGRESS\]|metal_errors|\[gpu-deadline\]|\[gpu-watchdog\]" "$OUT/console.log" | tail -n 15 || true
echo "=== NGG PHASE 0 PROBE ([ngg-probe]) ==="
grep -E "\[ngg-probe\]" "$OUT/console.log" | head -n 40 || echo "(none)"
echo "=== NGG MESH PIPELINES ([ngg-mesh]) ==="
grep -E "\[ngg-mesh\]" "$OUT/console.log" | head -n 20 || echo "(none)"
echo "=== LIGHTING PASS & HDR STATS ==="
grep -E "\[light-pass:|\[hdr-stats\]|\[hdr-writers\]" "$OUT/console.log" | head -n 35 || true
echo "=== EXPOSURE ==="
grep -E "\[exposure\] (flip=|  buf3=)" "$OUT/console.log" | tail -n 14 || true
echo "DONE: $OUT"
