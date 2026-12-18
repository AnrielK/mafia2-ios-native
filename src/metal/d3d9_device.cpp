// IDirect3DDevice9 on Metal: creation, submission, state, resources, clears, copies, present.
// Draw calls, pipelines and shader variants are in d3d9_draw.cpp.
#include "d3d9_device.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <thread>
#include <utility>

namespace d3d9mtl {

void* WindowLayer(void* hwnd);
void WindowSizes(void* hwnd, int* dw, int* dh, int* ww, int* wh);

namespace {

// Autorelease pool for the duration of a call: metal-cpp's convenience constructors return autoreleased objects, and
// the engine's threads have no pool of their own. Everything kept beyond a call is retained explicitly.
struct Pool {
    NS::AutoreleasePool* p = NS::AutoreleasePool::alloc()->init();
    ~Pool() { p->release(); }
};

template <typename T>
void SetRef(T*& slot, T* v) {
    if (slot == v) return;
    if (v) v->AddRef();
    if (slot) slot->Release();
    slot = v;
}

float SrgbToLinear(float c) { return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f); }

const char* kUtilMsl = R"MSL(#include <metal_stdlib>
using namespace metal;
struct VO { float4 pos [[position]]; float2 uv; };
vertex VO util_vs(uint vid [[vertex_id]], constant float4& r [[buffer(0)]]) {
    float2 p = float2((vid & 1) ? 1.0f : 0.0f, (vid & 2) ? 1.0f : 0.0f);
    VO o;
    o.pos = float4(p.x * 2.0f - 1.0f, 1.0f - p.y * 2.0f, 0.0f, 1.0f);
    o.uv = mix(r.xy, r.zw, p);
    return o;
}
constant bool has_c0 [[function_constant(0)]];
constant bool has_c1 [[function_constant(1)]];
constant bool has_c2 [[function_constant(2)]];
constant bool has_c3 [[function_constant(3)]];
constant bool has_d [[function_constant(4)]];
struct ClearOut {
    float4 c0 [[color(0), function_constant(has_c0)]];
    float4 c1 [[color(1), function_constant(has_c1)]];
    float4 c2 [[color(2), function_constant(has_c2)]];
    float4 c3 [[color(3), function_constant(has_c3)]];
    float d [[depth(any), function_constant(has_d)]];
};
fragment ClearOut clear_fs(VO in [[stage_in]], constant float4* p [[buffer(0)]]) {
    ClearOut o;
    if (has_c0) o.c0 = p[0];
    if (has_c1) o.c1 = p[0];
    if (has_c2) o.c2 = p[0];
    if (has_c3) o.c3 = p[0];
    if (has_d) o.d = p[1].x;
    return o;
}
fragment float4 blit_fs(VO in [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) {
    return t.sample(s, in.uv);
}
)MSL";

}  // namespace

// ---------------------------------------------------------------------------------------------------------------
// creation

Device::Device(Direct3D9* d3d, MTL::Device* mtl, HWND window, DWORD flags, const D3DPRESENT_PARAMETERS& pp)
    : d3d_(d3d), mtl_(mtl), window_(window), flags_(flags), pp_(pp) {
    Pool pool;
    d3d_->AddRef();
    queue_ = mtl_->newCommandQueue();
    layer_ = static_cast<CA::MetalLayer*>(WindowLayer(window));
    if (!layer_) { Log("no CAMetalLayer for the window"); return; }
    layer_->retain();
    layer_->setDevice(mtl_);
    layer_->setPixelFormat(MTL::PixelFormatBGRA8Unorm);
    layer_->setFramebufferOnly(true);
    layer_->setMaximumDrawableCount(3);
    bc_ = mtl_->supportsBCTextureCompression();
    ring_.reset(new Ring(mtl_, 8u << 20));
    zero_buf_ = mtl_->newBuffer(256, MTL::ResourceStorageModeShared);
    memset(zero_buf_->contents(), 0, 256);

    // samplers for utility passes
    {
        MTL::SamplerDescriptor* sd = MTL::SamplerDescriptor::alloc()->init();
        sd->setSAddressMode(MTL::SamplerAddressModeClampToEdge);
        sd->setTAddressMode(MTL::SamplerAddressModeClampToEdge);
        point_sampler_ = mtl_->newSamplerState(sd);
        sd->setMinFilter(MTL::SamplerMinMagFilterLinear);
        sd->setMagFilter(MTL::SamplerMinMagFilterLinear);
        linear_sampler_ = mtl_->newSamplerState(sd);
        sd->release();
    }
    // dummy textures for unbound samplers: (0, 0, 0, 1)
    {
        const uint32_t black = 0xff000000u;
        MTL::TextureType types[3] = {MTL::TextureType2D, MTL::TextureTypeCube, MTL::TextureType3D};
        for (int i = 0; i < 3; ++i) {
            MTL::TextureDescriptor* td = MTL::TextureDescriptor::alloc()->init();
            td->setTextureType(types[i]);
            td->setPixelFormat(MTL::PixelFormatRGBA8Unorm);
            td->setWidth(1);
            td->setHeight(1);
            td->setDepth(1);
            td->setStorageMode(MTL::StorageModeShared);
            td->setUsage(MTL::TextureUsageShaderRead);
            dummy_[i] = mtl_->newTexture(td);
            td->release();
            const int slices = i == 1 ? 6 : 1;
            for (int s = 0; s < slices; ++s)
                dummy_[i]->replaceRegion(MTL::Region(0, 0, 0, 1, 1, 1), 0, NS::UInteger(s), &black, 4, 4);
        }
        MTL::TextureDescriptor* td = MTL::TextureDescriptor::alloc()->init();
        td->setPixelFormat(MTL::PixelFormatDepth32Float);
        td->setWidth(1);
        td->setHeight(1);
        td->setStorageMode(MTL::StorageModePrivate);
        td->setUsage(MTL::TextureUsageShaderRead | MTL::TextureUsageRenderTarget);
        dummy_[3] = mtl_->newTexture(td);
        td->release();
    }
    {
        std::string err;
        NS::Error* e = nullptr;
        MTL::CompileOptions* opt = MTL::CompileOptions::alloc()->init();
        util_lib_ = mtl_->newLibrary(NS::String::string(kUtilMsl, NS::UTF8StringEncoding), opt, &e);
        opt->release();
        if (!util_lib_) { Log("utility shaders: %s", e ? e->localizedDescription()->utf8String() : "?"); return; }
    }

    // presentation parameters
    int dw, dh, ww, wh;
    WindowSizes(window_, &dw, &dh, &ww, &wh);
    if (!pp_.BackBufferWidth) pp_.BackBufferWidth = UINT(dw > 0 ? dw : 1280);
    if (!pp_.BackBufferHeight) pp_.BackBufferHeight = UINT(dh > 0 ? dh : 720);
    if (pp_.BackBufferFormat == D3DFMT_UNKNOWN) pp_.BackBufferFormat = D3DFMT_X8R8G8B8;
    if (!pp_.BackBufferCount) pp_.BackBufferCount = 1;
    BeginCommandBuffer();
    if (!CreateBackbuffer()) return;
    swapchain_ = new SwapChain(this);
    SetDefaultState();
    // the dummy depth texture: cleared to 1 (compare passes)
    {
        MTL::RenderPassDescriptor* rp = MTL::RenderPassDescriptor::alloc()->init();
        rp->depthAttachment()->setTexture(dummy_[3]);
        rp->depthAttachment()->setLoadAction(MTL::LoadActionClear);
        rp->depthAttachment()->setClearDepth(1.0);
        rp->depthAttachment()->setStoreAction(MTL::StoreActionStore);
        MTL::RenderCommandEncoder* e = cmd_->renderCommandEncoder(rp);
        e->endEncoding();
        rp->release();
    }
    ok_ = true;
    Log("device: %ux%u backbuffer format %08x, BC textures %s", pp_.BackBufferWidth, pp_.BackBufferHeight,
        unsigned(pp_.BackBufferFormat), bc_ ? "yes" : "no (decoded on the CPU)");
}

DeviceLink::DeviceLink(Device* d) : dev(d) { if (dev) dev->LinkAdd(); }
DeviceLink::~DeviceLink() { if (dev) dev->LinkRemove(); }

void Device::LinkRemove() {
    if (live_.fetch_sub(1) == 1 && zombie_.load()) delete this;
}

ULONG Device::Release() {
    ULONG r = --refs_;
    if (r == 0) {
        // The game is done with the device, but may still release textures and buffers (Mafia II does on quit):
        // drop what the device holds itself and delete it when the last resource is gone.
        live_.fetch_add(1);  // no delete from inside DropInternal
        zombie_.store(true);
        DropInternal();
        LinkRemove();
    }
    return r;
}

// What the device holds itself: bound state, the backbuffer, its cached shaders and declarations. Idempotent.
void Device::DropInternal() {
    std::lock_guard<std::recursive_mutex> l(mutex_);
    Pool pool;
    if (cmd_) {
        EndEncoders();
        Submit(nullptr);
        WaitFor(serial_ - 1);
    }
    for (int i = 0; i < 4; ++i) SetRef(rt_[i], static_cast<Surface*>(nullptr));
    SetRef(ds_, static_cast<Surface*>(nullptr));
    for (int i = 0; i < kSamplers; ++i) SetRef(st_.tex[i], static_cast<IDirect3DBaseTexture9*>(nullptr));
    for (auto& s : st_.streams) SetRef(s.vb, static_cast<VertexBuffer*>(nullptr));
    SetRef(st_.ib, static_cast<IndexBuffer*>(nullptr));
    SetRef(st_.vs, static_cast<VertexShader*>(nullptr));
    SetRef(st_.ps, static_cast<PixelShader*>(nullptr));
    SetRef(st_.decl, static_cast<VertexDecl*>(nullptr));
    ReleaseBackbuffer();
    for (auto& kv : ffp_vs_cache_) kv.second->Release();
    ffp_vs_cache_.clear();
    for (auto& kv : ffp_ps_cache_) kv.second->Release();
    ffp_ps_cache_.clear();
    for (auto& kv : fvf_decls_) kv.second->Release();
    fvf_decls_.clear();
}

Device::~Device() {
    DropInternal();
    Pool pool;
    delete swapchain_;
    for (auto& kv : pipelines_) if (kv.second) kv.second->release();
    for (auto& kv : pending_pipelines_) {  // still building: the completion handler may come later and keeps its own
        std::lock_guard<std::mutex> l(kv.second->m);
        if (kv.second->done && kv.second->pso) kv.second->pso->release();
        kv.second->done = true;  // a late handler releases what it gets
    }
    for (auto& kv : ds_states_) kv.second->release();
    for (auto& kv : samplers_) kv.second->release();
    for (auto& kv : util_pso_) kv.second->release();
    for (auto& b : retired_buffers_) b.first->release();
    for (auto& b : free_buffers_) b.second->release();
    for (MTL::Texture* t : dummy_) if (t) t->release();
    if (point_sampler_) point_sampler_->release();
    if (linear_sampler_) linear_sampler_->release();
    if (util_lib_) util_lib_->release();
    if (zero_buf_) zero_buf_->release();
    for (auto& v : vis_bufs_) v.buf->release();
    if (cmd_) cmd_->release();
    ring_.reset();
    if (layer_) layer_->release();
    if (queue_) queue_->release();
    d3d_->Release();
}

bool Device::CreateBackbuffer() {
    auto st = std::make_shared<TexStorage>(this, D3DRTYPE_SURFACE, pp_.BackBufferWidth, pp_.BackBufferHeight, 1, 1,
                                           D3DUSAGE_RENDERTARGET, pp_.BackBufferFormat, D3DPOOL_DEFAULT, pp_.MultiSampleType, true);
    if (!st->ok()) { Log("backbuffer creation failed"); return false; }
    backbuffer_ = new Surface(this, st);
    SetRef(rt_[0], backbuffer_);
    if (pp_.EnableAutoDepthStencil) {
        auto ds = std::make_shared<TexStorage>(this, D3DRTYPE_SURFACE, pp_.BackBufferWidth, pp_.BackBufferHeight, 1, 1,
                                               D3DUSAGE_DEPTHSTENCIL, pp_.AutoDepthStencilFormat, D3DPOOL_DEFAULT, pp_.MultiSampleType, false);
        if (ds->ok()) {
            auto_ds_ = new Surface(this, ds);
            SetRef(ds_, auto_ds_);
        }
    }
    return true;
}

void Device::ReleaseBackbuffer() {
    if (backbuffer_) { backbuffer_->Release(); backbuffer_ = nullptr; }
    if (auto_ds_) { auto_ds_->Release(); auto_ds_ = nullptr; }
}

