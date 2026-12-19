// Buffers, textures, surfaces, declarations, shaders, queries, state blocks.
#include "d3d9_device.h"

#include <atomic>
#include <chrono>
#include <type_traits>

namespace d3d9mtl {

// ---------------------------------------------------------------------------------------------------------------
// buffers

template <typename I, typename D>
BufferBase<I, D>::BufferBase(Device* dev, UINT size, DWORD usage, D3DPOOL pool) : dev_(dev), size_(size), usage_(usage), pool_(pool) {
    buf_ = dev_->NewBuffer(std::max<UINT>(size, 16));
}

template <typename I, typename D>
BufferBase<I, D>::~BufferBase() {
    dev_->OnResourceDestroyed(this);
    dev_->RetireBuffer(buf_, use.serial);
}

template <typename I, typename D>
HRESULT BufferBase<I, D>::GetDevice(IDirect3DDevice9** out) {
    if (!out) return D3DERR_INVALIDCALL;
    dev_->AddRef();
    *out = dev_;
    return D3D_OK;
}

template <typename I, typename D>
HRESULT BufferBase<I, D>::Lock(UINT offset, UINT size, void** data, DWORD flags) {
    if (!data) return D3DERR_INVALIDCALL;
    std::lock_guard<std::recursive_mutex> l(dev_->mutex());
    if (offset > size_) offset = size_;
    // In use by a command buffer that has not completed: give the CPU a fresh buffer instead of waiting, unless the
    // caller promised not to touch what the GPU reads (NOOVERWRITE) or only reads (READONLY).
    if (dev_->InFlight(use) && !(flags & (D3DLOCK_NOOVERWRITE | D3DLOCK_READONLY))) {
        MTL::Buffer* nb = dev_->NewBuffer(std::max<UINT>(size_, 16));
        if (!(flags & D3DLOCK_DISCARD)) memcpy(nb->contents(), buf_->contents(), size_);
        dev_->RetireBuffer(buf_, use.serial);
        buf_ = nb;
        use.serial = 0;
    }
    *data = contents() + offset;
    return D3D_OK;
}

HRESULT VertexBuffer::GetDesc(D3DVERTEXBUFFER_DESC* d) {
    if (!d) return D3DERR_INVALIDCALL;
    d->Format = D3DFMT_VERTEXDATA;
    d->Type = D3DRTYPE_VERTEXBUFFER;
    d->Usage = usage_;
    d->Pool = pool_;
    d->Size = size_;
    d->FVF = fvf_;
    return D3D_OK;
}

HRESULT IndexBuffer::GetDesc(D3DINDEXBUFFER_DESC* d) {
    if (!d) return D3DERR_INVALIDCALL;
    d->Format = format_;
    d->Type = D3DRTYPE_INDEXBUFFER;
    d->Usage = usage_;
    d->Pool = pool_;
    d->Size = size_;
    return D3D_OK;
}

template class BufferBase<IDirect3DVertexBuffer9, D3DVERTEXBUFFER_DESC>;
template class BufferBase<IDirect3DIndexBuffer9, D3DINDEXBUFFER_DESC>;

// ---------------------------------------------------------------------------------------------------------------
// texture storage

static UINT FullChain(UINT w, UINT h, UINT d) {
    UINT n = 1;
    UINT m = std::max(w, std::max(h, d));
    while (m > 1) { m >>= 1; ++n; }
    return n;
}

TexStorage::TexStorage(Device* dev_, D3DRESOURCETYPE type_, UINT w, UINT h, UINT d, UINT levels_, DWORD usage_, D3DFORMAT fmt,
                       D3DPOOL pool_, D3DMULTISAMPLE_TYPE ms_, bool lockable)
    : dev(dev_), type(type_), width(std::max(1u, w)), height(std::max(1u, h)), depth(std::max(1u, d)), levels(levels_),
      usage(usage_), format(fmt), pool(pool_), ms(ms_), faces(type_ == D3DRTYPE_CUBETEXTURE ? 6 : 1) {
    (void)lockable;
    fi = GetFormat(fmt);
    if (!fi) { Log("unsupported format %08x", unsigned(fmt)); return; }
    const UINT full = FullChain(width, height, depth);
    if (levels == 0 || levels > full) levels = full;
    UINT mtl_levels = levels;
    if (usage & D3DUSAGE_AUTOGENMIPMAP) { mtl_levels = full; levels = 1; }
    if (usage & (D3DUSAGE_RENDERTARGET | D3DUSAGE_DEPTHSTENCIL)) {
        if (type == D3DRTYPE_SURFACE) mtl_levels = levels = 1;
    }
    locks_.resize(faces * levels);
    written_.assign(faces * levels, false);
    if (fi->null_rt) { ok_ = true; return; }
    if (pool == D3DPOOL_SYSTEMMEM || pool == D3DPOOL_SCRATCH) {
        sys_.resize(faces * levels);
        for (UINT f = 0; f < faces; ++f)
            for (UINT l = 0; l < levels; ++l) sys_[Sub(f, l)].assign(SubSize(l), 0);
        ok_ = true;
        return;
    }
    MTL::TextureDescriptor* desc = MTL::TextureDescriptor::alloc()->init();
    const UINT samples = ms == D3DMULTISAMPLE_NONE ? 1 : ms == D3DMULTISAMPLE_NONMASKABLE ? 4 : UINT(ms);
    switch (type) {
        case D3DRTYPE_CUBETEXTURE: desc->setTextureType(MTL::TextureTypeCube); break;
        case D3DRTYPE_VOLUMETEXTURE: desc->setTextureType(MTL::TextureType3D); break;
        default: desc->setTextureType(samples > 1 ? MTL::TextureType2DMultisample : MTL::TextureType2D); break;
    }
    desc->setPixelFormat(fi->mtl);
    desc->setWidth(width);
    desc->setHeight(height);
    desc->setDepth(type == D3DRTYPE_VOLUMETEXTURE ? depth : 1);
    desc->setMipmapLevelCount(samples > 1 ? 1 : mtl_levels);
    desc->setSampleCount(samples);
    desc->setStorageMode(MTL::StorageModePrivate);
    MTL::TextureUsage tu = MTL::TextureUsageShaderRead;
    if ((usage & (D3DUSAGE_RENDERTARGET | D3DUSAGE_DEPTHSTENCIL)) || fi->depth) tu |= MTL::TextureUsageRenderTarget;
    if (fi->swizzle) tu |= MTL::TextureUsagePixelFormatView;
    if ((usage & D3DUSAGE_AUTOGENMIPMAP) && fi->renderable) tu |= MTL::TextureUsageRenderTarget;
    desc->setUsage(tu);
    tex = dev->mtl()->newTexture(desc);
    desc->release();
    if (!tex) {
        Log("newTexture failed: %ux%ux%u levels %u format %08x", width, height, depth, mtl_levels, unsigned(fmt));
        return;
    }
    if (fi->swizzle && !fi->depth) {
        sample_view = tex->newTextureView(fi->mtl, tex->textureType(), NS::Range(0, tex->mipmapLevelCount()),
                                          NS::Range(0, tex->arrayLength() * (type == D3DRTYPE_CUBETEXTURE ? 6 : 1)), fi->swz);
    }
    if (!sample_view) sample_view = tex->retain();
    ok_ = true;
}

TexStorage::~TexStorage() {
    dev->OnResourceDestroyed(this);
    // the GPU may still read the textures: Metal keeps them alive while command buffers reference them
    if (srgb_view) srgb_view->release();
    if (sample_view) sample_view->release();
    if (tex) tex->release();
}

uint8_t* TexStorage::SysmemData(UINT face, UINT level) {
    if (sys_.empty()) return nullptr;
    return sys_[Sub(face, level)].data();
}

MTL::Texture* TexStorage::ViewFor(bool srgb) {
    if (!tex) return nullptr;
    if (!srgb || fi->srgb == MTL::PixelFormatInvalid) return sample_view;
    if (srgb_view) return srgb_view;
    if (!(tex->usage() & MTL::TextureUsagePixelFormatView)) {
        // First sRGB use: move the contents to a texture that allows format views (kept off by default because the
        // flag can cost bandwidth on Apple GPUs).
        MTL::TextureDescriptor* desc = MTL::TextureDescriptor::alloc()->init();
        desc->setTextureType(tex->textureType());
        desc->setPixelFormat(tex->pixelFormat());
        desc->setWidth(tex->width());
        desc->setHeight(tex->height());
        desc->setDepth(tex->depth());
        desc->setMipmapLevelCount(tex->mipmapLevelCount());
        desc->setSampleCount(tex->sampleCount());
        desc->setStorageMode(MTL::StorageModePrivate);
        desc->setUsage(tex->usage() | MTL::TextureUsagePixelFormatView);
        MTL::Texture* nt = dev->mtl()->newTexture(desc);
        desc->release();
        if (!nt) return sample_view;
        MTL::BlitCommandEncoder* b = dev->CopyTextureEncoder(this);
        if (tex->sampleCount() == 1) b->copyFromTexture(tex, nt);
        if (sample_view) sample_view->release();
        tex->release();
        tex = nt;
        sample_view = fi->swizzle ? tex->newTextureView(fi->mtl, tex->textureType(), NS::Range(0, tex->mipmapLevelCount()),
                                                         NS::Range(0, faces), fi->swz)
                                  : tex->retain();
        ++generation;
    }
    srgb_view = fi->swizzle ? tex->newTextureView(fi->srgb, tex->textureType(), NS::Range(0, tex->mipmapLevelCount()), NS::Range(0, faces), fi->swz)
                            : tex->newTextureView(fi->srgb);
    return srgb_view ? srgb_view : sample_view;
}

void TexStorage::GenerateMips() {
    if (!tex || tex->mipmapLevelCount() < 2 || fi->block > 1 || fi->depth) return;
    dev->GenerateMips(this);
}

HRESULT TexStorage::Lock(UINT face, UINT level, const RECT* rect, const D3DBOX* box, D3DLOCKED_BOX* out, DWORD flags) {
    if (!out || face >= faces || level >= levels) return D3DERR_INVALIDCALL;
    std::lock_guard<std::recursive_mutex> l(dev->mutex());
    Locked& lk = locks_[Sub(face, level)];
    if (lk.active) return D3DERR_INVALIDCALL;
    if (fi->null_rt) return D3DERR_INVALIDCALL;
    D3DBOX b{0, 0, LevelWidth(level), LevelHeight(level), 0, LevelDepth(level)};
    if (rect) { b.Left = UINT(rect->left); b.Top = UINT(rect->top); b.Right = UINT(rect->right); b.Bottom = UINT(rect->bottom); }
    if (box) b = *box;
    if (fi->block > 1) {  // block aligned
        b.Left &= ~3u;
        b.Top &= ~3u;
        b.Right = std::min(LevelWidth(level), (b.Right + 3) & ~3u);
        b.Bottom = std::min(LevelHeight(level), (b.Bottom + 3) & ~3u);
    }
    lk.box = b;
    lk.flags = flags;
    lk.whole = b.Left == 0 && b.Top == 0 && b.Front == 0 && b.Right == LevelWidth(level) && b.Bottom == LevelHeight(level) &&
               b.Back == LevelDepth(level);
    lk.pitch = Pitch(level);
    lk.slice = SlicePitch(level);
    uint8_t* base;
    if (!sys_.empty()) {
        base = sys_[Sub(face, level)].data();
    } else {
        lk.heap.resize(SubSize(level));
        base = lk.heap.data();
        // D3D9 hands back the current contents unless DISCARD: a lock that rewrites only part of a texture (UI atlases,
        // glyph caches) must not upload zeros over the rest.
        // A lock over the whole level that is going to be written (not READONLY, not a render target the game reads
        // back) gets rewritten entirely: the streaming code locks hundreds of mip levels without DISCARD while a part
        // of the city loads, and reading each back from the GPU (a wait for the GPU every time) stalled the game
        // thread for 100-300 ms.
        const bool rewrite = lk.whole && !(flags & D3DLOCK_READONLY) && !(usage & D3DUSAGE_RENDERTARGET);
        const bool need_old = (flags & D3DLOCK_READONLY) || (usage & D3DUSAGE_RENDERTARGET) ||
                              (!(flags & D3DLOCK_DISCARD) && written_[Sub(face, level)] && !rewrite);
        if (rewrite && !(flags & D3DLOCK_DISCARD) && written_[Sub(face, level)]) g_frame.readbacks_skipped.fetch_add(1, std::memory_order_relaxed);
        if (need_old && written_[Sub(face, level)] && tex && !fi->convert) Readback(face, level, base, lk.pitch);
    }
    const size_t off = size_t(b.Front) * lk.slice + size_t(b.Top / fi->block) * lk.pitch + size_t(b.Left / fi->block) * fi->bytes;
    lk.ptr = base;
    lk.active = true;
    out->pBits = base + off;
    out->RowPitch = INT(lk.pitch);
    out->SlicePitch = INT(lk.slice);
    return D3D_OK;
}

HRESULT TexStorage::Unlock(UINT face, UINT level) {
    if (face >= faces || level >= levels) return D3DERR_INVALIDCALL;
    std::lock_guard<std::recursive_mutex> l(dev->mutex());
    Locked& lk = locks_[Sub(face, level)];
    if (!lk.active) return D3DERR_INVALIDCALL;
    lk.active = false;
    if (sys_.empty() && tex && !(lk.flags & D3DLOCK_READONLY)) {
        RECT r{LONG(lk.box.Left), LONG(lk.box.Top), LONG(lk.box.Right), LONG(lk.box.Bottom)};
        Upload(face, level, lk.ptr, lk.pitch, lk.whole ? nullptr : &r);
    }
    if (!sys_.empty()) written_[Sub(face, level)] = true;
    lk.heap.clear();
    lk.heap.shrink_to_fit();
    if ((usage & D3DUSAGE_AUTOGENMIPMAP) && level == 0) GenerateMips();
    return D3D_OK;
}

void TexStorage::Upload(UINT face, UINT level, const uint8_t* data, uint32_t pitch, const RECT* region) {
    if (!tex) {
        if (!sys_.empty()) {  // system memory destination: plain copy
            uint8_t* dst = sys_[Sub(face, level)].data();
            const uint32_t rows = RowCount(*fi, LevelHeight(level)) * LevelDepth(level);
            for (uint32_t y = 0; y < rows; ++y) memcpy(dst + size_t(y) * Pitch(level), data + size_t(y) * pitch, std::min(pitch, Pitch(level)));
        }
        return;
    }
    if (fi->depth) { D3D9MTL_LOG_ONCE("depth texture upload ignored (format %08x)", unsigned(format)); return; }
    UINT x0 = 0, y0 = 0, x1 = LevelWidth(level), y1 = LevelHeight(level);
    if (region) {
        x0 = UINT(std::max<LONG>(0, region->left));
        y0 = UINT(std::max<LONG>(0, region->top));
        x1 = std::min<UINT>(x1, UINT(region->right));
        y1 = std::min<UINT>(y1, UINT(region->bottom));
        if (x1 <= x0 || y1 <= y0) return;
    }
    const UINT d = LevelDepth(level);
    const UINT w = x1 - x0, h = y1 - y0;
    const uint32_t rows = RowCount(*fi, h);
    // destination layout in the staging buffer: Metal format, tight rows (4-byte aligned)
    const uint32_t dpitch = fi->block > 1 ? ((w + 3) / 4) * fi->bytes : ((w * fi->mtl_bytes + 3) & ~3u);
    const uint32_t dslice = dpitch * rows;
    Allocation a = dev->Upload(size_t(dslice) * d, 16);
    g_frame.upload_bytes.fetch_add(uint64_t(dslice) * d, std::memory_order_relaxed);
    for (UINT z = 0; z < d; ++z) {
        const uint8_t* src = data + size_t(z) * SlicePitch(level) + size_t(y0 / fi->block) * pitch + size_t(x0 / fi->block) * fi->bytes;
        uint8_t* dst = a.cpu + size_t(z) * dslice;
        if (fi->convert) {
            ConvertRows(*fi, src, pitch, dst, dpitch, w, rows);
        } else {
            const uint32_t row_bytes = fi->block > 1 ? ((w + 3) / 4) * fi->bytes : w * fi->bytes;
            for (uint32_t y = 0; y < rows; ++y) memcpy(dst + size_t(y) * dpitch, src + size_t(y) * pitch, row_bytes);
        }
    }
    written_[Sub(face, level)] = true;
    dev->CopyBufferToTexture(this, a.buffer, a.offset, dpitch, dslice, face, level, MTL::Origin(x0, y0, 0), MTL::Size(w, h, d));
}

std::atomic<uint32_t> g_readbacks{0};
std::atomic<uint64_t> g_readback_ns{0};
// occlusion results read, of them 0, and of those a lone 0 between two non-zero results of the same query (a blip)
std::atomic<uint32_t> g_occ_reads{0}, g_occ_zeros{0}, g_occ_blips{0};

void TexStorage::Readback(UINT face, UINT level, uint8_t* dst, uint32_t pitch) {
    if (!tex || tex->sampleCount() > 1 || fi->depth) return;
    const auto t0 = std::chrono::steady_clock::now();
    struct Count {
        std::chrono::steady_clock::time_point t0;
        ~Count() {
            g_readbacks.fetch_add(1, std::memory_order_relaxed);
            g_frame.readbacks.fetch_add(1, std::memory_order_relaxed);
            g_readback_ns.fetch_add(uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count()),
                                    std::memory_order_relaxed);
        }
    } count{t0};
    const uint32_t mp = fi->block > 1 ? Pitch(level) : ((LevelWidth(level) * fi->mtl_bytes + 3) & ~3u);
    const uint32_t ms = mp * RowCount(*fi, LevelHeight(level));
    MTL::Buffer* b = dev->NewBuffer(size_t(ms) * LevelDepth(level));
    dev->CopyTextureToBuffer(this, face, level, b, 0, mp, ms);
    const uint8_t* src = static_cast<const uint8_t*>(b->contents());
    const uint32_t rows = RowCount(*fi, LevelHeight(level)) * LevelDepth(level);
    for (uint32_t y = 0; y < rows; ++y) memcpy(dst + size_t(y) * pitch, src + size_t(y) * mp, std::min(mp, pitch));
    b->release();
}

