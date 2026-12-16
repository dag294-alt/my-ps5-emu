#!/usr/bin/env bash
set -euo pipefail

# Iteration 31i safe atomics test with raised cap (65536) so 9k-39k NGG mesh draws execute
# while ps=0x71d0ed1f00 (193k verts, 142KB 4-loop PS) remains safely skipped.
TS=$(date +%Y%m%d-%H%M%S)
BK="/Users/DAG294/my-ps5-emu-backups/gemini-31i-cap64k-${TS}"
mkdir -p "$BK/run"

echo "Running 200s SAFE atomics test (PS5_INDIRECT_CAP=65536, PS5_SKIP_DRAW_PS=0x71d0ed1f00) on installed 31i..."
bash /Users/DAG294/grokie-tools/run.sh "$BK/run" 200000 \
  PS5_MUBUF_ATOMICS=1 \
  PS5_INDIRECT_CAP=65536 \
  PS5_SKIP_DRAW_PS=0x71d0ed1f00 \
  PS5_NGG_PROBE=1 \
  PS5_DUMP_FRAME="$BK/run/wolv" \
  PS5_DUMP_FRAME_AT=1150,1300 \
  PS5_DUMP_HDR_AT=1150,1300

echo "Waiting for run (200s) to finish..."
while [ ! -f "$BK/run/end.txt" ]; do sleep 2; done

echo "=== PROGRESS / ERRORS ==="
grep -E '\[PROGRESS\]|\[gpu-watchdog\]|\[gpu-deadline\]|metal_errors=[1-9]' "$BK/run/console.log" | tail -n 12
echo "=== SKIPPED PS ARGS ([draw-skip-ps], first 16 nonzero) ==="
grep '\[draw-skip-ps\]' "$BK/run/console.log" | grep -v 'a=(0,1,0,0,0)' | head -n 16 || echo "(none)"
echo "=== NON-MESH INDIRECT CAP SKIPS ([ind-cap-skip-draw]) ==="
grep '\[ind-cap-skip-draw\]' "$BK/run/console.log" | head -n 20 || echo "(none)"
echo "=== MESH INDIRECT CAP SKIPS ([ind-cap-skip]) ==="
grep '\[ind-cap-skip\]' "$BK/run/console.log" | head -n 20 || echo "(none)"
echo "=== NGG ARGS ([ngg-args], first 20) ==="
grep '\[ngg-args\]' "$BK/run/console.log" | head -n 20 || echo "(none)"
echo "=== HDR / EXPOSURE ==="
grep -E '\[hdr-stats\]|\[exposure\]' "$BK/run/console.log" | tail -n 16 || echo "(none)"
echo "DONE: $BK/run"
