#!/usr/bin/env bash
set -euo pipefail

# Iteration 32m verification (3 x 160 s runs, defaults ON — Claude Round 83 items 2 & 3 + Round 84 items 2 & 3):
# - Logs [ui-rt-404200] per-flip CS404200 bindings across f805..f830 + [ui-rt-f850] + /tmp/wolv-cs-404200.metal.
# - Logs [ui4k-vbuf] (V# format/DST_SEL + raw bytes) and [ui4k-psb1] (first 8 float4 records) for op=5 & op=6.
# - Captures [comp-f950-full] at f812, f850, f950, and f1200 for ui_rt_dyn, ui_rt_prev, tex7, and img0.
# - Logs [ui4k-late] for any draw/clear into either 4K UI RT after f850.
# Usage: bash /Users/DAG294/my-ps5-emu/scripts/run_32m_verify.sh
MANIFEST="/Users/DAG294/my-ps5-emu/build/bbcpu-release/build_manifest.txt"
BUILD_BIN="/Users/DAG294/my-ps5-emu/build/bbcpu-release/src/app/my_ps5_emu"
APP_BIN="/Users/DAG294/my-ps5-emu/build/games/Marvel's Wolverine.app/Contents/MacOS/GameRuntime"

MANIFEST_LABEL=$(grep '^label=' "$MANIFEST" | head -1 | cut -d= -f2-)
MANIFEST_SHA=$(grep '^sha256=' "$MANIFEST" | head -1 | cut -d= -f2-)
ACTUAL_BUILD_SHA=$(shasum -a 256 "$BUILD_BIN" | awk '{print $1}')

if [ "$MANIFEST_LABEL" != "gemini-32m" ] || [ "$ACTUAL_BUILD_SHA" != "$MANIFEST_SHA" ]; then
  echo "ERROR: Manifest mismatch (expected gemini-32m, got $MANIFEST_LABEL)" >&2
  exit 3
fi
echo "Verified build manifest: label=$MANIFEST_LABEL sha256=$ACTUAL_BUILD_SHA"

ctest --test-dir /Users/DAG294/my-ps5-emu/build/bbcpu-release --output-on-failure

INSTALL_TS=$(date +%Y%m%d-%H%M%S)
INSTALL_BK="/Users/DAG294/my-ps5-emu-backups/gemini-32m-install-${INSTALL_TS}"
mkdir -p "$INSTALL_BK"
cp "$BUILD_BIN" "$INSTALL_BK/GameRuntime.gemini-32m"
codesign --force --sign - "$INSTALL_BK/GameRuntime.gemini-32m"
rm -f "$APP_BIN"
cp "$INSTALL_BK/GameRuntime.gemini-32m" "$APP_BIN"
cmp "$INSTALL_BK/GameRuntime.gemini-32m" "$APP_BIN"
INSTALLED_SHA=$(shasum -a 256 "$APP_BIN" | awk '{print $1}')
echo "Installed 32m -> $APP_BIN"
echo "BUILD_BIN_SHA256=$ACTUAL_BUILD_SHA"
echo "INSTALLED_BIN_SHA256=$INSTALLED_SHA"

run_rep() {
  local tag="$1"
  local TS
  TS=$(date +%Y%m%d-%H%M%S)
  local BK="/Users/DAG294/my-ps5-emu-backups/gemini-32m-${tag}-${TS}"
  mkdir -p "$BK/run"
  local LAUNCH_ENV="PS5_TEX3D_ENABLE=1(default) PS5_TEX_RESIDENT_MIPS=1(default) PS5_TEX_RETRY_NIL=1(default) PS5_AUDIO_OUT=1 PS5_LEAD1_WRITEBACK=0 PS5_MUBUF_ATOMICS=1 PS5_MIMG_ATOMICS=0 PS5_INDIRECT_CAP=65536 PS5_SKIP_DRAW_PS=0x71d0ed1f00"
  {
    echo "label=gemini-32m"
    echo "tag=$tag"
    echo "timestamp=$(date)"
    echo "BUILD_BIN_SHA256=$ACTUAL_BUILD_SHA"
    echo "INSTALLED_BIN_SHA256=$INSTALLED_SHA"
    echo "LAUNCH_ENV=$LAUNCH_ENV"
  } > "$BK/run/provenance.txt"

  echo "================================================================"
  echo "=== 32m RUN: ${tag} (160s, defaults ON, Round 83/84) ==="
  cat "$BK/run/provenance.txt"
  echo "================================================================"

  bash /Users/DAG294/grokie-tools/run.sh "$BK/run" 160000 \
    PS5_AUDIO_OUT=1 \
    PS5_LEAD1_WRITEBACK=0 \
    PS5_MUBUF_ATOMICS=1 \
    PS5_MIMG_ATOMICS=0 \
    PS5_INDIRECT_CAP=65536 \
    PS5_SKIP_DRAW_PS=0x71d0ed1f00

  while [ ! -f "$BK/run/end.txt" ]; do sleep 2; done

  echo "=== 32m SUMMARY [${tag}] ($BK/run) ==="
  echo "--- PROGRESS ---"
  grep '\[PROGRESS\]' "$BK/run/console.log" | tail -n 2
  echo "--- FLIP-FREEZE / WATCHDOG ---"
  grep -E '\[flip-freeze\]|\[gpu-watchdog\]' "$BK/run/console.log" | head -n 6 || echo "(no freeze/errors)"
  echo "--- UI-RT DISCOVERY & CS404200 f805..f830 + f850 ---"
  grep -E '\[ui-rt\]|\[ui-rt-404200\]|\[ui-rt-f[0-9]+\]' "$BK/run/console.log" | head -n 45 || echo "(none)"
  echo "--- COMPOSITE FULL-IMAGE STATS (f812 + f850 + f950 + f1200) ---"
  grep -E '\[comp-f950-full\]|\[comp-f950-tex7\]' "$BK/run/console.log" | head -n 36 || echo "(none)"
  echo "--- OP5 / OP6 VERTEX + PS_BUF1 RECORDS (Round 83 item 2) ---"
  grep -E '\[ui4k-psb1\]|\[ui4k-vbuf\]' "$BK/run/console.log" | head -n 36 || echo "(none)"
  echo "--- LATE 4K UI DRAWS (> f850, Round 83/84 item 3) ---"
  grep '\[ui4k-late\]' "$BK/run/console.log" | head -n 32 || echo "(none)"
  echo "--- CS404200 MSL DUMP ---"
  ls -lh /tmp/wolv-cs-404200.metal 2>/dev/null || echo "(not dumped)"
  echo "DONE 32m [${tag}]: $BK/run"
  sleep 2
}

run_rep "rep1"
run_rep "rep2"
run_rep "rep3"
