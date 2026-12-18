// D3D9 on Metal: internal declarations.
//
// The engine's D3D9 calls reach these objects through the bridge in src/native/d3d9.cpp exactly as they reached
// DXVK: COM vtables, Direct3DCreate9. Everything is host C++ (metal-cpp), so the same code builds for macOS and iOS.
//
// Submission model: one MTL::CommandBuffer per frame for draws (cmd_), plus one for texture uploads (upload_cmd_)
// committed just before it, so a texture filled during the frame is ready before the frame's draws use it. A texture
// already used by the current frame gets its upload inline instead (the render pass ends for it). Every resource
// remembers the serial of the last command buffer that used it; a CPU lock waits for (or renames around) the GPU
// only when that serial is still in flight.
#pragma once

#include <Foundation/Foundation.hpp>
#include <Metal/Metal.hpp>
#include <QuartzCore/QuartzCore.hpp>

// Objective-C's BOOL (from metal-cpp) is not Windows' int BOOL: the Windows headers get theirs under another name.
// The D3D9 interfaces only use WINBOOL, which stays the same 32-bit int the bridge sees.
#define BOOL D3D9MTL_WINDOWS_BOOL
#include <d3d9.h>
#undef BOOL

#include <array>
#include <atomic>
#include <bitset>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "d3d9_shader.h"

namespace d3d9mtl {

void Log(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
// once per call site
#define D3D9MTL_LOG_ONCE(...) do { static bool once_ = false; if (!once_) { once_ = true; ::d3d9mtl::Log(__VA_ARGS__); } } while (0)

class Device;

// Every resource keeps its device alive, like in D3D9: a game that releases the device before its textures
// (Mafia II on quit) must not leave them with a freed device. Device::Release defers the delete until the last
// resource is gone.
struct DeviceLink {
    explicit DeviceLink(Device* d);
    ~DeviceLink();
    DeviceLink(const DeviceLink&) = delete;
    DeviceLink& operator=(const DeviceLink&) = delete;
    Device* dev;
};
class Surface;
class BaseTexture;

// ---- formats ----
struct FormatInfo {
    D3DFORMAT d3d = D3DFMT_UNKNOWN;
    MTL::PixelFormat mtl = MTL::PixelFormatInvalid;
    MTL::PixelFormat srgb = MTL::PixelFormatInvalid;   // view format for D3DSAMP_SRGBTEXTURE / D3DRS_SRGBWRITEENABLE
    uint32_t block = 1;          // texel block width/height (4 for DXT)
    uint32_t bytes = 0;          // bytes per texel (or per block)
    uint32_t mtl_bytes = 0;      // bytes per texel in the Metal texture (differs when converted)
    bool depth = false, stencil = false;
    bool convert = false;        // D3D data is converted on upload (24-bit RGB, 4444, ...)
    bool swizzle = false;        // sampled through a swizzled view (L8, A8L8, X8R8G8B8 alpha = 1)
    MTL::TextureSwizzleChannels swz = {MTL::TextureSwizzleRed, MTL::TextureSwizzleGreen, MTL::TextureSwizzleBlue, MTL::TextureSwizzleAlpha};
    bool renderable = false;
    bool sampled_as_depth = false;   // INTZ / DF24 / DF16: depth read as a value, not compared
    bool null_rt = false;            // FOURCC NULL render target: no color attachment
    bool x_alpha = false;            // no alpha channel (X8R8G8B8...): blending reads destination alpha as 1
};
const FormatInfo* GetFormat(D3DFORMAT f);
bool IsBC(D3DFORMAT f);
// Pitch and size of a level in D3D layout
uint32_t RowPitch(const FormatInfo& fi, uint32_t width);
uint32_t RowCount(const FormatInfo& fi, uint32_t height);
// Convert one level from D3D layout to the Metal texture's layout (FormatInfo::convert)
void ConvertRows(const FormatInfo& fi, const uint8_t* src, uint32_t src_pitch, uint8_t* dst, uint32_t dst_pitch,
                 uint32_t width, uint32_t rows);

// ---- COM base ----
template <typename Base>
class ComObject : public Base {
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override {
        if (!out) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(Base)) {
            *out = static_cast<Base*>(this);
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG r = --refs_;
        if (r == 0) delete this;
        return r;
    }
    virtual ~ComObject() = default;

protected:
    std::atomic<ULONG> refs_{1};
};

// SetPrivateData / GetPrivateData / FreePrivateData
class PrivateData {
public:
    HRESULT Set(REFGUID g, const void* data, DWORD size, DWORD flags);
    HRESULT Get(REFGUID g, void* data, DWORD* size);
    HRESULT Free(REFGUID g);

private:
    struct Entry { GUID g; std::vector<uint8_t> bytes; IUnknown* unk = nullptr; };
    std::vector<Entry> entries_;
    std::mutex m_;
};

// ---- upload ring: per-frame CPU-visible memory (constants, UP draws, staging) ----
struct Allocation {
    MTL::Buffer* buffer = nullptr;
    size_t offset = 0;
    uint8_t* cpu = nullptr;
};
class Ring {
public:
    explicit Ring(MTL::Device* dev, size_t chunk) : dev_(dev), chunk_(chunk) {}
    ~Ring();
    Allocation Alloc(size_t size, size_t align);
    // chunks used since the last call become reusable once `serial` completed
    void Retire(uint64_t serial);
    void Recycle(uint64_t completed);

private:
    struct Chunk { MTL::Buffer* buf; size_t size; uint64_t retire = 0; };
    MTL::Device* dev_;
    size_t chunk_;
    Chunk cur_{nullptr, 0, 0};
    size_t used_ = 0;
    std::vector<Chunk> in_flight_, used_chunks_, free_;
};

// ---- resources ----
struct GpuUse {
    uint64_t serial = 0;  // last command buffer serial that read/wrote it
};

class Resource9Base {
public:
    PrivateData priv_;
    DWORD priority_ = 0;
};

class VertexBuffer;
class IndexBuffer;

template <typename Iface, typename Desc>
class BufferBase : public ComObject<Iface>, public Resource9Base {
public:
    BufferBase(Device* dev, UINT size, DWORD usage, D3DPOOL pool);
    ~BufferBase() override;
    // IDirect3DResource9
    HRESULT STDMETHODCALLTYPE GetDevice(IDirect3DDevice9** out) override;
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID g, const void* d, DWORD s, DWORD f) override { return priv_.Set(g, d, s, f); }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID g, void* d, DWORD* s) override { return priv_.Get(g, d, s); }
    HRESULT STDMETHODCALLTYPE FreePrivateData(REFGUID g) override { return priv_.Free(g); }
    DWORD STDMETHODCALLTYPE SetPriority(DWORD p) override { DWORD o = priority_; priority_ = p; return o; }
    DWORD STDMETHODCALLTYPE GetPriority() override { return priority_; }
    void STDMETHODCALLTYPE PreLoad() override {}
    HRESULT STDMETHODCALLTYPE Lock(UINT offset, UINT size, void** data, DWORD flags) override;
    HRESULT STDMETHODCALLTYPE Unlock() override { return D3D_OK; }

