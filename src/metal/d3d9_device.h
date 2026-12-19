// IDirect3DDevice9 on Metal.
#pragma once
#include <chrono>
#include <set>

#include "d3d9_metal.h"

#include <atomic>

namespace d3d9mtl {

// Per-frame resource counters for the hitch report in Present (a frame over 100 ms logs what it created/uploaded).
struct FrameCounters {
    std::atomic<uint32_t> textures{0}, buffers{0}, readbacks{0}, readbacks_skipped{0};
    std::atomic<uint64_t> upload_bytes{0}, buffer_bytes{0};
    std::atomic<uint64_t> gpu_us{0};
    std::atomic<uint64_t> passes{0}, draws{0};  // render passes and draw calls (for the 30 s frame report)  // GPU time of the command buffers completed (for the 30 s frame report)
};
extern FrameCounters g_frame;

struct Light {
    D3DLIGHT9 light{};
    bool enabled = false;
};

class Device final : public ComObject<IDirect3DDevice9> {
public:
    Device(Direct3D9* d3d, MTL::Device* mtl, HWND window, DWORD flags, const D3DPRESENT_PARAMETERS& pp);
    ~Device() override;
    bool ok() const { return ok_; }
    ULONG STDMETHODCALLTYPE Release() override;
    // Resources alive (DeviceLink): the device is deleted when the game has released it and the last one is gone.
    void LinkAdd() { live_.fetch_add(1); }
    void LinkRemove();

