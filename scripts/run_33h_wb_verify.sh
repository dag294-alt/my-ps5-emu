#!/usr/bin/env bash
set -euo pipefail

ROOT="/Users/DAG294/my-ps5-emu"
BUILD_DIR="$ROOT/build/bbcpu-release"
BUILD_BIN="$BUILD_DIR/src/app/my_ps5_emu"
MANIFEST="$BUILD_DIR/build_manifest.txt"
APP_BIN="$ROOT/build/games/Marvel's Wolverine.app/Contents/MacOS/GameRuntime"
BACKUP_ROOT="/Users/DAG294/my-ps5-emu-backups"

if [ ! -f "$MANIFEST" ]; then
  echo "ERROR: missing build manifest $MANIFEST" >&2
  exit 1
fi
LABEL="$(awk -F= '$1=="label"{print $2}' "$MANIFEST")"
EXP_SHA="$(awk -F= '$1=="sha256"{print $2}' "$MANIFEST")"
ACT_SHA="$(shasum -a 256 "$BUILD_BIN" | awk '{print $1}')"
if [ "$LABEL" != "gemini-33h" ] || [ "$ACT_SHA" != "$EXP_SHA" ]; then
  echo "ERROR: build manifest mismatch (label=$LABEL act=$ACT_SHA exp=$EXP_SHA)" >&2
  exit 1
fi
INST_SHA="$(shasum -a 256 "$APP_BIN" | awk '{print $1}')"
echo "Verified 33h separate writeback arm: label=$LABEL"
echo "BUILD_BIN_SHA256=$ACT_SHA"
echo "INSTALLED_BIN_SHA256=$INST_SHA"

if pgrep -x GameRuntime >/dev/null 2>&1; then
  echo "ERROR: GameRuntime is already running; kill it first." >&2
  exit 1
fi

PASS_CNT=0
FREEZE_CNT=0