    MTL::Buffer* buffer() const { return buf_; }
    uint8_t* contents() const { return static_cast<uint8_t*>(buf_->contents()); }
    UINT size() const { return size_; }
    GpuUse use;

protected:
    Device* dev_;
    DeviceLink link_{dev_};
    UINT size_;
    DWORD usage_;
    D3DPOOL pool_;
    MTL::Buffer* buf_ = nullptr;
};

class VertexBuffer final : public BufferBase<IDirect3DVertexBuffer9, D3DVERTEXBUFFER_DESC> {
public:
    VertexBuffer(Device* dev, UINT size, DWORD usage, DWORD fvf, D3DPOOL pool)
        : BufferBase(dev, size, usage, pool), fvf_(fvf) {}
    D3DRESOURCETYPE STDMETHODCALLTYPE GetType() override { return D3DRTYPE_VERTEXBUFFER; }
    HRESULT STDMETHODCALLTYPE GetDesc(D3DVERTEXBUFFER_DESC* d) override;

private:
    DWORD fvf_;
};

class IndexBuffer final : public BufferBase<IDirect3DIndexBuffer9, D3DINDEXBUFFER_DESC> {
public:
    IndexBuffer(Device* dev, UINT size, DWORD usage, D3DFORMAT fmt, D3DPOOL pool)
        : BufferBase(dev, size, usage, pool), format_(fmt) {}
    D3DRESOURCETYPE STDMETHODCALLTYPE GetType() override { return D3DRTYPE_INDEXBUFFER; }
    HRESULT STDMETHODCALLTYPE GetDesc(D3DINDEXBUFFER_DESC* d) override;
    D3DFORMAT format() const { return format_; }
    uint32_t index_size() const { return format_ == D3DFMT_INDEX32 ? 4 : 2; }

private:
    D3DFORMAT format_;
};

