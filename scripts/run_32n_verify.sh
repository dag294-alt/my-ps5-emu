#!/usr/bin/env bash
set -euo pipefail

# Iteration 32n verification (3 x 160 s runs — Claude Round 85 items 1 & 2 + Round 87 decisive UI-thread wait check):
# - Logs EVERY 4K UI RT draw + center pixel across f800..f1000 ([ui4k-draw], [ui4k-after]).
# - Logs EVERY CS404200 dispatch per flip across f805..f835 ([ui-rt-404200]) + any other CS reading either 4K UI RT ([ui-rt-reader]).
# - Identifies the exact guest thread submitting 4K UI draws ([ui4k-thr]) and captures its wait state,
#   10-deep m3: call chain, polled *a0 memory, mutex owner, HLE call histogram, poll ring, and full kernel
#   sync dump (semaphores/eventflags/blocked waits) at t+5s and t+10s after the title batch.
# Usage: bash /Users/DAG294/my-ps5-emu/scripts/run_32n_verify.sh
MANIFEST="/Users/DAG294/my-ps5-emu/build/bbcpu-release/build_manifest.txt"
BUILD_BIN="/Users/DAG294/my-ps5-emu/build/bbcpu-release/src/app/my_ps5_emu"
APP_BIN="/Users/DAG294/my-ps5-emu/build/games/Marvel's Wolverine.app/Contents/MacOS/GameRuntime"

MANIFEST_LABEL=$(grep '^label=' "$MANIFEST" | head -1 | cut -d= -f2-)
MANIFEST_SHA=$(grep '^sha256=' "$MANIFEST" | head -1 | cut -d= -f2-)
ACTUAL_BUILD_SHA=$(shasum -a 256 "$BUILD_BIN" | awk '{print $1}')

if [ "$MANIFEST_LABEL" != "gemini-32n" ] || [ "$ACTUAL_BUILD_SHA" != "$MANIFEST_SHA" ]; then
  echo "ERROR: Manifest mismatch (expected gemini-32n, got $MANIFEST_LABEL)" >&2
  exit 3
fi
echo "Verified build manifest: label=$MANIFEST_LABEL sha256=$ACTUAL_BUILD_SHA"

ctest --test-dir /Users/DAG294/my-ps5-emu/build/bbcpu-release --output-on-failure

INSTALL_TS=$(date +%Y%m%d-%H%M%S)
INSTALL_BK="/Users/DAG294/my-ps5-emu-backups/gemini-32n-install-${INSTALL_TS}"
mkdir -p "$INSTALL_BK"
cp "$BUILD_BIN" "$INSTALL_BK/GameRuntime.gemini-32n"
codesign --force --sign - "$INSTALL_BK/GameRuntime.gemini-32n"
rm -f "$APP_BIN"
cp "$INSTALL_BK/GameRuntime.gemini-32n" "$APP_BIN"
cmp "$INSTALL_BK/GameRuntime.gemini-32n" "$APP_BIN"
INSTALLED_SHA=$(shasum -a 256 "$APP_BIN" | awk '{print $1}')
echo "Installed 32n -> $APP_BIN"
echo "BUILD_BIN_SHA256=$ACTUAL_BUILD_SHA"
echo "INSTALLED_BIN_SHA256=$INSTALLED_SHA"

