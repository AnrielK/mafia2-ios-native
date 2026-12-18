// IDirect3D9 (the adapter), caps, Direct3DCreate9 and small shared helpers.
#define NS_PRIVATE_IMPLEMENTATION
#define MTL_PRIVATE_IMPLEMENTATION
#define CA_PRIVATE_IMPLEMENTATION
#include <cstring>
#include "d3d9_device.h"

#include <cstdarg>
#include <cstdio>

namespace d3d9mtl {

void (*g_log_sink)(const char*) = nullptr;

void Log(const char* fmt, ...) {
    char buf[4096];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (g_log_sink) g_log_sink(buf);
    else fprintf(stderr, "d3d9mtl: %s\n", buf);
}

uint64_t Hash64(const void* data, size_t n, uint64_t h) {
    // 8 bytes a step: the byte-wise FNV over strides, attributes and inputs for every draw was ~1% of the render
    // thread (thousands of draws a frame). Only in-memory maps use it.
    const uint8_t* p = static_cast<const uint8_t*>(data);
    size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        uint64_t w;
        memcpy(&w, p + i, 8);
        h = (h ^ w) * 0xff51afd7ed558ccdull;
        h ^= h >> 32;
    }
    for (; i < n; ++i) h = (h ^ p[i]) * 1099511628211ull;
    return h;
}

// ---- private data ----
HRESULT PrivateData::Set(REFGUID g, const void* data, DWORD size, DWORD flags) {
    std::lock_guard<std::mutex> l(m_);
    Free(g);
    Entry e;
    e.g = g;
    if (flags & D3DSPD_IUNKNOWN) {
        if (size != sizeof(IUnknown*)) return D3DERR_INVALIDCALL;
        e.unk = *static_cast<IUnknown* const*>(data);
        if (e.unk) e.unk->AddRef();
    } else {
        e.bytes.assign(static_cast<const uint8_t*>(data), static_cast<const uint8_t*>(data) + size);
    }
    entries_.push_back(std::move(e));
    return D3D_OK;
}
HRESULT PrivateData::Get(REFGUID g, void* data, DWORD* size) {
    std::lock_guard<std::mutex> l(m_);
    for (Entry& e : entries_) {
        if (memcmp(&e.g, &g, sizeof g)) continue;
        DWORD need = e.unk ? DWORD(sizeof(IUnknown*)) : DWORD(e.bytes.size());
        if (!data) { *size = need; return D3D_OK; }
        if (*size < need) { *size = need; return D3DERR_MOREDATA; }
        if (e.unk) { *static_cast<IUnknown**>(data) = e.unk; e.unk->AddRef(); }
        else memcpy(data, e.bytes.data(), need);
        *size = need;
        return D3D_OK;
    }
    return D3DERR_NOTFOUND;
}
HRESULT PrivateData::Free(REFGUID g) {
    for (size_t i = 0; i < entries_.size(); ++i) {
        if (memcmp(&entries_[i].g, &g, sizeof g)) continue;
        if (entries_[i].unk) entries_[i].unk->Release();
        entries_.erase(entries_.begin() + long(i));
        return D3D_OK;
    }
    return D3DERR_NOTFOUND;
}

// ---- ring ----
Ring::~Ring() {
    auto rel = [](Chunk& c) { if (c.buf) c.buf->release(); };
    rel(cur_);
    for (Chunk& c : in_flight_) rel(c);
    for (Chunk& c : used_chunks_) rel(c);
    for (Chunk& c : free_) rel(c);
}

Allocation Ring::Alloc(size_t size, size_t align) {
    size_t off = (used_ + align - 1) & ~(align - 1);
    if (!cur_.buf || off + size > cur_.size) {
        if (cur_.buf) used_chunks_.push_back(cur_);
        cur_ = {nullptr, 0, 0};
        const size_t want = std::max(size, chunk_);
        for (size_t i = 0; i < free_.size(); ++i) {
            if (free_[i].size >= want && (size > chunk_ ? free_[i].size < want * 2 : true)) {
                cur_ = free_[i];
                free_.erase(free_.begin() + long(i));
                break;
            }
        }
        if (!cur_.buf) {
            cur_.buf = dev_->newBuffer(want, MTL::ResourceStorageModeShared | MTL::ResourceCPUCacheModeWriteCombined);
            cur_.size = want;
        }
        off = 0;
    }
    used_ = off + size;
    Allocation a;
    a.buffer = cur_.buf;
    a.offset = off;
    a.cpu = static_cast<uint8_t*>(cur_.buf->contents()) + off;
    return a;
}

