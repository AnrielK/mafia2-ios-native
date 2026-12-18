// DirectSound 8 for the game's sound library: one device object, a primary buffer (format only) and secondary
// buffers in guest memory. The playing secondary buffer (the library's mixing ring) is read by the platform's audio
// device at the play cursor; the library writes ahead of the write cursor with Lock/Unlock, as on Windows.
#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>
#include <mutex>

#include "runtime.h"

namespace rt {
namespace {

constexpr uint32_t DS_OK = 0, DSERR_INVALIDPARAM = 0x80070057u, E_NOINTERFACE = 0x80004002u,
                   DSERR_NODRIVER = 0x88780078u;

struct Buffer {
    uint32_t obj = 0;
    bool primary = false;
    uint32_t data = 0, size = 0;
    uint8_t wfx[18] = {};  // WAVEFORMATEX (cbSize 0)
    uint32_t pos = 0;      // play cursor
    bool playing = false, looping = false;
    int32_t volume = 0;  // hundredths of a dB
    uint32_t refs = 1;
};

std::recursive_mutex g_ds_mutex;
std::map<uint32_t, Buffer> g_buffers;  // guest object -> buffer
uint32_t g_device_obj = 0, g_playing = 0;
uint32_t g_dev_rate = 0, g_dev_channels = 0, g_dev_bits = 0, g_dev_float = 0;
uint32_t g_lead = 4096;  // bytes the device may read at once: the write cursor is that far ahead

uint16_t L16(const uint8_t* p, int o) { return uint16_t(p[o] | p[o + 1] << 8); }
uint32_t L32(const uint8_t* p, int o) { return uint32_t(p[o] | p[o + 1] << 8 | p[o + 2] << 16 | uint32_t(p[o + 3]) << 24); }

void Pull(uint8_t* out, int len) {
    std::lock_guard<std::recursive_mutex> l(g_ds_mutex);
    auto it = g_buffers.find(g_playing);
    if (it == g_buffers.end() || !it->second.playing || !it->second.size) {
        memset(out, 0, size_t(len));
        return;
    }
    Buffer& b = it->second;
    int done = 0;
    while (done < len) {
        const uint32_t n = std::min<uint32_t>(b.size - b.pos, uint32_t(len - done));
        memcpy(out + done, Ptr(b.data + b.pos), n);
        done += int(n);
        b.pos += n;
        if (b.pos >= b.size) {
            b.pos = 0;
            if (!b.looping) {
                b.playing = false;
                memset(out + done, 0, size_t(len - done));
                break;
            }
        }
    }
    if (b.volume < 0) {  // DirectSound volume: attenuation in hundredths of a dB
        const float g = b.volume <= -10000 ? 0.f : std::pow(10.f, float(b.volume) / 2000.f);
        if (g_dev_float) {
            float* s = reinterpret_cast<float*>(out);
            for (int i = 0; i < len / 4; ++i) s[i] *= g;
        } else if (g_dev_bits == 16) {
            int16_t* s = reinterpret_cast<int16_t*>(out);
            for (int i = 0; i < len / 2; ++i) s[i] = int16_t(float(s[i]) * g);
        }
    }
}

bool StartDevice(const Buffer& b) {
    const uint16_t tag = L16(b.wfx, 0), ch = L16(b.wfx, 2), bits = L16(b.wfx, 14);
    const uint32_t rate = L32(b.wfx, 4);
    const bool flt = tag == 3;
    if (rate == g_dev_rate && ch == g_dev_channels && bits == g_dev_bits && flt == bool(g_dev_float)) return true;
    AudioOpenFn open = AudioOutputOpen();
    if (!open) return false;
    if (!open(0, int(rate), ch, flt ? kAudioF32 : bits == 8 ? kAudioU8 : kAudioS16, Pull)) return false;
    g_dev_rate = rate;
    g_dev_channels = ch;
    g_dev_bits = bits;
    g_dev_float = flt;
    g_lead = 1024u * ch * bits / 8 * 2;
    Log("DirectSound: playing %u ch %u Hz %u bit%s", ch, rate, bits, flt ? " float" : "");
    return true;
}

// ---- IDirectSoundBuffer8 ----
uint32_t B_QueryInterface(Ctx* c) {
    // IDirectSoundBuffer / IDirectSoundBuffer8: the same object; the 3D interfaces are not there
    const uint32_t iid = Arg(c, 1), out = Arg(c, 2);
    const uint32_t d1 = R32(iid);
    if (d1 == 0x279afa85u || d1 == 0x6825a449u) {  // IID_IDirectSoundBuffer, IID_IDirectSoundBuffer8
        W32(out, Arg(c, 0));
        std::lock_guard<std::recursive_mutex> l(g_ds_mutex);
        ++g_buffers[Arg(c, 0)].refs;
        return DS_OK;
    }
    W32(out, 0);
    return E_NOINTERFACE;
}
uint32_t B_AddRef(Ctx* c) {
    std::lock_guard<std::recursive_mutex> l(g_ds_mutex);
    auto it = g_buffers.find(Arg(c, 0));
    return it == g_buffers.end() ? 0 : ++it->second.refs;
}
uint32_t B_Release(Ctx* c) {
    std::lock_guard<std::recursive_mutex> l(g_ds_mutex);
    auto it = g_buffers.find(Arg(c, 0));
    if (it == g_buffers.end()) return 0;
    if (--it->second.refs) return it->second.refs;
    if (g_playing == Arg(c, 0)) g_playing = 0;
    if (it->second.data) HeapRelease(it->second.data);
    g_buffers.erase(it);
    return 0;
}
uint32_t B_GetCaps(Ctx* c) {  // DSBCAPS: dwSize, dwFlags, dwBufferBytes, dwUnlockTransferRate, dwPlayCpuOverhead
    std::lock_guard<std::recursive_mutex> l(g_ds_mutex);
    const Buffer& b = g_buffers[Arg(c, 0)];
    const uint32_t p = Arg(c, 1);
    W32(p + 4, b.primary ? 0x1u | 0x8u : 0x8u | 0x10000u);  // PRIMARYBUFFER | LOCSOFTWARE, GETCURRENTPOSITION2
    W32(p + 8, b.size);
    W32(p + 12, 0);
    W32(p + 16, 0);
    return DS_OK;
}
uint32_t B_GetCurrentPosition(Ctx* c) {
    std::lock_guard<std::recursive_mutex> l(g_ds_mutex);
    const Buffer& b = g_buffers[Arg(c, 0)];
    const uint32_t play = b.size ? b.pos : 0;
    const uint32_t lead = b.size ? std::min(g_lead, b.size / 2) : 0;
    if (Arg(c, 1)) W32(Arg(c, 1), play);
    if (Arg(c, 2)) W32(Arg(c, 2), b.size ? (play + lead) % b.size : 0);
    return DS_OK;
}
uint32_t B_GetFormat(Ctx* c) {
    std::lock_guard<std::recursive_mutex> l(g_ds_mutex);
    const Buffer& b = g_buffers[Arg(c, 0)];
    if (Arg(c, 1)) memcpy(Ptr(Arg(c, 1)), b.wfx, std::min<uint32_t>(Arg(c, 2), 18));
    if (Arg(c, 3)) W32(Arg(c, 3), 18);
    return DS_OK;
}
uint32_t B_GetVolume(Ctx* c) {
    std::lock_guard<std::recursive_mutex> l(g_ds_mutex);
    W32(Arg(c, 1), uint32_t(g_buffers[Arg(c, 0)].volume));
    return DS_OK;
}
uint32_t B_GetZero(Ctx* c) {
    if (Arg(c, 1)) W32(Arg(c, 1), 0);
    return DS_OK;
}
uint32_t B_GetFrequency(Ctx* c) {
    std::lock_guard<std::recursive_mutex> l(g_ds_mutex);
    W32(Arg(c, 1), L32(g_buffers[Arg(c, 0)].wfx, 4));
    return DS_OK;
}
uint32_t B_GetStatus(Ctx* c) {
    std::lock_guard<std::recursive_mutex> l(g_ds_mutex);
    const Buffer& b = g_buffers[Arg(c, 0)];
    W32(Arg(c, 1), (b.playing || b.primary ? 1u : 0u) | (b.looping ? 4u : 0u));
    return DS_OK;
}
uint32_t B_Ok(Ctx*) { return DS_OK; }
// Lock(this, offset, bytes, p1, n1, p2, n2, flags)
uint32_t B_Lock(Ctx* c) {
    std::lock_guard<std::recursive_mutex> l(g_ds_mutex);
    Buffer& b = g_buffers[Arg(c, 0)];
    if (!b.size) return DSERR_INVALIDPARAM;
    uint32_t off = Arg(c, 1), bytes = Arg(c, 2);
    const uint32_t flags = Arg(c, 7);
    if (flags & 1) off = (b.pos + std::min(g_lead, b.size / 2)) % b.size;  // DSBLOCK_FROMWRITECURSOR
    if (flags & 2) bytes = b.size;                                          // DSBLOCK_ENTIREBUFFER
    if (off >= b.size || bytes > b.size) return DSERR_INVALIDPARAM;
    const uint32_t n1 = std::min(bytes, b.size - off);
    W32(Arg(c, 3), b.data + off);
    W32(Arg(c, 4), n1);
    if (Arg(c, 5)) W32(Arg(c, 5), bytes > n1 ? b.data : 0);
    if (Arg(c, 6)) W32(Arg(c, 6), bytes - n1);
    return DS_OK;
}
// Play(this, reserved, priority, flags)
uint32_t B_Play(Ctx* c) {
    std::lock_guard<std::recursive_mutex> l(g_ds_mutex);
    Buffer& b = g_buffers[Arg(c, 0)];
    if (b.primary) return DS_OK;
    b.looping = (Arg(c, 3) & 1) != 0;
    if (!StartDevice(b)) return DSERR_NODRIVER;
    b.playing = true;
    g_playing = Arg(c, 0);
    return DS_OK;
}
uint32_t B_SetCurrentPosition(Ctx* c) {
    std::lock_guard<std::recursive_mutex> l(g_ds_mutex);
    Buffer& b = g_buffers[Arg(c, 0)];
    if (b.size) b.pos = Arg(c, 1) % b.size;
    return DS_OK;
}
uint32_t B_SetFormat(Ctx* c) {
    std::lock_guard<std::recursive_mutex> l(g_ds_mutex);
    memcpy(g_buffers[Arg(c, 0)].wfx, Ptr(Arg(c, 1)), 16);
    return DS_OK;
}
uint32_t B_SetVolume(Ctx* c) {
    std::lock_guard<std::recursive_mutex> l(g_ds_mutex);
    g_buffers[Arg(c, 0)].volume = std::min(0, std::max(-10000, int32_t(Arg(c, 1))));
    return DS_OK;
}
uint32_t B_Stop(Ctx* c) {
    std::lock_guard<std::recursive_mutex> l(g_ds_mutex);
    g_buffers[Arg(c, 0)].playing = false;
    return DS_OK;
}

uint32_t BufferVtable() {
    static uint32_t vt = 0;
    if (vt) return vt;
    struct M {
        const char* name;
        ImportFn fn;
        uint32_t args;  // including this
    } m[] = {
        {"QueryInterface", B_QueryInterface, 3}, {"AddRef", B_AddRef, 1}, {"Release", B_Release, 1},
        {"GetCaps", B_GetCaps, 2}, {"GetCurrentPosition", B_GetCurrentPosition, 3}, {"GetFormat", B_GetFormat, 4},
        {"GetVolume", B_GetVolume, 2}, {"GetPan", B_GetZero, 2}, {"GetFrequency", B_GetFrequency, 2},
        {"GetStatus", B_GetStatus, 2}, {"Initialize", B_Ok, 3}, {"Lock", B_Lock, 8}, {"Play", B_Play, 4},
        {"SetCurrentPosition", B_SetCurrentPosition, 2}, {"SetFormat", B_SetFormat, 2}, {"SetVolume", B_SetVolume, 2},
        {"SetPan", B_Ok, 2}, {"SetFrequency", B_Ok, 2}, {"Stop", B_Stop, 1}, {"Unlock", B_Ok, 5}, {"Restore", B_Ok, 1},
        {"SetFX", B_Ok, 4}, {"AcquireResources", B_Ok, 4}, {"GetObjectInPath", B_Ok, 5},
    };
    const uint32_t n = sizeof m / sizeof m[0];
    vt = HeapAllocate(4 * n, true);
    for (uint32_t i = 0; i < n; ++i) {
        W32(vt + 4 * i, HostThunk(strdup((std::string("IDirectSoundBuffer8::") + m[i].name).c_str()), m[i].fn, kStdcall, 4 * m[i].args));
    }
    return vt;
}

// ---- IDirectSound8 ----
uint32_t D_QueryInterface(Ctx* c) {
    const uint32_t d1 = R32(Arg(c, 1));
    if (d1 == 0x279afa83u || d1 == 0xc50a7e93u) {  // IID_IDirectSound, IID_IDirectSound8
        W32(Arg(c, 2), Arg(c, 0));
        return DS_OK;
    }
    W32(Arg(c, 2), 0);
    return E_NOINTERFACE;
}
uint32_t D_Ref(Ctx*) { return 1; }
// CreateSoundBuffer(this, DSBUFFERDESC*, IDirectSoundBuffer**, outer)
uint32_t D_CreateSoundBuffer(Ctx* c) {
    const uint32_t desc = Arg(c, 1), out = Arg(c, 2);
    if (!desc || !out) return DSERR_INVALIDPARAM;
    const uint32_t flags = R32(desc + 4), bytes = R32(desc + 8), wfx = R32(desc + 16);
    Buffer b;
    b.primary = (flags & 1) != 0;
    if (wfx) memcpy(b.wfx, Ptr(wfx), 16);
    if (!b.primary) {
        if (!wfx || bytes < 4 || bytes > (64u << 20)) return DSERR_INVALIDPARAM;
        const uint16_t tag = L16(b.wfx, 0), bits = L16(b.wfx, 14), ch = L16(b.wfx, 2);
        uint16_t real = tag;
        if (tag == 0xfffe && R16(wfx + 16) >= 22) real = uint16_t(R32(wfx + 24));  // WAVE_FORMAT_EXTENSIBLE
        if (!((real == 1 && (bits == 8 || bits == 16)) || (real == 3 && bits == 32)) || ch < 1 || ch > 2) {
            Log("DirectSound: buffer format %04x %u ch %u bit refused", real, ch, bits);
            return 0x88780032u;  // DSERR_BADFORMAT
        }
        b.wfx[0] = uint8_t(real);
        b.wfx[1] = 0;
        b.size = bytes;
        b.data = HeapAllocate(bytes, true);
        if (bits == 8) memset(Ptr(b.data), 0x80, bytes);
    } else if (!wfx) {
        const uint8_t def[16] = {1, 0, 2, 0, 0x44, 0xac, 0, 0, 0x10, 0xb1, 2, 0, 4, 0, 16, 0};  // 44.1 kHz 16-bit stereo
        memcpy(b.wfx, def, 16);
    }
    const uint32_t obj = HeapAllocate(8, true);
    W32(obj, BufferVtable());
    b.obj = obj;
    {
        std::lock_guard<std::recursive_mutex> l(g_ds_mutex);
        g_buffers[obj] = b;
    }
    W32(out, obj);
    return DS_OK;
}
// DSCAPS (96 bytes): dwSize, dwFlags, min/max secondary rate, primary buffers, hardware buffer counts, ...
uint32_t D_GetCaps(Ctx* c) {
    const uint32_t p = Arg(c, 1);
    memset(Ptr(p + 4), 0, 92);
    W32(p + 4, 0x2u | 0x8u | 0x200u | 0x800u | 0x400u | 0x100u);  // primary/secondary mono, stereo, 8 and 16 bit
    W32(p + 8, 100);
    W32(p + 12, 200000);
    W32(p + 16, 1);
    return DS_OK;
}
uint32_t D_Ok(Ctx*) { return DS_OK; }
uint32_t D_GetSpeakerConfig(Ctx* c) {
    W32(Arg(c, 1), 4);  // DSSPEAKER_STEREO
    return DS_OK;
}
uint32_t D_Certified(Ctx* c) {
    if (Arg(c, 1)) W32(Arg(c, 1), 0);  // DS_CERTIFIED
    return DS_OK;
}

uint32_t Device() {
    if (g_device_obj) return g_device_obj;
    struct M {
        const char* name;
        ImportFn fn;
        uint32_t args;
    } m[] = {
        {"IDirectSound8::QueryInterface", D_QueryInterface, 3}, {"IDirectSound8::AddRef", D_Ref, 1},
        {"IDirectSound8::Release", D_Ref, 1}, {"IDirectSound8::CreateSoundBuffer", D_CreateSoundBuffer, 4},
        {"IDirectSound8::GetCaps", D_GetCaps, 2}, {"IDirectSound8::DuplicateSoundBuffer", D_Ok, 3},
        {"IDirectSound8::SetCooperativeLevel", D_Ok, 3}, {"IDirectSound8::Compact", D_Ok, 1},
        {"IDirectSound8::GetSpeakerConfig", D_GetSpeakerConfig, 2}, {"IDirectSound8::SetSpeakerConfig", D_Ok, 2},
        {"IDirectSound8::Initialize", D_Ok, 2}, {"IDirectSound8::VerifyCertification", D_Certified, 2},
    };
    const uint32_t n = sizeof m / sizeof m[0];
    const uint32_t vt = HeapAllocate(4 * n, true);
    for (uint32_t i = 0; i < n; ++i) W32(vt + 4 * i, HostThunk(m[i].name, m[i].fn, kStdcall, 4 * m[i].args));
    g_device_obj = HeapAllocate(8, true);
    W32(g_device_obj, vt);
    return g_device_obj;
}

}  // namespace
}  // namespace rt