run_rep() {
  local tag="$1"
  local TS
  TS=$(date +%Y%m%d-%H%M%S)
  local BK="/Users/DAG294/my-ps5-emu-backups/gemini-32n-${tag}-${TS}"
  mkdir -p "$BK/run"
  rm -f /tmp/ui-thread-diag-t5.txt /tmp/ui-thread-diag-t10.txt
  local LAUNCH_ENV="PS5_UI_THREAD_DIAG=1 PS5_SYNC_COUNTERS=1 PS5_TEX3D_ENABLE=1(default) PS5_TEX_RESIDENT_MIPS=1(default) PS5_TEX_RETRY_NIL=1(default) PS5_AUDIO_OUT=1 PS5_LEAD1_WRITEBACK=0 PS5_MUBUF_ATOMICS=1 PS5_MIMG_ATOMICS=0 PS5_INDIRECT_CAP=65536 PS5_SKIP_DRAW_PS=0x71d0ed1f00"
  {
    echo "label=gemini-32n"
    echo "tag=$tag"
    echo "timestamp=$(date)"
    echo "BUILD_BIN_SHA256=$ACTUAL_BUILD_SHA"
    echo "INSTALLED_BIN_SHA256=$INSTALLED_SHA"
    echo "LAUNCH_ENV=$LAUNCH_ENV"
  } > "$BK/run/provenance.txt"

  echo "================================================================"
  echo "=== 32n RUN: ${tag} (160s, UI thread wait + all 4K UI draws) ==="
  cat "$BK/run/provenance.txt"
  echo "================================================================"

  bash /Users/DAG294/grokie-tools/run.sh "$BK/run" 160000 \
    PS5_UI_THREAD_DIAG=1 \
    PS5_SYNC_COUNTERS=1 \
    PS5_AUDIO_OUT=1 \
    PS5_LEAD1_WRITEBACK=0 \
    PS5_MUBUF_ATOMICS=1 \
    PS5_MIMG_ATOMICS=0 \
    PS5_INDIRECT_CAP=65536 \
    PS5_SKIP_DRAW_PS=0x71d0ed1f00

  while [ ! -f "$BK/run/end.txt" ]; do sleep 2; done
  cp /tmp/ui-thread-diag-t5.txt "$BK/run/" 2>/dev/null || true
  cp /tmp/ui-thread-diag-t10.txt "$BK/run/" 2>/dev/null || true

  echo "=== 32n SUMMARY [${tag}] ($BK/run) ==="
  echo "--- PROGRESS ---"
  grep '\[PROGRESS\]' "$BK/run/console.log" | tail -n 2
  echo "--- FLIP-FREEZE / WATCHDOG ---"
  grep -E '\[flip-freeze\]|\[gpu-watchdog\]' "$BK/run/console.log" | head -n 6 || echo "(no freeze/errors)"
  echo "--- UI SUBMITTING THREADS ([ui4k-thr]) ---"
  grep '\[ui4k-thr\]' "$BK/run/console.log" | head -n 24 || echo "(none)"
  echo "--- UI THREAD SNAPSHOTS (t+5s & t+10s after title batch) ---"
  grep -E '\[ui-thr-snap|\[ui-thr |\[ui-thr-chain|\[ui-thr-mem|\[ui-thr-mtx|\[ui-thr-hist|\[ui-thr-ring' "$BK/run/console.log" | head -n 120 || echo "(none)"
  echo "--- ALL 4K UI DRAWS f800..f1000 ([ui4k-draw] + [ui4k-after]) ---"
  grep -E '\[ui4k-draw\]|\[ui4k-after\]' "$BK/run/console.log" | head -n 80 || echo "(none)"
  echo "--- CS404200 ALL DISPATCHES & OTHER 4K UI READERS ---"
  grep -E '\[ui-rt\]|\[ui-rt-404200\]|\[ui-rt-reader\]|\[ui-rt-f[0-9]+\]' "$BK/run/console.log" | head -n 64 || echo "(none)"
  echo "--- COMPOSITE FULL-IMAGE STATS ---"
  grep -E '\[comp-f950-full\]|\[comp-f950-tex7\]' "$BK/run/console.log" | head -n 36 || echo "(none)"
  echo "--- FULL SYNC DUMPS SAVED ---"
  ls -lh "$BK/run/ui-thread-diag-t5.txt" "$BK/run/ui-thread-diag-t10.txt" 2>/dev/null || echo "(not saved)"
  echo "DONE 32n [${tag}]: $BK/run"
  sleep 2
}

run_rep "rep1"
run_rep "rep2"
run_rep "rep3"