void Ring::Retire(uint64_t serial) {
    if (cur_.buf && used_) { used_chunks_.push_back(cur_); cur_ = {nullptr, 0, 0}; used_ = 0; }
    for (Chunk& c : used_chunks_) { c.retire = serial; in_flight_.push_back(c); }
    used_chunks_.clear();
}

void Ring::Recycle(uint64_t completed) {
    for (size_t i = 0; i < in_flight_.size();) {
        if (in_flight_[i].retire <= completed) {
            // big one-off chunks are dropped, regular ones reused
            if (in_flight_[i].size > chunk_ * 4 || free_.size() > 16) in_flight_[i].buf->release();
            else free_.push_back(in_flight_[i]);
            in_flight_.erase(in_flight_.begin() + long(i));
        } else {
            ++i;
        }
    }
}

// ---- adapter ----
Direct3D9::Direct3D9() {
    mtl_ = MTL::CreateSystemDefaultDevice();
    if (mtl_) Log("Metal device: %s", mtl_->name()->utf8String());
    else Log("no Metal device");
}
Direct3D9::~Direct3D9() { if (mtl_) mtl_->release(); }

HRESULT Direct3D9::GetAdapterIdentifier(UINT a, DWORD, D3DADAPTER_IDENTIFIER9* id) {
    if (a != 0 || !id) return D3DERR_INVALIDCALL;
    memset(id, 0, sizeof *id);
    snprintf(id->Driver, sizeof id->Driver, "d3d9metal");
    snprintf(id->Description, sizeof id->Description, "%s", mtl_ ? mtl_->name()->utf8String() : "Apple GPU");
    snprintf(id->DeviceName, sizeof id->DeviceName, "\\\\.\\DISPLAY1");
    id->DriverVersion.QuadPart = (uint64_t(8) << 48) | (uint64_t(17) << 32) | (uint64_t(10) << 16) | 1;
    id->VendorId = 0x106b;  // Apple (the bridge reports unknown vendors to the game as a card it knows)
    id->DeviceId = 0x0001;
    id->WHQLLevel = 1;
    return D3D_OK;
}

// The resolutions the game's settings offer: the backbuffer is scaled to the screen, so any size works; the wide ones
// fit a phone (2796x1290 is the iPhone 15 Pro Max's panel).
namespace {
const struct { UINT w, h; } kModes[] = {
    {960, 540}, {1280, 720}, {1398, 645}, {1600, 900}, {1920, 886}, {1920, 1080}, {2560, 1181}, {2796, 1290},
};
}
UINT Direct3D9::GetAdapterModeCount(UINT, D3DFORMAT f) {
    return f == D3DFMT_X8R8G8B8 || f == D3DFMT_A8R8G8B8 ? UINT(sizeof kModes / sizeof kModes[0]) : 0;
}
HRESULT Direct3D9::EnumAdapterModes(UINT, D3DFORMAT f, UINT i, D3DDISPLAYMODE* m) {
    if (!m || i >= sizeof kModes / sizeof kModes[0] || (f != D3DFMT_X8R8G8B8 && f != D3DFMT_A8R8G8B8)) return D3DERR_INVALIDCALL;
    m->Width = kModes[i].w;
    m->Height = kModes[i].h;
    m->RefreshRate = 60;
    m->Format = f;
    return D3D_OK;
}
HRESULT Direct3D9::GetAdapterDisplayMode(UINT, D3DDISPLAYMODE* m) {
    if (!m) return D3DERR_INVALIDCALL;
    m->Width = 1920;
    m->Height = 1080;
    m->RefreshRate = 60;
    m->Format = D3DFMT_X8R8G8B8;
    return D3D_OK;
}

