// Direct3D 9 for the guest: COM wrappers in guest memory around the host objects of src/metal.
//
// A wrapper is 24 bytes of guest heap: vtable (guest address of a table of thunks), magic, interface id, and the
// host object's pointer. The handlers (d3d9_bridge.inc, generated) convert arguments and call the host method.
// Memory the game writes through Lock* lives in guest memory: a staging block, copied from the host resource when
// the lock may be read and back to it on Unlock.
#include <map>
#include <mutex>
#include <unordered_map>

#include <d3d9.h>

#include <algorithm>
#include <atomic>

#include "runtime.h"

// src/metal/d3d9_formats.cpp: bytes a locked rectangle of a format spans (pitch * (rows - 1) + one row)
extern "C" uint32_t D3D9Metal_LockedBytes(D3DFORMAT fmt, uint32_t w, uint32_t h, uint32_t pitch);
namespace rt {
uint32_t MainWindow();  // user32.cpp
}

using namespace rt;

namespace {

struct BridgeMethod {
    const char* name;
    ImportFn fn;
    uint32_t arg_bytes;
};
struct BridgeInterface {
    const BridgeMethod* methods;
    size_t count;
};

constexpr uint32_t kMagic = 0x4d4f4348u;  // "HCOM"
std::mutex g_mutex;
std::unordered_map<void*, uint32_t> g_wrappers;  // host object -> guest wrapper
uint32_t g_vtables[32];
void* g_host_window = nullptr;

template <typename T>
T* GPtr(uint32_t a) { return a ? reinterpret_cast<T*>(g_mem + a) : nullptr; }

void* HostWindow(uint32_t) { return g_host_window; }

template <typename T>
T* HostOf(uint32_t w) {
    if (!w) return nullptr;
    if (R32(w + 4) != kMagic) Fatal("d3d9 bridge: %08x is not a wrapper", w);
    void* p;
    memcpy(&p, Ptr(w + 16), sizeof p);
    return static_cast<T*>(p);
}

uint32_t Wrap(void* host, int iface) {
    if (!host) return 0;
    std::lock_guard<std::mutex> l(g_mutex);
    auto it = g_wrappers.find(host);
    if (it != g_wrappers.end() && int(R32(it->second + 8)) == iface) return it->second;
    const uint32_t w = HeapAllocate(24, true);
    W32(w, g_vtables[iface]);
    W32(w + 4, kMagic);
    W32(w + 8, uint32_t(iface));
    memcpy(Ptr(w + 16), &host, sizeof host);
    g_wrappers[host] = w;
    return w;
}

void ForgetWrapper(uint32_t w) {
    std::lock_guard<std::mutex> l(g_mutex);
    void* p;
    memcpy(&p, Ptr(w + 16), sizeof p);
    auto it = g_wrappers.find(p);
    if (it != g_wrappers.end() && it->second == w) g_wrappers.erase(it);
    W32(w + 4, 0xdeadc0deu);  // a use after the last Release stops with a message
}

uint32_t WrapHost(IDirect3D9* p);
uint32_t WrapHost(IDirect3DDevice9* p);
uint32_t WrapHost(IDirect3DSwapChain9* p);
uint32_t WrapHost(IDirect3DSurface9* p);
uint32_t WrapHost(IDirect3DVolume9* p);
uint32_t WrapHost(IDirect3DTexture9* p);
uint32_t WrapHost(IDirect3DCubeTexture9* p);
uint32_t WrapHost(IDirect3DVolumeTexture9* p);
uint32_t WrapHost(IDirect3DVertexBuffer9* p);
uint32_t WrapHost(IDirect3DIndexBuffer9* p);
uint32_t WrapHost(IDirect3DVertexDeclaration9* p);
uint32_t WrapHost(IDirect3DVertexShader9* p);
uint32_t WrapHost(IDirect3DPixelShader9* p);
uint32_t WrapHost(IDirect3DStateBlock9* p);
uint32_t WrapHost(IDirect3DQuery9* p);
uint32_t WrapHost(IDirect3DBaseTexture9* p);

}  // namespace

#include "d3d9_bridge.inc"