void Device::SetDefaultState() {
    for (int i = 0; i < kSamplers; ++i) SetRef(st_.tex[i], static_cast<IDirect3DBaseTexture9*>(nullptr));
    for (auto& s : st_.streams) { SetRef(s.vb, static_cast<VertexBuffer*>(nullptr)); s.offset = s.stride = 0; s.freq = 1; }
    SetRef(st_.ib, static_cast<IndexBuffer*>(nullptr));
    SetRef(st_.vs, static_cast<VertexShader*>(nullptr));
    SetRef(st_.ps, static_cast<PixelShader*>(nullptr));
    SetRef(st_.decl, static_cast<VertexDecl*>(nullptr));
    st_.fvf = 0;
    DWORD* rs = st_.rs;
    memset(st_.rs, 0, sizeof st_.rs);
    auto f2d = [](float f) { DWORD d; memcpy(&d, &f, 4); return d; };
    rs[D3DRS_ZENABLE] = pp_.EnableAutoDepthStencil ? D3DZB_TRUE : D3DZB_FALSE;
    rs[D3DRS_FILLMODE] = D3DFILL_SOLID;
    rs[D3DRS_SHADEMODE] = D3DSHADE_GOURAUD;
    rs[D3DRS_ZWRITEENABLE] = TRUE;
    rs[D3DRS_ALPHATESTENABLE] = FALSE;
    rs[D3DRS_LASTPIXEL] = TRUE;
    rs[D3DRS_SRCBLEND] = D3DBLEND_ONE;
    rs[D3DRS_DESTBLEND] = D3DBLEND_ZERO;
    rs[D3DRS_CULLMODE] = D3DCULL_CCW;
    rs[D3DRS_ZFUNC] = D3DCMP_LESSEQUAL;
    rs[D3DRS_ALPHAFUNC] = D3DCMP_ALWAYS;
    rs[D3DRS_DITHERENABLE] = FALSE;
    rs[D3DRS_FOGCOLOR] = 0;
    rs[D3DRS_FOGTABLEMODE] = D3DFOG_NONE;
    rs[D3DRS_FOGSTART] = f2d(0.0f);
    rs[D3DRS_FOGEND] = f2d(1.0f);
    rs[D3DRS_FOGDENSITY] = f2d(1.0f);
    rs[D3DRS_RANGEFOGENABLE] = FALSE;
    rs[D3DRS_STENCILENABLE] = FALSE;
    rs[D3DRS_STENCILFAIL] = rs[D3DRS_STENCILZFAIL] = rs[D3DRS_STENCILPASS] = D3DSTENCILOP_KEEP;
    rs[D3DRS_STENCILFUNC] = D3DCMP_ALWAYS;
    rs[D3DRS_STENCILREF] = 0;
    rs[D3DRS_STENCILMASK] = rs[D3DRS_STENCILWRITEMASK] = 0xffffffff;
    rs[D3DRS_TEXTUREFACTOR] = 0xffffffff;
    rs[D3DRS_CLIPPING] = TRUE;
    rs[D3DRS_LIGHTING] = TRUE;
    rs[D3DRS_AMBIENT] = 0;
    rs[D3DRS_FOGVERTEXMODE] = D3DFOG_NONE;
    rs[D3DRS_COLORVERTEX] = TRUE;
    rs[D3DRS_LOCALVIEWER] = TRUE;
    rs[D3DRS_DIFFUSEMATERIALSOURCE] = D3DMCS_COLOR1;
    rs[D3DRS_SPECULARMATERIALSOURCE] = D3DMCS_COLOR2;
    rs[D3DRS_AMBIENTMATERIALSOURCE] = D3DMCS_MATERIAL;
    rs[D3DRS_EMISSIVEMATERIALSOURCE] = D3DMCS_MATERIAL;
    rs[D3DRS_POINTSIZE] = f2d(1.0f);
    rs[D3DRS_POINTSIZE_MIN] = f2d(1.0f);
    rs[D3DRS_POINTSCALE_A] = f2d(1.0f);
    rs[D3DRS_MULTISAMPLEANTIALIAS] = TRUE;
    rs[D3DRS_MULTISAMPLEMASK] = 0xffffffff;
    rs[D3DRS_POINTSIZE_MAX] = f2d(256.0f);
    rs[D3DRS_COLORWRITEENABLE] = rs[D3DRS_COLORWRITEENABLE1] = rs[D3DRS_COLORWRITEENABLE2] = rs[D3DRS_COLORWRITEENABLE3] = 0xf;
    rs[D3DRS_TWEENFACTOR] = f2d(0.0f);
    rs[D3DRS_BLENDOP] = D3DBLENDOP_ADD;
    rs[D3DRS_POSITIONDEGREE] = D3DDEGREE_CUBIC;
    rs[D3DRS_NORMALDEGREE] = D3DDEGREE_LINEAR;
    rs[D3DRS_MINTESSELLATIONLEVEL] = rs[D3DRS_MAXTESSELLATIONLEVEL] = f2d(1.0f);
    rs[D3DRS_CCW_STENCILFAIL] = rs[D3DRS_CCW_STENCILZFAIL] = rs[D3DRS_CCW_STENCILPASS] = D3DSTENCILOP_KEEP;
    rs[D3DRS_CCW_STENCILFUNC] = D3DCMP_ALWAYS;
    rs[D3DRS_BLENDFACTOR] = 0xffffffff;
    rs[D3DRS_SRCBLENDALPHA] = D3DBLEND_ONE;
    rs[D3DRS_DESTBLENDALPHA] = D3DBLEND_ZERO;
    rs[D3DRS_BLENDOPALPHA] = D3DBLENDOP_ADD;
    for (int s = 0; s < kSamplers; ++s) {
        DWORD* ss = st_.ss[s];
        memset(ss, 0, sizeof st_.ss[s]);
        ss[D3DSAMP_ADDRESSU] = ss[D3DSAMP_ADDRESSV] = ss[D3DSAMP_ADDRESSW] = D3DTADDRESS_WRAP;
        ss[D3DSAMP_MAGFILTER] = ss[D3DSAMP_MINFILTER] = D3DTEXF_POINT;
        ss[D3DSAMP_MIPFILTER] = D3DTEXF_NONE;
        ss[D3DSAMP_MAXANISOTROPY] = 1;
    }
    for (int t = 0; t < 8; ++t) {
        DWORD* ts = st_.tss[t];
        memset(ts, 0, sizeof st_.tss[t]);
        ts[D3DTSS_COLOROP] = t == 0 ? D3DTOP_MODULATE : D3DTOP_DISABLE;
        ts[D3DTSS_ALPHAOP] = t == 0 ? D3DTOP_SELECTARG1 : D3DTOP_DISABLE;
        ts[D3DTSS_COLORARG1] = ts[D3DTSS_ALPHAARG1] = D3DTA_TEXTURE;
        ts[D3DTSS_COLORARG2] = ts[D3DTSS_ALPHAARG2] = D3DTA_CURRENT;
        ts[D3DTSS_TEXCOORDINDEX] = DWORD(t);
        ts[D3DTSS_COLORARG0] = ts[D3DTSS_ALPHAARG0] = ts[D3DTSS_RESULTARG] = D3DTA_CURRENT;
    }
    memset(st_.vsc, 0, sizeof st_.vsc);
    memset(st_.psc, 0, sizeof st_.psc);
    memset(st_.vsi, 0, sizeof st_.vsi);
    memset(st_.psi, 0, sizeof st_.psi);
    memset(st_.vsb, 0, sizeof st_.vsb);
    memset(st_.psb, 0, sizeof st_.psb);
    D3DMATRIX id = {};
    id._11 = id._22 = id._33 = id._44 = 1.0f;
    st_.world = st_.view = st_.proj = id;
    for (auto& m : st_.texm) m = id;
    memset(st_.clip, 0, sizeof st_.clip);
    st_.vp = {0, 0, pp_.BackBufferWidth, pp_.BackBufferHeight, 0.0f, 1.0f};
    st_.scissor = {0, 0, LONG(pp_.BackBufferWidth), LONG(pp_.BackBufferHeight)};
    srgb_write_ = false;
    vs_consts_dirty_ = ps_consts_dirty_ = true;
}

// ---------------------------------------------------------------------------------------------------------------
// submission

void Device::BeginCommandBuffer() {
    cmd_ = queue_->commandBuffer();
    cmd_->retain();
    const uint64_t s = serial_;
    cmd_->addCompletedHandler([this, s](MTL::CommandBuffer* cb) {
        if (cb->status() == MTL::CommandBufferStatusError) {
            static std::atomic<uint32_t> failures{0};  // a burst (backgrounded app) is logged once in a while
            const uint32_t n = failures.fetch_add(1, std::memory_order_relaxed);
            if (n < 5 || n % 1000 == 0) {
                NS::Error* e = cb->error();
                Log("command buffer %llu failed (%u so far): %s", (unsigned long long)s, n + 1,
                    e ? e->localizedDescription()->utf8String() : "?");
            }
        }
        uint64_t cur = completed_.load();
        while (cur < s && !completed_.compare_exchange_weak(cur, s)) {}
        std::lock_guard<std::mutex> l(done_m_);
        done_cv_.notify_all();
    });
}

void Device::EndEncoders() {
    if (!enc_ && (pending_clear_.color[0] || pending_clear_.color[1] || pending_clear_.color[2] || pending_clear_.color[3] ||
                  pending_clear_.depth || pending_clear_.stencil)) {
        BeginPass();  // a clear with no draw after it still has to happen
    }
    if (enc_) {
        for (Query* q : active_occlusion_) (void)q;  // slots of this pass already recorded
        enc_->endEncoding();
        enc_->release();
        enc_ = nullptr;
    }
    if (blit_) {
        blit_->endEncoding();
        blit_->release();
        blit_ = nullptr;
    }
}

MTL::BlitCommandEncoder* Device::Blit() {
    if (enc_ || !blit_) {
        EndEncoders();
        blit_ = cmd_->blitCommandEncoder();
        blit_->retain();
    }
    return blit_;
}

MTL::BlitCommandEncoder* Device::UploadBlit() {
    if (!upload_cmd_) {
        upload_cmd_ = queue_->commandBuffer();
        upload_cmd_->retain();
    }
    if (!upload_blit_) {
        upload_blit_ = upload_cmd_->blitCommandEncoder();
        upload_blit_->retain();
    }
    return upload_blit_;
}

MTL::BlitCommandEncoder* Device::CopyTextureEncoder(TexStorage* st) {
    // Not used by the frame yet: the upload command buffer, which runs before it. Used already: inline, in order.
    if (st->use.serial == serial_) return Blit();
    return UploadBlit();
}

void Device::CopyBufferToTexture(TexStorage* st, MTL::Buffer* buf, size_t offset, uint32_t pitch, uint32_t slice,
                                 UINT face, UINT level, MTL::Origin origin, MTL::Size size) {
    Pool pool;
    MTL::BlitCommandEncoder* b = CopyTextureEncoder(st);
    if (st->type == D3DRTYPE_VOLUMETEXTURE) {
        b->copyFromBuffer(buf, offset, pitch, slice, size, st->tex, 0, level, origin);
    } else {
        b->copyFromBuffer(buf, offset, pitch, 0, MTL::Size(size.width, size.height, 1), st->tex, face, level, origin);
    }
    if (st->use.serial < serial_) st->use.serial = serial_ - 0;  // read by the upload, which shares the frame's serial
    st->use.serial = std::max<uint64_t>(st->use.serial, serial_);
}

void Device::CopyTextureToBuffer(TexStorage* st, UINT face, UINT level, MTL::Buffer* buf, size_t offset, uint32_t pitch, uint32_t slice) {
    Pool pool;
    MTL::BlitCommandEncoder* b = Blit();
    MTL::Size sz(st->LevelWidth(level), st->LevelHeight(level), st->type == D3DRTYPE_VOLUMETEXTURE ? st->LevelDepth(level) : 1);
    b->copyFromTexture(st->tex, st->type == D3DRTYPE_VOLUMETEXTURE ? 0 : face, level, MTL::Origin(0, 0, 0), sz, buf, offset, pitch, slice);
    st->use.serial = serial_;
    const uint64_t s = serial_;
    Flush();
    WaitFor(s);
}

void Device::GenerateMips(TexStorage* st) {
    Pool pool;
    MTL::BlitCommandEncoder* b = CopyTextureEncoder(st);
    b->generateMipmaps(st->tex);
    st->use.serial = serial_;
}

void Device::Submit(MTL::Drawable* drawable) {
    EndEncoders();
    if (upload_blit_) {
        upload_blit_->endEncoding();
        upload_blit_->release();
        upload_blit_ = nullptr;
    }
    if (upload_cmd_) {
        upload_cmd_->commit();
        upload_cmd_->release();
        upload_cmd_ = nullptr;
    }
    if (drawable) cmd_->presentDrawable(drawable);
    cmd_->commit();
    cmd_->release();
    cmd_ = nullptr;
    ring_->Retire(serial_);
    ++serial_;
    Recycle();
    BeginCommandBuffer();
    es_ = EncState();
    vs_consts_dirty_ = ps_consts_dirty_ = true;
}

void Device::Flush() {
    std::lock_guard<std::recursive_mutex> l(mutex_);
    Pool pool;
    Submit(nullptr);
}

void Device::WaitFor(uint64_t serial) {
    if (serial >= serial_) Flush();
    std::unique_lock<std::mutex> l(done_m_);
    done_cv_.wait(l, [&] { return completed_.load() >= serial; });
}

void Device::Recycle() {
    const uint64_t done = completed_.load();
    ring_->Recycle(done);
    for (size_t i = 0; i < retired_buffers_.size();) {
        if (retired_buffers_[i].second <= done) {
            MTL::Buffer* b = retired_buffers_[i].first;
            if (free_buffers_.size() < 256 && b->length() <= (4u << 20)) free_buffers_.emplace(b->length(), b);
            else b->release();
            retired_buffers_[i] = retired_buffers_.back();
            retired_buffers_.pop_back();
        } else {
            ++i;
        }
    }
}

MTL::Buffer* Device::NewBuffer(size_t size) {
    size = (size + 255) & ~size_t(255);
    auto it = free_buffers_.lower_bound(size);
    if (it != free_buffers_.end() && it->first <= size * 2) {
        MTL::Buffer* b = it->second;
        free_buffers_.erase(it);
        return b;
    }
    return mtl_->newBuffer(size, MTL::ResourceStorageModeShared);
}

void Device::RetireBuffer(MTL::Buffer* b, uint64_t serial) {
    if (!b) return;
    std::lock_guard<std::recursive_mutex> l(mutex_);
    if (serial <= completed_.load()) {
        if (free_buffers_.size() < 256 && b->length() <= (4u << 20)) free_buffers_.emplace(b->length(), b);
        else b->release();
        return;
    }
    retired_buffers_.emplace_back(b, serial);
}

void Device::OnResourceDestroyed(const void* p) {
    std::lock_guard<std::recursive_mutex> l(mutex_);
    if (last_vs_ == p) last_vs_ = nullptr;
    if (last_ps_ == p) last_ps_ = nullptr;
    for (size_t i = 0; i < active_occlusion_.size(); ++i)
        if (active_occlusion_[i] == p) { active_occlusion_.erase(active_occlusion_.begin() + long(i)); break; }
}

// ---------------------------------------------------------------------------------------------------------------
// render passes

