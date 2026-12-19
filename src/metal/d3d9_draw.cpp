// Draw calls: shader variants, pipelines, depth/stencil and sampler states, bindings, fixed function shaders.
#include "d3d9_device.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace d3d9mtl {

namespace {
constexpr DWORD kFourCCGet4 = DWORD('G') | DWORD('E') << 8 | DWORD('T') << 16 | DWORD('4') << 24;
constexpr DWORD kFourCCGet1 = DWORD('G') | DWORD('E') << 8 | DWORD('T') << 16 | DWORD('1') << 24;
constexpr DWORD FourCC4(char a, char b, char c, char d) { return DWORD(a) | DWORD(b) << 8 | DWORD(c) << 16 | DWORD(d) << 24; }
// formats with one channel, which Fetch4 gathers (as ATI drivers and DXVK do)
bool Fetch4Format(D3DFORMAT f) {
    switch (DWORD(f)) {
        case FourCC4('I', 'N', 'T', 'Z'): case FourCC4('D', 'F', '2', '4'): case FourCC4('D', 'F', '1', '6'):
        case D3DFMT_R16F: case D3DFMT_R32F: case D3DFMT_A8: case D3DFMT_L8: case D3DFMT_L16: return true;
        default: return false;
    }
}
}  // namespace

namespace {

struct Pool {
    NS::AutoreleasePool* p = NS::AutoreleasePool::alloc()->init();
    ~Pool() { p->release(); }
};

float AsFloat(DWORD d) { float f; memcpy(&f, &d, 4); return f; }

MTL::VertexFormat VertexFormat(BYTE t) {
    switch (t) {
        case D3DDECLTYPE_FLOAT1: return MTL::VertexFormatFloat;
        case D3DDECLTYPE_FLOAT2: return MTL::VertexFormatFloat2;
        case D3DDECLTYPE_FLOAT3: return MTL::VertexFormatFloat3;
        case D3DDECLTYPE_FLOAT4: return MTL::VertexFormatFloat4;
        case D3DDECLTYPE_D3DCOLOR: return MTL::VertexFormatUChar4Normalized_BGRA;
        case D3DDECLTYPE_UBYTE4: return MTL::VertexFormatUChar4;
        case D3DDECLTYPE_SHORT2: return MTL::VertexFormatShort2;
        case D3DDECLTYPE_SHORT4: return MTL::VertexFormatShort4;
        case D3DDECLTYPE_UBYTE4N: return MTL::VertexFormatUChar4Normalized;
        case D3DDECLTYPE_SHORT2N: return MTL::VertexFormatShort2Normalized;
        case D3DDECLTYPE_SHORT4N: return MTL::VertexFormatShort4Normalized;
        case D3DDECLTYPE_USHORT2N: return MTL::VertexFormatUShort2Normalized;
        case D3DDECLTYPE_USHORT4N: return MTL::VertexFormatUShort4Normalized;
        case D3DDECLTYPE_UDEC3: return MTL::VertexFormatUInt1010102Normalized;
        case D3DDECLTYPE_DEC3N: return MTL::VertexFormatInt1010102Normalized;
        case D3DDECLTYPE_FLOAT16_2: return MTL::VertexFormatHalf2;
        case D3DDECLTYPE_FLOAT16_4: return MTL::VertexFormatHalf4;
        default: return MTL::VertexFormatInvalid;
    }
}

AttrKind KindOf(BYTE t) {
    switch (t) {
        case D3DDECLTYPE_UBYTE4: return AttrKind::kUByte4;
        case D3DDECLTYPE_SHORT2: return AttrKind::kShort2;
        case D3DDECLTYPE_SHORT4: return AttrKind::kShort4;
        default: return AttrKind::kFloat;
    }
}

MTL::CompareFunction Cmp(DWORD f) {
    switch (f) {
        case D3DCMP_NEVER: return MTL::CompareFunctionNever;
        case D3DCMP_LESS: return MTL::CompareFunctionLess;
        case D3DCMP_EQUAL: return MTL::CompareFunctionEqual;
        case D3DCMP_LESSEQUAL: return MTL::CompareFunctionLessEqual;
        case D3DCMP_GREATER: return MTL::CompareFunctionGreater;
        case D3DCMP_NOTEQUAL: return MTL::CompareFunctionNotEqual;
        case D3DCMP_GREATEREQUAL: return MTL::CompareFunctionGreaterEqual;
        default: return MTL::CompareFunctionAlways;
    }
}

MTL::StencilOperation StencilOp(DWORD o) {
    switch (o) {
        case D3DSTENCILOP_ZERO: return MTL::StencilOperationZero;
        case D3DSTENCILOP_REPLACE: return MTL::StencilOperationReplace;
        case D3DSTENCILOP_INCRSAT: return MTL::StencilOperationIncrementClamp;
        case D3DSTENCILOP_DECRSAT: return MTL::StencilOperationDecrementClamp;
        case D3DSTENCILOP_INVERT: return MTL::StencilOperationInvert;
        case D3DSTENCILOP_INCR: return MTL::StencilOperationIncrementWrap;
        case D3DSTENCILOP_DECR: return MTL::StencilOperationDecrementWrap;
        default: return MTL::StencilOperationKeep;
    }
}

MTL::BlendFactor Factor(DWORD b, bool x_alpha, bool src_side) {
    switch (b) {
        case D3DBLEND_ZERO: return MTL::BlendFactorZero;
        case D3DBLEND_ONE: return MTL::BlendFactorOne;
        case D3DBLEND_SRCCOLOR: return MTL::BlendFactorSourceColor;
        case D3DBLEND_INVSRCCOLOR: return MTL::BlendFactorOneMinusSourceColor;
        case D3DBLEND_SRCALPHA: return MTL::BlendFactorSourceAlpha;
        case D3DBLEND_INVSRCALPHA: return MTL::BlendFactorOneMinusSourceAlpha;
        case D3DBLEND_DESTALPHA: return x_alpha ? MTL::BlendFactorOne : MTL::BlendFactorDestinationAlpha;
        case D3DBLEND_INVDESTALPHA: return x_alpha ? MTL::BlendFactorZero : MTL::BlendFactorOneMinusDestinationAlpha;
        case D3DBLEND_DESTCOLOR: return MTL::BlendFactorDestinationColor;
        case D3DBLEND_INVDESTCOLOR: return MTL::BlendFactorOneMinusDestinationColor;
        case D3DBLEND_SRCALPHASAT: return MTL::BlendFactorSourceAlphaSaturated;
        case D3DBLEND_BOTHSRCALPHA: return src_side ? MTL::BlendFactorSourceAlpha : MTL::BlendFactorOneMinusSourceAlpha;
        case D3DBLEND_BOTHINVSRCALPHA: return src_side ? MTL::BlendFactorOneMinusSourceAlpha : MTL::BlendFactorSourceAlpha;
        case D3DBLEND_BLENDFACTOR: return MTL::BlendFactorBlendColor;
        case D3DBLEND_INVBLENDFACTOR: return MTL::BlendFactorOneMinusBlendColor;
        case D3DBLEND_SRCCOLOR2: return MTL::BlendFactorSource1Color;
        case D3DBLEND_INVSRCCOLOR2: return MTL::BlendFactorOneMinusSource1Color;
        default: return MTL::BlendFactorOne;
    }
}

MTL::BlendOperation BlendOp(DWORD o) {
    switch (o) {
        case D3DBLENDOP_SUBTRACT: return MTL::BlendOperationSubtract;
        case D3DBLENDOP_REVSUBTRACT: return MTL::BlendOperationReverseSubtract;
        case D3DBLENDOP_MIN: return MTL::BlendOperationMin;
        case D3DBLENDOP_MAX: return MTL::BlendOperationMax;
        default: return MTL::BlendOperationAdd;
    }
}

MTL::SamplerAddressMode Address(DWORD a) {
    switch (a) {
        case D3DTADDRESS_MIRROR: return MTL::SamplerAddressModeMirrorRepeat;
        case D3DTADDRESS_CLAMP: return MTL::SamplerAddressModeClampToEdge;
        case D3DTADDRESS_BORDER: return MTL::SamplerAddressModeClampToBorderColor;
#if TARGET_OS_OSX
        case D3DTADDRESS_MIRRORONCE: return MTL::SamplerAddressModeMirrorClampToEdge;
#else
        case D3DTADDRESS_MIRRORONCE: return MTL::SamplerAddressModeMirrorRepeat;  // no mirror-clamp on iOS GPUs
#endif
        default: return MTL::SamplerAddressModeRepeat;
    }
}

// ---- a small assembler for the fixed function shaders (fed through the same translator) ----
struct Asm {
    std::vector<uint32_t> t;
    explicit Asm(uint32_t ver) { t.push_back(ver); }
    static uint32_t R(uint32_t type, uint32_t num) { return 0x80000000u | (num & 0x7ff) | ((type & 7) << 28) | ((type & 0x18) << 8); }
    static uint32_t D(uint32_t type, uint32_t num, uint32_t mask = 0xf, uint32_t mod = 0) { return R(type, num) | (mask << 16) | (mod << 20); }
    static uint32_t S(uint32_t type, uint32_t num, uint32_t swz = 0xe4, uint32_t mod = 0) { return R(type, num) | (swz << 16) | (mod << 24); }
    void I(uint32_t op, std::initializer_list<uint32_t> args) {
        t.push_back(op | (uint32_t(args.size()) << 24));
        for (uint32_t a : args) t.push_back(a);
    }
    void Dcl(uint32_t usage, uint32_t index, uint32_t dst) { I(31, {0x80000000u | usage | (index << 16), dst}); }
    void DclSampler(uint32_t type, uint32_t n) { I(31, {0x80000000u | (type << 27), D(10, n)}); }
    std::vector<uint32_t> End() { t.push_back(0xffff); return t; }
};
enum { rTEMP = 0, rINPUT = 1, rCONST = 2, rTEX = 3, rRASTOUT = 4, rATTROUT = 5, rTEXCRDOUT = 6, rCOLOROUT = 8, rSAMPLER = 10 };
enum { opMOV = 1, opADD = 2, opSUB = 3, opMAD = 4, opMUL = 5, opRCP = 6, opDP3 = 8, opDP4 = 9, opLRP = 18, opM4x4 = 20, opTEX = 66 };
constexpr uint32_t kWWWW = 0xff;

}  // namespace

