#!/usr/bin/env bash
set -euo pipefail

# Iteration 32e verification (Round 71 — 3 one-variable arms + combined tex7+3d arm, 100 s each):
# - arm1-tex7:    PS5_TEX7_TRANSPARENT=1 (1x1 transparent tex7 override)
# - arm2-tex3:    PS5_TEX3_WHITE=1       (1x1 opaque white tex3 placeholder)
# - arm3-tex9-3d: PS5_TEX3D_ENABLE=1     (general 3D type-10 textures/UAVs + 3D MSL)
# - arm4-tex7-3d: PS5_TEX7_TRANSPARENT=1 PS5_TEX3D_ENABLE=1
# Usage: bash /Users/DAG294/my-ps5-emu/scripts/run_32e_verify.sh
MANIFEST="/Users/DAG294/my-ps5-emu/build/bbcpu-release/build_manifest.txt"
BUILD_BIN="/Users/DAG294/my-ps5-emu/build/bbcpu-release/src/app/my_ps5_emu"
APP_BIN="/Users/DAG294/my-ps5-emu/build/games/Marvel's Wolverine.app/Contents/MacOS/GameRuntime"

MANIFEST_LABEL=$(grep '^label=' "$MANIFEST" | head -1 | cut -d= -f2-)
MANIFEST_SHA=$(grep '^sha256=' "$MANIFEST" | head -1 | cut -d= -f2-)
ACTUAL_BUILD_SHA=$(shasum -a 256 "$BUILD_BIN" | awk '{print $1}')

if [ "$MANIFEST_LABEL" != "gemini-32e" ] || [ "$ACTUAL_BUILD_SHA" != "$MANIFEST_SHA" ]; then
  echo "ERROR: Manifest mismatch (expected gemini-32e, got $MANIFEST_LABEL)" >&2
  exit 3
fi
echo "Verified build manifest: label=$MANIFEST_LABEL sha256=$ACTUAL_BUILD_SHA"

ctest --test-dir /Users/DAG294/my-ps5-emu/build/bbcpu-release --output-on-failure

INSTALL_TS=$(date +%Y%m%d-%H%M%S)
INSTALL_BK="/Users/DAG294/my-ps5-emu-backups/gemini-32e-install-${INSTALL_TS}"
mkdir -p "$INSTALL_BK"
cp "$BUILD_BIN" "$INSTALL_BK/GameRuntime.gemini-32e"
codesign --force --sign - "$INSTALL_BK/GameRuntime.gemini-32e"
rm -f "$APP_BIN"
cp "$INSTALL_BK/GameRuntime.gemini-32e" "$APP_BIN"
cmp "$INSTALL_BK/GameRuntime.gemini-32e" "$APP_BIN"
INSTALLED_SHA=$(shasum -a 256 "$APP_BIN" | awk '{print $1}')
echo "Installed 32e -> $APP_BIN"
echo "BUILD_BIN_SHA256=$ACTUAL_BUILD_SHA"
echo "INSTALLED_BIN_SHA256=$INSTALLED_SHA"

run_arm() {
  local tag="$1"
  shift
  local TS
  TS=$(date +%Y%m%d-%H%M%S)
  local BK="/Users/DAG294/my-ps5-emu-backups/gemini-32e-${tag}-${TS}"
  mkdir -p "$BK/run"

  local EXTRA_ENV="$*"
  local LAUNCH_ENV="${EXTRA_ENV} PS5_AUDIO_OUT=1 PS5_LEAD1_WRITEBACK=0 PS5_MUBUF_ATOMICS=1 PS5_MIMG_ATOMICS=0 PS5_INDIRECT_CAP=65536 PS5_SKIP_DRAW_PS=0x71d0ed1f00"
  {
    echo "label=gemini-32e"
    echo "tag=$tag"
    echo "timestamp=$(date)"
    echo "BUILD_BIN_SHA256=$ACTUAL_BUILD_SHA"
    echo "INSTALLED_BIN_SHA256=$INSTALLED_SHA"
    echo "LAUNCH_ENV=$LAUNCH_ENV"
  } > "$BK/run/provenance.txt"

  echo "================================================================"
  echo "=== 32e ARM: ${tag} (100s, ${EXTRA_ENV}) ==="
  cat "$BK/run/provenance.txt"
  echo "================================================================"

  bash /Users/DAG294/grokie-tools/run.sh "$BK/run" 100000 \
    "$@" \
    PS5_AUDIO_OUT=1 \
    PS5_LEAD1_WRITEBACK=0 \
    PS5_MUBUF_ATOMICS=1 \
    PS5_MIMG_ATOMICS=0 \
    PS5_INDIRECT_CAP=65536 \
    PS5_SKIP_DRAW_PS=0x71d0ed1f00

  while [ ! -f "$BK/run/end.txt" ]; do sleep 2; done

  echo "=== 32e SUMMARY [${tag}] ($BK/run) ==="
  echo "--- PROGRESS ---"
  grep '\[PROGRESS\]' "$BK/run/console.log" | tail -n 2
  echo "--- FLIP-FREEZE ---"
  grep -E '\[flip-freeze\]|\[gpu-watchdog\]' "$BK/run/console.log" | head -n 6 || echo "(no freeze/errors)"
  echo "--- COMPOSITE f812 & f950 (whole-image stats + tex3/tex7/tex9 diagnostics) ---"
  grep -E '\[comp-f950-tex3\]|\[comp-f950-tex7\]|\[comp-f950-tex9\]|\[comp-f950-full\]' "$BK/run/console.log" | head -n 32 || echo "(none)"
  echo "DONE 32e [${tag}]: $BK/run"
  sleep 2
}

run_arm "arm1-tex7"    PS5_TEX7_TRANSPARENT=1
run_arm "arm2-tex3"    PS5_TEX3_WHITE=1
run_arm "arm3-tex9-3d" PS5_TEX3D_ENABLE=1
run_arm "arm4-tex7-3d" PS5_TEX7_TRANSPARENT=1 PS5_TEX3D_ENABLE=1
