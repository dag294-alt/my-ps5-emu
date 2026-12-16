#!/usr/bin/env bash
set -euo pipefail

# Iteration 31j verify: 10/10 Metal CTest + 200s safe default run with PS5_LEAD1_PROBE=1
# (Lead 1 cheap first look: GPU UAV vs guest memory for 0x714b640000, 0x714be40000, 0x7164a00000
#  + Lead 2 hash-keyed impossible/capped indirect dispatch logging).
export PATH="/opt/homebrew/opt/llvm/bin:/opt/homebrew/bin:/usr/local/bin:$PATH"
ctest --test-dir /Users/DAG294/my-ps5-emu/build/bbcpu-release --output-on-failure

TS=$(date +%Y%m%d-%H%M%S)
BK="/Users/DAG294/my-ps5-emu-backups/gemini-31j-verify-${TS}"
mkdir -p "$BK/run"

APP_BIN="/Users/DAG294/my-ps5-emu/build/games/Marvel's Wolverine.app/Contents/MacOS/GameRuntime"
cp "$APP_BIN" "$BK/GameRuntime.prev"
cp /Users/DAG294/my-ps5-emu/build/bbcpu-release/src/app/my_ps5_emu "$BK/GameRuntime.gemini-31j"
codesign --force --sign - "$BK/GameRuntime.gemini-31j"
rm -f "$APP_BIN"
cp "$BK/GameRuntime.gemini-31j" "$APP_BIN"
cmp "$BK/GameRuntime.gemini-31j" "$APP_BIN"
echo "Installed 31j -> $APP_BIN"

bash /Users/DAG294/grokie-tools/run.sh "$BK/run" 200000 \
  PS5_LEAD1_PROBE=1 \
  PS5_DUMP_FRAME="$BK/run/wolv" \
  PS5_DUMP_FRAME_AT=1150,1300 \
  PS5_DUMP_HDR_AT=1150,1300

echo "Waiting for run (200s) to finish..."
while [ ! -f "$BK/run/end.txt" ]; do sleep 2; done

echo "=== PROGRESS / ERRORS ==="
grep -E '\[PROGRESS\]|\[gpu-watchdog\]|\[gpu-deadline\]|metal_errors=[1-9]' "$BK/run/console.log" | tail -n 10
echo "=== LEAD 1 PROBE (UAV vs GUEST MEMORY) ==="
grep '\[lead1-probe\]' "$BK/run/console.log" || echo "(none)"
echo "=== LEAD 2 IMPOSSIBLE / CAPPED INDIRECT DISPATCHES (GPU) ==="
grep '\[disp-ind-gpu-log\]' "$BK/run/console.log" | head -n 30 || echo "(none)"
echo "=== LEAD 2 INVALID INDIRECT DISPATCHES (CPU) ==="
grep '\[disp-ind\] INVALID' "$BK/run/console.log" | head -n 20 || echo "(none)"
echo "=== GPU SAFETY STATS (LAST 3) ==="
grep '\[gpu-safety-stats\]' "$BK/run/console.log" | tail -n 3 || echo "(none)"
echo "DONE: $BK/run"