namespace {

uint32_t WrapHost(IDirect3D9* p) { return Wrap(p, kIDirect3D9_Id); }
uint32_t WrapHost(IDirect3DDevice9* p) { return Wrap(p, kIDirect3DDevice9_Id); }
uint32_t WrapHost(IDirect3DSwapChain9* p) { return Wrap(p, kIDirect3DSwapChain9_Id); }
uint32_t WrapHost(IDirect3DSurface9* p) { return Wrap(p, kIDirect3DSurface9_Id); }
uint32_t WrapHost(IDirect3DVolume9* p) { return Wrap(p, kIDirect3DVolume9_Id); }
uint32_t WrapHost(IDirect3DTexture9* p) { return Wrap(p, kIDirect3DTexture9_Id); }
uint32_t WrapHost(IDirect3DCubeTexture9* p) { return Wrap(p, kIDirect3DCubeTexture9_Id); }
uint32_t WrapHost(IDirect3DVolumeTexture9* p) { return Wrap(p, kIDirect3DVolumeTexture9_Id); }
uint32_t WrapHost(IDirect3DVertexBuffer9* p) { return Wrap(p, kIDirect3DVertexBuffer9_Id); }
uint32_t WrapHost(IDirect3DIndexBuffer9* p) { return Wrap(p, kIDirect3DIndexBuffer9_Id); }
uint32_t WrapHost(IDirect3DVertexDeclaration9* p) { return Wrap(p, kIDirect3DVertexDeclaration9_Id); }
uint32_t WrapHost(IDirect3DVertexShader9* p) { return Wrap(p, kIDirect3DVertexShader9_Id); }
uint32_t WrapHost(IDirect3DPixelShader9* p) { return Wrap(p, kIDirect3DPixelShader9_Id); }
uint32_t WrapHost(IDirect3DStateBlock9* p) { return Wrap(p, kIDirect3DStateBlock9_Id); }
uint32_t WrapHost(IDirect3DQuery9* p) { return Wrap(p, kIDirect3DQuery9_Id); }
uint32_t WrapHost(IDirect3DBaseTexture9* p) {
    if (!p) return 0;
    switch (p->GetType()) {
        case D3DRTYPE_CUBETEXTURE: return Wrap(p, kIDirect3DCubeTexture9_Id);
        case D3DRTYPE_VOLUMETEXTURE: return Wrap(p, kIDirect3DVolumeTexture9_Id);
        default: return Wrap(p, kIDirect3DTexture9_Id);
    }
}

}  // namespace