void Device::BeginPass() {
    Pool pool;
    if (enc_) return;
    if (blit_) { blit_->endEncoding(); blit_->release(); blit_ = nullptr; }
    MTL::RenderPassDescriptor* rp = MTL::RenderPassDescriptor::alloc()->init();
    pass_width_ = pass_height_ = 0;
    pass_samples_ = 1;
    for (int i = 0; i < 4; ++i) {
        pass_color_[i] = MTL::PixelFormatInvalid;
        Surface* s = rt_[i];
        if (!s) continue;
        TexStorage* st = s->storage();
        if (!pass_width_) { pass_width_ = s->width(); pass_height_ = s->height(); }
        if (st->fi->null_rt || !st->tex) continue;
        MTL::Texture* t = s->AttachmentTexture(srgb_write_);
        MTL::RenderPassColorAttachmentDescriptor* a = rp->colorAttachments()->object(NS::UInteger(i));
        a->setTexture(t);
        a->setLevel(s->level());
        a->setSlice(st->type == D3DRTYPE_CUBETEXTURE ? s->face() : 0);
        if (pending_clear_.color[i]) {
            a->setLoadAction(MTL::LoadActionClear);
            a->setClearColor(MTL::ClearColor(pending_clear_.rgba[0], pending_clear_.rgba[1], pending_clear_.rgba[2], pending_clear_.rgba[3]));
        } else {
            a->setLoadAction(MTL::LoadActionLoad);
        }
        a->setStoreAction(MTL::StoreActionStore);
        pass_color_[i] = t->pixelFormat();
        pass_samples_ = UINT(t->sampleCount());
        st->use.serial = serial_;
    }
    pass_depth_ = pass_stencil_ = MTL::PixelFormatInvalid;
    if (ds_ && ds_->storage()->tex) {
        TexStorage* st = ds_->storage();
        if (!pass_width_) { pass_width_ = ds_->width(); pass_height_ = ds_->height(); }
        MTL::RenderPassDepthAttachmentDescriptor* d = rp->depthAttachment();
        d->setTexture(st->tex);
        d->setLoadAction(pending_clear_.depth ? MTL::LoadActionClear : MTL::LoadActionLoad);
        d->setClearDepth(pending_clear_.z);
        d->setStoreAction(MTL::StoreActionStore);
        pass_depth_ = st->tex->pixelFormat();
        pass_samples_ = UINT(st->tex->sampleCount());
        if (st->fi->stencil) {
            MTL::RenderPassStencilAttachmentDescriptor* sa = rp->stencilAttachment();
            sa->setTexture(st->tex);
            sa->setLoadAction(pending_clear_.stencil ? MTL::LoadActionClear : MTL::LoadActionLoad);
            sa->setClearStencil(pending_clear_.s);
            sa->setStoreAction(MTL::StoreActionStore);
            pass_stencil_ = st->tex->pixelFormat();
        }
        st->use.serial = serial_;
    }
    if (!pass_width_) { pass_width_ = pp_.BackBufferWidth; pass_height_ = pp_.BackBufferHeight; }
    bool any_attachment = pass_depth_ != MTL::PixelFormatInvalid;
    for (MTL::PixelFormat f : pass_color_) any_attachment |= f != MTL::PixelFormatInvalid;
    if (!any_attachment) {  // NULL render target, no depth: an attachment-less pass of that size
        rp->setRenderTargetWidth(pass_width_);
        rp->setRenderTargetHeight(pass_height_);
        rp->setDefaultRasterSampleCount(pass_samples_);
    }
    // occlusion queries: every pass gets a visibility buffer, slots handed out as queries begin
    {
        if (vis_bufs_.size() < kVisBufs) {
            vis_bufs_.push_back({mtl_->newBuffer(kVisSlotsPerPass * 8, MTL::ResourceStorageModeShared), 0});
            vis_cur_ = vis_bufs_.size() - 1;
        } else {
            vis_cur_ = (vis_cur_ + 1) % vis_bufs_.size();
        }
        VisBuf& v = vis_bufs_[vis_cur_];
        if (v.serial > CompletedSerial()) WaitFor(v.serial);  // a thousand passes back: practically never
        v.serial = serial_;
        memset(v.buf->contents(), 0, kVisSlotsPerPass * 8);
        vis_used_ = 0;
        rp->setVisibilityResultBuffer(v.buf);
    }
    enc_ = cmd_->renderCommandEncoder(rp);
    enc_->retain();
    rp->release();
    pending_clear_ = PendingClear();
    pass_drawn_ = false;
    es_ = EncState();
    enc_->setFrontFacingWinding(MTL::WindingClockwise);
    enc_->setVertexBuffer(zero_buf_, 0, kVsZeroBuffer);
    vs_consts_dirty_ = ps_consts_dirty_ = true;
    for (Query* q : active_occlusion_) {
        Allocation a = VisibilitySlot();
        q->slots.emplace_back(a.buffer, a.offset);
        enc_->setVisibilityResultMode(MTL::VisibilityResultModeCounting, a.offset);
    }
}

MTL::RenderCommandEncoder* Device::Encoder() {
    if (!enc_) BeginPass();
    return enc_;
}

Allocation Device::VisibilitySlot() {
    if (vis_used_ >= kVisSlotsPerPass) {  // pass is out of slots: next pass
        EndEncoders();
        BeginPass();
    }
    VisBuf& v = vis_bufs_[vis_cur_];
    Allocation a;
    a.buffer = v.buf;
    a.offset = size_t(vis_used_) * 8;
    a.cpu = static_cast<uint8_t*>(v.buf->contents()) + a.offset;
    ++vis_used_;
    return a;
}

void Device::BeginOcclusion(Query* q) {
    active_occlusion_.push_back(q);
    if (enc_) {
        Allocation a = VisibilitySlot();
        q->slots.emplace_back(a.buffer, a.offset);
        enc_->setVisibilityResultMode(MTL::VisibilityResultModeCounting, a.offset);
    }
}

void Device::EndOcclusion(Query* q) {
    for (size_t i = 0; i < active_occlusion_.size(); ++i)
        if (active_occlusion_[i] == q) { active_occlusion_.erase(active_occlusion_.begin() + long(i)); break; }
    if (enc_ && active_occlusion_.empty()) enc_->setVisibilityResultMode(MTL::VisibilityResultModeDisabled, 0);
    q->serial = serial_;
}

// ---------------------------------------------------------------------------------------------------------------
// simple getters / setters

UINT Device::GetAvailableTextureMem() {
    const uint64_t ws = mtl_->recommendedMaxWorkingSetSize();
    return UINT(std::min<uint64_t>(ws ? ws : (2048ull << 20), 0xfff00000ull));
}

HRESULT Device::GetDirect3D(IDirect3D9** out) {
    if (!out) return D3DERR_INVALIDCALL;
    d3d_->AddRef();
    *out = d3d_;
    return D3D_OK;
}

HRESULT Device::GetDeviceCaps(D3DCAPS9* caps) {
    if (!caps) return D3DERR_INVALIDCALL;
    Direct3D9::FillCaps(caps, mtl_);
    return D3D_OK;
}

HRESULT Device::GetDisplayMode(UINT, D3DDISPLAYMODE* m) {
    if (!m) return D3DERR_INVALIDCALL;
    m->Width = pp_.BackBufferWidth;
    m->Height = pp_.BackBufferHeight;
    m->RefreshRate = 60;
    m->Format = D3DFMT_X8R8G8B8;
    return D3D_OK;
}

HRESULT Device::GetCreationParameters(D3DDEVICE_CREATION_PARAMETERS* p) {
    if (!p) return D3DERR_INVALIDCALL;
    p->AdapterOrdinal = 0;
    p->DeviceType = D3DDEVTYPE_HAL;
    p->hFocusWindow = window_;
    p->BehaviorFlags = flags_;
    return D3D_OK;
}

HRESULT Device::GetSwapChain(UINT i, IDirect3DSwapChain9** out) {
    if (!out || i != 0) return D3DERR_INVALIDCALL;
    swapchain_->AddRef();
    *out = swapchain_;
    return D3D_OK;
}

HRESULT Device::GetBackBuffer(UINT sc, UINT i, D3DBACKBUFFER_TYPE, IDirect3DSurface9** out) {
    if (!out || sc != 0 || i != 0) return D3DERR_INVALIDCALL;
    backbuffer_->AddRef();
    *out = backbuffer_;
    return D3D_OK;
}

HRESULT Device::GetRasterStatus(UINT, D3DRASTER_STATUS* s) {
    if (!s) return D3DERR_INVALIDCALL;
    s->InVBlank = FALSE;
    s->ScanLine = 0;
    return D3D_OK;
}

HRESULT Device::Reset(D3DPRESENT_PARAMETERS* pp) {
    if (!pp) return D3DERR_INVALIDCALL;
    std::lock_guard<std::recursive_mutex> l(mutex_);
    Pool pool;
    EndEncoders();
    Submit(nullptr);
    WaitFor(serial_ - 1);
    for (int i = 0; i < 4; ++i) SetRef(rt_[i], static_cast<Surface*>(nullptr));
    SetRef(ds_, static_cast<Surface*>(nullptr));
    ReleaseBackbuffer();
    pp_ = *pp;
    int dw, dh, ww, wh;
    WindowSizes(window_, &dw, &dh, &ww, &wh);
    if (!pp_.BackBufferWidth) pp_.BackBufferWidth = UINT(dw > 0 ? dw : 1280);
    if (!pp_.BackBufferHeight) pp_.BackBufferHeight = UINT(dh > 0 ? dh : 720);
    if (pp_.BackBufferFormat == D3DFMT_UNKNOWN) pp_.BackBufferFormat = D3DFMT_X8R8G8B8;
    if (!pp_.BackBufferCount) pp_.BackBufferCount = 1;
    if (!CreateBackbuffer()) return D3DERR_INVALIDCALL;
    SetDefaultState();
    *pp = pp_;
    Log("reset: %ux%u", pp_.BackBufferWidth, pp_.BackBufferHeight);
    return D3D_OK;
}

namespace { void CamPresent(uint64_t frame_no); }

HRESULT Device::Present(const RECT* src, const RECT* dst, HWND, const RGNDATA*) {
    std::lock_guard<std::recursive_mutex> l(mutex_);
    Pool pool;
    if (capturing_) {
        CaptureLog("present (%u draws)", capture_draw_);
        const bool listed = std::find(capture_frames_.begin(), capture_frames_.end(), frame_no_) != capture_frames_.end();
        if (listed || capture_draw_ >= 20) {
            for (const std::string& line : cap_lines_) Log("%s", line.c_str());
            if (!listed) cap_done_ = true;
        } else {
            cap_dumped_.clear();  // the shaders of a frame that is dropped are written with the next one
        }
        cap_lines_.clear();
    }
    CamPresent(frame_no_);
    struct NextFrame { Device* d; ~NextFrame() { ++d->frame_no_; d->compile_wait_ = {}; d->CaptureFrameStart(); } } next_frame{this};
    EndEncoders();
    int dw, dh, ww, wh;
    WindowSizes(window_, &dw, &dh, &ww, &wh);
    // After a trip to the background SDL can report the window in portrait (430x932) while the landscape-only view
    // and its drawable stay 2796x1290; the dst rectangle would then be scaled by mismatched factors (the picture ended
    // up in a strip at the top right). The window has the drawable's orientation.
    if ((ww > wh) != (dw > dh)) std::swap(ww, wh);
    if (dw > 0 && dh > 0) {
        CGSize cur = layer_->drawableSize();
        if (int(cur.width) != dw || int(cur.height) != dh) layer_->setDrawableSize(CGSize{CGFloat(dw), CGFloat(dh)});
    }
#if TARGET_OS_OSX
    layer_->setDisplaySyncEnabled(pp_.PresentationInterval != D3DPRESENT_INTERVAL_IMMEDIATE);
#endif
    CA::MetalDrawable* drawable = dw > 0 && dh > 0 ? layer_->nextDrawable() : nullptr;
    if (drawable) {
        TexStorage* bb = backbuffer_->storage();
        MTL::Texture* src_tex = bb->tex;
        if (src_tex->sampleCount() > 1) src_tex = nullptr;  // resolved below
        MTL::Region sr(0, 0, 0, bb->width, bb->height, 1);
        if (src) sr = MTL::Region(NS::UInteger(src->left), NS::UInteger(src->top), 0, NS::UInteger(src->right - src->left), NS::UInteger(src->bottom - src->top), 1);
        MTL::Region drg(0, 0, 0, NS::UInteger(dw), NS::UInteger(dh), 1);
        if (dst && ww > 0 && wh > 0) {
            const double sx = double(dw) / ww, sy = double(dh) / wh;
            drg = MTL::Region(NS::UInteger(std::max(0.0, dst->left * sx)), NS::UInteger(std::max(0.0, dst->top * sy)), 0,
                              NS::UInteger((dst->right - dst->left) * sx), NS::UInteger((dst->bottom - dst->top) * sy), 1);
        }
        if (!src_tex) {
            // multisampled backbuffer: resolve into a temporary
            MTL::TextureDescriptor* td = MTL::TextureDescriptor::texture2DDescriptor(bb->tex->pixelFormat(), bb->width, bb->height, false);
            td->setStorageMode(MTL::StorageModePrivate);
            td->setUsage(MTL::TextureUsageShaderRead | MTL::TextureUsageRenderTarget);
            MTL::Texture* tmp = mtl_->newTexture(td);
            MTL::RenderPassDescriptor* rp = MTL::RenderPassDescriptor::alloc()->init();
            rp->colorAttachments()->object(0)->setTexture(bb->tex);
            rp->colorAttachments()->object(0)->setLoadAction(MTL::LoadActionLoad);
            rp->colorAttachments()->object(0)->setStoreAction(MTL::StoreActionMultisampleResolve);
            rp->colorAttachments()->object(0)->setResolveTexture(tmp);
            MTL::RenderCommandEncoder* e = cmd_->renderCommandEncoder(rp);
            e->endEncoding();
            rp->release();
            src_tex = tmp;
            tmp->autorelease();
        }
        MTL::Texture* view = src_tex;
        if (bb->fi->swizzle) view = bb->sample_view;  // X8R8G8B8: alpha 1
        BlitQuad(view, sr, drawable->texture(), 0, 0, drg, true, drawable);
        bb->use.serial = serial_;
    }
    Submit(drawable);
    // at most two frames queued on the GPU
    if (serial_ > 3) {
        std::unique_lock<std::mutex> lk(done_m_);
        done_cv_.wait(lk, [&] { return completed_.load() + 2 >= serial_ - 1; });
    }
    return D3D_OK;
}

// ---------------------------------------------------------------------------------------------------------------
// resource creation

// A failed resource creation is logged (first 64): the game usually goes on with a null object and crashes later.
static HRESULT CreateFailed(const char* fn, int line, HRESULT hr, const char* fmt, ...) {
    static std::atomic<int> count{0};
    if (count.fetch_add(1) < 64) {
        char buf[256];
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(buf, sizeof(buf), fmt, ap);
        va_end(ap);
        Log("%s failed (line %d, hr %#x): %s", fn, line, unsigned(hr), buf);
    }
    return hr;
}

HRESULT Device::CreateTexture(UINT w, UINT h, UINT levels, DWORD usage, D3DFORMAT fmt, D3DPOOL pool, IDirect3DTexture9** out, HANDLE*) {
    if (!out || !w || !h) return CreateFailed(__func__, __LINE__, D3DERR_INVALIDCALL, "%ux%u lv %u usage %#x fmt %d pool %d", w, h, levels, unsigned(usage), int(fmt), int(pool));
    *out = nullptr;
    std::lock_guard<std::recursive_mutex> l(mutex_);
    Pool p;
    const FormatInfo* fi = GetFormat(fmt);
    if (!fi || (fi->block > 1 && !bc_) || fi->null_rt) return CreateFailed(__func__, __LINE__, D3DERR_INVALIDCALL, "%ux%u lv %u usage %#x fmt %d pool %d", w, h, levels, unsigned(usage), int(fmt), int(pool));
    if ((usage & D3DUSAGE_RENDERTARGET) && (!fi->renderable || fi->depth)) return CreateFailed(__func__, __LINE__, D3DERR_INVALIDCALL, "%ux%u lv %u usage %#x fmt %d pool %d", w, h, levels, unsigned(usage), int(fmt), int(pool));
    auto st = std::make_shared<TexStorage>(this, D3DRTYPE_TEXTURE, w, h, 1, levels, usage, fmt, pool, D3DMULTISAMPLE_NONE, true);
    if (!st->ok()) return CreateFailed(__func__, __LINE__, D3DERR_OUTOFVIDEOMEMORY, "%ux%u lv %u usage %#x fmt %d pool %d", w, h, levels, unsigned(usage), int(fmt), int(pool));
    *out = new Texture(this, st);
    return D3D_OK;
}