    // ---- IDirect3DDevice9 ----
    HRESULT STDMETHODCALLTYPE TestCooperativeLevel() override { return D3D_OK; }
    UINT STDMETHODCALLTYPE GetAvailableTextureMem() override;
    HRESULT STDMETHODCALLTYPE EvictManagedResources() override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE GetDirect3D(IDirect3D9** out) override;
    HRESULT STDMETHODCALLTYPE GetDeviceCaps(D3DCAPS9* caps) override;
    HRESULT STDMETHODCALLTYPE GetDisplayMode(UINT sc, D3DDISPLAYMODE* mode) override;
    HRESULT STDMETHODCALLTYPE GetCreationParameters(D3DDEVICE_CREATION_PARAMETERS* p) override;
    HRESULT STDMETHODCALLTYPE SetCursorProperties(UINT, UINT, IDirect3DSurface9*) override { return D3D_OK; }
    void STDMETHODCALLTYPE SetCursorPosition(int, int, DWORD) override {}
    WINBOOL STDMETHODCALLTYPE ShowCursor(WINBOOL show) override { WINBOOL o = cursor_; cursor_ = show; return o; }
    HRESULT STDMETHODCALLTYPE CreateAdditionalSwapChain(D3DPRESENT_PARAMETERS*, IDirect3DSwapChain9**) override { return D3DERR_NOTAVAILABLE; }
    HRESULT STDMETHODCALLTYPE GetSwapChain(UINT i, IDirect3DSwapChain9** out) override;
    UINT STDMETHODCALLTYPE GetNumberOfSwapChains() override { return 1; }
    HRESULT STDMETHODCALLTYPE Reset(D3DPRESENT_PARAMETERS* pp) override;
    HRESULT STDMETHODCALLTYPE Present(const RECT* src, const RECT* dst, HWND wnd, const RGNDATA* dirty) override;
    HRESULT STDMETHODCALLTYPE GetBackBuffer(UINT sc, UINT i, D3DBACKBUFFER_TYPE t, IDirect3DSurface9** out) override;
    HRESULT STDMETHODCALLTYPE GetRasterStatus(UINT sc, D3DRASTER_STATUS* s) override;
    HRESULT STDMETHODCALLTYPE SetDialogBoxMode(WINBOOL) override { return D3D_OK; }
    void STDMETHODCALLTYPE SetGammaRamp(UINT, DWORD, const D3DGAMMARAMP* ramp) override { if (ramp) gamma_ = *ramp; }
    void STDMETHODCALLTYPE GetGammaRamp(UINT, D3DGAMMARAMP* ramp) override { if (ramp) *ramp = gamma_; }
    HRESULT STDMETHODCALLTYPE CreateTexture(UINT w, UINT h, UINT levels, DWORD usage, D3DFORMAT fmt, D3DPOOL pool, IDirect3DTexture9** out, HANDLE* shared) override;
    HRESULT STDMETHODCALLTYPE CreateVolumeTexture(UINT w, UINT h, UINT d, UINT levels, DWORD usage, D3DFORMAT fmt, D3DPOOL pool, IDirect3DVolumeTexture9** out, HANDLE* shared) override;
    HRESULT STDMETHODCALLTYPE CreateCubeTexture(UINT edge, UINT levels, DWORD usage, D3DFORMAT fmt, D3DPOOL pool, IDirect3DCubeTexture9** out, HANDLE* shared) override;
    HRESULT STDMETHODCALLTYPE CreateVertexBuffer(UINT len, DWORD usage, DWORD fvf, D3DPOOL pool, IDirect3DVertexBuffer9** out, HANDLE* shared) override;
    HRESULT STDMETHODCALLTYPE CreateIndexBuffer(UINT len, DWORD usage, D3DFORMAT fmt, D3DPOOL pool, IDirect3DIndexBuffer9** out, HANDLE* shared) override;
    HRESULT STDMETHODCALLTYPE CreateRenderTarget(UINT w, UINT h, D3DFORMAT fmt, D3DMULTISAMPLE_TYPE ms, DWORD q, WINBOOL lockable, IDirect3DSurface9** out, HANDLE* shared) override;
    HRESULT STDMETHODCALLTYPE CreateDepthStencilSurface(UINT w, UINT h, D3DFORMAT fmt, D3DMULTISAMPLE_TYPE ms, DWORD q, WINBOOL discard, IDirect3DSurface9** out, HANDLE* shared) override;
    HRESULT STDMETHODCALLTYPE UpdateSurface(IDirect3DSurface9* src, const RECT* src_rect, IDirect3DSurface9* dst, const POINT* dst_point) override;
    HRESULT STDMETHODCALLTYPE UpdateTexture(IDirect3DBaseTexture9* src, IDirect3DBaseTexture9* dst) override;
    HRESULT STDMETHODCALLTYPE GetRenderTargetData(IDirect3DSurface9* rt, IDirect3DSurface9* dst) override;
    HRESULT STDMETHODCALLTYPE GetFrontBufferData(UINT, IDirect3DSurface9*) override { return D3DERR_INVALIDCALL; }
    HRESULT STDMETHODCALLTYPE StretchRect(IDirect3DSurface9* src, const RECT* src_rect, IDirect3DSurface9* dst, const RECT* dst_rect, D3DTEXTUREFILTERTYPE filter) override;
    HRESULT STDMETHODCALLTYPE ColorFill(IDirect3DSurface9* s, const RECT* rect, D3DCOLOR color) override;
    HRESULT STDMETHODCALLTYPE CreateOffscreenPlainSurface(UINT w, UINT h, D3DFORMAT fmt, D3DPOOL pool, IDirect3DSurface9** out, HANDLE* shared) override;
    HRESULT STDMETHODCALLTYPE SetRenderTarget(DWORD i, IDirect3DSurface9* s) override;
    HRESULT STDMETHODCALLTYPE GetRenderTarget(DWORD i, IDirect3DSurface9** out) override;
    HRESULT STDMETHODCALLTYPE SetDepthStencilSurface(IDirect3DSurface9* s) override;
    HRESULT STDMETHODCALLTYPE GetDepthStencilSurface(IDirect3DSurface9** out) override;
    HRESULT STDMETHODCALLTYPE BeginScene() override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE EndScene() override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE Clear(DWORD count, const D3DRECT* rects, DWORD flags, D3DCOLOR color, float z, DWORD stencil) override;
    HRESULT STDMETHODCALLTYPE SetTransform(D3DTRANSFORMSTATETYPE t, const D3DMATRIX* m) override;
    HRESULT STDMETHODCALLTYPE GetTransform(D3DTRANSFORMSTATETYPE t, D3DMATRIX* m) override;
    HRESULT STDMETHODCALLTYPE MultiplyTransform(D3DTRANSFORMSTATETYPE t, const D3DMATRIX* m) override;
    HRESULT STDMETHODCALLTYPE SetViewport(const D3DVIEWPORT9* vp) override;
    HRESULT STDMETHODCALLTYPE GetViewport(D3DVIEWPORT9* vp) override { if (!vp) return D3DERR_INVALIDCALL; *vp = st_.vp; return D3D_OK; }
    HRESULT STDMETHODCALLTYPE SetMaterial(const D3DMATERIAL9* m) override;
    HRESULT STDMETHODCALLTYPE GetMaterial(D3DMATERIAL9* m) override { if (!m) return D3DERR_INVALIDCALL; *m = st_.material; return D3D_OK; }
    HRESULT STDMETHODCALLTYPE SetLight(DWORD i, const D3DLIGHT9* l) override;
    HRESULT STDMETHODCALLTYPE GetLight(DWORD i, D3DLIGHT9* l) override;
    HRESULT STDMETHODCALLTYPE LightEnable(DWORD i, WINBOOL e) override;
    HRESULT STDMETHODCALLTYPE GetLightEnable(DWORD i, WINBOOL* e) override;
    HRESULT STDMETHODCALLTYPE SetClipPlane(DWORD i, const float* p) override;
    HRESULT STDMETHODCALLTYPE GetClipPlane(DWORD i, float* p) override;
    HRESULT STDMETHODCALLTYPE SetRenderState(D3DRENDERSTATETYPE s, DWORD v) override;
    HRESULT STDMETHODCALLTYPE GetRenderState(D3DRENDERSTATETYPE s, DWORD* v) override;
    HRESULT STDMETHODCALLTYPE CreateStateBlock(D3DSTATEBLOCKTYPE t, IDirect3DStateBlock9** out) override;
    HRESULT STDMETHODCALLTYPE BeginStateBlock() override;
    HRESULT STDMETHODCALLTYPE EndStateBlock(IDirect3DStateBlock9** out) override;
    HRESULT STDMETHODCALLTYPE SetClipStatus(const D3DCLIPSTATUS9*) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE GetClipStatus(D3DCLIPSTATUS9* s) override { if (s) memset(s, 0, sizeof *s); return D3D_OK; }
    HRESULT STDMETHODCALLTYPE GetTexture(DWORD stage, IDirect3DBaseTexture9** out) override;
    HRESULT STDMETHODCALLTYPE SetTexture(DWORD stage, IDirect3DBaseTexture9* t) override;
    HRESULT STDMETHODCALLTYPE GetTextureStageState(DWORD stage, D3DTEXTURESTAGESTATETYPE t, DWORD* v) override;
    HRESULT STDMETHODCALLTYPE SetTextureStageState(DWORD stage, D3DTEXTURESTAGESTATETYPE t, DWORD v) override;
    HRESULT STDMETHODCALLTYPE GetSamplerState(DWORD s, D3DSAMPLERSTATETYPE t, DWORD* v) override;
    HRESULT STDMETHODCALLTYPE SetSamplerState(DWORD s, D3DSAMPLERSTATETYPE t, DWORD v) override;
    HRESULT STDMETHODCALLTYPE ValidateDevice(DWORD* passes) override { if (passes) *passes = 1; return D3D_OK; }
    HRESULT STDMETHODCALLTYPE SetPaletteEntries(UINT, const PALETTEENTRY*) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE GetPaletteEntries(UINT, PALETTEENTRY*) override { return D3DERR_INVALIDCALL; }
    HRESULT STDMETHODCALLTYPE SetCurrentTexturePalette(UINT) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE GetCurrentTexturePalette(UINT* p) override { if (p) *p = 0; return D3D_OK; }
    HRESULT STDMETHODCALLTYPE SetScissorRect(const RECT* r) override;
    HRESULT STDMETHODCALLTYPE GetScissorRect(RECT* r) override { if (!r) return D3DERR_INVALIDCALL; *r = st_.scissor; return D3D_OK; }
    HRESULT STDMETHODCALLTYPE SetSoftwareVertexProcessing(WINBOOL s) override { swvp_ = s; return D3D_OK; }
    WINBOOL STDMETHODCALLTYPE GetSoftwareVertexProcessing() override { return swvp_; }
    HRESULT STDMETHODCALLTYPE SetNPatchMode(float n) override { st_.npatch = n; return D3D_OK; }
    float STDMETHODCALLTYPE GetNPatchMode() override { return st_.npatch; }
    HRESULT STDMETHODCALLTYPE DrawPrimitive(D3DPRIMITIVETYPE t, UINT start, UINT count) override;
    HRESULT STDMETHODCALLTYPE DrawIndexedPrimitive(D3DPRIMITIVETYPE t, INT base, UINT min_index, UINT num_vertices, UINT start, UINT count) override;
    HRESULT STDMETHODCALLTYPE DrawPrimitiveUP(D3DPRIMITIVETYPE t, UINT count, const void* data, UINT stride) override;
    HRESULT STDMETHODCALLTYPE DrawIndexedPrimitiveUP(D3DPRIMITIVETYPE t, UINT min_index, UINT num_vertices, UINT count, const void* indices, D3DFORMAT ifmt, const void* data, UINT stride) override;
    HRESULT STDMETHODCALLTYPE ProcessVertices(UINT, UINT, UINT, IDirect3DVertexBuffer9*, IDirect3DVertexDeclaration9*, DWORD) override;
    HRESULT STDMETHODCALLTYPE CreateVertexDeclaration(const D3DVERTEXELEMENT9* elems, IDirect3DVertexDeclaration9** out) override;
    HRESULT STDMETHODCALLTYPE SetVertexDeclaration(IDirect3DVertexDeclaration9* d) override;
    HRESULT STDMETHODCALLTYPE GetVertexDeclaration(IDirect3DVertexDeclaration9** out) override;
    HRESULT STDMETHODCALLTYPE SetFVF(DWORD fvf) override;
    HRESULT STDMETHODCALLTYPE GetFVF(DWORD* fvf) override { if (!fvf) return D3DERR_INVALIDCALL; *fvf = st_.fvf; return D3D_OK; }
    HRESULT STDMETHODCALLTYPE CreateVertexShader(const DWORD* code, IDirect3DVertexShader9** out) override;
    HRESULT STDMETHODCALLTYPE SetVertexShader(IDirect3DVertexShader9* s) override;
    HRESULT STDMETHODCALLTYPE GetVertexShader(IDirect3DVertexShader9** out) override;
    HRESULT SetVertexShaderConstantF_(UINT r, const float* d, UINT n);
    HRESULT GetVertexShaderConstantF_(UINT r, float* d, UINT n);
    HRESULT STDMETHODCALLTYPE SetVertexShaderConstantF(UINT r, const float* d, UINT n) override;
    HRESULT STDMETHODCALLTYPE GetVertexShaderConstantF(UINT r, float* d, UINT n) override;
    HRESULT STDMETHODCALLTYPE SetVertexShaderConstantI(UINT r, const int* d, UINT n) override;
    HRESULT STDMETHODCALLTYPE GetVertexShaderConstantI(UINT r, int* d, UINT n) override;
    HRESULT STDMETHODCALLTYPE SetVertexShaderConstantB(UINT r, const WINBOOL* d, UINT n) override;
    HRESULT STDMETHODCALLTYPE GetVertexShaderConstantB(UINT r, WINBOOL* d, UINT n) override;
    HRESULT STDMETHODCALLTYPE SetStreamSource(UINT i, IDirect3DVertexBuffer9* vb, UINT offset, UINT stride) override;
    HRESULT STDMETHODCALLTYPE GetStreamSource(UINT i, IDirect3DVertexBuffer9** vb, UINT* offset, UINT* stride) override;
    HRESULT STDMETHODCALLTYPE SetStreamSourceFreq(UINT i, UINT div) override;
    HRESULT STDMETHODCALLTYPE GetStreamSourceFreq(UINT i, UINT* div) override;
    HRESULT STDMETHODCALLTYPE SetIndices(IDirect3DIndexBuffer9* ib) override;
    HRESULT STDMETHODCALLTYPE GetIndices(IDirect3DIndexBuffer9** out) override;
    HRESULT STDMETHODCALLTYPE CreatePixelShader(const DWORD* code, IDirect3DPixelShader9** out) override;
    HRESULT STDMETHODCALLTYPE SetPixelShader(IDirect3DPixelShader9* s) override;
    HRESULT STDMETHODCALLTYPE GetPixelShader(IDirect3DPixelShader9** out) override;
    HRESULT STDMETHODCALLTYPE SetPixelShaderConstantF(UINT r, const float* d, UINT n) override;
    HRESULT STDMETHODCALLTYPE GetPixelShaderConstantF(UINT r, float* d, UINT n) override;
    HRESULT STDMETHODCALLTYPE SetPixelShaderConstantI(UINT r, const int* d, UINT n) override;
    HRESULT STDMETHODCALLTYPE GetPixelShaderConstantI(UINT r, int* d, UINT n) override;
    HRESULT STDMETHODCALLTYPE SetPixelShaderConstantB(UINT r, const WINBOOL* d, UINT n) override;
    HRESULT STDMETHODCALLTYPE GetPixelShaderConstantB(UINT r, WINBOOL* d, UINT n) override;
    HRESULT STDMETHODCALLTYPE DrawRectPatch(UINT, const float*, const D3DRECTPATCH_INFO*) override { return D3DERR_INVALIDCALL; }
    HRESULT STDMETHODCALLTYPE DrawTriPatch(UINT, const float*, const D3DTRIPATCH_INFO*) override { return D3DERR_INVALIDCALL; }
    HRESULT STDMETHODCALLTYPE DeletePatch(UINT) override { return D3DERR_INVALIDCALL; }
    HRESULT STDMETHODCALLTYPE CreateQuery(D3DQUERYTYPE t, IDirect3DQuery9** out) override;