namespace {

// ---- structures with HWND or pointer members ----
// D3DPRESENT_PARAMETERS (32-bit): 7 dwords, HWND at 28, then 6 dwords: 56 bytes
D3DPRESENT_PARAMETERS PpFromGuest(uint32_t g) {
    D3DPRESENT_PARAMETERS p{};
    p.BackBufferWidth = R32(g);
    p.BackBufferHeight = R32(g + 4);
    p.BackBufferFormat = D3DFORMAT(R32(g + 8));
    p.BackBufferCount = R32(g + 12);
    p.MultiSampleType = D3DMULTISAMPLE_TYPE(R32(g + 16));
    p.MultiSampleQuality = R32(g + 20);
    p.SwapEffect = D3DSWAPEFFECT(R32(g + 24));
    p.hDeviceWindow = HWND(g_host_window);
    p.Windowed = R32(g + 32);
    p.EnableAutoDepthStencil = R32(g + 36);
    p.AutoDepthStencilFormat = D3DFORMAT(R32(g + 40));
    p.Flags = R32(g + 44);
    p.FullScreen_RefreshRateInHz = R32(g + 48);
    p.PresentationInterval = R32(g + 52);
    return p;
}
void PpToGuest(const D3DPRESENT_PARAMETERS& p, uint32_t g) {
    W32(g, p.BackBufferWidth);
    W32(g + 4, p.BackBufferHeight);
    W32(g + 8, uint32_t(p.BackBufferFormat));
    W32(g + 12, p.BackBufferCount);
    W32(g + 16, uint32_t(p.MultiSampleType));
    W32(g + 20, p.MultiSampleQuality);
    W32(g + 24, uint32_t(p.SwapEffect));
    W32(g + 32, uint32_t(p.Windowed));
    W32(g + 36, uint32_t(p.EnableAutoDepthStencil));
    W32(g + 40, uint32_t(p.AutoDepthStencilFormat));
    W32(g + 44, p.Flags);
    W32(g + 48, p.FullScreen_RefreshRateInHz);
    W32(g + 52, p.PresentationInterval);
}

// ---- staging for Lock* ----
struct Staging {
    uint32_t guest = 0, size = 0;
    uint8_t* host = nullptr;
};
std::mutex g_lock_mutex;
std::map<std::pair<uint32_t, uint32_t>, Staging> g_locks;  // (wrapper, sub-resource) -> staging

uint32_t StageLock(uint32_t w, uint32_t sub, void* host, uint32_t size, bool copy_in) {
    Staging s;
    s.guest = HeapAllocate(size ? size : 1);
    s.size = size;
    s.host = static_cast<uint8_t*>(host);
    if (copy_in && host && size) memcpy(Ptr(s.guest), host, size);
    std::lock_guard<std::mutex> l(g_lock_mutex);
    auto& slot = g_locks[{w, sub}];
    if (slot.guest) HeapRelease(slot.guest);  // locked twice: keep the newest
    slot = s;
    return s.guest;
}

void StageUnlock(uint32_t w, uint32_t sub) {
    Staging s;
    {
        std::lock_guard<std::mutex> l(g_lock_mutex);
        auto it = g_locks.find({w, sub});
        if (it == g_locks.end()) return;
        s = it->second;
        g_locks.erase(it);
    }
    if (s.host && s.size) memcpy(s.host, Ptr(s.guest), s.size);
    HeapRelease(s.guest);
}

// bytes a locked rectangle spans: pitch * (rows - 1) + one row
uint32_t RectBytes(D3DFORMAT fmt, uint32_t w, uint32_t h, uint32_t pitch) {
    return D3D9Metal_LockedBytes(fmt, w, h, pitch);
}

uint32_t LockRectCommon(Ctx* c, uint32_t w, uint32_t sub, const D3DSURFACE_DESC& d, uint32_t out, uint32_t rect,
                        DWORD flags, HRESULT hr, const D3DLOCKED_RECT& lr) {
    if (FAILED(hr)) return uint32_t(hr);
    uint32_t rw = d.Width, rh = d.Height;
    if (rect) {
        rw = R32(rect + 8) - R32(rect);
        rh = R32(rect + 12) - R32(rect + 4);
    }
    const uint32_t size = RectBytes(d.Format, rw, rh, uint32_t(lr.Pitch));
    const uint32_t g = StageLock(w, sub, lr.pBits, size, !(flags & D3DLOCK_DISCARD));
    W32(out, uint32_t(lr.Pitch));
    W32(out + 4, g);
    (void)c;
    return D3D_OK;
}

}  // namespace

// ---- hand-written handlers ----
static uint32_t BridgeQueryInterface(Ctx* c, int iface) {
    const uint32_t self = Arg(c, 0), out = Arg(c, 2);
    if (out) W32(out, 0);
    IUnknown* host = HostOf<IUnknown>(self);
    void* got = nullptr;
    const HRESULT hr = host->QueryInterface(*GPtr<const GUID>(Arg(c, 1)), &got);
    if (FAILED(hr) || !got) return uint32_t(hr ? hr : E_NOINTERFACE);
    if (got == host) {
        if (out) W32(out, Wrap(got, iface));
        return S_OK;
    }
    static_cast<IUnknown*>(got)->Release();
    return uint32_t(E_NOINTERFACE);
}

