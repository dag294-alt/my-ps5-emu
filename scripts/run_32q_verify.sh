#!/usr/bin/env bash
set -euo pipefail

# Iteration 32q verification (2 x 180 s runs — Claude Round 93 items 3, 4, 5):
# - Item (5): PS5_PAD_AUTOPRESS=0x4000,75000,4000,400 (taps X to dismiss the first-run Screen Reader prompt)
#   with quarantine ON + defaults ON, dumping cur 4K UI RT at f950 to PNG + full composite stats f850/f950/f1200.
# - Item (3): Decodes opcode 0x93 (WAIT_REG_MEM64) poll addr, ref64, mask64, and live guest memory at encode.
# - Item (4): Whole-run HLE error census by (stub, rc) with first/last flip + ENOMEM reservation details.
# Usage: bash /Users/DAG294/my-ps5-emu/scripts/run_32q_verify.sh
MANIFEST="/Users/DAG294/my-ps5-emu/build/bbcpu-release/build_manifest.txt"
BUILD_BIN="/Users/DAG294/my-ps5-emu/build/bbcpu-release/src/app/my_ps5_emu"
APP_BIN="/Users/DAG294/my-ps5-emu/build/games/Marvel's Wolverine.app/Contents/MacOS/GameRuntime"

MANIFEST_LABEL=$(grep '^label=' "$MANIFEST" | head -1 | cut -d= -f2-)
MANIFEST_SHA=$(grep '^sha256=' "$MANIFEST" | head -1 | cut -d= -f2-)
ACTUAL_BUILD_SHA=$(shasum -a 256 "$BUILD_BIN" | awk '{print $1}')

if [ "$MANIFEST_LABEL" != "gemini-32q" ] || [ "$ACTUAL_BUILD_SHA" != "$MANIFEST_SHA" ]; then
  echo "ERROR: Manifest mismatch (expected gemini-32q, got $MANIFEST_LABEL)" >&2
  exit 3
fi
echo "Verified build manifest: label=$MANIFEST_LABEL sha256=$ACTUAL_BUILD_SHA"

ctest --test-dir /Users/DAG294/my-ps5-emu/build/bbcpu-release --output-on-failure

INSTALL_TS=$(date +%Y%m%d-%H%M%S)
INSTALL_BK="/Users/DAG294/my-ps5-emu-backups/gemini-32q-install-${INSTALL_TS}"
mkdir -p "$INSTALL_BK"
cp "$BUILD_BIN" "$INSTALL_BK/GameRuntime.gemini-32q"
codesign --force --sign - "$INSTALL_BK/GameRuntime.gemini-32q"
rm -f "$APP_BIN"
cp "$INSTALL_BK/GameRuntime.gemini-32q" "$APP_BIN"
cmp "$INSTALL_BK/GameRuntime.gemini-32q" "$APP_BIN"
INSTALLED_SHA=$(shasum -a 256 "$APP_BIN" | awk '{print $1}')
echo "Installed 32q -> $APP_BIN"
echo "BUILD_BIN_SHA256=$ACTUAL_BUILD_SHA"
echo "INSTALLED_BIN_SHA256=$INSTALLED_SHA"

run_rep() {
  local tag="$1"
  local TS
  TS=$(date +%Y%m%d-%H%M%S)
  local BK="/Users/DAG294/my-ps5-emu-backups/gemini-32q-${tag}-${TS}"
  mkdir -p "$BK/run"
  rm -f /tmp/wolv-prev-dialog-f822.ppm /tmp/wolv-prev-dialog-f830.ppm /tmp/wolv-cur-ui-f950.ppm
  local LAUNCH_ENV="PS5_PAD_AUTOPRESS=0x4000,75000,4000,400 PS5_PM4_COND_CENSUS=1 PS5_HLE_ERR_LOG=1 PS5_FLIP_DIAG=1 PS5_SYNC_COUNTERS=1 PS5_TEX3D_ENABLE=1(default) PS5_TEX_RESIDENT_MIPS=1(default) PS5_TEX_RETRY_NIL=1(default) PS5_AUDIO_OUT=1 PS5_LEAD1_WRITEBACK=0 PS5_MUBUF_ATOMICS=1 PS5_MIMG_ATOMICS=0 PS5_INDIRECT_CAP=65536 PS5_SKIP_DRAW_PS=0x71d0ed1f00"
  {
    echo "label=gemini-32q"
    echo "tag=$tag"
    echo "timestamp=$(date)"
    echo "BUILD_BIN_SHA256=$ACTUAL_BUILD_SHA"
    echo "INSTALLED_BIN_SHA256=$INSTALLED_SHA"
    echo "LAUNCH_ENV=$LAUNCH_ENV"
  } > "$BK/run/provenance.txt"

  echo "================================================================"
  echo "=== 32q RUN: ${tag} (180s, AUTOPRESS X + Round 93 items 3/4/5) ==="
  cat "$BK/run/provenance.txt"
  echo "================================================================"

  bash /Users/DAG294/grokie-tools/run.sh "$BK/run" 180000 \
    PS5_PAD_AUTOPRESS=0x4000,75000,4000,400 \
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
  if [ -f "/tmp/wolv-cur-ui-f950.ppm" ]; then
    sips -s format png "/tmp/wolv-cur-ui-f950.ppm" --out "$BK/run/cur-ui-f950.png" >/dev/null 2>&1 || true
    rm -f "/tmp/wolv-cur-ui-f950.ppm"
  fi

  echo "=== 32q SUMMARY [${tag}] ($BK/run) ==="
  echo "--- PROGRESS ---"
  grep '\[PROGRESS\]' "$BK/run/console.log" | tail -n 2
  echo "--- FLIP-FREEZE / WATCHDOG ---"
  grep -E '\[flip-freeze\]|\[gpu-watchdog\]' "$BK/run/console.log" | head -n 6 || echo "(no freeze/errors)"
  echo "--- (5) POST-AUTOPRESS COMPOSITE & UI DRAWS (f820..f1200) ---"
  grep -E '\[comp-f950-full\]|\[ui4k-after\]' "$BK/run/console.log" | tail -n 36 || echo "(none)"
  ls -lh "$BK/run"/cur-ui-f950.png "$BK/run"/prev-dialog-f*.png 2>/dev/null || echo "(no png)"
  echo "--- (3) OPCODE 0x93 WAIT_REG_MEM64 DECODED ---"
  grep '\[pm4-op93\]' "$BK/run/console.log" | head -n 20 || echo "(none)"
  echo "--- (4) WHOLE-RUN HLE ERROR CENSUS + ENOMEM ---"
  grep -E '\[hle-enomem\]|\[hle-err-census|\[hle-err-row' "$BK/run/console.log" | head -n 64 || echo "(none)"
  echo "DONE 32q [${tag}]: $BK/run"
  sleep 2
}

run_rep "rep1"
run_rep "rep2"
