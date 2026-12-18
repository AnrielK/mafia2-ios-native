#!/bin/sh
# Static libraries for iOS into build/ios/deps:
#   SDL2 (include/SDL2, lib/libSDL2.a, lib/libSDL2main.a)
#   FFmpeg with only the Bink demuxer and decoders (lib/libavformat.a, libavcodec.a, libavutil.a): the game's movies
# Needs Xcode and CMake. Each is skipped when it is there already.
set -e
cd "$(dirname "$0")/../.."
DEPS=$PWD/build/ios/deps
SRC=$PWD/build/ios/src
SDL_TAG=${SDL_TAG:-release-2.30.11}
FFMPEG_TAG=${FFMPEG_TAG:-n6.1.2}
mkdir -p "$DEPS" "$SRC"

if [ ! -f "$DEPS/lib/libSDL2.a" ]; then
    [ -d "$SRC/SDL" ] || git clone --depth 1 -b "$SDL_TAG" https://github.com/libsdl-org/SDL.git "$SRC/SDL"
    cmake -S "$SRC/SDL" -B "$SRC/sdl-build" -G Xcode \
        -DCMAKE_SYSTEM_NAME=iOS -DCMAKE_OSX_ARCHITECTURES=arm64 -DCMAKE_OSX_DEPLOYMENT_TARGET=15.0 \
        -DSDL_SHARED=OFF -DSDL_STATIC=ON -DSDL_TEST=OFF
    cmake --build "$SRC/sdl-build" --config Release -- -sdk iphoneos
    cmake --install "$SRC/sdl-build" --config Release --prefix "$DEPS"
    echo "SDL2 for iOS in $DEPS"
fi

if [ ! -f "$DEPS/lib/libavcodec.a" ]; then
    [ -d "$SRC/ffmpeg" ] || git clone --depth 1 -b "$FFMPEG_TAG" https://github.com/FFmpeg/FFmpeg.git "$SRC/ffmpeg"
    SDK=$(xcrun --sdk iphoneos --show-sdk-path)
    (
        cd "$SRC/ffmpeg"
        ./configure --prefix="$DEPS" --enable-cross-compile --target-os=darwin --arch=aarch64 \
            --cc="xcrun --sdk iphoneos clang" --sysroot="$SDK" \
            --extra-cflags="-arch arm64 -miphoneos-version-min=15.0" --extra-ldflags="-arch arm64 -miphoneos-version-min=15.0" \
            --enable-static --disable-shared --disable-autodetect --disable-programs --disable-doc --disable-debug \
            --disable-network --disable-avdevice --disable-avfilter --disable-swscale --disable-swresample \
            --disable-postproc --disable-asm --disable-everything \
            --enable-demuxer=bink --enable-decoder=bink,binkaudio_rdft,binkaudio_dct
        make -j"$(sysctl -n hw.ncpu)"
        make install
    )
    echo "FFmpeg (Bink only) for iOS in $DEPS"
fi