static uint32_t B_IDirect3D9_CreateDevice(Ctx* c) {
    D3DPRESENT_PARAMETERS pp = PpFromGuest(Arg(c, 5));
    IDirect3DDevice9* dev = nullptr;
    const HRESULT hr = HostOf<IDirect3D9>(Arg(c, 0))->CreateDevice(Arg(c, 1), D3DDEVTYPE(Arg(c, 2)),
                                                                   HWND(g_host_window), Arg(c, 4), &pp, &dev);
    PpToGuest(pp, Arg(c, 5));
    W32(Arg(c, 6), WrapHost(dev));
    Log("d3d9: CreateDevice %ux%u -> %08x", pp.BackBufferWidth, pp.BackBufferHeight, uint32_t(hr));
    return uint32_t(hr);
}
static uint32_t B_IDirect3DDevice9_Reset(Ctx* c) {
    D3DPRESENT_PARAMETERS pp = PpFromGuest(Arg(c, 1));
    const HRESULT hr = HostOf<IDirect3DDevice9>(Arg(c, 0))->Reset(&pp);
    PpToGuest(pp, Arg(c, 1));
    return uint32_t(hr);
}
static uint32_t B_IDirect3DDevice9_CreateAdditionalSwapChain(Ctx* c) {
    D3DPRESENT_PARAMETERS pp = PpFromGuest(Arg(c, 1));
    IDirect3DSwapChain9* sc = nullptr;
    const HRESULT hr = HostOf<IDirect3DDevice9>(Arg(c, 0))->CreateAdditionalSwapChain(&pp, &sc);
    PpToGuest(pp, Arg(c, 1));
    W32(Arg(c, 2), WrapHost(sc));
    return uint32_t(hr);
}
static uint32_t B_IDirect3DDevice9_GetCreationParameters(Ctx* c) {
    D3DDEVICE_CREATION_PARAMETERS p{};
    const HRESULT hr = HostOf<IDirect3DDevice9>(Arg(c, 0))->GetCreationParameters(&p);
    const uint32_t g = Arg(c, 1);
    W32(g, p.AdapterOrdinal);
    W32(g + 4, uint32_t(p.DeviceType));
    W32(g + 8, MainWindow());
    W32(g + 12, p.BehaviorFlags);
    return uint32_t(hr);
}
namespace native {
extern std::atomic<uint64_t> g_frames;
}
static uint32_t B_IDirect3DDevice9_Present(Ctx* c) {
    native::g_frames.fetch_add(1, std::memory_order_relaxed);
    return uint32_t(HostOf<IDirect3DDevice9>(Arg(c, 0))->Present(GPtr<const RECT>(Arg(c, 1)), GPtr<const RECT>(Arg(c, 2)),
                                                                  nullptr, nullptr));
}
static uint32_t B_IDirect3DSwapChain9_Present(Ctx* c) {
    return uint32_t(HostOf<IDirect3DSwapChain9>(Arg(c, 0))->Present(GPtr<const RECT>(Arg(c, 1)), GPtr<const RECT>(Arg(c, 2)),
                                                                     nullptr, nullptr, Arg(c, 5)));
}
static uint32_t B_IDirect3DSwapChain9_GetPresentParameters(Ctx* c) {
    D3DPRESENT_PARAMETERS pp{};
    const HRESULT hr = HostOf<IDirect3DSwapChain9>(Arg(c, 0))->GetPresentParameters(&pp);
    PpToGuest(pp, Arg(c, 1));
    W32(Arg(c, 1) + 28, MainWindow());
    return uint32_t(hr);
}
static uint32_t B_IDirect3DSurface9_GetContainer(Ctx* c) {
    if (Arg(c, 2)) W32(Arg(c, 2), 0);
    return uint32_t(E_NOINTERFACE);
}
static uint32_t B_IDirect3DVolume9_GetContainer(Ctx* c) {
    if (Arg(c, 2)) W32(Arg(c, 2), 0);
    return uint32_t(E_NOINTERFACE);
}
static uint32_t B_IDirect3DSurface9_GetDC(Ctx* c) {
    (void)c;
    return uint32_t(D3DERR_INVALIDCALL);
}

