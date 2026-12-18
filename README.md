# Mafia II for iOS — native port

An iOS-only port of Mafia II Classic built on its own static recompilation: the game's x86 code (mafia2.exe and
PhysX 2.8.3) is translated to C by `tools/recomp`, compiled for ARM64, and run on a small runtime that provides the
Win32 functions the game imports. Direct3D 9 is implemented on Metal (`src/metal`), input comes from on-screen touch
controls, a hardware keyboard or a game controller (`src/platform`).

No game files are part of this repository. The game's own files (from a purchased copy) are needed to build and run.

## Layout
- `tools/recomp/discover.py` — function discovery (entry point, direct calls, code pointers in data, switch tables)
- `tools/recomp/translate.py` — x86 → C, one C function per guest function (integer, x87, SSE/SSE2)
- `tools/verify/verify.py` — differential tests of translated functions against unicorn (x86 emulation)
- `src/recomp` — what the generated code needs (guest state, memory access, x87 helpers)
- `src/runtime` — PE loader, guest memory and heap, threads/TLS/SEH, files, kernel32/user32/..., DirectInput,
  XInput, PhysXLoader; `host_main.cpp` is a desktop test host
- `src/bridge` — Direct3D 9 for the guest: COM wrappers around the Metal implementation (generated from d3d9.h by
  `tools/runtime/gen_d3d9_bridge.py`)
- `src/metal` — Direct3D 9 on Metal; `src/platform` — the iOS app (SDL window, touch controls)

## Building
GitHub Actions (`.github/workflows/ios.yml`), run manually: it needs a draft release named `game-files` in this
repository with `mafia2.exe` (GOG) and either `PhysXCore_283.dll` + `NxCooking_283.dll` or the installer
`PhysX_9.10.0513_SystemSoftware.exe` from the game's `__redist` folder. The unsigned IPA goes to the draft release
`builds`. In the app, copy the game folder (pc, edit, ...) into the app's `game` folder with the Files app; the log is
`mafia2-native.log` next to it.

Credits: the Metal renderer and touch controls were first written for AnrielK/mafia2-ios. Builds must not be sold.

See docs/PLAN.md for the state of the work.
