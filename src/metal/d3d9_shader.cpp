// D3D9 shader bytecode -> MSL. See d3d9_shader.h for the binding model.
//
// Register model in the generated code:
//   r#  float4 locals        c#  constant float4* C (defs patched into the upload by the device)
//   i#  M.i[#] (int4)        b#  bit # of M.b
//   a0  int4 local           aL  one int per loop nesting level (aL0, aL1, ...)
//   p0  bool4 local          v#/t#  float4 locals filled from the stage input
//   vs < 3 outputs: oPos, oD0-1, oT0-7, oFog, oPts      vs_3_0: o[12] (relative addressing allowed)
//   ps outputs: oC0-3, oDepth
// Subroutines (label/call) are inlined; each inlined body and the main program sit in do { } while (false) so that a
// ret becomes a break.
#include "d3d9_shader.h"

#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>

namespace d3d9mtl {

bool g_float_emulation = true;

uint64_t PsKey::Hash() const {
    uint64_t h = 1469598103934665603ull;
    auto mix = [&h](uint64_t v) { for (int i = 0; i < 8; ++i) { h = (h ^ (v & 0xff)) * 1099511628211ull; v >>= 8; } };
    mix(depth_compare);
    mix(depth_fetch);
    mix(fetch4);
    for (TexType t : tex_type) mix(uint64_t(t));
    mix(alpha_func);
    mix(fog);
    mix(vs_writes_fog);
    mix(rt_mask);
    return h;
}

namespace {

enum RegType : uint32_t {
    kTemp = 0, kInput = 1, kConst = 2, kAddr = 3 /* ps: texture */, kRastOut = 4, kAttrOut = 5,
    kTexCrdOut = 6 /* vs_3_0: output */, kConstInt = 7, kColorOut = 8, kDepthOut = 9, kSampler = 10,
    kConst2 = 11, kConst3 = 12, kConst4 = 13, kConstBool = 14, kLoop = 15, kTempFloat16 = 16, kMisc = 17,
    kLabel = 18, kPredicate = 19,
};

enum Op : uint32_t {
    NOP = 0, MOV, ADD, SUB, MAD, MUL, RCP, RSQ, DP3, DP4, MIN, MAX, SLT, SGE, EXP, LOG, LIT, DST, LRP, FRC,
    M4x4, M4x3, M3x4, M3x3, M3x2, CALL, CALLNZ, LOOP, RET, ENDLOOP, LABEL, DCL, POW, CRS, SGN, ABS, NRM, SINCOS,
    REP, ENDREP, IF, IFC, ELSE, ENDIF, BREAK, BREAKC, MOVA, DEFB, DEFI,
    TEXCOORD = 64, TEXKILL, TEX, TEXBEM, TEXBEML, TEXREG2AR, TEXREG2GB, TEXM3x2PAD, TEXM3x2TEX, TEXM3x3PAD,
    TEXM3x3TEX, RESERVED0, TEXM3x3SPEC, TEXM3x3VSPEC, EXPP, LOGP, CND, DEF, TEXREG2RGB, TEXDP3TEX, TEXM3x2DEPTH,
    TEXDP3, TEXM3x3, TEXDEPTH, CMP, BEM, DP2ADD, DSX, DSY, TEXLDD, SETP, TEXLDL, BREAKP,
    PHASE = 0xFFFD, COMMENT = 0xFFFE, END = 0xFFFF,
};

enum SrcMod : uint32_t {
    kModNone = 0, kModNeg, kModBias, kModBiasNeg, kModSign, kModSignNeg, kModComp, kModX2, kModX2Neg, kModDz,
    kModDw, kModAbs, kModAbsNeg, kModNot,
};

// D3DDECLUSAGE
enum : uint8_t {
    kUsagePosition = 0, kUsageBlendWeight, kUsageBlendIndices, kUsageNormal, kUsagePSize, kUsageTexcoord,
    kUsageTangent, kUsageBinormal, kUsageTessFactor, kUsagePositionT, kUsageColor, kUsageFog, kUsageDepth,
    kUsageSample,
};

struct Param {
    uint32_t tok = 0;
    bool has_rel = false;
    uint32_t rel = 0;  // relative address token (SM2+), or a synthetic a0.x for vs_1_1
    uint32_t type() const { return ((tok >> 28) & 7) | ((tok >> 8) & 0x18); }
    uint32_t num() const { return tok & 0x7ff; }
    bool relative() const { return (tok >> 13) & 1; }
    uint32_t mask() const { return (tok >> 16) & 0xf; }
    uint32_t dst_mod() const { return (tok >> 20) & 0xf; }
    int shift() const { int s = (tok >> 24) & 0xf; return s >= 8 ? s - 16 : s; }
    uint32_t swizzle() const { return (tok >> 16) & 0xff; }
    uint32_t src_mod() const { return (tok >> 24) & 0xf; }
};

struct Instr {
    uint32_t op = 0;
    uint32_t controls = 0;
    bool predicated = false;
    bool coissue = false;
    bool has_dst = false;
    Param dst;
    Param pred;
    std::vector<Param> src;
    uint32_t dcl = 0;      // dcl token
    uint32_t raw[4] = {};  // def/defi/defb values
};

bool HasDst(uint32_t op) {
    switch (op) {
        case NOP: case CALL: case CALLNZ: case LOOP: case RET: case ENDLOOP: case LABEL: case REP: case ENDREP:
        case IF: case IFC: case ELSE: case ENDIF: case BREAK: case BREAKC: case BREAKP: case PHASE:
            return false;
        default:
            return true;
    }
}

// Shader model 1 has no instruction length: the source count per opcode.
int Sm1Sources(uint32_t op, bool pixel, int major, int minor) {
    const bool ps14 = pixel && major == 1 && minor >= 4;
    switch (op) {
        case NOP: case PHASE: case RET: case ENDLOOP: case ENDREP: case ELSE: case ENDIF: case BREAK: return 0;
        case MOV: case RCP: case RSQ: case EXP: case LOG: case LIT: case FRC: case ABS: case NRM: case EXPP:
        case LOGP: case MOVA: return 1;
        case ADD: case SUB: case MUL: case DP3: case DP4: case MIN: case MAX: case SLT: case SGE: case DST:
        case M4x4: case M4x3: case M3x4: case M3x3: case M3x2: case POW: case CRS: case BEM: return 2;
        case MAD: case LRP: case CND: case CMP: case SGN: case DP2ADD: return 3;
        case SINCOS: return 3;
        case TEXCOORD: case TEX: return ps14 ? 1 : 0;
        case TEXKILL: case TEXDEPTH: return 0;
        case TEXBEM: case TEXBEML: case TEXREG2AR: case TEXREG2GB: case TEXM3x2PAD: case TEXM3x2TEX:
        case TEXM3x3PAD: case TEXM3x3TEX: case TEXM3x3VSPEC: case TEXREG2RGB: case TEXDP3TEX: case TEXM3x2DEPTH:
        case TEXDP3: case TEXM3x3: return 1;
        case TEXM3x3SPEC: return 2;
        default: return -1;
    }
}

const char kComp[4] = {'x', 'y', 'z', 'w'};

std::string Fmt(const char* f, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, f);
    vsnprintf(buf, sizeof buf, f, ap);
    va_end(ap);
    return buf;
}

std::string SemName(Semantic s) { return Fmt("u%u_%u", unsigned(s.usage), unsigned(s.index)); }

// ---------------------------------------------------------------------------------------------------------------
// Parsing

struct Parsed {
    ShaderInfo info;
    std::vector<Instr> code;
};

bool ParseInto(const uint32_t* t, size_t max, Parsed& p) {
    ShaderInfo& s = p.info;
    if (max < 2) { s.error = "too short"; return false; }
    const uint32_t ver = t[0];
    if ((ver & 0xffff0000) == 0xffff0000) s.pixel = true;
    else if ((ver & 0xffff0000) == 0xfffe0000) s.pixel = false;
    else { s.error = Fmt("bad version token %08x", ver); return false; }
    s.major = (ver >> 8) & 0xff;
    s.minor = ver & 0xff;
    if (s.major < 1 || s.major > 3) { s.error = Fmt("unsupported shader model %d.%d", s.major, s.minor); return false; }
    const bool sm1 = s.major == 1;
    const bool rel_tokens = s.pixel ? s.major >= 3 : s.major >= 2;
    size_t i = 1;
    auto read_src = [&](Param& prm) -> bool {
        if (i >= max) return false;
        prm.tok = t[i++];
        if (prm.relative()) {
            prm.has_rel = true;
            if (rel_tokens) {
                if (i >= max) return false;
                prm.rel = t[i++];
            } else {
                prm.rel = 0x80000000u | (kAddr << 28) | (0u << 16);  // a0.x
            }
        }
        return true;
    };
    while (i < max) {
        const uint32_t tok = t[i++];
        const uint32_t op = tok & 0xffff;
        if (op == END) {
            s.tokens.assign(t, t + i);
            return true;
        }
        if (op == COMMENT) {
            i += (tok >> 16) & 0x7fff;
            continue;
        }
        Instr in;
        in.op = op;
        in.controls = (tok >> 16) & 0xff;
        in.predicated = (tok >> 28) & 1;
        in.coissue = (tok >> 30) & 1;
        const size_t len = sm1 ? 0 : ((tok >> 24) & 0xf);
        const size_t end = i + len;
        if (op == DCL) {
            if (i + 2 > max) break;
            in.dcl = t[i++];
            in.has_dst = true;
            in.dst.tok = t[i++];
        } else if (op == DEF || op == DEFI) {
            if (i + 5 > max) break;
            in.has_dst = true;
            in.dst.tok = t[i++];
            for (int k = 0; k < 4; ++k) in.raw[k] = t[i++];
        } else if (op == DEFB) {
            if (i + 2 > max) break;
            in.has_dst = true;
            in.dst.tok = t[i++];
            in.raw[0] = t[i++];
        } else if (sm1) {
            int n = Sm1Sources(op, s.pixel, s.major, s.minor);
            if (n < 0) { s.error = Fmt("unknown opcode %u in sm1 shader", op); return false; }
            if (HasDst(op)) {
                in.has_dst = true;
                if (!read_src(in.dst)) break;
            }
            for (int k = 0; k < n; ++k) {
                Param prm;
                if (!read_src(prm)) break;
                in.src.push_back(prm);
            }
        } else {
            if (HasDst(op)) {
                in.has_dst = true;
                if (!read_src(in.dst)) break;
            }
            if (in.predicated && i < end) read_src(in.pred);
            while (i < end) {
                Param prm;
                if (!read_src(prm)) break;
                in.src.push_back(prm);
            }
            i = end;
        }
        p.code.push_back(in);
    }
    s.error = "no end token";
    return false;
}

void Analyze(Parsed& p) {
    ShaderInfo& s = p.info;
    std::set<uint32_t> ps1_inputs_color, ps1_texcoords;
    auto note_read = [&](const Param& prm) {
        uint32_t ty = prm.type();
        if (ty == kConst) {
            if (prm.has_rel) s.rel_const = true;
            else s.max_const_f = std::max<int>(s.max_const_f, int(prm.num()));
        }
        if (prm.has_rel && Param{prm.rel}.type() == kConst) s.rel_const = true;
        if (s.pixel && s.major == 1) {
            if (ty == kInput) ps1_inputs_color.insert(prm.num());
            if (ty == kAddr && s.minor >= 4) ps1_texcoords.insert(prm.num());  // ps 1.4: t# are texcoords
        }
    };
    for (Instr& in : p.code) {
        switch (in.op) {
            case DCL: {
                const uint32_t ty = in.dst.type(), n = in.dst.num();
                if (ty == kSampler) {
                    uint32_t tt = (in.dcl >> 27) & 0xf;
                    if (n < 16) {
                        s.sampler_type[n] = tt == 3 ? TexType::kCube : tt == 4 ? TexType::k3D : TexType::k2D;
                        s.sampler_mask |= 1u << n;
                    }
                } else if (ty == kInput || (s.pixel && ty == kAddr)) {
                    IoReg r;
                    r.reg = n;
                    r.mask = uint8_t(in.dst.mask());
                    r.centroid = (in.dst.dst_mod() & 4) != 0;
                    if (s.pixel && s.major < 3) {
                        r.sem = ty == kInput ? Semantic{kUsageColor, uint8_t(n)} : Semantic{kUsageTexcoord, uint8_t(n)};
                        if (ty == kAddr) r.reg = 0x100 | n;  // t# (kept apart from v#)
                    } else {
                        r.sem = {uint8_t(in.dcl & 0x1f), uint8_t((in.dcl >> 16) & 0xf)};
                    }
                    s.inputs.push_back(r);
                } else if (ty == kTexCrdOut && !s.pixel && s.major >= 3) {
                    IoReg r;
                    r.reg = n;
                    r.mask = uint8_t(in.dst.mask());
                    r.sem = {uint8_t(in.dcl & 0x1f), uint8_t((in.dcl >> 16) & 0xf)};
                    s.outputs.push_back(r);
                }
                break;
            }
            case DEF: {
                ShaderInfo::DefF d;
                d.reg = in.dst.num();
                memcpy(d.v, in.raw, 16);
                s.def_f.push_back(d);
                break;
            }
            case DEFI: {
                ShaderInfo::DefI d;
                d.reg = in.dst.num();
                memcpy(d.v, in.raw, 16);
                s.def_i.push_back(d);
                break;
            }
            case DEFB:
                s.def_b.push_back({in.dst.num(), in.raw[0] != 0});
                break;
            default:
                break;
        }
        if (in.op == DCL || in.op == DEF || in.op == DEFI || in.op == DEFB) continue;
        for (const Param& prm : in.src) note_read(prm);
        if (in.has_dst) {
            const uint32_t ty = in.dst.type();
            if (ty == kColorOut) s.color_outputs |= uint8_t(1u << (in.dst.num() & 3));
            if (ty == kDepthOut) s.writes_depth = true;
            if (ty == kRastOut && in.dst.num() == 1) s.writes_fog = true;
            if (ty == kRastOut && in.dst.num() == 2) s.writes_psize = true;
            if (!s.pixel && s.major < 3) {
                if (ty == kRastOut && in.dst.num() == 0) s.outputs.push_back({0, {kUsagePosition, 0}, 0xf, false});
                if (ty == kRastOut && in.dst.num() == 1) s.outputs.push_back({1, {kUsageFog, 0}, 0x1, false});
                if (ty == kRastOut && in.dst.num() == 2) s.outputs.push_back({2, {kUsagePSize, 0}, 0x1, false});
                if (ty == kAttrOut) s.outputs.push_back({in.dst.num(), {kUsageColor, uint8_t(in.dst.num())}, 0xf, false});
                if (ty == kTexCrdOut) s.outputs.push_back({in.dst.num(), {kUsageTexcoord, uint8_t(in.dst.num())}, 0xf, false});
            }
        }
        // Samplers used by ps 1.x / implicit texture ops
        if (s.pixel && s.major == 1) {
            const uint32_t op = in.op;
            const bool samples = op == TEX || op == TEXBEM || op == TEXBEML || op == TEXREG2AR || op == TEXREG2GB ||
                                 op == TEXM3x2TEX || op == TEXM3x3TEX || op == TEXM3x3SPEC || op == TEXM3x3VSPEC ||
                                 op == TEXREG2RGB || op == TEXDP3TEX;
            if (samples && in.has_dst) s.sampler_mask |= 1u << (in.dst.num() & 15);
            if (s.minor < 4 && in.has_dst && in.dst.type() == kAddr && op >= TEXCOORD && op <= TEXDEPTH)
                ps1_texcoords.insert(in.dst.num());
        }
        if (in.op == TEX || in.op == TEXLDL || in.op == TEXLDD) {
            if (in.src.size() >= 2 && in.src[1].type() == kSampler) s.sampler_mask |= 1u << (in.src[1].num() & 15);
        }
    }
    if (s.rel_const) s.max_const_f = s.pixel ? 223 : 255;
    // dedupe vs < 3 outputs
    if (!s.pixel && s.major < 3) {
        std::vector<IoReg> u;
        for (const IoReg& r : s.outputs) {
            bool dup = false;
            for (const IoReg& q : u) dup |= q.sem == r.sem;
            if (!dup) u.push_back(r);
        }
        s.outputs = u;
    }
    if (s.pixel && s.major == 1) {
        s.inputs.clear();
        for (uint32_t n : ps1_inputs_color) if (n < 2) s.inputs.push_back({n, {kUsageColor, uint8_t(n)}, 0xf, false});
        for (uint32_t n : ps1_texcoords) if (n < 8) s.inputs.push_back({0x100 | n, {kUsageTexcoord, uint8_t(n)}, 0xf, false});
    }
    // ps 2.x: color inputs never declared but read (some compilers) still count
    if (s.pixel && s.major == 2) {
        for (const Instr& in : p.code) {
            for (const Param& prm : in.src) {
                bool known = false;
                uint32_t ty = prm.type();
                if (ty != kInput && ty != kAddr) continue;
                uint32_t reg = ty == kAddr ? (0x100 | prm.num()) : prm.num();
                for (const IoReg& r : s.inputs) known |= r.reg == reg;
                if (!known)
                    s.inputs.push_back({reg, ty == kAddr ? Semantic{kUsageTexcoord, uint8_t(prm.num())}
                                                         : Semantic{kUsageColor, uint8_t(prm.num())}, 0xf, false});
            }
        }
    }
}

// ---------------------------------------------------------------------------------------------------------------
// Code generation

const char* kPrelude = R"MSL(#include <metal_stdlib>
using namespace metal;

struct VsMisc { int4 i[16]; uint b; uint pad0[3]; float4 clip[8]; float4 point; };
struct PsMisc { int4 i[16]; uint b; float alpha_ref; float pad0[2]; float4 lod_bias[4]; float4 fog_color; float4 fog; float4 bumpenv[8]; };

static inline float4 d9mul(float4 a, float4 b) { return select(a * b, float4(0.0f), (a == 0.0f) || (b == 0.0f)); }
static inline float4 d9mad(float4 a, float4 b, float4 c) { return d9mul(a, b) + c; }
static inline float d9dp2(float4 a, float4 b) { float4 m = d9mul(a, b); return m.x + m.y; }
static inline float d9dp3(float4 a, float4 b) { float4 m = d9mul(a, b); return m.x + m.y + m.z; }
static inline float d9dp4(float4 a, float4 b) { float4 m = d9mul(a, b); return m.x + m.y + m.z + m.w; }
static inline float4 d9lit(float4 s) {
    float4 d = float4(1.0f, 0.0f, 0.0f, 1.0f);
    if (s.x > 0.0f) {
        d.y = s.x;
        if (s.y > 0.0f) d.z = pow(s.y, clamp(s.w, -127.9961f, 127.9961f));
    }
    return d;
}
static inline float4 d9nrm(float4 s) { float l = dot(s.xyz, s.xyz); return l > 0.0f ? s * rsqrt(l) : float4(0.0f); }
static inline float4 d9expp1(float x) { float f = floor(x); return float4(exp2(f), x - f, exp2(x), 1.0f); }
static inline float4 d9logp1(float x) {
    float a = abs(x);
    if (a == 0.0f) return float4(-INFINITY, 1.0f, -INFINITY, 1.0f);
    float e = floor(log2(a));
    return float4(e, a / exp2(e), log2(a), 1.0f);
}
static inline float4 d9pow(float a, float b) { return float4(pow(abs(a), b)); }
static inline int4 d9round(float4 v) { return int4(floor(v + 0.5f)); }
)MSL";