// Storage shared by textures and standalone surfaces: one Metal texture (or none: system memory / NULL format) plus
// per-subresource CPU memory while locked, and the system memory copy for D3DPOOL_SYSTEMMEM.
class TexStorage {
public:
    TexStorage(Device* dev, D3DRESOURCETYPE type, UINT w, UINT h, UINT d, UINT levels, DWORD usage, D3DFORMAT fmt,
               D3DPOOL pool, D3DMULTISAMPLE_TYPE ms, bool lockable);
    ~TexStorage();
    bool ok() const { return ok_; }

    Device* dev;
    D3DRESOURCETYPE type;
    UINT width, height, depth, levels;
    DWORD usage;
    D3DFORMAT format;
    D3DPOOL pool;
    D3DMULTISAMPLE_TYPE ms;
    UINT faces;               // 6 for cube textures
    const FormatInfo* fi;
    MTL::Texture* tex = nullptr;       // the texture (render target: the attachment)
    MTL::Texture* sample_view = nullptr;  // swizzled view for sampling (or tex)
    MTL::Texture* srgb_view = nullptr;    // created on demand
    GpuUse use;
    bool sysmem() const { return tex == nullptr && !fi->null_rt; }
    UINT LevelWidth(UINT l) const { return std::max(1u, width >> l); }
    UINT LevelHeight(UINT l) const { return std::max(1u, height >> l); }
    UINT LevelDepth(UINT l) const { return std::max(1u, depth >> l); }
    uint32_t Pitch(UINT l) const { return RowPitch(*fi, LevelWidth(l)); }
    uint32_t SlicePitch(UINT l) const { return Pitch(l) * RowCount(*fi, LevelHeight(l)); }
    size_t SubSize(UINT l) const { return size_t(SlicePitch(l)) * LevelDepth(l); }
    UINT Sub(UINT face, UINT level) const { return face * levels + level; }

    // CPU access
    HRESULT Lock(UINT face, UINT level, const RECT* rect, const D3DBOX* box, D3DLOCKED_BOX* out, DWORD flags);
    HRESULT Unlock(UINT face, UINT level);
    // system memory bytes of a subresource (sysmem pool), or nullptr
    uint8_t* SysmemData(UINT face, UINT level);
    // upload a full subresource from D3D-layout memory
    void Upload(UINT face, UINT level, const uint8_t* data, uint32_t pitch, const RECT* region = nullptr);
    MTL::Texture* ViewFor(bool srgb);
    void GenerateMips();
    bool dirty_mips = false;
    D3DTEXTUREFILTERTYPE autogen_filter = D3DTEXF_LINEAR;
    uint32_t generation = 0;  // bumped when tex is replaced (cached views elsewhere become stale)

private:
    bool ok_ = false;
    struct Locked {
        bool active = false;
        Allocation staging;
        std::vector<uint8_t> heap;  // when the staging cannot be used directly (conversion)
        uint8_t* ptr = nullptr;
        uint32_t pitch = 0, slice = 0;
        D3DBOX box{};
        DWORD flags = 0;
        bool whole = true;
    };
    std::vector<Locked> locks_;
    std::vector<std::vector<uint8_t>> sys_;  // D3DPOOL_SYSTEMMEM / scratch: the data itself
    std::vector<bool> written_;              // subresource ever filled (Lock without DISCARD then needs a readback)
    void Readback(UINT face, UINT level, uint8_t* dst, uint32_t pitch);
};

