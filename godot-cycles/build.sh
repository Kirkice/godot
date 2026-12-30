#!/bin/sh
set -eu
root=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
blender=${BLENDER_SOURCE:-"$root/../../blender"}
build=${BUILD_DIR:-"$root/../../build_cycles_release"}
cmake -S "$blender" -B "$build" -G Ninja \
  -DCMAKE_PROJECT_Blender_INCLUDE="$root/cmake/server.cmake" \
  -DCMAKE_EXPORT_COMPILE_COMMANDS=ON \
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$build/bin" \
  -DWITH_BLENDER=OFF -DWITH_CYCLES=ON -DWITH_CYCLES_BLENDER=OFF \
  -DWITH_CYCLES_STANDALONE=ON -DWITH_CYCLES_STANDALONE_GUI=OFF \
  -DWITH_CYCLES_DEVICE_METAL=ON -DWITH_EMBREE=ON \
  -DWITH_OPENIMAGEDENOISE=ON -DWITH_CYCLES_PATH_GUIDING=ON \
  -DWITH_CYCLES_OSL=OFF -DWITH_USD=OFF -DWITH_PYTHON=OFF
cmake --build "$build" --target godot-cycles-server --parallel "${JOBS:-8}"