static uint32_t B_IDirect3DSurface9_LockRect(Ctx* c) {
    IDirect3DSurface9* s = HostOf<IDirect3DSurface9>(Arg(c, 0));
    D3DSURFACE_DESC d{};
    s->GetDesc(&d);
    D3DLOCKED_RECT lr{};
    const HRESULT hr = s->LockRect(&lr, GPtr<const RECT>(Arg(c, 2)), Arg(c, 3));
    return LockRectCommon(c, Arg(c, 0), 0, d, Arg(c, 1), Arg(c, 2), Arg(c, 3), hr, lr);
}
static uint32_t B_IDirect3DSurface9_UnlockRect(Ctx* c) {
    StageUnlock(Arg(c, 0), 0);
    return uint32_t(HostOf<IDirect3DSurface9>(Arg(c, 0))->UnlockRect());
}
static uint32_t B_IDirect3DTexture9_LockRect(Ctx* c) {
    IDirect3DTexture9* t = HostOf<IDirect3DTexture9>(Arg(c, 0));
    D3DSURFACE_DESC d{};
    t->GetLevelDesc(Arg(c, 1), &d);
    D3DLOCKED_RECT lr{};
    const HRESULT hr = t->LockRect(Arg(c, 1), &lr, GPtr<const RECT>(Arg(c, 3)), Arg(c, 4));
    return LockRectCommon(c, Arg(c, 0), Arg(c, 1), d, Arg(c, 2), Arg(c, 3), Arg(c, 4), hr, lr);
}
static uint32_t B_IDirect3DTexture9_UnlockRect(Ctx* c) {
    StageUnlock(Arg(c, 0), Arg(c, 1));
    return uint32_t(HostOf<IDirect3DTexture9>(Arg(c, 0))->UnlockRect(Arg(c, 1)));
}
static uint32_t B_IDirect3DCubeTexture9_LockRect(Ctx* c) {
    IDirect3DCubeTexture9* t = HostOf<IDirect3DCubeTexture9>(Arg(c, 0));
    D3DSURFACE_DESC d{};
    t->GetLevelDesc(Arg(c, 2), &d);
    D3DLOCKED_RECT lr{};
    const HRESULT hr = t->LockRect(D3DCUBEMAP_FACES(Arg(c, 1)), Arg(c, 2), &lr, GPtr<const RECT>(Arg(c, 4)), Arg(c, 5));
    return LockRectCommon(c, Arg(c, 0), Arg(c, 1) << 16 | Arg(c, 2), d, Arg(c, 3), Arg(c, 4), Arg(c, 5), hr, lr);
}
static uint32_t B_IDirect3DCubeTexture9_UnlockRect(Ctx* c) {
    StageUnlock(Arg(c, 0), Arg(c, 1) << 16 | Arg(c, 2));
    return uint32_t(HostOf<IDirect3DCubeTexture9>(Arg(c, 0))->UnlockRect(D3DCUBEMAP_FACES(Arg(c, 1)), Arg(c, 2)));
}

namespace {
uint32_t LockBoxCommon(uint32_t w, uint32_t sub, D3DFORMAT fmt, uint32_t width, uint32_t height, uint32_t depth,
                       uint32_t out, uint32_t box, DWORD flags, HRESULT hr, const D3DLOCKED_BOX& lb) {
    if (FAILED(hr)) return uint32_t(hr);
    if (box) {
        width = R32(box + 8) - R32(box);
        height = R32(box + 12) - R32(box + 4);
        depth = R32(box + 20) - R32(box + 16);
    }
    const uint32_t slice = RectBytes(fmt, width, height, uint32_t(lb.RowPitch));
    const uint32_t size = depth ? uint32_t(lb.SlicePitch) * (depth - 1) + slice : 0;
    const uint32_t g = StageLock(w, sub, lb.pBits, size, !(flags & D3DLOCK_DISCARD));
    W32(out, uint32_t(lb.RowPitch));
    W32(out + 4, uint32_t(lb.SlicePitch));
    W32(out + 8, g);
    return D3D_OK;
}
}  // namespace