class Surface final : public ComObject<IDirect3DSurface9>, public Resource9Base {
public:
    // Standalone surface (render target, depth stencil, offscreen plain): owns its storage.
    Surface(Device* dev, std::shared_ptr<TexStorage> st);
    // Level/face of a texture: lifetime and refcount are the container's.
    Surface(Device* dev, IUnknown* container, TexStorage* st, UINT face, UINT level);
    ~Surface() override;
    ULONG STDMETHODCALLTYPE AddRef() override;
    ULONG STDMETHODCALLTYPE Release() override;
    HRESULT STDMETHODCALLTYPE GetDevice(IDirect3DDevice9** out) override;
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID g, const void* d, DWORD s, DWORD f) override { return priv_.Set(g, d, s, f); }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID g, void* d, DWORD* s) override { return priv_.Get(g, d, s); }
    HRESULT STDMETHODCALLTYPE FreePrivateData(REFGUID g) override { return priv_.Free(g); }
    DWORD STDMETHODCALLTYPE SetPriority(DWORD p) override { DWORD o = priority_; priority_ = p; return o; }
    DWORD STDMETHODCALLTYPE GetPriority() override { return priority_; }
    void STDMETHODCALLTYPE PreLoad() override {}
    D3DRESOURCETYPE STDMETHODCALLTYPE GetType() override { return D3DRTYPE_SURFACE; }
    HRESULT STDMETHODCALLTYPE GetContainer(REFIID riid, void** out) override;
    HRESULT STDMETHODCALLTYPE GetDesc(D3DSURFACE_DESC* d) override;
    HRESULT STDMETHODCALLTYPE LockRect(D3DLOCKED_RECT* r, const RECT* rect, DWORD flags) override;
    HRESULT STDMETHODCALLTYPE UnlockRect() override;
    HRESULT STDMETHODCALLTYPE GetDC(HDC*) override { return D3DERR_INVALIDCALL; }
    HRESULT STDMETHODCALLTYPE ReleaseDC(HDC) override { return D3DERR_INVALIDCALL; }

    TexStorage* storage() const { return st_; }
    UINT face() const { return face_; }
    UINT level() const { return level_; }
    UINT width() const { return st_->LevelWidth(level_); }
    UINT height() const { return st_->LevelHeight(level_); }
    // a single-level 2D view of this surface usable as an attachment
    MTL::Texture* AttachmentTexture(bool srgb);

private:
    Device* dev_;
    DeviceLink link_{dev_};
    IUnknown* container_ = nullptr;
    std::shared_ptr<TexStorage> own_;
    TexStorage* st_;
    UINT face_ = 0, level_ = 0;
    MTL::Texture* att_view_ = nullptr;
    MTL::Texture* att_view_srgb_ = nullptr;
    uint32_t att_gen_ = 0;
};

class Volume final : public ComObject<IDirect3DVolume9> {
public:
    Volume(Device* dev, IUnknown* container, TexStorage* st, UINT level) : dev_(dev), container_(container), st_(st), level_(level) {}
    ULONG STDMETHODCALLTYPE AddRef() override { return container_->AddRef(); }
    ULONG STDMETHODCALLTYPE Release() override { return container_->Release(); }
    HRESULT STDMETHODCALLTYPE GetDevice(IDirect3DDevice9** out) override;
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID g, const void* d, DWORD s, DWORD f) override { return priv_.Set(g, d, s, f); }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID g, void* d, DWORD* s) override { return priv_.Get(g, d, s); }
    HRESULT STDMETHODCALLTYPE FreePrivateData(REFGUID g) override { return priv_.Free(g); }
    HRESULT STDMETHODCALLTYPE GetContainer(REFIID riid, void** out) override;
    HRESULT STDMETHODCALLTYPE GetDesc(D3DVOLUME_DESC* d) override;
    HRESULT STDMETHODCALLTYPE LockBox(D3DLOCKED_BOX* b, const D3DBOX* box, DWORD flags) override { return st_->Lock(0, level_, nullptr, box, b, flags); }
    HRESULT STDMETHODCALLTYPE UnlockBox() override { return st_->Unlock(0, level_); }

private:
    Device* dev_;
    DeviceLink link_{dev_};
    IUnknown* container_;
    TexStorage* st_;
    UINT level_;
    PrivateData priv_;
};

// Common texture state (D3D9 base texture)
class BaseTexture {
public:
    virtual ~BaseTexture() = default;
    std::shared_ptr<TexStorage> st;
    DWORD lod_ = 0;
};