class Gen {
public:
    Gen(const Parsed& p, const VsKey* vk, const PsKey* pk) : p_(p), s_(p.info), vk_(vk), pk_(pk) {}

    Translation Run();

private:
    const Parsed& p_;
    const ShaderInfo& s_;
    const VsKey* vk_;
    const PsKey* pk_;
    std::string body_;
    int indent_ = 1;
    int loop_depth_ = 0;  // aL nesting
    int uid_ = 0;
    std::set<uint32_t> temps_;
    bool uses_a0_ = false, uses_p0_ = false, uses_vpos_ = false, uses_vface_ = false;
    bool rel_inputs_ = false, rel_outputs_ = false;
    std::vector<std::string> warnings_;
    std::string error_;
    std::map<uint32_t, std::pair<size_t, size_t>> labels_;  // label number -> instruction range (body)
    // per inlined frame: loop depth when the frame started, name of its ret flag (if any)
    struct Frame { int base_loops; std::string ret_flag; bool ret_used = false; };
    std::vector<Frame> frames_;
    int inline_depth_ = 0;
    // ps 1.x texm3x* state
    int texm_row_ = 0;
    uint32_t texm_regs_[3] = {};

    bool pixel() const { return s_.pixel; }
    int major() const { return s_.major; }
    int minor() const { return s_.minor; }
    void Line(const std::string& l) { body_.append(size_t(indent_) * 4, ' '); body_ += l; body_ += '\n'; }
    void Warn(const std::string& w) { if (warnings_.size() < 16) warnings_.push_back(w); }
    void Fail(const std::string& e) { if (error_.empty()) error_ = e; }