// ---------------------------------------------------------------------------------------------------------------
// surfaces

Surface::Surface(Device* dev, std::shared_ptr<TexStorage> st) : dev_(dev), own_(std::move(st)) { st_ = own_.get(); }
Surface::Surface(Device* dev, IUnknown* container, TexStorage* st, UINT face, UINT level)
    : dev_(dev), container_(container), st_(st), face_(face), level_(level) {}
Surface::~Surface() {
    if (!container_) dev_->OnResourceDestroyed(this);
    if (att_view_) att_view_->release();
    if (att_view_srgb_) att_view_srgb_->release();
}

ULONG Surface::AddRef() { return container_ ? container_->AddRef() : ComObject::AddRef(); }
ULONG Surface::Release() { return container_ ? container_->Release() : ComObject::Release(); }

HRESULT Surface::GetDevice(IDirect3DDevice9** out) {
    if (!out) return D3DERR_INVALIDCALL;
    dev_->AddRef();
    *out = dev_;
    return D3D_OK;
}

HRESULT Surface::GetContainer(REFIID riid, void** out) {
    if (!out) return D3DERR_INVALIDCALL;
    if (container_) return container_->QueryInterface(riid, out);
    return dev_->QueryInterface(riid, out);
}

HRESULT Surface::GetDesc(D3DSURFACE_DESC* d) {
    if (!d) return D3DERR_INVALIDCALL;
    d->Format = st_->format;
    d->Type = D3DRTYPE_SURFACE;
    d->Usage = st_->usage & (D3DUSAGE_RENDERTARGET | D3DUSAGE_DEPTHSTENCIL | D3DUSAGE_DYNAMIC | D3DUSAGE_AUTOGENMIPMAP);
    d->Pool = st_->pool;
    d->MultiSampleType = st_->ms;
    d->MultiSampleQuality = 0;
    d->Width = width();
    d->Height = height();
    return D3D_OK;
}