HRESULT Direct3D9::CheckDeviceType(UINT a, D3DDEVTYPE t, D3DFORMAT, D3DFORMAT bb, WINBOOL) {
    if (a != 0 || t != D3DDEVTYPE_HAL) return D3DERR_NOTAVAILABLE;
    return bb == D3DFMT_UNKNOWN || bb == D3DFMT_X8R8G8B8 || bb == D3DFMT_A8R8G8B8 || bb == D3DFMT_R5G6B5 ||
                   bb == D3DFMT_A2R10G10B10 ? D3D_OK : D3DERR_NOTAVAILABLE;
}

HRESULT Direct3D9::CheckDeviceFormat(UINT a, D3DDEVTYPE t, D3DFORMAT, DWORD usage, D3DRESOURCETYPE rt, D3DFORMAT f) {
    if (a != 0 || t != D3DDEVTYPE_HAL) return D3DERR_NOTAVAILABLE;
    const FormatInfo* fi = GetFormat(f);
    if (!fi) return D3DERR_NOTAVAILABLE;
    const bool bc_ok = mtl_ && mtl_->supportsBCTextureCompression();
    if (fi->block > 1 && !bc_ok) return D3DERR_NOTAVAILABLE;  // the bridge then decodes DXT itself
    if (fi->null_rt) return (usage & D3DUSAGE_RENDERTARGET) && (rt == D3DRTYPE_SURFACE || rt == D3DRTYPE_TEXTURE) ? D3D_OK : D3DERR_NOTAVAILABLE;
    if ((usage & D3DUSAGE_RENDERTARGET) && (!fi->renderable || fi->depth)) return D3DERR_NOTAVAILABLE;
    if ((usage & D3DUSAGE_DEPTHSTENCIL) && !fi->depth) return D3DERR_NOTAVAILABLE;
    if (fi->depth && !(usage & D3DUSAGE_DEPTHSTENCIL) && rt == D3DRTYPE_TEXTURE && !fi->sampled_as_depth &&
        f != D3DFMT_D16 && f != D3DFMT_D24S8 && f != D3DFMT_D24X8)
        return D3DERR_NOTAVAILABLE;
    if (fi->depth && (rt == D3DRTYPE_VOLUMETEXTURE || rt == D3DRTYPE_CUBETEXTURE)) return D3DERR_NOTAVAILABLE;
    if (rt == D3DRTYPE_VOLUMETEXTURE && fi->block > 1 && !bc_ok) return D3DERR_NOTAVAILABLE;
    if ((usage & D3DUSAGE_QUERY_VERTEXTEXTURE) && !(f == D3DFMT_R32F || f == D3DFMT_A32B32G32R32F || f == D3DFMT_A16B16G16R16F ||
                                                     f == D3DFMT_R16F || f == D3DFMT_A8R8G8B8))
        return D3DERR_NOTAVAILABLE;
    if ((usage & D3DUSAGE_QUERY_SRGBREAD) && fi->srgb == MTL::PixelFormatInvalid) return D3DERR_NOTAVAILABLE;
    if ((usage & D3DUSAGE_QUERY_SRGBWRITE) && (fi->srgb == MTL::PixelFormatInvalid || !fi->renderable)) return D3DERR_NOTAVAILABLE;
    if ((usage & D3DUSAGE_QUERY_POSTPIXELSHADER_BLENDING) && (f == D3DFMT_A32B32G32R32F || f == D3DFMT_G32R32F))
        return D3DERR_NOTAVAILABLE;
    if ((usage & D3DUSAGE_AUTOGENMIPMAP) && (fi->block > 1 || fi->depth || fi->convert)) return D3DOK_NOAUTOGEN;
    return D3D_OK;
}

