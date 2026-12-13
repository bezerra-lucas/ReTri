#!/usr/bin/env bash
set -euo pipefail
source "$HOME/ps4-kit/toolchain/env.sh"
need "$PS4_CC" "$PS4_CXX" cmake ninja python3

SRC="$PSB/src/shaderc-2026.3"
BUILD="$PSB/build/shaderc"
if [ ! -d "$SRC" ]; then
    curl -fsSL https://github.com/google/shaderc/archive/refs/tags/v2026.3.tar.gz -o "$PSB/src/shaderc-2026.3.tar.gz"
    tar -xzf "$PSB/src/shaderc-2026.3.tar.gz" -C "$PSB/src"
fi
if [ ! -d "$SRC/third_party/glslang" ]; then
    (cd "$SRC" && python3 utils/git-sync-deps)
fi

ps4_cmake -G Ninja -S "$SRC" -B "$BUILD" \
    -DCMAKE_INSTALL_PREFIX="$PS4_SYSROOT" \
    -DSHADERC_SKIP_TESTS=ON \
    -DSHADERC_SKIP_EXAMPLES=ON \
    -DSHADERC_SKIP_COPYRIGHT_CHECK=ON \
    -DSPIRV_SKIP_TESTS=ON \
    -DSPIRV_SKIP_EXECUTABLES=ON \
    -DENABLE_GLSLANG_BINARIES=OFF \
    -DENABLE_OPT=ON \
    -DSPIRV_TOOLS_BUILD_STATIC=ON \
    -DBUILD_SHARED_LIBS=OFF

ninja -C "$BUILD" -j"$JOBS" shaderc_combined
mkdir -p "$PS4_SYSROOT/include/shaderc" "$PS4_SYSROOT/lib"
cp "$SRC/libshaderc/include/shaderc/"*.h "$PS4_SYSROOT/include/shaderc/"
cp "$BUILD/libshaderc/libshaderc_combined.a" "$PS4_SYSROOT/lib/"
ls -lh "$PS4_SYSROOT/lib/libshaderc_combined.a"