HRESULT Surface::LockRect(D3DLOCKED_RECT* r, const RECT* rect, DWORD flags) {
    if (dev_->capturing())
        dev_->CaptureLog("LockRect %p fmt %d %ux%u level %u flags %lx%s", static_cast<void*>(this), int(st_->format), width(), height(),
                         level_, (unsigned long)flags, container_ ? " (texture)" : "");
    if (!r) return D3DERR_INVALIDCALL;
    D3DLOCKED_BOX b;
    HRESULT hr = st_->Lock(face_, level_, rect, nullptr, &b, flags);
    if (FAILED(hr)) return hr;
    r->pBits = b.pBits;
    r->Pitch = b.RowPitch;
    return D3D_OK;
}

HRESULT Surface::UnlockRect() { return st_->Unlock(face_, level_); }

MTL::Texture* Surface::AttachmentTexture(bool srgb) {
    if (!st_->tex) return nullptr;
    if (att_gen_ != st_->generation) {
        if (att_view_srgb_) att_view_srgb_->release();
        att_view_srgb_ = nullptr;
        att_gen_ = st_->generation;
    }
    if (srgb && st_->fi->srgb != MTL::PixelFormatInvalid) {
        MTL::Texture* v = st_->ViewFor(true);
        // ViewFor returns a swizzled view for swizzled formats; attachments must not be swizzled
        if (v && !st_->fi->swizzle) return v;
        if (!att_view_srgb_) att_view_srgb_ = st_->tex->newTextureView(st_->fi->srgb);
        return att_view_srgb_ ? att_view_srgb_ : st_->tex;
    }
    return st_->tex;
}