    std::string RelExpr(const Param& prm) {
        Param r{prm.rel};
        uint32_t c = (r.tok >> 16) & 3;
        if (r.type() == kLoop) return loop_depth_ > 0 ? Fmt("aL%d", loop_depth_ - 1) : "0";
        uses_a0_ = true;
        return Fmt("a0.%c", kComp[c]);
    }

    // Value of a float source register, before swizzle/modifiers.
    std::string RegValue(const Param& prm) {
        const uint32_t ty = prm.type(), n = prm.num();
        switch (ty) {
            case kTemp: temps_.insert(n); return Fmt("r%u", n);
            case kInput:
                if (prm.has_rel) { rel_inputs_ = true; return Fmt("vin_[clamp(%s + %u, 0, 15)]", RelExpr(prm).c_str(), n); }
                return Fmt("v%u", n);
            case kConst: case kConst2: case kConst3: case kConst4: {
                uint32_t base = n + (ty == kConst2 ? 2048 : ty == kConst3 ? 4096 : ty == kConst4 ? 6144 : 0);
                const int maxc = pixel() ? 223 : 255;
                if (prm.has_rel) return Fmt("C[clamp(%s + %u, 0, %d)]", RelExpr(prm).c_str(), base, maxc);
                if (int(base) > maxc) return "float4(0.0f)";
                return Fmt("C[%u]", base);
            }
            case kAddr:
                if (pixel()) {
                    if (major() == 1 && minor() >= 4) return Fmt("tc%u", n);
                    return Fmt("t%u", n);
                }
                uses_a0_ = true;
                return "float4(a0)";
            case kConstInt: return Fmt("float4(M.i[%u])", n & 15);
            case kConstBool: return Fmt("float4(float((M.b >> %uu) & 1u))", n & 15);
            case kLoop: return loop_depth_ > 0 ? Fmt("float4(float(aL%d))", loop_depth_ - 1) : "float4(0.0f)";
            case kMisc:
                if (n == 0) { uses_vpos_ = true; return "vpos_"; }
                uses_vface_ = true;
                return "float4(front_ ? 1.0f : -1.0f)";
            case kTempFloat16: return Fmt("r%u", n);
            case kPredicate: uses_p0_ = true; return "float4(p0)";
            case kColorOut: return Fmt("oC%u", n & 3);   // ps 1.x reads of r0 never land here; harmless
            case kTexCrdOut: if (!pixel() && major() >= 3) return Fmt("o[%u]", n); return Fmt("oT%u", n & 7);
            default:
                Warn(Fmt("source register type %u", ty));
                return "float4(0.0f)";
        }
    }

    std::string SwizzleStr(uint32_t sw) {
        if (sw == 0xe4) return "";
        std::string r = ".";
        for (int k = 0; k < 4; ++k) r += kComp[(sw >> (2 * k)) & 3];
        return r;
    }

    // Full float4 source expression.
    std::string Src(const Param& prm) {
        std::string e = RegValue(prm) + SwizzleStr(prm.swizzle());
        if (e.compare(0, 6, "float4") == 0 && prm.swizzle() != 0xe4) e = "(" + RegValue(prm) + ")" + SwizzleStr(prm.swizzle());
        switch (prm.src_mod()) {
            case kModNone: return e;
            case kModNeg: return "(-" + e + ")";
            case kModBias: return "(" + e + " - 0.5f)";
            case kModBiasNeg: return "(0.5f - " + e + ")";
            case kModSign: return "(2.0f * " + e + " - 1.0f)";
            case kModSignNeg: return "(1.0f - 2.0f * " + e + ")";
            case kModComp: return "(1.0f - " + e + ")";
            case kModX2: return "(2.0f * " + e + ")";
            case kModX2Neg: return "(-2.0f * " + e + ")";
            case kModDz: return "(" + e + " / " + e + ".z)";
            case kModDw: return "(" + e + " / " + e + ".w)";
            case kModAbs: return "abs(" + e + ")";
            case kModAbsNeg: return "(-abs(" + e + "))";
            default: return e;
        }
    }
    // One component of a source (scalar instructions): the replicate swizzle's component.
    std::string SrcScalar(const Param& prm, int which = -1) {
        uint32_t sw = prm.swizzle();
        int c;
        if (which >= 0) c = (sw >> (2 * which)) & 3;
        else {
            bool rep = ((sw & 3) == ((sw >> 2) & 3)) && ((sw & 3) == ((sw >> 4) & 3)) && ((sw & 3) == ((sw >> 6) & 3));
            c = rep ? int(sw & 3) : int((sw >> 6) & 3);  // no replicate swizzle: .w (vs_1_1 rule)
        }
        Param q = prm;
        q.tok = (q.tok & ~(0xffu << 16)) | (0xe4u << 16);
        return "float4(" + Src(q) + ")." + kComp[c];
    }
    // Source k of a matrix instruction: the register after src1 by k.
    Param Row(const Param& prm, uint32_t k) {
        Param q = prm;
        q.tok = (q.tok & ~0x7ffu) | ((prm.num() + k) & 0x7ff);
        return q;
    }

