#!/usr/bin/env bash
set -euo pipefail

# Iteration 31r verify (Claude Round 56 measurement-only build + 960x540 GPU retile CTest):
# - [reproj-watch-reg] / [reproj-watch] / [reproj-watch-async-drop] on ProcessReprojection [r13, r13 + 4*w*h)
# - [lead1-wb-verify] pre-reader snapshot (before cs_uav) vs post-reader guest memory on 0x7164a00000
# - [present-src] + [dump-drawable] across 4 consecutive flips (1150,1151,1152,1153) + 1300
# - 11/11 Metal CTest including 960x540 mode=27 GPU gfx10_retile vs CPU tile_level0 oracle
# Usage: bash /Users/DAG294/my-ps5-emu/scripts/run_31r_verify.sh [wb|nowb] [count]
MODE="${1:-wb}"
COUNT="${2:-3}"
case "$MODE" in
  wb)   WB_VAL=1 ;;
  nowb) WB_VAL=0 ;;
  *) echo "Usage: $0 [wb|nowb] [count]"; exit 2 ;;
esac

MANIFEST="/Users/DAG294/my-ps5-emu/build/bbcpu-release/build_manifest.txt"
BUILD_BIN="/Users/DAG294/my-ps5-emu/build/bbcpu-release/src/app/my_ps5_emu"
APP_BIN="/Users/DAG294/my-ps5-emu/build/games/Marvel's Wolverine.app/Contents/MacOS/GameRuntime"

if [ ! -f "$MANIFEST" ]; then
  echo "ERROR: Missing build manifest: $MANIFEST (refusing to install unverified binary)" >&2
  exit 3
fi
MANIFEST_LABEL=$(grep '^label=' "$MANIFEST" | head -1 | cut -d= -f2-)
MANIFEST_SHA=$(grep '^sha256=' "$MANIFEST" | head -1 | cut -d= -f2-)
ACTUAL_BUILD_SHA=$(shasum -a 256 "$BUILD_BIN" | awk '{print $1}')

if [ "$MANIFEST_LABEL" != "gemini-31r" ]; then
  echo "ERROR: Manifest label mismatch: expected gemini-31r, got '$MANIFEST_LABEL' (refusing to run)" >&2
  exit 3
fi
if [ "$ACTUAL_BUILD_SHA" != "$MANIFEST_SHA" ]; then
  echo "ERROR: Build binary sha256 mismatch!" >&2
  echo "  manifest (BUILD_BIN_SHA256): $MANIFEST_SHA" >&2
  echo "  actual   (BUILD_BIN_SHA256): $ACTUAL_BUILD_SHA" >&2
  exit 3
fi
echo "Verified build manifest (checks pre-codesign BUILD_BIN_SHA256): label=$MANIFEST_LABEL sha256=$ACTUAL_BUILD_SHA"

ctest --test-dir /Users/DAG294/my-ps5-emu/build/bbcpu-release --output-on-failure

INSTALL_TS=$(date +%Y%m%d-%H%M%S)
INSTALL_BK="/Users/DAG294/my-ps5-emu-backups/gemini-31r-install-${INSTALL_TS}"
mkdir -p "$INSTALL_BK"
cp "$BUILD_BIN" "$INSTALL_BK/GameRuntime.gemini-31r"
codesign --force --sign - "$INSTALL_BK/GameRuntime.gemini-31r"
rm -f "$APP_BIN"
cp "$INSTALL_BK/GameRuntime.gemini-31r" "$APP_BIN"
cmp "$INSTALL_BK/GameRuntime.gemini-31r" "$APP_BIN"
INSTALLED_SHA=$(shasum -a 256 "$APP_BIN" | awk '{print $1}')
echo "Installed 31r -> $APP_BIN"
echo "BUILD_BIN_SHA256 (manifest-checked, pre-codesign)=$ACTUAL_BUILD_SHA"
echo "INSTALLED_BIN_SHA256 (ad-hoc signed app binary)=$INSTALLED_SHA"

