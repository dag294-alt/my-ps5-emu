#!/usr/bin/env bash
set -euo pipefail

# Iteration 32u verification (Claude Round 97 items 1-4):
# - Raises kMaxBindlessTextures from 512 -> 16384 with incremental O(1) descriptor diffing so
#   cs:0x71d0404200's layer indices (9640 prev Screen Reader prompt + 13357..13400 cur title)
#   actually resolve in g_btex[] instead of falling out-of-bounds to dummy transparent!
# - Fixes [cs404200-layers] logger cap (32768) to print T# addr, raw words, decoded base & dims.
# - Logs [hdr-flood-w] for PS & CS writers targeting HDR tex0 (0x716da40000) at f850.
# - All 3 arms run with PS5_BINDLESS_TEX=1 + PS5_VM_RESERVE_OVERWRITE=1 + PS5_USER_LOGIN_EVENT=1:
#   (1) title_clear_on:   PS5_CLEAR_714C6C=1, single X press at 85s (park on title screen)
#   (2) title_clear_off:  PS5_CLEAR_714C6C=0, single X press at 85s (Round 97 item 1 control)
#   (3) prologue_clear_on: PS5_CLEAR_714C6C=1, repeated X presses from 85s
# Usage: bash /Users/DAG294/my-ps5-emu/scripts/run_32u_verify.sh
MANIFEST="/Users/DAG294/my-ps5-emu/build/bbcpu-release/build_manifest.txt"
BUILD_BIN="/Users/DAG294/my-ps5-emu/build/bbcpu-release/src/app/my_ps5_emu"
APP_BIN="/Users/DAG294/my-ps5-emu/build/games/Marvel's Wolverine.app/Contents/MacOS/GameRuntime"

MANIFEST_LABEL=$(grep '^label=' "$MANIFEST" | head -1 | cut -d= -f2-)
MANIFEST_SHA=$(grep '^sha256=' "$MANIFEST" | head -1 | cut -d= -f2-)
ACTUAL_BUILD_SHA=$(shasum -a 256 "$BUILD_BIN" | awk '{print $1}')

if [ "$MANIFEST_LABEL" != "gemini-32u" ] || [ "$ACTUAL_BUILD_SHA" != "$MANIFEST_SHA" ]; then
  echo "ERROR: Manifest mismatch (expected gemini-32u, got $MANIFEST_LABEL)" >&2
  exit 3
fi
echo "Verified build manifest: label=$MANIFEST_LABEL sha256=$ACTUAL_BUILD_SHA"

ctest --test-dir /Users/DAG294/my-ps5-emu/build/bbcpu-release --output-on-failure

INSTALL_TS=$(date +%Y%m%d-%H%M%S)
INSTALL_BK="/Users/DAG294/my-ps5-emu-backups/gemini-32u-install-${INSTALL_TS}"
mkdir -p "$INSTALL_BK"
cp "$BUILD_BIN" "$INSTALL_BK/GameRuntime.gemini-32u"
codesign --force --sign - "$INSTALL_BK/GameRuntime.gemini-32u"
rm -f "$APP_BIN"
cp "$INSTALL_BK/GameRuntime.gemini-32u" "$APP_BIN"
cmp "$INSTALL_BK/GameRuntime.gemini-32u" "$APP_BIN"
INSTALLED_SHA=$(shasum -a 256 "$APP_BIN" | awk '{print $1}')
echo "Installed 32u -> $APP_BIN"
echo "BUILD_BIN_SHA256=$ACTUAL_BUILD_SHA"
echo "INSTALLED_BIN_SHA256=$INSTALLED_SHA"

