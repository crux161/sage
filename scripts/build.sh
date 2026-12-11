#!/bin/sh
# Configure and build SAGE with the SDL3 demos.
#
#   scripts/build.sh [build-dir]      (default: <repo>/build)
#
# Works from any directory and in any checkout or worktree: it always builds
# the checkout this script lives in. Demo executables are collected in
# <build-dir>/demos (see SAGE_DEMO_OUTPUT_DIR in CMakeLists.txt); their packs
# (demo.sagepack, demo_kit.sagepack, ...) stay in <build-dir>.
set -e

root="$(cd "$(dirname "$0")/.." && pwd)"
build="${1:-$root/build}"

prefix=""
if command -v brew >/dev/null 2>&1; then
    SDL3_HOME="$(brew --prefix sdl3 2>/dev/null || true)"
    export SDL3_HOME
    [ -n "$SDL3_HOME" ] && prefix="-DCMAKE_PREFIX_PATH=$SDL3_HOME"
fi

cmake -S "$root" -B "$build" $prefix \
      -DSAGE_BUILD_SDL3_DEMO=ON \
      -DSAGE_BUILD_SDL3_AUDIO=ON

time cmake --build "$build" --parallel

echo
echo "Demos in $build/demos:"
ls "$build/demos"