    std::string BoolSrc(const Param& prm) {
        const uint32_t ty = prm.type();
        std::string e;
        if (ty == kConstBool) e = Fmt("(((M.b >> %uu) & 1u) != 0u)", prm.num() & 15);
        else if (ty == kPredicate) { uses_p0_ = true; e = Fmt("p0.%c", kComp[prm.swizzle() & 3]); }
        else e = "(" + SrcScalar(prm, 0) + " != 0.0f)";
        if (prm.src_mod() == kModNot) e = "(!" + e + ")";
        return e;
    }

    static const char* CmpOp(uint32_t c) {
        switch (c) {
            case 1: return ">"; case 2: return "=="; case 3: return ">="; case 4: return "<"; case 5: return "!=";
            case 6: return "<="; default: return "!=";
        }
    }

    std::string MaskStr(uint32_t m) {
        std::string r;
        for (int k = 0; k < 4; ++k) if (m & (1u << k)) r += kComp[k];
        return r;
    }

    // Writes a float4 expression to the instruction's destination with mask/saturate/shift/predicate.
    void Write(const Instr& in, const std::string& value) {
        const Param& d = in.dst;
        uint32_t mask = d.mask();
        if (!mask) return;
        std::string v = value;
        const int sh = d.shift();
        if (sh > 0) v = Fmt("(%s * %.1ff)", v.c_str(), double(1 << sh));
        else if (sh < 0) v = Fmt("(%s * %gf)", v.c_str(), 1.0 / double(1 << -sh));
        if (d.dst_mod() & 1) v = "saturate(" + v + ")";
        const uint32_t ty = d.type(), n = d.num();
        std::string name;
        bool scalar = false, is_int = false;
        switch (ty) {
            case kTemp: case kTempFloat16: temps_.insert(n); name = Fmt("r%u", n); break;
            case kAddr:
                if (pixel()) { name = Fmt("t%u", n); break; }
                uses_a0_ = true;
                name = "a0";
                is_int = true;
                break;
            case kRastOut:
                if (n == 0) name = "oPos";
                else { name = n == 1 ? "oFog" : "oPts"; scalar = true; }
                break;
            case kAttrOut: name = Fmt("oD%u", n & 1); break;
            case kTexCrdOut:
                if (!pixel() && major() >= 3) {
                    if (d.has_rel) { rel_outputs_ = true; name = Fmt("o[clamp(%s + %u, 0, 11)]", RelExpr(d).c_str(), n); }
                    else name = Fmt("o[%u]", n < 12 ? n : 11);
                } else {
                    name = Fmt("oT%u", n & 7);
                }
                break;
            case kColorOut: name = Fmt("oC%u", n & 3); break;
            case kDepthOut: name = "oDepth"; scalar = true; break;
            case kPredicate: {
                uses_p0_ = true;
                std::string m = MaskStr(mask);
                Line(Fmt("p0.%s = (%s).%s;", m.c_str(), value.c_str(), m.c_str()));
                return;
            }
            default:
                Warn(Fmt("destination register type %u", ty));
                return;
        }
        if (scalar) {
            int c = 0;
            while (!(mask & (1u << c))) ++c;
            std::string assign = Fmt("%s = float4(%s).%c;", name.c_str(), v.c_str(), kComp[c]);
            if (in.predicated) Line(Fmt("if (%s) %s", PredComp(in.pred, c).c_str(), assign.c_str()));
            else Line(assign);
            return;
        }
        std::string m = MaskStr(mask);
        if (is_int) {
            const bool floor_mode = !pixel() && major() == 1;  // vs_1_1 mov a0: round down
            std::string iv = floor_mode ? "int4(floor(" + value + "))" : "d9round(" + value + ")";
            if (in.predicated) Line(Fmt("a0.%s = select(a0.%s, (%s).%s, %s);", m.c_str(), m.c_str(), iv.c_str(), m.c_str(), PredMask(in.pred, mask).c_str()));
            else Line(Fmt("a0.%s = (%s).%s;", m.c_str(), iv.c_str(), m.c_str()));
            return;
        }
        if (in.predicated)
            Line(Fmt("%s.%s = select(%s.%s, float4(%s).%s, %s);", name.c_str(), m.c_str(), name.c_str(), m.c_str(), v.c_str(),
                     m.c_str(), PredMask(in.pred, mask).c_str()));
        else if (mask == 0xf)
            Line(Fmt("%s = %s;", name.c_str(), v.c_str()));
        else
            Line(Fmt("%s.%s = float4(%s).%s;", name.c_str(), m.c_str(), v.c_str(), m.c_str()));
    }
    std::string PredComp(const Param& pr, int c) {
        uses_p0_ = true;
        std::string e = Fmt("p0.%c", kComp[(pr.swizzle() >> (2 * c)) & 3]);
        return pr.src_mod() == kModNot ? "!" + e : e;
    }
    std::string PredMask(const Param& pr, uint32_t mask) {
        uses_p0_ = true;
        std::string comps;
        for (int c = 0; c < 4; ++c) if (mask & (1u << c)) comps += kComp[(pr.swizzle() >> (2 * c)) & 3];
        std::string e = "p0." + comps;
        if (comps.size() == 1) e = "p0." + comps;
        return pr.src_mod() == kModNot ? "!" + e : e;
    }

    // --- texture sampling ---
    TexType SamplerType(uint32_t n) const {
        if (pixel() && major() == 1 && pk_) return pk_->tex_type[n & 15];
        return s_.sampler_type[n & 15];
    }
    std::string TexName(uint32_t n) const { return pixel() ? Fmt("t_%u", n) : Fmt("vt_%u", n); }
    std::string SampName(uint32_t n) const { return pixel() ? Fmt("s_%u", n) : Fmt("vs_%u", n); }
    bool DepthCompare(uint32_t n) const { return pixel() && pk_ && ((pk_->depth_compare >> n) & 1) && SamplerType(n) == TexType::k2D; }
    bool DepthFetch(uint32_t n) const { return pixel() && pk_ && ((pk_->depth_fetch >> n) & 1) && SamplerType(n) == TexType::k2D; }
    bool Fetch4(uint32_t n) const { return pixel() && pk_ && ((pk_->fetch4 >> n) & 1) && SamplerType(n) == TexType::k2D; }

    // mode: 0 implicit lod, 1 projected, 2 bias (coord.w), 3 explicit lod (coord.w), 4 gradients
    std::string Sample(uint32_t n, const std::string& coord_in, int mode, const std::string& dx = "", const std::string& dy = "") {
        n &= 15;
        const TexType tt = SamplerType(n);
        const std::string t = TexName(n), s = SampName(n);
        std::string c = "float4(" + coord_in + ")";
        if (mode == 1) c = "(" + c + " / " + c + ".w)";
        const char* sw = tt == TexType::k2D ? ".xy" : ".xyz";
        const std::string uv = c + sw;
        std::string bias = pixel() ? Fmt("M.lod_bias[%u].%c", n >> 2, kComp[n & 3]) : "0.0f";
        if (DepthCompare(n)) {
            // D3D9 hardware shadow maps: (ref <= depth) filtered, ref = z (projected when texldp)
            if (mode == 3) return Fmt("float4(%s.sample_compare(shadow_s_, %s, saturate(%s.z), level(0)))", t.c_str(), uv.c_str(), c.c_str());
            return Fmt("float4(%s.sample_compare(shadow_s_, %s, saturate(%s.z)))", t.c_str(), uv.c_str(), c.c_str());
        }
        if (Fetch4(n) && !DepthCompare(n)) {
            // ATI Fetch4: the 2x2 footprint's single channel as rgba. D3D9 samples from the texel corner, so move by
            // (almost) half a texel; gather order (-,+) (+,+) (+,-) (-,-) becomes D3D9's b r g a.
            const std::string fc = Fmt("(%s + (1.0f - 1.0f / 256.0f) / (2.0f * float2(%s.get_width(), %s.get_height())))",
                                       uv.c_str(), t.c_str(), t.c_str());
            if (DepthFetch(n)) return Fmt("(%s.gather(%s, %s).zxyw)", t.c_str(), s.c_str(), fc.c_str());
            return Fmt("(%s.gather(%s, %s, int2(0), component::x).zxyw)", t.c_str(), s.c_str(), fc.c_str());
        }
        std::string opt;
        if (!pixel()) opt = mode == 4 ? "" : Fmt(", level(%s.w)", c.c_str());  // vertex textures: explicit lod only
        else if (mode == 0 || mode == 1) opt = Fmt(", bias(%s)", bias.c_str());
        else if (mode == 2) opt = Fmt(", bias(%s.w + %s)", c.c_str(), bias.c_str());
        else if (mode == 3) opt = Fmt(", level(%s.w)", c.c_str());
        else if (mode == 4) {
            const char* g = tt == TexType::k2D ? "gradient2d" : tt == TexType::kCube ? "gradientcube" : "gradient3d";
            opt = Fmt(", %s(float4(%s)%s, float4(%s)%s)", g, dx.c_str(), sw, dy.c_str(), sw);
        }
        if (DepthFetch(n)) return Fmt("float4(%s.sample(%s, %s%s))", t.c_str(), s.c_str(), uv.c_str(), opt.c_str());
        return Fmt("%s.sample(%s, %s%s)", t.c_str(), s.c_str(), uv.c_str(), opt.c_str());
    }