// ---------------------------------------------------------------------------------------------------------------
// shaders

static uint32_t g_variant_ids = 1;

MTL::Function* Device::Compile(const std::string& msl, const std::string& label, std::string* err) {
    Pool pool;
    NS::Error* e = nullptr;
    MTL::CompileOptions* opt = MTL::CompileOptions::alloc()->init();
    // D3D9 depth passes rely on the same position math giving the same depth in every shader (a z prepass, then
    // the colour pass with D3DCMP_EQUAL / LESSEQUAL): VOut.pos is [[invariant]], which needs this option.
    opt->setPreserveInvariance(true);
    MTL::Library* lib = mtl_->newLibrary(NS::String::string(msl.c_str(), NS::UTF8StringEncoding), opt, &e);
    opt->release();
    if (!lib) {
        if (err) *err = e ? e->localizedDescription()->utf8String() : "compile failed";
        Log("shader %s failed to compile: %s", label.c_str(), err ? err->c_str() : "");
        return nullptr;
    }
    MTL::Function* fn = lib->newFunction(NS::String::string(kEntryName, NS::UTF8StringEncoding));
    lib->release();
    return fn;
}

// New shader variants compile on Metal's compiler service while the game goes on: the first draw that needs one waits a
// few milliseconds (at most ~6 ms a frame in all), then is skipped until the variant is ready. A synchronous compile
// froze the game for ~0.5 s each time a new state combination came up (the stall watch caught the render thread in
// Device::Compile under PsVariant).
std::shared_ptr<PendingCompile> Device::CompileAsync(const std::string& msl, const std::string& label) {
    Pool pool;
    auto p = std::make_shared<PendingCompile>();
    MTL::CompileOptions* opt = MTL::CompileOptions::alloc()->init();
    opt->setPreserveInvariance(true);
    mtl_->newLibrary(NS::String::string(msl.c_str(), NS::UTF8StringEncoding), opt,
                     [p, label](MTL::Library* lib, NS::Error* e) {
                         MTL::Function* fn = lib ? lib->newFunction(NS::String::string(kEntryName, NS::UTF8StringEncoding)) : nullptr;
                         if (!fn) Log("shader %s failed to compile: %s", label.c_str(),
                                      e ? e->localizedDescription()->utf8String() : "no function");
                         std::lock_guard<std::mutex> l(p->m);
                         p->fn = fn;
                         p->done = true;
                         p->cv.notify_all();
                     });
    opt->release();
    return p;
}

bool Device::Settle(ShaderVariant& v) {
    if (!v.pending) return true;
    static const auto kBudget = std::chrono::milliseconds(6);
    {
        std::unique_lock<std::mutex> l(v.pending->m);
        if (!v.pending->done && compile_wait_ < kBudget) {
            const auto t0 = std::chrono::steady_clock::now();
            v.pending->cv.wait_for(l, kBudget - compile_wait_, [&] { return v.pending->done; });
            compile_wait_ += std::chrono::steady_clock::now() - t0;
        }
        if (!v.pending->done) return false;
        v.fn = v.pending->fn;
    }
    v.pending.reset();
    if (!v.fn) v.failed = true;
    else v.id = g_variant_ids++;
    return true;
}

static void DumpShader(const std::string& label, const std::string& msl) {
    static const char* dir = getenv("D3D9METAL_SHADER_DUMP");
    if (!dir) return;
    std::string path = std::string(dir) + "/" + label + ".metal";
    if (FILE* f = fopen(path.c_str(), "w")) { fputs(msl.c_str(), f); fclose(f); }
}

MTL::Function* Device::VsVariant(VertexShader* vs, const VsKey& key) {
    uint64_t h = Hash64(key.attr, sizeof key.attr, Hash64(&key.clip_mask, 1, Hash64(&key.point_size, 1)));
    h = Hash64(key.ps_inputs.data(), key.ps_inputs.size() * sizeof(Semantic), h);
    auto it = vs->variants.find(h);
    if (it != vs->variants.end()) {
        if (!Settle(it->second)) return nullptr;
        return it->second.failed ? nullptr : it->second.fn;
    }
    ShaderVariant& v = vs->variants[h];
    Translation tr = TranslateVertexShader(vs->info, key);
    const std::string label = "vs" + std::to_string(vs->id) + "_" + std::to_string(vs->variants.size());
    if (tr.msl.empty()) { Log("%s: %s", label.c_str(), tr.error.c_str()); v.failed = true; return nullptr; }
    if (!tr.error.empty()) Log("%s: %s", label.c_str(), tr.error.c_str());
    DumpShader(label, tr.msl);
    v.msl = tr.msl;
    v.pending = CompileAsync(tr.msl, label);
    if (!Settle(v) || v.failed) return nullptr;
    return v.fn;
}

ShaderVariant* Device::PsVariant(PixelShader* ps, const PsKey& key) {
    uint64_t h = key.Hash();
    auto it = ps->variants.find(h);
    if (it != ps->variants.end()) {
        if (!Settle(it->second)) return nullptr;
        return it->second.failed ? nullptr : &it->second;
    }
    ShaderVariant& v = ps->variants[h];
    Translation tr = TranslatePixelShader(ps->info, key);
    const std::string label = "ps" + std::to_string(ps->id) + "_" + std::to_string(ps->variants.size());
    if (tr.msl.empty()) { Log("%s: %s", label.c_str(), tr.error.c_str()); v.failed = true; return nullptr; }
    if (!tr.error.empty()) Log("%s: %s", label.c_str(), tr.error.c_str());
    DumpShader(label, tr.msl);
    v.msl = tr.msl;
    v.ps_inputs = tr.ps_inputs;  // known now: the vertex shader's key needs them only once the draw goes ahead
    v.pending = CompileAsync(tr.msl, label);
    if (!Settle(v) || v.failed) return nullptr;
    return &v;
}

VertexDecl* Device::DeclForFvf(DWORD fvf) {
    auto it = fvf_decls_.find(fvf);
    if (it != fvf_decls_.end()) return it->second;
    std::vector<D3DVERTEXELEMENT9> e;
    VertexDecl::ElementsFromFvf(fvf, e);
    e.push_back(D3DVERTEXELEMENT9{0xff, 0, D3DDECLTYPE_UNUSED, 0, 0, 0});
    auto* d = new VertexDecl(this, e.data());
    d->fvf = fvf;
    fvf_decls_[fvf] = d;
    return d;
}

// Fixed function vertex processing: transform (or pretransformed XYZRHW), pass colors and texture coordinates.
// Lighting, vertex blending and texture coordinate generation are not emulated.
VertexShader* Device::FfpVertexShader(VertexDecl* decl) {
    const uint64_t key = (decl->has_positiont ? 1u : 0u) | (decl->has_color[0] ? 2u : 0u) | (decl->has_color[1] ? 4u : 0u) |
                         (uint64_t(decl->texcoords) << 8) | (uint64_t(st_.tss[0][D3DTSS_TEXCOORDINDEX] & 7) << 16) |
                         (uint64_t(st_.tss[1][D3DTSS_TEXCOORDINDEX] & 7) << 19) | (uint64_t(st_.tss[2][D3DTSS_TEXCOORDINDEX] & 7) << 22) |
                         (uint64_t(st_.tss[3][D3DTSS_TEXCOORDINDEX] & 7) << 25);
    auto it = ffp_vs_cache_.find(key);
    if (it != ffp_vs_cache_.end()) return it->second;
    if (st_.rs[D3DRS_LIGHTING] && decl->has_normal) D3D9MTL_LOG_ONCE("fixed function lighting is not emulated");
    Asm a(0xfffe0200);
    a.Dcl(decl->has_positiont ? D3DDECLUSAGE_POSITIONT : D3DDECLUSAGE_POSITION, 0, Asm::D(rINPUT, 0));
    if (decl->has_color[0]) a.Dcl(D3DDECLUSAGE_COLOR, 0, Asm::D(rINPUT, 1));
    if (decl->has_color[1]) a.Dcl(D3DDECLUSAGE_COLOR, 1, Asm::D(rINPUT, 2));
    for (int i = 0; i < 8; ++i) if (decl->texcoords & (1 << i)) a.Dcl(D3DDECLUSAGE_TEXCOORD, uint32_t(i), Asm::D(rINPUT, uint32_t(3 + i)));
    if (decl->has_positiont) {
        // c4 = (2/W, -2/H, 1, 0), c5 = (-1 - 2X/W, 1 + 2Y/H, 0, 0); pos = (ndc.xy * w, z * w, w), w = 1/rhw
        a.I(opMAD, {Asm::D(rTEMP, 0, 0x7), Asm::S(rINPUT, 0), Asm::S(rCONST, 4), Asm::S(rCONST, 5)});
        a.I(opRCP, {Asm::D(rTEMP, 1, 0x8), Asm::S(rINPUT, 0, kWWWW)});
        a.I(opMUL, {Asm::D(rRASTOUT, 0, 0x7), Asm::S(rTEMP, 0), Asm::S(rTEMP, 1, kWWWW)});
        a.I(opMOV, {Asm::D(rRASTOUT, 0, 0x8), Asm::S(rTEMP, 1, kWWWW)});
    } else {
        a.I(opM4x4, {Asm::D(rRASTOUT, 0), Asm::S(rINPUT, 0), Asm::S(rCONST, 0)});
    }
    a.I(opMOV, {Asm::D(rATTROUT, 0), decl->has_color[0] ? Asm::S(rINPUT, 1) : Asm::S(rCONST, 6)});
    a.I(opMOV, {Asm::D(rATTROUT, 1), decl->has_color[1] ? Asm::S(rINPUT, 2) : Asm::S(rCONST, 7)});
    for (int s = 0; s < 8; ++s) {
        const uint32_t idx = st_.tss[s][D3DTSS_TEXCOORDINDEX] & 7;
        if (decl->texcoords & (1 << idx)) a.I(opMOV, {Asm::D(rTEXCRDOUT, uint32_t(s)), Asm::S(rINPUT, 3 + idx)});
    }
    std::vector<uint32_t> code = a.End();
    auto* vs = new VertexShader(this, ParseShader(code.data(), code.size()));
    vs->id = next_shader_id_++;
    ffp_vs_cache_[key] = vs;
    return vs;
}

