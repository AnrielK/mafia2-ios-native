// Runtime interface of the translated code (tools/recomp/translate.py).
//
// Guest state: the eight 32-bit registers, the arithmetic flags held one per field (the C compiler drops the ones
// nobody reads), the direction flag, the x87 unit and the SSE registers. Guest memory is one flat 4 GiB window at
// g_mem: a guest address is an offset into it, so every guest pointer is valid host memory (unmapped parts fault).
#pragma once
#include <stdint.h>
#include <setjmp.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef union {
    float f[4];
    double d[2];
    uint32_t u[4];
    uint64_t q[2];
} Xmm;

typedef struct Ctx {
    uint32_t r[8];  // eax ecx edx ebx esp ebp esi edi
    uint32_t cf, zf, sf, of, pf, af, df;
    uint32_t fs_base;
    Xmm xmm[8];
    uint32_t mxcsr;
    // x87: registers held as doubles (the game runs with 53-bit precision, where a double rounds exactly like the x87;
    // 24-bit precision is applied per operation from the control word), top of stack, status and control words
    double st[8];
    uint32_t st_top;
    uint32_t fpu_sw, fpu_cw;
    uint32_t eflags_sys;  // EFLAGS bits other than the arithmetic ones and DF (ID, AC: the cpuid checks toggle them)
    void* eh;             // innermost EhResume of this thread
    uint64_t mm[8];       // MMX (separate from the x87 stack here: the code that uses them ends with emms)
    uint32_t recent[32][3];  // the last indirect calls (target, esp, ecx) for the crash log; kept here, not in TLS
    uint32_t recent_n;
} Ctx;

// A translated function with an exception registration: where Dispatch resumes it when guest code jumps to an
// address inside it (lo..hi) from deeper down (a catch block's continuation after a C++ throw).
typedef struct EhResume {
    struct EhResume* prev;
    uint32_t lo, hi, target;
    jmp_buf jb;
} EhResume;

extern uint8_t* g_mem;

static inline uint8_t* G(uint32_t a) { return g_mem + a; }
static inline uint8_t R8(uint32_t a) { return g_mem[a]; }
static inline uint16_t R16(uint32_t a) { uint16_t v; memcpy(&v, G(a), 2); return v; }
static inline uint32_t R32(uint32_t a) { uint32_t v; memcpy(&v, G(a), 4); return v; }
static inline uint64_t R64(uint32_t a) { uint64_t v; memcpy(&v, G(a), 8); return v; }
static inline uint64_t R48(uint32_t a) { uint64_t v = 0; memcpy(&v, G(a), 6); return v; }
static inline void W8(uint32_t a, uint8_t v) { g_mem[a] = v; }
static inline void W16(uint32_t a, uint16_t v) { memcpy(G(a), &v, 2); }
static inline void W32(uint32_t a, uint32_t v) { memcpy(G(a), &v, 4); }
static inline void W64(uint32_t a, uint64_t v) { memcpy(G(a), &v, 8); }

static inline uint32_t Parity(uint32_t v) { return !__builtin_parity(v & 0xff); }

#include "x87.h"

typedef void (*GuestFn)(Ctx*);
typedef struct { uint32_t va; GuestFn fn; } GuestFnEntry;
// Each translated image registers its sorted function table at startup (runtime).
void RegisterFnTable(const GuestFnEntry* table, uint32_t count);
// Indirect calls and jumps: the translated function for a guest address (runtime table), or the import thunk.
void Dispatch(Ctx* c, uint32_t target);
// The same with a cache at the call site: the entry of the target it last went to (an entry of the runtime's function
// table, or one for an import thunk, fn NULL; never freed or changed once published), so a repeated target costs a
// compare instead of the hash lookup and the call into Dispatch. A different target takes DispatchMiss, which does
// what Dispatch does and updates the cache.
typedef struct { const GuestFnEntry* e; } GuestIc;
void DispatchMiss(Ctx* c, uint32_t target, GuestIc* ic);
void DispatchImport(Ctx* c, uint32_t target);
static inline void DispatchIC(Ctx* c, uint32_t target, GuestIc* ic) {
    uint32_t* r = c->recent[c->recent_n++ & 31];  // the crash log's last indirect calls
    r[0] = target;
    r[1] = c->r[4];
    r[2] = c->r[1];
    const GuestFnEntry* e = __atomic_load_n(&ic->e, __ATOMIC_ACQUIRE);
    if (__builtin_expect(e != 0 && e->va == target, 1)) {
        if (e->fn) e->fn(c);
        else DispatchImport(c, target);
        return;
    }
    DispatchMiss(c, target, ic);
}
// cpuid (eax, ecx in; eax ebx ecx edx out) and the time stamp counter (runtime)
void Cpuid(Ctx* c);
uint64_t Rdtsc(void);
// int n (int 3 and the assertion interrupts of the PhysX build): logged, execution goes on (runtime)
void Interrupt(Ctx* c, uint32_t n, uint32_t at);
// A call into code that was not translated: fatal with the address (runtime).
void Untranslated(Ctx* c, uint32_t target);

#ifdef __cplusplus
}
#endif
