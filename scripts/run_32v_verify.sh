#!/usr/bin/env bash
set -euo pipefail

# Iteration 32v verification (Claude Round 100 + Round 101 + 32u follow-through):
# - General macOS keyboard -> DualSense pad input in GameLauncher window (Round 101):
#   Enter/K=Cross, Esc/L=Circle, J=Square, I=Triangle, Arrows=D-pad, WASD=Left Stick,
#   Q/E=L1/R1, Z/C=L2/R2, Tab=Options. Override via PS5_KEYMAP or PS5_KEYMAP_FILE.
# - PS5 accessibility/screen-reader params 208/210 default to 0 (OFF) on a stock PS5
#   (PS5_SYS_ACCESSIBILITY_ON=1 restores 1 for A/B).
# - Round 100(a): full HLE + generic-stub NID delta from prompt to freeze/clean+5s.
# - Round 100(b): [mod-load-fail] names the 3 sceKernelLoadStartModule ENOENT modules.
# - Round 100(c,d) + 101: [typeb-flip-thread], [lbl-census], [lbl-pending], [cb-freeze-snap] at +5s/+10s.
# - Catch-all [hdr-flood-w] on IMG_WRITE and RT_WRITE targeting 0x716da40000 at f830/f850/f950.
# Usage: bash /Users/DAG294/my-ps5-emu/scripts/run_32v_verify.sh
MANIFEST="/Users/DAG294/my-ps5-emu/build/bbcpu-release/build_manifest.txt"
BUILD_BIN="/Users/DAG294/my-ps5-emu/build/bbcpu-release/src/app/my_ps5_emu"
APP_BIN="/Users/DAG294/my-ps5-emu/build/games/Marvel's Wolverine.app/Contents/MacOS/GameRuntime"

MANIFEST_LABEL=$(grep '^label=' "$MANIFEST" | head -1 | cut -d= -f2-)
MANIFEST_SHA=$(grep '^sha256=' "$MANIFEST" | head -1 | cut -d= -f2-)
ACTUAL_BUILD_SHA=$(shasum -a 256 "$BUILD_BIN" | awk '{print $1}')

if [ "$MANIFEST_LABEL" != "gemini-32v" ] || [ "$ACTUAL_BUILD_SHA" != "$MANIFEST_SHA" ]; then
  echo "ERROR: Manifest mismatch (expected gemini-32v, got $MANIFEST_LABEL)" >&2
  exit 3
fi
echo "Verified build manifest: label=$MANIFEST_LABEL sha256=$ACTUAL_BUILD_SHA"

ctest --test-dir /Users/DAG294/my-ps5-emu/build/bbcpu-release --output-on-failure

INSTALL_TS=$(date +%Y%m%d-%H%M%S)
INSTALL_BK="/Users/DAG294/my-ps5-emu-backups/gemini-32v-install-${INSTALL_TS}"
mkdir -p "$INSTALL_BK"
cp "$BUILD_BIN" "$INSTALL_BK/GameRuntime.gemini-32v"
codesign --force --sign - "$INSTALL_BK/GameRuntime.gemini-32v"
rm -f "$APP_BIN"
cp "$INSTALL_BK/GameRuntime.gemini-32v" "$APP_BIN"
cmp "$INSTALL_BK/GameRuntime.gemini-32v" "$APP_BIN"
INSTALLED_SHA=$(shasum -a 256 "$APP_BIN" | awk '{print $1}')
echo "Installed 32v -> $APP_BIN"
echo "BUILD_BIN_SHA256=$ACTUAL_BUILD_SHA"
echo "INSTALLED_BIN_SHA256=$INSTALLED_SHA"

