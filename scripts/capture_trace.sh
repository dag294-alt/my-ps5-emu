#!/bin/bash
# capture_trace.sh — Instruments trace of a running GameRuntime, in the style
# of the Desktop captures (wolverine-1323/1613/1615, wolv-myemu).
#
# Usage:
#   bash scripts/capture_trace.sh [seconds] [label] [template]
#     seconds   trace length (default 120; keep <= 200 like the verify runs)
#     label     short tag for the output name (default: run)
#     template  gpu = Metal System Trace (GPU intervals, command buffers)
#               cpu = Time Profiler (CPU hot spots per thread)
#               (default: gpu)
#
# Why two templates (Claude, 2026-12-04): the Nov 30 AnyPS5 traces were
# Time Profiler recordings — that is where the clock-spin and
# exception-unwinding numbers came from. Metal System Trace records the
# GPU side instead. Pick per question: CPU hot spots -> cpu; GPU timing
# (for example cs 178d5d900 at ~302 ms) -> gpu.
#
# Output: ~/Desktop/wolv-myemu-HHMM-<label>.trace, plus a plain-text TOC
# summary next to it (<name>-summary.txt) exported with xctrace, so the
# numbers can be pasted to chat-side agents who cannot open .trace files.
# Traces stay on this Mac: never upload or post them (standing team rule
# for captures). The text summary carries numbers and function names only.
#
# How it fits the run discipline: start the game the normal way first
# (run.sh or a verify script), THEN run this in a second terminal while
# the game is up. It attaches to the live process; it never launches or
# kills GameRuntime itself. One GameRuntime at a time, as always.
#
# If xctrace rejects a template name, run `xctrace list templates` and
# use the exact template name shown there.

set -euo pipefail

SECS="${1:-120}"
LABEL="${2:-run}"
KIND="${3:-gpu}"

case "$KIND" in
  gpu) TEMPLATE='Metal System Trace' ;;
  cpu) TEMPLATE='Time Profiler' ;;
  *) echo "capture_trace: template must be gpu or cpu (got: $KIND)" >&2; exit 1 ;;
esac

OUT="$HOME/Desktop/wolv-myemu-$(date +%H%M)-${LABEL}.trace"
SUMMARY="${OUT%.trace}-summary.txt"

if ! pgrep -x GameRuntime >/dev/null; then
  echo "capture_trace: no GameRuntime running. Start the game first (run.sh / verify script), then re-run this." >&2
  exit 1
fi

if [ -e "$OUT" ]; then
  echo "capture_trace: $OUT already exists, refusing to overwrite." >&2
  exit 1
fi

echo "capture_trace: attaching to GameRuntime for ${SECS}s ($TEMPLATE) -> $OUT"
xctrace record --template "$TEMPLATE" --attach GameRuntime --time-limit "${SECS}s" --output "$OUT"

echo "capture_trace: exporting text summary -> $SUMMARY"
xctrace export --input "$OUT" --toc > "$SUMMARY" 2>/dev/null || echo "capture_trace: TOC export failed; export manually from Instruments." >&2

echo "capture_trace: done: $OUT"
echo "capture_trace: summary: $SUMMARY"
