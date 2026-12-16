#!/usr/bin/env bash
set -euo pipefail

# Iteration 32b clean run:
# - PS5_POS_INVARIANT is now ON by default (general platform fix)
# - Heavy freeze diagnostic probes are OFF by default (cleaner audio & faster frame rate)
# - 1-frame non-blocking [comp-f950] check + /tmp/wolv-cs-3fe700.metal local dump to fix black post-logo composite
# - 200 s run with PS5_AUDIO_OUT=1 and PS5_LEAD1_WRITEBACK=0 (matching 31k)
# Usage: bash /Users/DAG294/my-ps5-emu/scripts/run_32b_play.sh
MANIFEST="/Users/DAG294/my-ps5-emu/build/bbcpu-release/build_manifest.txt"
BUILD_BIN="/Users/DAG294/my-ps5-emu/build/bbcpu-release/src/app/my_ps5_emu"
APP_BIN="/Users/DAG294/my-ps5-emu/build/games/Marvel's Wolverine.app/Contents/MacOS/GameRuntime"

MANIFEST_LABEL=$(grep '^label=' "$MANIFEST" | head -1 | cut -d= -f2-)
MANIFEST_SHA=$(grep '^sha256=' "$MANIFEST" | head -1 | cut -d= -f2-)
ACTUAL_BUILD_SHA=$(shasum -a 256 "$BUILD_BIN" | awk '{print $1}')

if [ "$MANIFEST_LABEL" != "gemini-32b" ] || [ "$ACTUAL_BUILD_SHA" != "$MANIFEST_SHA" ]; then
  echo "ERROR: Manifest mismatch (expected gemini-32b, got $MANIFEST_LABEL)" >&2
  exit 3
fi
echo "Verified build manifest: label=$MANIFEST_LABEL sha256=$ACTUAL_BUILD_SHA"

ctest --test-dir /Users/DAG294/my-ps5-emu/build/bbcpu-release --output-on-failure

INSTALL_TS=$(date +%Y%m%d-%H%M%S)
INSTALL_BK="/Users/DAG294/my-ps5-emu-backups/gemini-32b-install-${INSTALL_TS}"
mkdir -p "$INSTALL_BK"
cp "$BUILD_BIN" "$INSTALL_BK/GameRuntime.gemini-32b"
codesign --force --sign - "$INSTALL_BK/GameRuntime.gemini-32b"
rm -f "$APP_BIN"
cp "$INSTALL_BK/GameRuntime.gemini-32b" "$APP_BIN"
cmp "$INSTALL_BK/GameRuntime.gemini-32b" "$APP_BIN"
INSTALLED_SHA=$(shasum -a 256 "$APP_BIN" | awk '{print $1}')
echo "Installed 32b -> $APP_BIN"
echo "BUILD_BIN_SHA256=$ACTUAL_BUILD_SHA"
echo "INSTALLED_BIN_SHA256=$INSTALLED_SHA"

rm -f /tmp/wolv-cs-3fe700.metal

TS=$(date +%Y%m%d-%H%M%S)
BK="/Users/DAG294/my-ps5-emu-backups/gemini-32b-clean-${TS}"
mkdir -p "$BK/run"

LAUNCH_ENV="PS5_AUDIO_OUT=1 PS5_LEAD1_WRITEBACK=0 PS5_MUBUF_ATOMICS=1 PS5_MIMG_ATOMICS=0 PS5_INDIRECT_CAP=65536 PS5_SKIP_DRAW_PS=0x71d0ed1f00"
{
  echo "label=gemini-32b"
  echo "timestamp=$(date)"
  echo "BUILD_BIN_SHA256=$ACTUAL_BUILD_SHA"
  echo "INSTALLED_BIN_SHA256=$INSTALLED_SHA"
  echo "LAUNCH_ENV=$LAUNCH_ENV"
} > "$BK/run/provenance.txt"

echo "================================================================"
echo "=== 32b CLEAN RUN (200s, pos-invariant ON, audio ON, zero probe overhead) ==="
cat "$BK/run/provenance.txt"
echo "================================================================"

bash /Users/DAG294/grokie-tools/run.sh "$BK/run" 200000 \
  PS5_AUDIO_OUT=1 \
  PS5_LEAD1_WRITEBACK=0 \
  PS5_MUBUF_ATOMICS=1 \
  PS5_MIMG_ATOMICS=0 \
  PS5_INDIRECT_CAP=65536 \
  PS5_SKIP_DRAW_PS=0x71d0ed1f00

echo "Waiting for 32b run (200s) to finish..."
while [ ! -f "$BK/run/end.txt" ]; do sleep 2; done

echo "=== 32b SUMMARY ($BK/run) ==="
ls -lh "$BK/run/console.log" /tmp/wolv-cs-3fe700.metal 2>/dev/null || true
grep '\[pos-invariant\]' "$BK/run/console.log" | head -n 1 || true
echo "--- PROGRESS ---"
grep '\[PROGRESS\]' "$BK/run/console.log" | tail -n 3
echo "--- FLIP-FREEZE ---"
grep '\[flip-freeze\]' "$BK/run/console.log" | head -n 2 || echo "(no flip-freeze)"
echo "--- COMPOSITE cs:0x71d03fe700 INPUTS & OUTPUT AT f950 ---"
grep '\[comp-f950\]' "$BK/run/console.log" | head -n 25 || echo "(none)"
echo "DONE 32b: $BK/run"
