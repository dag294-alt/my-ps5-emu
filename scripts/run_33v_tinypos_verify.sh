#!/usr/bin/env bash
set -euo pipefail

ROOT="/Users/DAG294/my-ps5-emu"
APP_BIN="$ROOT/build/games/Marvel's Wolverine.app/Contents/MacOS/GameRuntime"
BACKUP_ROOT="/Users/DAG294/my-ps5-emu-backups"

if pgrep -x GameRuntime >/dev/null 2>&1; then
  echo "ERROR: GameRuntime is already running; kill it first." >&2
  exit 1
fi

INST_SHA="$(shasum -a 256 "$APP_BIN" | awk '{print $1}')"
echo "Running zero-rebuild 33v tiny-pos discriminator (PS5_TINY_POS_TEST=1) on installed binary:"
echo "INSTALLED_BIN_SHA256=$INST_SHA"

RUN_TS="$(date +%Y%m%d-%H%M%S)"
BK="$BACKUP_ROOT/gemini-33v-tinypos-${RUN_TS}"
mkdir -p "$BK/run"
{
  echo "label=gemini-33v-tinypos"
  echo "timestamp=$(date)"
  echo "INSTALLED_BIN_SHA256=$INST_SHA"
  echo "LAUNCH_ENV=PS5_TINY_POS_TEST=1 PS5_CFG_PROBE=0 PS5_HEAVY_DRAW_SPLIT=1(default) PS5_TIME_SLOW_BATCH=1(default) PS5_DCB_WAIT_ACB=1 PS5_ACB_WAIT_DCB=1 PS5_MESH_POISON_SLOTS=0 PS5_BINDLESS_TEX=1 PS5_CLEAR_714C6C=1 PS5_PAD_AUTOPRESS=0x4000,85000,4000,400 PS5_VM_RESERVE_OVERWRITE=1 PS5_USER_LOGIN_EVENT=1 PS5_HLE_ERR_LOG=1 PS5_AUDIO_OUT=1 PS5_LEAD1_WRITEBACK=0 PS5_MUBUF_ATOMICS=1 PS5_MIMG_ATOMICS=0 PS5_INDIRECT_CAP=65536 PS5_SKIP_DRAW_PS=0x71d0ed1f00"
} > "$BK/run/provenance.txt"

echo "================================================================"
echo "=== 33v TINY-POS ARM (145s, PS5_TINY_POS_TEST=1: VS vs TILING) ==="
cat "$BK/run/provenance.txt"
echo "================================================================"

REP_START_EPOCH="$(date +%s)"
rm -f /tmp/wolv-gpu-watchdog.txt
bash /Users/DAG294/grokie-tools/run.sh "$BK/run" 145000 \
  PS5_TINY_POS_TEST=1 \
  PS5_CFG_PROBE=0 \
  PS5_DCB_WAIT_ACB=1 \
  PS5_ACB_WAIT_DCB=1 \
  PS5_MESH_POISON_SLOTS=0 \
  PS5_BINDLESS_TEX=1 \
  PS5_CLEAR_714C6C=1 \
  PS5_PAD_AUTOPRESS=0x4000,85000,4000,400 \
  PS5_VM_RESERVE_OVERWRITE=1 \
  PS5_USER_LOGIN_EVENT=1 \
  PS5_HLE_ERR_LOG=1 \
  PS5_AUDIO_OUT=1 \
  PS5_LEAD1_WRITEBACK=0 \
  PS5_MUBUF_ATOMICS=1 \
  PS5_MIMG_ATOMICS=0 \
  PS5_INDIRECT_CAP=65536 \
  PS5_SKIP_DRAW_PS=0x71d0ed1f00

while [ ! -f "$BK/run/end.txt" ]; do sleep 2; done
REP_ELAPSED=$(( $(date +%s) - REP_START_EPOCH ))
REP_PID="$(cat "$BK/run/pid" 2>/dev/null || echo 0)"
if [ -f /tmp/wolv-gpu-watchdog.txt ]; then
  cp /tmp/wolv-gpu-watchdog.txt "$BK/run/wolv-gpu-watchdog.txt"
fi

LOG="$BK/run/console.log"
echo "=== 33v TINY-POS SUMMARY ($BK/run) pid=${REP_PID} elapsed=${REP_ELAPSED}s ==="
grep '\[PROGRESS\]' "$LOG" | tail -n 2 || true
C1_CNT="$(grep -c '\[check1-frame\]' "$LOG" 2>/dev/null || true)"
C1_CNT="${C1_CNT:-0}"
if [ -f "$BK/run/wolv-gpu-watchdog.txt" ] || grep -qE '\[gpu-deadline\] ABORT|\[gpu-watchdog\] ABORT' "$LOG" 2>/dev/null; then
  echo "VERDICT: WATCHDOG_ABORT (check1_frames=${C1_CNT} elapsed=${REP_ELAPSED}s)"
elif [ "$C1_CNT" -eq 0 ]; then
  echo "VERDICT: NOT_REACHED (check1_frames=0 elapsed=${REP_ELAPSED}s)"
else
  echo "VERDICT: CLEAN_PASS (check1_frames=${C1_CNT})"
fi
echo "--- (1) TINY-POS CONFIRMATION ---"
grep '\[r202-tiny-pos\]' "$LOG" | head -n 8 || true
echo "--- (2) ps 0x71d01d3000 GPU TIME WITH TINY POSITIONS ---"
grep '\[r201-overdraw\]' "$LOG" | head -n 16 || true
echo "--- (3) CHECK1-FRAME PACING ---"
grep '\[check1-frame\]' "$LOG" | head -n 10 || true
echo "DONE 33v-tinypos: $BK/run"
