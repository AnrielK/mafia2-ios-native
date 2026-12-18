// Hand-written native replacements for functions of the game's binaries (tools/recomp/native_<module>.txt).
//
// A replacement has the translated function's interface: it reads the guest arguments from the guest stack, leaves the
// result in eax (edx:eax, st(0)) and returns the way the guest function does (pops the return address, and the
// arguments for stdcall). Callers and Dispatch reach it in place of the translation, which stays available as
// f_<address>_x86 for rare paths (error handling) the replacement does not reproduce.
#pragma once
#include "recomp.h"

#define ARG(n) R32(c->r[4] + 4u + 4u * (n))

static inline void RetCdecl(Ctx* c, uint32_t eax) { c->r[0] = eax; c->r[4] += 4; }
static inline void RetStdcall(Ctx* c, uint32_t eax, uint32_t arg_bytes) { c->r[0] = eax; c->r[4] += 4 + arg_bytes; }