// Fixed function texture stages -> ps_2_0 bytecode. c0 = texture factor, c1 = 0.5, c2 = 1, c3 = 0.
PixelShader* Device::FfpPixelShader() {
    uint64_t key = st_.rs[D3DRS_SPECULARENABLE] ? 1 : 0;
    int stages = 0;
    for (int s = 0; s < 8; ++s) {
        const DWORD* t = st_.tss[s];
        if (t[D3DTSS_COLOROP] == D3DTOP_DISABLE) break;
        key = Hash64(&t[D3DTSS_COLOROP], sizeof(DWORD) * 6, key);  // COLOROP, ARG1, ARG2, ALPHAOP, ARG1, ARG2
        key = Hash64(&t[D3DTSS_COLORARG0], sizeof(DWORD) * 3, key);
        BaseTexture* bt = AsBase(st_.tex[s]);
        const uint32_t ty = bt ? uint32_t(bt->st->type) : 0;
        key = Hash64(&ty, 4, key);
        ++stages;
    }
    auto it = ffp_ps_cache_.find(key);
    if (it != ffp_ps_cache_.end()) return it->second;
    Asm a(0xffff0200);
    a.I(31, {0x80000000u, Asm::D(rINPUT, 0)});
    a.I(31, {0x80000000u, Asm::D(rINPUT, 1)});
    for (int s = 0; s < stages; ++s) {
        a.I(31, {0x80000000u, Asm::D(rTEX, uint32_t(s))});
        BaseTexture* bt = AsBase(st_.tex[s]);
        const uint32_t ty = !bt ? 2 : bt->st->type == D3DRTYPE_CUBETEXTURE ? 3 : bt->st->type == D3DRTYPE_VOLUMETEXTURE ? 4 : 2;
        a.DclSampler(ty, uint32_t(s));
    }
    // registers: r0 current, r1 temp, r2 texture, r3/r4/r5 args, r6 result
    a.I(opMOV, {Asm::D(rTEMP, 0), Asm::S(rINPUT, 0)});
    a.I(opMOV, {Asm::D(rTEMP, 1), Asm::S(rCONST, 3)});
    auto arg = [&](DWORD v, uint32_t dst, uint32_t mask) {
        uint32_t src;
        switch (v & D3DTA_SELECTMASK) {
            case D3DTA_DIFFUSE: src = Asm::S(rINPUT, 0); break;
            case D3DTA_SPECULAR: src = Asm::S(rINPUT, 1); break;
            case D3DTA_TEXTURE: src = Asm::S(rTEMP, 2); break;
            case D3DTA_TFACTOR: src = Asm::S(rCONST, 0); break;
            case D3DTA_TEMP: src = Asm::S(rTEMP, 1); break;
            case D3DTA_CONSTANT: src = Asm::S(rCONST, 0); break;
            default: src = Asm::S(rTEMP, 0); break;
        }
        if (v & D3DTA_ALPHAREPLICATE) src = (src & ~(0xffu << 16)) | (kWWWW << 16);
        if (v & D3DTA_COMPLEMENT) src |= 6u << 24;  // comp modifier (1 - x)
        a.I(opMOV, {Asm::D(rTEMP, dst, mask), src});
    };
    auto op = [&](DWORD o, uint32_t mask) {
        const uint32_t d = Asm::D(rTEMP, 6, mask);
        const uint32_t a1 = Asm::S(rTEMP, 3), a2 = Asm::S(rTEMP, 4), a0 = Asm::S(rTEMP, 5);
        switch (o) {
            case D3DTOP_SELECTARG1: a.I(opMOV, {d, a1}); break;
            case D3DTOP_SELECTARG2: a.I(opMOV, {d, a2}); break;
            case D3DTOP_MODULATE: a.I(opMUL, {d, a1, a2}); break;
            case D3DTOP_MODULATE2X: a.I(opMUL, {d | (1u << 24), a1, a2}); break;
            case D3DTOP_MODULATE4X: a.I(opMUL, {d | (2u << 24), a1, a2}); break;
            case D3DTOP_ADD: a.I(opADD, {d, a1, a2}); break;
            case D3DTOP_ADDSIGNED: a.I(opADD, {d, a1, a2 | (2u << 24)}); break;
            case D3DTOP_ADDSIGNED2X: a.I(opADD, {d | (1u << 24), a1, a2 | (2u << 24)}); break;
            case D3DTOP_SUBTRACT: a.I(opSUB, {d, a1, a2}); break;
            case D3DTOP_ADDSMOOTH: a.I(opMAD, {d, a1, a2 | (6u << 24), a2}); break;  // a1 + a2 - a1*a2
            case D3DTOP_BLENDDIFFUSEALPHA: a.I(opLRP, {d, Asm::S(rINPUT, 0, kWWWW), a1, a2}); break;
            case D3DTOP_BLENDTEXTUREALPHA: a.I(opLRP, {d, Asm::S(rTEMP, 2, kWWWW), a1, a2}); break;
            case D3DTOP_BLENDFACTORALPHA: a.I(opLRP, {d, Asm::S(rCONST, 0, kWWWW), a1, a2}); break;
            case D3DTOP_BLENDCURRENTALPHA: a.I(opLRP, {d, Asm::S(rTEMP, 0, kWWWW), a1, a2}); break;
            case D3DTOP_DOTPRODUCT3: a.I(opDP3, {Asm::D(rTEMP, 6), a1 | (4u << 24), a2 | (4u << 24)}); break;  // bx2
            case D3DTOP_MULTIPLYADD: a.I(opMAD, {d, a1, a2, a0}); break;
            case D3DTOP_LERP: a.I(opLRP, {d, a0, a1, a2}); break;
            default: a.I(opMUL, {d, a1, a2}); break;
        }
    };
    for (int s = 0; s < stages; ++s) {
        const DWORD* t = st_.tss[s];
        a.I(opTEX, {Asm::D(rTEMP, 2), Asm::S(rTEX, uint32_t(s)), Asm::S(rSAMPLER, uint32_t(s))});
        arg(t[D3DTSS_COLORARG1], 3, 0x7);
        arg(t[D3DTSS_COLORARG2], 4, 0x7);
        arg(t[D3DTSS_COLORARG0], 5, 0x7);
        const DWORD aop = t[D3DTSS_ALPHAOP] == D3DTOP_DISABLE ? D3DTOP_SELECTARG2 : t[D3DTSS_ALPHAOP];
        arg(t[D3DTSS_ALPHAOP] == D3DTOP_DISABLE ? D3DTA_CURRENT : t[D3DTSS_ALPHAARG1], 3, 0x8);
        arg(t[D3DTSS_ALPHAOP] == D3DTOP_DISABLE ? D3DTA_CURRENT : t[D3DTSS_ALPHAARG2], 4, 0x8);
        arg(t[D3DTSS_ALPHAARG0], 5, 0x8);
        op(t[D3DTSS_COLOROP], 0x7);
        op(aop, 0x8);
        const uint32_t res = (t[D3DTSS_RESULTARG] & D3DTA_SELECTMASK) == D3DTA_TEMP ? 1 : 0;
        a.I(opMOV, {Asm::D(rTEMP, res, 0xf) | (1u << 20), Asm::S(rTEMP, 6)});  // saturate
    }
    if (st_.rs[D3DRS_SPECULARENABLE]) a.I(opADD, {Asm::D(rTEMP, 0, 0x7) | (1u << 20), Asm::S(rTEMP, 0), Asm::S(rINPUT, 1)});
    a.I(opMOV, {Asm::D(rCOLOROUT, 0), Asm::S(rTEMP, 0)});
    std::vector<uint32_t> code = a.End();
    auto* ps = new PixelShader(this, ParseShader(code.data(), code.size()));
    ps->id = next_shader_id_++;
    ffp_ps_cache_[key] = ps;
    return ps;
}

// ---------------------------------------------------------------------------------------------------------------
// states

MTL::DepthStencilState* Device::DepthStencil() {
    const DWORD* rs = st_.rs;
    const bool have_depth = pass_depth_ != MTL::PixelFormatInvalid;
    const bool have_stencil = pass_stencil_ != MTL::PixelFormatInvalid;
    const bool z = have_depth && rs[D3DRS_ZENABLE] != D3DZB_FALSE;
    const bool zw = z && rs[D3DRS_ZWRITEENABLE];
    const bool s = have_stencil && rs[D3DRS_STENCILENABLE];
    const bool two = s && rs[D3DRS_TWOSIDEDSTENCILMODE];
    uint64_t key = (z ? 1 : 0) | (zw ? 2 : 0) | (uint64_t(z ? rs[D3DRS_ZFUNC] & 15 : 0) << 2) | (s ? 64 : 0) | (two ? 128 : 0);
    if (s) {
        key |= uint64_t(rs[D3DRS_STENCILFAIL] & 15) << 8 | uint64_t(rs[D3DRS_STENCILZFAIL] & 15) << 12 |
               uint64_t(rs[D3DRS_STENCILPASS] & 15) << 16 | uint64_t(rs[D3DRS_STENCILFUNC] & 15) << 20 |
               uint64_t(rs[D3DRS_STENCILMASK] & 0xff) << 24 | uint64_t(rs[D3DRS_STENCILWRITEMASK] & 0xff) << 32;
        if (two)
            key |= uint64_t(rs[D3DRS_CCW_STENCILFAIL] & 15) << 40 | uint64_t(rs[D3DRS_CCW_STENCILZFAIL] & 15) << 44 |
                   uint64_t(rs[D3DRS_CCW_STENCILPASS] & 15) << 48 | uint64_t(rs[D3DRS_CCW_STENCILFUNC] & 15) << 52;
    }
    auto it = ds_states_.find(key);
    if (it != ds_states_.end()) return it->second;
    MTL::DepthStencilDescriptor* d = MTL::DepthStencilDescriptor::alloc()->init();
    d->setDepthCompareFunction(z ? Cmp(rs[D3DRS_ZFUNC]) : MTL::CompareFunctionAlways);
    d->setDepthWriteEnabled(zw);
    if (s) {
        auto make = [&](DWORD fail, DWORD zfail, DWORD pass, DWORD func) {
            MTL::StencilDescriptor* sd = MTL::StencilDescriptor::alloc()->init();
            sd->setStencilFailureOperation(StencilOp(fail));
            sd->setDepthFailureOperation(StencilOp(zfail));
            sd->setDepthStencilPassOperation(StencilOp(pass));
            sd->setStencilCompareFunction(Cmp(func));
            sd->setReadMask(rs[D3DRS_STENCILMASK] & 0xff);
            sd->setWriteMask(rs[D3DRS_STENCILWRITEMASK] & 0xff);
            return sd;
        };
        // D3D9: clockwise faces are front (setFrontFacingWinding Clockwise); CCW_* ops apply to the others
        MTL::StencilDescriptor* f = make(rs[D3DRS_STENCILFAIL], rs[D3DRS_STENCILZFAIL], rs[D3DRS_STENCILPASS], rs[D3DRS_STENCILFUNC]);
        MTL::StencilDescriptor* b = two ? make(rs[D3DRS_CCW_STENCILFAIL], rs[D3DRS_CCW_STENCILZFAIL], rs[D3DRS_CCW_STENCILPASS], rs[D3DRS_CCW_STENCILFUNC]) : f;
        d->setFrontFaceStencil(f);
        d->setBackFaceStencil(b);
        if (b != f) b->release();
        f->release();
    }
    MTL::DepthStencilState* dss = mtl_->newDepthStencilState(d);
    d->release();
    ds_states_[key] = dss;
    return dss;
}

