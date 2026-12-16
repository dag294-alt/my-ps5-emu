#!/usr/bin/env bash
set -euo pipefail

# Round 106 Free-Play launcher:
# - Installs current manifest-verified build (or uses already-installed build)
# - No 180s time cap (runs until you close the window or press Stop)
# - No PS5_PAD_AUTOPRESS (pure live keyboard input: chords supported, state-based holds, no repeat)
#   Keys: Enter/K=Cross, Esc/L=Circle, J=Square, I=Triangle, Arrows=D-pad, WASD=Left Stick,
#         Q/E=L1/R1, Z/C=L2/R2 (hold Z+C together for L2+R2!), Tab=Options.
# - All settled platform switches ON (16K bindless, clear714, VM overwrite, LOGIN, audio, quarantine).
# Usage: bash /Users/DAG294/my-ps5-emu/scripts/run_freeplay.sh
MANIFEST="/Users/DAG294/my-ps5-emu/build/bbcpu-release/build_manifest.txt"
BUILD_BIN="/Users/DAG294/my-ps5-emu/build/bbcpu-release/src/app/my_ps5_emu"
APP_BIN="/Users/DAG294/my-ps5-emu/build/games/Marvel's Wolverine.app/Contents/MacOS/GameRuntime"

MANIFEST_LABEL=$(grep '^label=' "$MANIFEST" | head -1 | cut -d= -f2-)
MANIFEST_SHA=$(grep '^sha256=' "$MANIFEST" | head -1 | cut -d= -f2-)
ACTUAL_BUILD_SHA=$(shasum -a 256 "$BUILD_BIN" | awk '{print $1}')

if [ "$ACTUAL_BUILD_SHA" != "$MANIFEST_SHA" ]; then
  echo "ERROR: Manifest SHA mismatch for $MANIFEST_LABEL" >&2
  exit 3
fi
echo "Verified build manifest: label=$MANIFEST_LABEL sha256=$ACTUAL_BUILD_SHA"

INSTALL_TS=$(date +%Y%m%d-%H%M%S)
INSTALL_BK="/Users/DAG294/my-ps5-emu-backups/${MANIFEST_LABEL}-freeplay-install-${INSTALL_TS}"
mkdir -p "$INSTALL_BK"
cp "$BUILD_BIN" "$INSTALL_BK/GameRuntime.${MANIFEST_LABEL}"
codesign --force --sign - "$INSTALL_BK/GameRuntime.${MANIFEST_LABEL}"
rm -f "$APP_BIN"
cp "$INSTALL_BK/GameRuntime.${MANIFEST_LABEL}" "$APP_BIN"
cmp "$INSTALL_BK/GameRuntime.${MANIFEST_LABEL}" "$APP_BIN"
INSTALLED_SHA=$(shasum -a 256 "$APP_BIN" | awk '{print $1}')

BK="/Users/DAG294/my-ps5-emu-backups/${MANIFEST_LABEL}-freeplay-${INSTALL_TS}"
mkdir -p "$BK/run"
echo "Installed $MANIFEST_LABEL -> $APP_BIN"
echo "BUILD_BIN_SHA256=$ACTUAL_BUILD_SHA"
echo "INSTALLED_BIN_SHA256=$INSTALLED_SHA"
HUD_FLAG="${MTL_HUD_ENABLED:-0}"
echo "LAUNCH_ENV=MTL_HUD_ENABLED=$HUD_FLAG PS5_DCB_WAIT_ACB=1 PS5_ACB_WAIT_DCB=1 PS5_BINDLESS_TEX=1 PS5_CLEAR_714C6C=1 PS5_VM_RESERVE_OVERWRITE=1 PS5_USER_LOGIN_EVENT=1 PS5_HLE_ERR_LOG=1 PS5_AUDIO_OUT=1 PS5_LEAD1_WRITEBACK=0 PS5_MUBUF_ATOMICS=1 PS5_MIMG_ATOMICS=0 PS5_INDIRECT_CAP=65536 PS5_SKIP_DRAW_PS=0x71d0ed1f00"
echo "Free-play log dir: $BK/run"
echo "Keys: Enter/K=Cross  Esc/L=Circle  J=Square  I=Triangle  Z+C=L2+R2  Q/E=L1/R1  WASD=Stick  Arrows=D-pad  Tab=Options"
echo "Close the game window or click Stop when finished."

# Launch without timeout cap (3600000 ms = 1 hour soft ceiling for run.sh)
bash /Users/DAG294/grokie-tools/run.sh "$BK/run" 3600000 \
  MTL_HUD_ENABLED="$HUD_FLAG" \
  PS5_DCB_WAIT_ACB=1 \
  PS5_ACB_WAIT_DCB=1 \
  PS5_BINDLESS_TEX=1 \
  PS5_CLEAR_714C6C=1 \
  PS5_VM_RESERVE_OVERWRITE=1 \
  PS5_USER_LOGIN_EVENT=1 \
  PS5_HLE_ERR_LOG=1 \
  PS5_AUDIO_OUT=1 \
  PS5_LEAD1_WRITEBACK=0 \
  PS5_MUBUF_ATOMICS=1 \
  PS5_MIMG_ATOMICS=0 \
  PS5_INDIRECT_CAP=65536 \
  PS5_SKIP_DRAW_PS=0x71d0ed1f00

while [ ! -f "$BK/run/end.txt" ]; do sleep 2; done
echo "DONE freeplay ($MANIFEST_LABEL): $BK/run"