HRESULT Direct3D9::CheckDeviceMultiSampleType(UINT a, D3DDEVTYPE, D3DFORMAT f, WINBOOL, D3DMULTISAMPLE_TYPE ms, DWORD* q) {
    if (a != 0) return D3DERR_INVALIDCALL;
    if (q) *q = 0;
    if (ms == D3DMULTISAMPLE_NONE) { if (q) *q = 1; return D3D_OK; }
    const FormatInfo* fi = GetFormat(f);
    if (!fi || !fi->renderable || fi->block > 1) return D3DERR_NOTAVAILABLE;
    const UINT n = ms == D3DMULTISAMPLE_NONMASKABLE ? 4 : UINT(ms);
    if (!mtl_ || !mtl_->supportsTextureSampleCount(n)) return D3DERR_NOTAVAILABLE;
    if (q) *q = 1;
    return D3D_OK;
}

HRESULT Direct3D9::CheckDepthStencilMatch(UINT, D3DDEVTYPE, D3DFORMAT, D3DFORMAT, D3DFORMAT ds) {
    const FormatInfo* fi = GetFormat(ds);
    return fi && fi->depth ? D3D_OK : D3DERR_NOTAVAILABLE;
}

HRESULT Direct3D9::CheckDeviceFormatConversion(UINT, D3DDEVTYPE, D3DFORMAT src, D3DFORMAT dst) {
    const FormatInfo* a = GetFormat(src);
    const FormatInfo* b = GetFormat(dst);
    return a && b && b->renderable && !b->depth ? D3D_OK : D3DERR_NOTAVAILABLE;
}