    // ---- internal API (resources, queries, state blocks) ----
    MTL::Device* mtl() const { return mtl_; }
    std::recursive_mutex& mutex() { return mutex_; }
    uint64_t CurrentSerial() const { return serial_; }
    uint64_t CompletedSerial() const { return completed_.load(std::memory_order_acquire); }
    bool InFlight(const GpuUse& u) const { return u.serial > CompletedSerial(); }
    void WaitFor(uint64_t serial);             // submits first if serial is the current frame's
    void Flush();                              // commit what is recorded (no present)
    Allocation Upload(size_t size, size_t align = 16) { return ring_->Alloc(size, align); }
    // texture upload from a CPU-visible buffer; inline (in the frame) when the texture is already used by it
    void CopyBufferToTexture(TexStorage* st, MTL::Buffer* buf, size_t offset, uint32_t pitch, uint32_t slice,
                             UINT face, UINT level, MTL::Origin origin, MTL::Size size);
    void CopyTextureToBuffer(TexStorage* st, UINT face, UINT level, MTL::Buffer* buf, size_t offset, uint32_t pitch, uint32_t slice);
    void GenerateMips(TexStorage* st);
    MTL::BlitCommandEncoder* CopyTextureEncoder(TexStorage* st);  // encoder ordered right for work on st
    MTL::Buffer* NewBuffer(size_t size);  // shared storage
    void RetireBuffer(MTL::Buffer* b, uint64_t serial);
    void OnResourceDestroyed(const void* p);
    Allocation VisibilitySlot();
    void BeginOcclusion(Query* q);
    void EndOcclusion(Query* q);
    void ApplyStateBlock(StateBlock* sb);
    void CaptureStateBlock(StateBlock* sb);
    State& state() { return st_; }
    const D3DPRESENT_PARAMETERS& present_params() const { return pp_; }
    Surface* backbuffer() const { return backbuffer_; }
    Direct3D9* d3d() const { return d3d_; }
    bool supports_bc() const { return bc_; }

private:
    bool ok_ = false;
    Direct3D9* d3d_;
    MTL::Device* mtl_;
    MTL::CommandQueue* queue_ = nullptr;
    CA::MetalLayer* layer_ = nullptr;
    HWND window_;
    DWORD flags_;
    D3DPRESENT_PARAMETERS pp_{};
    std::recursive_mutex mutex_;
    std::atomic<int> live_{0};
    std::atomic<bool> zombie_{false};
    void DropInternal();
    bool bc_ = false;
    WINBOOL cursor_ = FALSE, swvp_ = FALSE;
    D3DGAMMARAMP gamma_{};

