#!/usr/bin/env bash
set -euo pipefail

ROOT="/Users/DAG294/my-ps5-emu"
BUILD_DIR="$ROOT/build/bbcpu-release"
BUILD_BIN="$BUILD_DIR/src/app/my_ps5_emu"
MANIFEST="$BUILD_DIR/build_manifest.txt"
APP_BIN="$ROOT/build/games/Marvel's Wolverine.app/Contents/MacOS/GameRuntime"
BACKUP_ROOT="/Users/DAG294/my-ps5-emu-backups"
TS="$(date +%Y%m%d-%H%M%S)"

if [ ! -f "$MANIFEST" ]; then
  echo "ERROR: missing build manifest $MANIFEST" >&2
  exit 1
fi
LABEL="$(awk -F= '$1=="label"{print $2}' "$MANIFEST")"
EXP_SHA="$(awk -F= '$1=="sha256"{print $2}' "$MANIFEST")"
ACT_SHA="$(shasum -a 256 "$BUILD_BIN" | awk '{print $1}')"
if [ "$LABEL" != "gemini-33p" ] || [ "$ACT_SHA" != "$EXP_SHA" ]; then
  echo "ERROR: build manifest mismatch (label=$LABEL act=$ACT_SHA exp=$EXP_SHA)" >&2
  exit 1
fi
echo "Verified build manifest: label=$LABEL sha256=$ACT_SHA"

ctest --test-dir "$BUILD_DIR" --output-on-failure

if pgrep -x GameRuntime >/dev/null 2>&1; then
  echo "ERROR: GameRuntime is already running; kill it first." >&2
  exit 1
fi

STAGE_DIR="$BACKUP_ROOT/gemini-33p-install-$TS"
mkdir -p "$STAGE_DIR"
cp "$BUILD_BIN" "$STAGE_DIR/GameRuntime.gemini-33p"
codesign --force --sign - "$STAGE_DIR/GameRuntime.gemini-33p"
codesign --verify --strict "$STAGE_DIR/GameRuntime.gemini-33p"
cp "$STAGE_DIR/GameRuntime.gemini-33p" "${APP_BIN}.tmp"
mv -f "${APP_BIN}.tmp" "$APP_BIN"
cmp -s "$STAGE_DIR/GameRuntime.gemini-33p" "$APP_BIN"
INST_SHA="$(shasum -a 256 "$APP_BIN" | awk '{print $1}')"
echo "Installed 33p -> $APP_BIN"
echo "BUILD_BIN_SHA256=$ACT_SHA"
echo "INSTALLED_BIN_SHA256=$INST_SHA"

PASS_CNT=0
NOT_REACHED_CNT=0
FREEZE_CNT=0
WATCHDOG_CNT=0

