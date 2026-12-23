#!/bin/bash

cd "$(dirname "$0")"

BUILD_DIR=build_vulkan
# Relative to this repository; override with INSTALL_PREFIX=... ./compile.sh
INSTALL_PREFIX="$(realpath -m "${INSTALL_PREFIX:-../../Games/jedi}")"

# Single player only: the SP engine and game, the Vulkan renderer, and SP's
# vanilla renderer to compare against (-DBuildSPRdVanilla=OFF drops it).
# Multiplayer and JK2 are off; set explicitly, since an existing build
# directory keeps the options it was configured with.
cmake -S . -B "$BUILD_DIR" -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$INSTALL_PREFIX" \
	-DBuildSPEngine=ON -DBuildSPGame=ON -DBuildSPRdVulkan=ON -DBuildSPRdVanilla=ON \
	-DBuildMPEngine=OFF -DBuildMPRdVanilla=OFF -DBuildMPDed=OFF -DBuildMPGame=OFF -DBuildMPCGame=OFF -DBuildMPUI=OFF \
	-DBuildJK2SPEngine=OFF -DBuildJK2SPGame=OFF -DBuildJK2SPRdVanilla=OFF
# --config only matters for multi-config generators (Visual Studio, Xcode);
# with Makefiles/Ninja the build type is CMAKE_BUILD_TYPE above.
cmake --build "$BUILD_DIR" --config Release -j $(nproc)
cmake --install "$BUILD_DIR" --config Release

# ./openjk_sp.x86_64 +set cl_renderer rdsp-vanilla
# ./openjk_sp.x86_64 +set cl_renderer rd-vulkan