HRESULT Device::CreateVolumeTexture(UINT w, UINT h, UINT d, UINT levels, DWORD usage, D3DFORMAT fmt, D3DPOOL pool, IDirect3DVolumeTexture9** out, HANDLE*) {
    if (!out || !w || !h || !d) return CreateFailed(__func__, __LINE__, D3DERR_INVALIDCALL, "%ux%ux%u fmt %d", w, h, d, int(fmt));
    *out = nullptr;
    std::lock_guard<std::recursive_mutex> l(mutex_);
    Pool p;
    const FormatInfo* fi = GetFormat(fmt);
    if (!fi || (fi->block > 1 && !bc_) || fi->depth || fi->null_rt) return CreateFailed(__func__, __LINE__, D3DERR_INVALIDCALL, "%ux%ux%u fmt %d", w, h, d, int(fmt));
    auto st = std::make_shared<TexStorage>(this, D3DRTYPE_VOLUMETEXTURE, w, h, d, levels, usage & ~D3DUSAGE_RENDERTARGET, fmt, pool, D3DMULTISAMPLE_NONE, true);
    if (!st->ok()) return CreateFailed(__func__, __LINE__, D3DERR_OUTOFVIDEOMEMORY, "%ux%ux%u fmt %d", w, h, d, int(fmt));
    *out = new VolumeTexture(this, st);
    return D3D_OK;
}

HRESULT Device::CreateCubeTexture(UINT edge, UINT levels, DWORD usage, D3DFORMAT fmt, D3DPOOL pool, IDirect3DCubeTexture9** out, HANDLE*) {
    if (!out || !edge) return CreateFailed(__func__, __LINE__, D3DERR_INVALIDCALL, "%u usage %#x fmt %d", edge, unsigned(usage), int(fmt));
    *out = nullptr;
    std::lock_guard<std::recursive_mutex> l(mutex_);
    Pool p;
    const FormatInfo* fi = GetFormat(fmt);
    if (!fi || (fi->block > 1 && !bc_) || fi->depth || fi->null_rt) return CreateFailed(__func__, __LINE__, D3DERR_INVALIDCALL, "%u usage %#x fmt %d", edge, unsigned(usage), int(fmt));
    if ((usage & D3DUSAGE_RENDERTARGET) && !fi->renderable) return CreateFailed(__func__, __LINE__, D3DERR_INVALIDCALL, "%u usage %#x fmt %d", edge, unsigned(usage), int(fmt));
    auto st = std::make_shared<TexStorage>(this, D3DRTYPE_CUBETEXTURE, edge, edge, 1, levels, usage, fmt, pool, D3DMULTISAMPLE_NONE, true);
    if (!st->ok()) return CreateFailed(__func__, __LINE__, D3DERR_OUTOFVIDEOMEMORY, "%u usage %#x fmt %d", edge, unsigned(usage), int(fmt));
    *out = new CubeTexture(this, st);
    return D3D_OK;
}

HRESULT Device::CreateVertexBuffer(UINT len, DWORD usage, DWORD fvf, D3DPOOL pool, IDirect3DVertexBuffer9** out, HANDLE*) {
    if (!out || !len) return CreateFailed(__func__, __LINE__, D3DERR_INVALIDCALL, "len %u", len);
    std::lock_guard<std::recursive_mutex> l(mutex_);
    Pool p;
    *out = new VertexBuffer(this, len, usage, fvf, pool);
    return D3D_OK;
}

HRESULT Device::CreateIndexBuffer(UINT len, DWORD usage, D3DFORMAT fmt, D3DPOOL pool, IDirect3DIndexBuffer9** out, HANDLE*) {
    if (!out || !len || (fmt != D3DFMT_INDEX16 && fmt != D3DFMT_INDEX32)) return CreateFailed(__func__, __LINE__, D3DERR_INVALIDCALL, "len %u fmt %d", len, int(fmt));
    std::lock_guard<std::recursive_mutex> l(mutex_);
    Pool p;
    *out = new IndexBuffer(this, len, usage, fmt, pool);
    return D3D_OK;
}

HRESULT Device::CreateRenderTarget(UINT w, UINT h, D3DFORMAT fmt, D3DMULTISAMPLE_TYPE ms, DWORD, WINBOOL lockable, IDirect3DSurface9** out, HANDLE*) {
    if (!out || !w || !h) return CreateFailed(__func__, __LINE__, D3DERR_INVALIDCALL, "%ux%u fmt %d ms %d", w, h, int(fmt), int(ms));
    *out = nullptr;
    std::lock_guard<std::recursive_mutex> l(mutex_);
    Pool p;
    const FormatInfo* fi = GetFormat(fmt);
    if (!fi || !fi->renderable || fi->depth) return CreateFailed(__func__, __LINE__, D3DERR_INVALIDCALL, "%ux%u fmt %d ms %d", w, h, int(fmt), int(ms));
    auto st = std::make_shared<TexStorage>(this, D3DRTYPE_SURFACE, w, h, 1, 1, D3DUSAGE_RENDERTARGET, fmt, D3DPOOL_DEFAULT, ms, lockable != 0);
    if (!st->ok()) return CreateFailed(__func__, __LINE__, D3DERR_OUTOFVIDEOMEMORY, "%ux%u fmt %d ms %d", w, h, int(fmt), int(ms));
    *out = new Surface(this, st);
    return D3D_OK;
}

HRESULT Device::CreateDepthStencilSurface(UINT w, UINT h, D3DFORMAT fmt, D3DMULTISAMPLE_TYPE ms, DWORD, WINBOOL, IDirect3DSurface9** out, HANDLE*) {
    if (!out || !w || !h) return CreateFailed(__func__, __LINE__, D3DERR_INVALIDCALL, "%ux%u fmt %d ms %d", w, h, int(fmt), int(ms));
    *out = nullptr;
    std::lock_guard<std::recursive_mutex> l(mutex_);
    Pool p;
    const FormatInfo* fi = GetFormat(fmt);
    if (!fi || !fi->depth) return CreateFailed(__func__, __LINE__, D3DERR_INVALIDCALL, "%ux%u fmt %d ms %d", w, h, int(fmt), int(ms));
    auto st = std::make_shared<TexStorage>(this, D3DRTYPE_SURFACE, w, h, 1, 1, D3DUSAGE_DEPTHSTENCIL, fmt, D3DPOOL_DEFAULT, ms, false);
    if (!st->ok()) return CreateFailed(__func__, __LINE__, D3DERR_OUTOFVIDEOMEMORY, "%ux%u fmt %d ms %d", w, h, int(fmt), int(ms));
    *out = new Surface(this, st);
    return D3D_OK;
}

HRESULT Device::CreateOffscreenPlainSurface(UINT w, UINT h, D3DFORMAT fmt, D3DPOOL pool, IDirect3DSurface9** out, HANDLE*) {
    if (!out || !w || !h) return CreateFailed(__func__, __LINE__, D3DERR_INVALIDCALL, "%ux%u fmt %d pool %d", w, h, int(fmt), int(pool));
    *out = nullptr;
    std::lock_guard<std::recursive_mutex> l(mutex_);
    Pool p;
    const FormatInfo* fi = GetFormat(fmt);
    if (!fi || fi->null_rt) return CreateFailed(__func__, __LINE__, D3DERR_INVALIDCALL, "%ux%u fmt %d pool %d", w, h, int(fmt), int(pool));
    if (fi->block > 1 && !bc_ && pool == D3DPOOL_DEFAULT) return CreateFailed(__func__, __LINE__, D3DERR_INVALIDCALL, "%ux%u fmt %d pool %d", w, h, int(fmt), int(pool));
    auto st = std::make_shared<TexStorage>(this, D3DRTYPE_SURFACE, w, h, 1, 1, 0, fmt, pool, D3DMULTISAMPLE_NONE, true);
    if (!st->ok()) return CreateFailed(__func__, __LINE__, D3DERR_OUTOFVIDEOMEMORY, "%ux%u fmt %d pool %d", w, h, int(fmt), int(pool));
    *out = new Surface(this, st);
    return D3D_OK;
}

HRESULT Device::CreateVertexDeclaration(const D3DVERTEXELEMENT9* elems, IDirect3DVertexDeclaration9** out) {
    if (!out || !elems) return D3DERR_INVALIDCALL;
    *out = new VertexDecl(this, elems);
    return D3D_OK;
}

HRESULT Device::CreateVertexShader(const DWORD* code, IDirect3DVertexShader9** out) {
    if (!out || !code) return D3DERR_INVALIDCALL;
    const size_t len = ShaderLength(reinterpret_cast<const uint32_t*>(code), 1u << 20);
    ShaderInfo info = ParseShader(reinterpret_cast<const uint32_t*>(code), len ? len : 1);
    if (!info.valid || info.pixel) { Log("CreateVertexShader: %s", info.error.c_str()); return D3DERR_INVALIDCALL; }
    std::lock_guard<std::recursive_mutex> l(mutex_);
    auto* s = new VertexShader(this, std::move(info));
    s->id = next_shader_id_++;
    *out = s;
    return D3D_OK;
}

HRESULT Device::CreatePixelShader(const DWORD* code, IDirect3DPixelShader9** out) {
    if (!out || !code) return D3DERR_INVALIDCALL;
    const size_t len = ShaderLength(reinterpret_cast<const uint32_t*>(code), 1u << 20);
    ShaderInfo info = ParseShader(reinterpret_cast<const uint32_t*>(code), len ? len : 1);
    if (!info.valid || !info.pixel) { Log("CreatePixelShader: %s", info.error.c_str()); return D3DERR_INVALIDCALL; }
    std::lock_guard<std::recursive_mutex> l(mutex_);
    auto* s = new PixelShader(this, std::move(info));
    s->id = next_shader_id_++;
    *out = s;
    return D3D_OK;
}

HRESULT Device::CreateQuery(D3DQUERYTYPE t, IDirect3DQuery9** out) {
    switch (t) {
        case D3DQUERYTYPE_EVENT: case D3DQUERYTYPE_OCCLUSION: case D3DQUERYTYPE_TIMESTAMP: case D3DQUERYTYPE_TIMESTAMPDISJOINT:
        case D3DQUERYTYPE_TIMESTAMPFREQ:
            break;
        default:
            return D3DERR_NOTAVAILABLE;
    }
    if (!out) return D3D_OK;  // support check
    *out = new Query(this, t);
    return D3D_OK;
}

// ---------------------------------------------------------------------------------------------------------------
// state

void Device::Mark(const std::function<void(StateMask&)>& f) {
    if (recording_) f(recording_->mask);
}

#define TARGET (recording_ ? recording_->state : st_)

HRESULT Device::SetRenderTarget(DWORD i, IDirect3DSurface9* s) {
    if (capturing_) CaptureLog("SetRenderTarget %lu %s", (unsigned long)i, DescribeSurface(s).c_str());

    if (i >= 4 || (i == 0 && !s)) return D3DERR_INVALIDCALL;
    std::lock_guard<std::recursive_mutex> l(mutex_);
    Surface* surf = static_cast<Surface*>(s);
    if (surf && !(surf->storage()->usage & D3DUSAGE_RENDERTARGET)) return D3DERR_INVALIDCALL;
    if (rt_[i] != surf) {
        EndEncoders();
        SetRef(rt_[i], surf);
    }
    if (i == 0) {
        st_.vp = {0, 0, surf->width(), surf->height(), 0.0f, 1.0f};
        st_.scissor = {0, 0, LONG(surf->width()), LONG(surf->height())};
    }
    return D3D_OK;
}

HRESULT Device::GetRenderTarget(DWORD i, IDirect3DSurface9** out) {
    if (i >= 4 || !out) return D3DERR_INVALIDCALL;
    *out = rt_[i];
    if (!rt_[i]) return D3DERR_NOTFOUND;
    rt_[i]->AddRef();
    return D3D_OK;
}

HRESULT Device::SetDepthStencilSurface(IDirect3DSurface9* s) {
    if (capturing_) CaptureLog("SetDepthStencilSurface %s", DescribeSurface(s).c_str());

    std::lock_guard<std::recursive_mutex> l(mutex_);
    Surface* surf = static_cast<Surface*>(s);
    if (ds_ != surf) {
        EndEncoders();
        SetRef(ds_, surf);
    }
    return D3D_OK;
}

HRESULT Device::GetDepthStencilSurface(IDirect3DSurface9** out) {
    if (!out) return D3DERR_INVALIDCALL;
    *out = ds_;
    if (!ds_) return D3DERR_NOTFOUND;
    ds_->AddRef();
    return D3D_OK;
}

HRESULT Device::SetTransform(D3DTRANSFORMSTATETYPE t, const D3DMATRIX* m) {
    if (!m) return D3DERR_INVALIDCALL;
    State& s = TARGET;
    if (t == D3DTS_VIEW) { s.view = *m; Mark([](StateMask& k) { k.view = true; }); }
    else if (t == D3DTS_PROJECTION) { s.proj = *m; Mark([](StateMask& k) { k.proj = true; }); }
    else if (t == D3DTS_WORLD) { s.world = *m; Mark([](StateMask& k) { k.world = true; }); }
    else if (t >= D3DTS_TEXTURE0 && t <= D3DTS_TEXTURE7) {
        const int i = int(t - D3DTS_TEXTURE0);
        s.texm[i] = *m;
        Mark([i](StateMask& k) { k.texm[size_t(i)] = true; });
    }
    return D3D_OK;
}

HRESULT Device::GetTransform(D3DTRANSFORMSTATETYPE t, D3DMATRIX* m) {
    if (!m) return D3DERR_INVALIDCALL;
    if (t == D3DTS_VIEW) *m = st_.view;
    else if (t == D3DTS_PROJECTION) *m = st_.proj;
    else if (t == D3DTS_WORLD) *m = st_.world;
    else if (t >= D3DTS_TEXTURE0 && t <= D3DTS_TEXTURE7) *m = st_.texm[t - D3DTS_TEXTURE0];
    else { memset(m, 0, sizeof *m); m->_11 = m->_22 = m->_33 = m->_44 = 1.0f; }
    return D3D_OK;
}

HRESULT Device::MultiplyTransform(D3DTRANSFORMSTATETYPE t, const D3DMATRIX* m) {
    if (!m) return D3DERR_INVALIDCALL;
    D3DMATRIX a;
    GetTransform(t, &a);
    D3DMATRIX r;
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j) {
            float v = 0;
            for (int k = 0; k < 4; ++k) v += a.m[i][k] * m->m[k][j];
            r.m[i][j] = v;
        }
    return SetTransform(t, &r);
}

HRESULT Device::SetViewport(const D3DVIEWPORT9* vp) {
    if (!vp) return D3DERR_INVALIDCALL;
    TARGET.vp = *vp;
    Mark([](StateMask& k) { k.vp = true; });
    return D3D_OK;
}

HRESULT Device::SetMaterial(const D3DMATERIAL9* m) {
    if (!m) return D3DERR_INVALIDCALL;
    TARGET.material = *m;
    Mark([](StateMask& k) { k.material = true; });
    return D3D_OK;
}

