#!/usr/bin/env bash
set -euo pipefail

# Iteration 32o verification (3 x 160 s runs — Claude Round 90 items 1-5):
# (1) CS404200 tex1 T# & user_data on changes ([ui-rt-404200-ud]) to locate the prev->cur swap point.
# (2) Screen-space bounding boxes ([ui4k-bbox]) of 4K UI draws op=4..32 (incl. f821 prev batch).
# (3) Any pixel shader sampling cur or prev 4K UI RT ([ui-rt-ps-reader]) + CS readers ([ui-rt-reader]).
# (4) Type B flip gate: last flip calls ([flip-call]), flip-status queries ([flip-status]), and
#     equeue push/wait/timeout events ([flip-eq-push], [flip-eq-wait]) around f820..f826.
# (5) Completion-label census f811..f830 ([lbl-census], [lbl-miss]) at f815, f820, f824.
# Usage: bash /Users/DAG294/my-ps5-emu/scripts/run_32o_verify.sh
MANIFEST="/Users/DAG294/my-ps5-emu/build/bbcpu-release/build_manifest.txt"
BUILD_BIN="/Users/DAG294/my-ps5-emu/build/bbcpu-release/src/app/my_ps5_emu"
APP_BIN="/Users/DAG294/my-ps5-emu/build/games/Marvel's Wolverine.app/Contents/MacOS/GameRuntime"

MANIFEST_LABEL=$(grep '^label=' "$MANIFEST" | head -1 | cut -d= -f2-)
MANIFEST_SHA=$(grep '^sha256=' "$MANIFEST" | head -1 | cut -d= -f2-)
ACTUAL_BUILD_SHA=$(shasum -a 256 "$BUILD_BIN" | awk '{print $1}')

if [ "$MANIFEST_LABEL" != "gemini-32o" ] || [ "$ACTUAL_BUILD_SHA" != "$MANIFEST_SHA" ]; then
  echo "ERROR: Manifest mismatch (expected gemini-32o, got $MANIFEST_LABEL)" >&2
  exit 3
fi
echo "Verified build manifest: label=$MANIFEST_LABEL sha256=$ACTUAL_BUILD_SHA"

ctest --test-dir /Users/DAG294/my-ps5-emu/build/bbcpu-release --output-on-failure

INSTALL_TS=$(date +%Y%m%d-%H%M%S)
INSTALL_BK="/Users/DAG294/my-ps5-emu-backups/gemini-32o-install-${INSTALL_TS}"
mkdir -p "$INSTALL_BK"
cp "$BUILD_BIN" "$INSTALL_BK/GameRuntime.gemini-32o"
codesign --force --sign - "$INSTALL_BK/GameRuntime.gemini-32o"
rm -f "$APP_BIN"
cp "$INSTALL_BK/GameRuntime.gemini-32o" "$APP_BIN"
cmp "$INSTALL_BK/GameRuntime.gemini-32o" "$APP_BIN"
INSTALLED_SHA=$(shasum -a 256 "$APP_BIN" | awk '{print $1}')
echo "Installed 32o -> $APP_BIN"
echo "BUILD_BIN_SHA256=$ACTUAL_BUILD_SHA"
echo "INSTALLED_BIN_SHA256=$INSTALLED_SHA"

run_rep() {
  local tag="$1"
  local TS
  TS=$(date +%Y%m%d-%H%M%S)
  local BK="/Users/DAG294/my-ps5-emu-backups/gemini-32o-${tag}-${TS}"
  mkdir -p "$BK/run"
  local LAUNCH_ENV="PS5_FLIP_DIAG=1 PS5_LABEL_CENSUS=1 PS5_SYNC_COUNTERS=1 PS5_TEX3D_ENABLE=1(default) PS5_TEX_RESIDENT_MIPS=1(default) PS5_TEX_RETRY_NIL=1(default) PS5_AUDIO_OUT=1 PS5_LEAD1_WRITEBACK=0 PS5_MUBUF_ATOMICS=1 PS5_MIMG_ATOMICS=0 PS5_INDIRECT_CAP=65536 PS5_SKIP_DRAW_PS=0x71d0ed1f00"
  {
    echo "label=gemini-32o"
    echo "tag=$tag"
    echo "timestamp=$(date)"
    echo "BUILD_BIN_SHA256=$ACTUAL_BUILD_SHA"
    echo "INSTALLED_BIN_SHA256=$INSTALLED_SHA"
    echo "LAUNCH_ENV=$LAUNCH_ENV"
  } > "$BK/run/provenance.txt"

  echo "================================================================"
  echo "=== 32o RUN: ${tag} (160s, Round 90 items 1-5) ==="
  cat "$BK/run/provenance.txt"
  echo "================================================================"

  bash /Users/DAG294/grokie-tools/run.sh "$BK/run" 160000 \
    PS5_FLIP_DIAG=1 \
    PS5_LABEL_CENSUS=1 \
    PS5_SYNC_COUNTERS=1 \
    PS5_AUDIO_OUT=1 \
    PS5_LEAD1_WRITEBACK=0 \
    PS5_MUBUF_ATOMICS=1 \
    PS5_MIMG_ATOMICS=0 \
    PS5_INDIRECT_CAP=65536 \
    PS5_SKIP_DRAW_PS=0x71d0ed1f00

  while [ ! -f "$BK/run/end.txt" ]; do sleep 2; done

  echo "=== 32o SUMMARY [${tag}] ($BK/run) ==="
  echo "--- PROGRESS ---"
  grep '\[PROGRESS\]' "$BK/run/console.log" | tail -n 2
  echo "--- FLIP-FREEZE / WATCHDOG ---"
  grep -E '\[flip-freeze\]|\[gpu-watchdog\]' "$BK/run/console.log" | head -n 6 || echo "(no freeze/errors)"
  echo "--- (1) CS404200 TEX1 & USER_DATA SWAP POINT ---"
  grep -E '\[ui-rt\]|\[ui-rt-404200-ud\]|\[ui-rt-404200\]' "$BK/run/console.log" | head -n 48 || echo "(none)"
  echo "--- (2) 4K UI SCREEN-SPACE BOUNDING BOXES (op=4..32) ---"
  grep '\[ui4k-bbox\]' "$BK/run/console.log" | head -n 36 || echo "(none)"
  echo "--- (3) PIXEL / COMPUTE SHADER READERS OF CUR/PREV ---"
  grep -E '\[ui-rt-ps-reader\]|\[ui-rt-reader\]' "$BK/run/console.log" | head -n 32 || echo "(none)"
  echo "--- (4) TYPE B FLIP CALLS, STATUS & EQUEUE EVENTS ---"
  grep -E '\[flip-call\]|\[flip-eq-push\]|\[flip-status\]|\[flip-eq-wait\]' "$BK/run/console.log" | head -n 80 || echo "(none)"
  echo "--- (5) COMPLETION-LABEL CENSUS (f811..f830) ---"
  grep -E '\[lbl-census|\[lbl-miss' "$BK/run/console.log" | head -n 48 || echo "(none)"
  echo "DONE 32o [${tag}]: $BK/run"
  sleep 2
}

run_rep "rep1"
run_rep "rep2"
run_rep "rep3"