    // submission
    MTL::CommandBuffer* cmd_ = nullptr;
    MTL::CommandBuffer* upload_cmd_ = nullptr;
    MTL::BlitCommandEncoder* upload_blit_ = nullptr;
    MTL::RenderCommandEncoder* enc_ = nullptr;
    MTL::BlitCommandEncoder* blit_ = nullptr;
    uint64_t serial_ = 1;                       // serial of cmd_
    std::atomic<uint64_t> completed_{0};
    std::mutex done_m_;
    std::condition_variable done_cv_;
    std::unique_ptr<Ring> ring_;
    std::vector<std::pair<MTL::Buffer*, uint64_t>> retired_buffers_;
    std::multimap<size_t, MTL::Buffer*> free_buffers_;
    void BeginCommandBuffer();
    void Submit(MTL::Drawable* drawable);
    void EndEncoders();
    MTL::BlitCommandEncoder* Blit();            // inline blit encoder (ends the render pass)
    MTL::BlitCommandEncoder* UploadBlit();      // encoder in the upload command buffer
    void Recycle();

    // swap chain
    Surface* backbuffer_ = nullptr;
    Surface* auto_ds_ = nullptr;
    SwapChain* swapchain_ = nullptr;
    bool CreateBackbuffer();
    void ReleaseBackbuffer();

