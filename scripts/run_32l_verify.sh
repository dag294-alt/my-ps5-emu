#!/usr/bin/env bash
set -euo pipefail

# Iteration 32l verification (1 x 200 s run, defaults ON — Claude Round 83 items 2 & 3 + post-f824 UI RT):
# - Logs [ui4k-psb1] (first 8 float4 records of ps_buf1) and [ui4k-vbuf] (raw vertex bytes + V# format/DST_SEL) for op=5 & op=6.
# - Captures post-f824 CS404200 bindings (all active tex0..N + img0) and dumps /tmp/wolv-cs-404200.metal locally.
# - Captures [comp-f950-full] whole-image stats of BOTH s_ui_rt_addr ("ui_rt_dyn") and s_ui_rt_prev ("ui_rt_prev")
#   + tex7 + img0 at f812, f850, f950, and f1200.
# - Logs [ui4k-late] for any draw/clear into either 4K UI RT after f850.
# Usage: bash /Users/DAG294/my-ps5-emu/scripts/run_32l_verify.sh
MANIFEST="/Users/DAG294/my-ps5-emu/build/bbcpu-release/build_manifest.txt"
BUILD_BIN="/Users/DAG294/my-ps5-emu/build/bbcpu-release/src/app/my_ps5_emu"
APP_BIN="/Users/DAG294/my-ps5-emu/build/games/Marvel's Wolverine.app/Contents/MacOS/GameRuntime"

MANIFEST_LABEL=$(grep '^label=' "$MANIFEST" | head -1 | cut -d= -f2-)
MANIFEST_SHA=$(grep '^sha256=' "$MANIFEST" | head -1 | cut -d= -f2-)
ACTUAL_BUILD_SHA=$(shasum -a 256 "$BUILD_BIN" | awk '{print $1}')

if [ "$MANIFEST_LABEL" != "gemini-32l" ] || [ "$ACTUAL_BUILD_SHA" != "$MANIFEST_SHA" ]; then
  echo "ERROR: Manifest mismatch (expected gemini-32l, got $MANIFEST_LABEL)" >&2
  exit 3
fi
echo "Verified build manifest: label=$MANIFEST_LABEL sha256=$ACTUAL_BUILD_SHA"

ctest --test-dir /Users/DAG294/my-ps5-emu/build/bbcpu-release --output-on-failure

INSTALL_TS=$(date +%Y%m%d-%H%M%S)
INSTALL_BK="/Users/DAG294/my-ps5-emu-backups/gemini-32l-install-${INSTALL_TS}"
mkdir -p "$INSTALL_BK"
cp "$BUILD_BIN" "$INSTALL_BK/GameRuntime.gemini-32l"
codesign --force --sign - "$INSTALL_BK/GameRuntime.gemini-32l"
rm -f "$APP_BIN"
cp "$INSTALL_BK/GameRuntime.gemini-32l" "$APP_BIN"
cmp "$INSTALL_BK/GameRuntime.gemini-32l" "$APP_BIN"
INSTALLED_SHA=$(shasum -a 256 "$APP_BIN" | awk '{print $1}')
echo "Installed 32l -> $APP_BIN"
echo "BUILD_BIN_SHA256=$ACTUAL_BUILD_SHA"
echo "INSTALLED_BIN_SHA256=$INSTALLED_SHA"

TS=$(date +%Y%m%d-%H%M%S)
BK="/Users/DAG294/my-ps5-emu-backups/gemini-32l-${TS}"
mkdir -p "$BK/run"
LAUNCH_ENV="PS5_TEX3D_ENABLE=1(default) PS5_TEX_RESIDENT_MIPS=1(default) PS5_TEX_RETRY_NIL=1(default) PS5_AUDIO_OUT=1 PS5_LEAD1_WRITEBACK=0 PS5_MUBUF_ATOMICS=1 PS5_MIMG_ATOMICS=0 PS5_INDIRECT_CAP=65536 PS5_SKIP_DRAW_PS=0x71d0ed1f00"
{
  echo "label=gemini-32l"
  echo "timestamp=$(date)"
  echo "BUILD_BIN_SHA256=$ACTUAL_BUILD_SHA"
  echo "INSTALLED_BIN_SHA256=$INSTALLED_SHA"
  echo "LAUNCH_ENV=$LAUNCH_ENV"
} > "$BK/run/provenance.txt"

echo "================================================================"
echo "=== 32l RUN (200s, defaults ON, Round 83 items 2 & 3 + f850/f1200) ==="
cat "$BK/run/provenance.txt"
echo "================================================================"

bash /Users/DAG294/grokie-tools/run.sh "$BK/run" 200000 \
  PS5_AUDIO_OUT=1 \
  PS5_LEAD1_WRITEBACK=0 \
  PS5_MUBUF_ATOMICS=1 \
  PS5_MIMG_ATOMICS=0 \
  PS5_INDIRECT_CAP=65536 \
  PS5_SKIP_DRAW_PS=0x71d0ed1f00

while [ ! -f "$BK/run/end.txt" ]; do sleep 2; done

echo "=== 32l SUMMARY ($BK/run) ==="
echo "--- PROGRESS ---"
grep '\[PROGRESS\]' "$BK/run/console.log" | tail -n 2
echo "--- FLIP-FREEZE / WATCHDOG ---"
grep -E '\[flip-freeze\]|\[gpu-watchdog\]' "$BK/run/console.log" | head -n 6 || echo "(no freeze/errors)"
echo "--- UI-RT DISCOVERY & CS404200 BINDINGS (f812 + f850) ---"
grep -E '\[ui-rt\]|\[ui-rt-f[0-9]+\]' "$BK/run/console.log" | head -n 40 || echo "(none)"
echo "--- COMPOSITE FULL-IMAGE STATS (f812 + f850 + f950 + f1200) ---"
grep -E '\[comp-f950-full\]|\[comp-f950-tex7\]' "$BK/run/console.log" | head -n 40 || echo "(none)"
echo "--- OP5 / OP6 VERTEX + PS_BUF1 RECORDS (Round 83 item 2) ---"
grep -E '\[ui4k-psb1\]|\[ui4k-vbuf\]' "$BK/run/console.log" | head -n 40 || echo "(none)"
echo "--- UI4K DRAWS + AFTER (f800..816, f822..828, f850) ---"
grep -E '\[ui4k-draw\]|\[ui4k-after\]' "$BK/run/console.log" | head -n 40 || echo "(none)"
echo "--- LATE 4K UI DRAWS (> f850, Round 83 item 3) ---"
grep '\[ui4k-late\]' "$BK/run/console.log" | head -n 32 || echo "(none)"
echo "--- CS404200 MSL DUMP ---"
ls -lh /tmp/wolv-cs-404200.metal 2>/dev/null || echo "(not dumped)"
echo "DONE 32l: $BK/run"
