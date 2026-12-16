#!/usr/bin/env bash
set -euo pipefail

# Iteration 32p verification (3 x 160 s runs — Claude Round 92 items 1-5):
# (1) PM4 conditional/predication/op93 census f811..f830 ([pm4-cond-census], [pm4-pred], [pm4-op93]).
# (2) All cs:0x71d0404200 PM4 dispatch packets per frame ([cs404200-pm4], incl. zero-size/predicated).
# (3) Async local dump of prev dialog 4K UI RT at f822 & f830 (converted to PNG in $BK/run/).
# (4) HLE calls returning errors in f790..f825 ([hle-err]).
# (5) Flip diagnostics kept ON ([flip-call], [flip-status], [flip-eq-wait]) for next Type B.
# Usage: bash /Users/DAG294/my-ps5-emu/scripts/run_32p_verify.sh
MANIFEST="/Users/DAG294/my-ps5-emu/build/bbcpu-release/build_manifest.txt"
BUILD_BIN="/Users/DAG294/my-ps5-emu/build/bbcpu-release/src/app/my_ps5_emu"
APP_BIN="/Users/DAG294/my-ps5-emu/build/games/Marvel's Wolverine.app/Contents/MacOS/GameRuntime"

MANIFEST_LABEL=$(grep '^label=' "$MANIFEST" | head -1 | cut -d= -f2-)
MANIFEST_SHA=$(grep '^sha256=' "$MANIFEST" | head -1 | cut -d= -f2-)
ACTUAL_BUILD_SHA=$(shasum -a 256 "$BUILD_BIN" | awk '{print $1}')

if [ "$MANIFEST_LABEL" != "gemini-32p" ] || [ "$ACTUAL_BUILD_SHA" != "$MANIFEST_SHA" ]; then
  echo "ERROR: Manifest mismatch (expected gemini-32p, got $MANIFEST_LABEL)" >&2
  exit 3
fi
echo "Verified build manifest: label=$MANIFEST_LABEL sha256=$ACTUAL_BUILD_SHA"

ctest --test-dir /Users/DAG294/my-ps5-emu/build/bbcpu-release --output-on-failure

INSTALL_TS=$(date +%Y%m%d-%H%M%S)
INSTALL_BK="/Users/DAG294/my-ps5-emu-backups/gemini-32p-install-${INSTALL_TS}"
mkdir -p "$INSTALL_BK"
cp "$BUILD_BIN" "$INSTALL_BK/GameRuntime.gemini-32p"
codesign --force --sign - "$INSTALL_BK/GameRuntime.gemini-32p"
rm -f "$APP_BIN"
cp "$INSTALL_BK/GameRuntime.gemini-32p" "$APP_BIN"
cmp "$INSTALL_BK/GameRuntime.gemini-32p" "$APP_BIN"
INSTALLED_SHA=$(shasum -a 256 "$APP_BIN" | awk '{print $1}')
echo "Installed 32p -> $APP_BIN"
echo "BUILD_BIN_SHA256=$ACTUAL_BUILD_SHA"
echo "INSTALLED_BIN_SHA256=$INSTALLED_SHA"

run_rep() {
  local tag="$1"
  local TS
  TS=$(date +%Y%m%d-%H%M%S)
  local BK="/Users/DAG294/my-ps5-emu-backups/gemini-32p-${tag}-${TS}"
  mkdir -p "$BK/run"
  rm -f /tmp/wolv-prev-dialog-f822.ppm /tmp/wolv-prev-dialog-f830.ppm
  local LAUNCH_ENV="PS5_PM4_COND_CENSUS=1 PS5_HLE_ERR_LOG=1 PS5_FLIP_DIAG=1 PS5_SYNC_COUNTERS=1 PS5_TEX3D_ENABLE=1(default) PS5_TEX_RESIDENT_MIPS=1(default) PS5_TEX_RETRY_NIL=1(default) PS5_AUDIO_OUT=1 PS5_LEAD1_WRITEBACK=0 PS5_MUBUF_ATOMICS=1 PS5_MIMG_ATOMICS=0 PS5_INDIRECT_CAP=65536 PS5_SKIP_DRAW_PS=0x71d0ed1f00"
  {
    echo "label=gemini-32p"
    echo "tag=$tag"
    echo "timestamp=$(date)"
    echo "BUILD_BIN_SHA256=$ACTUAL_BUILD_SHA"
    echo "INSTALLED_BIN_SHA256=$INSTALLED_SHA"
    echo "LAUNCH_ENV=$LAUNCH_ENV"
  } > "$BK/run/provenance.txt"

  echo "================================================================"
  echo "=== 32p RUN: ${tag} (160s, Round 92 items 1-5) ==="
  cat "$BK/run/provenance.txt"
  echo "================================================================"

  bash /Users/DAG294/grokie-tools/run.sh "$BK/run" 160000 \
    PS5_PM4_COND_CENSUS=1 \
    PS5_HLE_ERR_LOG=1 \
    PS5_FLIP_DIAG=1 \
    PS5_SYNC_COUNTERS=1 \
    PS5_AUDIO_OUT=1 \
    PS5_LEAD1_WRITEBACK=0 \
    PS5_MUBUF_ATOMICS=1 \
    PS5_MIMG_ATOMICS=0 \
    PS5_INDIRECT_CAP=65536 \
    PS5_SKIP_DRAW_PS=0x71d0ed1f00

  while [ ! -f "$BK/run/end.txt" ]; do sleep 2; done
  for f in 822 830; do
    if [ -f "/tmp/wolv-prev-dialog-f${f}.ppm" ]; then
      sips -s format png "/tmp/wolv-prev-dialog-f${f}.ppm" --out "$BK/run/prev-dialog-f${f}.png" >/dev/null 2>&1 || true
      rm -f "/tmp/wolv-prev-dialog-f${f}.ppm"
    fi
  done

  echo "=== 32p SUMMARY [${tag}] ($BK/run) ==="
  echo "--- PROGRESS ---"
  grep '\[PROGRESS\]' "$BK/run/console.log" | tail -n 2
  echo "--- FLIP-FREEZE / WATCHDOG ---"
  grep -E '\[flip-freeze\]|\[gpu-watchdog\]' "$BK/run/console.log" | head -n 6 || echo "(no freeze/errors)"
  echo "--- (1) PM4 CONDITIONAL / PREDICATION / OP93 CENSUS (f811..f830) ---"
  grep -E '\[pm4-cond-census|\[pm4-pred\]|\[pm4-op93\]' "$BK/run/console.log" | head -n 40 || echo "(none)"
  echo "--- (2) ALL CS404200 PM4 DISPATCH PACKETS (f811..f835) ---"
  grep '\[cs404200-pm4\]' "$BK/run/console.log" | head -n 48 || echo "(none)"
  echo "--- (3) PREV DIALOG IMAGE DUMPS ---"
  grep '\[ui-prev-dump\]' "$BK/run/console.log" || echo "(none)"
  ls -lh "$BK/run"/prev-dialog-f*.png 2>/dev/null || echo "(no png)"
  echo "--- (4) HLE CALLS RETURNING ERRORS (f790..f825) ---"
  grep '\[hle-err\]' "$BK/run/console.log" | head -n 64 || echo "(none)"
  echo "--- (5) FLIP CALLS, STATUS & EQUEUE (Type B guard) ---"
  grep -E '\[flip-call\]|\[flip-status\]|\[flip-eq-wait\]' "$BK/run/console.log" | tail -n 32 || echo "(none)"
  echo "DONE 32p [${tag}]: $BK/run"
  sleep 2
}

run_rep "rep1"
run_rep "rep2"
run_rep "rep3"
