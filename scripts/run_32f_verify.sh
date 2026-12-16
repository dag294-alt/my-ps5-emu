#!/usr/bin/env bash
set -euo pipefail

# Iteration 32f verification (Claude Round 73 — 4 x 100 s paired runs):
# - pair1-3d0: PS5_TEX3D_ENABLE=0 PS5_TEX7_REFRESH_SUBRECT=0
# - pair1-3d1: PS5_TEX3D_ENABLE=1 PS5_TEX7_REFRESH_SUBRECT=1
# - pair2-3d0: PS5_TEX3D_ENABLE=0 PS5_TEX7_REFRESH_SUBRECT=1
# - pair2-3d1: PS5_TEX3D_ENABLE=1 PS5_TEX7_REFRESH_SUBRECT=0
# All 4 runs have PS5_TEX_RETRY_NIL=1 (default ON) + nil-cache census, tex7 parent-vs-copy stats,
# subrect refresh/writer logs, and 3D LUT writer + per-slice nonzero counts.
# Usage: bash /Users/DAG294/my-ps5-emu/scripts/run_32f_verify.sh
MANIFEST="/Users/DAG294/my-ps5-emu/build/bbcpu-release/build_manifest.txt"
BUILD_BIN="/Users/DAG294/my-ps5-emu/build/bbcpu-release/src/app/my_ps5_emu"
APP_BIN="/Users/DAG294/my-ps5-emu/build/games/Marvel's Wolverine.app/Contents/MacOS/GameRuntime"

MANIFEST_LABEL=$(grep '^label=' "$MANIFEST" | head -1 | cut -d= -f2-)
MANIFEST_SHA=$(grep '^sha256=' "$MANIFEST" | head -1 | cut -d= -f2-)
ACTUAL_BUILD_SHA=$(shasum -a 256 "$BUILD_BIN" | awk '{print $1}')

if [ "$MANIFEST_LABEL" != "gemini-32f" ] || [ "$ACTUAL_BUILD_SHA" != "$MANIFEST_SHA" ]; then
  echo "ERROR: Manifest mismatch (expected gemini-32f, got $MANIFEST_LABEL)" >&2
  exit 3
fi
echo "Verified build manifest: label=$MANIFEST_LABEL sha256=$ACTUAL_BUILD_SHA"

ctest --test-dir /Users/DAG294/my-ps5-emu/build/bbcpu-release --output-on-failure

INSTALL_TS=$(date +%Y%m%d-%H%M%S)
INSTALL_BK="/Users/DAG294/my-ps5-emu-backups/gemini-32f-install-${INSTALL_TS}"
mkdir -p "$INSTALL_BK"
cp "$BUILD_BIN" "$INSTALL_BK/GameRuntime.gemini-32f"
codesign --force --sign - "$INSTALL_BK/GameRuntime.gemini-32f"
rm -f "$APP_BIN"
cp "$INSTALL_BK/GameRuntime.gemini-32f" "$APP_BIN"
cmp "$INSTALL_BK/GameRuntime.gemini-32f" "$APP_BIN"
INSTALLED_SHA=$(shasum -a 256 "$APP_BIN" | awk '{print $1}')
echo "Installed 32f -> $APP_BIN"
echo "BUILD_BIN_SHA256=$ACTUAL_BUILD_SHA"
echo "INSTALLED_BIN_SHA256=$INSTALLED_SHA"

run_arm() {
  local tag="$1"
  shift
  local TS
  TS=$(date +%Y%m%d-%H%M%S)
  local BK="/Users/DAG294/my-ps5-emu-backups/gemini-32f-${tag}-${TS}"
  mkdir -p "$BK/run"

  local EXTRA_ENV="$*"
  local LAUNCH_ENV="${EXTRA_ENV} PS5_TEX_RETRY_NIL=1 PS5_AUDIO_OUT=1 PS5_LEAD1_WRITEBACK=0 PS5_MUBUF_ATOMICS=1 PS5_MIMG_ATOMICS=0 PS5_INDIRECT_CAP=65536 PS5_SKIP_DRAW_PS=0x71d0ed1f00"
  {
    echo "label=gemini-32f"
    echo "tag=$tag"
    echo "timestamp=$(date)"
    echo "BUILD_BIN_SHA256=$ACTUAL_BUILD_SHA"
    echo "INSTALLED_BIN_SHA256=$INSTALLED_SHA"
    echo "LAUNCH_ENV=$LAUNCH_ENV"
  } > "$BK/run/provenance.txt"

  echo "================================================================"
  echo "=== 32f ARM: ${tag} (100s, ${EXTRA_ENV}) ==="
  cat "$BK/run/provenance.txt"
  echo "================================================================"

  bash /Users/DAG294/grokie-tools/run.sh "$BK/run" 100000 \
    "$@" \
    PS5_TEX_RETRY_NIL=1 \
    PS5_AUDIO_OUT=1 \
    PS5_LEAD1_WRITEBACK=0 \
    PS5_MUBUF_ATOMICS=1 \
    PS5_MIMG_ATOMICS=0 \
    PS5_INDIRECT_CAP=65536 \
    PS5_SKIP_DRAW_PS=0x71d0ed1f00

  while [ ! -f "$BK/run/end.txt" ]; do sleep 2; done

  echo "=== 32f SUMMARY [${tag}] ($BK/run) ==="
  echo "--- PROGRESS ---"
  grep '\[PROGRESS\]' "$BK/run/console.log" | tail -n 2
  echo "--- FLIP-FREEZE ---"
  grep -E '\[flip-freeze\]|\[gpu-watchdog\]' "$BK/run/console.log" | head -n 6 || echo "(no freeze/errors)"
  echo "--- COMPOSITE f812 & f950 (parent vs subrect, tex3/tex7/tex9, nil-census) ---"
  grep -E '\[comp-f950-full\]|\[comp-f950-tex3\]|\[comp-f950-tex7\]|\[comp-f950-tex9\]|\[comp-f950-nil-census\]' "$BK/run/console.log" | head -n 40 || echo "(none)"
  echo "--- 3D LUT (0x717ffa0000 writers + per-slice nonzero counts) ---"
  grep -E '\[lut-writer\]|\[comp-f950-lut3d\]' "$BK/run/console.log" | head -n 24 || echo "(none)"
  echo "--- tex7 (0x714c6c0000 subrect refresh + CS/draw writers) ---"
  grep -E '\[subrect-714\]|\[ui714-writers\]|\[ui-950\]' "$BK/run/console.log" | head -n 30 || echo "(none)"
  echo "DONE 32f [${tag}]: $BK/run"
  sleep 2
}

run_arm "pair1-3d0" PS5_TEX3D_ENABLE=0 PS5_TEX7_REFRESH_SUBRECT=0
run_arm "pair1-3d1" PS5_TEX3D_ENABLE=1 PS5_TEX7_REFRESH_SUBRECT=1
run_arm "pair2-3d0" PS5_TEX3D_ENABLE=0 PS5_TEX7_REFRESH_SUBRECT=1
run_arm "pair2-3d1" PS5_TEX3D_ENABLE=1 PS5_TEX7_REFRESH_SUBRECT=0
