#!/usr/bin/env bash
set -euo pipefail

# Iteration 31v verify:
# - Dumps compiled MSL of cs:0x71d0287b00 & cs:0x71d03ab400 to /tmp/wolv-cs-*.metal
# - Logs full img0/tex0 descriptors + ud[0..3] on every f>=808 producer encode
# - Reads head[0..3] (0x71f8c1bf00) + tail[0..3] (0x71f8c6cef0..fc) in non-blocking DONE handler
# Usage: bash /Users/DAG294/my-ps5-emu/scripts/run_31v_verify.sh [wb|nowb] [count]
MODE="${1:-wb}"
COUNT="${2:-2}"
case "$MODE" in
  wb)   WB_VAL=1 ;;
  nowb) WB_VAL=0 ;;
  *) echo "Usage: $0 [wb|nowb] [count]"; exit 2 ;;
esac

MANIFEST="/Users/DAG294/my-ps5-emu/build/bbcpu-release/build_manifest.txt"
BUILD_BIN="/Users/DAG294/my-ps5-emu/build/bbcpu-release/src/app/my_ps5_emu"
APP_BIN="/Users/DAG294/my-ps5-emu/build/games/Marvel's Wolverine.app/Contents/MacOS/GameRuntime"

if [ ! -f "$MANIFEST" ]; then
  echo "ERROR: Missing build manifest: $MANIFEST" >&2
  exit 3
fi
MANIFEST_LABEL=$(grep '^label=' "$MANIFEST" | head -1 | cut -d= -f2-)
MANIFEST_SHA=$(grep '^sha256=' "$MANIFEST" | head -1 | cut -d= -f2-)
ACTUAL_BUILD_SHA=$(shasum -a 256 "$BUILD_BIN" | awk '{print $1}')

if [ "$MANIFEST_LABEL" != "gemini-31v" ]; then
  echo "ERROR: Manifest label mismatch: expected gemini-31v, got '$MANIFEST_LABEL'" >&2
  exit 3
fi
if [ "$ACTUAL_BUILD_SHA" != "$MANIFEST_SHA" ]; then
  echo "ERROR: Build binary sha256 mismatch!" >&2
  exit 3
fi
echo "Verified build manifest (checks pre-codesign BUILD_BIN_SHA256): label=$MANIFEST_LABEL sha256=$ACTUAL_BUILD_SHA"

ctest --test-dir /Users/DAG294/my-ps5-emu/build/bbcpu-release --output-on-failure

INSTALL_TS=$(date +%Y%m%d-%H%M%S)
INSTALL_BK="/Users/DAG294/my-ps5-emu-backups/gemini-31v-install-${INSTALL_TS}"
mkdir -p "$INSTALL_BK"
cp "$BUILD_BIN" "$INSTALL_BK/GameRuntime.gemini-31v"
codesign --force --sign - "$INSTALL_BK/GameRuntime.gemini-31v"
rm -f "$APP_BIN"
cp "$INSTALL_BK/GameRuntime.gemini-31v" "$APP_BIN"
cmp "$INSTALL_BK/GameRuntime.gemini-31v" "$APP_BIN"
INSTALLED_SHA=$(shasum -a 256 "$APP_BIN" | awk '{print $1}')
echo "Installed 31v -> $APP_BIN"
echo "BUILD_BIN_SHA256=$ACTUAL_BUILD_SHA"
echo "INSTALLED_BIN_SHA256=$INSTALLED_SHA"

for i in $(seq 1 "$COUNT"); do
  TS=$(date +%Y%m%d-%H%M%S)
  BK="/Users/DAG294/my-ps5-emu-backups/gemini-31v-rep${i}-${MODE}-${TS}"
  mkdir -p "$BK/run"

  LAUNCH_ENV="PS5_LEAD1_WRITEBACK=${WB_VAL} PS5_AUDIO_OUT=1 PS5_MUBUF_ATOMICS=1 PS5_MIMG_ATOMICS=0 PS5_INDIRECT_CAP=65536 PS5_SKIP_DRAW_PS=0x71d0ed1f00 PS5_LEAD1_PROBE=1 PS5_NGG_PROBE=1 PS5_DUMP_FRAME=${BK}/run/wolv PS5_DUMP_FRAME_AT=1150,1300 PS5_DUMP_HDR_AT=1150,1300 PS5_DUMP_DCB_AT=65000,85000"
  {
    echo "label=gemini-31v"
    echo "repeat=${i}/${COUNT}"
    echo "mode=$MODE"
    echo "timestamp=$(date)"
    echo "BUILD_BIN_SHA256=$ACTUAL_BUILD_SHA"
    echo "INSTALLED_BIN_SHA256=$INSTALLED_SHA"
    echo "LAUNCH_ENV=$LAUNCH_ENV"
  } > "$BK/run/provenance.txt"

  echo "================================================================"
  echo "=== 31v RUN ${i}/${COUNT} (mode=$MODE, PS5_LEAD1_WRITEBACK=$WB_VAL) ==="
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
    PS5_DUMP_FRAME_AT=1150,1300 \
    PS5_DUMP_HDR_AT=1150,1300 \
    PS5_DUMP_DCB_AT=65000,85000

  echo "Waiting for 31v run ${i}/${COUNT} (mode=$MODE, 200s) to finish..."
  while [ ! -f "$BK/run/end.txt" ]; do sleep 2; done

  echo "=== RUN ${i}/${COUNT} SUMMARY ($BK/run) ==="
  ls -lh "$BK/run/console.log" /tmp/wolv-cs-287b00.metal /tmp/wolv-cs-3ab400.metal 2>/dev/null || true
  echo "--- PROGRESS / ERRORS ---"
  grep -E '\[PROGRESS\]|\[gpu-watchdog\]|\[gpu-deadline\]|metal_errors=[1-9]' "$BK/run/console.log" | tail -n 5
  echo "--- INTERLEAVED PRODUCER TIMELINE & SENTINEL CHANGES (f>=808) ---"
  grep -E '\[prod-timeline\]|\[sentinel-change\]|\[prod-bind\]' "$BK/run/console.log" | head -n 45 || echo "(none)"
  echo "--- FREEZE DIAGNOSTICS ---"
  grep -E '\[flip-freeze\]|\[check1-wait\]' "$BK/run/console.log" | tail -n 6 || echo "(none)"
  echo "DONE 31v run ${i}/${COUNT}: $BK/run"
done