MTL::SamplerState* Device::Sampler(int i) {
    const DWORD* ss = st_.ss[i];
    uint64_t key = uint64_t(ss[D3DSAMP_ADDRESSU] & 7) | uint64_t(ss[D3DSAMP_ADDRESSV] & 7) << 3 | uint64_t(ss[D3DSAMP_ADDRESSW] & 7) << 6 |
                   uint64_t(ss[D3DSAMP_MAGFILTER] & 7) << 9 | uint64_t(ss[D3DSAMP_MINFILTER] & 7) << 12 |
                   uint64_t(ss[D3DSAMP_MIPFILTER] & 7) << 15 | uint64_t(std::min<DWORD>(ss[D3DSAMP_MAXANISOTROPY], 16)) << 18 |
                   uint64_t(std::min<DWORD>(ss[D3DSAMP_MAXMIPLEVEL], 15)) << 23;
    const DWORD border = ss[D3DSAMP_BORDERCOLOR];
    const int bc = (border >> 24) < 128 ? 0 : ((border & 0xffffff) > 0x808080 ? 2 : 1);
    key |= uint64_t(bc) << 27;
    auto it = samplers_.find(key);
    if (it != samplers_.end()) return it->second;
    MTL::SamplerDescriptor* d = MTL::SamplerDescriptor::alloc()->init();
    const bool aniso = ss[D3DSAMP_MINFILTER] == D3DTEXF_ANISOTROPIC || ss[D3DSAMP_MAGFILTER] == D3DTEXF_ANISOTROPIC;
    auto filt = [](DWORD f) { return f == D3DTEXF_POINT || f == D3DTEXF_NONE ? MTL::SamplerMinMagFilterNearest : MTL::SamplerMinMagFilterLinear; };
    d->setMinFilter(filt(ss[D3DSAMP_MINFILTER]));
    d->setMagFilter(filt(ss[D3DSAMP_MAGFILTER]));
    d->setMipFilter(ss[D3DSAMP_MIPFILTER] == D3DTEXF_NONE ? MTL::SamplerMipFilterNotMipmapped
                    : ss[D3DSAMP_MIPFILTER] == D3DTEXF_POINT ? MTL::SamplerMipFilterNearest : MTL::SamplerMipFilterLinear);
    if (aniso) d->setMaxAnisotropy(std::max<DWORD>(1, std::min<DWORD>(16, ss[D3DSAMP_MAXANISOTROPY])));
    d->setSAddressMode(Address(ss[D3DSAMP_ADDRESSU]));
    d->setTAddressMode(Address(ss[D3DSAMP_ADDRESSV]));
    d->setRAddressMode(Address(ss[D3DSAMP_ADDRESSW]));
    d->setBorderColor(bc == 0 ? MTL::SamplerBorderColorTransparentBlack : bc == 1 ? MTL::SamplerBorderColorOpaqueBlack : MTL::SamplerBorderColorOpaqueWhite);
    d->setLodMinClamp(float(ss[D3DSAMP_MAXMIPLEVEL]));
    MTL::SamplerState* s = mtl_->newSamplerState(d);
    d->release();
    samplers_[key] = s;
    return s;
}

MTL::Texture* Device::TextureFor(int sampler, TexType want, bool* depth_compare, bool* depth_fetch) {
    *depth_compare = *depth_fetch = false;
    BaseTexture* bt = AsBase(st_.tex[sampler]);
    const int dummy = want == TexType::kCube ? 1 : want == TexType::k3D ? 2 : 0;
    if (!bt || !bt->st->tex) return dummy_[dummy];
    TexStorage* st = bt->st.get();
    const TexType have = st->type == D3DRTYPE_CUBETEXTURE ? TexType::kCube : st->type == D3DRTYPE_VOLUMETEXTURE ? TexType::k3D : TexType::k2D;
    if (have != want) return dummy_[dummy];
    if (st->tex->sampleCount() > 1) return dummy_[dummy];
    st->use.serial = serial_;
    if (st->fi->depth) {
        if (st->fi->sampled_as_depth) *depth_fetch = true;
        else *depth_compare = true;
        return st->tex;
    }
    return st->ViewFor(st_.ss[sampler][D3DSAMP_SRGBTEXTURE] != 0);
}

uint32_t Device::InstanceCount() const {
    const UINT f = st_.streams[0].freq;
    if (f & D3DSTREAMSOURCE_INDEXEDDATA) return std::max<UINT>(1, f & 0x3fffffff);
    return 1;
}

// ---------------------------------------------------------------------------------------------------------------
// pipelines

// New pipeline states are built on Metal's compiler service too (as shader variants, CompileAsync): the stall watch
// caught the render thread for ~0.5 s in newRenderPipelineState in the city, the game thread waiting for it. The draw
// waits within the frame's compile budget, then is skipped until the pipeline is ready.
bool Device::SettlePipeline(const PipelineKey& key) {
    auto pit = pending_pipelines_.find(key);
    if (pit == pending_pipelines_.end()) return true;
    std::shared_ptr<PendingPipeline> p = pit->second;
    static const auto kBudget = std::chrono::milliseconds(6);
    std::unique_lock<std::mutex> l(p->m);
    if (!p->done && compile_wait_ < kBudget) {
        const auto t0 = std::chrono::steady_clock::now();
        p->cv.wait_for(l, kBudget - compile_wait_, [&] { return p->done; });
        compile_wait_ += std::chrono::steady_clock::now() - t0;
    }
    if (!p->done) return false;
    pipelines_[key] = p->pso;
    l.unlock();
    pending_pipelines_.erase(pit);
    return true;
}

