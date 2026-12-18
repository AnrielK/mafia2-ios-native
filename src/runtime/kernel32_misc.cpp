// kernel32: process and startup information, environment, versions, time, locales and code pages, modules,
// errors and exceptions, resources.
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include <chrono>
#include <cstdlib>
#include <map>
#include <mutex>
#include <string>
#include <strings.h>
#include <vector>

#include "runtime.h"

namespace rt {
namespace {

const char kCmdLine[] = "\"C:\\Mafia II\\pc\\mafia2.exe\"";
uint32_t g_cmd_a = 0, g_cmd_w = 0, g_env_a = 0, g_env_w = 0;

uint32_t WStrDup(const std::string& s) {
    const uint32_t p = HeapAllocate(2 * uint32_t(s.size()) + 2);
    for (size_t i = 0; i <= s.size(); ++i) W16(p + 2 * uint32_t(i), uint8_t(s.c_str()[i]));
    return p;
}

void StartupInfo(uint32_t s) {
    memset(Ptr(s), 0, 68);
    W32(s, 68);
}

uint64_t WinNow() {  // FILETIME of now (UTC)
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (uint64_t(ts.tv_sec) + 11644473600ull) * 10000000ull + uint64_t(ts.tv_nsec) / 100;
}

void SystemTimeOf(uint64_t ft, uint32_t out, bool local) {
    time_t t = time_t(ft / 10000000ull - 11644473600ull);
    struct tm tm;
    if (local) {
        localtime_r(&t, &tm);
    } else {
        gmtime_r(&t, &tm);
    }
    W16(out, uint16_t(tm.tm_year + 1900));
    W16(out + 2, uint16_t(tm.tm_mon + 1));
    W16(out + 4, uint16_t(tm.tm_wday));
    W16(out + 6, uint16_t(tm.tm_mday));
    W16(out + 8, uint16_t(tm.tm_hour));
    W16(out + 10, uint16_t(tm.tm_min));
    W16(out + 12, uint16_t(tm.tm_sec));
    W16(out + 14, uint16_t(ft / 10000 % 1000));
}

}  // namespace

// ---- process ----
RT_IMPORT(kernel32, GetCommandLineA) {
    if (!g_cmd_a) g_cmd_a = GuestStrDup(kCmdLine);
    return g_cmd_a;
}
RT_IMPORT(kernel32, GetCommandLineW) {
    if (!g_cmd_w) g_cmd_w = WStrDup(kCmdLine);
    return g_cmd_w;
}
RT_IMPORT(kernel32, GetStartupInfoA) {
    StartupInfo(Arg(c, 0));
    return 0;
}
RT_IMPORT(kernel32, GetStartupInfoW) {
    StartupInfo(Arg(c, 0));
    return 0;
}
RT_IMPORT(kernel32, GetEnvironmentStrings) {
    if (!g_env_a) {
        const char env[] = "PATH=C:\\Windows\\system32\0OS=Windows_NT\0\0";
        g_env_a = HeapAllocate(sizeof env);
        memcpy(Ptr(g_env_a), env, sizeof env);
    }
    return g_env_a;
}
RT_IMPORT(kernel32, GetEnvironmentStringsW) {
    if (!g_env_w) {
        const char env[] = "PATH=C:\\Windows\\system32\0OS=Windows_NT\0\0";
        g_env_w = HeapAllocate(2 * sizeof env);
        for (uint32_t i = 0; i < sizeof env; ++i) W16(g_env_w + 2 * i, uint8_t(env[i]));
    }
    return g_env_w;
}
RT_IMPORT(kernel32, FreeEnvironmentStringsA) { return 1; }
RT_IMPORT(kernel32, FreeEnvironmentStringsW) { return 1; }
RT_IMPORT(kernel32, SetEnvironmentVariableA) { return 1; }
RT_IMPORT(kernel32, SetEnvironmentVariableW) { return 1; }
RT_IMPORT(kernel32, SetHandleCount) { return Arg(c, 0); }
RT_IMPORT(kernel32, SetErrorMode) { return 0; }
RT_IMPORT(kernel32, IsDebuggerPresent) { return 0; }
RT_IMPORT(kernel32, ExitProcess) {
    Log("ExitProcess(%u)", Arg(c, 0));
    fflush(nullptr);
    _exit(int(Arg(c, 0)));
}
RT_IMPORT(kernel32, TerminateProcess) {
    Log("TerminateProcess(%u)", Arg(c, 1));
    fflush(nullptr);
    _exit(int(Arg(c, 1)));
}
RT_IMPORT(kernel32, FatalAppExitA) { Fatal("FatalAppExit: %s", GuestStr(Arg(c, 1)).c_str()); }
RT_IMPORT(kernel32, CreateProcessA) { return 0; }
RT_IMPORT(kernel32, CreateProcessW) { return 0; }
RT_IMPORT(kernel32, OpenProcess) { return 0; }
RT_IMPORT(kernel32, GetExitCodeProcess) { return 0; }
RT_IMPORT(kernel32, CreatePipe) { return 0; }
RT_IMPORT(kernel32, GetProcessTimes) {
    const uint64_t now = WinNow();
    const uint64_t zero = 0;
    for (int i = 0; i < 4; ++i) {
        if (Arg(c, 1 + i)) memcpy(Ptr(Arg(c, 1 + i)), i == 0 ? &now : &zero, 8);
    }
    return 1;
}
RT_IMPORT(kernel32, GetComputerNameA) {
    const char name[] = "IPHONE";
    if (R32(Arg(c, 1)) < sizeof name) return 0;
    memcpy(Ptr(Arg(c, 0)), name, sizeof name);
    W32(Arg(c, 1), sizeof name - 1);
    return 1;
}

// ---- versions ----
RT_IMPORT(kernel32, GetVersionExA) {
    const uint32_t v = Arg(c, 0);  // Windows 7 SP1
    W32(v + 4, 6);
    W32(v + 8, 1);
    W32(v + 12, 7601);
    W32(v + 16, 2);
    strcpy(Ptr<char>(v + 20), "Service Pack 1");
    if (R32(v) >= 156) {
        W16(v + 148, 1);
        W16(v + 150, 0);
        W16(v + 152, 0x100);
        W8(v + 154, 1);
    }
    return 1;
}

// ---- time ----
RT_IMPORT(kernel32, GetTickCount) {
    using namespace std::chrono;
    return uint32_t(duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}
RT_IMPORT(winmm, timeGetTime) {
    using namespace std::chrono;
    return uint32_t(duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}
RT_IMPORT(kernel32, QueryPerformanceFrequency) {
    const uint64_t f = 10000000;
    memcpy(Ptr(Arg(c, 0)), &f, 8);
    return 1;
}
RT_IMPORT(kernel32, QueryPerformanceCounter) {
    using namespace std::chrono;
    const uint64_t t = uint64_t(duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count() / 100);
    memcpy(Ptr(Arg(c, 0)), &t, 8);
    return 1;
}
RT_IMPORT(kernel32, GetSystemTimeAsFileTime) {
    const uint64_t t = WinNow();
    memcpy(Ptr(Arg(c, 0)), &t, 8);
    return 0;
}
RT_IMPORT(kernel32, GetSystemTime) {
    SystemTimeOf(WinNow(), Arg(c, 0), false);
    return 0;
}
RT_IMPORT(kernel32, GetLocalTime) {
    SystemTimeOf(WinNow(), Arg(c, 0), true);
    return 0;
}
RT_IMPORT(kernel32, FileTimeToSystemTime) {
    uint64_t t;
    memcpy(&t, Ptr(Arg(c, 0)), 8);
    SystemTimeOf(t, Arg(c, 1), false);
    return 1;
}
RT_IMPORT(kernel32, FileTimeToLocalFileTime) {
    uint64_t t;
    memcpy(&t, Ptr(Arg(c, 0)), 8);
    time_t now = time(nullptr);
    struct tm tm;
    localtime_r(&now, &tm);
    t += int64_t(tm.tm_gmtoff) * 10000000;
    memcpy(Ptr(Arg(c, 1)), &t, 8);
    return 1;
}
RT_IMPORT(kernel32, SystemTimeToFileTime) {
    const uint32_t s = Arg(c, 0);
    struct tm tm = {};
    tm.tm_year = R16(s) - 1900;
    tm.tm_mon = R16(s + 2) - 1;
    tm.tm_mday = R16(s + 6);
    tm.tm_hour = R16(s + 8);
    tm.tm_min = R16(s + 10);
    tm.tm_sec = R16(s + 12);
    const uint64_t t = (uint64_t(timegm(&tm)) + 11644473600ull) * 10000000ull + uint64_t(R16(s + 14)) * 10000;
    memcpy(Ptr(Arg(c, 1)), &t, 8);
    return 1;
}
RT_IMPORT(kernel32, SystemTimeToTzSpecificLocalTime) {
    memcpy(Ptr(Arg(c, 2)), Ptr(Arg(c, 1)), 16);
    return 1;
}
RT_IMPORT(kernel32, GetTimeZoneInformation) {
    memset(Ptr(Arg(c, 0)), 0, 172);
    return 0;  // TIME_ZONE_ID_UNKNOWN
}
RT_IMPORT(kernel32, GetTimeFormatA) {
    const std::string s = "12:00";
    if (!Arg(c, 5)) return uint32_t(s.size()) + 1;
    strncpy(Ptr<char>(Arg(c, 4)), s.c_str(), Arg(c, 5));
    return uint32_t(s.size()) + 1;
}
RT_IMPORT(kernel32, GetDateFormatA) {
    const std::string s = "1/1/2010";
    if (!Arg(c, 5)) return uint32_t(s.size()) + 1;
    strncpy(Ptr<char>(Arg(c, 4)), s.c_str(), Arg(c, 5));
    return uint32_t(s.size()) + 1;
}

// ---- locales and code pages (Windows-1252 is treated as Latin-1) ----
RT_IMPORT(kernel32, GetACP) { return 1252; }
RT_IMPORT(kernel32, GetOEMCP) { return 437; }
RT_IMPORT(kernel32, IsValidCodePage) { return Arg(c, 0) == 1252 || Arg(c, 0) == 437 || Arg(c, 0) == 65001; }
RT_IMPORT(kernel32, GetCPInfo) {
    const uint32_t o = Arg(c, 1);
    memset(Ptr(o), 0, 20);
    W32(o, 1);  // MaxCharSize
    W8(o + 4, '?');
    return 1;
}
RT_IMPORT(kernel32, GetUserDefaultLCID) { return 0x409; }
RT_IMPORT(kernel32, IsValidLocale) { return 1; }
RT_IMPORT(kernel32, EnumSystemLocalesA) { return 1; }
RT_IMPORT(kernel32, GetLocaleInfoA) {
    const uint32_t type = Arg(c, 1) & 0xffff, buf = Arg(c, 2), n = Arg(c, 3);
    std::string v;
    switch (type) {
        case 0x1004: v = "1252"; break;  // LOCALE_IDEFAULTANSICODEPAGE
        case 0x000b: v = "437"; break;   // LOCALE_IDEFAULTCODEPAGE
        case 0x0003: v = "ENU"; break;   // LOCALE_SABBREVLANGNAME
        case 0x0007: v = "USA"; break;
        case 0x0059: v = "en"; break;    // LOCALE_SISO639LANGNAME
        case 0x005a: v = "US"; break;
        case 0x000e: v = "."; break;     // decimal separator
        case 0x000f: v = ","; break;
        default: v = "0";
    }
    if (!n) return uint32_t(v.size()) + 1;
    strncpy(Ptr<char>(buf), v.c_str(), n);
    return uint32_t(v.size()) + 1;
}
RT_IMPORT(kernel32, GetLocaleInfoW) {
    const uint32_t buf = Arg(c, 2), n = Arg(c, 3);
    const std::string v = (Arg(c, 1) & 0xffff) == 0x1004 ? "1252" : "0";
    if (!n) return uint32_t(v.size()) + 1;
    for (size_t i = 0; i <= v.size() && i < n; ++i) W16(buf + 2 * uint32_t(i), uint8_t(v.c_str()[i]));
    return uint32_t(v.size()) + 1;
}
RT_IMPORT(kernel32, MultiByteToWideChar) {
    const uint32_t src = Arg(c, 2), dst = Arg(c, 4), cap = Arg(c, 5);
    int32_t n = int32_t(Arg(c, 3));
    const bool utf8 = Arg(c, 0) == 65001;
    std::vector<uint16_t> out;
    const uint32_t len = n < 0 ? uint32_t(strlen(Ptr<const char>(src))) + 1 : uint32_t(n);
    for (uint32_t i = 0; i < len; ++i) {
        uint32_t ch = R8(src + i);
        if (utf8 && ch >= 0x80) {
            int extra = ch >= 0xf0 ? 3 : ch >= 0xe0 ? 2 : ch >= 0xc0 ? 1 : 0;
            ch &= 0x3f >> extra;
            for (int k = 0; k < extra && i + 1 < len; ++k) ch = (ch << 6) | (R8(src + ++i) & 0x3f);
        }
        if (ch >= 0x10000) {
            ch -= 0x10000;
            out.push_back(uint16_t(0xd800 + (ch >> 10)));
            out.push_back(uint16_t(0xdc00 + (ch & 0x3ff)));
        } else {
            out.push_back(uint16_t(ch));
        }
    }
    if (!cap) return uint32_t(out.size());
    if (out.size() > cap) {
        SetLastError(122);
        return 0;
    }
    for (size_t i = 0; i < out.size(); ++i) W16(dst + 2 * uint32_t(i), out[i]);
    return uint32_t(out.size());
}
RT_IMPORT(kernel32, WideCharToMultiByte) {
    const uint32_t src = Arg(c, 2), dst = Arg(c, 4), cap = Arg(c, 5);
    int32_t n = int32_t(Arg(c, 3));
    const bool utf8 = Arg(c, 0) == 65001;
    uint32_t len = 0;
    if (n < 0) {
        while (R16(src + 2 * len)) ++len;
        ++len;
    } else {
        len = uint32_t(n);
    }
    std::string out;
    for (uint32_t i = 0; i < len; ++i) {
        uint32_t ch = R16(src + 2 * i);
        if (!utf8) {
            out += ch < 0x100 ? char(ch) : '?';
            continue;
        }
        if (ch >= 0xd800 && ch < 0xdc00 && i + 1 < len) ch = 0x10000 + ((ch - 0xd800) << 10) + (R16(src + 2 * ++i) - 0xdc00);
        if (ch < 0x80) {
            out += char(ch);
        } else if (ch < 0x800) {
            out += char(0xc0 | ch >> 6);
            out += char(0x80 | (ch & 0x3f));
        } else if (ch < 0x10000) {
            out += char(0xe0 | ch >> 12);
            out += char(0x80 | (ch >> 6 & 0x3f));
            out += char(0x80 | (ch & 0x3f));
        } else {
            out += char(0xf0 | ch >> 18);
            out += char(0x80 | (ch >> 12 & 0x3f));
            out += char(0x80 | (ch >> 6 & 0x3f));
            out += char(0x80 | (ch & 0x3f));
        }
    }
    if (!cap) return uint32_t(out.size());
    if (out.size() > cap) {
        SetLastError(122);
        return 0;
    }
    memcpy(Ptr(dst), out.data(), out.size());
    return uint32_t(out.size());
}
RT_IMPORT(kernel32, LCMapStringA) {
    const uint32_t flags = Arg(c, 1), src = Arg(c, 2), dst = Arg(c, 4), cap = Arg(c, 5);
    int32_t n = int32_t(Arg(c, 3));
    const uint32_t len = n < 0 ? uint32_t(strlen(Ptr<const char>(src))) + 1 : uint32_t(n);
    if (!cap) return len;
    for (uint32_t i = 0; i < len && i < cap; ++i) {
        uint8_t ch = R8(src + i);
        if (flags & 0x100) ch = uint8_t(tolower(ch));
        if (flags & 0x200) ch = uint8_t(toupper(ch));
        W8(dst + i, ch);
    }
    return len;
}
RT_IMPORT(kernel32, LCMapStringW) {
    const uint32_t flags = Arg(c, 1), src = Arg(c, 2), dst = Arg(c, 4), cap = Arg(c, 5);
    int32_t n = int32_t(Arg(c, 3));
    uint32_t len = 0;
    if (n < 0) {
        while (R16(src + 2 * len)) ++len;
        ++len;
    } else {
        len = uint32_t(n);
    }
    if (!cap) return len;
    for (uint32_t i = 0; i < len && i < cap; ++i) {
        uint16_t ch = R16(src + 2 * i);
        if (ch < 0x80 && (flags & 0x100)) ch = uint16_t(tolower(ch));
        if (ch < 0x80 && (flags & 0x200)) ch = uint16_t(toupper(ch));
        W16(dst + 2 * i, ch);
    }
    return len;
}
RT_IMPORT(kernel32, GetStringTypeA) {
    const uint32_t src = Arg(c, 2), out = Arg(c, 4);
    int32_t n = int32_t(Arg(c, 3));
    const uint32_t len = n < 0 ? uint32_t(strlen(Ptr<const char>(src))) + 1 : uint32_t(n);
    for (uint32_t i = 0; i < len; ++i) {
        const int ch = R8(src + i);
        uint16_t t = 0;
        if (isupper(ch)) t |= 1;
        if (islower(ch)) t |= 2;
        if (isdigit(ch)) t |= 4;
        if (isspace(ch)) t |= 8;
        if (ispunct(ch)) t |= 0x10;
        if (iscntrl(ch)) t |= 0x20;
        if (ch == ' ' || ch == '\t') t |= 0x40;
        if (isxdigit(ch)) t |= 0x80;
        if (isalpha(ch)) t |= 0x100;
        W16(out + 2 * i, t);
    }
    return 1;
}
RT_IMPORT(kernel32, GetStringTypeW) {
    const uint32_t src = Arg(c, 1), out = Arg(c, 3);
    int32_t n = int32_t(Arg(c, 2));
    uint32_t len = 0;
    if (n < 0) {
        while (R16(src + 2 * len)) ++len;
        ++len;
    } else {
        len = uint32_t(n);
    }
    for (uint32_t i = 0; i < len; ++i) {
        const uint32_t ch = R16(src + 2 * i);
        uint16_t t = 0;
        if (ch < 0x80) {
            if (isupper(int(ch))) t |= 1;
            if (islower(int(ch))) t |= 2;
            if (isdigit(int(ch))) t |= 4;
            if (isspace(int(ch))) t |= 8;
            if (ispunct(int(ch))) t |= 0x10;
            if (iscntrl(int(ch))) t |= 0x20;
            if (ch == ' ' || ch == '\t') t |= 0x40;
            if (isxdigit(int(ch))) t |= 0x80;
            if (isalpha(int(ch))) t |= 0x100;
        } else {
            t = 0x100 | 0x2;
        }
        W16(out + 2 * i, t);
    }
    return 1;
}
RT_IMPORT(kernel32, CompareStringA) {
    std::string a = Arg(c, 3) == 0xffffffffu ? GuestStr(Arg(c, 2)) : std::string(Ptr<const char>(Arg(c, 2)), Arg(c, 3));
    std::string b = Arg(c, 5) == 0xffffffffu ? GuestStr(Arg(c, 4)) : std::string(Ptr<const char>(Arg(c, 4)), Arg(c, 5));
    const int r = (Arg(c, 1) & 1) ? strcasecmp(a.c_str(), b.c_str()) : strcmp(a.c_str(), b.c_str());
    return r < 0 ? 1 : r > 0 ? 3 : 2;
}
RT_IMPORT(kernel32, CompareStringW) {
    auto get = [&](uint32_t p, uint32_t n) {
        std::u16string s;
        for (uint32_t i = 0; n == 0xffffffffu ? R16(p + 2 * i) != 0 : i < n; ++i) {
            uint16_t ch = R16(p + 2 * i);
            if ((Arg(c, 1) & 1) && ch < 0x80) ch = uint16_t(tolower(ch));
            s += char16_t(ch);
        }
        return s;
    };
    const std::u16string a = get(Arg(c, 2), Arg(c, 3)), b = get(Arg(c, 4), Arg(c, 5));
    return a < b ? 1 : a > b ? 3 : 2;
}
RT_IMPORT(kernel32, lstrlenW) {
    uint32_t n = 0;
    if (Arg(c, 0)) {
        while (R16(Arg(c, 0) + 2 * n)) ++n;
    }
    return n;
}
RT_IMPORT(kernel32, lstrcmpiW) {
    const std::string a = GuestWStr(Arg(c, 0)), b = GuestWStr(Arg(c, 1));
    const int r = strcasecmp(a.c_str(), b.c_str());
    return uint32_t(r < 0 ? -1 : r > 0 ? 1 : 0);
}

// ---- modules ----
namespace {
std::map<std::string, uint32_t> g_modules;  // lower-case name -> fake module handle
std::map<uint32_t, std::string> g_module_names;
uint32_t ModuleHandle(std::string name) {
    for (auto& ch : name) ch = char(tolower(ch));
    if (name.empty() || name == "mafia2.exe" || name == "mafia2") return kImageBase;
    if (name.size() > 4 && name.compare(name.size() - 4, 4, ".dll") == 0) name.resize(name.size() - 4);
    static uint32_t next = 0x7e000000u;
    auto it = g_modules.find(name);
    if (it != g_modules.end()) return it->second;
    g_module_names[next += 0x10000] = name;
    return g_modules[name] = next;
}
}  // namespace
RT_IMPORT(kernel32, GetModuleHandleA) { return Arg(c, 0) ? ModuleHandle(GuestStr(Arg(c, 0))) : kImageBase; }
RT_IMPORT(kernel32, GetModuleHandleW) { return Arg(c, 0) ? ModuleHandle(GuestWStr(Arg(c, 0))) : kImageBase; }
RT_IMPORT(kernel32, GetModuleHandleExA) {
    if (Arg(c, 2)) W32(Arg(c, 2), kImageBase);
    return 1;
}
RT_IMPORT(kernel32, LoadLibraryA) {
    const std::string n = GuestStr(Arg(c, 0));
    Log("LoadLibraryA(%s)", n.c_str());
    if (const uint32_t b = LoadTranslatedDll(n)) return b;
    return ModuleHandle(n);
}
RT_IMPORT(kernel32, LoadLibraryW) {
    const std::string n = GuestWStr(Arg(c, 0));
    Log("LoadLibraryW(%s)", n.c_str());
    if (const uint32_t b = LoadTranslatedDll(n)) return b;
    return ModuleHandle(n);
}
RT_IMPORT(kernel32, FreeLibrary) { return 1; }
RT_IMPORT(kernel32, GetProcAddress) {
    const uint32_t name = Arg(c, 1);
    std::string dll;
    if (name >= 0x10000 && DllByBase(Arg(c, 0), &dll)) {
        if (const uint32_t a = DllExport(dll, GuestStr(name))) return a;
    }
    auto m = g_module_names.find(Arg(c, 0));
    if (m != g_module_names.end() && name >= 0x10000) {
        if (const uint32_t a = ProcAddress(m->second, GuestStr(name))) {
            if (m->second == "dsound") Log("GetProcAddress(%s!%s) -> %08x", m->second.c_str(), GuestStr(name).c_str(), a);
            return a;
        }
    }
    Log("GetProcAddress(%08x, %s): not found", Arg(c, 0), name < 0x10000 ? "#ordinal" : GuestStr(name).c_str());
    SetLastError(127);
    return 0;
}

// ---- fiber local storage (= TLS here), pointer encoding ----
RT_IMPORT(kernel32, FlsAlloc) { return TlsAllocSlot(); }
RT_IMPORT(kernel32, FlsFree) { return 1; }
RT_IMPORT(kernel32, FlsGetValue) { return Arg(c, 0) < 64 ? R32(TebAddr() + 0xe10 + 4 * Arg(c, 0)) : 0; }
RT_IMPORT(kernel32, FlsSetValue) {
    if (Arg(c, 0) >= 64) return 0;
    W32(TebAddr() + 0xe10 + 4 * Arg(c, 0), Arg(c, 1));
    return 1;
}
RT_IMPORT(kernel32, EncodePointer) { return Arg(c, 0); }
RT_IMPORT(kernel32, DecodePointer) { return Arg(c, 0); }
RT_IMPORT(kernel32, IsProcessorFeaturePresent) { return Arg(c, 0) == 6 ? 1 : 0; }  // SSE (no SSE2, as cpuid)

// ---- errors and exceptions ----
RT_IMPORT(kernel32, GetLastError) { return GetLastError(); }
RT_IMPORT(kernel32, SetLastError) {
    SetLastError(Arg(c, 0));
    return 0;
}
RT_IMPORT(kernel32, SetUnhandledExceptionFilter) { return 0; }
RT_IMPORT(kernel32, UnhandledExceptionFilter) { return 0; }
// ---- structured exceptions: the fs:[0] chain of registrations {next, handler} ----
namespace {
constexpr uint32_t kChainEnd = 0xffffffffu;
constexpr uint32_t EXCEPTION_NONCONTINUABLE = 1, EXCEPTION_UNWINDING = 2, EXCEPTION_EXIT_UNWIND = 4;

// A CONTEXT (x86, 716 bytes) with the registers the handlers look at
uint32_t MakeContext(Ctx* c, uint32_t eip) {
    const uint32_t ctx = HeapAllocate(716, true);
    W32(ctx, 0x10007);  // CONTEXT_FULL
    W32(ctx + 0x9c, c->r[7]);
    W32(ctx + 0xa0, c->r[6]);
    W32(ctx + 0xa4, c->r[3]);
    W32(ctx + 0xa8, c->r[2]);
    W32(ctx + 0xac, c->r[1]);
    W32(ctx + 0xb0, c->r[0]);
    W32(ctx + 0xb4, c->r[5]);
    W32(ctx + 0xb8, eip);
    W32(ctx + 0xc4, c->r[4]);
    return ctx;
}
}  // namespace

RT_IMPORT(kernel32, RaiseException) {
    const uint32_t code = Arg(c, 0), flags = Arg(c, 1), nargs = Arg(c, 2), args = Arg(c, 3);
    if (code == 0x406d1388u) return 0;  // MS_VC_EXCEPTION: a thread's name for the debugger
    const uint32_t from = R32(c->r[4]);
    // EXCEPTION_RECORD: code, flags, nested record, address, number of parameters, parameters[15]
    const uint32_t rec = HeapAllocate(80, true);
    W32(rec, code);
    W32(rec + 4, flags & EXCEPTION_NONCONTINUABLE);
    W32(rec + 12, from);
    W32(rec + 16, nargs > 15 ? 15 : nargs);
    for (uint32_t i = 0; i < nargs && i < 15; ++i) W32(rec + 20 + 4 * i, R32(args + 4 * i));
    const uint32_t ctx = MakeContext(c, from);
    static int logged = 0;
    if (++logged <= 50) Log("RaiseException(%08x) from %08x", code, from);
    const uint32_t teb = c->fs_base;
    for (uint32_t reg = R32(teb); reg && reg != kChainEnd; reg = R32(reg)) {
        // handler(record, registration, context, dispatcher context): cdecl. A C++ catch does not come back here:
        // the CRT unwinds and jumps to the catch's continuation (Dispatch resumes that function).
        const uint32_t r = CallGuest(R32(reg + 4), {rec, reg, ctx, 0}, kCdecl);
        if (r == 0) {  // ExceptionContinueExecution
            if (flags & EXCEPTION_NONCONTINUABLE) Fatal("exception %08x: a handler continued a noncontinuable one", code);
            return 0;
        }
    }
    Fatal("unhandled exception %08x raised from %08x", code, from);
}

// RtlUnwind(target frame, target ip, record, return value): the handlers above the target frame run with the
// unwinding flag and their registrations come off the chain.
RT_IMPORT(kernel32, RtlUnwind) {
    const uint32_t target = Arg(c, 0);
    uint32_t rec = Arg(c, 2);
    if (!rec) {
        rec = HeapAllocate(80, true);
        W32(rec, 0xc0000027u);  // STATUS_UNWIND
    }
    W32(rec + 4, R32(rec + 4) | EXCEPTION_UNWINDING | (target ? 0 : EXCEPTION_EXIT_UNWIND));
    const uint32_t ctx = MakeContext(c, R32(c->r[4]));
    const uint32_t teb = c->fs_base;
    uint32_t reg = R32(teb);
    while (reg && reg != kChainEnd && reg != target) {
        CallGuest(R32(reg + 4), {rec, reg, ctx, 0}, kCdecl);
        reg = R32(reg);
        W32(teb, reg);
    }
    return Arg(c, 3);
}

RT_IMPORT(kernel32, FormatMessageA) { return 0; }

// ---- resources of the exe (string tables, dialogs): a resource handle is the data entry's address ----
namespace {
// The entry of id (or name: a guest string, UTF-16 in the directory) in a resource directory, 0 if none.
uint32_t ResEntry(uint32_t rsrc, uint32_t dir, uint32_t id, const std::string* name) {
    const uint32_t named = R16(dir + 12), ids = R16(dir + 14);
    for (uint32_t i = 0; i < named + ids; ++i) {
        const uint32_t e = dir + 16 + 8 * i, n = R32(e), off = R32(e + 4);
        bool match;
        if (n & 0x80000000u) {
            if (!name) continue;
            const uint32_t str = rsrc + (n & 0x7fffffffu);
            std::string s;
            for (uint32_t k = 0; k < R16(str); ++k) s += char(toupper(R16(str + 2 + 2 * k) & 0xff));
            match = s == *name;
        } else {
            match = !name && n == id;
        }
        if (match) return off;
    }
    return 0;
}
uint32_t FindRes(uint32_t type, uint32_t name, bool wide) {
    const uint32_t img = kImageBase, pe = img + R32(img + 0x3c);
    const uint32_t rva = R32(pe + 24 + 96 + 2 * 8);
    if (!rva) return 0;
    const uint32_t rsrc = img + rva;
    auto key = [&](uint32_t v, std::string* out) -> std::string* {
        if (v < 0x10000) return nullptr;
        *out = wide ? GuestWStr(v) : GuestStr(v);
        for (auto& ch : *out) ch = char(toupper(ch));
        return out;
    };
    std::string tn, nn;
    uint32_t e = ResEntry(rsrc, rsrc, type, key(type, &tn));
    if (!(e & 0x80000000u)) return 0;
    e = ResEntry(rsrc, rsrc + (e & 0x7fffffffu), name, key(name, &nn));
    if (!(e & 0x80000000u)) return 0;
    const uint32_t langs = rsrc + (e & 0x7fffffffu);  // first language
    if (R16(langs + 12) + R16(langs + 14) == 0) return 0;
    const uint32_t le = R32(langs + 16 + 4);
    return (le & 0x80000000u) ? 0 : rsrc + le;  // IMAGE_RESOURCE_DATA_ENTRY: rva, size
}
}  // namespace
RT_IMPORT(kernel32, FindResourceExA) { return FindRes(Arg(c, 1), Arg(c, 2), false); }
RT_IMPORT(kernel32, FindResourceW) { return FindRes(Arg(c, 2), Arg(c, 1), true); }
RT_IMPORT(kernel32, LoadResource) { return Arg(c, 1) ? kImageBase + R32(Arg(c, 1)) : 0; }  // the data itself
RT_IMPORT(kernel32, LockResource) { return Arg(c, 0); }
RT_IMPORT(kernel32, SizeofResource) { return Arg(c, 1) ? R32(Arg(c, 1) + 4) : 0; }

}  // namespace rt