    // render pass
    Surface* rt_[4] = {};
    Surface* ds_ = nullptr;
    bool pass_dirty_ = true;
    bool pass_drawn_ = false;                   // the open pass has draws (no load-action clears any more)
    struct PendingClear { bool color[4] = {}; float rgba[4] = {}; bool depth = false; float z = 1; bool stencil = false; uint32_t s = 0; };
    PendingClear pending_clear_;
    void BeginPass();
    MTL::RenderCommandEncoder* Encoder();
    uint32_t pass_width_ = 0, pass_height_ = 0;
    MTL::PixelFormat pass_color_[4] = {};
    MTL::PixelFormat pass_depth_ = MTL::PixelFormatInvalid, pass_stencil_ = MTL::PixelFormatInvalid;
    uint32_t pass_samples_ = 1;
    bool pass_srgb_ = false;
    // Occlusion query results. They used to live in the frame's ring memory, which is handed out again as soon as
    // the frame's command buffer completes: a query read a frame or two later could find other data there (one-frame
    // washed-out frames, people missing for a frame). A single buffer shared by all passes does not work either:
    // Apple GPUs reset the visibility buffer of a pass when it begins, wiping results of earlier passes (objects
    // culled for good). So every pass gets its own 512-slot buffer from a pool, reused only kVisBufs passes later.
    static constexpr uint32_t kVisSlotsPerPass = 512, kVisBufs = 1024;
    struct VisBuf { MTL::Buffer* buf; uint64_t serial; };
    std::vector<VisBuf> vis_bufs_;
    size_t vis_cur_ = 0;
    uint32_t vis_used_ = 0;
    std::vector<Query*> active_occlusion_;