HRESULT Volume::GetDevice(IDirect3DDevice9** out) {
    if (!out) return D3DERR_INVALIDCALL;
    dev_->AddRef();
    *out = dev_;
    return D3D_OK;
}
HRESULT Volume::GetContainer(REFIID riid, void** out) { return out ? container_->QueryInterface(riid, out) : D3DERR_INVALIDCALL; }
HRESULT Volume::GetDesc(D3DVOLUME_DESC* d) {
    if (!d) return D3DERR_INVALIDCALL;
    d->Format = st_->format;
    d->Type = D3DRTYPE_VOLUME;
    d->Usage = st_->usage;
    d->Pool = st_->pool;
    d->Width = st_->LevelWidth(level_);
    d->Height = st_->LevelHeight(level_);
    d->Depth = st_->LevelDepth(level_);
    return D3D_OK;
}

// ---------------------------------------------------------------------------------------------------------------
// textures

template <typename I>
TextureImpl<I>::TextureImpl(Device* dev, std::shared_ptr<TexStorage> s) : dev_(dev) {
    st = std::move(s);
    if constexpr (std::is_same<I, IDirect3DVolumeTexture9>::value) {
        for (UINT l = 0; l < st->levels; ++l) volumes_.push_back(new Volume(dev, this, st.get(), l));
    } else {
        for (UINT f = 0; f < st->faces; ++f)
            for (UINT l = 0; l < st->levels; ++l) surfaces_.push_back(new Surface(dev, this, st.get(), f, l));
    }
}