MTL::RenderPipelineState* Device::Pipeline(const PipelineKey& key, MTL::Function* vsf, MTL::Function* psf, VertexDecl* decl,
                                           const ShaderInfo& vsinfo, const uint32_t* strides) {
    if (last_pso_ && key == last_pso_key_) return last_pso_;
    auto it = pipelines_.find(key);
    if (it != pipelines_.end()) {
        if (it->second) { last_pso_key_ = key; last_pso_ = it->second; }
        return it->second;
    }
    if (pending_pipelines_.count(key)) {
        if (!SettlePipeline(key)) return nullptr;
        return pipelines_[key];
    }
    Pool pool;
    MTL::RenderPipelineDescriptor* d = MTL::RenderPipelineDescriptor::alloc()->init();
    d->setVertexFunction(vsf);
    d->setFragmentFunction(psf);
    MTL::VertexDescriptor* vd = MTL::VertexDescriptor::alloc()->init();
    uint32_t used_streams = 0;
    const bool instancing = (st_.streams[0].freq & D3DSTREAMSOURCE_INDEXEDDATA) != 0;
    std::string desc;  // logged with every new pipeline (and when Metal refuses one)
    bool uses_zero = false;
    for (const IoReg& io : vsinfo.inputs) {
        const uint32_t r = io.reg & 15;
        MTL::VertexAttributeDescriptor* at = vd->attributes()->object(r);
        const D3DVERTEXELEMENT9* el = nullptr;
        for (const D3DVERTEXELEMENT9& e : decl->elems) {
            if (e.Usage == io.sem.usage && e.UsageIndex == io.sem.index) { el = &e; break; }
            // a pretransformed position feeds a shader's POSITION input too
            if (io.sem.usage == D3DDECLUSAGE_POSITION && io.sem.index == 0 && e.Usage == D3DDECLUSAGE_POSITIONT) el = &e;
        }
        if (el && VertexFormat(el->Type) != MTL::VertexFormatInvalid && el->Stream < 16) {
            char b[96];
            snprintf(b, sizeof b, " v%u=s%u+%u:t%u(%u/%u)", r, el->Stream, el->Offset, el->Type, io.sem.usage, io.sem.index);
            desc += b;
            at->setFormat(VertexFormat(el->Type));
            at->setOffset(el->Offset);
            at->setBufferIndex(el->Stream);
            used_streams |= 1u << el->Stream;
        } else {
            char b[64];
            snprintf(b, sizeof b, " v%u=zero(%u/%u)", r, io.sem.usage, io.sem.index);
            desc += b;
            at->setFormat(MTL::VertexFormatFloat4);
            at->setOffset(0);
            at->setBufferIndex(kVsZeroBuffer);
            uses_zero = true;
        }
    }
    bool bad = false;
    for (uint32_t s = 0; s < 16; ++s) {
        if (!(used_streams & (1u << s))) continue;
        char b[48];
        snprintf(b, sizeof b, " stride%u=%u", s, strides[s]);
        desc += b;
        if (strides[s] % 4) bad = true;  // Metal wants 4-byte multiples
    }
    for (int i = 0; i < 4; ++i) { char b[32]; snprintf(b, sizeof b, " c%d=%u/%x", i, key.color[i], key.blend[i]); desc += b; }
    { char b[64]; snprintf(b, sizeof b, " d=%u s=%u n=%u", key.depth, key.stencil, key.samples); desc += b; }
    if (bad) {
        Log("pipeline skipped (vertex stride not a multiple of 4):%s", desc.c_str());
        d->release();
        vd->release();
        pipelines_[key] = nullptr;
        return nullptr;
    }
    for (uint32_t s = 0; s < 16; ++s) {
        if (!(used_streams & (1u << s))) continue;
        MTL::VertexBufferLayoutDescriptor* l = vd->layouts()->object(s);
        if (strides[s] == 0) {
            l->setStride(16);
            l->setStepFunction(MTL::VertexStepFunctionConstant);
            l->setStepRate(0);
        } else {
            l->setStride(strides[s]);
            const UINT f = st_.streams[s].freq;
            if (instancing && s != 0 && (f & D3DSTREAMSOURCE_INSTANCEDATA)) {
                l->setStepFunction(MTL::VertexStepFunctionPerInstance);
                l->setStepRate(std::max<UINT>(1, f & 0x3fffffff));
            } else {
                l->setStepFunction(MTL::VertexStepFunctionPerVertex);
            }
        }
    }
    if (uses_zero) {  // Metal refuses a layout no attribute reads
        MTL::VertexBufferLayoutDescriptor* l = vd->layouts()->object(kVsZeroBuffer);
        l->setStride(16);
        l->setStepFunction(MTL::VertexStepFunctionConstant);
        l->setStepRate(0);
    }
    d->setVertexDescriptor(vd);
    vd->release();
    for (int i = 0; i < 4; ++i) {
        const MTL::PixelFormat f = MTL::PixelFormat(key.color[i]);
        if (f == MTL::PixelFormatInvalid) continue;
        MTL::RenderPipelineColorAttachmentDescriptor* ca = d->colorAttachments()->object(NS::UInteger(i));
        ca->setPixelFormat(f);
        const uint32_t b = key.blend[i];
        const bool x_alpha = (b >> 31) & 1;
        // 32-bit float targets cannot blend on Apple GPUs (Metal asserts): drawn without blending
        const bool blendable = f != MTL::PixelFormatR32Float && f != MTL::PixelFormatRG32Float && f != MTL::PixelFormatRGBA32Float;
        if ((b & 1) && !blendable) D3D9MTL_LOG_ONCE("blending on a 32-bit float target ignored");
        if ((b & 1) && blendable) {
            const DWORD src = (b >> 2) & 31, dst = (b >> 7) & 31, op = (b >> 12) & 7;
            const bool sep = (b >> 1) & 1;
            const DWORD srca = sep ? (b >> 15) & 31 : src, dsta = sep ? (b >> 20) & 31 : dst, opa = sep ? (b >> 25) & 7 : op;
            ca->setBlendingEnabled(true);
            ca->setSourceRGBBlendFactor(Factor(src, x_alpha, true));
            ca->setDestinationRGBBlendFactor(Factor(dst, x_alpha, false));
            ca->setRgbBlendOperation(BlendOp(op));
            ca->setSourceAlphaBlendFactor(Factor(srca, x_alpha, true));
            ca->setDestinationAlphaBlendFactor(Factor(dsta, x_alpha, false));
            ca->setAlphaBlendOperation(BlendOp(opa));
        }
        const uint32_t m = key.write[i];
        MTL::ColorWriteMask wm = MTL::ColorWriteMaskNone;
        if (m & D3DCOLORWRITEENABLE_RED) wm |= MTL::ColorWriteMaskRed;
        if (m & D3DCOLORWRITEENABLE_GREEN) wm |= MTL::ColorWriteMaskGreen;
        if (m & D3DCOLORWRITEENABLE_BLUE) wm |= MTL::ColorWriteMaskBlue;
        if (m & D3DCOLORWRITEENABLE_ALPHA) wm |= MTL::ColorWriteMaskAlpha;
        ca->setWriteMask(wm);
    }
    d->setDepthAttachmentPixelFormat(MTL::PixelFormat(key.depth));
    d->setStencilAttachmentPixelFormat(MTL::PixelFormat(key.stencil));
    d->setRasterSampleCount(key.samples);
    NS::Error* e = nullptr;
    if (pipelines_.size() < 64 || getenv("D3D9METAL_LOG_PIPELINES")) Log("pipeline %zu:%s", pipelines_.size(), desc.c_str());
    (void)e;
    static const bool sync = getenv("D3D9METAL_SYNC_PIPELINES") != nullptr;
    if (sync) {
        MTL::RenderPipelineState* pso = mtl_->newRenderPipelineState(d, &e);
        if (!pso) Log("pipeline creation failed: %s;%s", e ? e->localizedDescription()->utf8String() : "?", desc.c_str());
        d->release();
        pipelines_[key] = pso;
        return pso;
    }
    auto p = std::make_shared<PendingPipeline>();
    pending_pipelines_[key] = p;
    mtl_->newRenderPipelineState(d, [p, desc](MTL::RenderPipelineState* pso, NS::Error* err) {
        if (!pso) Log("pipeline creation failed: %s;%s", err ? err->localizedDescription()->utf8String() : "?", desc.c_str());
        std::lock_guard<std::mutex> l(p->m);
        if (p->done) {  // the device is gone
            return;
        }
        if (pso) pso->retain();  // the handler's object is the caller's to retain
        p->pso = pso;
        p->done = true;
        p->cv.notify_all();
    });
    d->release();
    if (!SettlePipeline(key)) return nullptr;
    return pipelines_[key];
}

// ---------------------------------------------------------------------------------------------------------------
// draw

static MTL::PrimitiveType PrimType(D3DPRIMITIVETYPE t) {
    switch (t) {
        case D3DPT_POINTLIST: return MTL::PrimitiveTypePoint;
        case D3DPT_LINELIST: return MTL::PrimitiveTypeLine;
        case D3DPT_LINESTRIP: return MTL::PrimitiveTypeLineStrip;
        case D3DPT_TRIANGLESTRIP: return MTL::PrimitiveTypeTriangleStrip;
        default: return MTL::PrimitiveTypeTriangle;  // lists and (converted) fans
    }
}

static uint32_t VertexCount(D3DPRIMITIVETYPE t, UINT prims) {
    switch (t) {
        case D3DPT_POINTLIST: return prims;
        case D3DPT_LINELIST: return prims * 2;
        case D3DPT_LINESTRIP: return prims + 1;
        case D3DPT_TRIANGLELIST: return prims * 3;
        case D3DPT_TRIANGLESTRIP: case D3DPT_TRIANGLEFAN: return prims + 2;
        default: return 0;
    }
}

bool Device::PrepareDraw(D3DPRIMITIVETYPE prim, DrawCall& dc) {
    cap_vs_msl_ = cap_ps_msl_ = nullptr;
    const bool ok = PrepareDrawImpl(prim, dc);
    if (!capturing_) return ok;
    const DWORD* rs = st_.rs;
    std::string tex;
    const uint32_t smask = st_.ps ? st_.ps->info.sampler_mask : 0xffu;
    for (int s = 0; s < kSamplers; ++s) {
        const bool used = s < 16 && ((smask >> s) & 1);
        if (!st_.tex[s] && !used) continue;
        char b[24];
        snprintf(b, sizeof b, " t%d%s=", s, used ? "*" : "");
        tex += b + (st_.tex[s] ? DescribeTexture(st_.tex[s]) : std::string("NULL"));
    }
    if (st_.ps) {
        const int n = std::min(st_.ps->info.max_const_f, 5);
        const int top = st_.ps->info.max_const_f;
        if (top > 5 && top < 224) {
            char b[80];
            snprintf(b, sizeof b, " c%d=(%.3g %.3g %.3g %.3g)", top, st_.psc[top][0], st_.psc[top][1], st_.psc[top][2], st_.psc[top][3]);
            tex += b;
        }
        for (int i = 0; i <= n; ++i) {
            char b[80];
            const float* v = st_.psc[i];
            const char* tag = "";
            for (const ShaderInfo::DefF& d : st_.ps->info.def_f) if (int(d.reg) == i) { v = d.v; tag = "def"; }
            snprintf(b, sizeof b, " c%d%s=(%.3g %.3g %.3g %.3g)", i, tag, v[0], v[1], v[2], v[3]);
            tex += b;
        }
    }
    if (!dc.up && st_.streams[0].vb && st_.streams[0].stride) {
        uint32_t first = 0;
        if (dc.indexed && dc.ibuf) {
            const uint8_t* ip = static_cast<const uint8_t*>(dc.ibuf->contents()) + dc.ioffset;
            first = dc.itype == MTL::IndexTypeUInt32 ? *reinterpret_cast<const uint32_t*>(ip) : *reinterpret_cast<const uint16_t*>(ip);
        }
        const size_t off = st_.streams[0].offset + size_t(int64_t(dc.base_vertex) + first + dc.start_vertex) * st_.streams[0].stride;
        const UINT stride = st_.streams[0].stride;
        if (off + stride <= st_.streams[0].vb->size()) {
            const uint8_t* p = st_.streams[0].vb->contents() + off;
            tex += " vtx0=";
            for (UINT i = 0; i < stride && i < 32; ++i) {
                char b[4];
                snprintf(b, sizeof b, "%02x", p[i]);
                tex += b;
                if (i % 4 == 3) tex += ' ';
            }
        }
    }
    if (st_.vs) {
        for (int i : {0, 1, 2, 3, 29, 56}) {
            if (i > st_.vs->info.max_const_f) continue;
            const float* v = st_.vsc[i];
            const char* tag = "";
            for (const ShaderInfo::DefF& d : st_.vs->info.def_f) if (int(d.reg) == i) { v = d.v; tag = "def"; }
            char b[96];
            snprintf(b, sizeof b, " vc%d%s=(%.4g %.4g %.4g %.4g)", i, tag, v[0], v[1], v[2], v[3]);
            tex += b;
        }
    }
    if (st_.vs) CaptureDumpMsl("vs", st_.vs->id, cap_vs_msl_);
    if (st_.ps) CaptureDumpMsl("ps", st_.ps->id, cap_ps_msl_);
    std::string v0;
    if (dc.up && dc.up_buf && !dc.indexed) {
        const float* f = reinterpret_cast<const float*>(static_cast<const uint8_t*>(dc.up_buf->contents()) + dc.up_offset);
        char b[96];
        snprintf(b, sizeof b, " v0=(%.1f %.1f %.3f %.3f)", f[0], f[1], f[2], f[3]);
        v0 = b;
    }
    CaptureLog("draw %u %s: prim %d n %u%s vs %u%s ps %u%s rt0 %s ds %s vp %lu,%lu %lux%lu | blend %lu %lu/%lu op %lu wr %lx at %lu/%lu/%lu"
               " | z %lu/%lu f%lu | st %lu f%lu ref %lu m%lx/%lx p%lu | sc %lu (%ld,%ld,%ld,%ld) cull %lu |%s%s",
               capture_draw_++, ok ? "ok" : "SKIPPED", int(prim), dc.count, dc.up ? " up" : "",
               st_.vs ? st_.vs->id : 0u, st_.vs ? "" : "(ffp)", st_.ps ? st_.ps->id : 0u, st_.ps ? "" : "(ffp)",
               DescribeSurface(rt_[0]).c_str(), DescribeSurface(ds_).c_str(), (unsigned long)st_.vp.X, (unsigned long)st_.vp.Y,
               (unsigned long)st_.vp.Width, (unsigned long)st_.vp.Height,
               (unsigned long)rs[D3DRS_ALPHABLENDENABLE], (unsigned long)rs[D3DRS_SRCBLEND], (unsigned long)rs[D3DRS_DESTBLEND],
               (unsigned long)rs[D3DRS_BLENDOP], (unsigned long)rs[D3DRS_COLORWRITEENABLE], (unsigned long)rs[D3DRS_ALPHATESTENABLE],
               (unsigned long)rs[D3DRS_ALPHAFUNC], (unsigned long)rs[D3DRS_ALPHAREF], (unsigned long)rs[D3DRS_ZENABLE],
               (unsigned long)rs[D3DRS_ZWRITEENABLE], (unsigned long)rs[D3DRS_ZFUNC], (unsigned long)rs[D3DRS_STENCILENABLE],
               (unsigned long)rs[D3DRS_STENCILFUNC], (unsigned long)rs[D3DRS_STENCILREF], (unsigned long)rs[D3DRS_STENCILMASK],
               (unsigned long)rs[D3DRS_STENCILWRITEMASK], (unsigned long)rs[D3DRS_STENCILPASS], (unsigned long)rs[D3DRS_SCISSORTESTENABLE],
               long(st_.scissor.left), long(st_.scissor.top), long(st_.scissor.right), long(st_.scissor.bottom),
               (unsigned long)rs[D3DRS_CULLMODE], tex.c_str(), v0.c_str());
    return ok;
}

