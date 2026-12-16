#!/usr/bin/env bash
set -euo pipefail

# Iteration 33d verification (Claude Round 117 items 1-5):
# (1) Anchored draw census ([r117-draw]) into depth 0x7129ec0000 / RT0 0x713f230000 on arm frame + next frame,
#     with scissor bounds, DB_DEPTH_CONTROL (ze/zw/zf), direct/indirect counts, and per-draw BR64 depth delta ([r117-br64-z]).
# (2) Indirect zero-count tally ([r117-ind-args], [r117-ind-summary]) on anchor frame.
# (3) 3 reps (130 s each) to compare freezing vs passing runs on depth coverage & bottom-right coverage.
# (4) In-flight file reads / APR / AMM queues at arm frame ([r117-io], [r117-io-recent]).
# (5) Exact pass writing full-screen depth between seq=1 and seq=2 with its depth-write state.
# Usage: bash /Users/DAG294/my-ps5-emu/scripts/run_33d_verify.sh
MANIFEST="/Users/DAG294/my-ps5-emu/build/bbcpu-release/build_manifest.txt"
BUILD_BIN="/Users/DAG294/my-ps5-emu/build/bbcpu-release/src/app/my_ps5_emu"
APP_BIN="/Users/DAG294/my-ps5-emu/build/games/Marvel's Wolverine.app/Contents/MacOS/GameRuntime"

MANIFEST_LABEL=$(grep '^label=' "$MANIFEST" | head -1 | cut -d= -f2-)
MANIFEST_SHA=$(grep '^sha256=' "$MANIFEST" | head -1 | cut -d= -f2-)
ACTUAL_BUILD_SHA=$(shasum -a 256 "$BUILD_BIN" | awk '{print $1}')

if [ "$MANIFEST_LABEL" != "gemini-33d" ] || [ "$ACTUAL_BUILD_SHA" != "$MANIFEST_SHA" ]; then
  echo "ERROR: Manifest mismatch (expected gemini-33d, got $MANIFEST_LABEL)" >&2
  exit 3
fi
echo "Verified build manifest: label=$MANIFEST_LABEL sha256=$ACTUAL_BUILD_SHA"

ctest --test-dir /Users/DAG294/my-ps5-emu/build/bbcpu-release --output-on-failure

INSTALL_TS=$(date +%Y%m%d-%H%M%S)
INSTALL_BK="/Users/DAG294/my-ps5-emu-backups/gemini-33d-install-${INSTALL_TS}"
mkdir -p "$INSTALL_BK"
cp "$BUILD_BIN" "$INSTALL_BK/GameRuntime.gemini-33d"
codesign --force --sign - "$INSTALL_BK/GameRuntime.gemini-33d"
rm -f "$APP_BIN"
cp "$INSTALL_BK/GameRuntime.gemini-33d" "$APP_BIN"
cmp "$INSTALL_BK/GameRuntime.gemini-33d" "$APP_BIN"
INSTALLED_SHA=$(shasum -a 256 "$APP_BIN" | awk '{print $1}')
echo "Installed 33d -> $APP_BIN"
echo "BUILD_BIN_SHA256=$ACTUAL_BUILD_SHA"
echo "INSTALLED_BIN_SHA256=$INSTALLED_SHA"

LAUNCH_ENV="PS5_BINDLESS_ND_MAX_MB=512(default) PS5_CS_RT_RECREATE=1(default) PS5_TEX_FULL_HASH=1(default) PS5_BINDLESS_TEX=1 PS5_CLEAR_714C6C=1 PS5_PAD_AUTOPRESS=0x4000,85000,4000,400 PS5_VM_RESERVE_OVERWRITE=1 PS5_USER_LOGIN_EVENT=1 PS5_HLE_ERR_LOG=1 PS5_TEX3D_ENABLE=1(default) PS5_TEX_RESIDENT_MIPS=1(default) PS5_TEX_RETRY_NIL=1(default) PS5_AUDIO_OUT=1 PS5_LEAD1_WRITEBACK=0 PS5_MUBUF_ATOMICS=1 PS5_MIMG_ATOMICS=0 PS5_INDIRECT_CAP=65536 PS5_SKIP_DRAW_PS=0x71d0ed1f00"

for rep in 1 2 3; do
  TS=$(date +%Y%m%d-%H%M%S)
  BK="/Users/DAG294/my-ps5-emu-backups/gemini-33d-rep${rep}-${TS}"
  mkdir -p "$BK/run"
  {
    echo "label=gemini-33d"
    echo "tag=rep${rep}"
    echo "timestamp=$(date)"
    echo "BUILD_BIN_SHA256=$ACTUAL_BUILD_SHA"
    echo "INSTALLED_BIN_SHA256=$INSTALLED_SHA"
    echo "LAUNCH_ENV=$LAUNCH_ENV"
  } > "$BK/run/provenance.txt"

  echo "================================================================"
  echo "=== 33d REP ${rep}/3 (130s, Round 117 anchored draw/depth/IO census) ==="
  cat "$BK/run/provenance.txt"
  echo "================================================================"

  rm -f /tmp/wolv-32u-*.ppm /tmp/wolv-32v-hdr-*.ppm /tmp/wolv-32w-*.ppm
  bash /Users/DAG294/grokie-tools/run.sh "$BK/run" 130000 \
    PS5_BINDLESS_TEX=1 \
    PS5_CLEAR_714C6C=1 \
    PS5_PAD_AUTOPRESS=0x4000,85000,4000,400 \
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

  echo "=== 33d REP ${rep} SUMMARY ($BK/run) ==="
  echo "--- PROGRESS ---"
  grep '\[PROGRESS\]' "$BK/run/console.log" | tail -n 2
  echo "--- DEPTH & RT0 COVERAGE ---"
  grep '\[reproj-depth-cov\]' "$BK/run/console.log" || echo "(none)"
  echo "--- PRODUCER INPUT HOLE MAP ---"
  grep '\[reproj-in-map\]' "$BK/run/console.log" || echo "(none)"
  echo "--- (4) IN-FLIGHT FILE READS / APR / AMM AT ARM ---"
  grep -E '\[r117-io\]|\[r117-io-recent\]' "$BK/run/console.log" || echo "(none)"
  echo "--- (2) INDIRECT ZERO-COUNT SUMMARY ---"
  grep '\[r117-ind-summary\]' "$BK/run/console.log" || echo "(none)"
  echo "--- (5) DRAWS CHANGING BOTTOM-RIGHT 64x64 DEPTH ---"
  grep '\[r117-br64-z\]' "$BK/run/console.log" || echo "(none)"
  echo "--- (1) FIRST 40 ANCHORED DRAWS ---"
  grep '\[r117-draw\]' "$BK/run/console.log" | head -n 40 || echo "(none)"
  echo "--- (2) FIRST 40 INDIRECT ARG RECORDS ---"
  grep '\[r117-ind-args\]' "$BK/run/console.log" | head -n 40 || echo "(none)"
  echo "--- TYPE A SNAP & CHECK1-FRAME ---"
  grep -E '\[typea-reproj-snap\]|\[check1-frame\]' "$BK/run/console.log" | head -n 16 || echo "(none)"
  echo "DONE 33d rep${rep}: $BK/run"
done
