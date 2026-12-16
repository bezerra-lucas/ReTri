#!/usr/bin/env bash
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
source "$HOME/ps4-kit/toolchain/env.sh"
VERSION="${RETRI_PS4_VERSION:-00.01}"
VARIANT="${RETRI_PS4_BUILD_VARIANT:-}"
if [[ "$VARIANT" == *[!a-z0-9-]* ]]; then
    echo "RETRI_PS4_BUILD_VARIANT must contain only lowercase letters, digits and hyphens" >&2
    exit 1
fi
B="$PSB/build/retri-ps4${VARIANT:+-$VARIANT}"
[ "${1:-}" = clean ] && rm -rf "$B"
# PGO of the renderer: off (shipping), generate (a training build) or use (the committed profile).
PGO="${RETRI_PS4_PGO:-off}"
case "$PGO" in off|generate|use) ;; *) echo "RETRI_PS4_PGO must be off, generate or use" >&2; exit 1 ;; esac
PGO_ARGS=(-DPS4_PGO="$PGO")
[ -n "${RETRI_PS4_PGO_PROFILE:-}" ] && PGO_ARGS+=(-DPS4_PGO_PROFILE="$RETRI_PS4_PGO_PROFILE")
echo "PS4 PGO: $PGO${RETRI_PS4_PGO_PROFILE:+ ($RETRI_PS4_PGO_PROFILE)}"
export PATH="$PSB/host-tools/bin:$PATH"
need cmake ninja glslangValidator python3
python3 -c 'import PIL' 2>/dev/null || { echo "Python Pillow is required to generate the PS4 splash" >&2; exit 1; }

[ -f "$PS4_MESA_BUILD/src/amd/vulkan/libvulkan_radeon.a" ] || bash "$PS4_KIT/gpu/build-mesa.sh"
[ -f "$PS4_SYSROOT/lib/libshaderc_combined.a" ] || bash "$HERE/build-shaderc.sh"
for lib in avformat avcodec swscale swresample avutil; do
    if [ ! -f "$PS4_SYSROOT/lib/lib$lib.a" ]; then
        bash "$HERE/build-ffmpeg.sh"
        break
    fi
done

EXTRA_CMAKE=(
    "-DRETRI_PS4_GUEST_O2=${RETRI_PS4_GUEST_O2:-OFF}"
    "-DRETRI_PS4_FNPROF=${RETRI_PS4_FNPROF:-OFF}"
    "-DRETRI_PS4_RENDER_PROFILE=${RETRI_PS4_RENDER_PROFILE:-OFF}"
    "-DRETRI_PS4_CONTIGUOUS_VERTEX_HEAP=${RETRI_PS4_CONTIGUOUS_VERTEX_HEAP:-ON}"
)
[ -n "${RETRI_GEN_DIR:-}" ] && EXTRA_CMAKE+=("-DGEN_DIR=$RETRI_GEN_DIR")
ps4_cmake -S "$HERE" -B "$B" -G Ninja -DRETRI_PS4_VERSION="$VERSION" "${PGO_ARGS[@]}" "${EXTRA_CMAKE[@]}" > "$PSB/logs/retri-ps4-configure.log" \
    || { tail -40 "$PSB/logs/retri-ps4-configure.log"; exit 1; }
ninja -C "$B" -j"$JOBS" > "$PSB/logs/retri-ps4-build.log" 2>&1 \
    || { grep -E "error:|undefined symbol" "$PSB/logs/retri-ps4-build.log" | head -50; exit 1; }

STAGE="$B/stage"
rm -rf "$STAGE"
mkdir -p "$STAGE/sce_sys"
cp "$B/retri_ps4_eboot/eboot.bin" "$STAGE/eboot.bin"
cp "$HOME/ps4-kit/samples/kit-test/sce_sys/icon0.png" "$STAGE/sce_sys/icon0.png"
python3 "$HERE/make-splash.py" "$STAGE/sce_sys/pic1.png"
# Bundle ReTri UI and Switch fallback fonts into /app0/ (loaded via rt_resource)
for font in \
    "$HERE/../third_party/fonts/Baloo2/Baloo2-SemiBold.ttf" \
    "$HERE/../third_party/fonts/HyliaSerif/HyliaSerifBeta-Regular.otf" \
    "$HERE/../third_party/fonts/DejaVu/DejaVuSans.ttf" \
    "$HERE/../third_party/fonts/DejaVu/DejaVuSans-Bold.ttf" \
    "$HERE/../third_party/fonts/BIZUDPGothic/BIZUDPGothic-Regular.ttf" \
    "$HERE/../third_party/fonts/NotoSansTC/NotoSansTC-Regular.otf"; do
    [ -f "$font" ] && cp "$font" "$STAGE/"
done

# Prebuilt shader cache from a real run on the console (/data/retri/cache: spirv/ + vk_pipelines.bin). The first start
# copies it into /data/retri/cache instead of touring every shader for minutes (runtime/nvn/shader_prep.c,
# pkg_cache_bootstrap; version.txt is what invalidates it again). PS4_SHADER_CACHE=<that cache folder>.
# Regenerate it with the shipping build (a translator change misses the old SPIR-V; see docs/architecture.md).
if [ -n "${PS4_SHADER_CACHE:-}" ] && [ -d "$PS4_SHADER_CACHE/spirv" ]; then
    mkdir -p "$STAGE/assets/shadercache/spirv"
    cp "$PS4_SHADER_CACHE"/spirv/*.spv "$STAGE/assets/shadercache/spirv/"
    cp "$PS4_SHADER_CACHE/vk_pipelines.bin" "$PS4_SHADER_CACHE/vk_pipelines.bin.tag" "$STAGE/assets/shadercache/"
    if [ -f "$PS4_SHADER_CACHE/shader_seen.txt" ]; then cp "$PS4_SHADER_CACHE/shader_seen.txt" "$STAGE/assets/shadercache/"; fi
    # (the version covers the build and the cache's bytes: any change is a new package version for the seal)
    { printf 'build %s\n' "$VERSION"
      (cd "$STAGE/assets/shadercache" && find . -type f ! -name version.txt -print0 | LC_ALL=C sort -z | xargs -0 sha256sum)
    } | sha256sum | cut -d' ' -f1 > "$STAGE/assets/shadercache/version.txt"
    du -sh "$STAGE/assets/shadercache"
fi

PKG="$(NO_RIGHT_SPRX=1 bash "$PS4_KIT/scripts/make-pkg.sh" "$STAGE" RETR00001 "ReTri Echoes of Wisdom" "$VERSION" RETRIEOW "$PSB/out" | tail -1)"
mkdir -p "$HOME/dev/labs/retri-ps4/out"
cp "$PKG" "$HOME/dev/labs/retri-ps4/out/ReTri-EoW-PS4-v$VERSION.pkg"
ls -lh "$HOME/dev/labs/retri-ps4/out/ReTri-EoW-PS4-v$VERSION.pkg"
