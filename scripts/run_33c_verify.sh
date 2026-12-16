#!/usr/bin/env bash
set -euo pipefail

# Iteration 33c verification (Claude Round 116 items 1-4):
# (1)&(2) [reproj-in-map]: 16x9 coarse -1.0f hole map + stats of 0x71cb2c0000 (shrink out / prod in) at f820..f826.
# (3) [reproj-depth-cov] + [reproj-br64-draw]: depth-buffer (0x7129ec0000) & RT0 (0x713f230000) coverage +
#     bottom-right 64x64 non-zero depth & -1.0f counts + 16x9 depth coverage map + draws touching BR 64x64.
# (4) [skip-f820]: every draw skipped by quarantine or indirect bad-arg guard at f820..f824.
# Usage: bash /Users/DAG294/my-ps5-emu/scripts/run_33c_verify.sh
MANIFEST="/Users/DAG294/my-ps5-emu/build/bbcpu-release/build_manifest.txt"
BUILD_BIN="/Users/DAG294/my-ps5-emu/build/bbcpu-release/src/app/my_ps5_emu"
APP_BIN="/Users/DAG294/my-ps5-emu/build/games/Marvel's Wolverine.app/Contents/MacOS/GameRuntime"

MANIFEST_LABEL=$(grep '^label=' "$MANIFEST" | head -1 | cut -d= -f2-)
MANIFEST_SHA=$(grep '^sha256=' "$MANIFEST" | head -1 | cut -d= -f2-)
ACTUAL_BUILD_SHA=$(shasum -a 256 "$BUILD_BIN" | awk '{print $1}')

if [ "$MANIFEST_LABEL" != "gemini-33c" ] || [ "$ACTUAL_BUILD_SHA" != "$MANIFEST_SHA" ]; then
  echo "ERROR: Manifest mismatch (expected gemini-33c, got $MANIFEST_LABEL)" >&2
  exit 3
fi
echo "Verified build manifest: label=$MANIFEST_LABEL sha256=$ACTUAL_BUILD_SHA"

ctest --test-dir /Users/DAG294/my-ps5-emu/build/bbcpu-release --output-on-failure

INSTALL_TS=$(date +%Y%m%d-%H%M%S)
INSTALL_BK="/Users/DAG294/my-ps5-emu-backups/gemini-33c-install-${INSTALL_TS}"
mkdir -p "$INSTALL_BK"
cp "$BUILD_BIN" "$INSTALL_BK/GameRuntime.gemini-33c"
codesign --force --sign - "$INSTALL_BK/GameRuntime.gemini-33c"
rm -f "$APP_BIN"
cp "$INSTALL_BK/GameRuntime.gemini-33c" "$APP_BIN"
cmp "$INSTALL_BK/GameRuntime.gemini-33c" "$APP_BIN"
INSTALLED_SHA=$(shasum -a 256 "$APP_BIN" | awk '{print $1}')
echo "Installed 33c -> $APP_BIN"
echo "BUILD_BIN_SHA256=$ACTUAL_BUILD_SHA"
echo "INSTALLED_BIN_SHA256=$INSTALLED_SHA"

TS=$(date +%Y%m%d-%H%M%S)
BK="/Users/DAG294/my-ps5-emu-backups/gemini-33c-r116_cov-${TS}"
mkdir -p "$BK/run"
LAUNCH_ENV="PS5_BINDLESS_ND_MAX_MB=512(default) PS5_CS_RT_RECREATE=1(default) PS5_TEX_FULL_HASH=1(default) PS5_BINDLESS_TEX=1 PS5_CLEAR_714C6C=1 PS5_PAD_AUTOPRESS=0x4000,85000,4000,400 PS5_VM_RESERVE_OVERWRITE=1 PS5_USER_LOGIN_EVENT=1 PS5_HLE_ERR_LOG=1 PS5_TEX3D_ENABLE=1(default) PS5_TEX_RESIDENT_MIPS=1(default) PS5_TEX_RETRY_NIL=1(default) PS5_AUDIO_OUT=1 PS5_LEAD1_WRITEBACK=0 PS5_MUBUF_ATOMICS=1 PS5_MIMG_ATOMICS=0 PS5_INDIRECT_CAP=65536 PS5_SKIP_DRAW_PS=0x71d0ed1f00"
{
  echo "label=gemini-33c"
  echo "tag=r116_cov"
  echo "timestamp=$(date)"
  echo "BUILD_BIN_SHA256=$ACTUAL_BUILD_SHA"
  echo "INSTALLED_BIN_SHA256=$INSTALLED_SHA"
  echo "LAUNCH_ENV=$LAUNCH_ENV"
} > "$BK/run/provenance.txt"

echo "================================================================"
echo "=== 33c RUN: r116_cov (180s, Round 116 depth/hole maps + skips) ==="
cat "$BK/run/provenance.txt"
echo "================================================================"

rm -f /tmp/wolv-32u-*.ppm /tmp/wolv-32v-hdr-*.ppm /tmp/wolv-32w-*.ppm
bash /Users/DAG294/grokie-tools/run.sh "$BK/run" 180000 \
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

for ppm in /tmp/wolv-32u-*.ppm /tmp/wolv-32v-hdr-*.ppm /tmp/wolv-32w-*.ppm; do
  [ -f "$ppm" ] || continue
  base=$(basename "$ppm" .ppm)
  mv "$ppm" "$BK/run/${base}.ppm"
  sips -s format png "$BK/run/${base}.ppm" --out "$BK/run/${base}.png" >/dev/null 2>&1 || true
done

echo "=== 33c SUMMARY ($BK/run) ==="
echo "--- PROGRESS ---"
grep '\[PROGRESS\]' "$BK/run/console.log" | tail -n 2
echo "--- WATCHDOG / FLIP-FREEZE ---"
grep -E '\[gpu-watchdog\]|\[gpu-deadline\]|\[flip-freeze\]' "$BK/run/console.log" | tail -n 6 || echo "(none)"
echo "--- (1)&(2) PRODUCER INPUT / SHRINK OUTPUT 16x9 HOLE MAP ---"
grep '\[reproj-in-map\]' "$BK/run/console.log" || echo "(none)"
echo "--- (3a) DEPTH & RT0 COVERAGE + 16x9 DEPTH MAP ---"
grep '\[reproj-depth-cov\]' "$BK/run/console.log" || echo "(none)"
echo "--- (3b) DRAWS TOUCHING BOTTOM-RIGHT 64x64 OF 0x713f230000 (f822..f824) ---"
grep '\[reproj-br64-draw\]' "$BK/run/console.log" | head -n 32 || echo "(none)"
echo "--- (4) SKIPS AT f820..f824 ---"
grep '\[skip-f820\]' "$BK/run/console.log" | head -n 24 || echo "(none)"
echo "--- TYPE A REPROJ SNAPSHOT ---"
grep '\[typea-reproj-snap\]' "$BK/run/console.log" | head -n 8 || echo "(none)"
echo "--- PER-FRAME CHECK1-WAIT TIMING ---"
grep '\[check1-frame\]' "$BK/run/console.log" | head -n 16 || echo "(none)"
echo "DONE 33c: $BK/run"
