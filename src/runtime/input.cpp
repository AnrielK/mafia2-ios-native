// Input: DirectInput 8 (keyboard and mouse) and XInput for the game, fed by the platform layer (touch controls, a
// hardware keyboard or game controller) through native::Inject*.
//
// The DirectInput objects are guest-side COM objects whose methods are host functions (no host COM object behind
// them): IDirectInput8A, and one IDirectInputDevice8A per created device.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <string>
#include <deque>
#include <mutex>

#include "runtime.h"

namespace rt {
void PostGuestMessage(uint32_t msg, uint32_t wparam, uint32_t lparam);  // user32.cpp
}

using namespace rt;

namespace {

// ---- state fed by the platform ----
std::mutex g_mutex;
uint8_t g_keys[256];        // DIK code -> 0x80 when down
int32_t g_mouse_dx = 0, g_mouse_dy = 0, g_mouse_dz = 0;
uint8_t g_buttons[8];
struct Event {
    uint32_t ofs, data;
};
std::deque<Event> g_kb_events, g_mouse_events;
uint32_t g_seq = 0;

// XInput pad (index 0)
struct Pad {
    uint16_t buttons = 0;
    uint8_t lt = 0, rt = 0;
    int16_t lx = 0, ly = 0, rx = 0, ry = 0;
    bool connected = false;
} g_pad;
uint32_t g_pad_packet = 0;

// USB HID usage (SDL scancode) -> DirectInput key code
uint8_t DikOf(int hid) {
    static const uint8_t letters[26] = {0x1e, 0x30, 0x2e, 0x20, 0x12, 0x21, 0x22, 0x23, 0x17, 0x24, 0x25, 0x26, 0x32,
                                        0x31, 0x18, 0x19, 0x10, 0x13, 0x1f, 0x14, 0x16, 0x2f, 0x11, 0x2d, 0x15, 0x2c};
    if (hid >= 4 && hid <= 29) return letters[hid - 4];
    if (hid >= 30 && hid <= 39) return uint8_t(0x02 + (hid - 30));  // 1..9, 0
    if (hid >= 58 && hid <= 67) return uint8_t(0x3b + (hid - 58));  // F1..F10
    switch (hid) {
        case 40: return 0x1c;   // return
        case 41: return 0x01;   // escape
        case 42: return 0x0e;   // backspace
        case 43: return 0x0f;   // tab
        case 44: return 0x39;   // space
        case 45: return 0x0c;   // minus
        case 46: return 0x0d;   // equals
        case 47: return 0x1a;   // [
        case 48: return 0x1b;   // ]
        case 49: return 0x2b;   // backslash
        case 51: return 0x27;   // ;
        case 52: return 0x28;   // '
        case 53: return 0x29;   // `
        case 54: return 0x33;   // ,
        case 55: return 0x34;   // .
        case 56: return 0x35;   // /
        case 57: return 0x3a;   // caps lock
        case 68: return 0x57;   // F11
        case 69: return 0x58;   // F12
        case 73: return 0xd2;   // insert
        case 74: return 0xc7;   // home
        case 75: return 0xc9;   // page up
        case 76: return 0xd3;   // delete
        case 77: return 0xcf;   // end
        case 78: return 0xd1;   // page down
        case 79: return 0xcd;   // right
        case 80: return 0xcb;   // left
        case 81: return 0xd0;   // down
        case 82: return 0xc8;   // up
        case 224: return 0x1d;  // left ctrl
        case 225: return 0x2a;  // left shift
        case 226: return 0x38;  // left alt
        case 228: return 0x9d;  // right ctrl
        case 229: return 0x36;  // right shift
        case 230: return 0xb8;  // right alt
        default: return 0;
    }
}

// DIK code -> Windows virtual key (for WM_KEYDOWN)
uint32_t VkOf(uint8_t dik, int hid) {
    if (hid >= 4 && hid <= 29) return 'A' + uint32_t(hid - 4);
    if (hid >= 30 && hid <= 38) return '1' + uint32_t(hid - 30);
    if (hid == 39) return '0';
    switch (dik) {
        case 0x1c: return 0x0d;
        case 0x01: return 0x1b;
        case 0x0e: return 0x08;
        case 0x0f: return 0x09;
        case 0x39: return 0x20;
        case 0xc8: return 0x26;
        case 0xd0: return 0x28;
        case 0xcb: return 0x25;
        case 0xcd: return 0x27;
        case 0x2a: return 0x10;
        case 0x1d: return 0x11;
        default: return 0;
    }
}

}  // namespace

