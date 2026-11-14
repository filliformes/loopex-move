#!/usr/bin/env bash
# Cross-compile dsp.so with bind mounts instead of `docker cp` (which fails under
# Podman when the target dir doesn't exist yet), then package the module tarball.
# Same toolchain image and flags as build.sh. Compiles with --network=none.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
IMAGE=loopex-build
DOCKER="${DOCKER:-docker}"

if command -v node >/dev/null 2>&1; then
  echo "[0/4] syntax-check ui.js"
  tmp="$(mktemp --suffix=.mjs)"; cp "$ROOT/src/ui.js" "$tmp"
  node --check "$tmp" || { rm -f "$tmp"; echo "ERROR: ui.js has a syntax error"; exit 1; }
  rm -f "$tmp"
fi

echo "[1/4] build toolchain image"
"$DOCKER" build -t "$IMAGE" -f "$ROOT/scripts/Dockerfile" "$ROOT/scripts/" >/dev/null

echo "[2/4] compile"
rm -rf "$ROOT/dist/loopex"; mkdir -p "$ROOT/dist/loopex"
"$DOCKER" run --rm --network=none \
  -v "$ROOT/src:/build/src:ro" -v "$ROOT/include:/build/include:ro" -v "$ROOT/vendor:/build/vendor:ro" \
  -v "$ROOT/dist/loopex:/out" -w /build "$IMAGE" bash -c '
  set -e; mkdir -p obj
  CF="-O3 -g -fPIC -ffast-math -fno-finite-math-only -Wno-misleading-indentation -Iinclude -Isrc"
  aarch64-linux-gnu-gcc $CF -c src/loopex.c    -o obj/loopex.o
  aarch64-linux-gnu-gcc $CF -c src/palette_fx.c -o obj/palette_fx.o
  aarch64-linux-gnu-gcc $CF -c src/warps_data.c -o obj/warps_data.o
  aarch64-linux-gnu-g++ -O3 -g -fPIC -ffast-math -fno-finite-math-only -std=c++11 -fno-exceptions -fno-rtti \
      -Isrc -Ivendor/clouds_engine -Ivendor/signalsmith -c src/fx_clouds.cc -o obj/fx_clouds.o
  aarch64-linux-gnu-g++ -O3 -g -fPIC -ffast-math -fno-finite-math-only -std=c++11 -fno-exceptions -fno-rtti \
      -Isrc -Ivendor/signalsmith/include -Ivendor/signalsmith-stretch -c src/pitch_shift.cc -o obj/pitch_shift.o
  aarch64-linux-gnu-g++ -shared -o /out/dsp.so \
      obj/loopex.o obj/palette_fx.o obj/warps_data.o obj/fx_clouds.o obj/pitch_shift.o -lm -lpthread -lrt'

echo "[3/4] stage"
install -m 644 "$ROOT/module.json" "$ROOT/src/ui.js" "$ROOT/web_ui.html" "$ROOT/dist/loopex/"
install -D -m 644 "$ROOT/../docs/live/index.html" "$ROOT/dist/loopex/web/index.html"   # Loopex Live, as in build.sh
chmod 755 "$ROOT/dist/loopex" "$ROOT/dist/loopex/web" "$ROOT/dist/loopex/dsp.so"   # readable by ableton even under umask 077

echo "[4/4] package"
tar -C "$ROOT/dist" --owner=0 --group=0 --sort=name -czf "$ROOT/dist/loopex-module.tar.gz" loopex
ls -l "$ROOT/dist/loopex" "$ROOT/dist/loopex-module.tar.gz"