    void EmitRange(size_t begin, size_t end);
    void EmitInstr(const Instr& in, size_t idx);
    void Inline(uint32_t label);
    void CloseLoop() {
        --indent_;
        Line("}");
        --indent_;
        Line("}");
        // a ret inside the loop: leave the enclosing loop too (or the frame's do/while)
        if (!frames_.empty() && frames_.back().ret_used) Line(Fmt("if (%s) break;", frames_.back().ret_flag.c_str()));
    }

    std::string Arith(const Instr& in);
    std::string Header(const std::string& entry_body);
    std::vector<Semantic> ps_inputs_out_;
};

std::string Gen::Arith(const Instr& in) {
    const auto& S = in.src;
    auto src = [&](size_t k) { return k < S.size() ? Src(S[k]) : std::string("float4(0.0f)"); };
    auto sca = [&](size_t k) { return k < S.size() ? SrcScalar(S[k]) : std::string("0.0f"); };
    const bool fe = g_float_emulation;
    switch (in.op) {
        case MOV: return src(0);
        case MOVA: return src(0);
        case ADD: return "(" + src(0) + " + " + src(1) + ")";
        case SUB: return "(" + src(0) + " - " + src(1) + ")";
        case MUL: return fe ? "d9mul(" + src(0) + ", " + src(1) + ")" : "(" + src(0) + " * " + src(1) + ")";
        case MAD: return fe ? "d9mad(" + src(0) + ", " + src(1) + ", " + src(2) + ")"
                            : "(" + src(0) + " * " + src(1) + " + " + src(2) + ")";
        case RCP: return "float4(1.0f / " + sca(0) + ")";
        case RSQ: return "float4(rsqrt(abs(" + sca(0) + ")))";
        case DP3: return fe ? "float4(d9dp3(" + src(0) + ", " + src(1) + "))"
                            : "float4(dot(float4(" + src(0) + ").xyz, float4(" + src(1) + ").xyz))";
        case DP4: return fe ? "float4(d9dp4(" + src(0) + ", " + src(1) + "))"
                            : "float4(dot(" + src(0) + ", " + src(1) + "))";
        case MIN: return "min(" + src(0) + ", " + src(1) + ")";
        case MAX: return "max(" + src(0) + ", " + src(1) + ")";
        case SLT: return "select(float4(0.0f), float4(1.0f), " + src(0) + " < " + src(1) + ")";
        case SGE: return "select(float4(0.0f), float4(1.0f), " + src(0) + " >= " + src(1) + ")";
        case EXP: return "float4(exp2(" + sca(0) + "))";
        case EXPP: return (!pixel() && major() == 1) ? "d9expp1(" + sca(0) + ")" : "float4(exp2(" + sca(0) + "))";
        case LOG: return "float4(log2(abs(" + sca(0) + ")))";
        case LOGP: return (!pixel() && major() == 1) ? "d9logp1(" + sca(0) + ")" : "float4(log2(abs(" + sca(0) + ")))";
        case LIT: return "d9lit(" + src(0) + ")";
        case DST: return "float4(1.0f, float4(" + src(0) + ").y * float4(" + src(1) + ").y, float4(" + src(0) + ").z, float4(" + src(1) + ").w)";
        case LRP: return "mix(" + src(2) + ", " + src(1) + ", " + src(0) + ")";
        case FRC: return "fract(" + src(0) + ")";
        case POW: return "d9pow(" + sca(0) + ", " + sca(1) + ")";
        case CRS: return "float4(cross(float4(" + src(0) + ").xyz, float4(" + src(1) + ").xyz), 0.0f)";
        case SGN: return "sign(" + src(0) + ")";
        case ABS: return "abs(" + src(0) + ")";
        case NRM: return "d9nrm(" + src(0) + ")";
        case SINCOS: {
            std::string x = sca(0);
            return "float4(cos(" + x + "), sin(" + x + "), 0.0f, 0.0f)";
        }
        case CMP: return "select(" + src(2) + ", " + src(1) + ", " + src(0) + " >= 0.0f)";
        case CND: return "select(" + src(2) + ", " + src(1) + ", " + src(0) + " > 0.5f)";
        case DP2ADD: {
            std::string d = fe ? "d9dp2(" + src(0) + ", " + src(1) + ")" : "dot(float4(" + src(0) + ").xy, float4(" + src(1) + ").xy)";
            return "float4(" + d + " + " + sca(2) + ")";
        }
        case DSX: return "dfdx(" + src(0) + ")";
        case DSY: return "dfdy(" + src(0) + ")";
        case M4x4: case M4x3: case M3x4: case M3x3: case M3x2: {
            int rows = in.op == M4x4 || in.op == M3x4 ? 4 : in.op == M4x3 || in.op == M3x3 ? 3 : 2;
            bool four = in.op == M4x4 || in.op == M4x3;
            std::string a = src(0);
            std::string r = "float4(";
            for (int k = 0; k < 4; ++k) {
                if (k) r += ", ";
                if (k >= rows) { r += "0.0f"; continue; }
                std::string b = S.size() > 1 ? Src(Row(S[1], uint32_t(k))) : "float4(0.0f)";
                if (four) r += fe ? "d9dp4(" + a + ", " + b + ")" : "dot(" + a + ", " + b + ")";
                else r += fe ? "d9dp3(" + a + ", " + b + ")" : "dot(float4(" + a + ").xyz, float4(" + b + ").xyz)";
            }
            return r + ")";
        }
        default:
            return "";
    }
}

void Gen::Inline(uint32_t label) {
    auto it = labels_.find(label);
    if (it == labels_.end()) { Warn(Fmt("call to missing label %u", label)); return; }
    if (inline_depth_ >= 8) { Fail("subroutine nesting too deep"); return; }
    ++inline_depth_;
    Frame f;
    f.base_loops = loop_depth_;
    f.ret_flag = Fmt("ret_%d", uid_++);
    Line(Fmt("bool %s = false;", f.ret_flag.c_str()));
    Line("do {");
    ++indent_;
    frames_.push_back(f);
    EmitRange(it->second.first, it->second.second);
    frames_.pop_back();
    --indent_;
    Line("} while (false);");
    --inline_depth_;
}

void Gen::EmitRange(size_t begin, size_t end) {
    for (size_t k = begin; k < end && error_.empty(); ++k) EmitInstr(p_.code[k], k);
}