namespace native {

std::atomic<uint64_t> g_frames{0};

void Log(const char* fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    rt::Log("%s", buf);
}

void InjectKey(int hid, bool down) {
    const uint8_t dik = DikOf(hid);
    if (!dik) return;
    {
        std::lock_guard<std::mutex> l(g_mutex);
        if (bool(g_keys[dik]) == down) return;
        g_keys[dik] = down ? 0x80 : 0;
        g_kb_events.push_back({dik, down ? 0x80u : 0u});
        if (g_kb_events.size() > 256) g_kb_events.pop_front();
    }
    if (const uint32_t vk = VkOf(dik, hid)) {
        PostGuestMessage(down ? 0x100 : 0x101, vk, 1u | uint32_t(dik) << 16 | (down ? 0 : 0xc0000000u));
    }
}

namespace {
int g_cur_x = -1, g_cur_y = -1;
}
void InjectMouseMove(int dx, int dy) {
    std::lock_guard<std::mutex> l(g_mutex);
    if (g_cur_x >= 0) {
        uint32_t w, h;
        rt::GetScreenSize(&w, &h);
        g_cur_x = std::min(int(w) - 1, std::max(0, g_cur_x + dx));
        g_cur_y = std::min(int(h) - 1, std::max(0, g_cur_y + dy));
    }
    g_mouse_dx += dx;
    g_mouse_dy += dy;
    if (dx) g_mouse_events.push_back({0, uint32_t(dx)});
    if (dy) g_mouse_events.push_back({4, uint32_t(dy)});
    while (g_mouse_events.size() > 512) g_mouse_events.pop_front();
}

// A finger in the menus: the game's cursor goes where the finger is. The menus move their cursor by the DirectInput
// mouse deltas (from the middle of the screen), so the position is followed here and only the difference is sent.
void InjectMouseAt(float nx, float ny) {
    uint32_t w, h;
    rt::GetScreenSize(&w, &h);
    const int x = std::min(int(w) - 1, std::max(0, int(nx * float(w)))), y = std::min(int(h) - 1, std::max(0, int(ny * float(h))));
    int dx, dy;
    {
        std::lock_guard<std::mutex> l(g_mutex);
        if (g_cur_x < 0) {
            g_cur_x = int(w) / 2;
            g_cur_y = int(h) / 2;
        }
        dx = x - g_cur_x;
        dy = y - g_cur_y;
        g_cur_x = x;
        g_cur_y = y;
    }
    InjectMouseMove(dx, dy);
}

void InjectMouseButton(int button, bool down) {
    // SDL: 1 left, 2 middle, 3 right -> DirectInput buttons 0, 2, 1
    const int b = button == 1 ? 0 : button == 3 ? 1 : button == 2 ? 2 : button - 1;
    if (b < 0 || b >= 8) return;
    std::lock_guard<std::mutex> l(g_mutex);
    g_buttons[b] = down ? 0x80 : 0;
    g_mouse_events.push_back({12u + uint32_t(b), down ? 0x80u : 0u});
}

void InjectMouseWheel(int notches) {
    std::lock_guard<std::mutex> l(g_mutex);
    g_mouse_dz += 120 * notches;
    g_mouse_events.push_back({8, uint32_t(120 * notches)});
}

// Game controller (XInput layout): buttons as XINPUT_GAMEPAD_*, sticks -32768..32767, triggers 0..255
void SetPad(bool connected, uint16_t buttons, uint8_t lt, uint8_t rt, int16_t lx, int16_t ly, int16_t rx, int16_t ry) {
    std::lock_guard<std::mutex> l(g_mutex);
    g_pad.connected = connected;
    if (g_pad.buttons != buttons || g_pad.lt != lt || g_pad.rt != rt || g_pad.lx != lx || g_pad.ly != ly ||
        g_pad.rx != rx || g_pad.ry != ry) {
        ++g_pad_packet;
    }
    g_pad.buttons = buttons;
    g_pad.lt = lt;
    g_pad.rt = rt;
    g_pad.lx = lx;
    g_pad.ly = ly;
    g_pad.rx = rx;
    g_pad.ry = ry;
}

int GameStateBits() { return 0; }  // TODO: from the game's scripts (player on foot, in a car, in a cutscene)

}  // namespace native

