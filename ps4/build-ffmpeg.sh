#!/usr/bin/env bash
set -euo pipefail
source "$HOME/ps4-kit/toolchain/env.sh"
export PATH="$PSB/host-tools/bin:$PATH"
need "$PS4_CC" "$PS4_AR" make nasm curl sha256sum

version=9.0.2
archive="$PSB/src/ffmpeg-$version.tar.xz"
src="$PSB/src/ffmpeg-$version"
build="$PSB/build/ffmpeg"
mkdir -p "$PSB/src" "$build"
if [ ! -f "$archive" ]; then
    curl -fsSL "https://ffmpeg.org/releases/ffmpeg-$version.tar.xz" -o "$archive.part"
    mv "$archive.part" "$archive"
fi
printf '%s  %s\n' 8c3850283eb25fa026482078a04051e0be17347b09ef81a0849bec15a96e002e "$archive" | sha256sum -c -
if [ ! -f "$src/libavutil/avutil.h" ]; then
    tar -xJf "$archive" -C "$PSB/src"
fi

cd "$build"
"$src/configure" --prefix="$PS4_SYSROOT" --enable-cross-compile --arch=x86_64 --target-os=freebsd --cpu=btver2 \
    --cc="$PS4_CC" --ar="$PS4_AR" --ranlib="$PS4_RANLIB" --nm="llvm-nm-$CLANG_VER" --strip="llvm-strip-$CLANG_VER" \
    --extra-cflags="$PS4_BASE_FLAGS" \
    --extra-ldflags="--target=$PS4_TARGET -fuse-ld=lld -nostdlib -L$OPENORBIS/lib -Wl,-T,$OPENORBIS/link.x $OPENORBIS/lib/crt1.o $OPENORBIS/lib/crti.o $OPENORBIS/lib/crtn.o" \
    --extra-libs="-lc -lkernel -lclang_rt.builtins-x86_64 -lSceLibcInternal" \
    --enable-static --disable-shared --enable-pic --disable-autodetect --disable-programs --disable-doc \
    --disable-network --disable-avdevice --disable-avfilter --disable-iconv --disable-debug --disable-everything \
    --disable-avx2 --disable-fma3 --disable-fma4 --disable-xop \
    --enable-protocol=file --enable-demuxer=matroska,mov \
    --enable-decoder=vp9,vp8,vorbis,opus,h264,aac --enable-parser=vp9,vp8,vorbis,opus,h264,aac
make -j"$JOBS"
make install