void Device::CaptureDumpMsl(const char* what, uint32_t id, const std::string* msl) {
    const uint64_t key = (uint64_t(what[0]) << 32) | id;
    if (!msl || msl->empty() || cap_dumped_.count(key)) return;
    cap_dumped_.insert(key);
    size_t p = 0;
    while (p < msl->size()) {
        size_t e = msl->find('\n', p);
        if (e == std::string::npos) e = msl->size();
        CaptureLog("%s%u| %s", what, id, msl->substr(p, e - p).c_str());
        p = e + 1;
    }
}

bool Device::PrepareDrawImpl(D3DPRIMITIVETYPE prim, DrawCall& dc) {
    VertexDecl* decl = st_.decl;
    if (!decl && st_.fvf) decl = DeclForFvf(st_.fvf);
    if (!decl) { D3D9MTL_LOG_ONCE("draw without a vertex declaration"); return false; }
    VertexShader* vs = st_.vs;
    const bool ffp_vs = vs == nullptr;
    if (ffp_vs) vs = FfpVertexShader(decl);
    PixelShader* ps = st_.ps;
    const bool ffp_ps = ps == nullptr;
    if (ffp_ps) ps = FfpPixelShader();
    MTL::RenderCommandEncoder* e = Encoder();
    pass_drawn_ = true;

    // pixel shader variant
    PsKey pk;
    for (uint32_t s = 0; s < 16; ++s) {
        if (!((ps->info.sampler_mask >> s) & 1)) continue;
        BaseTexture* bt = AsBase(st_.tex[s]);
        if (!bt) continue;
        TexStorage* st = bt->st.get();
        pk.tex_type[s] = st->type == D3DRTYPE_CUBETEXTURE ? TexType::kCube : st->type == D3DRTYPE_VOLUMETEXTURE ? TexType::k3D : TexType::k2D;
        if (st->fi->depth && st->type == D3DRTYPE_TEXTURE) {
            if (st->fi->sampled_as_depth) pk.depth_fetch |= uint16_t(1u << s);
            else pk.depth_compare |= uint16_t(1u << s);
        }
        if (st_.ss[s][D3DSAMP_MIPMAPLODBIAS] == kFourCCGet4 && st_.ss[s][D3DSAMP_MAGFILTER] == D3DTEXF_POINT &&
            st->type == D3DRTYPE_TEXTURE && Fetch4Format(st->format) && !((pk.depth_compare >> s) & 1)) {
            pk.fetch4 |= uint16_t(1u << s);
            static bool logged = false;
            if (!logged) { logged = true; Log("d3d9: Fetch4 in use (sampler %u, format %08x)", s, unsigned(st->format)); }
        }
    }
    // a shader declaring a 2D sampler with a depth texture bound gets depth2d; other mismatches bind a dummy
    pk.alpha_func = st_.rs[D3DRS_ALPHATESTENABLE] ? uint8_t(std::min<DWORD>(st_.rs[D3DRS_ALPHAFUNC], 8)) : 8;
    if (ps->info.major < 3 && st_.rs[D3DRS_FOGENABLE]) {
        const DWORD tm = st_.rs[D3DRS_FOGTABLEMODE];
        pk.fog = tm == D3DFOG_LINEAR ? kFogLinear : tm == D3DFOG_EXP ? kFogExp : tm == D3DFOG_EXP2 ? kFogExp2 : kFogVertex;
        if (pk.fog == kFogVertex && !vs->info.writes_fog) pk.fog = kFogNone;
    }
    pk.rt_mask = 0;
    for (int i = 0; i < 4; ++i) if (pass_color_[i] != MTL::PixelFormatInvalid) pk.rt_mask |= uint8_t(1u << i);
    ShaderVariant* psv = PsVariant(ps, pk);
    if (!psv) return false;
    cap_ps_msl_ = &psv->msl;

    // vertex shader variant
    VsKey vk;
    vk.ps_inputs = psv->ps_inputs;
    for (const IoReg& io : vs->info.inputs) {
        for (const D3DVERTEXELEMENT9& el : decl->elems)
            if (el.Usage == io.sem.usage && el.UsageIndex == io.sem.index) { vk.attr[io.reg & 15] = KindOf(el.Type); break; }
    }
    vk.clip_mask = ffp_vs ? 0 : uint8_t(st_.rs[D3DRS_CLIPPLANEENABLE] & 0x3f);
    vk.point_size = prim == D3DPT_POINTLIST;
    MTL::Function* vsf = VsVariant(vs, vk);
    if (!vsf) return false;
    uint64_t vs_vid = 0;
    {
        uint64_t h = Hash64(vk.attr, sizeof vk.attr, Hash64(&vk.clip_mask, 1, Hash64(&vk.point_size, 1)));
        h = Hash64(vk.ps_inputs.data(), vk.ps_inputs.size() * sizeof(Semantic), h);
        vs_vid = vs->variants[h].id;
        cap_vs_msl_ = &vs->variants[h].msl;
    }

    // pipeline
    uint32_t strides[16] = {};
    for (int s = 0; s < 16; ++s) strides[s] = st_.streams[s].stride;
    if (dc.up) strides[0] = dc.up_stride;
    PipelineKey key;
    key.vs = vs_vid;
    key.ps = psv->id;
    uint64_t lh = Hash64(strides, sizeof strides, decl->hash);
    const bool instancing = (st_.streams[0].freq & D3DSTREAMSOURCE_INDEXEDDATA) != 0 && dc.indexed;
    if (instancing) for (int s = 1; s < 16; ++s) { const UINT f = st_.streams[s].freq; lh = Hash64(&f, 4, lh); }
    key.layout = lh ^ (instancing ? 0x9e3779b97f4a7c15ull : 0);
    const DWORD* rs = st_.rs;
    for (int i = 0; i < 4; ++i) {
        key.color[i] = uint32_t(pass_color_[i]);
        if (pass_color_[i] == MTL::PixelFormatInvalid) continue;
        uint32_t b = 0;
        if (rs[D3DRS_ALPHABLENDENABLE]) {
            b = 1 | (rs[D3DRS_SEPARATEALPHABLENDENABLE] ? 2u : 0u) | ((rs[D3DRS_SRCBLEND] & 31) << 2) | ((rs[D3DRS_DESTBLEND] & 31) << 7) |
                ((rs[D3DRS_BLENDOP] & 7) << 12) | ((rs[D3DRS_SRCBLENDALPHA] & 31) << 15) | ((rs[D3DRS_DESTBLENDALPHA] & 31) << 20) |
                ((rs[D3DRS_BLENDOPALPHA] & 7) << 25);
            TexStorage* rst = rt_[i] ? rt_[i]->storage() : nullptr;
            if (rst && rst->fi->x_alpha) b |= 1u << 31;
        }
        key.blend[i] = b;
        static const D3DRENDERSTATETYPE wm[4] = {D3DRS_COLORWRITEENABLE, D3DRS_COLORWRITEENABLE1, D3DRS_COLORWRITEENABLE2, D3DRS_COLORWRITEENABLE3};
        key.write[i] = rs[wm[i]] & 0xf;
    }
    key.depth = uint32_t(pass_depth_);
    key.stencil = uint32_t(pass_stencil_);
    key.samples = pass_samples_;
    if (instancing) st_.streams[0].freq |= 0;  // (instancing flags live in the key through the layout hash)
    MTL::RenderPipelineState* pso = Pipeline(key, vsf, psv->fn, decl, vs->info, strides);
    if (!pso) return false;
    if (es_.pso != pso) { e->setRenderPipelineState(pso); es_.pso = pso; }

    // fixed state
    MTL::DepthStencilState* dss = DepthStencil();
    if (es_.dss != dss) { e->setDepthStencilState(dss); es_.dss = dss; }
    if (pass_stencil_ != MTL::PixelFormatInvalid && es_.stencil_ref != (rs[D3DRS_STENCILREF] & 0xff)) {
        es_.stencil_ref = rs[D3DRS_STENCILREF] & 0xff;
        e->setStencilReferenceValue(es_.stencil_ref);
    }
    const int cull = rs[D3DRS_CULLMODE] == D3DCULL_NONE ? 0 : rs[D3DRS_CULLMODE] == D3DCULL_CW ? 1 : 2;
    if (es_.cull != cull) {
        e->setCullMode(cull == 0 ? MTL::CullModeNone : cull == 1 ? MTL::CullModeFront : MTL::CullModeBack);
        es_.cull = cull;
    }
    const int fill = rs[D3DRS_FILLMODE] == D3DFILL_SOLID ? 0 : 1;
    if (es_.fill != fill) { e->setTriangleFillMode(fill ? MTL::TriangleFillModeLines : MTL::TriangleFillModeFill); es_.fill = fill; }
    {
        float scale = pass_depth_ == MTL::PixelFormatDepth16Unorm ? 65536.0f : 16777216.0f;
        TexStorage* dst = ds_ ? ds_->storage() : nullptr;
        if (dst && (dst->format == D3DFMT_D32 || dst->format == D3DFMT_D32F_LOCKABLE)) scale = 8388608.0f;
        const float bias = AsFloat(rs[D3DRS_DEPTHBIAS]) * scale, slope = AsFloat(rs[D3DRS_SLOPESCALEDEPTHBIAS]);
        if (es_.bias[0] != bias || es_.bias[1] != slope) {
            e->setDepthBias(bias, slope, 0.0f);
            es_.bias[0] = bias;
            es_.bias[1] = slope;
        }
    }
    {
        // D3D9 pixel centers sit on integer coordinates: the viewport moves by half a pixel
        MTL::Viewport vp{double(st_.vp.X) + 0.5, double(st_.vp.Y) + 0.5, double(st_.vp.Width), double(st_.vp.Height),
                         double(st_.vp.MinZ), double(st_.vp.MaxZ)};
        if (!es_.vp_set || memcmp(&vp, &es_.vp, sizeof vp)) { e->setViewport(vp); es_.vp = vp; es_.vp_set = true; }
        RECT r{0, 0, LONG(pass_width_), LONG(pass_height_)};
        if (rs[D3DRS_SCISSORTESTENABLE]) {
            r.left = std::max<LONG>(0, st_.scissor.left);
            r.top = std::max<LONG>(0, st_.scissor.top);
            r.right = std::min<LONG>(LONG(pass_width_), st_.scissor.right);
            r.bottom = std::min<LONG>(LONG(pass_height_), st_.scissor.bottom);
            if (r.right < r.left) r.right = r.left;
            if (r.bottom < r.top) r.bottom = r.top;
        }
        MTL::ScissorRect sc{NS::UInteger(r.left), NS::UInteger(r.top), NS::UInteger(r.right - r.left), NS::UInteger(r.bottom - r.top)};
        if (sc.width == 0 || sc.height == 0) return false;  // nothing visible
        if (!es_.sc_set || memcmp(&sc, &es_.sc, sizeof sc)) { e->setScissorRect(sc); es_.sc = sc; es_.sc_set = true; }
    }
    if (!es_.blend_set || es_.blend_color != rs[D3DRS_BLENDFACTOR]) {
        const DWORD c = rs[D3DRS_BLENDFACTOR];
        e->setBlendColor(float((c >> 16) & 0xff) / 255.0f, float((c >> 8) & 0xff) / 255.0f, float(c & 0xff) / 255.0f, float(c >> 24) / 255.0f);
        es_.blend_color = c;
        es_.blend_set = true;
    }

    // vertex constants
    if (vs_consts_dirty_ || last_vs_ != vs) {
        const int n = std::max(1, vs->info.max_const_f + 1);
        Allocation a = Upload(size_t(n) * 16, 256);
        if (ffp_vs) {
            // c0-c3: (world * view * proj) transposed; c4/c5 viewport for XYZRHW; c6/c7 default colors
            float m[16];
            const D3DMATRIX* ms[3] = {&st_.world, &st_.view, &st_.proj};
            float acc[4][4];
            memcpy(acc, &st_.world, 64);
            for (int k = 1; k < 3; ++k) {
                float r[4][4];
                for (int i = 0; i < 4; ++i)
                    for (int j = 0; j < 4; ++j) {
                        float v = 0;
                        for (int x = 0; x < 4; ++x) v += acc[i][x] * ms[k]->m[x][j];
                        r[i][j] = v;
                    }
                memcpy(acc, r, 64);
            }
            for (int i = 0; i < 4; ++i) for (int j = 0; j < 4; ++j) m[i * 4 + j] = acc[j][i];
            memset(ffp_vsc_, 0, sizeof ffp_vsc_);
            memcpy(ffp_vsc_, m, 64);
            const float W = float(st_.vp.Width ? st_.vp.Width : 1), H = float(st_.vp.Height ? st_.vp.Height : 1);
            ffp_vsc_[4][0] = 2.0f / W; ffp_vsc_[4][1] = -2.0f / H; ffp_vsc_[4][2] = 1.0f;
            ffp_vsc_[5][0] = -1.0f - 2.0f * float(st_.vp.X) / W; ffp_vsc_[5][1] = 1.0f + 2.0f * float(st_.vp.Y) / H;
            ffp_vsc_[6][0] = ffp_vsc_[6][1] = ffp_vsc_[6][2] = ffp_vsc_[6][3] = 1.0f;
            memcpy(a.cpu, ffp_vsc_, size_t(std::min(n, 16)) * 16);
        } else {
            memcpy(a.cpu, st_.vsc, size_t(n) * 16);
            for (const ShaderInfo::DefF& d : vs->info.def_f) if (int(d.reg) < n) memcpy(a.cpu + d.reg * 16, d.v, 16);
        }
        e->setVertexBuffer(a.buffer, a.offset, kVsConstBuffer);
        VsMisc m;
        memset(&m, 0, sizeof m);
        memcpy(m.i, st_.vsi, sizeof m.i);
        for (const ShaderInfo::DefI& d : vs->info.def_i) if (d.reg < 16) memcpy(m.i[d.reg], d.v, 16);
        for (int i = 0; i < 16; ++i) if (st_.vsb[i]) m.b |= 1u << i;
        for (const ShaderInfo::DefB& d : vs->info.def_b) if (d.reg < 16) { if (d.v) m.b |= 1u << d.reg; else m.b &= ~(1u << d.reg); }
        memcpy(m.clip, st_.clip, sizeof st_.clip);
        m.point[0] = AsFloat(rs[D3DRS_POINTSIZE]);
        m.point[1] = AsFloat(rs[D3DRS_POINTSIZE_MIN]);
        m.point[2] = AsFloat(rs[D3DRS_POINTSIZE_MAX]);
        e->setVertexBytes(&m, sizeof m, kVsMiscBuffer);
        last_vs_ = vs;
        vs_consts_dirty_ = false;
    }
    // pixel constants
    if (ps_consts_dirty_ || last_ps_ != ps) {
        const int n = std::max(1, ps->info.max_const_f + 1);
        Allocation a = Upload(size_t(n) * 16, 256);
        if (ffp_ps) {
            const DWORD tf = rs[D3DRS_TEXTUREFACTOR];
            float c[4][4] = {{float((tf >> 16) & 0xff) / 255.0f, float((tf >> 8) & 0xff) / 255.0f, float(tf & 0xff) / 255.0f, float(tf >> 24) / 255.0f},
                             {0.5f, 0.5f, 0.5f, 0.5f}, {1, 1, 1, 1}, {0, 0, 0, 0}};
            memset(a.cpu, 0, size_t(n) * 16);
            memcpy(a.cpu, c, size_t(std::min(n, 4)) * 16);
        } else {
            memcpy(a.cpu, st_.psc, size_t(n) * 16);
            for (const ShaderInfo::DefF& d : ps->info.def_f) if (int(d.reg) < n) memcpy(a.cpu + d.reg * 16, d.v, 16);
        }
        e->setFragmentBuffer(a.buffer, a.offset, kPsConstBuffer);
        PsMisc m;
        memset(&m, 0, sizeof m);
        memcpy(m.i, st_.psi, sizeof m.i);
        for (const ShaderInfo::DefI& d : ps->info.def_i) if (d.reg < 16) memcpy(m.i[d.reg], d.v, 16);
        for (int i = 0; i < 16; ++i) if (st_.psb[i]) m.b |= 1u << i;
        for (const ShaderInfo::DefB& d : ps->info.def_b) if (d.reg < 16) { if (d.v) m.b |= 1u << d.reg; else m.b &= ~(1u << d.reg); }
        m.alpha_ref = float(rs[D3DRS_ALPHAREF] & 0xff);
        for (int s = 0; s < 16; ++s) {
            const DWORD b = st_.ss[s][D3DSAMP_MIPMAPLODBIAS];
            m.lod_bias[s] = b == kFourCCGet4 || b == kFourCCGet1 ? 0.0f : AsFloat(b);  // Fetch4 switches, not biases
        }
        const DWORD fc = rs[D3DRS_FOGCOLOR];
        m.fog_color[0] = float((fc >> 16) & 0xff) / 255.0f;
        m.fog_color[1] = float((fc >> 8) & 0xff) / 255.0f;
        m.fog_color[2] = float(fc & 0xff) / 255.0f;
        m.fog_color[3] = 1.0f;
        m.fog[0] = AsFloat(rs[D3DRS_FOGSTART]);
        m.fog[1] = AsFloat(rs[D3DRS_FOGEND]);
        m.fog[2] = AsFloat(rs[D3DRS_FOGDENSITY]);
        for (int s = 0; s < 8; ++s) {
            m.bumpenv[s][0] = AsFloat(st_.tss[s][D3DTSS_BUMPENVMAT00]);
            m.bumpenv[s][1] = AsFloat(st_.tss[s][D3DTSS_BUMPENVMAT01]);
            m.bumpenv[s][2] = AsFloat(st_.tss[s][D3DTSS_BUMPENVMAT10]);
            m.bumpenv[s][3] = AsFloat(st_.tss[s][D3DTSS_BUMPENVMAT11]);
        }
        e->setFragmentBytes(&m, sizeof m, kPsMiscBuffer);
        last_ps_ = ps;
        ps_consts_dirty_ = false;
    }

    // textures
    for (uint32_t s = 0; s < 16; ++s) {
        if (!((ps->info.sampler_mask >> s) & 1)) continue;
        bool cmp, fetch;
        const TexType want = ps->info.major == 1 ? pk.tex_type[s] : ps->info.sampler_type[s];
        MTL::Texture* t = TextureFor(int(s), want, &cmp, &fetch);
        const bool want_depth = ((pk.depth_compare | pk.depth_fetch) >> s) & 1;
        if (want_depth && !(cmp || fetch)) t = dummy_[3];
        if (!want_depth && (cmp || fetch)) t = dummy_[0];
        e->setFragmentTexture(t, s);
        e->setFragmentSamplerState(Sampler(int(s)), s);
    }
    for (uint32_t s = 0; s < 4; ++s) {
        if (!((vs->info.sampler_mask >> s) & 1)) continue;
        bool cmp, fetch;
        MTL::Texture* t = TextureFor(int(16 + s), vs->info.sampler_type[s], &cmp, &fetch);
        if (cmp || fetch) t = dummy_[0];
        e->setVertexTexture(t, s);
        e->setVertexSamplerState(Sampler(int(16 + s)), s);
    }

    // vertex buffers
    uint32_t used = 0;
    for (const D3DVERTEXELEMENT9& el : decl->elems) if (el.Stream < 16) used |= 1u << el.Stream;
    for (uint32_t s = 0; s < 16; ++s) {
        if (!(used & (1u << s))) continue;
        if (dc.up && s == 0) { e->setVertexBuffer(dc.up_buf, dc.up_offset, 0); continue; }
        VertexBuffer* vb = st_.streams[s].vb;
        if (!vb) { e->setVertexBuffer(zero_buf_, 0, s); continue; }
        vb->use.serial = serial_;
        e->setVertexBuffer(vb->buffer(), st_.streams[s].offset, s);
    }
    if (st_.ib && dc.indexed && !dc.up) st_.ib->use.serial = serial_;
    return true;
}

