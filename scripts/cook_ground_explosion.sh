#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Cooks the CC0 JangaFX "Ground Explosion" VDB sequence into a Vibrant VBR1
# container for sage_explosion_demo. The source VDBs come from the sibling
# Vibrant checkout by default (testdata is CC0 public domain).
#
#   scripts/cook_ground_explosion.sh [BUILD_DIR]
#
# Env overrides:
#   SAGE_GROUND_EXPLOSION_DIR  source directory of ground_explosion_*.vdb
#   SAGE_GROUND_EXPLOSION_VBR  output path (default: BUILD_DIR/ground_explosion.vbr)
#   FRAMES                     cook only the first N frames (default: all 200)
#   BRICK_BUDGET               HAAR_Q8 bytes per brick (default: 64, matching Vibrant M4/M5)
#   FPS                        playback rate stored in the container (default: 30)
set -euo pipefail

root="$(cd "$(dirname "$0")/.." && pwd)"
build="${1:-$root/build-m20_5}"
src="${SAGE_GROUND_EXPLOSION_DIR:-$root/../vibrant/testdata/jangafx/ground_explosion/ground_explosion_VDB}"
out="${SAGE_GROUND_EXPLOSION_VBR:-$build/ground_explosion.vbr}"
budget="${BRICK_BUDGET:-64}"
fps="${FPS:-30}"

if [[ ! -x "$build/sage_vdb_import" ]]; then
    echo "cook_ground_explosion: build sage_vdb_import first (cmake --build '$build' --target sage_vdb_import)" >&2
    exit 1
fi
if [[ ! -d "$src" ]]; then
    echo "cook_ground_explosion: VDB source directory not found: $src" >&2
    echo "  set SAGE_GROUND_EXPLOSION_DIR to the EmberGen ground_explosion_VDB folder" >&2
    exit 1
fi

shopt -s nullglob
files=("$src"/*.vdb)
shopt -u nullglob
if (( ${#files[@]} == 0 )); then
    echo "cook_ground_explosion: no .vdb files in $src" >&2
    exit 1
fi
if [[ -n "${FRAMES:-}" && "${FRAMES}" -lt "${#files[@]}" ]]; then
    files=("${files[@]:0:$FRAMES}")
fi

echo "cooking ${#files[@]} frames -> $out (HAAR_Q8 ${budget} B bricks @ ${fps} fps)"
"$build/sage_vdb_import" --output "$out" --volume-format=vbr --brick-budget "$budget" \
    --fps "$fps" --density-grid density "${files[@]}"
echo "done. Run:"
echo "  $build/demos/sage_explosion_demo --volume=$out"
echo "  $build/demos/sage_explosion_demo --volume=$out --bench --frames 90 --ppm /tmp/ground_explosion.ppm"
