#!/usr/bin/env bash
set -euo pipefail

# Iteration 32k verification (Claude Round 81 — 2 x 100 s runs, PS5_PS_DEBUG_4K_UI=1):
# Keys pixel (1920,1080) [ps-debug] capture directly on the 4K UI RT op tracker
# (3840x2160 RGBA8Unorm != 0x714c6c0000, blend == 0x65010501, vcnt > 6; up to 4 caps per cb0),
# independent of flip number or shader code words, with [ps-debug-armed] + CB completion trace.
# Usage: bash /Users/DAG294/my-ps5-emu/scripts/run_32k_verify.sh
MANIFEST="/Users/DAG294/my-ps5-emu/build/bbcpu-release/build_manifest.txt"
BUILD_BIN="/Users/DAG294/my-ps5-emu/build/bbcpu-release/src/app/my_ps5_emu"
APP_BIN="/Users/DAG294/my-ps5-emu/build/games/Marvel's Wolverine.app/Contents/MacOS/GameRuntime"

MANIFEST_LABEL=$(grep '^label=' "$MANIFEST" | head -1 | cut -d= -f2-)
MANIFEST_SHA=$(grep '^sha256=' "$MANIFEST" | head -1 | cut -d= -f2-)
ACTUAL_BUILD_SHA=$(shasum -a 256 "$BUILD_BIN" | awk '{print $1}')

if [ "$MANIFEST_LABEL" != "gemini-32k" ] || [ "$ACTUAL_BUILD_SHA" != "$MANIFEST_SHA" ]; then
  echo "ERROR: Manifest mismatch (expected gemini-32k, got $MANIFEST_LABEL)" >&2
  exit 3
fi
echo "Verified build manifest: label=$MANIFEST_LABEL sha256=$ACTUAL_BUILD_SHA"

ctest --test-dir /Users/DAG294/my-ps5-emu/build/bbcpu-release --output-on-failure

INSTALL_TS=$(date +%Y%m%d-%H%M%S)
INSTALL_BK="/Users/DAG294/my-ps5-emu-backups/gemini-32k-install-${INSTALL_TS}"
mkdir -p "$INSTALL_BK"
cp "$BUILD_BIN" "$INSTALL_BK/GameRuntime.gemini-32k"
codesign --force --sign - "$INSTALL_BK/GameRuntime.gemini-32k"
rm -f "$APP_BIN"
cp "$INSTALL_BK/GameRuntime.gemini-32k" "$APP_BIN"
cmp "$INSTALL_BK/GameRuntime.gemini-32k" "$APP_BIN"
INSTALLED_SHA=$(shasum -a 256 "$APP_BIN" | awk '{print $1}')
echo "Installed 32k -> $APP_BIN"
echo "BUILD_BIN_SHA256=$ACTUAL_BUILD_SHA"
echo "INSTALLED_BIN_SHA256=$INSTALLED_SHA"

run_rep() {
  local tag="$1"
  local TS
  TS=$(date +%Y%m%d-%H%M%S)
  local BK="/Users/DAG294/my-ps5-emu-backups/gemini-32k-${tag}-${TS}"
  mkdir -p "$BK/run"
  local LAUNCH_ENV="PS5_PS_DEBUG_4K_UI=1 PS5_TEX3D_ENABLE=1(default) PS5_TEX_RESIDENT_MIPS=1(default) PS5_TEX_RETRY_NIL=1(default) PS5_AUDIO_OUT=1 PS5_LEAD1_WRITEBACK=0 PS5_MUBUF_ATOMICS=1 PS5_MIMG_ATOMICS=0 PS5_INDIRECT_CAP=65536 PS5_SKIP_DRAW_PS=0x71d0ed1f00"
  {
    echo "label=gemini-32k"
    echo "tag=$tag"
    echo "timestamp=$(date)"
    echo "BUILD_BIN_SHA256=$ACTUAL_BUILD_SHA"
    echo "INSTALLED_BIN_SHA256=$INSTALLED_SHA"
    echo "LAUNCH_ENV=$LAUNCH_ENV"
  } > "$BK/run/provenance.txt"

  echo "================================================================"
  echo "=== 32k RUN: ${tag} (100s, PS5_PS_DEBUG_4K_UI=1) ==="
  cat "$BK/run/provenance.txt"
  echo "================================================================"

  bash /Users/DAG294/grokie-tools/run.sh "$BK/run" 100000 \
    PS5_PS_DEBUG_4K_UI=1 \
    PS5_AUDIO_OUT=1 \
    PS5_LEAD1_WRITEBACK=0 \
    PS5_MUBUF_ATOMICS=1 \
    PS5_MIMG_ATOMICS=0 \
    PS5_INDIRECT_CAP=65536 \
    PS5_SKIP_DRAW_PS=0x71d0ed1f00

  while [ ! -f "$BK/run/end.txt" ]; do sleep 2; done

  echo "=== 32k SUMMARY [${tag}] ($BK/run) ==="
  echo "--- PROGRESS ---"
  grep '\[PROGRESS\]' "$BK/run/console.log" | tail -n 2
  echo "--- FLIP-FREEZE ---"
  grep -E '\[flip-freeze\]|\[gpu-watchdog\]' "$BK/run/console.log" | head -n 6 || echo "(no freeze/errors)"
  echo "--- PS-DEBUG ARMED + PIXEL (1920,1080) TRACE ---"
  grep -E '\[ps-debug-pso\]|\[ps-debug-armed\]|\[ps-debug\]' "$BK/run/console.log" | head -n 120 || echo "(none)"
  echo "--- UI4K DRAWS + AFTER ---"
  grep -E '\[ui4k-draw\]|\[ui4k-after\]' "$BK/run/console.log" | head -n 24 || echo "(none)"
  echo "DONE 32k [${tag}]: $BK/run"
  sleep 2
}

run_rep "rep1"
run_rep "rep2"
