#!/usr/bin/env bash
set -euo pipefail

# Iteration 31w verify:
# - Dumps compiled MSL of ps:0x71d01d5f00 (which wrote -1.0f into 0x71cb2c0000) to /tmp/wolv-ps-1d5f00.metal
# - Logs [ps-1d5f00] tex0..3 & buf0..1 inputs at f>=808 alongside [prod-timeline]
# Usage: bash /Users/DAG294/my-ps5-emu/scripts/run_31w_verify.sh [wb|nowb] [count]
MODE="${1:-wb}"
COUNT="${2:-1}"
case "$MODE" in
  wb)   WB_VAL=1 ;;
  nowb) WB_VAL=0 ;;
  *) echo "Usage: $0 [wb|nowb] [count]"; exit 2 ;;
esac

MANIFEST="/Users/DAG294/my-ps5-emu/build/bbcpu-release/build_manifest.txt"
BUILD_BIN="/Users/DAG294/my-ps5-emu/build/bbcpu-release/src/app/my_ps5_emu"
APP_BIN="/Users/DAG294/my-ps5-emu/build/games/Marvel's Wolverine.app/Contents/MacOS/GameRuntime"

MANIFEST_LABEL=$(grep '^label=' "$MANIFEST" | head -1 | cut -d= -f2-)
MANIFEST_SHA=$(grep '^sha256=' "$MANIFEST" | head -1 | cut -d= -f2-)
ACTUAL_BUILD_SHA=$(shasum -a 256 "$BUILD_BIN" | awk '{print $1}')

if [ "$MANIFEST_LABEL" != "gemini-31w" ] || [ "$ACTUAL_BUILD_SHA" != "$MANIFEST_SHA" ]; then
  echo "ERROR: Manifest mismatch (expected gemini-31w, got $MANIFEST_LABEL)" >&2
  exit 3
fi
echo "Verified build manifest: label=$MANIFEST_LABEL sha256=$ACTUAL_BUILD_SHA"

ctest --test-dir /Users/DAG294/my-ps5-emu/build/bbcpu-release --output-on-failure

INSTALL_TS=$(date +%Y%m%d-%H%M%S)
INSTALL_BK="/Users/DAG294/my-ps5-emu-backups/gemini-31w-install-${INSTALL_TS}"
mkdir -p "$INSTALL_BK"
cp "$BUILD_BIN" "$INSTALL_BK/GameRuntime.gemini-31w"
codesign --force --sign - "$INSTALL_BK/GameRuntime.gemini-31w"
rm -f "$APP_BIN"
cp "$INSTALL_BK/GameRuntime.gemini-31w" "$APP_BIN"
cmp "$INSTALL_BK/GameRuntime.gemini-31w" "$APP_BIN"
INSTALLED_SHA=$(shasum -a 256 "$APP_BIN" | awk '{print $1}')
echo "Installed 31w -> $APP_BIN"
echo "BUILD_BIN_SHA256=$ACTUAL_BUILD_SHA"
echo "INSTALLED_BIN_SHA256=$INSTALLED_SHA"

for i in $(seq 1 "$COUNT"); do
  TS=$(date +%Y%m%d-%H%M%S)
  BK="/Users/DAG294/my-ps5-emu-backups/gemini-31w-rep${i}-${MODE}-${TS}"
  mkdir -p "$BK/run"

  LAUNCH_ENV="PS5_LEAD1_WRITEBACK=${WB_VAL} PS5_AUDIO_OUT=1 PS5_MUBUF_ATOMICS=1 PS5_MIMG_ATOMICS=0 PS5_INDIRECT_CAP=65536 PS5_SKIP_DRAW_PS=0x71d0ed1f00 PS5_LEAD1_PROBE=1 PS5_NGG_PROBE=1 PS5_DUMP_FRAME=${BK}/run/wolv PS5_DUMP_FRAME_AT=1150,1300 PS5_DUMP_HDR_AT=1150,1300 PS5_DUMP_DCB_AT=65000,85000"
  {
    echo "label=gemini-31w"
    echo "repeat=${i}/${COUNT}"
    echo "mode=$MODE"
    echo "timestamp=$(date)"
    echo "BUILD_BIN_SHA256=$ACTUAL_BUILD_SHA"
    echo "INSTALLED_BIN_SHA256=$INSTALLED_SHA"
    echo "LAUNCH_ENV=$LAUNCH_ENV"
  } > "$BK/run/provenance.txt"

  echo "================================================================"
  echo "=== 31w RUN ${i}/${COUNT} (mode=$MODE, PS5_LEAD1_WRITEBACK=$WB_VAL) ==="
  cat "$BK/run/provenance.txt"
  echo "================================================================"

  bash /Users/DAG294/grokie-tools/run.sh "$BK/run" 120000 \
    PS5_LEAD1_WRITEBACK="$WB_VAL" \
    PS5_AUDIO_OUT=1 \
    PS5_MUBUF_ATOMICS=1 \
    PS5_MIMG_ATOMICS=0 \
    PS5_INDIRECT_CAP=65536 \
    PS5_SKIP_DRAW_PS=0x71d0ed1f00 \
    PS5_LEAD1_PROBE=1 \
    PS5_NGG_PROBE=1 \
    PS5_DUMP_FRAME="$BK/run/wolv" \
    PS5_DUMP_FRAME_AT=1150,1300 \
    PS5_DUMP_HDR_AT=1150,1300 \
    PS5_DUMP_DCB_AT=65000,85000

  echo "Waiting for 31w run ${i}/${COUNT} (120s) to finish..."
  while [ ! -f "$BK/run/end.txt" ]; do sleep 2; done

  echo "=== RUN ${i}/${COUNT} SUMMARY ($BK/run) ==="
  ls -lh "$BK/run/console.log" /tmp/wolv-ps-1d5f00.metal 2>/dev/null || true
  echo "--- PROGRESS ---"
  grep '\[PROGRESS\]' "$BK/run/console.log" | tail -n 3
  echo "--- PS 0x71d01d5f00 INPUTS & PRODUCER TIMELINE ---"
  grep -E '\[ps-1d5f00\]|\[prod-timeline\]|\[sentinel-change\]' "$BK/run/console.log" | head -n 45 || echo "(none)"
  echo "DONE 31w run ${i}/${COUNT}: $BK/run"
done