HRESULT Device::SetLight(DWORD i, const D3DLIGHT9* l) {
    if (!l) return D3DERR_INVALIDCALL;
    if (i < 8) lights_[i].light = *l;
    return D3D_OK;
}
HRESULT Device::GetLight(DWORD i, D3DLIGHT9* l) {
    if (!l || i >= 8) return D3DERR_INVALIDCALL;
    *l = lights_[i].light;
    return D3D_OK;
}
HRESULT Device::LightEnable(DWORD i, WINBOOL e) {
    if (i < 8) lights_[i].enabled = e != 0;
    return D3D_OK;
}
HRESULT Device::GetLightEnable(DWORD i, WINBOOL* e) {
    if (!e || i >= 8) return D3DERR_INVALIDCALL;
    *e = lights_[i].enabled ? 128 : 0;
    return D3D_OK;
}

HRESULT Device::SetClipPlane(DWORD i, const float* p) {
    if (i >= 6 || !p) return D3DERR_INVALIDCALL;
    memcpy(TARGET.clip[i], p, 16);
    Mark([i](StateMask& k) { k.clip[i] = true; });
    vs_consts_dirty_ = true;
    return D3D_OK;
}
HRESULT Device::GetClipPlane(DWORD i, float* p) {
    if (i >= 6 || !p) return D3DERR_INVALIDCALL;
    memcpy(p, st_.clip[i], 16);
    return D3D_OK;
}

HRESULT Device::SetRenderState(D3DRENDERSTATETYPE s, DWORD v) {
    if (unsigned(s) >= 256) return D3DERR_INVALIDCALL;
    std::lock_guard<std::recursive_mutex> l(mutex_);
    if (recording_) {
        recording_->state.rs[s] = v;
        recording_->mask.rs[s] = true;
        return D3D_OK;
    }
    if (s == D3DRS_SRGBWRITEENABLE && bool(v) != srgb_write_) {
        EndEncoders();
        srgb_write_ = v != 0;
    }
    st_.rs[s] = v;
    if (s == D3DRS_CLIPPLANEENABLE || s == D3DRS_POINTSIZE || s == D3DRS_POINTSIZE_MIN || s == D3DRS_POINTSIZE_MAX) vs_consts_dirty_ = true;
    if (s == D3DRS_ALPHAREF || s == D3DRS_FOGCOLOR || s == D3DRS_FOGSTART || s == D3DRS_FOGEND || s == D3DRS_FOGDENSITY ||
        s == D3DRS_TEXTUREFACTOR)
        ps_consts_dirty_ = true;
    return D3D_OK;
}

HRESULT Device::GetRenderState(D3DRENDERSTATETYPE s, DWORD* v) {
    if (!v || unsigned(s) >= 256) return D3DERR_INVALIDCALL;
    *v = st_.rs[s];
    return D3D_OK;
}

HRESULT Device::SetTexture(DWORD stage, IDirect3DBaseTexture9* t) {
    const int i = SamplerIndex(stage);
    if (i < 0 || i >= kSamplers) return D3DERR_INVALIDCALL;
    std::lock_guard<std::recursive_mutex> l(mutex_);
    if (recording_) {
        SetRef(recording_->state.tex[i], t);
        recording_->mask.tex[size_t(i)] = true;
        return D3D_OK;
    }
    SetRef(st_.tex[i], t);
    return D3D_OK;
}

HRESULT Device::GetTexture(DWORD stage, IDirect3DBaseTexture9** out) {
    const int i = SamplerIndex(stage);
    if (!out || i < 0 || i >= kSamplers) return D3DERR_INVALIDCALL;
    *out = st_.tex[i];
    if (*out) (*out)->AddRef();
    return D3D_OK;
}

HRESULT Device::SetTextureStageState(DWORD stage, D3DTEXTURESTAGESTATETYPE t, DWORD v) {
    if (stage >= 8 || unsigned(t) >= 33) return D3DERR_INVALIDCALL;
    TARGET.tss[stage][t] = v;
    Mark([stage, t](StateMask& k) { k.tss[stage * 33 + t] = true; });
    if (!recording_) ps_consts_dirty_ = true;
    return D3D_OK;
}

HRESULT Device::GetTextureStageState(DWORD stage, D3DTEXTURESTAGESTATETYPE t, DWORD* v) {
    if (!v || stage >= 8 || unsigned(t) >= 33) return D3DERR_INVALIDCALL;
    *v = st_.tss[stage][t];
    return D3D_OK;
}

HRESULT Device::SetSamplerState(DWORD s, D3DSAMPLERSTATETYPE t, DWORD v) {
    const int i = SamplerIndex(s);
    if (i < 0 || i >= kSamplers || unsigned(t) >= 14) return D3DERR_INVALIDCALL;
    TARGET.ss[i][t] = v;
    Mark([i, t](StateMask& k) { k.ss[size_t(i) * 14 + t] = true; });
    if (!recording_ && t == D3DSAMP_MIPMAPLODBIAS) ps_consts_dirty_ = true;
    return D3D_OK;
}

HRESULT Device::GetSamplerState(DWORD s, D3DSAMPLERSTATETYPE t, DWORD* v) {
    const int i = SamplerIndex(s);
    if (!v || i < 0 || i >= kSamplers || unsigned(t) >= 14) return D3DERR_INVALIDCALL;
    *v = st_.ss[i][t];
    return D3D_OK;
}

HRESULT Device::SetScissorRect(const RECT* r) {
    if (!r) return D3DERR_INVALIDCALL;
    TARGET.scissor = *r;
    Mark([](StateMask& k) { k.scissor = true; });
    return D3D_OK;
}

HRESULT Device::SetVertexDeclaration(IDirect3DVertexDeclaration9* d) {
    std::lock_guard<std::recursive_mutex> l(mutex_);
    VertexDecl* vd = static_cast<VertexDecl*>(d);
    SetRef(TARGET.decl, vd);
    Mark([](StateMask& k) { k.decl = true; });
    return D3D_OK;
}

HRESULT Device::GetVertexDeclaration(IDirect3DVertexDeclaration9** out) {
    if (!out) return D3DERR_INVALIDCALL;
    *out = st_.decl;
    if (st_.decl) st_.decl->AddRef();
    return D3D_OK;
}

HRESULT Device::SetFVF(DWORD fvf) {
    std::lock_guard<std::recursive_mutex> l(mutex_);
    State& s = TARGET;
    s.fvf = fvf;
    Mark([](StateMask& k) { k.fvf = true; k.decl = true; });
    if (fvf) SetRef(s.decl, DeclForFvf(fvf));
    return D3D_OK;
}

HRESULT Device::SetVertexShader(IDirect3DVertexShader9* s) {
    std::lock_guard<std::recursive_mutex> l(mutex_);
    SetRef(TARGET.vs, static_cast<VertexShader*>(s));
    Mark([](StateMask& k) { k.vs = true; });
    if (!recording_) vs_consts_dirty_ = true;
    return D3D_OK;
}

HRESULT Device::GetVertexShader(IDirect3DVertexShader9** out) {
    if (!out) return D3DERR_INVALIDCALL;
    *out = st_.vs;
    if (st_.vs) st_.vs->AddRef();
    return D3D_OK;
}

HRESULT Device::SetPixelShader(IDirect3DPixelShader9* s) {
    std::lock_guard<std::recursive_mutex> l(mutex_);
    SetRef(TARGET.ps, static_cast<PixelShader*>(s));
    Mark([](StateMask& k) { k.ps = true; });
    if (!recording_) ps_consts_dirty_ = true;
    return D3D_OK;
}

HRESULT Device::GetPixelShader(IDirect3DPixelShader9** out) {
    if (!out) return D3DERR_INVALIDCALL;
    *out = st_.ps;
    if (st_.ps) st_.ps->AddRef();
    return D3D_OK;
}

extern "C" void M2CamBlipDump(uint64_t) __attribute__((weak));
extern "C" void M2CamFrame(const float* fwd) __attribute__((weak));
// Camera jump probe: the first matrix (4+ registers) written to each vertex shader register in a frame is kept for
// four frames. A one-frame blip (as the camera jumps look in videos) is a frame whose matrix differs from the frames
// before and after it while those agree, and that is not a ping-pong (the frame before that matching it: two objects
// taking turns at the register). Each 600 frames the registers that blipped are listed; the first blips of each
// register are written out with the frame times.
namespace {
struct CamFrame {
    float m[256][16];
    uint16_t writes[256];
    bool have[256];
    double t;
};
CamFrame g_cam[4];
int g_cam_cur = 0;
uint32_t g_cam_frames = 0, g_cam_total = 0;
uint16_t g_cam_reg_blips[256], g_cam_reg_logged[256];

void CamNote(UINT r, const float* d, UINT n) {
    if (n < 4 || r >= 256) return;
    CamFrame& f = g_cam[g_cam_cur];
    if (f.writes[r] < 0xffff) ++f.writes[r];
    if (f.have[r]) return;
    f.have[r] = true;
    memcpy(f.m[r], d, 64);
}

float CamDist(const float* a, const float* b) {
    float d = 0;
    for (int i = 0; i < 16; ++i) d += std::fabs(a[i] - b[i]);
    return d;
}

void CamPresent(uint64_t frame_no) {
    const double now = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
    CamFrame& cur = g_cam[g_cam_cur];
    cur.t = now;
    CamFrame& mid = g_cam[(g_cam_cur + 3) % 4];
    CamFrame& old = g_cam[(g_cam_cur + 2) % 4];
    CamFrame& older = g_cam[(g_cam_cur + 1) % 4];
    if (M2CamFrame) {  // the view's forward: c0's fourth row, when c0 holds a perspective view-projection
        const float* m = cur.m[0];
        const float n = std::sqrt(m[12] * m[12] + m[13] * m[13] + m[14] * m[14]);
        const bool ok = cur.have[0] && n > 0.98f && n < 1.02f && std::fabs(m[11] + 0.1f) < 0.05f;
        float f[3] = {m[12] / (n > 0 ? n : 1), m[13] / (n > 0 ? n : 1), m[14] / (n > 0 ? n : 1)};
        M2CamFrame(ok ? f : nullptr);
    }
    if (++g_cam_frames > 4) {
        for (int r = 0; r < 256; ++r) {
            if (!(cur.have[r] && mid.have[r] && old.have[r] && older.have[r])) continue;
            float mag = 0;
            for (int i = 0; i < 16; ++i) mag += std::fabs(old.m[r][i]);
            const float d02 = CamDist(old.m[r], cur.m[r]), d01 = CamDist(old.m[r], mid.m[r]), d12 = CamDist(mid.m[r], cur.m[r]);
            const float lim = 4 * d02 + 0.02f * mag;
            if (!(d01 > lim && d12 > lim)) continue;
            if (CamDist(older.m[r], mid.m[r]) < lim) continue;  // ping-pong between two matrices
            ++g_cam_total;
            if ((r == 0 || r == 100) && M2CamBlipDump) M2CamBlipDump(frame_no);
            if (g_cam_reg_blips[r] < 0xffff) ++g_cam_reg_blips[r];
            if (g_cam_reg_logged[r] >= 4) continue;
            ++g_cam_reg_logged[r];
            const float* a = old.m[r]; const float* b = mid.m[r]; const float* c = cur.m[r];
            Log("cam blip: frame %llu c%d (writes %u/%u/%u), frame times %.1f / %.1f ms; d %.3f vs %.3f (mag %.2f)",
                (unsigned long long)frame_no - 1, r, old.writes[r], mid.writes[r], cur.writes[r],
                (mid.t - old.t) * 1000, (cur.t - mid.t) * 1000, d01, d02, mag);
            for (int row = 0; row < 4; ++row)
                Log("  r%d: %9.4f %9.4f %9.4f %9.4f | %9.4f %9.4f %9.4f %9.4f | %9.4f %9.4f %9.4f %9.4f", row,
                    a[row * 4], a[row * 4 + 1], a[row * 4 + 2], a[row * 4 + 3], b[row * 4], b[row * 4 + 1], b[row * 4 + 2],
                    b[row * 4 + 3], c[row * 4], c[row * 4 + 1], c[row * 4 + 2], c[row * 4 + 3]);
        }
        if (g_cam_frames % 600 == 0) {
            char buf[512];
            int n = 0;
            for (int r = 0; r < 256 && n < 480; ++r)
                if (g_cam_reg_blips[r]) n += snprintf(buf + n, sizeof buf - n, " c%d:%u", r, g_cam_reg_blips[r]);
            buf[n] = 0;
            Log("cam: last 600 frames: %u one-frame matrix blips%s", g_cam_total, buf);
            g_cam_total = 0;
            memset(g_cam_reg_blips, 0, sizeof g_cam_reg_blips);
        }
    }
    g_cam_cur = (g_cam_cur + 1) % 4;
    CamFrame& next = g_cam[g_cam_cur];
    memset(next.have, 0, sizeof next.have);
    memset(next.writes, 0, sizeof next.writes);
}
}  // namespace

#define CONST_SETTER(Name, arr, T, max, dirty, maskf)                                         \
    HRESULT Device::Set##Name(UINT r, const T* d, UINT n) {                                    \
        if (!d || r + n > max) return D3DERR_INVALIDCALL;                                      \
        State& s = TARGET;                                                                     \
        memcpy(&s.arr[r], d, sizeof(s.arr[0]) * n);                                            \
        if (recording_) for (UINT i = 0; i < n; ++i) recording_->mask.maskf[r + i] = true;     \
        else dirty = true;                                                                     \
        return D3D_OK;                                                                         \
    }                                                                                          \
    HRESULT Device::Get##Name(UINT r, T* d, UINT n) {                                          \
        if (!d || r + n > max) return D3DERR_INVALIDCALL;                                      \
        memcpy(d, &st_.arr[r], sizeof(st_.arr[0]) * n);                                        \
        return D3D_OK;                                                                         \
    }

CONST_SETTER(VertexShaderConstantF_, vsc, float, 256, vs_consts_dirty_, vsc)
HRESULT Device::SetVertexShaderConstantF(UINT r, const float* d, UINT n) {
    const HRESULT h = SetVertexShaderConstantF_(r, d, n);
    if (h == D3D_OK && !recording_) CamNote(r, d, n);
    return h;
}
HRESULT Device::GetVertexShaderConstantF(UINT r, float* d, UINT n) { return GetVertexShaderConstantF_(r, d, n); }
CONST_SETTER(VertexShaderConstantI, vsi, int, 16, vs_consts_dirty_, vsi)
CONST_SETTER(VertexShaderConstantB, vsb, WINBOOL, 16, vs_consts_dirty_, vsb)
CONST_SETTER(PixelShaderConstantF, psc, float, 224, ps_consts_dirty_, psc)
CONST_SETTER(PixelShaderConstantI, psi, int, 16, ps_consts_dirty_, psi)
CONST_SETTER(PixelShaderConstantB, psb, WINBOOL, 16, ps_consts_dirty_, psb)

HRESULT Device::SetStreamSource(UINT i, IDirect3DVertexBuffer9* vb, UINT offset, UINT stride) {
    if (i >= 16) return D3DERR_INVALIDCALL;
    std::lock_guard<std::recursive_mutex> l(mutex_);
    State& s = TARGET;
    SetRef(s.streams[i].vb, static_cast<VertexBuffer*>(vb));
    s.streams[i].offset = offset;
    s.streams[i].stride = stride;
    Mark([i](StateMask& k) { k.streams[i] = true; });
    return D3D_OK;
}