// ---- DirectInput 8 ----
namespace {

constexpr uint32_t DI_OK = 0, DIERR_NOTACQUIRED = 0x8007000cu, DIERR_INVALIDPARAM = 0x80070057u;
constexpr uint32_t DI_BUFFEROVERFLOW = 1;

enum Kind { kKeyboard = 1, kMouse = 2 };

// guest device object: +0 vtable, +4 kind, +8 data size, +12 buffer size, +16 acquired
uint32_t g_device_vtable = 0, g_dinput_vtable = 0, g_dinput = 0;

uint32_t NewDevice(uint32_t kind) {
    const uint32_t d = HeapAllocate(32, true);
    W32(d, g_device_vtable);
    W32(d + 4, kind);
    W32(d + 8, kind == kKeyboard ? 256 : 16);
    return d;
}

bool GuidIs(uint32_t g, uint32_t first) {
    // GUID_SysMouse 6F1D2B60-D5A0-11CF-BFC7-444553540000, GUID_SysKeyboard 6F1D2B61-...
    static const uint8_t rest[12] = {0xa0, 0xd5, 0xcf, 0x11, 0xbf, 0xc7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00};
    return R32(g) == first && memcmp(Ptr(g + 4), rest, 12) == 0;
}

uint32_t Ok(Ctx*) { return DI_OK; }
uint32_t AddRef(Ctx*) { return 2; }
uint32_t Release(Ctx*) { return 1; }
uint32_t NoInterface(Ctx* c) {
    if (Arg(c, 2)) W32(Arg(c, 2), 0);
    return 0x80004002u;
}

uint32_t DI_CreateDevice(Ctx* c) {
    const uint32_t g = Arg(c, 1);
    uint32_t kind = 0;
    if (GuidIs(g, 0x6f1d2b61u)) kind = kKeyboard;
    if (GuidIs(g, 0x6f1d2b60u)) kind = kMouse;
    if (!kind) {
        Log("dinput: CreateDevice for an unknown device %08x", R32(g));
        W32(Arg(c, 2), 0);
        return 0x80040154u;  // DIERR_DEVICENOTREG
    }
    W32(Arg(c, 2), NewDevice(kind));
    return DI_OK;
}

uint32_t DI_EnumDevices(Ctx* c) {
    // DIDEVICEINSTANCEA (32-bit): dwSize, guidInstance, guidProduct, dwDevType, tszInstanceName[260],
    // tszProductName[260], guidFFDriver, wUsagePage, wUsage = 580 bytes
    const uint32_t type = Arg(c, 1), cb = Arg(c, 2), ref = Arg(c, 3);
    const uint32_t di = HeapAllocate(580, true);
    struct Dev {
        uint32_t guid, type;
        const char* name;
    } devs[] = {{0x6f1d2b61u, 0x413, "Keyboard"}, {0x6f1d2b60u, 0x212, "Mouse"}};
    for (const Dev& d : devs) {
        const uint32_t cls = d.type & 0xff;
        if (type != 0 && !(type == 3 && cls == 0x13) && !(type == 2 && cls == 0x12) && type != 4) continue;
        if (type == 4) continue;  // DI8DEVCLASS_GAMECTRL: none
        memset(Ptr(di), 0, 580);
        W32(di, 580);
        static const uint8_t rest[12] = {0xa0, 0xd5, 0xcf, 0x11, 0xbf, 0xc7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00};
        W32(di + 4, d.guid);
        memcpy(Ptr(di + 8), rest, 12);
        memcpy(Ptr(di + 20), Ptr(di + 4), 16);
        W32(di + 36, d.type);
        strcpy(Ptr<char>(di + 40), d.name);
        strcpy(Ptr<char>(di + 300), d.name);
        if (CallGuest(cb, {di, ref}) == 0) break;  // DIENUM_STOP
    }
    HeapRelease(di);
    return DI_OK;
}

uint32_t Dev_SetDataFormat(Ctx* c) {
    W32(Arg(c, 0) + 8, R32(Arg(c, 1) + 12));  // DIDATAFORMAT.dwDataSize
    return DI_OK;
}
uint32_t Dev_SetProperty(Ctx* c) {
    // DIPROP_BUFFERSIZE (1): DIPROPDWORD.dwData at +16
    if (Arg(c, 1) == 1) W32(Arg(c, 0) + 12, R32(Arg(c, 2) + 16));
    return DI_OK;
}
uint32_t Dev_GetProperty(Ctx* c) {
    if (Arg(c, 1) == 1) W32(Arg(c, 2) + 16, R32(Arg(c, 0) + 12));
    return DI_OK;
}
uint32_t Dev_Acquire(Ctx* c) {
    W32(Arg(c, 0) + 16, 1);
    return DI_OK;
}
uint32_t Dev_Unacquire(Ctx* c) {
    W32(Arg(c, 0) + 16, 0);
    return DI_OK;
}

uint32_t Dev_GetDeviceState(Ctx* c) {
    const uint32_t dev = Arg(c, 0), size = Arg(c, 1), out = Arg(c, 2);
    memset(Ptr(out), 0, size);
    std::lock_guard<std::mutex> l(g_mutex);
    if (R32(dev + 4) == kKeyboard) {
        memcpy(Ptr(out), g_keys, size < 256 ? size : 256);
    } else {
        // DIMOUSESTATE(2): lX, lY, lZ, rgbButtons[4 or 8]
        if (size >= 12) {
            W32(out, uint32_t(g_mouse_dx));
            W32(out + 4, uint32_t(g_mouse_dy));
            W32(out + 8, uint32_t(g_mouse_dz));
            memcpy(Ptr(out + 12), g_buttons, size - 12 < 8 ? size - 12 : 8);
        }
        g_mouse_dx = g_mouse_dy = g_mouse_dz = 0;
    }
    return DI_OK;
}

uint32_t Dev_GetDeviceData(Ctx* c) {
    // DIDEVICEOBJECTDATA (32-bit): dwOfs, dwData, dwTimeStamp, dwSequence, uAppData = 20 bytes
    const uint32_t dev = Arg(c, 0), objsize = Arg(c, 1), out = Arg(c, 2), inout = Arg(c, 3), flags = Arg(c, 4);
    const bool peek = flags & 1;
    std::lock_guard<std::mutex> l(g_mutex);
    std::deque<Event>& q = R32(dev + 4) == kKeyboard ? g_kb_events : g_mouse_events;
    const uint32_t want = R32(inout);
    uint32_t n = 0;
    const uint32_t now = uint32_t(std::chrono::duration_cast<std::chrono::milliseconds>(
                                      std::chrono::steady_clock::now().time_since_epoch()).count());
    while (n < want && n < q.size()) {
        if (out) {
            const uint32_t o = out + n * objsize;
            W32(o, q[n].ofs);
            W32(o + 4, q[n].data);
            W32(o + 8, now);
            W32(o + 12, ++g_seq);
            if (objsize >= 20) W32(o + 16, 0);
        }
        ++n;
    }
    if (!peek) q.erase(q.begin(), q.begin() + n);
    W32(inout, n);
    if (R32(dev + 4) == kMouse && !peek && !out) g_mouse_dx = g_mouse_dy = g_mouse_dz = 0;
    return DI_OK;
}

uint32_t Dev_GetCapabilities(Ctx* c) {
    const uint32_t caps = Arg(c, 1);  // DIDEVCAPS: dwSize, dwFlags, dwDevType, dwAxes, dwButtons, dwPOVs, ...
    const bool kb = R32(Arg(c, 0) + 4) == kKeyboard;
    W32(caps + 4, 1);  // DIDC_ATTACHED
    W32(caps + 8, kb ? 0x413 : 0x212);
    W32(caps + 12, kb ? 0 : 3);
    W32(caps + 16, kb ? 128 : 8);
    return DI_OK;
}

uint32_t Dev_GetDeviceInfo(Ctx* c) {
    const uint32_t di = Arg(c, 1);
    const bool kb = R32(Arg(c, 0) + 4) == kKeyboard;
    W32(di + 36, kb ? 0x413 : 0x212);
    strcpy(Ptr<char>(di + 40), kb ? "Keyboard" : "Mouse");
    return DI_OK;
}

uint32_t Dev_EnumObjects(Ctx*) { return DI_OK; }

struct Method {
    const char* name;
    ImportFn fn;
    uint32_t args;  // including this
};

uint32_t MakeVtable(const char* prefix, const Method* m, size_t n) {
    const uint32_t vt = HeapAllocate(uint32_t(4 * n));
    for (size_t i = 0; i < n; ++i) {
        std::string name = std::string(prefix) + "::" + m[i].name;
        W32(vt + uint32_t(4 * i), HostThunk(strdup(name.c_str()), m[i].fn ? m[i].fn : Ok, kStdcall, 4 * m[i].args));
    }
    return vt;
}

void Setup() {
    if (g_dinput) return;
    static const Method kDI[] = {
        {"QueryInterface", NoInterface, 3}, {"AddRef", AddRef, 1}, {"Release", Release, 1},
        {"CreateDevice", DI_CreateDevice, 4}, {"EnumDevices", DI_EnumDevices, 5}, {"GetDeviceStatus", nullptr, 2},
        {"RunControlPanel", nullptr, 3}, {"Initialize", nullptr, 3}, {"FindDevice", nullptr, 4},
        {"EnumDevicesBySemantics", nullptr, 6}, {"ConfigureDevices", nullptr, 5},
    };
    static const Method kDev[] = {
        {"QueryInterface", NoInterface, 3}, {"AddRef", AddRef, 1}, {"Release", Release, 1},
        {"GetCapabilities", Dev_GetCapabilities, 2}, {"EnumObjects", Dev_EnumObjects, 4},
        {"GetProperty", Dev_GetProperty, 3}, {"SetProperty", Dev_SetProperty, 3}, {"Acquire", Dev_Acquire, 1},
        {"Unacquire", Dev_Unacquire, 1}, {"GetDeviceState", Dev_GetDeviceState, 3},
        {"GetDeviceData", Dev_GetDeviceData, 5}, {"SetDataFormat", Dev_SetDataFormat, 2},
        {"SetEventNotification", nullptr, 2}, {"SetCooperativeLevel", nullptr, 3}, {"GetObjectInfo", nullptr, 4},
        {"GetDeviceInfo", Dev_GetDeviceInfo, 2}, {"RunControlPanel", nullptr, 3}, {"Initialize", nullptr, 4},
        {"CreateEffect", nullptr, 5}, {"EnumEffects", nullptr, 4}, {"GetEffectInfo", nullptr, 3},
        {"GetForceFeedbackState", nullptr, 2}, {"SendForceFeedbackCommand", nullptr, 2},
        {"EnumCreatedEffectObjects", nullptr, 4}, {"Escape", nullptr, 2}, {"Poll", nullptr, 1},
        {"SendDeviceData", nullptr, 5}, {"EnumEffectsInFile", nullptr, 5}, {"WriteEffectToFile", nullptr, 5},
        {"BuildActionMap", nullptr, 4}, {"SetActionMap", nullptr, 4}, {"GetImageInfo", nullptr, 2},
    };
    g_dinput_vtable = MakeVtable("IDirectInput8A", kDI, sizeof kDI / sizeof kDI[0]);
    g_device_vtable = MakeVtable("IDirectInputDevice8A", kDev, sizeof kDev / sizeof kDev[0]);
    g_dinput = HeapAllocate(8, true);
    W32(g_dinput, g_dinput_vtable);
}

}  // namespace