    // state
    State st_;
    Light lights_[8];
    StateBlock* recording_ = nullptr;
    void Mark(const std::function<void(StateMask&)>& f);
    void SetDefaultState();
    bool srgb_write_ = false;

    // draw
    struct DrawCall {
        MTL::PrimitiveType prim;
        uint32_t count = 0;          // vertices or indices
        bool indexed = false;
        MTL::Buffer* ibuf = nullptr;
        size_t ioffset = 0;
        MTL::IndexType itype = MTL::IndexTypeUInt16;
        int32_t base_vertex = 0;
        uint32_t start_vertex = 0;
        uint32_t instances = 1;
        bool up = false;             // UP draw: stream 0 replaced
        MTL::Buffer* up_buf = nullptr;
        size_t up_offset = 0;
        uint32_t up_stride = 0;
    };
    bool PrepareDraw(D3DPRIMITIVETYPE prim, DrawCall& dc);
    bool PrepareDrawImpl(D3DPRIMITIVETYPE prim, DrawCall& dc);
public:
    // Frame capture (D3D9METAL_CAPTURE="frame[,frame...]"): every draw, clear, target change and texture lock of
    // those frames goes to the log with its state.
    bool capturing() const { return capturing_; }
    void CaptureLog(const char* fmt, ...) __attribute__((format(printf, 2, 3)));
private:
    bool capturing_ = false;
    uint64_t frame_no_ = 0;
    uint32_t capture_draw_ = 0;
    std::vector<uint64_t> capture_frames_;
    const std::string* cap_vs_msl_ = nullptr;
    const std::string* cap_ps_msl_ = nullptr;
    std::set<uint64_t> cap_dumped_;
    std::vector<std::string> cap_lines_;   // the frame being captured, written out at Present if it is worth it
    bool cap_done_ = false;
    void CaptureDumpMsl(const char* what, uint32_t id, const std::string* msl);
    void CaptureFrameStart();
    std::string DescribeSurface(IDirect3DSurface9* s);
    std::string DescribeTexture(IDirect3DBaseTexture9* t);
    void Draw(DrawCall& dc);
    uint32_t InstanceCount() const;