void Gen::EmitInstr(const Instr& in, size_t idx) {
    (void)idx;
    const auto& S = in.src;
    switch (in.op) {
        case NOP: case DCL: case DEF: case DEFI: case DEFB: case PHASE: case LABEL:
            return;
        case RET: {
            if (frames_.empty()) return;
            Frame& f = frames_.back();
            if (loop_depth_ > f.base_loops) {
                f.ret_used = true;
                Line(Fmt("{ %s = true; break; }", f.ret_flag.c_str()));
            } else {
                Line("break;");
            }
            return;
        }
        case CALL:
            if (!S.empty()) Inline(S[0].num());
            return;
        case CALLNZ:
            if (S.size() >= 2) {
                Line("if (" + BoolSrc(S[1]) + ") {");
                ++indent_;
                Inline(S[0].num());
                --indent_;
                Line("}");
            }
            return;
        case IF:
            if (!S.empty()) Line("if (" + BoolSrc(S[0]) + ") {");
            ++indent_;
            return;
        case IFC:
            if (S.size() >= 2) Line(Fmt("if (%s %s %s) {", SrcScalar(S[0], 0).c_str(), CmpOp(in.controls & 7), SrcScalar(S[1], 0).c_str()));
            ++indent_;
            return;
        case ELSE:
            --indent_;
            Line("} else {");
            ++indent_;
            return;
        case ENDIF:
            --indent_;
            Line("}");
            return;
        case BREAK:
            Line("break;");
            return;
        case BREAKC:
            if (S.size() >= 2) Line(Fmt("if (%s %s %s) break;", SrcScalar(S[0], 0).c_str(), CmpOp(in.controls & 7), SrcScalar(S[1], 0).c_str()));
            return;
        case BREAKP:
            if (!S.empty()) Line("if (" + BoolSrc(S[0]) + ") break;");
            return;
        case LOOP: {
            const uint32_t ireg = S.size() >= 2 ? (S[1].num() & 15) : 0;
            const int d = loop_depth_++;
            const int u = uid_++;
            Line(Fmt("{ int4 l_%d = M.i[%u]; int aL%d = l_%d.y;", u, ireg, d, u));
            ++indent_;
            Line(Fmt("for (int k_%d = 0; k_%d < min(l_%d.x, 255); ++k_%d, aL%d += l_%d.z) {", u, u, u, u, d, u));
            ++indent_;
            return;
        }
        case REP: {
            const uint32_t ireg = !S.empty() ? (S[0].num() & 15) : 0;
            const int u = uid_++;
            ++loop_depth_;  // rep has no aL, but a nested aL refers to the enclosing loop: keep a placeholder
            Line(Fmt("{ int aL%d = %s;", loop_depth_ - 1, loop_depth_ > 1 ? Fmt("aL%d", loop_depth_ - 2).c_str() : "0"));
            ++indent_;
            Line(Fmt("for (int k_%d = 0; k_%d < min(M.i[%u].x, 255); ++k_%d) {", u, u, ireg, u));
            ++indent_;
            return;
        }
        case ENDLOOP: case ENDREP:
            --loop_depth_;
            CloseLoop();
            return;
        case SETP:
            if (S.size() >= 2) Write(in, Fmt("(%s %s %s)", Src(S[0]).c_str(), CmpOp(in.controls & 7), Src(S[1]).c_str()));
            return;
        case TEXKILL: {
            // ps >= 2: components in the write mask; ps 1.x: xyz of the texture coordinate
            uint32_t mask = in.dst.mask();
            std::string reg;
            if (pixel() && major() == 1) {
                if (minor() >= 4 && in.dst.type() == kTemp) { temps_.insert(in.dst.num()); reg = Fmt("r%u", in.dst.num()); }
                else reg = Fmt("tc%u", in.dst.num() & 7);
                mask = 0x7;
            } else {
                Param q = in.dst;
                q.tok = (q.tok & ~(0xffu << 16)) | (0xe4u << 16);
                reg = RegValue(q);
            }
            std::string m = MaskStr(mask ? mask : 0xf);
            Line(Fmt("if (any(float4(%s).%s < 0.0f)) discard_fragment();", reg.c_str(), m.c_str()));
            return;
        }
        case TEX: {
            if (major() >= 2) {
                if (S.size() < 2) return;
                const int mode = (in.controls & 3) == 1 ? 1 : (in.controls & 3) == 2 ? 2 : 0;
                Param sp = S[1];
                std::string v = Sample(sp.num(), Src(S[0]), mode) + SwizzleStr(sp.swizzle());
                Write(in, v);
            } else if (minor() >= 4) {
                // texld r#, t#/r# (DZ/DW modifiers project)
                Write(in, Sample(in.dst.num(), S.empty() ? "float4(0.0f)" : Src(S[0]), 0));
            } else {
                const uint32_t n = in.dst.num() & 7;
                Write(in, Sample(n, Fmt("tc%u", n), 0));
            }
            return;
        }
        case TEXLDL:
            if (S.size() >= 2) Write(in, Sample(S[1].num(), Src(S[0]), 3) + SwizzleStr(S[1].swizzle()));
            return;
        case TEXLDD:
            if (S.size() >= 4) Write(in, Sample(S[1].num(), Src(S[0]), 4, Src(S[2]), Src(S[3])) + SwizzleStr(S[1].swizzle()));
            return;
        case TEXCOORD:
            if (minor() >= 4) Write(in, S.empty() ? "float4(0.0f)" : "float4(float4(" + Src(S[0]) + ").xyz, 1.0f)");
            else Write(in, Fmt("saturate(tc%u)", in.dst.num() & 7));
            return;
        case TEXBEM: case TEXBEML: {
            // u' = u + m00*r + m10*g, v' = v + m01*r + m11*g (stage = destination)
            const uint32_t n = in.dst.num() & 7;
            const std::string sv = S.empty() ? "float4(0.0f)" : Src(S[0]);
            std::string uv = Fmt("float4(tc%u.x + M.bumpenv[%u].x * float4(%s).x + M.bumpenv[%u].z * float4(%s).y, "
                                 "tc%u.y + M.bumpenv[%u].y * float4(%s).x + M.bumpenv[%u].w * float4(%s).y, 0.0f, 1.0f)",
                                 n, n, sv.c_str(), n, sv.c_str(), n, n, sv.c_str(), n, sv.c_str());
            std::string smp = Sample(n, uv, 0);
            if (in.op == TEXBEML) Warn("texbeml luminance ignored");
            Write(in, smp);
            return;
        }
        case TEXREG2AR: case TEXREG2GB: case TEXREG2RGB: {
            const uint32_t n = in.dst.num() & 7;
            const std::string sv = S.empty() ? "float4(0.0f)" : Src(S[0]);
            const char* sw = in.op == TEXREG2AR ? ".wxxx" : in.op == TEXREG2GB ? ".yzzz" : ".xyzz";
            Write(in, Sample(n, "float4(" + sv + ")" + sw, 0));
            return;
        }
        case TEXM3x2PAD: case TEXM3x3PAD: {
            texm_regs_[texm_row_ < 3 ? texm_row_ : 2] = in.dst.num() & 7;
            ++texm_row_;
            Line(Fmt("float texm_%d = dot(tc%u.xyz, float4(%s).xyz);", texm_row_ - 1, in.dst.num() & 7, S.empty() ? "float4(0.0f)" : Src(S[0]).c_str()));
            return;
        }
        case TEXM3x2TEX: case TEXM3x2DEPTH: case TEXM3x3TEX: case TEXM3x3: case TEXM3x3SPEC: case TEXM3x3VSPEC: {
            const uint32_t n = in.dst.num() & 7;
            const std::string sv = S.empty() ? "float4(0.0f)" : Src(S[0]);
            Line(Fmt("float texm_%d = dot(tc%u.xyz, float4(%s).xyz);", texm_row_, n, sv.c_str()));
            const int rows = texm_row_ + 1;
            texm_row_ = 0;
            std::string v = rows == 2 ? "float4(texm_0, texm_1, 0.0f, 1.0f)" : "float4(texm_0, texm_1, texm_2, 1.0f)";
            if (in.op == TEXM3x2DEPTH) { Warn("texm3x2depth"); Write(in, v); return; }
            if (in.op == TEXM3x3) { Write(in, v); return; }
            if (in.op == TEXM3x3SPEC || in.op == TEXM3x3VSPEC) {
                std::string e = in.op == TEXM3x3SPEC ? (S.size() > 1 ? Src(S[1]) : "float4(0.0f)")
                                                     : Fmt("float4(tc%u.w, tc%u.w, tc%u.w, 0.0f)", texm_regs_[0], texm_regs_[1], n);
                Line(Fmt("float3 texn_ = %s.xyz;", v.c_str()));
                v = Fmt("float4(2.0f * dot(texn_, float4(%s).xyz) / dot(texn_, texn_) * texn_ - float4(%s).xyz, 1.0f)", e.c_str(), e.c_str());
            }
            Write(in, Sample(n, v, 0));
            return;
        }
        case TEXDP3TEX: {
            const uint32_t n = in.dst.num() & 7;
            Write(in, Sample(n, Fmt("float4(dot(tc%u.xyz, float4(%s).xyz), 0.0f, 0.0f, 1.0f)", n, S.empty() ? "float4(0.0f)" : Src(S[0]).c_str()), 0));
            return;
        }
        case TEXDP3: {
            const uint32_t n = in.dst.num() & 7;
            Write(in, Fmt("float4(dot(tc%u.xyz, float4(%s).xyz))", n, S.empty() ? "float4(0.0f)" : Src(S[0]).c_str()));
            return;
        }
        case TEXDEPTH:
            Warn("texdepth");
            return;
        case BEM: {
            if (S.size() < 2) return;
            const uint32_t n = in.dst.num() & 7;
            std::string a = Src(S[0]), b = Src(S[1]);
            Write(in, Fmt("float4(float4(%s).x + M.bumpenv[%u].x * float4(%s).x + M.bumpenv[%u].z * float4(%s).y, "
                          "float4(%s).y + M.bumpenv[%u].y * float4(%s).x + M.bumpenv[%u].w * float4(%s).y, 0.0f, 0.0f)",
                          a.c_str(), n, b.c_str(), n, b.c_str(), a.c_str(), n, b.c_str(), n, b.c_str()));
            return;
        }
        default: {
            std::string e = Arith(in);
            if (e.empty()) { Warn(Fmt("opcode %u not translated", in.op)); return; }
            if (in.has_dst) Write(in, e);
            return;
        }
    }
}

