#!/usr/bin/env bash
set -euo pipefail

# Iteration 32a verify (Claude Round 67):
# - 3-point split-frame corner snapshots: pre_first, post_zpre, post_eq, pre_shrink
# - [rt3f23-clear] logging for any clear/DMA/CS write of 0x713f230000 in f808..f830
# - A/B switch PS5_POS_INVARIANT=0 vs 1 (default OFF)
# Usage: bash /Users/DAG294/my-ps5-emu/scripts/run_32a_verify.sh [ab|inv0|inv1] [count_per_arm]
ARM="${1:-ab}"
COUNT="${2:-2}"

MANIFEST="/Users/DAG294/my-ps5-emu/build/bbcpu-release/build_manifest.txt"
BUILD_BIN="/Users/DAG294/my-ps5-emu/build/bbcpu-release/src/app/my_ps5_emu"
APP_BIN="/Users/DAG294/my-ps5-emu/build/games/Marvel's Wolverine.app/Contents/MacOS/GameRuntime"

MANIFEST_LABEL=$(grep '^label=' "$MANIFEST" | head -1 | cut -d= -f2-)
MANIFEST_SHA=$(grep '^sha256=' "$MANIFEST" | head -1 | cut -d= -f2-)
ACTUAL_BUILD_SHA=$(shasum -a 256 "$BUILD_BIN" | awk '{print $1}')

if [ "$MANIFEST_LABEL" != "gemini-32a" ] || [ "$ACTUAL_BUILD_SHA" != "$MANIFEST_SHA" ]; then
  echo "ERROR: Manifest mismatch (expected gemini-32a, got $MANIFEST_LABEL)" >&2
  exit 3
fi
echo "Verified build manifest: label=$MANIFEST_LABEL sha256=$ACTUAL_BUILD_SHA"

ctest --test-dir /Users/DAG294/my-ps5-emu/build/bbcpu-release --output-on-failure

INSTALL_TS=$(date +%Y%m%d-%H%M%S)
INSTALL_BK="/Users/DAG294/my-ps5-emu-backups/gemini-32a-install-${INSTALL_TS}"
mkdir -p "$INSTALL_BK"
cp "$BUILD_BIN" "$INSTALL_BK/GameRuntime.gemini-32a"
codesign --force --sign - "$INSTALL_BK/GameRuntime.gemini-32a"
rm -f "$APP_BIN"
cp "$INSTALL_BK/GameRuntime.gemini-32a" "$APP_BIN"
cmp "$INSTALL_BK/GameRuntime.gemini-32a" "$APP_BIN"
INSTALLED_SHA=$(shasum -a 256 "$APP_BIN" | awk '{print $1}')
echo "Installed 32a -> $APP_BIN"
echo "BUILD_BIN_SHA256=$ACTUAL_BUILD_SHA"
echo "INSTALLED_BIN_SHA256=$INSTALLED_SHA"

case "$ARM" in
  ab)   ARMS="0 1" ;;
  inv0) ARMS="0" ;;
  inv1) ARMS="1" ;;
  *) echo "Usage: $0 [ab|inv0|inv1] [count_per_arm]"; exit 2 ;;
esac

for INV in $ARMS; do
  for i in $(seq 1 "$COUNT"); do
    TS=$(date +%Y%m%d-%H%M%S)
    BK="/Users/DAG294/my-ps5-emu-backups/gemini-32a-inv${INV}-rep${i}-${TS}"
    mkdir -p "$BK/run"

    LAUNCH_ENV="PS5_POS_INVARIANT=${INV} PS5_LEAD1_WRITEBACK=1 PS5_AUDIO_OUT=1 PS5_MUBUF_ATOMICS=1 PS5_MIMG_ATOMICS=0 PS5_INDIRECT_CAP=65536 PS5_SKIP_DRAW_PS=0x71d0ed1f00 PS5_LEAD1_PROBE=1 PS5_NGG_PROBE=1 PS5_DUMP_FRAME=${BK}/run/wolv PS5_DUMP_FRAME_AT=1150,1300 PS5_DUMP_HDR_AT=1150,1300 PS5_DUMP_DCB_AT=65000,85000"
    {
      echo "label=gemini-32a"
      echo "pos_invariant=${INV}"
      echo "repeat=${i}/${COUNT}"
      echo "timestamp=$(date)"
      echo "BUILD_BIN_SHA256=$ACTUAL_BUILD_SHA"
      echo "INSTALLED_BIN_SHA256=$INSTALLED_SHA"
      echo "LAUNCH_ENV=$LAUNCH_ENV"
    } > "$BK/run/provenance.txt"

    echo "================================================================"
    echo "=== 32a RUN inv=${INV} rep=${i}/${COUNT} ==="
    cat "$BK/run/provenance.txt"
    echo "================================================================"

    bash /Users/DAG294/grokie-tools/run.sh "$BK/run" 120000 \
      PS5_POS_INVARIANT="$INV" \
      PS5_LEAD1_WRITEBACK=1 \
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

    echo "Waiting for 32a inv=${INV} rep=${i}/${COUNT} (120s) to finish..."
    while [ ! -f "$BK/run/end.txt" ]; do sleep 2; done

    echo "=== SUMMARY inv=${INV} rep=${i}/${COUNT} ($BK/run) ==="
    grep '\[pos-invariant\]' "$BK/run/console.log" | head -n 1 || echo "(pos-invariant OFF)"
    echo "--- PROGRESS ---"
    grep '\[PROGRESS\]' "$BK/run/console.log" | tail -n 3
    echo "--- FLIP-FREEZE & CHECK1-WAIT ---"
    grep '\[flip-freeze\]' "$BK/run/console.log" | head -n 2 || echo "(no flip-freeze)"
    grep '\[check1-wait\]' "$BK/run/console.log" | tail -n 2 || echo "(no check1-wait)"
    echo "--- RT 0x713f230000 CLEARS, 3-POINT CORNER SNAPS & PRODUCER DONE/MAP ---"
    grep -E '\[rt3f23-clear\]|\[corner-snap\]|\[prod-timeline\].*DONE.*map=' "$BK/run/console.log" | head -n 45 || echo "(none)"
    echo "DONE 32a inv=${INV} rep=${i}/${COUNT}: $BK/run"
  done
done