void Device::Draw(DrawCall& dc) {
    MTL::RenderCommandEncoder* e = enc_;
    if (!e || !dc.count) return;
    if (dc.indexed) {
        g_frame.draws.fetch_add(1, std::memory_order_relaxed);
        e->drawIndexedPrimitives(dc.prim, dc.count, dc.itype, dc.ibuf, dc.ioffset, dc.instances, dc.base_vertex, 0);
    } else {
        g_frame.draws.fetch_add(1, std::memory_order_relaxed);
        e->drawPrimitives(dc.prim, dc.start_vertex, dc.count, dc.instances);
    }
}

HRESULT Device::DrawPrimitive(D3DPRIMITIVETYPE t, UINT start, UINT count) {
    std::lock_guard<std::recursive_mutex> l(mutex_);
    Pool pool;
    DrawCall dc;
    dc.prim = PrimType(t);
    dc.count = VertexCount(t, count);
    if (!dc.count) return D3D_OK;
    if (t == D3DPT_TRIANGLEFAN) {
        // fan -> list through generated indices
        Allocation a = Upload(size_t(count) * 3 * 4, 4);
        uint32_t* idx = reinterpret_cast<uint32_t*>(a.cpu);
        for (UINT i = 0; i < count; ++i) { idx[3 * i] = 0; idx[3 * i + 1] = i + 1; idx[3 * i + 2] = i + 2; }
        dc.indexed = true;
        dc.ibuf = a.buffer;
        dc.ioffset = a.offset;
        dc.itype = MTL::IndexTypeUInt32;
        dc.count = count * 3;
        dc.base_vertex = int32_t(start);
        if (!PrepareDraw(t, dc)) return D3D_OK;
        Draw(dc);
        return D3D_OK;
    }
    dc.start_vertex = start;
    if (!PrepareDraw(t, dc)) return D3D_OK;
    Draw(dc);
    return D3D_OK;
}