HRESULT Device::GetStreamSource(UINT i, IDirect3DVertexBuffer9** vb, UINT* offset, UINT* stride) {
    if (i >= 16 || !vb || !offset || !stride) return D3DERR_INVALIDCALL;
    *vb = st_.streams[i].vb;
    if (*vb) (*vb)->AddRef();
    *offset = st_.streams[i].offset;
    *stride = st_.streams[i].stride;
    return D3D_OK;
}

HRESULT Device::SetStreamSourceFreq(UINT i, UINT div) {
    if (i >= 16) return D3DERR_INVALIDCALL;
    TARGET.streams[i].freq = div;
    Mark([i](StateMask& k) { k.freq[i] = true; });
    return D3D_OK;
}

HRESULT Device::GetStreamSourceFreq(UINT i, UINT* div) {
    if (i >= 16 || !div) return D3DERR_INVALIDCALL;
    *div = st_.streams[i].freq;
    return D3D_OK;
}

HRESULT Device::SetIndices(IDirect3DIndexBuffer9* ib) {
    std::lock_guard<std::recursive_mutex> l(mutex_);
    SetRef(TARGET.ib, static_cast<IndexBuffer*>(ib));
    Mark([](StateMask& k) { k.ib = true; });
    return D3D_OK;
}

HRESULT Device::GetIndices(IDirect3DIndexBuffer9** out) {
    if (!out) return D3DERR_INVALIDCALL;
    *out = st_.ib;
    if (st_.ib) st_.ib->AddRef();
    return D3D_OK;
}

#undef TARGET

// ---- state blocks ----

HRESULT Device::CreateStateBlock(D3DSTATEBLOCKTYPE t, IDirect3DStateBlock9** out) {
    if (!out) return D3DERR_INVALIDCALL;
    std::lock_guard<std::recursive_mutex> l(mutex_);
    auto* sb = new StateBlock(this);
    StateMask& m = sb->mask;
    if (t == D3DSBT_ALL) {
        m.All();
    } else if (t == D3DSBT_PIXELSTATE) {
        static const D3DRENDERSTATETYPE prs[] = {
            D3DRS_ZENABLE, D3DRS_FILLMODE, D3DRS_SHADEMODE, D3DRS_ZWRITEENABLE, D3DRS_ALPHATESTENABLE, D3DRS_LASTPIXEL,
            D3DRS_SRCBLEND, D3DRS_DESTBLEND, D3DRS_ZFUNC, D3DRS_ALPHAREF, D3DRS_ALPHAFUNC, D3DRS_DITHERENABLE,
            D3DRS_ALPHABLENDENABLE, D3DRS_FOGSTART, D3DRS_FOGEND, D3DRS_FOGDENSITY, D3DRS_STENCILENABLE, D3DRS_STENCILFAIL,
            D3DRS_STENCILZFAIL, D3DRS_STENCILPASS, D3DRS_STENCILFUNC, D3DRS_STENCILREF, D3DRS_STENCILMASK,
            D3DRS_STENCILWRITEMASK, D3DRS_TEXTUREFACTOR, D3DRS_WRAP0, D3DRS_WRAP1, D3DRS_WRAP2, D3DRS_WRAP3, D3DRS_WRAP4,
            D3DRS_WRAP5, D3DRS_WRAP6, D3DRS_WRAP7, D3DRS_COLORWRITEENABLE, D3DRS_BLENDOP, D3DRS_SCISSORTESTENABLE,
            D3DRS_SLOPESCALEDEPTHBIAS, D3DRS_ANTIALIASEDLINEENABLE, D3DRS_TWOSIDEDSTENCILMODE, D3DRS_CCW_STENCILFAIL,
            D3DRS_CCW_STENCILZFAIL, D3DRS_CCW_STENCILPASS, D3DRS_CCW_STENCILFUNC, D3DRS_COLORWRITEENABLE1,
            D3DRS_COLORWRITEENABLE2, D3DRS_COLORWRITEENABLE3, D3DRS_BLENDFACTOR, D3DRS_SRGBWRITEENABLE, D3DRS_DEPTHBIAS,
            D3DRS_SEPARATEALPHABLENDENABLE, D3DRS_SRCBLENDALPHA, D3DRS_DESTBLENDALPHA, D3DRS_BLENDOPALPHA};
        for (auto r : prs) m.rs[r] = true;
        m.ss.set();
        m.tss.set();
        m.psc.set(); m.psi.set(); m.psb.set();
        m.ps = true;
    } else if (t == D3DSBT_VERTEXSTATE) {
        static const D3DRENDERSTATETYPE vrs[] = {
            D3DRS_CULLMODE, D3DRS_FOGENABLE, D3DRS_FOGCOLOR, D3DRS_FOGTABLEMODE, D3DRS_FOGSTART, D3DRS_FOGEND,
            D3DRS_FOGDENSITY, D3DRS_RANGEFOGENABLE, D3DRS_AMBIENT, D3DRS_COLORVERTEX, D3DRS_FOGVERTEXMODE, D3DRS_CLIPPING,
            D3DRS_LIGHTING, D3DRS_LOCALVIEWER, D3DRS_EMISSIVEMATERIALSOURCE, D3DRS_AMBIENTMATERIALSOURCE,
            D3DRS_DIFFUSEMATERIALSOURCE, D3DRS_SPECULARMATERIALSOURCE, D3DRS_VERTEXBLEND, D3DRS_CLIPPLANEENABLE,
            D3DRS_POINTSIZE, D3DRS_POINTSIZE_MIN, D3DRS_POINTSPRITEENABLE, D3DRS_POINTSCALEENABLE, D3DRS_POINTSCALE_A,
            D3DRS_POINTSCALE_B, D3DRS_POINTSCALE_C, D3DRS_MULTISAMPLEANTIALIAS, D3DRS_MULTISAMPLEMASK, D3DRS_PATCHEDGESTYLE,
            D3DRS_POINTSIZE_MAX, D3DRS_INDEXEDVERTEXBLENDENABLE, D3DRS_TWEENFACTOR, D3DRS_POSITIONDEGREE,
            D3DRS_NORMALDEGREE, D3DRS_MINTESSELLATIONLEVEL, D3DRS_MAXTESSELLATIONLEVEL, D3DRS_ADAPTIVETESS_X,
            D3DRS_ADAPTIVETESS_Y, D3DRS_ADAPTIVETESS_Z, D3DRS_ADAPTIVETESS_W, D3DRS_ENABLEADAPTIVETESSELLATION,
            D3DRS_NORMALIZENORMALS, D3DRS_SPECULARENABLE, D3DRS_SHADEMODE};
        for (auto r : vrs) m.rs[r] = true;
        for (int s = 0; s < kSamplers; ++s) m.ss[size_t(s) * 14 + D3DSAMP_DMAPOFFSET] = true;
        for (int s = 0; s < 8; ++s) { m.tss[size_t(s) * 33 + D3DTSS_TEXCOORDINDEX] = true; m.tss[size_t(s) * 33 + D3DTSS_TEXTURETRANSFORMFLAGS] = true; }
        m.vsc.set(); m.vsi.set(); m.vsb.set();
        m.vs = m.decl = m.fvf = true;
        m.freq.set();
    }
    CaptureStateBlock(sb);
    *out = sb;
    return D3D_OK;
}

HRESULT Device::BeginStateBlock() {
    std::lock_guard<std::recursive_mutex> l(mutex_);
    if (recording_) return D3DERR_INVALIDCALL;
    recording_ = new StateBlock(this);
    recording_->state = st_;  // values of untouched fields do not matter (mask)
    // the copied pointers are not referenced by the block until marked
    State& s = recording_->state;
    for (auto& t : s.tex) t = nullptr;
    for (auto& st : s.streams) st.vb = nullptr;
    s.vs = nullptr; s.ps = nullptr; s.decl = nullptr; s.ib = nullptr;
    return D3D_OK;
}

HRESULT Device::EndStateBlock(IDirect3DStateBlock9** out) {
    std::lock_guard<std::recursive_mutex> l(mutex_);
    if (!recording_ || !out) return D3DERR_INVALIDCALL;
    // SetRef already holds one reference per object set while recording
    *out = recording_;
    recording_ = nullptr;
    return D3D_OK;
}

void Device::CaptureStateBlock(StateBlock* sb) {
    sb->ReleaseRefs();
    const StateMask& m = sb->mask;
    State& d = sb->state;
    for (int i = 0; i < 256; ++i) if (m.rs[size_t(i)]) d.rs[i] = st_.rs[i];
    for (int s = 0; s < kSamplers; ++s) for (int t = 0; t < 14; ++t) if (m.ss[size_t(s) * 14 + size_t(t)]) d.ss[s][t] = st_.ss[s][t];
    for (int s = 0; s < 8; ++s) for (int t = 0; t < 33; ++t) if (m.tss[size_t(s) * 33 + size_t(t)]) d.tss[s][t] = st_.tss[s][t];
    for (int i = 0; i < kSamplers; ++i) if (m.tex[size_t(i)]) d.tex[i] = st_.tex[i];
    for (int i = 0; i < 16; ++i) {
        if (m.streams[size_t(i)]) { d.streams[i].vb = st_.streams[i].vb; d.streams[i].offset = st_.streams[i].offset; d.streams[i].stride = st_.streams[i].stride; }
        if (m.freq[size_t(i)]) d.streams[i].freq = st_.streams[i].freq;
    }
    for (int i = 0; i < 256; ++i) if (m.vsc[size_t(i)]) memcpy(d.vsc[i], st_.vsc[i], 16);
    for (int i = 0; i < 224; ++i) if (m.psc[size_t(i)]) memcpy(d.psc[i], st_.psc[i], 16);
    for (int i = 0; i < 16; ++i) {
        if (m.vsi[size_t(i)]) memcpy(d.vsi[i], st_.vsi[i], 16);
        if (m.psi[size_t(i)]) memcpy(d.psi[i], st_.psi[i], 16);
        if (m.vsb[size_t(i)]) d.vsb[i] = st_.vsb[i];
        if (m.psb[size_t(i)]) d.psb[i] = st_.psb[i];
    }
    for (int i = 0; i < 6; ++i) if (m.clip[size_t(i)]) memcpy(d.clip[i], st_.clip[i], 16);
    if (m.vs) d.vs = st_.vs;
    if (m.ps) d.ps = st_.ps;
    if (m.decl) d.decl = st_.decl;
    if (m.fvf) d.fvf = st_.fvf;
    if (m.ib) d.ib = st_.ib;
    if (m.vp) d.vp = st_.vp;
    if (m.scissor) d.scissor = st_.scissor;
    if (m.material) d.material = st_.material;
    if (m.world) d.world = st_.world;
    if (m.view) d.view = st_.view;
    if (m.proj) d.proj = st_.proj;
    for (int i = 0; i < 8; ++i) if (m.texm[size_t(i)]) d.texm[i] = st_.texm[i];
    sb->AddRefs();
}

void Device::ApplyStateBlock(StateBlock* sb) {
    const StateMask& m = sb->mask;
    const State& s = sb->state;
    for (int i = 0; i < 256; ++i) if (m.rs[size_t(i)]) SetRenderState(D3DRENDERSTATETYPE(i), s.rs[i]);
    for (int x = 0; x < kSamplers; ++x) for (int t = 0; t < 14; ++t) if (m.ss[size_t(x) * 14 + size_t(t)]) st_.ss[x][t] = s.ss[x][t];
    for (int x = 0; x < 8; ++x) for (int t = 0; t < 33; ++t) if (m.tss[size_t(x) * 33 + size_t(t)]) st_.tss[x][t] = s.tss[x][t];
    for (int i = 0; i < kSamplers; ++i) if (m.tex[size_t(i)]) SetRef(st_.tex[i], s.tex[i]);
    for (int i = 0; i < 16; ++i) {
        if (m.streams[size_t(i)]) { SetRef(st_.streams[i].vb, s.streams[i].vb); st_.streams[i].offset = s.streams[i].offset; st_.streams[i].stride = s.streams[i].stride; }
        if (m.freq[size_t(i)]) st_.streams[i].freq = s.streams[i].freq;
    }
    for (int i = 0; i < 256; ++i) if (m.vsc[size_t(i)]) memcpy(st_.vsc[i], s.vsc[i], 16);
    for (int i = 0; i < 224; ++i) if (m.psc[size_t(i)]) memcpy(st_.psc[i], s.psc[i], 16);
    for (int i = 0; i < 16; ++i) {
        if (m.vsi[size_t(i)]) memcpy(st_.vsi[i], s.vsi[i], 16);
        if (m.psi[size_t(i)]) memcpy(st_.psi[i], s.psi[i], 16);
        if (m.vsb[size_t(i)]) st_.vsb[i] = s.vsb[i];
        if (m.psb[size_t(i)]) st_.psb[i] = s.psb[i];
    }
    for (int i = 0; i < 6; ++i) if (m.clip[size_t(i)]) memcpy(st_.clip[i], s.clip[i], 16);
    if (m.vs) SetRef(st_.vs, s.vs);
    if (m.ps) SetRef(st_.ps, s.ps);
    if (m.decl) SetRef(st_.decl, s.decl);
    if (m.fvf) st_.fvf = s.fvf;
    if (m.ib) SetRef(st_.ib, s.ib);
    if (m.vp) st_.vp = s.vp;
    if (m.scissor) st_.scissor = s.scissor;
    if (m.material) st_.material = s.material;
    if (m.world) st_.world = s.world;
    if (m.view) st_.view = s.view;
    if (m.proj) st_.proj = s.proj;
    for (int i = 0; i < 8; ++i) if (m.texm[size_t(i)]) st_.texm[i] = s.texm[i];
    vs_consts_dirty_ = ps_consts_dirty_ = true;
}

// ---------------------------------------------------------------------------------------------------------------
// clears


// ---------------------------------------------------------------------------------------------------------------
// frame capture

void Device::CaptureLog(const char* fmt, ...) {
    char buf[4096];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    char line[4200];
    snprintf(line, sizeof line, "cap %llu: %s", (unsigned long long)frame_no_, buf);
    cap_lines_.push_back(line);
}

void Device::CaptureFrameStart() {
    if (capture_frames_.empty()) {
        const char* e = getenv("D3D9METAL_CAPTURE");
        std::string spec = e ? e : "0";
        size_t p = 0;
        while (p < spec.size()) {
            capture_frames_.push_back(strtoull(spec.c_str() + p, nullptr, 10));
            p = spec.find(',', p);
            if (p == std::string::npos) break;
            ++p;
        }
        if (capture_frames_.empty()) capture_frames_.push_back(0);
    }
    // Default (no D3D9METAL_CAPTURE): every frame from 1500 on is recorded and the first one with at least 20 draws
    // is written to the log. A listed frame is always written.
    const bool listed = std::find(capture_frames_.begin(), capture_frames_.end(), frame_no_) != capture_frames_.end();
    // The default capture costs a hitch and a few MB of log (frame 1500, every shader's source): only on request now.
    static const bool by_default = getenv("D3D9METAL_CAPTURE_DEFAULT") != nullptr;
    capturing_ = listed || (by_default && !cap_done_ && frame_no_ >= 1500);
    capture_draw_ = 0;
    cap_lines_.clear();
    if (capturing_) CaptureLog("---- frame capture ----");
}

