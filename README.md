# Mafia II for iOS — native port

An iOS-only port of Mafia II Classic built on its own static recompilation: the game's x86 code (mafia2.exe,
PhysX 2.8.3 and APEX) is translated to C by `tools/recomp`, compiled for ARM64 by Xcode, and run on a small runtime
that provides the Win32 functions the game imports. Direct3D 9 is implemented on Metal (`src/metal`), input comes
from on-screen touch controls (`src/platform`).

No game files are part of this repository. The game's own files (from a purchased copy) are needed to build and run.

Status: early — the recompiler is being written. See docs/PLAN.md.