HRESULT Device::DrawIndexedPrimitive(D3DPRIMITIVETYPE t, INT base, UINT, UINT, UINT start, UINT count) {
    std::lock_guard<std::recursive_mutex> l(mutex_);
    Pool pool;
    IndexBuffer* ib = st_.ib;
    if (!ib) return D3DERR_INVALIDCALL;
    DrawCall dc;
    dc.prim = PrimType(t);
    dc.count = VertexCount(t, count);
    if (!dc.count) return D3D_OK;
    dc.indexed = true;
    dc.base_vertex = base;
    dc.instances = InstanceCount();
    const uint32_t isz = ib->index_size();
    dc.itype = isz == 4 ? MTL::IndexTypeUInt32 : MTL::IndexTypeUInt16;
    const size_t off = size_t(start) * isz;
    if (t == D3DPT_TRIANGLEFAN) {
        Allocation a = Upload(size_t(count) * 3 * 4, 4);
        uint32_t* idx = reinterpret_cast<uint32_t*>(a.cpu);
        const uint8_t* src = ib->contents() + off;
        auto get = [&](UINT i) -> uint32_t { return isz == 4 ? reinterpret_cast<const uint32_t*>(src)[i] : reinterpret_cast<const uint16_t*>(src)[i]; };
        for (UINT i = 0; i < count; ++i) { idx[3 * i] = get(0); idx[3 * i + 1] = get(i + 1); idx[3 * i + 2] = get(i + 2); }
        dc.ibuf = a.buffer;
        dc.ioffset = a.offset;
        dc.itype = MTL::IndexTypeUInt32;
        dc.count = count * 3;
    } else if (off % 4 != 0) {
        // Metal wants 4-byte aligned index offsets: copy the range
        Allocation a = Upload(size_t(dc.count) * isz, 4);
        memcpy(a.cpu, ib->contents() + off, size_t(dc.count) * isz);
        dc.ibuf = a.buffer;
        dc.ioffset = a.offset;
    } else {
        dc.ibuf = ib->buffer();
        dc.ioffset = off;
    }
    if (off + size_t(VertexCount(t, count)) * isz > ib->size() && t != D3DPT_TRIANGLEFAN) return D3DERR_INVALIDCALL;
    if (!PrepareDraw(t, dc)) return D3D_OK;
    Draw(dc);
    return D3D_OK;
}

HRESULT Device::DrawPrimitiveUP(D3DPRIMITIVETYPE t, UINT count, const void* data, UINT stride) {
    if (!data || !stride) return D3DERR_INVALIDCALL;
    std::lock_guard<std::recursive_mutex> l(mutex_);
    Pool pool;
    const uint32_t nv = VertexCount(t, count);
    if (!nv) return D3D_OK;
    Allocation v = Upload(size_t(nv) * stride, 16);
    memcpy(v.cpu, data, size_t(nv) * stride);
    DrawCall dc;
    dc.prim = PrimType(t);
    dc.count = nv;
    dc.up = true;
    dc.up_buf = v.buffer;
    dc.up_offset = v.offset;
    dc.up_stride = stride;
    if (t == D3DPT_TRIANGLEFAN) {
        Allocation a = Upload(size_t(count) * 3 * 4, 4);
        uint32_t* idx = reinterpret_cast<uint32_t*>(a.cpu);
        for (UINT i = 0; i < count; ++i) { idx[3 * i] = 0; idx[3 * i + 1] = i + 1; idx[3 * i + 2] = i + 2; }
        dc.indexed = true;
        dc.ibuf = a.buffer;
        dc.ioffset = a.offset;
        dc.itype = MTL::IndexTypeUInt32;
        dc.count = count * 3;
    }
    if (!PrepareDraw(t, dc)) return D3D_OK;
    Draw(dc);
    // D3D9: UP draws unbind stream 0 and the index buffer
    SetStreamSource(0, nullptr, 0, 0);
    return D3D_OK;
}

HRESULT Device::DrawIndexedPrimitiveUP(D3DPRIMITIVETYPE t, UINT min_index, UINT num_vertices, UINT count, const void* indices,
                                       D3DFORMAT ifmt, const void* data, UINT stride) {
    if (!data || !indices || !stride) return D3DERR_INVALIDCALL;
    std::lock_guard<std::recursive_mutex> l(mutex_);
    Pool pool;
    const uint32_t ni = VertexCount(t, count);
    if (!ni) return D3D_OK;
    const uint32_t isz = ifmt == D3DFMT_INDEX32 ? 4 : 2;
    const size_t vbytes = size_t(min_index + num_vertices) * stride;
    Allocation v = Upload(vbytes, 16);
    memcpy(v.cpu, data, vbytes);
    DrawCall dc;
    dc.prim = PrimType(t);
    dc.up = true;
    dc.up_buf = v.buffer;
    dc.up_offset = v.offset;
    dc.up_stride = stride;
    dc.indexed = true;
    if (t == D3DPT_TRIANGLEFAN) {
        Allocation a = Upload(size_t(count) * 3 * 4, 4);
        uint32_t* idx = reinterpret_cast<uint32_t*>(a.cpu);
        auto get = [&](UINT i) -> uint32_t { return isz == 4 ? static_cast<const uint32_t*>(indices)[i] : static_cast<const uint16_t*>(indices)[i]; };
        for (UINT i = 0; i < count; ++i) { idx[3 * i] = get(0); idx[3 * i + 1] = get(i + 1); idx[3 * i + 2] = get(i + 2); }
        dc.ibuf = a.buffer;
        dc.ioffset = a.offset;
        dc.itype = MTL::IndexTypeUInt32;
        dc.count = count * 3;
    } else {
        Allocation a = Upload(size_t(ni) * isz, 4);
        memcpy(a.cpu, indices, size_t(ni) * isz);
        dc.ibuf = a.buffer;
        dc.ioffset = a.offset;
        dc.itype = isz == 4 ? MTL::IndexTypeUInt32 : MTL::IndexTypeUInt16;
        dc.count = ni;
    }
    if (!PrepareDraw(t, dc)) return D3D_OK;
    Draw(dc);
    SetStreamSource(0, nullptr, 0, 0);
    SetIndices(nullptr);
    return D3D_OK;
}

}  // namespace d3d9mtl
