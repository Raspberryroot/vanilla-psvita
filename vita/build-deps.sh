#!/usr/bin/env bash
#
# Builds Vanilla's third-party dependencies for the PlayStation Vita and
# installs them into the VitaSDK sysroot ($VITASDK/arm-vita-eabi).
#
# Usage: VITASDK=/usr/local/vitasdk vita/build-deps.sh [work-dir]
#
# Sources are fetched from GitHub with git, so this works without access to
# the VitaSDK package servers. Already-cloned sources in work-dir are reused.
# Set STAGES to rebuild only some of them, e.g. STAGES="ffmpeg".

set -euo pipefail

if [ -z "${VITASDK:-}" ]; then
    echo "VITASDK must be set (e.g. export VITASDK=/usr/local/vitasdk)" >&2
    exit 1
fi

export PATH="$VITASDK/bin:$PATH"

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
WORK="${1:-$PWD/vita-deps}"
PREFIX="$VITASDK/arm-vita-eabi"
TOOLCHAIN="$VITASDK/share/vita.toolchain.cmake"
JOBS="${JOBS:-$(nproc)}"
STAGES="${STAGES:-zlib sdl2 freetype sdl2_ttf sdl2_image libxml2 ffmpeg}"

# Flags used by VitaSDK's own package recipes. Newer GCCs turn several old
# warnings into errors that third-party code still trips over.
VITA_CFLAGS="-O2 -std=gnu11 -Wno-error=implicit-function-declaration -Wno-error=int-conversion -Wno-error=incompatible-pointer-types"
VITA_CXXFLAGS="-O2 -std=gnu++17"

mkdir -p "$WORK"
cd "$WORK"

fetch() {
    # fetch <dir> <url> <tag>
    if [ ! -d "$1" ]; then
        git clone --depth 1 -b "$3" "$2" "$1"
    fi
}

cmake_build() {
    # cmake_build <src-dir> [extra cmake args...]
    local src="$1"; shift
    rm -rf "$src/build-vita"
    cmake -S "$src" -B "$src/build-vita" -G "Unix Makefiles" \
        -DCMAKE_TOOLCHAIN_FILE="$TOOLCHAIN" \
        -DCMAKE_INSTALL_PREFIX="$PREFIX" \
        -DCMAKE_BUILD_TYPE=Release \
        -DBUILD_SHARED_LIBS=OFF \
        -DCMAKE_POSITION_INDEPENDENT_CODE=OFF \
        -DCMAKE_C_FLAGS="$VITA_CFLAGS" \
        -DCMAKE_CXX_FLAGS="$VITA_CXXFLAGS" \
        "$@"
    cmake --build "$src/build-vita" -j"$JOBS"
    cmake --install "$src/build-vita"
}

build_zlib() {
    fetch zlib https://github.com/madler/zlib.git v1.3.1
    cmake_build zlib -DZLIB_BUILD_EXAMPLES=OFF
    # On a "Generic" CMake system zlib names its static library
    # libzlibstatic.a, but everything else (FFmpeg, pkg-config) expects -lz
    cp "$PREFIX/lib/libzlibstatic.a" "$PREFIX/lib/libz.a"
    rm -f "$PREFIX/lib/libzlib.a" "$PREFIX/lib/libzlibstatic.a"
}

build_sdl2() {
    fetch SDL2 https://github.com/libsdl-org/SDL.git release-2.32.8
    # Lets Vanilla time when frames actually reach the display
    if ! git -C SDL2 apply --reverse --check "$SCRIPT_DIR/sdl2-vita-display-hook.patch" 2>/dev/null; then
        git -C SDL2 apply "$SCRIPT_DIR/sdl2-vita-display-hook.patch"
    fi
    cmake_build SDL2 -DSDL_TEST=OFF -DSDL_SHARED=OFF -DSDL_STATIC=ON
}

build_freetype() {
    fetch freetype https://github.com/freetype/freetype.git VER-2-13-3
    cmake_build freetype \
        -DFT_DISABLE_HARFBUZZ=ON -DFT_DISABLE_BZIP2=ON -DFT_DISABLE_PNG=ON \
        -DFT_DISABLE_BROTLI=ON -DFT_REQUIRE_ZLIB=ON \
        -DZLIB_LIBRARY="$PREFIX/lib/libz.a" -DZLIB_INCLUDE_DIR="$PREFIX/include"
}

build_sdl2_ttf() {
    fetch SDL2_ttf https://github.com/libsdl-org/SDL_ttf.git release-2.24.0
    cmake_build SDL2_ttf \
        -DSDL2TTF_VENDORED=OFF -DSDL2TTF_HARFBUZZ=OFF -DSDL2TTF_SAMPLES=OFF \
        -DSDL2TTF_INSTALL=ON
}