Translation Gen::Run() {
    Translation tr;
    // label ranges; main program ends at the first label
    size_t main_end = p_.code.size();
    for (size_t k = 0; k < p_.code.size(); ++k) {
        if (p_.code[k].op != LABEL) continue;
        if (main_end == p_.code.size()) main_end = k;
        size_t e = k + 1;
        while (e < p_.code.size() && p_.code[e].op != LABEL) ++e;
        if (!p_.code[k].src.empty()) labels_[p_.code[k].src[0].num()] = {k + 1, e};
    }
    frames_.push_back({0, "ret_main", false});
    indent_ = 2;
    EmitRange(0, main_end);
    frames_.pop_back();
    if (!error_.empty()) { tr.error = error_; return tr; }
    tr.msl = Header(body_);
    for (const std::string& w : warnings_) tr.error += (tr.error.empty() ? "warning: " : "; ") + w;
    // warnings are not fatal: the device logs tr.error when msl is non-empty
    tr.ps_inputs = ps_inputs_out_;
    return tr;
}

Semantic MakeSem(uint8_t u, uint8_t i) { Semantic s; s.usage = u; s.index = i; return s; }

std::string DefaultFor(Semantic s) {
    if (s.usage == kUsageColor || s.usage == kUsageFog) return "float4(1.0f)";
    return "float4(0.0f)";
}

std::vector<Semantic> PsInputsOf(const ShaderInfo& s) {
    std::vector<Semantic> r;
    for (const IoReg& io : s.inputs) {
        bool dup = false;
        for (const Semantic& q : r) dup |= q == io.sem;
        if (!dup) r.push_back(io.sem);
    }
    return r;
}