void Direct3D9::FillCaps(D3DCAPS9* c, MTL::Device*) {
    memset(c, 0, sizeof *c);
    c->DeviceType = D3DDEVTYPE_HAL;
    c->AdapterOrdinal = 0;
    c->Caps = 0;
    c->Caps2 = D3DCAPS2_CANAUTOGENMIPMAP | D3DCAPS2_DYNAMICTEXTURES | D3DCAPS2_FULLSCREENGAMMA | D3DCAPS2_CANCALIBRATEGAMMA;
    c->Caps3 = D3DCAPS3_ALPHA_FULLSCREEN_FLIP_OR_DISCARD | D3DCAPS3_COPY_TO_VIDMEM | D3DCAPS3_COPY_TO_SYSTEMMEM |
               D3DCAPS3_LINEAR_TO_SRGB_PRESENTATION;
    c->PresentationIntervals = D3DPRESENT_INTERVAL_DEFAULT | D3DPRESENT_INTERVAL_ONE | D3DPRESENT_INTERVAL_TWO | D3DPRESENT_INTERVAL_IMMEDIATE;
    c->CursorCaps = D3DCURSORCAPS_COLOR | D3DCURSORCAPS_LOWRES;
    c->DevCaps = D3DDEVCAPS_EXECUTESYSTEMMEMORY | D3DDEVCAPS_EXECUTEVIDEOMEMORY | D3DDEVCAPS_TLVERTEXSYSTEMMEMORY |
                 D3DDEVCAPS_TLVERTEXVIDEOMEMORY | D3DDEVCAPS_TEXTURESYSTEMMEMORY | D3DDEVCAPS_TEXTUREVIDEOMEMORY |
                 D3DDEVCAPS_DRAWPRIMTLVERTEX | D3DDEVCAPS_CANRENDERAFTERFLIP | D3DDEVCAPS_TEXTURENONLOCALVIDMEM |
                 D3DDEVCAPS_DRAWPRIMITIVES2 | D3DDEVCAPS_DRAWPRIMITIVES2EX | D3DDEVCAPS_HWTRANSFORMANDLIGHT |
                 D3DDEVCAPS_CANBLTSYSTONONLOCAL | D3DDEVCAPS_HWRASTERIZATION | D3DDEVCAPS_PUREDEVICE;
    c->PrimitiveMiscCaps = D3DPMISCCAPS_MASKZ | D3DPMISCCAPS_CULLNONE | D3DPMISCCAPS_CULLCW | D3DPMISCCAPS_CULLCCW |
                           D3DPMISCCAPS_COLORWRITEENABLE | D3DPMISCCAPS_CLIPPLANESCALEDPOINTS | D3DPMISCCAPS_TSSARGTEMP |
                           D3DPMISCCAPS_BLENDOP | D3DPMISCCAPS_INDEPENDENTWRITEMASKS | D3DPMISCCAPS_FOGANDSPECULARALPHA |
                           D3DPMISCCAPS_SEPARATEALPHABLEND | D3DPMISCCAPS_MRTINDEPENDENTBITDEPTHS |
                           D3DPMISCCAPS_MRTPOSTPIXELSHADERBLENDING | D3DPMISCCAPS_FOGVERTEXCLAMPED | D3DPMISCCAPS_POSTBLENDSRGBCONVERT;
    c->RasterCaps = D3DPRASTERCAPS_DITHER | D3DPRASTERCAPS_ZTEST | D3DPRASTERCAPS_FOGVERTEX | D3DPRASTERCAPS_FOGTABLE |
                    D3DPRASTERCAPS_MIPMAPLODBIAS | D3DPRASTERCAPS_ZFOG | D3DPRASTERCAPS_FOGRANGE | D3DPRASTERCAPS_ANISOTROPY |
                    D3DPRASTERCAPS_SCISSORTEST | D3DPRASTERCAPS_SLOPESCALEDEPTHBIAS | D3DPRASTERCAPS_DEPTHBIAS |
                    D3DPRASTERCAPS_MULTISAMPLE_TOGGLE;
    c->ZCmpCaps = c->AlphaCmpCaps = 0xff;
    const DWORD blend = D3DPBLENDCAPS_ZERO | D3DPBLENDCAPS_ONE | D3DPBLENDCAPS_SRCCOLOR | D3DPBLENDCAPS_INVSRCCOLOR |
                        D3DPBLENDCAPS_SRCALPHA | D3DPBLENDCAPS_INVSRCALPHA | D3DPBLENDCAPS_DESTALPHA | D3DPBLENDCAPS_INVDESTALPHA |
                        D3DPBLENDCAPS_DESTCOLOR | D3DPBLENDCAPS_INVDESTCOLOR | D3DPBLENDCAPS_SRCALPHASAT |
                        D3DPBLENDCAPS_BOTHSRCALPHA | D3DPBLENDCAPS_BOTHINVSRCALPHA | D3DPBLENDCAPS_BLENDFACTOR;
    c->SrcBlendCaps = c->DestBlendCaps = blend;
    c->ShadeCaps = D3DPSHADECAPS_COLORGOURAUDRGB | D3DPSHADECAPS_SPECULARGOURAUDRGB | D3DPSHADECAPS_ALPHAGOURAUDBLEND | D3DPSHADECAPS_FOGGOURAUD;
    c->TextureCaps = D3DPTEXTURECAPS_PERSPECTIVE | D3DPTEXTURECAPS_ALPHA | D3DPTEXTURECAPS_PROJECTED | D3DPTEXTURECAPS_CUBEMAP |
                     D3DPTEXTURECAPS_VOLUMEMAP | D3DPTEXTURECAPS_MIPMAP | D3DPTEXTURECAPS_MIPVOLUMEMAP | D3DPTEXTURECAPS_MIPCUBEMAP;
    const DWORD filt = D3DPTFILTERCAPS_MINFPOINT | D3DPTFILTERCAPS_MINFLINEAR | D3DPTFILTERCAPS_MINFANISOTROPIC |
                       D3DPTFILTERCAPS_MIPFPOINT | D3DPTFILTERCAPS_MIPFLINEAR | D3DPTFILTERCAPS_MAGFPOINT |
                       D3DPTFILTERCAPS_MAGFLINEAR | D3DPTFILTERCAPS_MAGFANISOTROPIC;
    c->TextureFilterCaps = c->CubeTextureFilterCaps = c->VolumeTextureFilterCaps = filt;
    c->StretchRectFilterCaps = D3DPTFILTERCAPS_MINFPOINT | D3DPTFILTERCAPS_MINFLINEAR | D3DPTFILTERCAPS_MAGFPOINT | D3DPTFILTERCAPS_MAGFLINEAR;
    c->VertexTextureFilterCaps = D3DPTFILTERCAPS_MINFPOINT | D3DPTFILTERCAPS_MINFLINEAR | D3DPTFILTERCAPS_MAGFPOINT | D3DPTFILTERCAPS_MAGFLINEAR;
    const DWORD addr = D3DPTADDRESSCAPS_WRAP | D3DPTADDRESSCAPS_MIRROR | D3DPTADDRESSCAPS_CLAMP | D3DPTADDRESSCAPS_BORDER |
                       D3DPTADDRESSCAPS_INDEPENDENTUV | D3DPTADDRESSCAPS_MIRRORONCE;
    c->TextureAddressCaps = c->VolumeTextureAddressCaps = addr;
    c->LineCaps = D3DLINECAPS_TEXTURE | D3DLINECAPS_ZTEST | D3DLINECAPS_BLEND | D3DLINECAPS_ALPHACMP | D3DLINECAPS_FOG;
    c->MaxTextureWidth = c->MaxTextureHeight = 8192;
    c->MaxVolumeExtent = 2048;
    c->MaxTextureRepeat = 8192;
    c->MaxTextureAspectRatio = 8192;
    c->MaxAnisotropy = 16;
    c->MaxVertexW = 1e10f;
    c->GuardBandLeft = c->GuardBandTop = -32768.0f;
    c->GuardBandRight = c->GuardBandBottom = 32768.0f;
    c->ExtentsAdjust = 0;
    c->StencilCaps = D3DSTENCILCAPS_KEEP | D3DSTENCILCAPS_ZERO | D3DSTENCILCAPS_REPLACE | D3DSTENCILCAPS_INCRSAT |
                     D3DSTENCILCAPS_DECRSAT | D3DSTENCILCAPS_INVERT | D3DSTENCILCAPS_INCR | D3DSTENCILCAPS_DECR | D3DSTENCILCAPS_TWOSIDED;
    c->FVFCaps = 8 | D3DFVFCAPS_PSIZE;
    c->TextureOpCaps = D3DTEXOPCAPS_DISABLE | D3DTEXOPCAPS_SELECTARG1 | D3DTEXOPCAPS_SELECTARG2 | D3DTEXOPCAPS_MODULATE |
                       D3DTEXOPCAPS_MODULATE2X | D3DTEXOPCAPS_MODULATE4X | D3DTEXOPCAPS_ADD | D3DTEXOPCAPS_ADDSIGNED |
                       D3DTEXOPCAPS_ADDSIGNED2X | D3DTEXOPCAPS_SUBTRACT | D3DTEXOPCAPS_ADDSMOOTH |
                       D3DTEXOPCAPS_BLENDDIFFUSEALPHA | D3DTEXOPCAPS_BLENDTEXTUREALPHA | D3DTEXOPCAPS_BLENDFACTORALPHA |
                       D3DTEXOPCAPS_BLENDCURRENTALPHA | D3DTEXOPCAPS_DOTPRODUCT3 | D3DTEXOPCAPS_MULTIPLYADD | D3DTEXOPCAPS_LERP;
    c->MaxTextureBlendStages = 8;
    c->MaxSimultaneousTextures = 8;
    c->VertexProcessingCaps = D3DVTXPCAPS_TEXGEN | D3DVTXPCAPS_MATERIALSOURCE7 | D3DVTXPCAPS_DIRECTIONALLIGHTS |
                              D3DVTXPCAPS_POSITIONALLIGHTS | D3DVTXPCAPS_LOCALVIEWER;
    c->MaxActiveLights = 8;
    c->MaxUserClipPlanes = 6;
    c->MaxVertexBlendMatrices = 4;
    c->MaxVertexBlendMatrixIndex = 0;
    c->MaxPointSize = 256.0f;
    c->MaxPrimitiveCount = 0x555555;
    c->MaxVertexIndex = 0xffffff;
    c->MaxStreams = 16;
    c->MaxStreamStride = 508;
    c->VertexShaderVersion = D3DVS_VERSION(3, 0);
    c->MaxVertexShaderConst = 256;
    c->PixelShaderVersion = D3DPS_VERSION(3, 0);
    c->PixelShader1xMaxValue = 65504.0f;
    c->DevCaps2 = D3DDEVCAPS2_STREAMOFFSET | D3DDEVCAPS2_VERTEXELEMENTSCANSHARESTREAMOFFSET | D3DDEVCAPS2_CAN_STRETCHRECT_FROM_TEXTURES;
    c->MaxNpatchTessellationLevel = 0;
    c->MasterAdapterOrdinal = 0;
    c->AdapterOrdinalInGroup = 0;
    c->NumberOfAdaptersInGroup = 1;
    c->DeclTypes = D3DDTCAPS_UBYTE4 | D3DDTCAPS_UBYTE4N | D3DDTCAPS_SHORT2N | D3DDTCAPS_SHORT4N | D3DDTCAPS_USHORT2N |
                   D3DDTCAPS_USHORT4N | D3DDTCAPS_UDEC3 | D3DDTCAPS_DEC3N | D3DDTCAPS_FLOAT16_2 | D3DDTCAPS_FLOAT16_4;
    c->NumSimultaneousRTs = 4;
    c->VS20Caps.Caps = D3DVS20CAPS_PREDICATION;
    c->VS20Caps.DynamicFlowControlDepth = 24;
    c->VS20Caps.NumTemps = 32;
    c->VS20Caps.StaticFlowControlDepth = 4;
    c->PS20Caps.Caps = D3DPS20CAPS_ARBITRARYSWIZZLE | D3DPS20CAPS_GRADIENTINSTRUCTIONS | D3DPS20CAPS_PREDICATION |
                       D3DPS20CAPS_NODEPENDENTREADLIMIT | D3DPS20CAPS_NOTEXINSTRUCTIONLIMIT;
    c->PS20Caps.DynamicFlowControlDepth = 24;
    c->PS20Caps.NumTemps = 32;
    c->PS20Caps.StaticFlowControlDepth = 4;
    c->PS20Caps.NumInstructionSlots = 512;
    c->MaxVShaderInstructionsExecuted = 65535;
    c->MaxPShaderInstructionsExecuted = 65535;
    c->MaxVertexShader30InstructionSlots = 32768;
    c->MaxPixelShader30InstructionSlots = 32768;
}

