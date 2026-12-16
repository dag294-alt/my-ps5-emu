#!/usr/bin/env bash
set -euo pipefail

# Zero-rebuild pixel (1920,1080) register/CFG trace of Renoir UI PS (op=4, op=5, op=6 at f813)
# on the already-installed gemini-32i binary via existing PS5_PS_DEBUG_WORDS=befc031e.
# Usage: bash /Users/DAG294/my-ps5-emu/scripts/run_32i_psdbg.sh
MANIFEST="/Users/DAG294/my-ps5-emu/build/bbcpu-release/build_manifest.txt"
BUILD_BIN="/Users/DAG294/my-ps5-emu/build/bbcpu-release/src/app/my_ps5_emu"
APP_BIN="/Users/DAG294/my-ps5-emu/build/games/Marvel's Wolverine.app/Contents/MacOS/GameRuntime"

MANIFEST_LABEL=$(grep '^label=' "$MANIFEST" | head -1 | cut -d= -f2-)
MANIFEST_SHA=$(grep '^sha256=' "$MANIFEST" | head -1 | cut -d= -f2-)
ACTUAL_BUILD_SHA=$(shasum -a 256 "$BUILD_BIN" | awk '{print $1}')
INSTALLED_SHA=$(shasum -a 256 "$APP_BIN" | awk '{print $1}')

if [ "$MANIFEST_LABEL" != "gemini-32i" ] || [ "$ACTUAL_BUILD_SHA" != "$MANIFEST_SHA" ]; then
  echo "ERROR: Manifest mismatch (expected gemini-32i, got $MANIFEST_LABEL)" >&2
  exit 3
fi
echo "Verified build manifest: label=$MANIFEST_LABEL sha256=$ACTUAL_BUILD_SHA"
echo "INSTALLED_BIN_SHA256=$INSTALLED_SHA"

TS=$(date +%Y%m%d-%H%M%S)
BK="/Users/DAG294/my-ps5-emu-backups/gemini-32i-psdbg-${TS}"
mkdir -p "$BK/run"
LAUNCH_ENV="PS5_PS_DEBUG_WORDS=befc031e PS5_PS_DEBUG_FROM=812 PS5_PS_DEBUG_MAX=10 PS5_TEX3D_ENABLE=1(default) PS5_TEX_RESIDENT_MIPS=1(default) PS5_TEX_RETRY_NIL=1(default) PS5_AUDIO_OUT=1 PS5_LEAD1_WRITEBACK=0 PS5_MUBUF_ATOMICS=1 PS5_MIMG_ATOMICS=0 PS5_INDIRECT_CAP=65536 PS5_SKIP_DRAW_PS=0x71d0ed1f00"
{
  echo "label=gemini-32i-psdbg"
  echo "timestamp=$(date)"
  echo "BUILD_BIN_SHA256=$ACTUAL_BUILD_SHA"
  echo "INSTALLED_BIN_SHA256=$INSTALLED_SHA"
  echo "LAUNCH_ENV=$LAUNCH_ENV"
} > "$BK/run/provenance.txt"

echo "================================================================"
echo "=== 32i PS-DEBUG RUN (100s, op=4/5/6 pixel (1920,1080) trace) ==="
cat "$BK/run/provenance.txt"
echo "================================================================"

bash /Users/DAG294/grokie-tools/run.sh "$BK/run" 100000 \
  PS5_PS_DEBUG_WORDS=befc031e \
  PS5_PS_DEBUG_FROM=812 \
  PS5_PS_DEBUG_MAX=10 \
  PS5_AUDIO_OUT=1 \
  PS5_LEAD1_WRITEBACK=0 \
  PS5_MUBUF_ATOMICS=1 \
  PS5_MIMG_ATOMICS=0 \
  PS5_INDIRECT_CAP=65536 \
  PS5_SKIP_DRAW_PS=0x71d0ed1f00

while [ ! -f "$BK/run/end.txt" ]; do sleep 2; done

echo "=== 32i PS-DEBUG SUMMARY ($BK/run) ==="
echo "--- PROGRESS ---"
grep '\[PROGRESS\]' "$BK/run/console.log" | tail -n 2
echo "--- FLIP-FREEZE ---"
grep -E '\[flip-freeze\]|\[gpu-watchdog\]' "$BK/run/console.log" | head -n 6 || echo "(no freeze/errors)"
echo "--- PS-DEBUG PIXEL (1920,1080) TRACE ---"
grep -E '\[ps-debug-pso\]|\[ps-debug\]' "$BK/run/console.log" | head -n 96 || echo "(none)"
echo "DONE 32i-psdbg: $BK/run"