run_arm() {
  local tag="$1"
  local acc_on="$2"
  local autopress="$3"
  local TS
  TS=$(date +%Y%m%d-%H%M%S)
  local BK="/Users/DAG294/my-ps5-emu-backups/gemini-32v-${tag}-${TS}"
  mkdir -p "$BK/run"
  local LAUNCH_ENV="PS5_BINDLESS_TEX=1 PS5_CLEAR_714C6C=1 PS5_SYS_ACCESSIBILITY_ON=${acc_on} PS5_LABEL_CENSUS=1 PS5_PAD_AUTOPRESS=${autopress} PS5_VM_RESERVE_OVERWRITE=1 PS5_USER_LOGIN_EVENT=1 PS5_HLE_ERR_LOG=1 PS5_TEX3D_ENABLE=1(default) PS5_TEX_RESIDENT_MIPS=1(default) PS5_TEX_RETRY_NIL=1(default) PS5_AUDIO_OUT=1 PS5_LEAD1_WRITEBACK=0 PS5_MUBUF_ATOMICS=1 PS5_MIMG_ATOMICS=0 PS5_INDIRECT_CAP=65536 PS5_SKIP_DRAW_PS=0x71d0ed1f00"
  {
    echo "label=gemini-32v"
    echo "tag=$tag"
    echo "timestamp=$(date)"
    echo "BUILD_BIN_SHA256=$ACTUAL_BUILD_SHA"
    echo "INSTALLED_BIN_SHA256=$INSTALLED_SHA"
    echo "LAUNCH_ENV=$LAUNCH_ENV"
  } > "$BK/run/provenance.txt"

  echo "================================================================"
  echo "=== 32v ARM: ${tag} (180s, acc_on=${acc_on}, keyboard input live) ==="
  cat "$BK/run/provenance.txt"
  echo "================================================================"

  rm -f /tmp/wolv-32u-*.ppm /tmp/wolv-32v-hdr-*.ppm /tmp/wolv-prompt-nid-delta.txt
  bash /Users/DAG294/grokie-tools/run.sh "$BK/run" 180000 \
    PS5_BINDLESS_TEX=1 \
    PS5_CLEAR_714C6C=1 \
    PS5_SYS_ACCESSIBILITY_ON="${acc_on}" \
    PS5_LABEL_CENSUS=1 \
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

  [ -f /tmp/wolv-prompt-nid-delta.txt ] && mv /tmp/wolv-prompt-nid-delta.txt "$BK/run/wolv-prompt-nid-delta.txt"
  for ppm in /tmp/wolv-32u-*.ppm /tmp/wolv-32v-hdr-*.ppm; do
    [ -f "$ppm" ] || continue
    base=$(basename "$ppm" .ppm)
    mv "$ppm" "$BK/run/${base}.ppm"
    sips -s format png "$BK/run/${base}.ppm" --out "$BK/run/${base}.png" >/dev/null 2>&1 || true
  done

  echo "=== 32v SUMMARY [${tag}] ($BK/run) ==="
  echo "--- PROGRESS ---"
  grep '\[PROGRESS\]' "$BK/run/console.log" | tail -n 2
  echo "--- KEYBOARD INPUT ---"
  grep '\[kbd-pad\]' "$BK/run/console.log" | head -n 20 || echo "(no key presses)"
  echo "--- FLIP-FREEZE / TYPE B FLIP THREAD / LABEL CENSUS / CB COUNTS ---"
  grep -E '\[flip-freeze\]|\[typeb-flip-thread\]|\[lbl-census|\[lbl-miss|\[lbl-pending|\[cb-freeze-snap|\[gpu-watchdog\]' "$BK/run/console.log" | head -n 30 || echo "(no freeze/errors)"
  echo "--- (b) MODULE LOAD FAILURES ---"
  grep '\[mod-load-fail\]' "$BK/run/console.log" | head -n 16 || echo "(none)"
  echo "--- SYSTEM-SETTING / ACCESSIBILITY QUERIES ---"
  grep '\[sys-param\]' "$BK/run/console.log" | head -n 20 || echo "(none)"
  echo "--- CS404200 LAYERS ---"
  grep '\[cs404200-layers\]' "$BK/run/console.log" | head -n 16 || echo "(none)"
  echo "--- COMPOSITE FULL-IMAGE STATS & DUMPS ---"
  grep -E '\[comp-f950-full\]|\[comp-32u-dump\]' "$BK/run/console.log" | tail -n 28 || echo "(none)"
  echo "--- HDR FLOOD WRITERS & PER-PASS STATS/DUMPS (Round 103/104) ---"
  grep -E '\[hdr-flood-w\]|\[hdr-pass-stat\]' "$BK/run/console.log" | head -n 48 || echo "(none)"
  echo "--- PROMPT NID DELTA ---"
  grep '\[prompt-nid-delta\]' "$BK/run/console.log" || echo "(none)"
  echo "DONE 32v [${tag}]: $BK/run"
  sleep 2
}

run_arm "acc_off_title" "0" "0x4000,85000,4000,400"
run_arm "acc_on_control" "1" "0x4000,85000,600000,400"