run_arm() {
  local tag="$1"
  local clr714="$2"
  local autopress="$3"
  local TS
  TS=$(date +%Y%m%d-%H%M%S)
  local BK="/Users/DAG294/my-ps5-emu-backups/gemini-32u-${tag}-${TS}"
  mkdir -p "$BK/run"
  local LAUNCH_ENV="PS5_BINDLESS_TEX=1 PS5_CLEAR_714C6C=${clr714} PS5_PAD_AUTOPRESS=${autopress} PS5_VM_RESERVE_OVERWRITE=1 PS5_USER_LOGIN_EVENT=1 PS5_HLE_ERR_LOG=1 PS5_TEX3D_ENABLE=1(default) PS5_TEX_RESIDENT_MIPS=1(default) PS5_TEX_RETRY_NIL=1(default) PS5_AUDIO_OUT=1 PS5_LEAD1_WRITEBACK=0 PS5_MUBUF_ATOMICS=1 PS5_MIMG_ATOMICS=0 PS5_INDIRECT_CAP=65536 PS5_SKIP_DRAW_PS=0x71d0ed1f00"
  {
    echo "label=gemini-32u"
    echo "tag=$tag"
    echo "timestamp=$(date)"
    echo "BUILD_BIN_SHA256=$ACTUAL_BUILD_SHA"
    echo "INSTALLED_BIN_SHA256=$INSTALLED_SHA"
    echo "LAUNCH_ENV=$LAUNCH_ENV"
  } > "$BK/run/provenance.txt"

  echo "================================================================"
  echo "=== 32u ARM: ${tag} (180s, 16K bindless + clear714=${clr714}) ==="
  cat "$BK/run/provenance.txt"
  echo "================================================================"

  rm -f /tmp/wolv-32u-*.ppm
  bash /Users/DAG294/grokie-tools/run.sh "$BK/run" 180000 \
    PS5_BINDLESS_TEX=1 \
    PS5_CLEAR_714C6C="${clr714}" \
    PS5_PAD_AUTOPRESS="${autopress}" \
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

  for ppm in /tmp/wolv-32u-*.ppm; do
    [ -f "$ppm" ] || continue
    base=$(basename "$ppm" .ppm)
    mv "$ppm" "$BK/run/${base}.ppm"
    sips -s format png "$BK/run/${base}.ppm" --out "$BK/run/${base}.png" >/dev/null 2>&1 || true
  done

  echo "=== 32u SUMMARY [${tag}] ($BK/run) ==="
  echo "--- PROGRESS ---"
  grep '\[PROGRESS\]' "$BK/run/console.log" | tail -n 2
  echo "--- FLIP-FREEZE / TYPE B FLIP THREAD (+5s/+10s) ---"
  grep -E '\[flip-freeze\]|\[typeb-flip-thread\]|\[gpu-watchdog\]' "$BK/run/console.log" | head -n 14 || echo "(no freeze/errors)"
  echo "--- (1) COMPOSITE FULL-IMAGE STATS & DUMPS (2l0 / 2l3 / postx) ---"
  grep -E '\[comp-f950-full\]|\[comp-32u-dump\]' "$BK/run/console.log" | tail -n 36 || echo "(none)"
  echo "--- (2) CS404200 16K BINDLESS LAYERS ---"
  grep -E '\[cs404200-layers\]|\[bindless-tex\]' "$BK/run/console.log" | head -n 28 || echo "(none)"
  echo "--- (3) PROMPT-TO-FREEZE AUDIO/ACCESSIBILITY/SYSTEM HLE CALLS ---"
  grep -E '\[prompt-active\]|\[prompt-audio-hle\]' "$BK/run/console.log" | head -n 32 || echo "(none)"
  echo "--- (4) SYSTEM-SETTING / ACCESSIBILITY QUERIES ---"
  grep '\[sys-param\]' "$BK/run/console.log" | head -n 32 || echo "(none)"
  echo "--- (5) HDR FLOOD WRITERS AT f830/f850/post-X ---"
  grep '\[hdr-flood-w\]' "$BK/run/console.log" | head -n 28 || echo "(none)"
  echo "DONE 32u [${tag}]: $BK/run"
  sleep 2
}

run_arm "title_clear_on" "1" "0x4000,85000,600000,400"
run_arm "title_clear_off" "0" "0x4000,85000,600000,400"
run_arm "prologue_clear_on" "1" "0x4000,85000,4000,400"
