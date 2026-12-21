#!/bin/bash

cd "$(dirname "$0")"

BUILD_DIR=build_vulkan
# Relative to this repository; override with INSTALL_PREFIX=... ./compile.sh
INSTALL_PREFIX="$(realpath -m "${INSTALL_PREFIX:-../../Games/jedi}")"

cmake -S . -B "$BUILD_DIR" -DCMAKE_BUILD_TYPE=Release -DBuildSPRdVulkan=ON -DCMAKE_INSTALL_PREFIX="$INSTALL_PREFIX"
# --config only matters for multi-config generators (Visual Studio, Xcode);
# with Makefiles/Ninja the build type is CMAKE_BUILD_TYPE above.
cmake --build "$BUILD_DIR" --config Release -j $(nproc)
cmake --install "$BUILD_DIR" --config Release

# ./openjk_sp.x86_64 +set cl_renderer rd-vanilla
# ./openjk_sp.x86_64 +set cl_renderer rd-vulkan
