#!/bin/sh

export SDL3_HOME="$(brew --prefix sdl3)"

cmake -S . -B build \
      -DCMAKE_PREFIX_PATH="$SDL3_HOME" \
      -DSAGE_BUILD_SDL3_DEMO=ON \
      -DSAGE_BUILD_SDL3_AUDIO=ON

time cmake --build build --parallel