template <typename Iface>
class TextureImpl : public ComObject<Iface>, public BaseTexture, public Resource9Base {
public:
    TextureImpl(Device* dev, std::shared_ptr<TexStorage> s);
    ~TextureImpl() override;
    HRESULT STDMETHODCALLTYPE GetDevice(IDirect3DDevice9** out) override;
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID g, const void* d, DWORD s, DWORD f) override { return priv_.Set(g, d, s, f); }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID g, void* d, DWORD* s) override { return priv_.Get(g, d, s); }
    HRESULT STDMETHODCALLTYPE FreePrivateData(REFGUID g) override { return priv_.Free(g); }
    DWORD STDMETHODCALLTYPE SetPriority(DWORD p) override { DWORD o = priority_; priority_ = p; return o; }
    DWORD STDMETHODCALLTYPE GetPriority() override { return priority_; }
    void STDMETHODCALLTYPE PreLoad() override {}
    D3DRESOURCETYPE STDMETHODCALLTYPE GetType() override;
    DWORD STDMETHODCALLTYPE SetLOD(DWORD lod) override { DWORD o = lod_; lod_ = lod; return o; }
    DWORD STDMETHODCALLTYPE GetLOD() override { return lod_; }
    DWORD STDMETHODCALLTYPE GetLevelCount() override { return st->levels; }
    HRESULT STDMETHODCALLTYPE SetAutoGenFilterType(D3DTEXTUREFILTERTYPE f) override { st->autogen_filter = f; return D3D_OK; }
    D3DTEXTUREFILTERTYPE STDMETHODCALLTYPE GetAutoGenFilterType() override { return st->autogen_filter; }
    void STDMETHODCALLTYPE GenerateMipSubLevels() override { st->GenerateMips(); }

protected:
    Device* dev_;
    DeviceLink link_{dev_};
    std::vector<Surface*> surfaces_;
    std::vector<Volume*> volumes_;
    Surface* SurfaceAt(UINT face, UINT level);
};

class Texture final : public TextureImpl<IDirect3DTexture9> {
public:
    using TextureImpl::TextureImpl;
    HRESULT STDMETHODCALLTYPE GetLevelDesc(UINT level, D3DSURFACE_DESC* d) override;
    HRESULT STDMETHODCALLTYPE GetSurfaceLevel(UINT level, IDirect3DSurface9** out) override;
    HRESULT STDMETHODCALLTYPE LockRect(UINT level, D3DLOCKED_RECT* r, const RECT* rect, DWORD flags) override;
    HRESULT STDMETHODCALLTYPE UnlockRect(UINT level) override;
    HRESULT STDMETHODCALLTYPE AddDirtyRect(const RECT*) override { return D3D_OK; }
};

class CubeTexture final : public TextureImpl<IDirect3DCubeTexture9> {
public:
    using TextureImpl::TextureImpl;
    HRESULT STDMETHODCALLTYPE GetLevelDesc(UINT level, D3DSURFACE_DESC* d) override;
    HRESULT STDMETHODCALLTYPE GetCubeMapSurface(D3DCUBEMAP_FACES face, UINT level, IDirect3DSurface9** out) override;
    HRESULT STDMETHODCALLTYPE LockRect(D3DCUBEMAP_FACES face, UINT level, D3DLOCKED_RECT* r, const RECT* rect, DWORD flags) override;
    HRESULT STDMETHODCALLTYPE UnlockRect(D3DCUBEMAP_FACES face, UINT level) override;
    HRESULT STDMETHODCALLTYPE AddDirtyRect(D3DCUBEMAP_FACES, const RECT*) override { return D3D_OK; }
};

class VolumeTexture final : public TextureImpl<IDirect3DVolumeTexture9> {
public:
    using TextureImpl::TextureImpl;
    HRESULT STDMETHODCALLTYPE GetLevelDesc(UINT level, D3DVOLUME_DESC* d) override;
    HRESULT STDMETHODCALLTYPE GetVolumeLevel(UINT level, IDirect3DVolume9** out) override;
    HRESULT STDMETHODCALLTYPE LockBox(UINT level, D3DLOCKED_BOX* b, const D3DBOX* box, DWORD flags) override;
    HRESULT STDMETHODCALLTYPE UnlockBox(UINT level) override;
    HRESULT STDMETHODCALLTYPE AddDirtyBox(const D3DBOX*) override { return D3D_OK; }
};

