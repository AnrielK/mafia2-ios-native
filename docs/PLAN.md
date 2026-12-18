# Plan

## Why a new port
The previous port (AnrielK/mafia2-ios) runs on another project's recompiled core. A one-frame camera jump (the third
person camera pitches down ~7° and rises ~0.4 m for one frame, a few times per run cycle, only on some slopes) happens
there on iOS and on Android alike, so it comes from the translated game code or its runtime, not from the platform
layers. This port translates the game itself, with every translated function checked against an x86 emulator.

## Stages
1. **Discovery** (`tools/recomp/discover.py`): functions and basic blocks from the entry point, direct calls, code
   pointers in data (no relocation table: every aligned dword of the data sections that points into code), immediate
   operands, switch tables. First run: 95 563 functions, 5.23 M instructions (of ~6.7 M non-padding).
   TODO: account for the remaining code (indirect-only functions, .textnc), compare with Ghidra's function list.
2. **Translation** (`tools/recomp/translate.py`): x86 → C per function. Flags computed lazily; x87 modelled exactly
   (80-bit registers via soft float where precision control is extended, otherwise IEEE double/single with the
   control word's precision and rounding applied per operation); SSE scalar/packed directly. Memory: one flat 4 GiB
   guest window; `lock` operations and xchg as real atomics.
3. **Verification** (`tools/verify`): each translated function is run against unicorn (x86 emulation) on random and
   recorded inputs; registers, flags, x87 stack and memory must match bit for bit.
4. **Runtime** (`src/runtime`): PE loader, guest memory and heap, threads/TLS/SEH, files, and the 342 imported Win32
   functions (kernel32, user32, dinput8, xinput, winmm, d3dx9 subset, ...).
5. **Platform**: D3D9 on Metal (taken over from the previous port, written for it), touch controls, audio, Bink video.
6. **CI**: GitHub Actions builds the unsigned IPA from the game files in the draft release.

## Not taken over
Everything of the previous port except `src/metal` and the touch controls (both written for that port, not part of
the upstream recompiled core).

## State (December 2026)
- Discovery: 107 031 functions in mafia2.exe (6.2 M instructions); PhysXCore 10 247, NxCooking 1 186.
- Translation: all but ~600 functions (data decoded as code: in/out, far jumps); flags only where read.
- Verification: thousands of leaf functions match unicorn (registers, memory, x87 top of stack).
- Runtime: the game starts on the desktop test host (CRT start-up, threads, file system) until it needs its data.
- Next: run on the device (data files), sound (waveOut), Bink videos, GameStateBits for the touch controls.