for i in $(seq 1 "$COUNT"); do
  TS=$(date +%Y%m%d-%H%M%S)
  BK="/Users/DAG294/my-ps5-emu-backups/gemini-31r-rep${i}-${MODE}-${TS}"
  mkdir -p "$BK/run"

  LAUNCH_ENV="PS5_LEAD1_WRITEBACK=${WB_VAL} PS5_AUDIO_OUT=1 PS5_MUBUF_ATOMICS=1 PS5_MIMG_ATOMICS=0 PS5_INDIRECT_CAP=65536 PS5_SKIP_DRAW_PS=0x71d0ed1f00 PS5_LEAD1_PROBE=1 PS5_NGG_PROBE=1 PS5_DUMP_FRAME=${BK}/run/wolv PS5_DUMP_FRAME_AT=1150,1151,1152,1153,1300 PS5_DUMP_HDR_AT=1150,1300 PS5_DUMP_DCB_AT=65000,85000"
  {
    echo "label=gemini-31r"
    echo "repeat=${i}/${COUNT}"
    echo "mode=$MODE"
    echo "timestamp=$(date)"
    echo "BUILD_BIN_SHA256=$ACTUAL_BUILD_SHA"
    echo "INSTALLED_BIN_SHA256=$INSTALLED_SHA"
    echo "LAUNCH_ENV=$LAUNCH_ENV"
  } > "$BK/run/provenance.txt"

  echo "================================================================"
  echo "=== 31r RUN ${i}/${COUNT} (mode=$MODE, PS5_LEAD1_WRITEBACK=$WB_VAL) ==="
  cat "$BK/run/provenance.txt"
  echo "================================================================"

  bash /Users/DAG294/grokie-tools/run.sh "$BK/run" 200000 \
    PS5_LEAD1_WRITEBACK="$WB_VAL" \
    PS5_AUDIO_OUT=1 \
    PS5_MUBUF_ATOMICS=1 \
    PS5_MIMG_ATOMICS=0 \
    PS5_INDIRECT_CAP=65536 \
    PS5_SKIP_DRAW_PS=0x71d0ed1f00 \
    PS5_LEAD1_PROBE=1 \
    PS5_NGG_PROBE=1 \
    PS5_DUMP_FRAME="$BK/run/wolv" \
    PS5_DUMP_FRAME_AT=1150,1151,1152,1153,1300 \
    PS5_DUMP_HDR_AT=1150,1300 \
    PS5_DUMP_DCB_AT=65000,85000

  echo "Waiting for 31r run ${i}/${COUNT} (mode=$MODE, 200s) to finish..."
  while [ ! -f "$BK/run/end.txt" ]; do sleep 2; done

  echo "=== RUN ${i}/${COUNT} SUMMARY ($BK/run) ==="
  ls -lh "$BK/run/console.log"
  echo "--- PROGRESS / ERRORS ---"
  grep -E '\[PROGRESS\]|\[gpu-watchdog\]|\[gpu-deadline\]|metal_errors=[1-9]' "$BK/run/console.log" | tail -n 6
  echo "--- REPROJ ADDRESS WATCH ([reproj-watch-reg] / [reproj-watch] / [reproj-watch-async-drop]) ---"
  grep -E '\[reproj-watch-reg\]|\[reproj-watch\]|\[reproj-watch-async-drop\]' "$BK/run/console.log" | head -n 30 || echo "(none)"
  echo "--- CHECK 1 WAIT ([check1-wait]) ---"
  grep '\[check1-wait\]' "$BK/run/console.log" | tail -n 8 || echo "(none)"
  echo "--- LEAD 1 PRE-READER VS POST-READER ([lead1-wb-verify]) ---"
  grep '\[lead1-wb-verify\]' "$BK/run/console.log" | head -n 10 || echo "(none)"
  echo "--- CONSECUTIVE PRESENT / DRAWABLE ([present-src] / [dump-drawable]) ---"
  grep -E '\[present-src\]|\[dump-drawable\]' "$BK/run/console.log" || echo "(none)"
  echo "--- FREEZE DIAGNOSTICS ---"
  grep -E '\[flip-freeze\]|\[freeze-pending-labels\]|\[freeze-open-cbs\]' "$BK/run/console.log" | tail -n 8 || echo "(none - no flip freeze!)"
  echo "DONE 31r run ${i}/${COUNT}: $BK/run"
done