std::string Device::DescribeSurface(IDirect3DSurface9* si) {
    if (!si) return "-";
    D3DSURFACE_DESC d{};
    si->GetDesc(&d);
    char b[64];
    snprintf(b, sizeof b, "%p:%ux%u/f%d%s", static_cast<void*>(si), d.Width, d.Height, int(d.Format), si == backbuffer_ ? "(bb)" : "");
    return b;
}

std::string Device::DescribeTexture(IDirect3DBaseTexture9* t) {
    BaseTexture* bt = AsBase(t);
    if (!bt) return "?";
    TexStorage* st = bt->st.get();
    char b[96];
    snprintf(b, sizeof b, "%p:%ux%u/f%d/l%u/u%lx/p%d%s", static_cast<void*>(t), st->width, st->height, int(st->format), st->levels,
             (unsigned long)st->usage, int(st->pool), st->type == D3DRTYPE_CUBETEXTURE ? "/cube" : "");
    return b;
}

HRESULT Device::Clear(DWORD count, const D3DRECT* rects, DWORD flags, D3DCOLOR color, float z, DWORD stencil) {
    std::lock_guard<std::recursive_mutex> l(mutex_);
    Pool pool;
    if (capturing_)
        CaptureLog("clear flags %lx color %08lx z %.3f s %lu rects %lu rt0 %s ds %s", (unsigned long)flags, (unsigned long)color, z,
                   (unsigned long)stencil, (unsigned long)count, DescribeSurface(rt_[0]).c_str(), DescribeSurface(ds_).c_str());
    if (!rt_[0] && !ds_) return D3D_OK;
    if (!ds_ || !ds_->storage()->tex) flags &= ~DWORD(D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL);
    if (ds_ && !ds_->storage()->fi->stencil) flags &= ~DWORD(D3DCLEAR_STENCIL);
    if (!flags) return D3D_OK;
    const UINT w = rt_[0] ? rt_[0]->width() : ds_->width();
    const UINT h = rt_[0] ? rt_[0]->height() : ds_->height();
    // whole target? (viewport and scissor cover it, no rects or one covering it)
    RECT area{LONG(st_.vp.X), LONG(st_.vp.Y), LONG(st_.vp.X + st_.vp.Width), LONG(st_.vp.Y + st_.vp.Height)};
    if (st_.rs[D3DRS_SCISSORTESTENABLE]) {
        area.left = std::max(area.left, st_.scissor.left);
        area.top = std::max(area.top, st_.scissor.top);
        area.right = std::min(area.right, st_.scissor.right);
        area.bottom = std::min(area.bottom, st_.scissor.bottom);
    }
    bool full = area.left <= 0 && area.top <= 0 && area.right >= LONG(w) && area.bottom >= LONG(h);
    if (count && rects) {
        full = full && count == 1 && rects[0].x1 <= 0 && rects[0].y1 <= 0 && rects[0].x2 >= LONG(w) && rects[0].y2 >= LONG(h);
    }
    // the depth/stencil surface must match the color size to clear through load actions
    if (full && ds_ && rt_[0] && (ds_->width() != w || ds_->height() != h)) full = false;
    // load-action clears need all of depth+stencil cleared together or kept
    if (full && !enc_) {
        float c[4] = {float((color >> 16) & 0xff) / 255.0f, float((color >> 8) & 0xff) / 255.0f, float(color & 0xff) / 255.0f,
                      float(color >> 24) / 255.0f};
        if (srgb_write_) for (int i = 0; i < 3; ++i) c[i] = SrgbToLinear(c[i]);
        if (flags & D3DCLEAR_TARGET) {
            for (int i = 0; i < 4; ++i) {
                if (!rt_[i]) continue;
                pending_clear_.color[i] = true;
                memcpy(pending_clear_.rgba, c, sizeof c);
            }
        }
        if (flags & D3DCLEAR_ZBUFFER) { pending_clear_.depth = true; pending_clear_.z = z; }
        if (flags & D3DCLEAR_STENCIL) { pending_clear_.stencil = true; pending_clear_.s = stencil & 0xff; }
        return D3D_OK;
    }
    ClearQuad(count, rects, flags, color, z, stencil);
    return D3D_OK;
}

MTL::RenderPipelineState* Device::UtilPipeline(int kind, const MTL::PixelFormat* color, int ncolor, MTL::PixelFormat depth,
                                               MTL::PixelFormat stencil, uint32_t samples, uint32_t write_mask) {
    uint64_t key = uint64_t(kind) | (uint64_t(depth) << 8) | (uint64_t(stencil) << 20) | (uint64_t(samples) << 32) | (uint64_t(write_mask) << 40);
    for (int i = 0; i < ncolor; ++i) key = Hash64(&color[i], sizeof color[i], key);
    auto it = util_pso_.find(key);
    if (it != util_pso_.end()) return it->second;
    MTL::RenderPipelineDescriptor* d = MTL::RenderPipelineDescriptor::alloc()->init();
    MTL::Function* vs = util_lib_->newFunction(NS::String::string("util_vs", NS::UTF8StringEncoding));
    MTL::Function* fs = nullptr;
    if (kind == 0) {
        MTL::FunctionConstantValues* fc = MTL::FunctionConstantValues::alloc()->init();
        for (int i = 0; i < 4; ++i) {
            bool on = i < ncolor && color[i] != MTL::PixelFormatInvalid;
            fc->setConstantValue(&on, MTL::DataTypeBool, NS::UInteger(i));
        }
        bool hd = depth != MTL::PixelFormatInvalid;
        fc->setConstantValue(&hd, MTL::DataTypeBool, NS::UInteger(4));
        NS::Error* e = nullptr;
        fs = util_lib_->newFunction(NS::String::string("clear_fs", NS::UTF8StringEncoding), fc, &e);
        fc->release();
    } else {
        fs = util_lib_->newFunction(NS::String::string("blit_fs", NS::UTF8StringEncoding));
    }
    d->setVertexFunction(vs);
    d->setFragmentFunction(fs);
    for (int i = 0; i < ncolor; ++i) {
        if (color[i] == MTL::PixelFormatInvalid) continue;
        MTL::RenderPipelineColorAttachmentDescriptor* ca = d->colorAttachments()->object(NS::UInteger(i));
        ca->setPixelFormat(color[i]);
        MTL::ColorWriteMask wm = MTL::ColorWriteMaskNone;
        const uint32_t m = (write_mask >> (4 * i)) & 0xf;
        if (m & 1) wm |= MTL::ColorWriteMaskRed;
        if (m & 2) wm |= MTL::ColorWriteMaskGreen;
        if (m & 4) wm |= MTL::ColorWriteMaskBlue;
        if (m & 8) wm |= MTL::ColorWriteMaskAlpha;
        ca->setWriteMask(wm);
    }
    d->setDepthAttachmentPixelFormat(depth);
    d->setStencilAttachmentPixelFormat(stencil);
    d->setRasterSampleCount(samples);
    NS::Error* e = nullptr;
    MTL::RenderPipelineState* pso = mtl_->newRenderPipelineState(d, &e);
    if (!pso) Log("utility pipeline: %s", e ? e->localizedDescription()->utf8String() : "?");
    d->release();
    if (vs) vs->release();
    if (fs) fs->release();
    util_pso_[key] = pso;
    return pso;
}

void Device::ClearQuad(DWORD count, const D3DRECT* rects, DWORD flags, D3DCOLOR color, float z, DWORD stencil) {
    MTL::RenderCommandEncoder* e = Encoder();
    uint32_t wm = 0;
    if (flags & D3DCLEAR_TARGET) {
        const DWORD masks[4] = {st_.rs[D3DRS_COLORWRITEENABLE], st_.rs[D3DRS_COLORWRITEENABLE1], st_.rs[D3DRS_COLORWRITEENABLE2], st_.rs[D3DRS_COLORWRITEENABLE3]};
        for (int i = 0; i < 4; ++i) wm |= 0xfu << (4 * i);  // D3D9 Clear ignores color write masks
        (void)masks;
    }
    MTL::PixelFormat df = (flags & D3DCLEAR_ZBUFFER) ? pass_depth_ : MTL::PixelFormatInvalid;
    MTL::RenderPipelineState* pso = UtilPipeline(0, pass_color_, 4, pass_depth_, pass_stencil_, pass_samples_, wm);
    (void)df;
    if (!pso) return;
    // depth: write when clearing it; stencil: replace when clearing it
    const uint64_t dkey = 0xC1EA0000ull | (flags & D3DCLEAR_ZBUFFER ? 1 : 0) | (flags & D3DCLEAR_STENCIL ? 2 : 0);
    MTL::DepthStencilState* dss;
    auto it = ds_states_.find(dkey);
    if (it != ds_states_.end()) {
        dss = it->second;
    } else {
        MTL::DepthStencilDescriptor* dd = MTL::DepthStencilDescriptor::alloc()->init();
        dd->setDepthCompareFunction(MTL::CompareFunctionAlways);
        dd->setDepthWriteEnabled((flags & D3DCLEAR_ZBUFFER) != 0);
        if (flags & D3DCLEAR_STENCIL) {
            MTL::StencilDescriptor* sd = MTL::StencilDescriptor::alloc()->init();
            sd->setStencilCompareFunction(MTL::CompareFunctionAlways);
            sd->setDepthStencilPassOperation(MTL::StencilOperationReplace);
            sd->setStencilFailureOperation(MTL::StencilOperationReplace);
            sd->setDepthFailureOperation(MTL::StencilOperationReplace);
            sd->setWriteMask(0xff);
            dd->setFrontFaceStencil(sd);
            dd->setBackFaceStencil(sd);
            sd->release();
        }
        dss = mtl_->newDepthStencilState(dd);
        dd->release();
        ds_states_[dkey] = dss;
    }
    if (!(flags & D3DCLEAR_TARGET)) {
        // keep color: masked pipeline
        pso = UtilPipeline(0, pass_color_, 4, pass_depth_, pass_stencil_, pass_samples_, 0);
        if (!pso) return;
    }
    e->setRenderPipelineState(pso);
    e->setDepthStencilState(dss);
    e->setStencilReferenceValue(stencil & 0xff);
    e->setCullMode(MTL::CullModeNone);
    e->setTriangleFillMode(MTL::TriangleFillModeFill);
    e->setDepthBias(0, 0, 0);
    MTL::Viewport vp{0, 0, double(pass_width_), double(pass_height_), 0.0, 1.0};
    e->setViewport(vp);
    float c[4] = {float((color >> 16) & 0xff) / 255.0f, float((color >> 8) & 0xff) / 255.0f, float(color & 0xff) / 255.0f, float(color >> 24) / 255.0f};
    if (srgb_write_) for (int i = 0; i < 3; ++i) c[i] = SrgbToLinear(c[i]);
    float params[8] = {c[0], c[1], c[2], c[3], z, 0, 0, 0};
    e->setFragmentBytes(params, sizeof params, 0);
    float uv[4] = {0, 0, 1, 1};
    e->setVertexBytes(uv, sizeof uv, 0);
    RECT area{LONG(st_.vp.X), LONG(st_.vp.Y), LONG(st_.vp.X + st_.vp.Width), LONG(st_.vp.Y + st_.vp.Height)};
    if (st_.rs[D3DRS_SCISSORTESTENABLE]) {
        area.left = std::max(area.left, st_.scissor.left);
        area.top = std::max(area.top, st_.scissor.top);
        area.right = std::min(area.right, st_.scissor.right);
        area.bottom = std::min(area.bottom, st_.scissor.bottom);
    }
    auto draw_rect = [&](RECT r) {
        r.left = std::max<LONG>(std::max(r.left, area.left), 0);
        r.top = std::max<LONG>(std::max(r.top, area.top), 0);
        r.right = std::min<LONG>(std::min(r.right, area.right), LONG(pass_width_));
        r.bottom = std::min<LONG>(std::min(r.bottom, area.bottom), LONG(pass_height_));
        if (r.right <= r.left || r.bottom <= r.top) return;
        e->setScissorRect(MTL::ScissorRect{NS::UInteger(r.left), NS::UInteger(r.top), NS::UInteger(r.right - r.left), NS::UInteger(r.bottom - r.top)});
        e->drawPrimitives(MTL::PrimitiveTypeTriangleStrip, NS::UInteger(0), NS::UInteger(4));
    };
    if (count && rects) {
        for (DWORD i = 0; i < count; ++i) draw_rect(RECT{rects[i].x1, rects[i].y1, rects[i].x2, rects[i].y2});
    } else {
        draw_rect(area);
    }
    pass_drawn_ = true;
    es_ = EncState();
    vs_consts_dirty_ = ps_consts_dirty_ = true;  // buffer slots 0 were used by the clear
}

// ---------------------------------------------------------------------------------------------------------------
// copies

bool Device::BlitQuad(MTL::Texture* src, const MTL::Region& sr, MTL::Texture* dst, uint32_t dst_level, uint32_t dst_slice,
                      const MTL::Region& dr, bool linear, MTL::Drawable* to_drawable) {
    EndEncoders();
    MTL::RenderPassDescriptor* rp = MTL::RenderPassDescriptor::alloc()->init();
    MTL::RenderPassColorAttachmentDescriptor* a = rp->colorAttachments()->object(0);
    a->setTexture(dst);
    a->setLevel(dst_level);
    a->setSlice(dst_slice);
    const NS::UInteger dw = std::max<NS::UInteger>(1, dst->width() >> dst_level), dh = std::max<NS::UInteger>(1, dst->height() >> dst_level);
    const bool covers = dr.origin.x == 0 && dr.origin.y == 0 && dr.size.width >= dw && dr.size.height >= dh;
    if (to_drawable) {
        a->setLoadAction(MTL::LoadActionClear);
        a->setClearColor(MTL::ClearColor(0, 0, 0, 1));
    } else {
        a->setLoadAction(covers ? MTL::LoadActionDontCare : MTL::LoadActionLoad);
    }
    a->setStoreAction(MTL::StoreActionStore);
    MTL::RenderCommandEncoder* e = cmd_->renderCommandEncoder(rp);
    rp->release();
    MTL::PixelFormat f = dst->pixelFormat();
    MTL::RenderPipelineState* pso = UtilPipeline(1, &f, 1, MTL::PixelFormatInvalid, MTL::PixelFormatInvalid, 1, 0xf);
    if (pso) {
        e->setRenderPipelineState(pso);
        MTL::Viewport vp{double(dr.origin.x), double(dr.origin.y), double(dr.size.width), double(dr.size.height), 0.0, 1.0};
        e->setViewport(vp);
        const float sw = float(src->width()), sh = float(src->height());
        float uv[4] = {float(sr.origin.x) / sw, float(sr.origin.y) / sh, float(sr.origin.x + sr.size.width) / sw, float(sr.origin.y + sr.size.height) / sh};
        e->setVertexBytes(uv, sizeof uv, 0);
        e->setFragmentTexture(src, 0);
        e->setFragmentSamplerState(linear ? linear_sampler_ : point_sampler_, 0);
        e->drawPrimitives(MTL::PrimitiveTypeTriangleStrip, NS::UInteger(0), NS::UInteger(4));
    }
    e->endEncoding();
    return pso != nullptr;
}

