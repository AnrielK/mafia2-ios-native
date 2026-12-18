// x87 and SSE helpers for the translated code (included by recomp.h, after Ctx).
#pragma once
#include <math.h>

#define ST(i) (c->st[(c->st_top + (i)) & 7])
static inline void FPush(Ctx* c, double v) { c->st_top = (c->st_top - 1) & 7; c->st[c->st_top] = v; }
static inline void FPop(Ctx* c) { c->st_top = (c->st_top + 1) & 7; }

// Precision control (cw bits 8-9): 00 single, 10 double, 11 extended (held as double).
static inline double FPrec(const Ctx* c, double v) { return ((c->fpu_cw >> 8) & 3) == 0 ? (double)(float)v : v; }

// Rounding control (cw bits 10-11) for fist / frndint.
static inline double FRound(const Ctx* c, double v) {
    switch ((c->fpu_cw >> 10) & 3) {
        case 1: return floor(v);
        case 2: return ceil(v);
        case 3: return trunc(v);
        default: return nearbyint(v);
    }
}
static inline uint16_t FToI16(const Ctx* c, double v) {
    double r = FRound(c, v);
    return (r >= -32768.0 && r <= 32767.0) ? (uint16_t)(int16_t)r : 0x8000u;
}
static inline uint32_t FToI32(const Ctx* c, double v) {
    double r = FRound(c, v);
    return (r >= -2147483648.0 && r <= 2147483647.0) ? (uint32_t)(int32_t)r : 0x80000000u;
}
static inline uint64_t FToI64(const Ctx* c, double v) {
    double r = FRound(c, v);
    return (r >= -9223372036854775808.0 && r < 9223372036854775808.0) ? (uint64_t)(int64_t)r : 0x8000000000000000ull;
}
static inline uint32_t FTrunc32(double v) {  // fisttp, cvttss2si / cvttsd2si
    return (v > -2147483649.0 && v < 2147483648.0) ? (uint32_t)(int32_t)v : 0x80000000u;
}
static inline uint32_t SseRound32(const Ctx* c, double v) {  // cvtss2si / cvtsd2si with MXCSR rounding
    double r;
    switch ((c->mxcsr >> 13) & 3) {
        case 1: r = floor(v); break;
        case 2: r = ceil(v); break;
        case 3: r = trunc(v); break;
        default: r = nearbyint(v);
    }
    return (r >= -2147483648.0 && r <= 2147483647.0) ? (uint32_t)(int32_t)r : 0x80000000u;
}

// 80-bit extended <-> double.
static inline double F80Load(uint32_t a) {
    uint64_t m = R64(a);
    uint16_t se = R16(a + 8);
    int e = se & 0x7fff;
    double s = (se & 0x8000) ? -1.0 : 1.0;
    if (e == 0 && m == 0) return s * 0.0;
    if (e == 0x7fff) return (m << 1) ? NAN : s * INFINITY;
    return s * ldexp((double)m, e - 16383 - 63);
}
static inline void F80Store(uint32_t a, double v) {
    uint64_t m = 0;
    uint16_t se = signbit(v) ? 0x8000 : 0;
    if (isnan(v)) { se |= 0x7fff; m = 0xc000000000000000ull; }
    else if (isinf(v)) { se |= 0x7fff; m = 0x8000000000000000ull; }
    else if (v != 0) {
        int e;
        double f = frexp(fabs(v), &e);  // f in [0.5, 1)
        m = (uint64_t)ldexp(f, 64);
        se |= (uint16_t)(e - 1 + 16383);
    }
    W64(a, m);
    W16(a + 8, se);
}

// fcom family: C3 C2 C0 (sw bits 14, 10, 8).
static inline void FCompare(Ctx* c, double a, double b) {
    uint32_t cc = (a != a || b != b) ? 0x4500u : a < b ? 0x0100u : a == b ? 0x4000u : 0u;
    c->fpu_sw = (c->fpu_sw & ~0x4700u) | cc;
}
// fcomi / ucomiss: ZF PF CF; OF SF AF cleared.
static inline void FCompareFlags(Ctx* c, double a, double b) {
    int un = a != a || b != b;
    c->zf = un || a == b; c->pf = un; c->cf = un || a < b;
    c->of = c->sf = c->af = 0;
}
static inline void FExamine(Ctx* c, double v) {
    uint32_t cc;
    switch (fpclassify(v)) {
        case FP_NAN: cc = 0x0100; break;
        case FP_INFINITE: cc = 0x0500; break;
        case FP_ZERO: cc = 0x4000; break;
        case FP_SUBNORMAL: cc = 0x4400; break;
        default: cc = 0x0400;
    }
    if (signbit(v)) cc |= 0x0200;
    c->fpu_sw = (c->fpu_sw & ~0x4700u) | cc;
}
static inline uint32_t FStatus(const Ctx* c) { return (c->fpu_sw & ~0x3800u) | ((c->st_top & 7) << 11); }
static inline void FPrem(Ctx* c, int ieee) {
    double a = ST(0), b = ST(1), r = ieee ? remainder(a, b) : fmod(a, b);
    double q = (b != 0 && a == a && b == b) ? trunc((a - r) / b) : 0;
    uint64_t qi = (uint64_t)fabs(q);
    c->fpu_sw = (c->fpu_sw & ~0x4700u) | ((qi & 1) ? 0x0200u : 0) | ((qi & 2) ? 0x4000u : 0) | ((qi & 4) ? 0x0100u : 0);
    ST(0) = r;
}
static inline float F32(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }
static inline uint32_t U32F(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static inline double F64(uint64_t u) { double f; memcpy(&f, &u, 8); return f; }
static inline uint64_t U64F(double f) { uint64_t u; memcpy(&u, &f, 8); return u; }
#define RF32(a) F32(R32(a))
#define RF64(a) F64(R64(a))
#define WF32(a, v) W32((a), U32F((float)(v)))
#define WF64(a, v) W64((a), U64F((double)(v)))
