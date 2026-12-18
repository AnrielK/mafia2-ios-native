#!/bin/sh
# Desktop test build: translates mafia2.exe and links the runtime into m2host (no graphics, no sound).
#   tools/host/build.sh <mafia2.exe> <functions.txt> <out dir>
set -e
EXE=$1; FUNCS=$2; OUT=$3
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
mkdir -p "$OUT/gen" "$OUT/obj"
[ -f "$OUT/gen/table.c" ] || python3 -I "$ROOT/tools/recomp/translate.py" "$EXE" "$FUNCS" "$OUT/gen"
cat > "$OUT/obj/Makefile" <<MK
GEN := \$(wildcard $OUT/gen/*.c)
RT := \$(wildcard $ROOT/src/runtime/*.cpp)
OBJ := \$(patsubst $OUT/gen/%.c,$OUT/obj/%.o,\$(GEN)) \$(patsubst $ROOT/src/runtime/%.cpp,$OUT/obj/rt_%.o,\$(RT))
$OUT/m2host: \$(OBJ)
	g++ -o \$@ \$^ -lpthread
$OUT/obj/%.o: $OUT/gen/%.c $ROOT/src/recomp/recomp.h $ROOT/src/recomp/x87.h
	gcc -O1 -w -fno-strict-aliasing -fexceptions -c -I$ROOT/src/recomp -I$OUT/gen \$< -o \$@
$OUT/obj/rt_%.o: $ROOT/src/runtime/%.cpp $ROOT/src/runtime/runtime.h $ROOT/src/recomp/recomp.h
	g++ -std=c++17 -O1 -g -Wall -c -I$ROOT/src/recomp -I$ROOT/src/runtime \$< -o \$@
MK
make -j"$(nproc)" -f "$OUT/obj/Makefile"