// the BaseTexture behind an IDirect3DBaseTexture9 the engine passes to SetTexture
BaseTexture* AsBase(IDirect3DBaseTexture9* t);

// ---- shaders and declarations ----
class VertexDecl final : public ComObject<IDirect3DVertexDeclaration9> {
public:
    VertexDecl(Device* dev, const D3DVERTEXELEMENT9* elems);
    HRESULT STDMETHODCALLTYPE GetDevice(IDirect3DDevice9** out) override;
    HRESULT STDMETHODCALLTYPE GetDeclaration(D3DVERTEXELEMENT9* out, UINT* n) override;
    std::vector<D3DVERTEXELEMENT9> elems;  // without the end marker
    uint64_t hash = 0;
    bool has_positiont = false, has_color[2] = {}, has_normal = false, has_psize = false;
    uint8_t texcoords = 0;  // mask of TEXCOORD indices
    DWORD fvf = 0;          // non-zero when synthesized from an FVF
    static DWORD ElementsFromFvf(DWORD fvf, std::vector<D3DVERTEXELEMENT9>& out);

private:
    Device* dev_;
    DeviceLink link_{dev_};
};

// A Metal compile running on the system's compiler service (Device::CompileAsync); the completion handler fills it.
struct PendingCompile {
    std::mutex m;
    std::condition_variable cv;
    bool done = false;
    MTL::Function* fn = nullptr;
};

// A pipeline state Metal is building on its compiler service (Device::Pipeline).
struct PendingPipeline {
    std::mutex m;
    std::condition_variable cv;
    bool done = false;
    MTL::RenderPipelineState* pso = nullptr;
};

struct ShaderVariant {
    MTL::Function* fn = nullptr;
    std::shared_ptr<PendingCompile> pending;  // set while the compile runs; the draw is skipped until it is done
    uint64_t id = 0;                  // unique, for pipeline keys (function addresses get reused)
    std::vector<Semantic> ps_inputs;  // pixel shaders
    bool failed = false;
    std::string msl;                  // kept for frame captures
};

template <typename Iface>
class ShaderImpl final : public ComObject<Iface> {
public:
    ShaderImpl(Device* dev, ShaderInfo i) : info(std::move(i)), dev_(dev) {}
    ~ShaderImpl() override;
    HRESULT STDMETHODCALLTYPE GetDevice(IDirect3DDevice9** out) override;
    HRESULT STDMETHODCALLTYPE GetFunction(void* data, UINT* size) override {
        if (!size) return D3DERR_INVALIDCALL;
        UINT bytes = UINT(info.tokens.size() * 4);
        if (data) { if (*size < bytes) return D3DERR_INVALIDCALL; memcpy(data, info.tokens.data(), bytes); }
        *size = bytes;
        return D3D_OK;
    }
    ShaderInfo info;
    uint32_t id = 0;
    std::unordered_map<uint64_t, ShaderVariant> variants;
    std::vector<float> def_patch;  // flattened def_f for the upload

private:
    Device* dev_;
    DeviceLink link_{dev_};
};
using VertexShader = ShaderImpl<IDirect3DVertexShader9>;
using PixelShader = ShaderImpl<IDirect3DPixelShader9>;

// ---- queries ----
class Query final : public ComObject<IDirect3DQuery9> {
public:
    Query(Device* dev, D3DQUERYTYPE t) : dev_(dev), type_(t) {}
    HRESULT STDMETHODCALLTYPE GetDevice(IDirect3DDevice9** out) override;
    D3DQUERYTYPE STDMETHODCALLTYPE GetType() override { return type_; }
    DWORD STDMETHODCALLTYPE GetDataSize() override;
    HRESULT STDMETHODCALLTYPE Issue(DWORD flags) override;
    HRESULT STDMETHODCALLTYPE GetData(void* data, DWORD size, DWORD flags) override;

    // occlusion: visibility slots written by the passes between Begin and End
    std::vector<std::pair<MTL::Buffer*, size_t>> slots;
    uint64_t serial = 0;       // command buffer that must complete
    bool building = false;     // between Issue(BEGIN) and Issue(END)
    bool issued = false;
    bool have_result = false;  // occlusion: read once when complete, the same answer until the next Issue
    uint64_t result = 0;
    uint8_t history = 0;       // diagnostics: the last results, 1 = some samples passed (newest in bit 0)

private:
    Device* dev_;
    DeviceLink link_{dev_};
    D3DQUERYTYPE type_;
};