static uint32_t B_IDirect3DVolume9_LockBox(Ctx* c) {
    IDirect3DVolume9* v = HostOf<IDirect3DVolume9>(Arg(c, 0));
    D3DVOLUME_DESC d{};
    v->GetDesc(&d);
    D3DLOCKED_BOX lb{};
    const HRESULT hr = v->LockBox(&lb, GPtr<const D3DBOX>(Arg(c, 2)), Arg(c, 3));
    return LockBoxCommon(Arg(c, 0), 0, d.Format, d.Width, d.Height, d.Depth, Arg(c, 1), Arg(c, 2), Arg(c, 3), hr, lb);
}
static uint32_t B_IDirect3DVolume9_UnlockBox(Ctx* c) {
    StageUnlock(Arg(c, 0), 0);
    return uint32_t(HostOf<IDirect3DVolume9>(Arg(c, 0))->UnlockBox());
}
static uint32_t B_IDirect3DVolumeTexture9_LockBox(Ctx* c) {
    IDirect3DVolumeTexture9* t = HostOf<IDirect3DVolumeTexture9>(Arg(c, 0));
    D3DVOLUME_DESC d{};
    t->GetLevelDesc(Arg(c, 1), &d);
    D3DLOCKED_BOX lb{};
    const HRESULT hr = t->LockBox(Arg(c, 1), &lb, GPtr<const D3DBOX>(Arg(c, 3)), Arg(c, 4));
    return LockBoxCommon(Arg(c, 0), Arg(c, 1), d.Format, d.Width, d.Height, d.Depth, Arg(c, 2), Arg(c, 3), Arg(c, 4), hr, lb);
}
static uint32_t B_IDirect3DVolumeTexture9_UnlockBox(Ctx* c) {
    StageUnlock(Arg(c, 0), Arg(c, 1));
    return uint32_t(HostOf<IDirect3DVolumeTexture9>(Arg(c, 0))->UnlockBox(Arg(c, 1)));
}

namespace {
template <typename T, typename Desc>
uint32_t LockBuffer(Ctx* c) {
    T* b = HostOf<T>(Arg(c, 0));
    Desc d{};
    b->GetDesc(&d);
    const uint32_t off = Arg(c, 1), flags = Arg(c, 4);
    uint32_t size = Arg(c, 2);
    if (!size || off + size > d.Size) size = off < d.Size ? d.Size - off : 0;
    void* p = nullptr;
    const HRESULT hr = b->Lock(off, size, &p, flags);
    if (FAILED(hr)) return uint32_t(hr);
    const bool copy_in = !(flags & (D3DLOCK_DISCARD | D3DLOCK_NOOVERWRITE)) && !(d.Usage & D3DUSAGE_WRITEONLY);
    W32(Arg(c, 3), StageLock(Arg(c, 0), 0, p, size, copy_in));
    return D3D_OK;
}
}  // namespace

static uint32_t B_IDirect3DVertexBuffer9_Lock(Ctx* c) { return LockBuffer<IDirect3DVertexBuffer9, D3DVERTEXBUFFER_DESC>(c); }
static uint32_t B_IDirect3DVertexBuffer9_Unlock(Ctx* c) {
    StageUnlock(Arg(c, 0), 0);
    return uint32_t(HostOf<IDirect3DVertexBuffer9>(Arg(c, 0))->Unlock());
}
static uint32_t B_IDirect3DIndexBuffer9_Lock(Ctx* c) { return LockBuffer<IDirect3DIndexBuffer9, D3DINDEXBUFFER_DESC>(c); }
static uint32_t B_IDirect3DIndexBuffer9_Unlock(Ctx* c) {
    StageUnlock(Arg(c, 0), 0);
    return uint32_t(HostOf<IDirect3DIndexBuffer9>(Arg(c, 0))->Unlock());
}

// ---- setup and the import ----
namespace {
void BuildVtables() {
    static bool done = false;
    if (done) return;
    done = true;
    for (int i = 0; i < kIfaceCount; ++i) {
        const BridgeInterface& bi = kInterfaces[i];
        const uint32_t vt = HeapAllocate(uint32_t(4 * bi.count));
        for (size_t k = 0; k < bi.count; ++k) {
            W32(vt + uint32_t(4 * k), HostThunk(bi.methods[k].name, bi.methods[k].fn, kStdcall, bi.methods[k].arg_bytes));
        }
        g_vtables[i] = vt;
    }
}
}  // namespace

extern "C" IDirect3D9* Direct3DCreate9(UINT sdk);

RT_IMPORT(d3d9, Direct3DCreate9) {
    BuildVtables();
    IDirect3D9* d = ::Direct3DCreate9(Arg(c, 0));
    Log("d3d9: Direct3DCreate9(%u) -> %p", Arg(c, 0), static_cast<void*>(d));
    return WrapHost(d);
}

void Bridge_SetHostWindow(void* w) { g_host_window = w; }