HRESULT Direct3D9::GetDeviceCaps(UINT a, D3DDEVTYPE t, D3DCAPS9* caps) {
    if (a != 0 || !caps) return D3DERR_INVALIDCALL;
    if (t != D3DDEVTYPE_HAL) return D3DERR_NOTAVAILABLE;
    FillCaps(caps, mtl_);
    return D3D_OK;
}

HRESULT Direct3D9::CreateDevice(UINT a, D3DDEVTYPE t, HWND focus, DWORD flags, D3DPRESENT_PARAMETERS* pp, IDirect3DDevice9** out) {
    if (!out || !pp || a != 0) return D3DERR_INVALIDCALL;
    *out = nullptr;
    if (t != D3DDEVTYPE_HAL || !mtl_) return D3DERR_NOTAVAILABLE;
    if (pp->MultiSampleType != D3DMULTISAMPLE_NONE) {
        DWORD q = 0;
        if (FAILED(CheckDeviceMultiSampleType(0, t, pp->BackBufferFormat, pp->Windowed, pp->MultiSampleType, &q)))
            return D3DERR_NOTAVAILABLE;
    }
    HWND wnd = pp->hDeviceWindow ? pp->hDeviceWindow : focus;
    auto* dev = new Device(this, mtl_, wnd, flags, *pp);
    if (!dev->ok()) {
        dev->Release();
        return D3DERR_NOTAVAILABLE;
    }
    *pp = dev->present_params();
    *out = dev;
    return D3D_OK;
}

}  // namespace d3d9mtl

// The export the bridge calls (same name as d3d9.dll / DXVK's).
extern "C" IDirect3D9* Direct3DCreate9(UINT sdk) {
    (void)sdk;
    auto* d = new d3d9mtl::Direct3D9();
    if (!d->mtl()) {
        d->Release();
        return nullptr;
    }
    return d;
}

// Host settings / logging hooks (optional)
extern "C" void D3D9Metal_SetLogSink(void (*sink)(const char*)) { d3d9mtl::g_log_sink = sink; }
extern "C" void D3D9Metal_SetFloatEmulation(int on) { d3d9mtl::g_float_emulation = on != 0; }