build_sdl2_image() {
    fetch SDL2_image https://github.com/libsdl-org/SDL_image.git release-2.8.5
    # Vanilla only loads SVG textures; stb handles PNG/JPG without extra libs
    cmake_build SDL2_image \
        -DSDL2IMAGE_VENDORED=OFF -DSDL2IMAGE_SAMPLES=OFF -DSDL2IMAGE_DEPS_SHARED=OFF \
        -DSDL2IMAGE_BACKEND_STB=ON -DSDL2IMAGE_SVG=ON -DSDL2IMAGE_PNG=ON -DSDL2IMAGE_JPG=ON \
        -DSDL2IMAGE_AVIF=OFF -DSDL2IMAGE_JXL=OFF -DSDL2IMAGE_TIF=OFF -DSDL2IMAGE_WEBP=OFF \
        -DSDL2IMAGE_BMP=OFF -DSDL2IMAGE_GIF=OFF -DSDL2IMAGE_LBM=OFF -DSDL2IMAGE_PCX=OFF \
        -DSDL2IMAGE_PNM=OFF -DSDL2IMAGE_QOI=OFF -DSDL2IMAGE_TGA=OFF -DSDL2IMAGE_XCF=OFF \
        -DSDL2IMAGE_XPM=OFF -DSDL2IMAGE_XV=OFF
}

build_libxml2() {
    fetch libxml2 https://github.com/GNOME/libxml2.git v2.13.5
    # libxml2 forces position-independent code, which produces relocations
    # that vita-elf-create can't handle
    sed -i 's/POSITION_INDEPENDENT_CODE ON/POSITION_INDEPENDENT_CODE OFF/' libxml2/CMakeLists.txt
    cmake_build libxml2 \
        -DLIBXML2_WITH_ICONV=OFF -DLIBXML2_WITH_LZMA=OFF -DLIBXML2_WITH_ZLIB=OFF \
        -DLIBXML2_WITH_PYTHON=OFF -DLIBXML2_WITH_PROGRAMS=OFF -DLIBXML2_WITH_TESTS=OFF \
        -DLIBXML2_WITH_HTTP=OFF -DLIBXML2_WITH_FTP=OFF -DLIBXML2_WITH_THREADS=OFF \
        -DLIBXML2_WITH_MODULES=OFF -DLIBXML2_WITH_DEBUG=OFF
}

build_ffmpeg() {
    fetch ffmpeg https://github.com/FFmpeg/FFmpeg.git n7.1
    # Only what Vanilla uses: H.264 (software fallback decoder, parser,
    # recording bitstream filters), PNG screenshots, MP4 recordings, swscale
    rm -rf ffmpeg/build-vita
    mkdir -p ffmpeg/build-vita
    (
        cd ffmpeg/build-vita
        ../configure \
            --prefix="$PREFIX" \
            --enable-cross-compile \
            --cross-prefix="$VITASDK/bin/arm-vita-eabi-" \
            --pkg-config="$VITASDK/bin/arm-vita-eabi-pkg-config" \
            --arch=armv7-a \
            --cpu=cortex-a9 \
            --target-os=none \
            --enable-gpl \
            --enable-static --disable-shared \
            --disable-runtime-cpudetect \
            --disable-armv5te --disable-armv6t2 \
            --disable-programs --disable-doc --disable-debug \
            --disable-network --disable-iconv --disable-bzlib --disable-lzma \
            --disable-sdl2 --disable-xlib --disable-securetransport \
            --enable-pthreads \
            --enable-zlib \
            --disable-everything \
            --enable-avformat --enable-avcodec --enable-avutil --enable-swscale \
            --enable-decoder=h264 \
            --enable-parser=h264 \
            --enable-encoder=png \
            --enable-muxer=mp4 --enable-muxer=image2 \
            --enable-protocol=file \
            --enable-bsf=h264_mp4toannexb --enable-bsf=h264_redundant_pps --enable-bsf=h264_metadata \
            --extra-cflags="-O2 -ftree-vectorize -fomit-frame-pointer -D_BSD_SOURCE -I$PREFIX/include -Wno-error=implicit-function-declaration -Wno-error=int-conversion -Wno-error=incompatible-pointer-types" \
            --extra-ldflags="-L$PREFIX/lib" \
            --extra-libs="-lpthread -lm"
        make -j"$JOBS"
        make install
    )
}

for stage in $STAGES; do
    echo "==> $stage"
    "build_$stage"
done

echo "Vita dependencies installed into $PREFIX"