for REP in 1 2 3; do
  RUN_TS="$(date +%Y%m%d-%H%M%S)"
  BK="$BACKUP_ROOT/gemini-33h-wb-rep${REP}-${RUN_TS}"
  mkdir -p "$BK/run"
  {
    echo "label=gemini-33h"
    echo "tag=wb-rep${REP}"
    echo "timestamp=$(date)"
    echo "BUILD_BIN_SHA256=$ACT_SHA"
    echo "INSTALLED_BIN_SHA256=$INST_SHA"
    echo "LAUNCH_ENV=PS5_DCB_WAIT_ACB=0 PS5_ACB_WAIT_DCB=0 PS5_LEAD1_WRITEBACK=1 PS5_MESH_POISON_SLOTS=0 PS5_BINDLESS_ND_MAX_MB=512(default) PS5_CS_RT_RECREATE=1(default) PS5_TEX_FULL_HASH=1(default) PS5_BINDLESS_TEX=1 PS5_CLEAR_714C6C=1 PS5_PAD_AUTOPRESS=0x4000,85000,4000,400 PS5_VM_RESERVE_OVERWRITE=1 PS5_USER_LOGIN_EVENT=1 PS5_HLE_ERR_LOG=1 PS5_TEX3D_ENABLE=1(default) PS5_TEX_RESIDENT_MIPS=1(default) PS5_TEX_RETRY_NIL=1(default) PS5_AUDIO_OUT=1 PS5_MUBUF_ATOMICS=1 PS5_MIMG_ATOMICS=0 PS5_INDIRECT_CAP=65536 PS5_SKIP_DRAW_PS=0x71d0ed1f00"
  } > "$BK/run/provenance.txt"

  echo "================================================================"
  echo "=== 33h WRITEBACK ARM REP ${REP}/3 (130s, PS5_LEAD1_WRITEBACK=1, WAITS OFF) ==="
  cat "$BK/run/provenance.txt"
  echo "================================================================"

  REP_START_EPOCH="$(date +%s)"
  rm -f /tmp/wolv-32u-*.ppm /tmp/wolv-32v-hdr-*.ppm /tmp/wolv-32w-*.ppm
  bash /Users/DAG294/grokie-tools/run.sh "$BK/run" 130000 \
    PS5_DCB_WAIT_ACB=0 \
    PS5_ACB_WAIT_DCB=0 \
    PS5_LEAD1_WRITEBACK=1 \
    PS5_MESH_POISON_SLOTS=0 \
    PS5_BINDLESS_TEX=1 \
    PS5_CLEAR_714C6C=1 \
    PS5_PAD_AUTOPRESS=0x4000,85000,4000,400 \
    PS5_VM_RESERVE_OVERWRITE=1 \
    PS5_USER_LOGIN_EVENT=1 \
    PS5_HLE_ERR_LOG=1 \
    PS5_AUDIO_OUT=1 \
    PS5_MUBUF_ATOMICS=1 \
    PS5_MIMG_ATOMICS=0 \
    PS5_INDIRECT_CAP=65536 \
    PS5_SKIP_DRAW_PS=0x71d0ed1f00

  while [ ! -f "$BK/run/end.txt" ]; do sleep 2; done
  REP_ELAPSED=$(( $(date +%s) - REP_START_EPOCH ))
  REP_PID="$(cat "$BK/run/pid" 2>/dev/null || echo 0)"

  LOG="$BK/run/console.log"
  LOG_LINES=0
  if [ -f "$LOG" ]; then
    LOG_LINES="$(wc -l < "$LOG" | tr -d ' ')"
  fi
  echo "=== 33h WRITEBACK ARM REP ${REP}/3 SUMMARY ($BK/run) pid=${REP_PID} elapsed=${REP_ELAPSED}s log_lines=${LOG_LINES} ==="
  if [ ! -f "$LOG" ] || [ "$LOG_LINES" -lt 20 ] || [ "$REP_PID" -le 0 ] 2>/dev/null; then
    echo "VERDICT: NO_RUN (pid=${REP_PID} elapsed=${REP_ELAPSED}s log_lines=${LOG_LINES})"
    exit 2
  fi
  echo "--- PROGRESS ---"
  grep '\[PROGRESS\]' "$LOG" | tail -n 2 || true
  if ! grep -q '\[PROGRESS\]' "$LOG" 2>/dev/null; then
    echo "VERDICT: NO_RUN (no PROGRESS lines)"
    exit 2
  elif grep -q '\[typea-reproj-snap\].*prod_enc=[1-9]' "$LOG" 2>/dev/null; then
    FREEZE_CNT=$((FREEZE_CNT + 1))
    echo "VERDICT: TYPE_A_FREEZE"
  else
    PASS_CNT=$((PASS_CNT + 1))
    echo "VERDICT: CLEAN_PASS"
  fi
  echo "--- DEPTH & RT0 COVERAGE ---"
  grep '\[reproj-depth-cov\]' "$LOG" | head -n 4 || true
  echo "--- PRODUCER INPUT HOLE MAP ---"
  grep '\[reproj-in-map\]' "$LOG" | head -n 6 || true
  echo "--- (1) OPCODE 0x93 WAIT_REG_MEM64 LOG ---"
  grep '\[r123-op93\]' "$LOG" | head -n 28 || true
  echo "--- (2) MESH SLOTS & VERTEX BOUNDS ---"
  grep -E '\[r120-vtx-bounds\]|\[r124-mesh-slots\]' "$LOG" | head -n 20 || true
  echo "--- (3) w-NEAR-ZERO TRANSFORM BUFFERS ---"
  grep '\[r123-wzero-buf\]' "$LOG" | head -n 16 || true
  echo "--- TYPE A SNAP & CHECK1-FRAME (ms) ---"
  grep -E '\[typea-reproj-snap\]|\[check1-frame\]' "$LOG" | head -n 12 || true
  echo "DONE 33h-wb rep${REP}: $BK/run"
  sleep 2
done

echo "================================================================"
echo "=== 33h WRITEBACK ARM TALLY (PS5_LEAD1_WRITEBACK=1, WAITS OFF): PASS=$PASS_CNT FREEZE=$FREEZE_CNT ==="
echo "================================================================"
