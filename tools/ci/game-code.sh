#!/bin/sh
# CI: from the game binaries in $GAME_FILES (mafia2.exe, and PhysXCore_283.dll / NxCooking_283.dll or the PhysX
# installer they come from) to build/gen: function discovery and translation of the exe and the two PhysX DLLs, at
# the addresses the runtime loads them at (src/runtime/runtime.h). The DLLs themselves go to build/gen/physx (the
# app carries them: the runtime maps their data).
# Needs: python3 with capstone and pefile; 7z and msitools when the DLLs come as an installer.
set -e
cd "$(dirname "$0")/../.."
G=${GAME_FILES:?}
find_ci() {  # a file in $G by name, any case
    f=$(find "$G" -maxdepth 3 -type f -iname "$1" | head -1)
    [ -n "$f" ] || { echo "missing $1 in the game-files release" >&2; exit 1; }
    echo "$f"
}
EXE=$(find_ci mafia2.exe)

# PhysX 2.8.3 (System Software 9.10.0513): the DLLs as such, or unpacked from the installer
physx_pick() {  # wanted name, pattern of the plain name in the installers: only version 2.8.3.3x (x86) will do
    f=$(find "$G" -maxdepth 1 -type f -iname "$1" | head -1)
    if [ -z "$f" ]; then
        find "$G/_unpacked" -type f -iname "$2" > "$G/_cands" 2>/dev/null || true
        while IFS= read -r c; do
            v=$(python3 -c "import pefile,sys; pe=pefile.PE(sys.argv[1]); fi=pe.VS_FIXEDFILEINFO[0]; print('%d.%d.%d.%d-%x' % (fi.FileVersionMS>>16, fi.FileVersionMS&0xffff, fi.FileVersionLS>>16, fi.FileVersionLS&0xffff, pe.FILE_HEADER.Machine))" "$c" 2>/dev/null || true)
            case "$v" in 2.8.3.[0-9]-14c|2.8.3.[0-3][0-9]-14c) if [ -z "$f" ]; then f=$c; fi ;; esac
        done < "$G/_cands"
    fi
    [ -n "$f" ] || { echo "no PhysX 2.8.3.3x (x86) $1 in the release: upload PhysXCore_283.dll and NxCooking_283.dll, or NVIDIA PhysX System Software 9.10.0513" >&2; exit 1; }
    [ "$f" = "$G/$1" ] || cp "$f" "$G/$1"
    echo "$1 <- $f"
}
if [ -z "$(find "$G" -maxdepth 1 -type f -iname PhysXCore_283.dll)" ] || [ -z "$(find "$G" -maxdepth 1 -type f -iname NxCooking_283.dll)" ]; then
    U="$G/_unpacked"
    mkdir -p "$U"
    find "$G" -path "$U" -prune -o -type f \( -iname '*.msi' -o -iname '*.exe' -o -iname '*.cab' \) ! -iname mafia2.exe -print |
    while read -r f; do
        7z x -y -o"$U/$(basename "$f").7z" "$f" > /dev/null 2>&1 || true
        case "$f" in *.msi|*.MSI) msiextract -C "$U/$(basename "$f").msi" "$f" > /dev/null 2>&1 || true ;; esac
    done
    find "$G" -maxdepth 1 -type f -iname '*.exe' ! -iname mafia2.exe | while read -r f; do
        python3 tools/ci/carve_msi.py "$f" "$U/$(basename "$f").carved" || true
    done
    find "$U" -type f -iname '*.msi' | while read -r m; do
        msiextract -C "$m.x" "$m" > /dev/null 2>&1 || 7z x -y -o"$m.x" "$m" > /dev/null 2>&1 || true
    done
    find "$U" -type f -iname '*.cab' | while read -r c; do 7z x -y -o"$c.x" "$c" > /dev/null 2>&1 || true; done
    physx_pick PhysXCore_283.dll '*PhysXCore*'
    physx_pick NxCooking_283.dll '*Cooking*'
fi
CORE=$(find "$G" -maxdepth 1 -type f -iname PhysXCore_283.dll | head -1)
COOK=$(find "$G" -maxdepth 1 -type f -iname NxCooking_283.dll | head -1)
sha256sum "$EXE" "$CORE" "$COOK"

# load addresses: src/runtime/runtime.h (kPhysXCoreBase, kNxCookingBase)
CORE_BASE=0x70000000
COOK_BASE=0x70400000
mkdir -p build/discover/exe build/discover/physxcore build/discover/nxcooking build/gen/physx
python3 tools/recomp/discover.py "$EXE" build/discover/exe &
python3 tools/recomp/discover.py "$CORE" build/discover/physxcore $CORE_BASE &
python3 tools/recomp/discover.py "$COOK" build/discover/nxcooking $COOK_BASE &
wait
python3 tools/recomp/translate.py "$EXE" build/discover/exe/functions.txt build/gen --module exe --native tools/recomp/native_exe.txt | head -12 &
python3 tools/recomp/translate.py "$CORE" build/discover/physxcore/functions.txt build/gen --module physxcore --base $CORE_BASE | head -6 &
python3 tools/recomp/translate.py "$COOK" build/discover/nxcooking/functions.txt build/gen --module nxcooking --base $COOK_BASE | head -6 &
wait
# APEX (from the game's pc folder): load addresses as in src/runtime/runtime.h (kApexDlls)
APEX_IMPORTS=""
for n in release:0x70500000 clothing:0x70600000 destructible:0x70700000 emitter:0x70800000 iofx:0x70900000 particles:0x70a00000; do
    m=${n%%:*}; b=${n##*:}
    f=$(find_ci "APEX_$m.dll")
    mkdir -p build/discover/apex_$m
    python3 tools/recomp/discover.py "$f" build/discover/apex_$m $b | tail -1
    python3 tools/recomp/translate.py "$f" build/discover/apex_$m/functions.txt build/gen --module apex_$m --base $b | head -3
    cp "$f" build/gen/physx/
    APEX_IMPORTS="$APEX_IMPORTS $f@$b"
done
cp "$CORE" build/gen/physx/PhysXCore_283.dll
cp "$COOK" build/gen/physx/NxCooking_283.dll
# the import list in the repository must describe these binaries
python3 tools/runtime/gen_imports.py "$EXE" "$CORE@$CORE_BASE" "$COOK@$COOK_BASE" $APEX_IMPORTS --spec-dir build/winespec > build/import_list.inc
if ! cmp -s build/import_list.inc src/runtime/import_list.inc; then
    echo "src/runtime/import_list.inc differs from these binaries' imports: using the generated one"
    cp build/import_list.inc build/gen/import_list.inc
fi
du -sh build/gen
