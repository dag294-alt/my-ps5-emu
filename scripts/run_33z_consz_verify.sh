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
if [ "$INST_SHA" != "0599909f7b32b5d1df372a6e9e3bcbe092107cd27863c6d99982c8823d5ffb6a" ]; then
  echo "ERROR: installed binary sha256=$INST_SHA does not match expected 33z binary" >&2
  exit 1
fi
echo "Running zero-rebuild 33z Step 2 (PS5_CONSERVATIVE_Z=1, [[depth(less/greater)]]) on installed binary:"
echo "INSTALLED_BIN_SHA256=$INST_SHA"

PASS_CNT=0
WD_CNT=0
NR_CNT=0

for REP in 1 2; do
  RUN_TS="$(date +%Y%m%d-%H%M%S)"
  BK="$BACKUP_ROOT/gemini-33z-consz-rep${REP}-${RUN_TS}"
  mkdir -p "$BK/run"
  {
    echo "label=gemini-33z-consz"
    echo "tag=rep${REP}"
    echo "timestamp=$(date)"
    echo "INSTALLED_BIN_SHA256=$INST_SHA"
    echo "LAUNCH_ENV=PS5_CONSERVATIVE_Z=1 PS5_DEPTH_CHECK=0 PS5_PS_INPUT_VGPRS=1(default) PS5_NGG_ALL_NONIDX=1(default) PS5_CFG_PROBE=0(default) PS5_HEAVY_DRAW_SPLIT=1(default) PS5_TIME_SLOW_BATCH=1(default) PS5_DCB_WAIT_ACB=1 PS5_ACB_WAIT_DCB=1 PS5_MESH_POISON_SLOTS=0 PS5_BINDLESS_TEX=1 PS5_CLEAR_714C6C=1 PS5_PAD_AUTOPRESS=0x4000,85000,4000,400 PS5_VM_RESERVE_OVERWRITE=1 PS5_USER_LOGIN_EVENT=1 PS5_HLE_ERR_LOG=1 PS5_AUDIO_OUT=1 PS5_LEAD1_WRITEBACK=0 PS5_MUBUF_ATOMICS=1 PS5_MIMG_ATOMICS=0 PS5_INDIRECT_CAP=65536 PS5_SKIP_DRAW_PS=0x71d0ed1f00"
  } > "$BK/run/provenance.txt"

  echo "================================================================"
  echo "=== 33z STEP 2 REP ${REP}/2 (165s, PS5_CONSERVATIVE_Z=1) ==="
  cat "$BK/run/provenance.txt"
  echo "================================================================"

  REP_START_EPOCH="$(date +%s)"
  rm -f /tmp/wolv-gpu-watchdog.txt
  bash /Users/DAG294/grokie-tools/run.sh "$BK/run" 165000 \
    PS5_CONSERVATIVE_Z=1 \
    PS5_DEPTH_CHECK=0 \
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
  echo "=== 33z-consz REP ${REP}/2 SUMMARY ($BK/run) pid=${REP_PID} elapsed=${REP_ELAPSED}s ==="
  grep '\[PROGRESS\]' "$LOG" | tail -n 2 || true
  C1_CNT="$(grep -c '\[check1-frame\]' "$LOG" 2>/dev/null || true)"
  C1_CNT="${C1_CNT:-0}"
  if [ -f "$BK/run/wolv-gpu-watchdog.txt" ] || grep -qE '\[gpu-deadline\] ABORT|\[gpu-watchdog\] ABORT' "$LOG" 2>/dev/null; then
    echo "VERDICT: WATCHDOG_ABORT (check1_frames=${C1_CNT} elapsed=${REP_ELAPSED}s)"
    WD_CNT=$((WD_CNT + 1))
  elif [ "$C1_CNT" -eq 0 ]; then
    echo "VERDICT: NOT_REACHED (check1_frames=0 elapsed=${REP_ELAPSED}s)"
    NR_CNT=$((NR_CNT + 1))
  else
    echo "VERDICT: CLEAN_PASS (check1_frames=${C1_CNT})"
    PASS_CNT=$((PASS_CNT + 1))
  fi
  echo "--- (1) CONSERVATIVE Z ACTIVE + OVERDRAW & TIMINGS ---"
  grep '\[r208-consz\]' "$LOG" | head -n 2 || true
  grep '\[r201-overdraw\]' "$LOG" | head -n 20 || true
  echo "--- (2) PER-FLIP FRAME TIME vs CHECK1 ---"
  grep -E '\[r208-frame-time\]|\[check1-frame\]' "$LOG" | head -n 24 || true
  echo "--- (3) GPU WATCHDOG / SLOW CB ---"
  grep -E '\[gpu-deadline\]|\[gpu-watchdog\]|\[gpu-cb-slow\]' "$LOG" | tail -n 10 || true
  echo "DONE 33z-consz rep${REP}: $BK/run"
done

echo "================================================================"
echo "=== 33z STEP 2 TALLY (PS5_CONSERVATIVE_Z=1): PASS=${PASS_CNT} NOT_REACHED=${NR_CNT} WATCHDOG=${WD_CNT} ==="
echo "================================================================"
