#!/usr/bin/env bash
set -euo pipefail

# Iteration 32r verification (2 x 180 s diagnostic arms — Claude Round 95 items 1-5):
# - Arm 1 (title_park): PS5_CLEAR_714C6C=1 + single X press (75s) to dismiss Screen Reader prompt and PARK on title screen.
# - Arm 2 (prologue):   PS5_CLEAR_714C6C=1 + repeated X presses (75s, every 4s) into the prologue + PS5_VM_RESERVE_OVERWRITE=1 + PS5_USER_LOGIN_EVENT=1 + PS5_TEX_FORCE_REFRESH=1.
# Usage: bash /Users/DAG294/my-ps5-emu/scripts/run_32r_verify.sh
MANIFEST="/Users/DAG294/my-ps5-emu/build/bbcpu-release/build_manifest.txt"
BUILD_BIN="/Users/DAG294/my-ps5-emu/build/bbcpu-release/src/app/my_ps5_emu"
APP_BIN="/Users/DAG294/my-ps5-emu/build/games/Marvel's Wolverine.app/Contents/MacOS/GameRuntime"

MANIFEST_LABEL=$(grep '^label=' "$MANIFEST" | head -1 | cut -d= -f2-)
MANIFEST_SHA=$(grep '^sha256=' "$MANIFEST" | head -1 | cut -d= -f2-)
ACTUAL_BUILD_SHA=$(shasum -a 256 "$BUILD_BIN" | awk '{print $1}')

if [ "$MANIFEST_LABEL" != "gemini-32r" ] || [ "$ACTUAL_BUILD_SHA" != "$MANIFEST_SHA" ]; then
  echo "ERROR: Manifest mismatch (expected gemini-32r, got $MANIFEST_LABEL)" >&2
  exit 3
fi
echo "Verified build manifest: label=$MANIFEST_LABEL sha256=$ACTUAL_BUILD_SHA"

ctest --test-dir /Users/DAG294/my-ps5-emu/build/bbcpu-release --output-on-failure

INSTALL_TS=$(date +%Y%m%d-%H%M%S)
INSTALL_BK="/Users/DAG294/my-ps5-emu-backups/gemini-32r-install-${INSTALL_TS}"
mkdir -p "$INSTALL_BK"
cp "$BUILD_BIN" "$INSTALL_BK/GameRuntime.gemini-32r"
codesign --force --sign - "$INSTALL_BK/GameRuntime.gemini-32r"
rm -f "$APP_BIN"
cp "$INSTALL_BK/GameRuntime.gemini-32r" "$APP_BIN"
cmp "$INSTALL_BK/GameRuntime.gemini-32r" "$APP_BIN"
INSTALLED_SHA=$(shasum -a 256 "$APP_BIN" | awk '{print $1}')
echo "Installed 32r -> $APP_BIN"
echo "BUILD_BIN_SHA256=$ACTUAL_BUILD_SHA"
echo "INSTALLED_BIN_SHA256=$INSTALLED_SHA"

run_arm() {
  local tag="$1"
  local autopress="$2"
  local vm_ow="$3"
  local login_ev="$4"
  local tex_ref="$5"
  local TS
  TS=$(date +%Y%m%d-%H%M%S)
  local BK="/Users/DAG294/my-ps5-emu-backups/gemini-32r-${tag}-${TS}"
  mkdir -p "$BK/run"
  rm -f /tmp/wolv-cur-ui-f950.ppm
  local LAUNCH_ENV="PS5_CLEAR_714C6C=1 PS5_PAD_AUTOPRESS=${autopress} PS5_VM_RESERVE_OVERWRITE=${vm_ow} PS5_USER_LOGIN_EVENT=${login_ev} PS5_TEX_FORCE_REFRESH=${tex_ref} PS5_HLE_ERR_LOG=1 PS5_TEX3D_ENABLE=1(default) PS5_TEX_RESIDENT_MIPS=1(default) PS5_TEX_RETRY_NIL=1(default) PS5_AUDIO_OUT=1 PS5_LEAD1_WRITEBACK=0 PS5_MUBUF_ATOMICS=1 PS5_MIMG_ATOMICS=0 PS5_INDIRECT_CAP=65536 PS5_SKIP_DRAW_PS=0x71d0ed1f00"
  {
    echo "label=gemini-32r"
    echo "tag=$tag"
    echo "timestamp=$(date)"
    echo "BUILD_BIN_SHA256=$ACTUAL_BUILD_SHA"
    echo "INSTALLED_BIN_SHA256=$INSTALLED_SHA"
    echo "LAUNCH_ENV=$LAUNCH_ENV"
  } > "$BK/run/provenance.txt"

  echo "================================================================"
  echo "=== 32r ARM: ${tag} (180s, PS5_CLEAR_714C6C=1) ==="
  cat "$BK/run/provenance.txt"
  echo "================================================================"

  bash /Users/DAG294/grokie-tools/run.sh "$BK/run" 180000 \
    PS5_CLEAR_714C6C=1 \
    PS5_PAD_AUTOPRESS="${autopress}" \
    PS5_VM_RESERVE_OVERWRITE="${vm_ow}" \
    PS5_USER_LOGIN_EVENT="${login_ev}" \
    PS5_TEX_FORCE_REFRESH="${tex_ref}" \
    PS5_HLE_ERR_LOG=1 \
    PS5_AUDIO_OUT=1 \
    PS5_LEAD1_WRITEBACK=0 \
    PS5_MUBUF_ATOMICS=1 \
    PS5_MIMG_ATOMICS=0 \
    PS5_INDIRECT_CAP=65536 \
    PS5_SKIP_DRAW_PS=0x71d0ed1f00

  while [ ! -f "$BK/run/end.txt" ]; do sleep 2; done
  if [ -f "/tmp/wolv-cur-ui-f950.ppm" ]; then
    sips -s format png "/tmp/wolv-cur-ui-f950.ppm" --out "$BK/run/cur-ui-f950.png" >/dev/null 2>&1 || true
    rm -f "/tmp/wolv-cur-ui-f950.ppm"
  fi

  echo "=== 32r SUMMARY [${tag}] ($BK/run) ==="
  echo "--- PROGRESS ---"
  grep '\[PROGRESS\]' "$BK/run/console.log" | tail -n 2
  echo "--- FLIP-FREEZE / WATCHDOG ---"
  grep -E '\[flip-freeze\]|\[gpu-watchdog\]' "$BK/run/console.log" | head -n 6 || echo "(no freeze/errors)"
  echo "--- COMPOSITE FULL-IMAGE STATS (tex0 HDR + tex7 UI + img0) ---"
  grep -E '\[comp-f950-full\]|\[layer-714c6c\]' "$BK/run/console.log" | tail -n 36 || echo "(none)"
  echo "--- POST-f850 SUBTITLE / CARD TEXTURES ---"
  grep '\[ui-sub-tex\]' "$BK/run/console.log" | head -n 24 || echo "(none)"
  echo "--- HLE ENOMEM / LOGIN ---"
  grep -E '\[hle-enomem\]|\[user-login\]|\[hle-err-census' "$BK/run/console.log" | head -n 24 || echo "(none)"
  echo "DONE 32r [${tag}]: $BK/run"
  sleep 2
}

run_arm "title_park" "0x4000,75000,600000,400" "0" "0" "0"
run_arm "prologue_switches" "0x4000,75000,4000,400" "1" "1" "1"