template <typename I>
TextureImpl<I>::~TextureImpl() {
    dev_->OnResourceDestroyed(static_cast<BaseTexture*>(this));
    for (Surface* s : surfaces_) { dev_->OnResourceDestroyed(s); delete s; }
    for (Volume* v : volumes_) delete v;
}

template <typename I>
HRESULT TextureImpl<I>::GetDevice(IDirect3DDevice9** out) {
    if (!out) return D3DERR_INVALIDCALL;
    dev_->AddRef();
    *out = dev_;
    return D3D_OK;
}

template <typename I>
D3DRESOURCETYPE TextureImpl<I>::GetType() {
    if constexpr (std::is_same<I, IDirect3DCubeTexture9>::value) return D3DRTYPE_CUBETEXTURE;
    else if constexpr (std::is_same<I, IDirect3DVolumeTexture9>::value) return D3DRTYPE_VOLUMETEXTURE;
    else return D3DRTYPE_TEXTURE;
}

template <typename I>
Surface* TextureImpl<I>::SurfaceAt(UINT face, UINT level) {
    if (face >= st->faces || level >= st->levels) return nullptr;
    return surfaces_[face * st->levels + level];
}

template class TextureImpl<IDirect3DTexture9>;
template class TextureImpl<IDirect3DCubeTexture9>;
template class TextureImpl<IDirect3DVolumeTexture9>;

static void FillDesc(TexStorage* st, UINT level, D3DSURFACE_DESC* d) {
    d->Format = st->format;
    d->Type = D3DRTYPE_SURFACE;
    d->Usage = st->usage;
    d->Pool = st->pool;
    d->MultiSampleType = D3DMULTISAMPLE_NONE;
    d->MultiSampleQuality = 0;
    d->Width = st->LevelWidth(level);
    d->Height = st->LevelHeight(level);
}

HRESULT Texture::GetLevelDesc(UINT level, D3DSURFACE_DESC* d) {
    if (!d || level >= st->levels) return D3DERR_INVALIDCALL;
    FillDesc(st.get(), level, d);
    return D3D_OK;
}
HRESULT Texture::GetSurfaceLevel(UINT level, IDirect3DSurface9** out) {
    Surface* s = SurfaceAt(0, level);
    if (!out || !s) return D3DERR_INVALIDCALL;
    s->AddRef();
    *out = s;
    return D3D_OK;
}
HRESULT Texture::LockRect(UINT level, D3DLOCKED_RECT* r, const RECT* rect, DWORD flags) {
    Surface* s = SurfaceAt(0, level);
    return s ? s->LockRect(r, rect, flags) : D3DERR_INVALIDCALL;
}
HRESULT Texture::UnlockRect(UINT level) { return st->Unlock(0, level); }

