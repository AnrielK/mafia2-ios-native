// user32, gdi32, advapi32, shell32, ole32, oleaut32, version and the other small imports.
//
// There is one window: the game's. Its window procedure is called directly with the messages the game needs (input
// arrives through the message queue in input.cpp).
#include <atomic>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <strings.h>

#include "runtime.h"

namespace rt {
namespace {

constexpr uint32_t kHwnd = 0x00010010u, kDesktop = 0x00010020u;
uint32_t g_wndproc = 0;
uint32_t g_width = 1280, g_height = 720;
uint32_t g_style = 0;

struct Msg {
    uint32_t hwnd, msg, wparam, lparam;
};
std::mutex g_msg_mutex;
std::deque<Msg> g_msgs;

}  // namespace

uint32_t MainWindow() { return kHwnd; }
void SetScreenSize(uint32_t w, uint32_t h) {
    g_width = w;
    g_height = h;
}
void GetScreenSize(uint32_t* w, uint32_t* h) {
    *w = g_width;
    *h = g_height;
}
void PostGuestMessage(uint32_t msg, uint32_t wparam, uint32_t lparam) {
    std::lock_guard<std::mutex> l(g_msg_mutex);
    g_msgs.push_back({kHwnd, msg, wparam, lparam});
}

RT_IMPORT(user32, RegisterClassExA) {
    g_wndproc = R32(Arg(c, 0) + 8);
    Log("RegisterClassExA: %s, window procedure %08x", GuestStr(R32(Arg(c, 0) + 40)).c_str(), g_wndproc);
    return 0xc001;
}
RT_IMPORT(user32, CreateWindowExA) {
    g_style = Arg(c, 3);
    Log("CreateWindowExA(%s) %ux%u", GuestStr(Arg(c, 2)).c_str(), Arg(c, 6), Arg(c, 7));
    if (g_wndproc) {
        // WM_CREATE goes to the window procedure before CreateWindow returns; CREATESTRUCTA: lpCreateParams,
        // hInstance, hMenu, hwndParent, cy, cx, y, x, style, lpszName, lpszClass, dwExStyle
        const uint32_t cs = HeapAllocate(48, true);
        W32(cs, Arg(c, 11));
        W32(cs + 4, Arg(c, 10));
        W32(cs + 16, g_height);
        W32(cs + 20, g_width);
        W32(cs + 32, g_style);
        W32(cs + 36, Arg(c, 2));
        W32(cs + 40, Arg(c, 1));
        W32(cs + 44, Arg(c, 0));
        CallGuest(g_wndproc, {kHwnd, 0x0001, 0, cs});
        HeapRelease(cs);
    }
    // the window is shown and active: the game pauses itself while it is not
    PostGuestMessage(0x0005, 0, g_width | g_height << 16);  // WM_SIZE
    PostGuestMessage(0x001c, 1, 0);                          // WM_ACTIVATEAPP
    PostGuestMessage(0x0006, 1, 0);                          // WM_ACTIVATE (WA_ACTIVE)
    PostGuestMessage(0x0007, 0, 0);                          // WM_SETFOCUS
    return kHwnd;
}
RT_IMPORT(user32, DefWindowProcA) { return 0; }
RT_IMPORT(user32, ShowWindow) { return 0; }
RT_IMPORT(user32, UpdateWindow) { return 1; }
RT_IMPORT(user32, SetWindowPos) { return 1; }
RT_IMPORT(user32, SetWindowLongA) {
    if (int32_t(Arg(c, 1)) == -16) g_style = Arg(c, 2);
    if (int32_t(Arg(c, 1)) == -4) {
        const uint32_t old = g_wndproc;
        g_wndproc = Arg(c, 2);
        return old;
    }
    return 0;
}
RT_IMPORT(user32, GetWindowLongA) {
    if (int32_t(Arg(c, 1)) == -16) return g_style;
    if (int32_t(Arg(c, 1)) == -4) return g_wndproc;
    return 0;
}
RT_IMPORT(user32, GetParent) { return 0; }
RT_IMPORT(user32, GetDesktopWindow) { return kDesktop; }
RT_IMPORT(user32, GetForegroundWindow) { return kHwnd; }
namespace {
void PutRect(uint32_t r, uint32_t w, uint32_t h) {
    W32(r, 0);
    W32(r + 4, 0);
    W32(r + 8, w);
    W32(r + 12, h);
}
}  // namespace
RT_IMPORT(user32, GetClientRect) {
    PutRect(Arg(c, 1), g_width, g_height);
    return 1;
}
RT_IMPORT(user32, GetWindowRect) {
    PutRect(Arg(c, 1), g_width, g_height);
    return 1;
}
RT_IMPORT(user32, AdjustWindowRect) { return 1; }
RT_IMPORT(user32, AdjustWindowRectEx) { return 1; }
RT_IMPORT(user32, SetRect) {
    W32(Arg(c, 0), Arg(c, 1));
    W32(Arg(c, 0) + 4, Arg(c, 2));
    W32(Arg(c, 0) + 8, Arg(c, 3));
    W32(Arg(c, 0) + 12, Arg(c, 4));
    return 1;
}
RT_IMPORT(user32, GetSystemMetrics) {
    switch (Arg(c, 0)) {
        case 0: return g_width;   // SM_CXSCREEN
        case 1: return g_height;  // SM_CYSCREEN
        case 80: return 1;        // SM_CMONITORS
        default: return 0;
    }
}
RT_IMPORT(user32, MonitorFromRect) { return 0x00010030u; }
RT_IMPORT(user32, GetMonitorInfoA) {
    const uint32_t m = Arg(c, 1);
    PutRect(m + 4, g_width, g_height);
    PutRect(m + 20, g_width, g_height);
    W32(m + 36, 1);  // MONITORINFOF_PRIMARY
    return 1;
}
RT_IMPORT(user32, EnumDisplayDevicesA) {
    if (Arg(c, 1) != 0) return 0;
    const uint32_t d = Arg(c, 2);
    strcpy(Ptr<char>(d + 4), "\\\\.\\DISPLAY1");
    strcpy(Ptr<char>(d + 36), "Apple GPU");
    W32(d + 164, 5);  // ATTACHED_TO_DESKTOP | PRIMARY_DEVICE
    return 1;
}
RT_IMPORT(user32, EnumDisplaySettingsA) {
    if (Arg(c, 1) != 0xffffffffu && Arg(c, 1) != 0xfffffffeu && Arg(c, 1) > 0) return 0;
    const uint32_t m = Arg(c, 2);  // DEVMODEA
    W32(m + 104, 32);              // dmBitsPerPel
    W32(m + 108, g_width);
    W32(m + 112, g_height);
    W32(m + 120, 60);  // dmDisplayFrequency
    return 1;
}
RT_IMPORT(user32, SystemParametersInfoA) { return 1; }
RT_IMPORT(user32, ShowCursor) {
    // the display counter: the game hides the cursor with while (ShowCursor(FALSE) >= 0)
    static std::atomic<int32_t> count{0};
    return uint32_t(Arg(c, 0) ? ++count : --count);
}
RT_IMPORT(user32, SetCursor) { return 0; }
RT_IMPORT(user32, LoadCursorA) { return 0x00010040u; }
RT_IMPORT(user32, LoadIconA) { return 0x00010050u; }
RT_IMPORT(user32, LoadBitmapA) { return 0; }
RT_IMPORT(user32, LoadStringA) { return 0; }
RT_IMPORT(user32, GetCursorPos) {
    int x, y;
    CursorPos(&x, &y);
    W32(Arg(c, 0), uint32_t(x));
    W32(Arg(c, 0) + 4, uint32_t(y));
    return 1;
}
RT_IMPORT(user32, GetKeyboardState) {
    memset(Ptr(Arg(c, 0)), 0, 256);
    return 1;
}
RT_IMPORT(user32, GetAsyncKeyState) { return 0; }
RT_IMPORT(user32, SendInput) { return Arg(c, 0); }
RT_IMPORT(user32, RegisterWindowMessageA) { return 0xc100; }
RT_IMPORT(user32, BeginPaint) { return 0x00010060u; }
RT_IMPORT(user32, EndPaint) { return 1; }
RT_IMPORT(user32, PostQuitMessage) {
    PostGuestMessage(0x12, Arg(c, 0), 0);  // WM_QUIT
    return 0;
}
RT_IMPORT(user32, PeekMessageA) {
    Msg m;
    {
        std::lock_guard<std::mutex> l(g_msg_mutex);
        if (g_msgs.empty()) return 0;
        m = g_msgs.front();
        if (Arg(c, 4) & 1) g_msgs.pop_front();  // PM_REMOVE
    }
    const uint32_t o = Arg(c, 0);
    W32(o, m.hwnd);
    W32(o + 4, m.msg);
    W32(o + 8, m.wparam);
    W32(o + 12, m.lparam);
    W32(o + 16, 0);
    W32(o + 20, 0);
    W32(o + 24, 0);
    return 1;
}
RT_IMPORT(user32, TranslateMessage) { return 0; }
RT_IMPORT(user32, DispatchMessageA) {
    const uint32_t m = Arg(c, 0);
    if (!g_wndproc || R32(m + 4) == 0x12) return 0;
    return CallGuest(g_wndproc, {R32(m), R32(m + 4), R32(m + 8), R32(m + 12)});
}
RT_IMPORT(user32, IsDialogMessageA) { return 0; }
RT_IMPORT(user32, MessageBoxA) {
    Log("MessageBoxA: %s: %s", GuestStr(Arg(c, 2)).c_str(), GuestStr(Arg(c, 1)).c_str());
    return 1;  // IDOK
}
RT_IMPORT(user32, MessageBoxW) {
    Log("MessageBoxW: %s: %s", GuestWStr(Arg(c, 2)).c_str(), GuestWStr(Arg(c, 1)).c_str());
    return 1;
}
RT_IMPORT(user32, CharLowerBuffA) {
    for (uint32_t i = 0; i < Arg(c, 1); ++i) W8(Arg(c, 0) + i, uint8_t(tolower(R8(Arg(c, 0) + i))));
    return Arg(c, 1);
}
RT_IMPORT(user32, OpenClipboard) { return 0; }
RT_IMPORT(user32, CloseClipboard) { return 1; }
RT_IMPORT(user32, EmptyClipboard) { return 1; }
RT_IMPORT(user32, IsClipboardFormatAvailable) { return 0; }
RT_IMPORT(user32, GetClipboardData) { return 0; }
RT_IMPORT(user32, SetClipboardData) { return 0; }

// ---- gdi32: only used for a gamma ramp check and screenshots ----
RT_IMPORT(gdi32, CreateDCA) { return 0x00020010u; }
RT_IMPORT(gdi32, CreateCompatibleDC) { return 0x00020020u; }
RT_IMPORT(gdi32, DeleteDC) { return 1; }
RT_IMPORT(gdi32, SelectObject) { return 0; }
RT_IMPORT(gdi32, DeleteObject) { return 1; }
RT_IMPORT(gdi32, GetObjectA) { return 0; }
RT_IMPORT(gdi32, GetStockObject) { return 0x00020030u; }
RT_IMPORT(gdi32, BitBlt) { return 1; }
RT_IMPORT(gdi32, ExtEscape) { return 0; }

// ---- advapi32: a small read-only registry ----
// The game finds PhysX through HKLM\SOFTWARE\AGEIA Technologies "PhysXCore Path" (then checks the version of
// <path>\v2.8.3\PhysXCore.dll); everything else is absent and the game takes its defaults.
namespace {
const char kPhysXDir[] = "C:\\Program Files\\NVIDIA Corporation\\PhysX\\Engine";
struct RegKey {
    const char* path;  // lower case, under HKLM
    const char* name;
    const char* value;
};
const RegKey kRegistry[] = {
    {"software\\ageia technologies", "PhysXCore Path", kPhysXDir},
    {"software\\ageia technologies", "PhysX Version", "2.8.3.37"},
};
constexpr uint32_t kHklm = 0x80000002u, kKeyBase = 0x0b000000u;
std::string LowerStr(std::string s) {
    for (auto& ch : s) ch = char(tolower(ch));
    while (!s.empty() && s.back() == '\\') s.pop_back();
    return s;
}
uint32_t OpenKey(uint32_t root, const std::string& sub, uint32_t out) {
    const std::string key = LowerStr(sub);
    for (size_t i = 0; i < sizeof kRegistry / sizeof kRegistry[0]; ++i) {
        if (root == kHklm && key == kRegistry[i].path) {
            W32(out, kKeyBase + uint32_t(i));
            return 0;
        }
    }
    return 2;  // ERROR_FILE_NOT_FOUND
}
uint32_t QueryValue(uint32_t hkey, const std::string& name, uint32_t type, uint32_t data, uint32_t size_p) {
    if (hkey < kKeyBase || hkey >= kKeyBase + 64) return 2;
    const char* path = kRegistry[hkey - kKeyBase].path;
    for (const RegKey& k : kRegistry) {
        if (strcmp(k.path, path) != 0 || strcasecmp(k.name, name.c_str()) != 0) continue;
        const uint32_t n = uint32_t(strlen(k.value)) + 1;
        if (type) W32(type, 1);  // REG_SZ
        if (data) {
            if (!size_p || R32(size_p) < n) {
                if (size_p) W32(size_p, n);
                return 234;  // ERROR_MORE_DATA
            }
            memcpy(Ptr(data), k.value, n);
        }
        if (size_p) W32(size_p, n);
        return 0;
    }
    return 2;
}
}  // namespace
RT_IMPORT(advapi32, RegOpenKeyExA) { return OpenKey(Arg(c, 0), GuestStr(Arg(c, 1)), Arg(c, 4)); }
RT_IMPORT(advapi32, RegOpenKeyExW) { return OpenKey(Arg(c, 0), GuestWStr(Arg(c, 1)), Arg(c, 4)); }
RT_IMPORT(advapi32, RegOpenKeyA) { return OpenKey(Arg(c, 0), GuestStr(Arg(c, 1)), Arg(c, 2)); }
RT_IMPORT(advapi32, RegQueryValueExA) { return QueryValue(Arg(c, 0), GuestStr(Arg(c, 1)), Arg(c, 3), Arg(c, 4), Arg(c, 5)); }
RT_IMPORT(advapi32, RegQueryValueExW) { return 2; }
RT_IMPORT(advapi32, RegEnumKeyA) { return 259; }  // ERROR_NO_MORE_ITEMS
RT_IMPORT(advapi32, RegCloseKey) { return 0; }
RT_IMPORT(advapi32, GetUserNameA) {
    const char name[] = "Player";
    if (R32(Arg(c, 1)) < sizeof name) return 0;
    memcpy(Ptr(Arg(c, 0)), name, sizeof name);
    W32(Arg(c, 1), sizeof name);
    return 1;
}
RT_IMPORT(advapi32, OpenProcessToken) { return 0; }
RT_IMPORT(advapi32, InitializeSecurityDescriptor) { return 1; }
RT_IMPORT(advapi32, SetSecurityDescriptorDacl) { return 1; }

// ---- shell32 ----
RT_IMPORT(shell32, SHGetFolderPathA) {
    // CSIDL_PERSONAL (5) and the rest: the user's documents
    strcpy(Ptr<char>(Arg(c, 4)), (Arg(c, 1) & 0xff) == 0x1a ? "C:\\Users\\Player\\AppData\\Roaming"
                                 : (Arg(c, 1) & 0xff) == 0x1c ? "C:\\Users\\Player\\AppData\\Local"
                                                              : "C:\\Users\\Player\\Documents");
    return 0;
}
RT_IMPORT(shell32, ShellExecuteA) { return 2; }

// ---- ole32, oleaut32 ----
RT_IMPORT(ole32, CoInitialize) { return 0; }
RT_IMPORT(ole32, CoInitializeEx) { return 0; }
RT_IMPORT(ole32, CoUninitialize) { return 0; }
RT_IMPORT(ole32, CoCreateInstance) {
    if (Arg(c, 4)) W32(Arg(c, 4), 0);
    const uint32_t g = Arg(c, 0);
    Log("CoCreateInstance({%08x-%04x-%04x-...}): no such class here", R32(g), R16(g + 4), R16(g + 6));
    return 0x80040154u;  // REGDB_E_CLASSNOTREG
}
RT_IMPORT(ole32, CoSetProxyBlanket) { return 0; }
RT_IMPORT(ole32, CoTaskMemFree) {
    HeapRelease(Arg(c, 0));
    return 0;
}
RT_IMPORT(ole32, PropVariantClear) {
    memset(Ptr(Arg(c, 0)), 0, 16);
    return 0;
}
RT_IMPORT(oleaut32, SysAllocString) {
    const uint32_t s = Arg(c, 0);
    if (!s) return 0;
    uint32_t n = 0;
    while (R16(s + 2 * n)) ++n;
    const uint32_t p = HeapAllocate(4 + 2 * n + 2);
    W32(p, 2 * n);
    memcpy(Ptr(p + 4), Ptr(s), 2 * n + 2);
    return p + 4;
}
RT_IMPORT(oleaut32, SysFreeString) {
    if (Arg(c, 0)) HeapRelease(Arg(c, 0) - 4);
    return 0;
}

// by ordinal in the exe: 2 SysAllocString, 6 SysFreeString
static ImportReg g_oa2("oleaut32", "#2", Imp_oleaut32_SysAllocString);
static ImportReg g_oa6("oleaut32", "#6", Imp_oleaut32_SysFreeString);

// ---- version: only PhysXCore.dll has a version here (2.8.3.37, the one translated) ----
namespace {
bool IsPhysXCore(const std::string& p) {
    const std::string l = LowerStr(p);
    return l.size() >= 13 && l.compare(l.size() - 13, 13, "physxcore.dll") == 0;
}
}  // namespace
RT_IMPORT(version, GetFileVersionInfoSizeA) {
    if (Arg(c, 1)) W32(Arg(c, 1), 0);
    return IsPhysXCore(GuestStr(Arg(c, 0))) ? 0x100 : 0;
}
RT_IMPORT(version, GetFileVersionInfoA) {
    if (!IsPhysXCore(GuestStr(Arg(c, 0))) || Arg(c, 2) < 0x60) return 0;
    // a block whose root value (VerQueryValue "\\") is the VS_FIXEDFILEINFO at offset 0x28
    const uint32_t b = Arg(c, 3);
    memset(Ptr(b), 0, 0x60);
    const uint32_t f = b + 0x28;
    W32(f, 0xfeef04bdu);
    W32(f + 4, 0x10000);
    W32(f + 8, 2u << 16 | 8u);     // 2.8
    W32(f + 12, 3u << 16 | 37u);   // .3.37
    W32(f + 16, 2u << 16 | 8u);
    W32(f + 20, 3u << 16 | 37u);
    return 1;
}
RT_IMPORT(version, VerQueryValueA) {
    if (GuestStr(Arg(c, 1)) != "\\") return 0;
    W32(Arg(c, 2), Arg(c, 0) + 0x28);
    W32(Arg(c, 3), 0x34);
    return 1;
}

// ---- wtsapi32, userenv ----
RT_IMPORT(wtsapi32, WTSRegisterSessionNotification) { return 1; }
RT_IMPORT(wtsapi32, WTSUnRegisterSessionNotification) { return 1; }
RT_IMPORT(userenv, CreateEnvironmentBlock) { return 0; }
RT_IMPORT(userenv, DestroyEnvironmentBlock) { return 1; }
RT_IMPORT(userenv, GetUserProfileDirectoryA) {
    const char dir[] = "C:\\Users\\Player";
    const uint32_t size = Arg(c, 2) ? R32(Arg(c, 2)) : 0;
    if (Arg(c, 2)) W32(Arg(c, 2), sizeof dir);
    if (size < sizeof dir || !Arg(c, 1)) return 0;
    memcpy(Ptr(Arg(c, 1)), dir, sizeof dir);
    return 1;
}

// ---- winmm: timers (audio output goes through the game's own sound library) ----

// ---- Steam (common.dll): the GOG build does not need it ----
RT_IMPORT(common, SteamAPI_Init) { return 1; }  // the GOG build's common.dll reports success
RT_IMPORT(common, SteamAPI_RestartAppIfNecessary) { return 0; }
RT_IMPORT(common, SteamAPI_Shutdown) { return 0; }
RT_IMPORT(common, SteamAPI_RunCallbacks) { return 0; }

// ISteamApps: the DLC loader calls it without a NULL check. Thiscall: `this` in ecx, the args on the stack.
// The DLC packs that are in the game folder are installed and owned; everything else answers no.
RT_IMPORT(common, SteamApps) {
    static uint32_t obj = 0;
    if (!obj) {
        auto zero = [](Ctx*) -> uint32_t { return 0; };
        auto yes = [](Ctx*) -> uint32_t { return 1; };
        const uint32_t vt = HeapAllocate(4 * 16, true);
        W32(vt + 0x00, HostThunk("ISteamApps::BIsSubscribed", yes, kStdcall, 0));
        W32(vt + 0x04, HostThunk("ISteamApps::BIsLowViolence", zero, kStdcall, 0));
        W32(vt + 0x08, HostThunk("ISteamApps::BIsCybercafe", zero, kStdcall, 0));
        W32(vt + 0x0c, HostThunk("ISteamApps::BIsVACBanned", zero, kStdcall, 0));
        W32(vt + 0x10, HostThunk("ISteamApps::GetCurrentGameLanguage", zero, kStdcall, 0));
        W32(vt + 0x14, HostThunk("ISteamApps::GetAvailableGameLanguages", zero, kStdcall, 0));
        W32(vt + 0x18, HostThunk("ISteamApps::BIsSubscribedApp", [](Ctx* c) -> uint32_t {
            Log("Steam: BIsSubscribedApp(%u) -> yes", Arg(c, 0));
            return 1;
        }, kStdcall, 4));
        W32(vt + 0x1c, HostThunk("ISteamApps::BIsDlcInstalled", [](Ctx* c) -> uint32_t {
            Log("Steam: BIsDlcInstalled(%u) -> yes", Arg(c, 0));
            return 1;
        }, kStdcall, 4));
        for (uint32_t i = 8; i < 16; ++i) W32(vt + 4 * i, HostThunk("ISteamApps::(other)", zero, kStdcall, 0));
        obj = HeapAllocate(8, true);
        W32(obj, vt);
    }
    return obj;
}


// ISteamUserStats (interface version 007): the achievement code calls it without a NULL check (SetAchievement and
// StoreStats when a chapter ends). Stats read as unset, writes succeed and are dropped.
RT_IMPORT(common, SteamUserStats) {
    static uint32_t obj = 0;
    if (!obj) {
        auto zero = [](Ctx*) -> uint32_t { return 0; };
        auto yes = [](Ctx*) -> uint32_t { return 1; };
        static uint32_t empty = 0;
        if (!empty) empty = HeapAllocate(4, true);
        // {name, bytes of arguments, handler}
        struct M { const char* name; uint32_t args; uint32_t (*fn)(Ctx*); };
        const M kMethods[] = {
            {"RequestCurrentStats", 0, yes},
            {"GetStat(int)", 8, [](Ctx* c) -> uint32_t { if (Arg(c, 1)) W32(Arg(c, 1), 0); return 0; }},
            {"GetStat(float)", 8, [](Ctx* c) -> uint32_t { if (Arg(c, 1)) W32(Arg(c, 1), 0); return 0; }},
            {"SetStat(int)", 8, yes},
            {"SetStat(float)", 8, yes},
            {"UpdateAvgRateStat", 16, yes},
            {"GetAchievement", 8, [](Ctx* c) -> uint32_t { if (Arg(c, 1)) W8(Arg(c, 1), 0); return 0; }},
            {"SetAchievement", 4, [](Ctx* c) -> uint32_t {
                 std::string n;
                 for (uint32_t p = Arg(c, 0); p && R8(p) && n.size() < 64; ++p) n += char(R8(p));
                 Log("Steam: achievement %s", n.c_str());
                 return 1;
             }},
            {"ClearAchievement", 4, yes},
            {"GetAchievementAndUnlockTime", 12, [](Ctx* c) -> uint32_t {
                 if (Arg(c, 1)) W8(Arg(c, 1), 0);
                 if (Arg(c, 2)) W32(Arg(c, 2), 0);
                 return 0;
             }},
            {"StoreStats", 0, yes},
            {"GetAchievementIcon", 4, zero},
            {"GetAchievementDisplayAttribute", 8, [](Ctx*) -> uint32_t { return empty; }},
            {"IndicateAchievementProgress", 12, yes},
            {"RequestUserStats", 8, zero},
            {"GetUserStat(int)", 16, zero},
            {"GetUserStat(float)", 16, zero},
            {"GetUserAchievement", 16, zero},
            {"GetUserAchievementAndUnlockTime", 20, zero},
            {"ResetAllStats", 4, yes},
            {"FindOrCreateLeaderboard", 12, zero},
            {"FindLeaderboard", 4, zero},
            {"GetLeaderboardName", 8, [](Ctx*) -> uint32_t { return empty; }},
            {"GetLeaderboardEntryCount", 8, zero},
            {"GetLeaderboardSortMethod", 8, zero},
            {"GetLeaderboardDisplayType", 8, zero},
            {"DownloadLeaderboardEntries", 20, zero},
            {"GetDownloadedLeaderboardEntry", 24, zero},
            {"UploadLeaderboardScore", 24, zero},
            {"GetNumberOfCurrentPlayers", 0, zero},
        };
        const uint32_t n = sizeof kMethods / sizeof kMethods[0];
        const uint32_t vt = HeapAllocate(4 * (n + 8), true);
        for (uint32_t i = 0; i < n; ++i) W32(vt + 4 * i, HostThunk(kMethods[i].name, kMethods[i].fn, kStdcall, kMethods[i].args));
        for (uint32_t i = n; i < n + 8; ++i) W32(vt + 4 * i, HostThunk("ISteamUserStats::(other)", zero, kStdcall, 0));
        obj = HeapAllocate(8, true);
        W32(obj, vt);
    }
    return obj;
}

}  // namespace rt

namespace rt {
// ---- d3dx9: no HLSL compiler (the game's shaders come precompiled) ----
RT_IMPORT(d3dx9_42, D3DXCompileShader) {
    for (int i = 7; i <= 9; ++i) {
        if (Arg(c, i)) W32(Arg(c, i), 0);
    }
    Log("D3DXCompileShader(%s, %s): not available", GuestStr(Arg(c, 4)).c_str(), GuestStr(Arg(c, 5)).c_str());
    return 0x80004005u;  // E_FAIL
}
RT_IMPORT(d3dx9_42, D3DXDisassembleShader) {
    if (Arg(c, 3)) W32(Arg(c, 3), 0);
    return 0x80004005u;
}
}  // namespace rt
