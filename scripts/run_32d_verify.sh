#!/usr/bin/env bash
set -euo pipefail

# Iteration 32d verification (Round 70 — 4 x 120s runs: 2 plain + 2 clear2):
# - Composite & UI probes fire at f812 (before the freeze window) AND f950 (when reached).
# - Type B watcher: if [flip-freeze] fires, captures a 5 s macOS `sample` of every thread
#   (~20 s into the freeze) into host-sample-typeb.txt + logs [typeb-prod] & [check1-wait].
# Usage: bash /Users/DAG294/my-ps5-emu/scripts/run_32d_verify.sh
MANIFEST="/Users/DAG294/my-ps5-emu/build/bbcpu-release/build_manifest.txt"
BUILD_BIN="/Users/DAG294/my-ps5-emu/build/bbcpu-release/src/app/my_ps5_emu"
APP_BIN="/Users/DAG294/my-ps5-emu/build/games/Marvel's Wolverine.app/Contents/MacOS/GameRuntime"

MANIFEST_LABEL=$(grep '^label=' "$MANIFEST" | head -1 | cut -d= -f2-)
MANIFEST_SHA=$(grep '^sha256=' "$MANIFEST" | head -1 | cut -d= -f2-)
ACTUAL_BUILD_SHA=$(shasum -a 256 "$BUILD_BIN" | awk '{print $1}')

if [ "$MANIFEST_LABEL" != "gemini-32d" ] || [ "$ACTUAL_BUILD_SHA" != "$MANIFEST_SHA" ]; then
  echo "ERROR: Manifest mismatch (expected gemini-32d, got $MANIFEST_LABEL)" >&2
  exit 3
fi
echo "Verified build manifest: label=$MANIFEST_LABEL sha256=$ACTUAL_BUILD_SHA"

ctest --test-dir /Users/DAG294/my-ps5-emu/build/bbcpu-release --output-on-failure

INSTALL_TS=$(date +%Y%m%d-%H%M%S)
INSTALL_BK="/Users/DAG294/my-ps5-emu-backups/gemini-32d-install-${INSTALL_TS}"
mkdir -p "$INSTALL_BK"
cp "$BUILD_BIN" "$INSTALL_BK/GameRuntime.gemini-32d"
codesign --force --sign - "$INSTALL_BK/GameRuntime.gemini-32d"
rm -f "$APP_BIN"
cp "$INSTALL_BK/GameRuntime.gemini-32d" "$APP_BIN"
cmp "$INSTALL_BK/GameRuntime.gemini-32d" "$APP_BIN"
INSTALLED_SHA=$(shasum -a 256 "$APP_BIN" | awk '{print $1}')
echo "Installed 32d -> $APP_BIN"
echo "BUILD_BIN_SHA256=$ACTUAL_BUILD_SHA"
echo "INSTALLED_BIN_SHA256=$INSTALLED_SHA"

run_one() {
  local tag="$1"
  local clr_mode="$2"
  local TS
  TS=$(date +%Y%m%d-%H%M%S)
  local BK="/Users/DAG294/my-ps5-emu-backups/gemini-32d-${tag}-${TS}"
  mkdir -p "$BK/run"

  local LAUNCH_ENV="PS5_CLEAR_714C6C=${clr_mode} PS5_AUDIO_OUT=1 PS5_LEAD1_WRITEBACK=0 PS5_MUBUF_ATOMICS=1 PS5_MIMG_ATOMICS=0 PS5_INDIRECT_CAP=65536 PS5_SKIP_DRAW_PS=0x71d0ed1f00"
  {
    echo "label=gemini-32d"
    echo "tag=$tag"
    echo "timestamp=$(date)"
    echo "BUILD_BIN_SHA256=$ACTUAL_BUILD_SHA"
    echo "INSTALLED_BIN_SHA256=$INSTALLED_SHA"
    echo "LAUNCH_ENV=$LAUNCH_ENV"
  } > "$BK/run/provenance.txt"

  echo "================================================================"
  echo "=== 32d RUN: ${tag} (120s, PS5_CLEAR_714C6C=${clr_mode}) ==="
  cat "$BK/run/provenance.txt"
  echo "================================================================"

  bash /Users/DAG294/grokie-tools/run.sh "$BK/run" 120000 \
    "PS5_CLEAR_714C6C=${clr_mode}" \
    PS5_AUDIO_OUT=1 \
    PS5_LEAD1_WRITEBACK=0 \
    PS5_MUBUF_ATOMICS=1 \
    PS5_MIMG_ATOMICS=0 \
    PS5_INDIRECT_CAP=65536 \
    PS5_SKIP_DRAW_PS=0x71d0ed1f00

  # Round 70 (3): background Type B watcher — captures 5s `sample` ~20s into any flip-freeze.
  (
    set +e
    while [ ! -f "$BK/run/end.txt" ]; do
      if [ -f "$BK/run/console.log" ] && grep -q '\[flip-freeze\]' "$BK/run/console.log" 2>/dev/null; then
        sleep 5
        local gpid
        gpid=$(cat "$BK/run/pid" 2>/dev/null || pgrep -x GameRuntime | head -n 1 || true)
        if [ -n "${gpid:-}" ] && kill -0 "$gpid" 2>/dev/null; then
          sample "$gpid" 5 -file "$BK/run/host-sample-typeb.txt" >/dev/null 2>&1 || true
        fi
        break
      fi
      sleep 2
    done
  ) &
  local W_PID=$!

  while [ ! -f "$BK/run/end.txt" ]; do sleep 2; done
  kill "$W_PID" 2>/dev/null || true
  wait "$W_PID" 2>/dev/null || true

  echo "=== 32d SUMMARY [${tag}] ($BK/run) ==="
  echo "--- STARTUP POS-INVARIANT ---"
  grep '\[pos-invariant\]' "$BK/run/console.log" | head -n 2 || true
  echo "--- PROGRESS ---"
  grep '\[PROGRESS\]' "$BK/run/console.log" | tail -n 2
  echo "--- FLIP-FREEZE & TYPE-B PRODUCER ---"
  grep -E '\[flip-freeze\]|\[typeb-prod\]' "$BK/run/console.log" | head -n 8 || echo "(no flip-freeze)"
  if [ -f "$BK/run/host-sample-typeb.txt" ]; then
    echo "HOST SAMPLE SAVED: $BK/run/host-sample-typeb.txt ($(wc -l < "$BK/run/host-sample-typeb.txt") lines)"
  fi
  echo "--- COMPOSITE f812 & f950 (whole-image stats, tex3 & tex9 descriptors) ---"
  grep -E '\[comp-f950\]|\[comp-f950-full\]|\[comp-f950-tex3\]|\[comp-f950-tex9\]' "$BK/run/console.log" | head -n 40 || echo "(none)"
  echo "--- UI 0x714c6c0000 OPS AT f811..812 & f949..950 ---"
  grep '\[ui-950\]' "$BK/run/console.log" | head -n 20 || echo "(none)"
  echo "DONE 32d [${tag}]: $BK/run"
  sleep 2
}

run_one "plain-1" 0
run_one "plain-2" 0
run_one "clear2-1" 2
run_one "clear2-2" 2