// ---- state ----
constexpr int kSamplers = 20;  // 0-15 pixel, 16-19 vertex (D3DVERTEXTEXTURESAMPLER0..3)
inline int SamplerIndex(DWORD s) { return s >= D3DVERTEXTEXTURESAMPLER0 ? int(16 + (s - D3DVERTEXTEXTURESAMPLER0)) : int(s); }

struct StreamState {
    VertexBuffer* vb = nullptr;
    UINT offset = 0, stride = 0;
    UINT freq = 1;
};

struct State {
    DWORD rs[256] = {};
    DWORD ss[kSamplers][14] = {};
    DWORD tss[8][33] = {};
    IDirect3DBaseTexture9* tex[kSamplers] = {};
    VertexShader* vs = nullptr;
    PixelShader* ps = nullptr;
    VertexDecl* decl = nullptr;
    DWORD fvf = 0;
    StreamState streams[16];
    IndexBuffer* ib = nullptr;
    float vsc[256][4] = {};
    int vsi[16][4] = {};
    WINBOOL vsb[16] = {};
    float psc[224][4] = {};
    int psi[16][4] = {};
    WINBOOL psb[16] = {};
    D3DVIEWPORT9 vp = {};
    RECT scissor = {};
    D3DMATRIX world = {}, view = {}, proj = {}, texm[8] = {};
    float clip[6][4] = {};
    D3DMATERIAL9 material = {};
    float npatch = 0;
};

// What a recorded state block holds
struct StateMask {
    std::bitset<256> rs;
    std::bitset<kSamplers * 14> ss;
    std::bitset<8 * 33> tss;
    std::bitset<kSamplers> tex;
    std::bitset<16> streams, freq;
    std::bitset<256> vsc;
    std::bitset<16> vsi, vsb;
    std::bitset<224> psc;
    std::bitset<16> psi, psb;
    std::bitset<6> clip;
    bool vs = false, ps = false, decl = false, fvf = false, ib = false, vp = false, scissor = false, material = false;
    bool world = false, view = false, proj = false;
    std::bitset<8> texm;
    void All();
};

class StateBlock final : public ComObject<IDirect3DStateBlock9> {
public:
    StateBlock(Device* dev) : dev_(dev) {}
    ~StateBlock() override;
    HRESULT STDMETHODCALLTYPE GetDevice(IDirect3DDevice9** out) override;
    HRESULT STDMETHODCALLTYPE Capture() override;
    HRESULT STDMETHODCALLTYPE Apply() override;
    State state;
    StateMask mask;
    void AddRefs();
    void ReleaseRefs();

private:
    Device* dev_;
    DeviceLink link_{dev_};
};

// ---- swap chain ----
class SwapChain final : public ComObject<IDirect3DSwapChain9> {
public:
    SwapChain(Device* dev) : dev_(dev) {}
    HRESULT STDMETHODCALLTYPE Present(const RECT* src, const RECT* dst, HWND wnd, const RGNDATA* dirty, DWORD flags) override;
    HRESULT STDMETHODCALLTYPE GetFrontBufferData(IDirect3DSurface9*) override { return D3DERR_INVALIDCALL; }
    HRESULT STDMETHODCALLTYPE GetBackBuffer(UINT i, D3DBACKBUFFER_TYPE t, IDirect3DSurface9** out) override;
    HRESULT STDMETHODCALLTYPE GetRasterStatus(D3DRASTER_STATUS* s) override;
    HRESULT STDMETHODCALLTYPE GetDisplayMode(D3DDISPLAYMODE* m) override;
    HRESULT STDMETHODCALLTYPE GetDevice(IDirect3DDevice9** out) override;
    HRESULT STDMETHODCALLTYPE GetPresentParameters(D3DPRESENT_PARAMETERS* pp) override;
    ULONG STDMETHODCALLTYPE AddRef() override;
    ULONG STDMETHODCALLTYPE Release() override;

private:
    Device* dev_;  // no DeviceLink: the device owns its swap chain
};

