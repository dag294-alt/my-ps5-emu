#!/usr/bin/env bash
set -euo pipefail

# Iteration 31q verify (Claude Rounds 52/53/55 measurement-only build):
# - [check1-wait] rate-limited wait_name (rbx) + caller ([rbp+8]) logger for eboot+0x3f3918b
# - [present-src] + framebufferOnly=NO + non-blocking [dump-drawable] _drawable.ppm readback
# - [lead1-wb-verify] non-blocking completion-handler src_nz vs guest_nz on 0x7164a00000 write-backs
# - All 31p measurements ([cb-site-stats], [gpu-watchdog-open-cb], [freeze-open-cbs], [freeze-pending-labels])
# Usage: bash /Users/DAG294/my-ps5-emu/scripts/run_31q_verify.sh [wb|nowb] [count]
MODE="${1:-wb}"
COUNT="${2:-2}"
case "$MODE" in
  wb)   WB_VAL=1 ;;
  nowb) WB_VAL=0 ;;
  *) echo "Usage: $0 [wb|nowb] [count]"; exit 2 ;;
esac

MANIFEST="/Users/DAG294/my-ps5-emu/build/bbcpu-release/build_manifest.txt"
BUILD_BIN="/Users/DAG294/my-ps5-emu/build/bbcpu-release/src/app/my_ps5_emu"
APP_BIN="/Users/DAG294/my-ps5-emu/build/games/Marvel's Wolverine.app/Contents/MacOS/GameRuntime"

if [ ! -f "$MANIFEST" ]; then
  echo "ERROR: Missing build manifest: $MANIFEST (refusing to install unverified binary)" >&2
  exit 3
fi
MANIFEST_LABEL=$(grep '^label=' "$MANIFEST" | head -1 | cut -d= -f2-)
MANIFEST_SHA=$(grep '^sha256=' "$MANIFEST" | head -1 | cut -d= -f2-)
ACTUAL_BUILD_SHA=$(shasum -a 256 "$BUILD_BIN" | awk '{print $1}')

if [ "$MANIFEST_LABEL" != "gemini-31q" ]; then
  echo "ERROR: Manifest label mismatch: expected gemini-31q, got '$MANIFEST_LABEL' (refusing to run)" >&2
  exit 3
fi
if [ "$ACTUAL_BUILD_SHA" != "$MANIFEST_SHA" ]; then
  echo "ERROR: Build binary sha256 mismatch!" >&2
  echo "  manifest: $MANIFEST_SHA" >&2
  echo "  actual:   $ACTUAL_BUILD_SHA" >&2
  exit 3
fi
echo "Verified build manifest: label=$MANIFEST_LABEL sha256=$ACTUAL_BUILD_SHA"

ctest --test-dir /Users/DAG294/my-ps5-emu/build/bbcpu-release --output-on-failure

INSTALL_TS=$(date +%Y%m%d-%H%M%S)
INSTALL_BK="/Users/DAG294/my-ps5-emu-backups/gemini-31q-install-${INSTALL_TS}"
mkdir -p "$INSTALL_BK"
cp "$BUILD_BIN" "$INSTALL_BK/GameRuntime.gemini-31q"
codesign --force --sign - "$INSTALL_BK/GameRuntime.gemini-31q"
rm -f "$APP_BIN"
cp "$INSTALL_BK/GameRuntime.gemini-31q" "$APP_BIN"
cmp "$INSTALL_BK/GameRuntime.gemini-31q" "$APP_BIN"
INSTALLED_SHA=$(shasum -a 256 "$APP_BIN" | awk '{print $1}')
echo "Installed 31q -> $APP_BIN"
echo "BUILD_BIN_SHA256=$ACTUAL_BUILD_SHA"
echo "INSTALLED_BIN_SHA256=$INSTALLED_SHA"