HRESULT CubeTexture::GetLevelDesc(UINT level, D3DSURFACE_DESC* d) {
    if (!d || level >= st->levels) return D3DERR_INVALIDCALL;
    FillDesc(st.get(), level, d);
    return D3D_OK;
}
HRESULT CubeTexture::GetCubeMapSurface(D3DCUBEMAP_FACES face, UINT level, IDirect3DSurface9** out) {
    Surface* s = SurfaceAt(UINT(face), level);
    if (!out || !s) return D3DERR_INVALIDCALL;
    s->AddRef();
    *out = s;
    return D3D_OK;
}
HRESULT CubeTexture::LockRect(D3DCUBEMAP_FACES face, UINT level, D3DLOCKED_RECT* r, const RECT* rect, DWORD flags) {
    Surface* s = SurfaceAt(UINT(face), level);
    return s ? s->LockRect(r, rect, flags) : D3DERR_INVALIDCALL;
}
HRESULT CubeTexture::UnlockRect(D3DCUBEMAP_FACES face, UINT level) { return st->Unlock(UINT(face), level); }

HRESULT VolumeTexture::GetLevelDesc(UINT level, D3DVOLUME_DESC* d) {
    if (!d || level >= st->levels) return D3DERR_INVALIDCALL;
    return volumes_[level]->GetDesc(d);
}
HRESULT VolumeTexture::GetVolumeLevel(UINT level, IDirect3DVolume9** out) {
    if (!out || level >= st->levels) return D3DERR_INVALIDCALL;
    volumes_[level]->AddRef();
    *out = volumes_[level];
    return D3D_OK;
}
HRESULT VolumeTexture::LockBox(UINT level, D3DLOCKED_BOX* b, const D3DBOX* box, DWORD flags) { return st->Lock(0, level, nullptr, box, b, flags); }
HRESULT VolumeTexture::UnlockBox(UINT level) { return st->Unlock(0, level); }

BaseTexture* AsBase(IDirect3DBaseTexture9* t) {
    if (!t) return nullptr;
    switch (t->GetType()) {
        case D3DRTYPE_TEXTURE: return static_cast<Texture*>(static_cast<IDirect3DTexture9*>(t));
        case D3DRTYPE_CUBETEXTURE: return static_cast<CubeTexture*>(static_cast<IDirect3DCubeTexture9*>(t));
        case D3DRTYPE_VOLUMETEXTURE: return static_cast<VolumeTexture*>(static_cast<IDirect3DVolumeTexture9*>(t));
        default: return nullptr;
    }
}

// ---------------------------------------------------------------------------------------------------------------
// vertex declarations

VertexDecl::VertexDecl(Device* dev, const D3DVERTEXELEMENT9* e) : dev_(dev) {
    for (; e && e->Stream != 0xff; ++e) {
        elems.push_back(*e);
        if (e->Usage == D3DDECLUSAGE_POSITIONT) has_positiont = true;
        if (e->Usage == D3DDECLUSAGE_COLOR && e->UsageIndex < 2) has_color[e->UsageIndex] = true;
        if (e->Usage == D3DDECLUSAGE_NORMAL) has_normal = true;
        if (e->Usage == D3DDECLUSAGE_PSIZE) has_psize = true;
        if (e->Usage == D3DDECLUSAGE_TEXCOORD && e->UsageIndex < 8) texcoords |= uint8_t(1u << e->UsageIndex);
    }
    hash = Hash64(elems.data(), elems.size() * sizeof(D3DVERTEXELEMENT9));
}

HRESULT VertexDecl::GetDevice(IDirect3DDevice9** out) {
    if (!out) return D3DERR_INVALIDCALL;
    dev_->AddRef();
    *out = dev_;
    return D3D_OK;
}

HRESULT VertexDecl::GetDeclaration(D3DVERTEXELEMENT9* out, UINT* n) {
    if (!n) return D3DERR_INVALIDCALL;
    if (out) {
        for (size_t i = 0; i < elems.size(); ++i) out[i] = elems[i];
        out[elems.size()] = D3DVERTEXELEMENT9{0xff, 0, D3DDECLTYPE_UNUSED, 0, 0, 0};
    }
    *n = UINT(elems.size() + 1);
    return D3D_OK;
}

