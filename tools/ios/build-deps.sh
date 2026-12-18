#!/bin/sh
# SDL2 as a static library for iOS into build/ios/deps (include/SDL2, lib/libSDL2.a, lib/libSDL2main.a).
# Needs Xcode and CMake. Skipped when it is there already.
set -e
cd "$(dirname "$0")/../.."
DEPS=$PWD/build/ios/deps
SRC=$PWD/build/ios/src
SDL_TAG=${SDL_TAG:-release-2.30.11}
[ -f "$DEPS/lib/libSDL2.a" ] && exit 0
mkdir -p "$DEPS" "$SRC"
[ -d "$SRC/SDL" ] || git clone --depth 1 -b "$SDL_TAG" https://github.com/libsdl-org/SDL.git "$SRC/SDL"
cmake -S "$SRC/SDL" -B "$SRC/sdl-build" -G Xcode \
    -DCMAKE_SYSTEM_NAME=iOS -DCMAKE_OSX_ARCHITECTURES=arm64 -DCMAKE_OSX_DEPLOYMENT_TARGET=15.0 \
    -DSDL_SHARED=OFF -DSDL_STATIC=ON -DSDL_TEST=OFF
cmake --build "$SRC/sdl-build" --config Release -- -sdk iphoneos
cmake --install "$SRC/sdl-build" --config Release --prefix "$DEPS"
echo "SDL2 for iOS in $DEPS"