for i in $(seq 1 "$COUNT"); do
  TS=$(date +%Y%m%d-%H%M%S)
  BK="/Users/DAG294/my-ps5-emu-backups/gemini-31q-rep${i}-${MODE}-${TS}"
  mkdir -p "$BK/run"

  LAUNCH_ENV="PS5_LEAD1_WRITEBACK=${WB_VAL} PS5_AUDIO_OUT=1 PS5_MUBUF_ATOMICS=1 PS5_MIMG_ATOMICS=0 PS5_INDIRECT_CAP=65536 PS5_SKIP_DRAW_PS=0x71d0ed1f00 PS5_LEAD1_PROBE=1 PS5_NGG_PROBE=1 PS5_DUMP_FRAME=${BK}/run/wolv PS5_DUMP_FRAME_AT=1150,1300 PS5_DUMP_HDR_AT=1150,1300 PS5_DUMP_DCB_AT=65000,85000"
  {
    echo "label=gemini-31q"
    echo "repeat=${i}/${COUNT}"
    echo "mode=$MODE"
    echo "timestamp=$(date)"
    echo "BUILD_BIN_SHA256=$ACTUAL_BUILD_SHA"
    echo "INSTALLED_BIN_SHA256=$INSTALLED_SHA"
    echo "LAUNCH_ENV=$LAUNCH_ENV"
  } > "$BK/run/provenance.txt"

  echo "================================================================"
  echo "=== 31q RUN ${i}/${COUNT} (mode=$MODE, PS5_LEAD1_WRITEBACK=$WB_VAL) ==="
  cat "$BK/run/provenance.txt"
  echo "================================================================"

  bash /Users/DAG294/grokie-tools/run.sh "$BK/run" 200000 \
    PS5_LEAD1_WRITEBACK="$WB_VAL" \
    PS5_AUDIO_OUT=1 \
    PS5_MUBUF_ATOMICS=1 \
    PS5_MIMG_ATOMICS=0 \
    PS5_INDIRECT_CAP=65536 \
    PS5_SKIP_DRAW_PS=0x71d0ed1f00 \
    PS5_LEAD1_PROBE=1 \
    PS5_NGG_PROBE=1 \
    PS5_DUMP_FRAME="$BK/run/wolv" \
    PS5_DUMP_FRAME_AT=1150,1300 \
    PS5_DUMP_HDR_AT=1150,1300 \
    PS5_DUMP_DCB_AT=65000,85000

  (
    last_flips=-1; stall_secs=0
    while [ ! -f "$BK/run/end.txt" ]; do
      sleep 5
      cur=$(tail -c 262144 "$BK/run/console.log" 2>/dev/null | grep -o 'flips=[0-9]*' | tail -1 | cut -d= -f2 || true)
      if [ -z "$cur" ]; then continue; fi
      if [ "$cur" = "$last_flips" ]; then
        stall_secs=$((stall_secs+5))
      else
        stall_secs=0; last_flips=$cur
      fi
      if [ "$stall_secs" -ge 15 ]; then
        pid=$(cat "$BK/run/pid" 2>/dev/null || pgrep -x GameRuntime | head -1 || true)
        if [ -n "$pid" ] && kill -0 "$pid" 2>/dev/null; then
          sample "$pid" 5 -file "$BK/run/host-sample-flips${cur}.txt" 2>"$BK/run/host-sample.err" || true
          echo "[stall-watcher] flips stuck at $cur for ${stall_secs}s; host sample saved"
        fi
        break
      fi
    done
  ) &

  echo "Waiting for 31q run ${i}/${COUNT} (mode=$MODE, 200s) to finish..."
  while [ ! -f "$BK/run/end.txt" ]; do sleep 2; done

  echo "=== RUN ${i}/${COUNT} SUMMARY ($BK/run) ==="
  ls -lh "$BK/run/console.log"
  echo "--- PROGRESS / ERRORS ---"
  grep -E '\[PROGRESS\]|\[gpu-watchdog\]|\[gpu-deadline\]|metal_errors=[1-9]' "$BK/run/console.log" | tail -n 6
  echo "--- CHECK 1 WAIT NAME ([check1-wait]) ---"
  grep '\[check1-wait\]' "$BK/run/console.log" | tail -n 16 || echo "(none)"
  echo "--- PRESENT SOURCE & DRAWABLE READBACK ([present-src] / [dump] / [dump-drawable]) ---"
  grep -E '\[present-src\]|\[dump\]|\[dump-drawable\]' "$BK/run/console.log" || echo "(none)"
  ls -lh "$BK/run/"*presented.ppm "$BK/run/"*drawable.ppm 2>/dev/null || echo "(no presented/drawable ppm)"
  echo "--- LEAD 1 COMPLETION-HANDLER VERIFY ([lead1-wb-verify]) ---"
  grep '\[lead1-wb-verify\]' "$BK/run/console.log" | tail -n 16 || echo "(none)"
  echo "--- CB SITE STATS & FREEZE DIAGNOSTICS ---"
  grep '\[cb-site-stats\]' "$BK/run/console.log" | tail -n 4 || echo "(none)"
  grep -E '\[flip-freeze\]|\[freeze-pending-labels\]|\[freeze-open-cbs\]|\[gpu-watchdog-open-cb\]' "$BK/run/console.log" | tail -n 16 || echo "(none - no flip freeze!)"
  echo "--- HOST THREAD SAMPLES ---"
  ls -lh "$BK/run/"host-sample-*.txt 2>/dev/null || echo "(none - no freeze sample needed)"
  echo "DONE 31q run ${i}/${COUNT}: $BK/run"
done