std::string Gen::Header(const std::string& body) {
    std::string h = kPrelude;
    std::string pre, post, args;
    auto decl_temps = [&]() {
        std::string d;
        for (uint32_t t : temps_) d += Fmt("    float4 r%u = float4(0.0f);\n", t);
        if (uses_a0_) d += "    int4 a0 = int4(0);\n";
        if (uses_p0_) d += "    bool4 p0 = bool4(false);\n";
        d += "    bool ret_main = false;\n    (void)ret_main;\n";
        return d;
    };
    auto tex_args = [&](bool vertex) {
        std::string a;
        for (uint32_t n = 0; n < 16; ++n) {
            if (!((s_.sampler_mask >> n) & 1)) continue;
            if (vertex && n >= 4) continue;
            const TexType tt = SamplerType(n);
            const char* type = tt == TexType::kCube ? "texturecube<float>" : tt == TexType::k3D ? "texture3d<float>" : "texture2d<float>";
            if (DepthCompare(n) || DepthFetch(n)) type = "depth2d<float>";
            a += Fmt(",\n    %s %s [[texture(%u)]], sampler %s [[sampler(%u)]]", type, TexName(n).c_str(), n, SampName(n).c_str(), n);
        }
        return a;
    };

    if (!pixel()) {
        const VsKey key = vk_ ? *vk_ : VsKey();
        // inputs
        h += "struct VIn {\n";
        bool any_in = false;
        for (const IoReg& io : s_.inputs) {
            const uint32_t r = io.reg & 15;
            const AttrKind k = key.attr[r];
            const char* ty = k == AttrKind::kUByte4 ? "uchar4" : k == AttrKind::kShort2 ? "short2" : k == AttrKind::kShort4 ? "short4" : "float4";
            h += Fmt("    %s v%u [[attribute(%u)]];\n", ty, r, r);
            any_in = true;
            const char* conv = k == AttrKind::kShort2 ? "float4(float2(vin.v%u), 0.0f, 1.0f)" : k == AttrKind::kFloat ? "vin.v%u" : "float4(vin.v%u)";
            pre += Fmt("    float4 v%u = ", r) + Fmt(conv, r) + ";\n";
        }
        if (rel_inputs_) {
            pre += "    float4 vin_[16];\n    for (int k = 0; k < 16; ++k) vin_[k] = float4(0.0f);\n";
            for (const IoReg& io : s_.inputs) pre += Fmt("    vin_[%u] = v%u;\n", io.reg & 15, io.reg & 15);
        }
        h += "};\n";
        // outputs
        h += "struct VOut {\n    float4 pos [[position, invariant]];\n";
        for (const Semantic& sem : key.ps_inputs) h += Fmt("    float4 %s [[user(%s)]];\n", SemName(sem).c_str(), SemName(sem).c_str());
        if (key.point_size) h += "    float psize [[point_size]];\n";
        if (key.clip_mask) h += "    float clip [[clip_distance]] [8];\n";
        h += "};\n";
        pre += decl_temps();
        if (major() >= 3) {
            pre += "    float4 o[12];\n    for (int k = 0; k < 12; ++k) o[k] = float4(0.0f);\n";
        } else {
            pre += "    float4 oPos = float4(0.0f), oD0 = float4(0.0f), oD1 = float4(0.0f);\n";
            pre += "    float4 oT0 = float4(0.0f), oT1 = float4(0.0f), oT2 = float4(0.0f), oT3 = float4(0.0f);\n";
            pre += "    float4 oT4 = float4(0.0f), oT5 = float4(0.0f), oT6 = float4(0.0f), oT7 = float4(0.0f);\n";
            pre += "    float oFog = 0.0f, oPts = 0.0f;\n    (void)oFog; (void)oPts;\n";
        }
        auto value_of = [&](Semantic sem, std::string& out) -> bool {
            if (major() >= 3) {
                for (const IoReg& io : s_.outputs)
                    if (io.sem == sem) { out = Fmt("o[%u]", io.reg < 12 ? io.reg : 11); return true; }
                return false;
            }
            for (const IoReg& io : s_.outputs) {
                if (!(io.sem == sem)) continue;
                if (sem.usage == kUsagePosition) out = "oPos";
                else if (sem.usage == kUsageColor) out = Fmt("saturate(oD%u)", sem.index & 1);
                else if (sem.usage == kUsageTexcoord) out = Fmt("oT%u", sem.index & 7);
                else if (sem.usage == kUsageFog) out = "float4(oFog)";
                else if (sem.usage == kUsagePSize) out = "float4(oPts)";
                else return false;
                return true;
            }
            return false;
        };
        post += "    VOut out;\n";
        std::string posv;
        post += "    out.pos = " + (value_of(MakeSem(kUsagePosition, 0), posv) ? posv : std::string("float4(0.0f)")) + ";\n";
        for (const Semantic& sem : key.ps_inputs) {
            std::string v;
            post += Fmt("    out.%s = ", SemName(sem).c_str()) + (value_of(sem, v) ? v : DefaultFor(sem)) + ";\n";
        }
        if (key.point_size) {
            std::string v;
            if (value_of(MakeSem(kUsagePSize, 0), v)) post += "    out.psize = clamp((" + v + ").x, M.point.y, M.point.z);\n";
            else post += "    out.psize = clamp(M.point.x, M.point.y, M.point.z);\n";
        }
        if (key.clip_mask) {
            for (int k = 0; k < 8; ++k) {
                if ((key.clip_mask >> k) & 1) post += Fmt("    out.clip[%d] = dot(out.pos, M.clip[%d]);\n", k, k);
                else post += Fmt("    out.clip[%d] = 1.0f;\n", k);
            }
        }
        post += "    return out;\n";
        args = Fmt("%s [[stage_in]],\n    constant float4* C [[buffer(%u)]], constant VsMisc& M [[buffer(%u)]]",
                   any_in ? "VIn vin" : "VIn vin", kVsConstBuffer, kVsMiscBuffer);
        args += tex_args(true);
        h += "\nvertex VOut " + std::string(kEntryName) + "(" + args + ")\n{\n" + pre + "    do {\n" + body + "    } while (false);\n" + post + "}\n";
        // an empty VIn is not allowed with [[stage_in]]
        if (!any_in) {
            size_t a = h.find("struct VIn {\n};\n");
            if (a != std::string::npos) h.erase(a, strlen("struct VIn {\n};\n"));
            size_t b = h.find("VIn vin [[stage_in]],\n    ");
            if (b != std::string::npos) h.erase(b, strlen("VIn vin [[stage_in]],\n    "));
        }
        return h;
    }

    // ---- pixel shader ----
    const PsKey key = pk_ ? *pk_ : PsKey();
    std::vector<Semantic> ins = PsInputsOf(s_);
    const bool want_fog = major() < 3 && key.fog != kFogNone;
    if (want_fog && key.fog == kFogVertex) {
        bool have = false;
        for (const Semantic& q : ins) have |= q.usage == kUsageFog && q.index == 0;
        if (!have) ins.push_back(MakeSem(kUsageFog, 0));
    }
    ps_inputs_out_ = ins;
    h += "struct PIn {\n    float4 pos [[position]];\n";
    for (const Semantic& sem : ins) {
        bool centroid = false;
        for (const IoReg& io : s_.inputs) if (io.sem == sem) centroid |= io.centroid;
        h += Fmt("    float4 %s [[user(%s)]]%s;\n", SemName(sem).c_str(), SemName(sem).c_str(), centroid ? " [[centroid_perspective]]" : "");
    }
    h += "};\n";
    const uint8_t rt = key.rt_mask;  // outputs only for bound color attachments
    uint8_t colors = major() == 1 ? 1 : s_.color_outputs;
    colors &= rt;
    h += "struct POut {\n";
    for (int k = 0; k < 4; ++k) if ((colors >> k) & 1) h += Fmt("    float4 c%d [[color(%d)]];\n", k, k);
    if (s_.writes_depth) h += "    float depth [[depth(any)]];\n";
    h += "};\n";
    bool any_cmp = false;
    for (uint32_t n = 0; n < 16; ++n) any_cmp |= ((s_.sampler_mask >> n) & 1) && DepthCompare(n);
    if (any_cmp) pre += "    constexpr sampler shadow_s_(compare_func::less_equal, filter::linear, address::clamp_to_edge);\n";
    if (uses_vpos_) pre += "    float4 vpos_ = float4(pin.pos.xy - 0.5f, 0.0f, 0.0f);\n";
    if (!uses_vface_) pre += "    (void)front_;\n";
    // inputs
    for (const IoReg& io : s_.inputs) {
        const std::string src = "pin." + SemName(io.sem);
        if (major() >= 3) pre += Fmt("    float4 v%u = %s;\n", io.reg & 15, src.c_str());
        else if (io.reg & 0x100) pre += Fmt("    float4 %s%u = %s;\n", major() == 1 ? "tc" : "t", io.reg & 0xff, src.c_str());
        else pre += Fmt("    float4 v%u = %s;\n", io.reg & 15, src.c_str());
    }
    if (major() == 1) {
        // texcoords not interpolated (never read) still need a name for texkill etc.
        for (uint32_t n = 0; n < 8; ++n) {
            bool have = false;
            for (const IoReg& io : s_.inputs) have |= io.reg == (0x100 | n);
            if (!have) pre += Fmt("    float4 tc%u = float4(0.0f);\n", n);
        }
        for (uint32_t n = 0; n < 2; ++n) {
            bool have = false;
            for (const IoReg& io : s_.inputs) have |= io.reg == n;
            if (!have) pre += Fmt("    float4 v%u = float4(0.0f);\n", n);
        }
        if (minor() < 4) pre += "    float4 t0 = float4(0.0f), t1 = float4(0.0f), t2 = float4(0.0f), t3 = float4(0.0f);\n"
                                "    float4 t4 = float4(0.0f), t5 = float4(0.0f), t6 = float4(0.0f), t7 = float4(0.0f);\n";
        temps_.insert(0);
    }
    if (rel_inputs_) {
        pre += "    float4 vin_[16];\n    for (int k = 0; k < 16; ++k) vin_[k] = float4(0.0f);\n";
        for (const IoReg& io : s_.inputs) if (!(io.reg & 0x100)) pre += Fmt("    vin_[%u] = v%u;\n", io.reg & 15, io.reg & 15);
    }
    pre += decl_temps();
    pre += "    float4 oC0 = float4(0.0f), oC1 = float4(0.0f), oC2 = float4(0.0f), oC3 = float4(0.0f);\n";
    pre += "    float oDepth = pin.pos.z;\n    (void)oDepth;\n";
    if (major() == 1) post += "    oC0 = r0;\n";
    if (want_fog) {
        std::string f;
        switch (key.fog) {
            case kFogVertex: f = "saturate(pin." + SemName(MakeSem(kUsageFog, 0)) + ".x)"; break;
            case kFogLinear: f = "saturate((M.fog.y - pin.pos.z) / max(M.fog.y - M.fog.x, 1e-6f))"; break;
            case kFogExp: f = "saturate(exp(-pin.pos.z * M.fog.z))"; break;
            case kFogExp2: f = "saturate(exp(-(pin.pos.z * M.fog.z) * (pin.pos.z * M.fog.z)))"; break;
            default: f = "1.0f";
        }
        post += "    oC0.rgb = mix(M.fog_color.rgb, oC0.rgb, " + f + ");\n";
    }
    if (key.alpha_func != 8) {
        if (key.alpha_func == 1) post += "    discard_fragment();\n";  // NEVER
        else post += Fmt("    if (!(round(saturate(oC0.a) * 255.0f) %s M.alpha_ref)) discard_fragment();\n", CmpOp(
            key.alpha_func == 2 ? 4 : key.alpha_func == 3 ? 2 : key.alpha_func == 4 ? 6 : key.alpha_func == 5 ? 1 :
            key.alpha_func == 6 ? 5 : key.alpha_func == 7 ? 3 : 5));
    }
    const bool has_out = colors || s_.writes_depth;
    if (has_out) {
        post += "    POut out;\n";
        for (int k = 0; k < 4; ++k) if ((colors >> k) & 1) post += Fmt("    out.c%d = oC%d;\n", k, k);
        if (s_.writes_depth) post += "    out.depth = saturate(oDepth);\n";
        post += "    return out;\n";
    }
    args = Fmt("PIn pin [[stage_in]], bool front_ [[front_facing]],\n    constant float4* C [[buffer(%u)]], constant PsMisc& M [[buffer(%u)]]",
               kPsConstBuffer, kPsMiscBuffer);
    args += tex_args(false);
    h += "\nfragment " + std::string(has_out ? "POut " : "void ") + kEntryName + "(" + args + ")\n{\n" + pre +
         "    do {\n" + body + "    } while (false);\n" + post + "}\n";
    if (!has_out) {
        size_t a = h.find("struct POut {\n};\n");
        if (a != std::string::npos) h.erase(a, strlen("struct POut {\n};\n"));
    }
    return h;
}

}  // namespace

size_t ShaderLength(const uint32_t* t, size_t max) {
    Parsed p;
    if (!ParseInto(t, max, p)) return 0;
    return p.info.tokens.size();
}

ShaderInfo ParseShader(const uint32_t* t, size_t max) {
    Parsed p;
    if (!ParseInto(t, max, p)) {
        p.info.valid = false;
        return p.info;
    }
    Analyze(p);
    p.info.valid = true;
    return p.info;
}

static Translation Translate(const ShaderInfo& s, const VsKey* vk, const PsKey* pk) {
    Translation tr;
    Parsed p;
    if (!s.valid || !ParseInto(s.tokens.data(), s.tokens.size(), p)) {
        tr.error = s.error.empty() ? "invalid shader" : s.error;
        return tr;
    }
    Analyze(p);
    Gen g(p, vk, pk);
    return g.Run();
}

Translation TranslateVertexShader(const ShaderInfo& s, const VsKey& key) { return Translate(s, &key, nullptr); }
Translation TranslatePixelShader(const ShaderInfo& s, const PsKey& key) { return Translate(s, nullptr, &key); }
std::vector<Semantic> PixelShaderInputs(const ShaderInfo& s) { return PsInputsOf(s); }

}  // namespace d3d9mtl