using namespace rt;

// DirectSoundCreate8(guid, IDirectSound8**, outer)
RT_IMPORT(dsound, DirectSoundCreate8) {
    Log("DirectSound: DirectSoundCreate8");
    if (!AudioOutputOpen()) return DSERR_NODRIVER;
    W32(Arg(c, 1), Device());
    Log("DirectSound: device created");
    return DS_OK;
}
RT_IMPORT(dsound, DirectSoundCreate) {
    if (!AudioOutputOpen()) return DSERR_NODRIVER;
    W32(Arg(c, 1), Device());
    Log("DirectSound: device created");
    return DS_OK;
}
// DirectSoundEnumerate(callback(guid, description, module, context), context): one device, the default
// Windows lists the primary driver (no GUID) and then each device with its GUID; libraries count the devices.
namespace {
uint32_t EnumStrings(bool wide) {
    const uint32_t m = HeapAllocate(256, true);
    const char* s[] = {"Primary Sound Driver", "Speakers (iPhone)", "{0.0.0.00000000}.{6f1d2b60-0000-0000-0000-000000000001}"};
    const uint32_t at[] = {m, m + 80, m + 160};
    for (int k = 0; k < 3; ++k)
        for (int i = 0; s[k][i] && i < 39; ++i) {
            if (wide) W16(at[k] + 2 * uint32_t(i), uint16_t(s[k][i]));
            else W8(at[k] + uint32_t(i), uint8_t(s[k][i]));
        }
    return m;
}
uint32_t DeviceGuid() {
    static uint32_t g = 0;
    if (!g) {
        g = HeapAllocate(16, true);
        const uint8_t id[16] = {0x6f, 0x1d, 0x2b, 0x60, 0x4d, 0x32, 0x49, 0x4f, 0x53, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01};
        memcpy(Ptr(g), id, 16);
    }
    return g;
}
uint32_t Enumerate(Ctx* c, bool wide) {
    Log("DirectSound: DirectSoundEnumerate%s", wide ? "W" : "A");
    if (!AudioOutputOpen()) return DS_OK;
    static uint32_t sa = 0, sw = 0;
    uint32_t& m = wide ? sw : sa;
    if (!m) m = EnumStrings(wide);
    const uint32_t empty = m + 250;
    if (CallGuest(Arg(c, 0), {0, m, empty, Arg(c, 1)}, kStdcall))
        CallGuest(Arg(c, 0), {DeviceGuid(), m + 80, m + 160, Arg(c, 1)}, kStdcall);
    return DS_OK;
}
}  // namespace
RT_IMPORT(dsound, DirectSoundEnumerateA) { return Enumerate(c, false); }
RT_IMPORT(dsound, DirectSoundEnumerateW) { return Enumerate(c, true); }

// Capture (the microphone): none. The sound library asks for these with the playback functions and gives up on
// DirectSound when one is missing.
RT_IMPORT(dsound, DirectSoundCaptureCreate8) {
    if (Arg(c, 1)) W32(Arg(c, 1), 0);
    return 0x88780078u;  // DSERR_NODRIVER
}
RT_IMPORT(dsound, DirectSoundCaptureCreate) {
    if (Arg(c, 1)) W32(Arg(c, 1), 0);
    return 0x88780078u;
}
RT_IMPORT(dsound, DirectSoundCaptureEnumerateA) {
    Log("DirectSound: DirectSoundCaptureEnumerateA");
    return 0;
}
RT_IMPORT(dsound, DirectSoundCaptureEnumerateW) { return 0; }
RT_IMPORT(dsound, DirectSoundFullDuplexCreate) { return 0x88780078u; }
RT_IMPORT(dsound, GetDeviceID) {
    if (Arg(c, 1)) memset(Ptr(Arg(c, 1)), 0, 16);
    return 0;
}