DWORD VertexDecl::ElementsFromFvf(DWORD fvf, std::vector<D3DVERTEXELEMENT9>& out) {
    WORD off = 0;
    auto add = [&](BYTE type, BYTE usage, BYTE index, WORD size) {
        out.push_back(D3DVERTEXELEMENT9{0, off, type, D3DDECLMETHOD_DEFAULT, usage, index});
        off = WORD(off + size);
    };
    const DWORD pos = fvf & D3DFVF_POSITION_MASK;
    int betas = 0;
    switch (pos) {
        case D3DFVF_XYZ: add(D3DDECLTYPE_FLOAT3, D3DDECLUSAGE_POSITION, 0, 12); break;
        case D3DFVF_XYZRHW: add(D3DDECLTYPE_FLOAT4, D3DDECLUSAGE_POSITIONT, 0, 16); break;
        case D3DFVF_XYZW: add(D3DDECLTYPE_FLOAT4, D3DDECLUSAGE_POSITION, 0, 16); break;
        case D3DFVF_XYZB1: case D3DFVF_XYZB2: case D3DFVF_XYZB3: case D3DFVF_XYZB4: case D3DFVF_XYZB5:
            add(D3DDECLTYPE_FLOAT3, D3DDECLUSAGE_POSITION, 0, 12);
            betas = int((pos - D3DFVF_XYZ) / 2);
            break;
        default: break;
    }
    if (betas > 0) {
        const bool last_idx = (fvf & (D3DFVF_LASTBETA_UBYTE4 | D3DFVF_LASTBETA_D3DCOLOR)) != 0;
        const int weights = last_idx ? betas - 1 : betas;
        static const BYTE wt[] = {0, D3DDECLTYPE_FLOAT1, D3DDECLTYPE_FLOAT2, D3DDECLTYPE_FLOAT3, D3DDECLTYPE_FLOAT4};
        if (weights > 0) add(wt[std::min(weights, 4)], D3DDECLUSAGE_BLENDWEIGHT, 0, WORD(4 * weights));
        if (last_idx) add((fvf & D3DFVF_LASTBETA_UBYTE4) ? D3DDECLTYPE_UBYTE4 : D3DDECLTYPE_D3DCOLOR, D3DDECLUSAGE_BLENDINDICES, 0, 4);
    }
    if (fvf & D3DFVF_NORMAL) add(D3DDECLTYPE_FLOAT3, D3DDECLUSAGE_NORMAL, 0, 12);
    if (fvf & D3DFVF_PSIZE) add(D3DDECLTYPE_FLOAT1, D3DDECLUSAGE_PSIZE, 0, 4);
    if (fvf & D3DFVF_DIFFUSE) add(D3DDECLTYPE_D3DCOLOR, D3DDECLUSAGE_COLOR, 0, 4);
    if (fvf & D3DFVF_SPECULAR) add(D3DDECLTYPE_D3DCOLOR, D3DDECLUSAGE_COLOR, 1, 4);
    const DWORD ntex = (fvf & D3DFVF_TEXCOUNT_MASK) >> D3DFVF_TEXCOUNT_SHIFT;
    for (DWORD i = 0; i < ntex && i < 8; ++i) {
        const DWORD fmt = (fvf >> (16 + 2 * i)) & 3;
        static const BYTE types[] = {D3DDECLTYPE_FLOAT2, D3DDECLTYPE_FLOAT3, D3DDECLTYPE_FLOAT4, D3DDECLTYPE_FLOAT1};
        static const WORD sizes[] = {8, 12, 16, 4};
        add(types[fmt], D3DDECLUSAGE_TEXCOORD, BYTE(i), sizes[fmt]);
    }
    return off;
}

// ---------------------------------------------------------------------------------------------------------------
// shaders

template <typename I>
ShaderImpl<I>::~ShaderImpl() {
    dev_->OnResourceDestroyed(this);
    for (auto& kv : variants) {
        if (kv.second.fn) kv.second.fn->release();
        if (auto& p = kv.second.pending) {  // a compile that finished after the last draw asked for it
            std::lock_guard<std::mutex> l(p->m);
            if (p->done && p->fn) p->fn->release();
            p->fn = nullptr;
        }
    }
}
template <typename I>
HRESULT ShaderImpl<I>::GetDevice(IDirect3DDevice9** out) {
    if (!out) return D3DERR_INVALIDCALL;
    dev_->AddRef();
    *out = dev_;
    return D3D_OK;
}
template class ShaderImpl<IDirect3DVertexShader9>;
template class ShaderImpl<IDirect3DPixelShader9>;

// ---------------------------------------------------------------------------------------------------------------
// queries

HRESULT Query::GetDevice(IDirect3DDevice9** out) {
    if (!out) return D3DERR_INVALIDCALL;
    dev_->AddRef();
    *out = dev_;
    return D3D_OK;
}

DWORD Query::GetDataSize() {
    switch (type_) {
        case D3DQUERYTYPE_EVENT: return sizeof(WINBOOL);
        case D3DQUERYTYPE_OCCLUSION: return sizeof(DWORD);
        case D3DQUERYTYPE_TIMESTAMP: return sizeof(UINT64);
        case D3DQUERYTYPE_TIMESTAMPDISJOINT: return sizeof(WINBOOL);
        case D3DQUERYTYPE_TIMESTAMPFREQ: return sizeof(UINT64);
        default: return 0;
    }
}

HRESULT Query::Issue(DWORD flags) {
    std::lock_guard<std::recursive_mutex> l(dev_->mutex());
    if (type_ == D3DQUERYTYPE_OCCLUSION) {
        if (flags & D3DISSUE_BEGIN) {
            if (building) dev_->EndOcclusion(this);
            slots.clear();
            building = true;
            issued = false;
            have_result = false;
            dev_->BeginOcclusion(this);
        } else if (flags & D3DISSUE_END) {
            if (!building) { slots.clear(); have_result = false; dev_->BeginOcclusion(this); }
            dev_->EndOcclusion(this);
            building = false;
            issued = true;
            serial = dev_->CurrentSerial();
        }
        return D3D_OK;
    }
    if (flags & D3DISSUE_END) {
        serial = dev_->CurrentSerial();
        issued = true;
    }
    return D3D_OK;
}