// ---- the adapter ----
class Direct3D9 final : public ComObject<IDirect3D9> {
public:
    Direct3D9();
    ~Direct3D9() override;
    HRESULT STDMETHODCALLTYPE RegisterSoftwareDevice(void*) override { return D3D_OK; }
    UINT STDMETHODCALLTYPE GetAdapterCount() override { return 1; }
    HRESULT STDMETHODCALLTYPE GetAdapterIdentifier(UINT a, DWORD f, D3DADAPTER_IDENTIFIER9* id) override;
    UINT STDMETHODCALLTYPE GetAdapterModeCount(UINT a, D3DFORMAT f) override;
    HRESULT STDMETHODCALLTYPE EnumAdapterModes(UINT a, D3DFORMAT f, UINT i, D3DDISPLAYMODE* m) override;
    HRESULT STDMETHODCALLTYPE GetAdapterDisplayMode(UINT a, D3DDISPLAYMODE* m) override;
    HRESULT STDMETHODCALLTYPE CheckDeviceType(UINT a, D3DDEVTYPE t, D3DFORMAT disp, D3DFORMAT bb, WINBOOL windowed) override;
    HRESULT STDMETHODCALLTYPE CheckDeviceFormat(UINT a, D3DDEVTYPE t, D3DFORMAT adapter, DWORD usage, D3DRESOURCETYPE rt, D3DFORMAT f) override;
    HRESULT STDMETHODCALLTYPE CheckDeviceMultiSampleType(UINT a, D3DDEVTYPE t, D3DFORMAT f, WINBOOL windowed, D3DMULTISAMPLE_TYPE ms, DWORD* q) override;
    HRESULT STDMETHODCALLTYPE CheckDepthStencilMatch(UINT a, D3DDEVTYPE t, D3DFORMAT adapter, D3DFORMAT rt, D3DFORMAT ds) override;
    HRESULT STDMETHODCALLTYPE CheckDeviceFormatConversion(UINT a, D3DDEVTYPE t, D3DFORMAT src, D3DFORMAT dst) override;
    HRESULT STDMETHODCALLTYPE GetDeviceCaps(UINT a, D3DDEVTYPE t, D3DCAPS9* caps) override;
    HMONITOR STDMETHODCALLTYPE GetAdapterMonitor(UINT) override { return reinterpret_cast<HMONITOR>(1); }
    HRESULT STDMETHODCALLTYPE CreateDevice(UINT a, D3DDEVTYPE t, HWND focus, DWORD flags, D3DPRESENT_PARAMETERS* pp, IDirect3DDevice9** out) override;

    MTL::Device* mtl() const { return mtl_; }
    static void FillCaps(D3DCAPS9* c, MTL::Device* dev);

private:
    MTL::Device* mtl_ = nullptr;
};

// ---- pipeline cache keys ----
struct PipelineKey {
    uint64_t vs = 0, ps = 0;      // variant function identities
    uint64_t layout = 0;          // vertex layout hash
    uint32_t color[4] = {};       // MTL::PixelFormat
    uint32_t depth = 0, stencil = 0;
    uint32_t samples = 1;
    uint32_t blend[4] = {};       // packed blend state per attachment
    uint32_t write[4] = {};       // color write masks
    bool operator==(const PipelineKey& o) const { return memcmp(this, &o, sizeof *this) == 0; }
};
struct KeyHash {
    template <typename T> size_t operator()(const T& k) const {
        // 8 bytes a step (a byte-wise FNV over the ~90-byte pipeline key was 4% of the frame on the phone)
        const uint8_t* p = reinterpret_cast<const uint8_t*>(&k);
        uint64_t h = 0x9e3779b97f4a7c15ull ^ sizeof(T);
        size_t i = 0;
        for (; i + 8 <= sizeof(T); i += 8) {
            uint64_t w;
            memcpy(&w, p + i, 8);
            h = (h ^ w) * 0xff51afd7ed558ccdull;
            h ^= h >> 32;
        }
        for (; i < sizeof(T); ++i) h = (h ^ p[i]) * 0x100000001b3ull;
        h ^= h >> 29;
        h *= 0xc4ceb9fe1a85ec53ull;
        h ^= h >> 32;
        return size_t(h);
    }
};

uint64_t Hash64(const void* data, size_t n, uint64_t seed = 1469598103934665603ull);

}  // namespace d3d9mtl
