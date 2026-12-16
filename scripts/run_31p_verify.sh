#!/usr/bin/env bash
set -euo pipefail

# Iteration 31p verify (Request #7 + Round 45 non-blocking alt-probes + Round 35/36 _presented.ppm
# fix + Round 45 [freeze-pending-labels] + Round 48/49 per-site CB counters, creation-time 1s
# watchdog, [freeze-open-cbs], and build_manifest.txt sha256 verification).
# Usage: bash /Users/DAG294/my-ps5-emu/scripts/run_31p_verify.sh [wb|nowb]
MODE="${1:-wb}"
case "$MODE" in
  wb)   WB_VAL=1 ;;
  nowb) WB_VAL=0 ;;
  *) echo "Usage: $0 [wb|nowb]"; exit 2 ;;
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

if [ "$MANIFEST_LABEL" != "gemini-31p" ]; then
  echo "ERROR: Manifest label mismatch: expected gemini-31p, got '$MANIFEST_LABEL' (refusing to run)" >&2
  exit 3
fi
if [ "$ACTUAL_BUILD_SHA" != "$MANIFEST_SHA" ]; then
  echo "ERROR: Build binary sha256 mismatch!" >&2
  echo "  manifest: $MANIFEST_SHA" >&2
  echo "  actual:   $ACTUAL_BUILD_SHA" >&2
  exit 3
fi
echo "Verified build manifest: label=$MANIFEST_LABEL sha256=$ACTUAL_BUILD_SHA"

TS=$(date +%Y%m%d-%H%M%S)
BK="/Users/DAG294/my-ps5-emu-backups/gemini-31p-${MODE}-${TS}"
mkdir -p "$BK/run"

ctest --test-dir /Users/DAG294/my-ps5-emu/build/bbcpu-release --output-on-failure

cp "$BUILD_BIN" "$BK/GameRuntime.gemini-31p"
codesign --force --sign - "$BK/GameRuntime.gemini-31p"
rm -f "$APP_BIN"
cp "$BK/GameRuntime.gemini-31p" "$APP_BIN"
cmp "$BK/GameRuntime.gemini-31p" "$APP_BIN"
INSTALLED_SHA=$(shasum -a 256 "$APP_BIN" | awk '{print $1}')
echo "Installed 31p (mode=$MODE, PS5_LEAD1_WRITEBACK=$WB_VAL) -> $APP_BIN"
echo "BUILD_BIN_SHA256=$ACTUAL_BUILD_SHA"
echo "INSTALLED_BIN_SHA256=$INSTALLED_SHA"

LAUNCH_ENV="PS5_LEAD1_WRITEBACK=${WB_VAL} PS5_AUDIO_OUT=1 PS5_MUBUF_ATOMICS=1 PS5_MIMG_ATOMICS=0 PS5_INDIRECT_CAP=65536 PS5_SKIP_DRAW_PS=0x71d0ed1f00 PS5_LEAD1_PROBE=1 PS5_NGG_PROBE=1 PS5_DUMP_FRAME=${BK}/run/wolv PS5_DUMP_FRAME_AT=1150,1300 PS5_DUMP_HDR_AT=1150,1300 PS5_DUMP_DCB_AT=65000,85000"
{
  echo "label=gemini-31p"
  echo "mode=$MODE"
  echo "timestamp=$(date)"
  echo "BUILD_BIN_SHA256=$ACTUAL_BUILD_SHA"
  echo "INSTALLED_BIN_SHA256=$INSTALLED_SHA"
  echo "LAUNCH_ENV=$LAUNCH_ENV"
} > "$BK/run/provenance.txt"

echo "=== LAUNCH ENV (Round 43/47: record with every scored result) ==="
cat "$BK/run/provenance.txt"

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
        sample "$pid" 5 -file "$BK/run/stall-sample-flips${cur}.txt" 2>"$BK/run/stall-sample.err" || true
        echo "[stall-watcher] flips stuck at $cur for ${stall_secs}s; sample saved"
      fi
      break
    fi
  done
) &

echo "Waiting for run (31p mode=$MODE, 200s) to finish..."
while [ ! -f "$BK/run/end.txt" ]; do sleep 2; done

echo "=== LOG SIZE ==="
ls -lh "$BK/run/console.log"
echo "=== PROGRESS / ERRORS ==="
grep -E '\[PROGRESS\]|\[gpu-watchdog\]|\[gpu-deadline\]|metal_errors=[1-9]' "$BK/run/console.log" | tail -n 8
echo "=== GPU SAFETY STATS (Request #7 cb_bp_waits / lead1_wb_blits) ==="
grep '\[gpu-safety-stats\]' "$BK/run/console.log" | tail -n 4 || echo "(none)"
echo "=== CB SITE STATS / OPEN-CB WATCHDOG (Round 48/49) ==="
grep '\[cb-site-stats\]' "$BK/run/console.log" | tail -n 6 || echo "(none)"
grep -E '\[gpu-watchdog-open-cb\]|\[freeze-open-cbs\]' "$BK/run/console.log" | tail -n 16 || echo "(none - zero stale/open CBs)"
echo "=== PRESENTED DUMP ([dump] + _presented.ppm files) ==="
grep '\[dump\]' "$BK/run/console.log" || echo "(none)"
ls -lh "$BK/run/"*presented.ppm 2>/dev/null || echo "(no _presented.ppm)"
echo "=== FREEZE DIAGNOSTICS ([flip-freeze] / [freeze-pending-labels]) ==="
grep -E '\[flip-freeze\]|\[freeze-pending-labels\]' "$BK/run/console.log" | tail -n 16 || echo "(none - no flip freeze!)"
echo "=== NON-BLOCKING ALT PROBES ([alt-probe] / [lead1-probe-alt] / [hdr-stats-alt]) ==="
grep -E '\[alt-probe\]|\[lead1-probe-alt\]|\[hdr-stats-alt\]' "$BK/run/console.log" | tail -n 20 || echo "(none)"
echo "=== FLIP PROBES ([lead1-probe-flip] / [hdr-stats]) ==="
grep -E '\[lead1-probe-flip\]|\[hdr-stats\]' "$BK/run/console.log" | tail -n 14 || echo "(none)"
echo "DONE (31p mode=$MODE): $BK/run"