HRESULT Query::GetData(void* data, DWORD size, DWORD flags) {
    std::lock_guard<std::recursive_mutex> l(dev_->mutex());
    if (type_ == D3DQUERYTYPE_TIMESTAMPFREQ) {
        if (data && size >= 8) *static_cast<UINT64*>(data) = 1000000000ull;
        return D3D_OK;
    }
    if (!issued) {
        if (type_ == D3DQUERYTYPE_EVENT && data && size >= sizeof(WINBOOL)) *static_cast<WINBOOL*>(data) = TRUE;
        return type_ == D3DQUERYTYPE_EVENT ? S_OK : S_FALSE;
    }
    if (serial > dev_->CompletedSerial()) {
        if ((flags & D3DGETDATA_FLUSH) && serial == dev_->CurrentSerial()) dev_->Flush();
        return S_FALSE;
    }
    switch (type_) {
        case D3DQUERYTYPE_EVENT:
            if (data && size >= sizeof(WINBOOL)) *static_cast<WINBOOL*>(data) = TRUE;
            break;
        case D3DQUERYTYPE_OCCLUSION: {
            if (!have_result) {
                uint64_t n = 0;
                for (auto& s : slots) n += *reinterpret_cast<const uint64_t*>(static_cast<const uint8_t*>(s.first->contents()) + s.second);
                result = n;
                have_result = true;
                history = uint8_t(history << 1 | (n ? 1 : 0));
                g_occ_reads.fetch_add(1, std::memory_order_relaxed);
                if (!n) g_occ_zeros.fetch_add(1, std::memory_order_relaxed);
                if ((history & 7) == 5) g_occ_blips.fetch_add(1, std::memory_order_relaxed);
            }
            if (data && size >= sizeof(DWORD)) *static_cast<DWORD*>(data) = DWORD(std::min<uint64_t>(result, 0xffffffffu));
            break;
        }
        case D3DQUERYTYPE_TIMESTAMP:
            if (data && size >= 8)
                *static_cast<UINT64*>(data) = UINT64(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                         std::chrono::steady_clock::now().time_since_epoch()).count());
            break;
        case D3DQUERYTYPE_TIMESTAMPDISJOINT:
            if (data && size >= sizeof(WINBOOL)) *static_cast<WINBOOL*>(data) = FALSE;
            break;
        default:
            break;
    }
    return S_OK;
}

// ---------------------------------------------------------------------------------------------------------------
// state blocks

void StateMask::All() {
    rs.set(); ss.set(); tss.set(); tex.set(); streams.set(); freq.set(); vsc.set(); vsi.set(); vsb.set(); psc.set();
    psi.set(); psb.set(); clip.set(); texm.set();
    vs = ps = decl = fvf = ib = vp = scissor = material = world = view = proj = true;
}

StateBlock::~StateBlock() { ReleaseRefs(); }

HRESULT StateBlock::GetDevice(IDirect3DDevice9** out) {
    if (!out) return D3DERR_INVALIDCALL;
    dev_->AddRef();
    *out = dev_;
    return D3D_OK;
}

void StateBlock::AddRefs() {
    for (int i = 0; i < kSamplers; ++i) if (mask.tex[size_t(i)] && state.tex[i]) state.tex[i]->AddRef();
    for (int i = 0; i < 16; ++i) if (mask.streams[size_t(i)] && state.streams[i].vb) state.streams[i].vb->AddRef();
    if (mask.vs && state.vs) state.vs->AddRef();
    if (mask.ps && state.ps) state.ps->AddRef();
    if (mask.decl && state.decl) state.decl->AddRef();
    if (mask.ib && state.ib) state.ib->AddRef();
}
void StateBlock::ReleaseRefs() {
    for (int i = 0; i < kSamplers; ++i) if (mask.tex[size_t(i)] && state.tex[i]) state.tex[i]->Release();
    for (int i = 0; i < 16; ++i) if (mask.streams[size_t(i)] && state.streams[i].vb) state.streams[i].vb->Release();
    if (mask.vs && state.vs) state.vs->Release();
    if (mask.ps && state.ps) state.ps->Release();
    if (mask.decl && state.decl) state.decl->Release();
    if (mask.ib && state.ib) state.ib->Release();
}

HRESULT StateBlock::Capture() {
    std::lock_guard<std::recursive_mutex> l(dev_->mutex());
    dev_->CaptureStateBlock(this);
    return D3D_OK;
}
HRESULT StateBlock::Apply() {
    std::lock_guard<std::recursive_mutex> l(dev_->mutex());
    dev_->ApplyStateBlock(this);
    return D3D_OK;
}

// ---------------------------------------------------------------------------------------------------------------
// swap chain (the implicit one)

ULONG SwapChain::AddRef() { return dev_->AddRef(); }
ULONG SwapChain::Release() { return dev_->Release(); }
HRESULT SwapChain::Present(const RECT* src, const RECT* dst, HWND wnd, const RGNDATA* dirty, DWORD) { return dev_->Present(src, dst, wnd, dirty); }
HRESULT SwapChain::GetBackBuffer(UINT i, D3DBACKBUFFER_TYPE t, IDirect3DSurface9** out) { return dev_->GetBackBuffer(0, i, t, out); }
HRESULT SwapChain::GetRasterStatus(D3DRASTER_STATUS* s) { return dev_->GetRasterStatus(0, s); }
HRESULT SwapChain::GetDisplayMode(D3DDISPLAYMODE* m) { return dev_->GetDisplayMode(0, m); }
HRESULT SwapChain::GetDevice(IDirect3DDevice9** out) {
    if (!out) return D3DERR_INVALIDCALL;
    dev_->AddRef();
    *out = dev_;
    return D3D_OK;
}
HRESULT SwapChain::GetPresentParameters(D3DPRESENT_PARAMETERS* pp) {
    if (!pp) return D3DERR_INVALIDCALL;
    *pp = dev_->present_params();
    return D3D_OK;
}

}  // namespace d3d9mtl
