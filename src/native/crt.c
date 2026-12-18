// The statically linked Visual C++ runtime of mafia2.exe: the memory and string routines and the helpers the compiler
// calls everywhere. Guest pointers are offsets into g_mem, so the host routines work on the guest bytes directly.
#include "native.h"
#include "exe_decls.h"

// memcpy (the CRT's memcpy handles overlap like memmove): (dst, src, n) -> dst
void N_memcpy(Ctx* c) {
    const uint32_t dst = ARG(0), src = ARG(1), n = ARG(2);
    if (n) memmove(G(dst), G(src), n);
    RetCdecl(c, dst);
}

// memset: (dst, value, n) -> dst
void N_memset(Ctx* c) {
    const uint32_t dst = ARG(0), n = ARG(2);
    if (n) memset(G(dst), (int)(ARG(1) & 0xff), n);
    RetCdecl(c, dst);
}

// memcpy_s: (dst, dst_size, src, n) -> 0; NULL pointers and a too small buffer go through the CRT's own error path
// (errno, the invalid parameter handler)
void N_memcpy_s(Ctx* c) {
    const uint32_t dst = ARG(0), size = ARG(1), src = ARG(2), n = ARG(3);
    if (n == 0) { RetCdecl(c, 0); return; }
    if (!dst || !src || size < n) { f_00e72598_x86(c); return; }
    memmove(G(dst), G(src), n);
    RetCdecl(c, 0);
}

// strlen: (s) -> length
void N_strlen(Ctx* c) { RetCdecl(c, (uint32_t)strlen((const char*)G(ARG(0)))); }

// strchr: (s, ch) -> the first ch in s (the terminator for ch 0), or NULL
void N_strchr(Ctx* c) {
    const uint32_t s = ARG(0);
    const char* p = strchr((const char*)G(s), (int)(ARG(1) & 0xff));
    RetCdecl(c, p ? s + (uint32_t)(p - (const char*)G(s)) : 0);
}

// strncpy: (dst, src, n) -> dst; copies up to n bytes and pads the rest of dst with zeros
void N_strncpy(Ctx* c) {
    const uint32_t dst = ARG(0), src = ARG(1), n = ARG(2);
    if (n) strncpy((char*)G(dst), (const char*)G(src), n);
    RetCdecl(c, dst);
}

// _allmul: the compiler's 64-bit multiply, stdcall (a_lo, a_hi, b_lo, b_hi) -> edx:eax
void N_allmul(Ctx* c) {
    const uint64_t a = (uint64_t)ARG(0) | ((uint64_t)ARG(1) << 32), b = (uint64_t)ARG(2) | ((uint64_t)ARG(3) << 32);
    const uint64_t r = a * b;
    c->r[2] = (uint32_t)(r >> 32);
    RetStdcall(c, (uint32_t)r, 16);
}

// __security_check_cookie: ecx is the function's cookie; a mismatch goes to the CRT's report (which ends the process)
void N_security_check_cookie(Ctx* c) {
    if (c->r[1] != R32(0x01ab0664u)) { f_00e7b1db_x86(c); return; }
    c->r[4] += 4;
}

// The engine's atomic counters. 0180f940: InterlockedIncrement(p) - 1, 0180f950: InterlockedDecrement(p) + 1, i.e. both
// return the value before the change (the job queues test it). The atomics run here instead of a trip through the
// kernel32 import thunks.
void N_AtomicIncOld(Ctx* c) {
    uint32_t* p = (uint32_t*)G(ARG(0));
    RetCdecl(c, __atomic_fetch_add(p, 1u, __ATOMIC_SEQ_CST));
}
void N_AtomicDecOld(Ctx* c) {
    uint32_t* p = (uint32_t*)G(ARG(0));
    RetCdecl(c, __atomic_fetch_sub(p, 1u, __ATOMIC_SEQ_CST));
}
