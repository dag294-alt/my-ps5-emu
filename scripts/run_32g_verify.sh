#!/usr/bin/env bash
set -euo pipefail

# Iteration 32g verification (Claude Round 75 — 2 x 100 s runs, 3D LUT ON in both):
# - arm1-diag:    PS5_TEX3D_ENABLE=1 PS5_TEX_RESIDENT_MIPS=0 (full UI target + 5 one-group CS + 7 nil-tex detail)
# - arm2-resmips: PS5_TEX3D_ENABLE=1 PS5_TEX_RESIDENT_MIPS=1 (build streamed textures from resident mips)
# Usage: bash /Users/DAG294/my-ps5-emu/scripts/run_32g_verify.sh
MANIFEST="/Users/DAG294/my-ps5-emu/build/bbcpu-release/build_manifest.txt"
BUILD_BIN="/Users/DAG294/my-ps5-emu/build/bbcpu-release/src/app/my_ps5_emu"
APP_BIN="/Users/DAG294/my-ps5-emu/build/games/Marvel's Wolverine.app/Contents/MacOS/GameRuntime"

MANIFEST_LABEL=$(grep '^label=' "$MANIFEST" | head -1 | cut -d= -f2-)
MANIFEST_SHA=$(grep '^sha256=' "$MANIFEST" | head -1 | cut -d= -f2-)
ACTUAL_BUILD_SHA=$(shasum -a 256 "$BUILD_BIN" | awk '{print $1}')

if [ "$MANIFEST_LABEL" != "gemini-32g" ] || [ "$ACTUAL_BUILD_SHA" != "$MANIFEST_SHA" ]; then
  echo "ERROR: Manifest mismatch (expected gemini-32g, got $MANIFEST_LABEL)" >&2
  exit 3
fi
echo "Verified build manifest: label=$MANIFEST_LABEL sha256=$ACTUAL_BUILD_SHA"

ctest --test-dir /Users/DAG294/my-ps5-emu/build/bbcpu-release --output-on-failure

INSTALL_TS=$(date +%Y%m%d-%H%M%S)
INSTALL_BK="/Users/DAG294/my-ps5-emu-backups/gemini-32g-install-${INSTALL_TS}"
mkdir -p "$INSTALL_BK"
cp "$BUILD_BIN" "$INSTALL_BK/GameRuntime.gemini-32g"
codesign --force --sign - "$INSTALL_BK/GameRuntime.gemini-32g"
rm -f "$APP_BIN"
cp "$INSTALL_BK/GameRuntime.gemini-32g" "$APP_BIN"
cmp "$INSTALL_BK/GameRuntime.gemini-32g" "$APP_BIN"
INSTALLED_SHA=$(shasum -a 256 "$APP_BIN" | awk '{print $1}')
echo "Installed 32g -> $APP_BIN"
echo "BUILD_BIN_SHA256=$ACTUAL_BUILD_SHA"
echo "INSTALLED_BIN_SHA256=$INSTALLED_SHA"

run_arm() {
  local tag="$1"
  shift
  local TS
  TS=$(date +%Y%m%d-%H%M%S)
  local BK="/Users/DAG294/my-ps5-emu-backups/gemini-32g-${tag}-${TS}"
  mkdir -p "$BK/run"

  local EXTRA_ENV="$*"
  local LAUNCH_ENV="${EXTRA_ENV} PS5_TEX_RETRY_NIL=1 PS5_AUDIO_OUT=1 PS5_LEAD1_WRITEBACK=0 PS5_MUBUF_ATOMICS=1 PS5_MIMG_ATOMICS=0 PS5_INDIRECT_CAP=65536 PS5_SKIP_DRAW_PS=0x71d0ed1f00"
  {
    echo "label=gemini-32g"
    echo "tag=$tag"
    echo "timestamp=$(date)"
    echo "BUILD_BIN_SHA256=$ACTUAL_BUILD_SHA"
    echo "INSTALLED_BIN_SHA256=$INSTALLED_SHA"
    echo "LAUNCH_ENV=$LAUNCH_ENV"
  } > "$BK/run/provenance.txt"

  echo "================================================================"
  echo "=== 32g ARM: ${tag} (100s, ${EXTRA_ENV}) ==="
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

  echo "=== 32g SUMMARY [${tag}] ($BK/run) ==="
  echo "--- PROGRESS ---"
  grep '\[PROGRESS\]' "$BK/run/console.log" | tail -n 2
  echo "--- FLIP-FREEZE ---"
  grep -E '\[flip-freeze\]|\[gpu-watchdog\]' "$BK/run/console.log" | head -n 6 || echo "(no freeze/errors)"
  echo "--- ITEM 1: UI TARGET 0xb113060000 / s_ui_rt_addr STATS + CLEARS AT f812 ---"
  grep -E '\[comp-f950-full\]|\[ui-rt-f812\]' "$BK/run/console.log" | head -n 64 || echo "(none)"
  echo "--- ITEM 2: FIVE ONE-GROUP UI DISPATCHES AT f812 ---"
  grep -E '\[ui5-cs\]|\[ui5-cs-done\]' "$BK/run/console.log" | head -n 20 || echo "(none)"
  echo "--- ITEM 3: NIL TEXTURES + RESIDENT MIPS ---"
  grep -E '\[comp-f950-tex3\]|\[comp-f950-nil-census\]|\[nil-tex-detail\]|\[tex-resident-mip\]' "$BK/run/console.log" | head -n 48 || echo "(none)"
  echo "DONE 32g [${tag}]: $BK/run"
  sleep 2
}

run_arm "arm1-diag"    PS5_TEX3D_ENABLE=1 PS5_TEX_RESIDENT_MIPS=0
run_arm "arm2-resmips" PS5_TEX3D_ENABLE=1 PS5_TEX_RESIDENT_MIPS=1
