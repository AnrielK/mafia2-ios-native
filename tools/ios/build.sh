#!/bin/sh
# Builds build/ios/MafiaIINative.ipa (unsigned) from the generated game code in $GEN (tools/recomp/translate.py
# output) and the sources. Sign it with your own tool and tools/ios/Mafia2Native.entitlements, or let this script
# fake-sign it with ldid (TrollStore) when ldid is on PATH.
#   GEN=build/gen sh tools/ios/build.sh
set -e
cd "$(dirname "$0")/../.."
ROOT=$PWD
GEN=${GEN:-$ROOT/build/gen}
OUT=$ROOT/build/ios/obj
DEPS=$ROOT/build/ios/deps
JOBS=${JOBS:-$(sysctl -n hw.ncpu)}
SDK=$(xcrun --sdk iphoneos --show-sdk-path)
CC="xcrun --sdk iphoneos clang"
TARGET="-target arm64-apple-ios15.0 -isysroot $SDK"
INC="-I$ROOT/src/recomp -I$ROOT/src/runtime -I$ROOT/third_party/d3d9-headers/directx -I$ROOT/third_party/d3d9-headers/windows -I$ROOT/third_party/metal-cpp -I$DEPS/include"
mkdir -p "$OUT/gen" "$OUT/src"

# runs the commands of a file (one per line) $JOBS at a time; fails if any failed
run_parallel() {
    rm -rf "$OUT/jobs"
    mkdir -p "$OUT/jobs"
    n=0
    while IFS= read -r line; do
        n=$((n + 1))
        printf '%s\n' "$line || touch $OUT/jobs/failed" > "$OUT/jobs/$n.sh"
    done < "$1"
    [ "$n" -gt 0 ] || return 0
    ls "$OUT"/jobs/*.sh | xargs -P "$JOBS" -n 1 sh
    [ ! -f "$OUT/jobs/failed" ]
}
sh tools/ios/build-deps.sh

if [ -z "$CHECK_ONLY" ]; then
# game code: one object per generated file, rebuilt when the file or the runtime headers changed
echo "game code ($JOBS jobs)"
for src in "$GEN"/*.c; do
    obj=$OUT/gen/$(basename "$src" .c).o
    if [ ! -f "$obj" ] || [ "$src" -nt "$obj" ] || [ src/recomp/recomp.h -nt "$obj" ] || [ src/recomp/x87.h -nt "$obj" ]; then
        echo "$CC $TARGET -O2 -w -fno-strict-aliasing -fno-stack-protector -fexceptions -I$GEN $INC -c $src -o $obj"
    fi
done > "$OUT/gen_cmds.txt"
# the hand-written native replacements (src/native) go with the game code: they call the translations' slow paths
for src in src/native/*.c; do
    obj=$OUT/gen/native_$(basename "$src" .c).o
    echo "$CC $TARGET -O2 -w -fno-strict-aliasing -fno-stack-protector -I$GEN -Isrc/native $INC -c $src -o $obj"
done >> "$OUT/gen_cmds.txt"
echo "  $(wc -l < "$OUT/gen_cmds.txt") files to compile"
run_parallel "$OUT/gen_cmds.txt"
fi

# the import list of these binaries, when the one in the repository does not match them (tools/ci/game-code.sh)
[ -f "$GEN/import_list.inc" ] && cp "$GEN/import_list.inc" src/runtime/import_list.inc
echo "runtime, bridge, Metal, platform"
CXXFLAGS="$TARGET -std=c++17 -O2 -g -Wall -Wno-unused-parameter -Wno-unused-function $INC"
for f in src/runtime/*.cpp src/bridge/*.cpp src/metal/*.cpp; do
    case $f in */host_main.cpp) continue ;; esac
    obj=$OUT/src/$(echo "$f" | tr / _ | sed 's/\.cpp$/.o/')
    echo "$CC $CXXFLAGS -x c++ -c $f -o $obj"
done > "$OUT/cmds.txt"
for f in src/platform/*.mm; do
    obj=$OUT/src/$(echo "$f" | tr / _ | sed 's/\.mm$/.o/')
    echo "$CC $CXXFLAGS -fobjc-arc -x objective-c++ -c $f -o $obj"
done >> "$OUT/cmds.txt"
run_parallel "$OUT/cmds.txt"

[ -n "$CHECK_ONLY" ] && { echo "compile check done"; exit 0; }
echo "link"
$CC $TARGET -o "$OUT/MafiaIINative" "$OUT"/gen/*.o "$OUT"/src/*.o -L"$DEPS/lib" -lSDL2main -lSDL2 -lavformat -lavcodec -lavutil -lc++ \
    -framework Metal -framework QuartzCore -framework Foundation -framework CoreFoundation -framework UIKit \
    -framework AVFoundation -framework AudioToolbox -framework CoreAudio -framework CoreMotion -framework GameController \
    -framework CoreHaptics -framework CoreGraphics -framework CoreBluetooth -framework OpenGLES -framework ImageIO \
    -framework MobileCoreServices -liconv

APP=build/ios/Payload/MafiaIINative.app
rm -rf build/ios/Payload
mkdir -p "$APP"
cp "$OUT/MafiaIINative" "$APP/Mafia2Native"
cp tools/ios/Info.plist "$APP/Info.plist"
mkdir -p "$APP/physx"
cp "$GEN"/physx/*.dll "$APP/physx/"
if command -v ldid >/dev/null 2>&1; then ldid -Stools/ios/Mafia2Native.entitlements "$APP/Mafia2Native"; fi
(cd build/ios && rm -f MafiaIINative.ipa && zip -qry MafiaIINative.ipa Payload)
echo "build/ios/MafiaIINative.ipa"