static MTL::Region RectRegion(const RECT* r, UINT w, UINT h) {
    if (!r) return MTL::Region(0, 0, 0, w, h, 1);
    return MTL::Region(NS::UInteger(std::max<LONG>(0, r->left)), NS::UInteger(std::max<LONG>(0, r->top)), 0,
                       NS::UInteger(std::max<LONG>(0, r->right - r->left)), NS::UInteger(std::max<LONG>(0, r->bottom - r->top)), 1);
}

HRESULT Device::StretchRect(IDirect3DSurface9* src_i, const RECT* srect, IDirect3DSurface9* dst_i, const RECT* drect, D3DTEXTUREFILTERTYPE filter) {
    if (capturing_) CaptureLog("StretchRect %s -> %s", DescribeSurface(src_i).c_str(), DescribeSurface(dst_i).c_str());

    if (!src_i || !dst_i) return D3DERR_INVALIDCALL;
    std::lock_guard<std::recursive_mutex> l(mutex_);
    Pool pool;
    Surface* src = static_cast<Surface*>(src_i);
    Surface* dst = static_cast<Surface*>(dst_i);
    TexStorage* ss = src->storage();
    TexStorage* ds = dst->storage();
    if (!ss->tex || !ds->tex) return ss->fi->null_rt || ds->fi->null_rt ? D3D_OK : D3DERR_INVALIDCALL;
    MTL::Region sr = RectRegion(srect, src->width(), src->height());
    MTL::Region dr = RectRegion(drect, dst->width(), dst->height());
    if (!sr.size.width || !sr.size.height || !dr.size.width || !dr.size.height) return D3D_OK;
    const bool same_size = sr.size.width == dr.size.width && sr.size.height == dr.size.height;
    const NS::UInteger sslice = ss->type == D3DRTYPE_CUBETEXTURE ? src->face() : 0;
    const NS::UInteger dslice = ds->type == D3DRTYPE_CUBETEXTURE ? dst->face() : 0;
    EndEncoders();
    ss->use.serial = ds->use.serial = serial_;
    const NS::UInteger ssamp = ss->tex->sampleCount(), dsamp = ds->tex->sampleCount();
    if (ss->fi->depth || ds->fi->depth) {
        if (same_size && ss->tex->pixelFormat() == ds->tex->pixelFormat() && ssamp == dsamp && ssamp == 1)
            Blit()->copyFromTexture(ss->tex, sslice, src->level(), sr.origin, sr.size, ds->tex, dslice, dst->level(), dr.origin);
        else
            D3D9MTL_LOG_ONCE("StretchRect between depth surfaces of different size/format ignored");
        return D3D_OK;
    }
    if (ssamp > 1 && dsamp == 1 && same_size && sr.origin.x == 0 && sr.origin.y == 0 && dr.origin.x == 0 && dr.origin.y == 0 &&
        sr.size.width == ss->width && sr.size.height == ss->height && ss->tex->pixelFormat() == ds->tex->pixelFormat()) {
        MTL::RenderPassDescriptor* rp = MTL::RenderPassDescriptor::alloc()->init();
        MTL::RenderPassColorAttachmentDescriptor* a = rp->colorAttachments()->object(0);
        a->setTexture(ss->tex);
        a->setLoadAction(MTL::LoadActionLoad);
        a->setStoreAction(MTL::StoreActionMultisampleResolve);
        a->setResolveTexture(ds->tex);
        a->setResolveLevel(dst->level());
        a->setResolveSlice(dslice);
        MTL::RenderCommandEncoder* e = cmd_->renderCommandEncoder(rp);
        e->endEncoding();
        rp->release();
        return D3D_OK;
    }
    if (same_size && ssamp == dsamp && ss->tex->pixelFormat() == ds->tex->pixelFormat() && ssamp == 1) {
        Blit()->copyFromTexture(ss->tex, sslice, src->level(), sr.origin, sr.size, ds->tex, dslice, dst->level(), dr.origin);
        return D3D_OK;
    }
    MTL::Texture* stex = ss->tex;
    if (ssamp > 1) {
        MTL::TextureDescriptor* td = MTL::TextureDescriptor::texture2DDescriptor(ss->tex->pixelFormat(), ss->width, ss->height, false);
        td->setStorageMode(MTL::StorageModePrivate);
        td->setUsage(MTL::TextureUsageShaderRead | MTL::TextureUsageRenderTarget);
        MTL::Texture* tmp = mtl_->newTexture(td);
        MTL::RenderPassDescriptor* rp = MTL::RenderPassDescriptor::alloc()->init();
        rp->colorAttachments()->object(0)->setTexture(ss->tex);
        rp->colorAttachments()->object(0)->setLoadAction(MTL::LoadActionLoad);
        rp->colorAttachments()->object(0)->setStoreAction(MTL::StoreActionMultisampleResolve);
        rp->colorAttachments()->object(0)->setResolveTexture(tmp);
        MTL::RenderCommandEncoder* e = cmd_->renderCommandEncoder(rp);
        e->endEncoding();
        rp->release();
        tmp->autorelease();
        stex = tmp;
    } else if (ss->type == D3DRTYPE_CUBETEXTURE || src->level() != 0) {
        stex = ss->tex->newTextureView(ss->tex->pixelFormat(), MTL::TextureType2D, NS::Range(src->level(), 1), NS::Range(sslice, 1));
        if (!stex) return D3DERR_INVALIDCALL;
        stex->autorelease();
        sr.origin.x = sr.origin.x;  // view level 0 = src level
    }
    if (ds->tex->sampleCount() > 1) { D3D9MTL_LOG_ONCE("StretchRect into a multisampled surface ignored"); return D3D_OK; }
    BlitQuad(stex, sr, ds->tex, dst->level(), uint32_t(dslice), dr, filter != D3DTEXF_POINT && filter != D3DTEXF_NONE);
    return D3D_OK;
}

HRESULT Device::ColorFill(IDirect3DSurface9* s_i, const RECT* rect, D3DCOLOR color) {
    if (!s_i) return D3DERR_INVALIDCALL;
    std::lock_guard<std::recursive_mutex> l(mutex_);
    Pool pool;
    Surface* s = static_cast<Surface*>(s_i);
    TexStorage* st = s->storage();
    if (!st->tex || st->fi->depth) return D3DERR_INVALIDCALL;
    EndEncoders();
    MTL::RenderPassDescriptor* rp = MTL::RenderPassDescriptor::alloc()->init();
    MTL::RenderPassColorAttachmentDescriptor* a = rp->colorAttachments()->object(0);
    a->setTexture(st->tex);
    a->setLevel(s->level());
    a->setSlice(st->type == D3DRTYPE_CUBETEXTURE ? s->face() : 0);
    const MTL::Region r = RectRegion(rect, s->width(), s->height());
    const bool full = r.origin.x == 0 && r.origin.y == 0 && r.size.width >= s->width() && r.size.height >= s->height();
    const float c[4] = {float((color >> 16) & 0xff) / 255.0f, float((color >> 8) & 0xff) / 255.0f, float(color & 0xff) / 255.0f, float(color >> 24) / 255.0f};
    a->setLoadAction(full ? MTL::LoadActionClear : MTL::LoadActionLoad);
    a->setClearColor(MTL::ClearColor(c[0], c[1], c[2], c[3]));
    a->setStoreAction(MTL::StoreActionStore);
    MTL::RenderCommandEncoder* e = cmd_->renderCommandEncoder(rp);
    rp->release();
    if (!full) {
        MTL::PixelFormat f = st->tex->pixelFormat();
        MTL::RenderPipelineState* pso = UtilPipeline(0, &f, 1, MTL::PixelFormatInvalid, MTL::PixelFormatInvalid, UINT(st->tex->sampleCount()), 0xf);
        if (pso) {
            e->setRenderPipelineState(pso);
            float params[8] = {c[0], c[1], c[2], c[3], 0, 0, 0, 0};
            e->setFragmentBytes(params, sizeof params, 0);
            float uv[4] = {0, 0, 1, 1};
            e->setVertexBytes(uv, sizeof uv, 0);
            e->setScissorRect(MTL::ScissorRect{r.origin.x, r.origin.y, r.size.width, r.size.height});
            e->drawPrimitives(MTL::PrimitiveTypeTriangleStrip, NS::UInteger(0), NS::UInteger(4));
        }
    }
    e->endEncoding();
    st->use.serial = serial_;
    return D3D_OK;
}

HRESULT Device::UpdateSurface(IDirect3DSurface9* src_i, const RECT* srect, IDirect3DSurface9* dst_i, const POINT* dpoint) {
    if (!src_i || !dst_i) return D3DERR_INVALIDCALL;
    std::lock_guard<std::recursive_mutex> l(mutex_);
    Pool pool;
    Surface* src = static_cast<Surface*>(src_i);
    Surface* dst = static_cast<Surface*>(dst_i);
    TexStorage* ss = src->storage();
    TexStorage* ds = dst->storage();
    uint8_t* data = ss->SysmemData(src->face(), src->level());
    if (!data || ss->format != ds->format) return D3DERR_INVALIDCALL;
    RECT r = srect ? *srect : RECT{0, 0, LONG(src->width()), LONG(src->height())};
    const LONG dx = dpoint ? dpoint->x : r.left, dy = dpoint ? dpoint->y : r.top;
    // shift the source so that its region lands at the destination point: upload with a moved base pointer
    const uint32_t pitch = ss->Pitch(src->level());
    const uint8_t* base = data + size_t(r.top / LONG(ss->fi->block)) * pitch + size_t(r.left / LONG(ss->fi->block)) * ss->fi->bytes;
    const LONG bx = dx / LONG(ss->fi->block), by = dy / LONG(ss->fi->block);
    const uint8_t* moved = base - size_t(by) * pitch - size_t(bx) * ss->fi->bytes;
    RECT dr{dx, dy, dx + (r.right - r.left), dy + (r.bottom - r.top)};
    ds->Upload(dst->face(), dst->level(), moved, pitch, &dr);
    return D3D_OK;
}

HRESULT Device::UpdateTexture(IDirect3DBaseTexture9* src_i, IDirect3DBaseTexture9* dst_i) {
    if (capturing_) CaptureLog("UpdateTexture %s -> %s", DescribeTexture(src_i).c_str(), DescribeTexture(dst_i).c_str());

    BaseTexture* sb = AsBase(src_i);
    BaseTexture* db = AsBase(dst_i);
    if (!sb || !db) return D3DERR_INVALIDCALL;
    std::lock_guard<std::recursive_mutex> l(mutex_);
    Pool pool;
    TexStorage* ss = sb->st.get();
    TexStorage* ds = db->st.get();
    if (ss->type != ds->type || ss->format != ds->format) return D3DERR_INVALIDCALL;
    const UINT skip = ss->levels > ds->levels ? ss->levels - ds->levels : 0;
    for (UINT f = 0; f < ds->faces; ++f) {
        for (UINT lv = 0; lv < ds->levels && lv + skip < ss->levels; ++lv) {
            uint8_t* data = ss->SysmemData(f, lv + skip);
            if (!data) return D3DERR_INVALIDCALL;
            ds->Upload(f, lv, data, ss->Pitch(lv + skip));
        }
    }
    if (ds->usage & D3DUSAGE_AUTOGENMIPMAP) ds->GenerateMips();
    return D3D_OK;
}

HRESULT Device::GetRenderTargetData(IDirect3DSurface9* rt_i, IDirect3DSurface9* dst_i) {
    if (!rt_i || !dst_i) return D3DERR_INVALIDCALL;
    std::lock_guard<std::recursive_mutex> l(mutex_);
    Pool pool;
    Surface* rt = static_cast<Surface*>(rt_i);
    Surface* dst = static_cast<Surface*>(dst_i);
    TexStorage* ss = rt->storage();
    TexStorage* ds = dst->storage();
    uint8_t* data = ds->SysmemData(dst->face(), dst->level());
    if (!data || !ss->tex || rt->width() != dst->width() || rt->height() != dst->height()) return D3DERR_INVALIDCALL;
    EndEncoders();
    MTL::Texture* src = ss->tex;
    if (src->sampleCount() > 1) {
        MTL::TextureDescriptor* td = MTL::TextureDescriptor::texture2DDescriptor(src->pixelFormat(), ss->width, ss->height, false);
        td->setStorageMode(MTL::StorageModePrivate);
        td->setUsage(MTL::TextureUsageShaderRead | MTL::TextureUsageRenderTarget);
        MTL::Texture* tmp = mtl_->newTexture(td);
        MTL::RenderPassDescriptor* rp = MTL::RenderPassDescriptor::alloc()->init();
        rp->colorAttachments()->object(0)->setTexture(src);
        rp->colorAttachments()->object(0)->setLoadAction(MTL::LoadActionLoad);
        rp->colorAttachments()->object(0)->setStoreAction(MTL::StoreActionMultisampleResolve);
        rp->colorAttachments()->object(0)->setResolveTexture(tmp);
        MTL::RenderCommandEncoder* e = cmd_->renderCommandEncoder(rp);
        e->endEncoding();
        rp->release();
        tmp->autorelease();
        src = tmp;
    }
    const uint32_t pitch = ds->Pitch(dst->level());
    const uint32_t mp = (rt->width() * ss->fi->mtl_bytes + 3) & ~3u;
    MTL::Buffer* b = NewBuffer(size_t(mp) * rt->height());
    Blit()->copyFromTexture(src, ss->type == D3DRTYPE_CUBETEXTURE && src == ss->tex ? rt->face() : 0, src == ss->tex ? rt->level() : 0,
                            MTL::Origin(0, 0, 0), MTL::Size(rt->width(), rt->height(), 1), b, 0, mp, mp * rt->height());
    ss->use.serial = serial_;
    const uint64_t s = serial_;
    Flush();
    WaitFor(s);
    const uint8_t* p = static_cast<const uint8_t*>(b->contents());
    for (UINT y = 0; y < rt->height(); ++y) memcpy(data + size_t(y) * pitch, p + size_t(y) * mp, std::min(pitch, mp));
    RetireBuffer(b, 0);
    return D3D_OK;
}

HRESULT Device::ProcessVertices(UINT, UINT, UINT, IDirect3DVertexBuffer9*, IDirect3DVertexDeclaration9*, DWORD) {
    D3D9MTL_LOG_ONCE("ProcessVertices is not supported");
    return D3DERR_INVALIDCALL;
}

}  // namespace d3d9mtl