    // pipelines
    std::unordered_map<PipelineKey, MTL::RenderPipelineState*, KeyHash> pipelines_;
    std::unordered_map<PipelineKey, std::shared_ptr<PendingPipeline>, KeyHash> pending_pipelines_;
    PipelineKey last_pso_key_{};
    MTL::RenderPipelineState* last_pso_ = nullptr;  // the last pipeline looked up (most draws repeat it)
    bool SettlePipeline(const PipelineKey& key);  // moves a finished one into pipelines_; false: still building
    std::unordered_map<uint64_t, MTL::DepthStencilState*> ds_states_;
    std::unordered_map<uint64_t, MTL::SamplerState*> samplers_;
    std::unordered_map<uint64_t, VertexDecl*> fvf_decls_;
    MTL::Buffer* zero_buf_ = nullptr;
    MTL::Texture* dummy_[4] = {};               // 2D, cube, 3D, depth 2D
    uint32_t next_shader_id_ = 1;
    VertexShader* ffp_vs_ = nullptr;            // current fixed function shaders (owned by caches)
    PixelShader* ffp_ps_ = nullptr;
    std::unordered_map<uint64_t, VertexShader*> ffp_vs_cache_;
    std::unordered_map<uint64_t, PixelShader*> ffp_ps_cache_;
    VertexShader* FfpVertexShader(VertexDecl* decl);
    PixelShader* FfpPixelShader();
    float ffp_vsc_[16][4] = {};                 // fixed function vertex constants
    float ffp_psc_[8][4] = {};
    MTL::Function* Compile(const std::string& msl, const std::string& label, std::string* err);
    std::shared_ptr<PendingCompile> CompileAsync(const std::string& msl, const std::string& label);
    bool Settle(ShaderVariant& v);  // a variant's compile done (waits within the frame's budget); false: still running
    std::chrono::steady_clock::duration compile_wait_{};  // waited for compiles this frame (Present resets it)
    uint64_t drawable_wait_us_ = 0;  // time in nextDrawable since the last frame report
    MTL::Function* VsVariant(VertexShader* vs, const VsKey& key);
    ShaderVariant* PsVariant(PixelShader* ps, const PsKey& key);
    MTL::RenderPipelineState* Pipeline(const PipelineKey& key, MTL::Function* vs, MTL::Function* ps, VertexDecl* decl, const ShaderInfo& vsinfo, const uint32_t* strides);
    MTL::DepthStencilState* DepthStencil();
    MTL::SamplerState* Sampler(int s);
    MTL::Texture* TextureFor(int sampler, TexType want, bool* depth_compare, bool* depth_fetch);
    VertexDecl* DeclForFvf(DWORD fvf);
    // cached encoder state
    struct EncState {
        MTL::RenderPipelineState* pso = nullptr;
        MTL::DepthStencilState* dss = nullptr;
        int cull = -1, fill = -1;
        uint32_t stencil_ref = 0xffffffff;
        float bias[3] = {NAN, NAN, NAN};
        MTL::Viewport vp{};
        MTL::ScissorRect sc{};
        bool vp_set = false, sc_set = false;
        uint32_t blend_color = 0xffffffff;
        bool blend_set = false;
    } es_;
    bool vs_consts_dirty_ = true, ps_consts_dirty_ = true;
    void* last_vs_ = nullptr;
    void* last_ps_ = nullptr;

    // utility passes (clears, blits, present)
    MTL::Library* util_lib_ = nullptr;
    std::unordered_map<uint64_t, MTL::RenderPipelineState*> util_pso_;
    MTL::RenderPipelineState* UtilPipeline(int kind, const MTL::PixelFormat* color, int ncolor, MTL::PixelFormat depth,
                                           MTL::PixelFormat stencil, uint32_t samples, uint32_t write_mask);
    void ClearQuad(DWORD count, const D3DRECT* rects, DWORD flags, D3DCOLOR color, float z, DWORD stencil);
    bool BlitQuad(MTL::Texture* src, const MTL::Region& src_region, MTL::Texture* dst, uint32_t dst_level, uint32_t dst_slice,
                  const MTL::Region& dst_region, bool linear, MTL::Drawable* to_drawable = nullptr);
    MTL::SamplerState* point_sampler_ = nullptr;
    MTL::SamplerState* linear_sampler_ = nullptr;

    friend class SwapChain;
    friend class StateBlock;
};

}  // namespace d3d9mtl
