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
if [ "$LABEL" != "gemini-33n" ] || [ "$ACT_SHA" != "$EXP_SHA" ]; then
  echo "ERROR: build manifest mismatch (label=$LABEL act=$ACT_SHA exp=$EXP_SHA)" >&2
  exit 1
fi
INST_SHA="$(shasum -a 256 "$APP_BIN" | awk '{print $1}')"
if [ "$INST_SHA" != "a7b57901685aaf8e7fe56b106d164ecd92660e6498808d873e26e6eea0788524" ]; then
  echo "WARNING: installed binary sha256=$INST_SHA differs from 33n install (a7b57901...)"
fi
echo "Verified 33n waits-off arm: label=$LABEL BUILD=$ACT_SHA INSTALLED=$INST_SHA"

if pgrep -x GameRuntime >/dev/null 2>&1; then
  echo "ERROR: GameRuntime is already running; kill it first." >&2
  exit 1
fi

PASS_CNT=0
FREEZE_CNT=0

for REP in 1 2 3; do
  RUN_TS="$(date +%Y%m%d-%H%M%S)"
  BK="$BACKUP_ROOT/gemini-33n-waitsoff-rep${REP}-${RUN_TS}"
  mkdir -p "$BK/run"
  {
    echo "label=gemini-33n-waitsoff"
    echo "tag=rep${REP}"
    echo "timestamp=$(date)"
    echo "BUILD_BIN_SHA256=$ACT_SHA"
    echo "INSTALLED_BIN_SHA256=$INST_SHA"
    echo "LAUNCH_ENV=PS5_VS_BIND_LINEAR=1(default) PS5_DCB_WAIT_ACB=0 PS5_ACB_WAIT_DCB=0 PS5_MESH_POISON_SLOTS=0 PS5_BINDLESS_ND_MAX_MB=512(default) PS5_CS_RT_RECREATE=1(default) PS5_TEX_FULL_HASH=1(default) PS5_BINDLESS_TEX=1 PS5_CLEAR_714C6C=1 PS5_PAD_AUTOPRESS=0x4000,85000,4000,400 PS5_VM_RESERVE_OVERWRITE=1 PS5_USER_LOGIN_EVENT=1 PS5_HLE_ERR_LOG=1 PS5_TEX3D_ENABLE=1(default) PS5_TEX_RESIDENT_MIPS=1(default) PS5_TEX_RETRY_NIL=1(default) PS5_AUDIO_OUT=1 PS5_LEAD1_WRITEBACK=0 PS5_MUBUF_ATOMICS=1 PS5_MIMG_ATOMICS=0 PS5_INDIRECT_CAP=65536 PS5_SKIP_DRAW_PS=0x71d0ed1f00"
  } > "$BK/run/provenance.txt"

  echo "================================================================"
  echo "=== 33n WAITS-OFF REP ${REP}/3 (145s, DCB_WAIT_ACB=0 ACB_WAIT_DCB=0) ==="
  cat "$BK/run/provenance.txt"
  echo "================================================================"

  REP_START_EPOCH="$(date +%s)"
  bash /Users/DAG294/grokie-tools/run.sh "$BK/run" 145000 \
    PS5_DCB_WAIT_ACB=0 \
    PS5_ACB_WAIT_DCB=0 \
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
  LOG="$BK/run/console.log"
  LOG_LINES=0
  [ -f "$LOG" ] && LOG_LINES="$(wc -l < "$LOG" | tr -d ' ')"

  echo "=== 33n WAITS-OFF REP ${REP}/3 SUMMARY ($BK/run) pid=${REP_PID} elapsed=${REP_ELAPSED}s log_lines=${LOG_LINES} ==="
  if [ ! -f "$LOG" ] || [ "$LOG_LINES" -lt 20 ] || [ "$REP_PID" -le 0 ] 2>/dev/null; then
    echo "VERDICT: NO_RUN"
    exit 2
  fi
  echo "--- PROGRESS ---"
  grep '\[PROGRESS\]' "$LOG" | tail -n 2 || true
  C1_CNT="$(grep -c '\[check1-frame\]' "$LOG" 2>/dev/null || echo 0)"
  if grep -q '\[typea-reproj-snap\].*prod_enc=[1-9]' "$LOG" 2>/dev/null && [ "$C1_CNT" -lt 3 ]; then
    FREEZE_CNT=$((FREEZE_CNT + 1))
    echo "VERDICT: TYPE_A_FREEZE (check1_frames=${C1_CNT})"
  else
    PASS_CNT=$((PASS_CNT + 1))
    echo "VERDICT: CLEAN_PASS (check1_frames=${C1_CNT})"
  fi
  echo "--- 0x71d00cde00 ---"
  grep -E '\[r120-vtx-bounds\].*0x71d00cde00|\[r124-mesh-slots\].*0x71d00cde00' "$LOG" | head -n 8 || true
  echo "--- DEPTH & HOLE MAP ---"
  grep '\[reproj-depth-cov\]' "$LOG" | head -n 2 || true
  grep '\[reproj-in-map\]' "$LOG" | head -n 4 || true
  echo "--- CHECK1-FRAME (ms) ---"
  grep -E '\[typea-reproj-snap\]|\[check1-frame\]' "$LOG" | head -n 10 || true
  sleep 2
done

echo "================================================================"
echo "=== 33n WAITS-OFF 3-RUN TALLY: PASS=$PASS_CNT FREEZE=$FREEZE_CNT ==="
echo "================================================================"