RT_IMPORT(dinput8, DirectInput8Create) {
    Setup();
    W32(Arg(c, 3), g_dinput);
    return DI_OK;
}

// ---- XInput 1.3 (ordinals: 2 GetState, 3 SetState, 4 GetCapabilities, 5 Enable) ----
namespace {
uint32_t XInputGetState(Ctx* c) {
    if (Arg(c, 0) != 0) return 1167;  // ERROR_DEVICE_NOT_CONNECTED
    std::lock_guard<std::mutex> l(g_mutex);
    if (!g_pad.connected) return 1167;
    const uint32_t s = Arg(c, 1);  // XINPUT_STATE: dwPacketNumber, wButtons, bLeftTrigger, bRightTrigger, 4 shorts
    W32(s, g_pad_packet);
    W16(s + 4, g_pad.buttons);
    W8(s + 6, g_pad.lt);
    W8(s + 7, g_pad.rt);
    W16(s + 8, uint16_t(g_pad.lx));
    W16(s + 10, uint16_t(g_pad.ly));
    W16(s + 12, uint16_t(g_pad.rx));
    W16(s + 14, uint16_t(g_pad.ry));
    return 0;
}
uint32_t XInputGetCapabilities(Ctx* c) {
    if (Arg(c, 0) != 0 || !g_pad.connected) return 1167;
    const uint32_t caps = Arg(c, 2);
    memset(Ptr(caps), 0, 20);
    W8(caps, 1);      // XINPUT_DEVTYPE_GAMEPAD
    W8(caps + 1, 1);  // XINPUT_DEVSUBTYPE_GAMEPAD
    W16(caps + 4, 0xf3ff);
    return 0;
}
}  // namespace
// The import names are ordinals ("#2"): registered by hand.
static ImportReg g_x2("xinput1_3", "#2", XInputGetState);
static ImportReg g_x3("xinput1_3", "#3", [](Ctx* c) -> uint32_t { return Arg(c, 0) == 0 && g_pad.connected ? 0 : 1167; });
static ImportReg g_x4("xinput1_3", "#4", XInputGetCapabilities);
static ImportReg g_x5("xinput1_3", "#5", [](Ctx*) -> uint32_t { return 0; });

namespace rt {
void CursorPos(int* x, int* y) {
    uint32_t w, h;
    GetScreenSize(&w, &h);
    std::lock_guard<std::mutex> l(g_mutex);
    *x = native::g_cur_x >= 0 ? native::g_cur_x : int(w) / 2;
    *y = native::g_cur_y >= 0 ? native::g_cur_y : int(h) / 2;
}
}  // namespace rt