for REP in 1 2; do
  RUN_TS="$(date +%Y%m%d-%H%M%S)"
  BK="$BACKUP_ROOT/gemini-33p-rep${REP}-${RUN_TS}"
  mkdir -p "$BK/run"
  {
    echo "label=gemini-33p"
    echo "tag=rep${REP}"
    echo "cache_note=$([ "$REP" -eq 1 ] && echo 'warm-up (MSL changed)' || echo 'warm-scored')"
    echo "timestamp=$(date)"
    echo "BUILD_BIN_SHA256=$ACT_SHA"
    echo "INSTALLED_BIN_SHA256=$INST_SHA"
    echo "LAUNCH_ENV=PS5_RESIDENCY_SET=0(default) PS5_MSL_OPT_SIZE=0(default) PS5_MSL_SAFE_MATH=0(default) PS5_TIME_SLOW_BATCH=1(default) PS5_MAX_CONCURRENT_COMPILE=1(default) PS5_DCB_WAIT_ACB=1 PS5_ACB_WAIT_DCB=1 PS5_MESH_POISON_SLOTS=0 PS5_BINDLESS_TEX=1 PS5_CLEAR_714C6C=1 PS5_PAD_AUTOPRESS=0x4000,85000,4000,400 PS5_VM_RESERVE_OVERWRITE=1 PS5_USER_LOGIN_EVENT=1 PS5_HLE_ERR_LOG=1 PS5_AUDIO_OUT=1 PS5_LEAD1_WRITEBACK=0 PS5_MUBUF_ATOMICS=1 PS5_MIMG_ATOMICS=0 PS5_INDIRECT_CAP=65536 PS5_SKIP_DRAW_PS=0x71d0ed1f00"
  } > "$BK/run/provenance.txt"

  echo "================================================================"
  echo "=== 33p REP ${REP}/2 (145s, DIAGNOSTIC: RES=0 OPT=0 WATCHDOG+NAN_TG+UNW_HIST+SLOW_CMD) ==="
  cat "$BK/run/provenance.txt"
  echo "================================================================"

  REP_START_EPOCH="$(date +%s)"
  rm -f /tmp/wolv-gpu-watchdog.txt /tmp/wolv-32u-*.ppm /tmp/wolv-32v-hdr-*.ppm /tmp/wolv-32w-*.ppm
  bash /Users/DAG294/grokie-tools/run.sh "$BK/run" 145000 \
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
  LOG_LINES=0
  if [ -f "$LOG" ]; then
    LOG_LINES="$(wc -l < "$LOG" | tr -d ' ')"
  fi
  echo "=== 33p REP ${REP}/2 SUMMARY ($BK/run) pid=${REP_PID} elapsed=${REP_ELAPSED}s log_lines=${LOG_LINES} ==="
  if [ ! -f "$LOG" ] || [ "$LOG_LINES" -lt 20 ] || [ "$REP_PID" -le 0 ] 2>/dev/null; then
    echo "VERDICT: NO_RUN (pid=${REP_PID} elapsed=${REP_ELAPSED}s log_lines=${LOG_LINES})"
    exit 2
  fi
  echo "--- PROGRESS ---"
  grep '\[PROGRESS\]' "$LOG" | tail -n 2 || true
  if ! grep -q '\[PROGRESS\]' "$LOG" 2>/dev/null; then
    echo "VERDICT: NO_RUN (no PROGRESS lines)"
    exit 2
  else
    C1_CNT="$(grep -c '\[check1-frame\]' "$LOG" 2>/dev/null || true)"
    C1_CNT="${C1_CNT:-0}"
    if [ -f "$BK/run/wolv-gpu-watchdog.txt" ] || grep -qE '\[gpu-deadline\] ABORT|\[gpu-watchdog\] ABORT' "$LOG" 2>/dev/null; then
      WATCHDOG_CNT=$((WATCHDOG_CNT + 1))
      echo "VERDICT: WATCHDOG_ABORT (check1_frames=${C1_CNT} elapsed=${REP_ELAPSED}s)"
    elif grep -q '\[typea-reproj-snap\].*prod_enc=[1-9]' "$LOG" 2>/dev/null && [ "$C1_CNT" -lt 3 ]; then
      FREEZE_CNT=$((FREEZE_CNT + 1))
      echo "VERDICT: TYPE_A_FREEZE (check1_frames=${C1_CNT})"
    elif [ "$C1_CNT" -eq 0 ]; then
      NOT_REACHED_CNT=$((NOT_REACHED_CNT + 1))
      echo "VERDICT: NOT_REACHED (check1_frames=0 elapsed=${REP_ELAPSED}s)"
    else
      PASS_CNT=$((PASS_CNT + 1))
      echo "VERDICT: CLEAN_PASS (check1_frames=${C1_CNT})"
    fi
  fi
  echo "--- (1) LEGACY-MUL & LANE-OPS CENSUS ---"
  grep '\[r124-lane-ops\]' "$LOG" | grep -E '0x71d00cde00|0x71d0134500' | head -n 6 || true
  echo "--- (2) 0x71d00cde00 NaN BOUNDS & PATCH CLUSTERING ---"
  grep -E '\[r120-vtx-bounds\].*0x71d00cde00|\[r124-mesh-slots\].*0x71d00cde00' "$LOG" | head -n 12 || true
  echo "--- (3) d#34 UNWRITTEN-SLOT HISTOGRAM ---"
  grep -E '\[r124-mesh-slots\].*0x71d0134500|\[r160-unw-hist\]' "$LOG" | head -n 12 || true
  echo "--- (4) PER-COMMAND TIMING INSIDE 255ms BATCH ---"
  grep '\[r179-slow-cmd\]' "$LOG" | head -n 32 || true
  echo "--- (5) GPU WATCHDOG / DEADLINE / SLOW CB ---"
  grep -E '\[gpu-deadline\]|\[gpu-watchdog\]|\[gpu-cb-slow\]' "$LOG" | tail -n 12 || true
  echo "--- (6) UNHANDLED-OP GUARD & d#34 REPLAY ---"
  grep -E '\[r137-unhandled-op\]|\[r135-replay-d34\]' "$LOG" | head -n 12 || true
  echo "--- (7) CHECK1-FRAME & RESIDENCY ---"
  grep -E '\[metal-residency\]|\[msl-safe-math\]|\[check1-frame\]' "$LOG" | head -n 10 || true
  echo "DONE 33p rep${REP}: $BK/run"
  sleep 2
done

echo "================================================================"
echo "=== 33p 2-RUN TALLY: PASS=$PASS_CNT NOT_REACHED=$NOT_REACHED_CNT WATCHDOG=$WATCHDOG_CNT FREEZE=$FREEZE_CNT ==="
echo "================================================================"
