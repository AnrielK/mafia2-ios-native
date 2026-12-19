// Import thunks, Dispatch and the log.
//
// Every IAT slot and every host callback gets its own thunk address (kThunkBase + 4 * index). A guest call through
// one lands in Dispatch, which runs the registered host handler with the guest stack as its arguments, then does
// the callee's part of the return: pop the return address and, for stdcall, the argument bytes.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <map>
#include <set>
#include <unordered_map>
#include <mutex>
#include <vector>

#include "runtime.h"

namespace rt {
namespace {

struct Thunk {
    std::string dll, name;
    CallConv conv = kStdcall;
    int32_t arg_bytes = 0;
    ImportFn fn = nullptr;
    bool warned = false;
};

struct ListEntry {
    uint32_t iat;
    const char* dll;
    const char* name;
    CallConv conv;
    int32_t arg_bytes;
};
const ListEntry kList[] = {
#define IMPORT(iat, dll, name, conv, nb) {iat, dll, name, conv, nb},
#include "import_list.inc"
#undef IMPORT
};

// Never reallocated (a thread can sit in a handler, e.g. WaitForSingleObject, while a DLL load adds thunks): room
// for every thunk address of the thunk page, reserved up front.
std::vector<Thunk>& Thunks() {
    static std::vector<Thunk>* t = [] {
        auto* v = new std::vector<Thunk>();
        v->reserve(kThunkSize / 4);
        return v;
    }();
    return *t;
}
std::map<std::string, ImportFn>& Registry() {
    static std::map<std::string, ImportFn> r;
    return r;
}
std::mutex g_thunk_mutex;
std::mutex g_log_mutex;
FILE* g_log = nullptr;

void VLog(const char* fmt, va_list ap) {
    char buf[2048];
    vsnprintf(buf, sizeof buf, fmt, ap);
    std::lock_guard<std::mutex> l(g_log_mutex);
    fprintf(stderr, "%s\n", buf);
    if (g_log) {
        fprintf(g_log, "%s\n", buf);
        fflush(g_log);
    }
}

void EnsureThunkPage() {
    static bool mapped = false;
    if (!mapped) {
        MapFixed(kThunkBase, kThunkSize);
        memset(Ptr(kThunkBase), 0xcc, kThunkSize);
        mapped = true;
    }
}

}  // namespace

void Log(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    VLog(fmt, ap);
    va_end(ap);
}

void Fatal(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    VLog(fmt, ap);
    va_end(ap);
    abort();
}

void SetLogFile(const std::string& path) { g_log = fopen(path.c_str(), "w"); }

ImportReg::ImportReg(const char* dll, const char* name, ImportFn fn) {
    Registry()[std::string(dll) + "!" + name] = fn;
}

void AddImportThunk(uint32_t iat, const std::string& dll, const std::string& name) {
    EnsureThunkPage();
    std::lock_guard<std::mutex> l(g_thunk_mutex);
    Thunk t;
    t.dll = dll;
    t.name = name;
    t.arg_bytes = -1;
    for (const ListEntry& e : kList) {
        if (e.iat == iat) {
            t.conv = e.conv;
            t.arg_bytes = e.arg_bytes;
        }
    }
    if (t.arg_bytes < 0) Fatal("imports: %s!%s is not in import_list.inc", dll.c_str(), name.c_str());
    if (Thunks().size() >= kThunkSize / 4 - 8) Fatal("imports: out of thunk addresses");
    W32(iat, kThunkBase + 4 * uint32_t(Thunks().size()));
    Thunks().push_back(t);
}

uint32_t HostThunk(const char* name, ImportFn fn, CallConv conv, uint32_t arg_bytes) {
    EnsureThunkPage();
    std::lock_guard<std::mutex> l(g_thunk_mutex);
    Thunk t;
    t.dll = "host";
    t.name = name;
    t.conv = conv;
    t.arg_bytes = int32_t(arg_bytes);
    t.fn = fn;
    const uint32_t a = kThunkBase + 4 * uint32_t(Thunks().size());
    if (a >= kReturnToHost) Fatal("imports: out of thunk addresses");
    Thunks().push_back(t);
    return a;
}

// GetProcAddress: functions looked up at run time, with their stdcall argument bytes.
uint32_t ProcAddress(const std::string& dll, const std::string& name) {
    static const std::map<std::string, uint32_t> kDynamic = {
        {"kernel32!FlsAlloc", 4}, {"kernel32!FlsFree", 4}, {"kernel32!FlsGetValue", 4},
        {"kernel32!FlsSetValue", 8}, {"kernel32!EncodePointer", 4}, {"kernel32!DecodePointer", 4},
        {"kernel32!InitializeCriticalSectionEx", 12}, {"kernel32!IsProcessorFeaturePresent", 4},
        {"kernel32!GetFileAttributesExA", 12}, {"kernel32!InitializeCriticalSectionAndSpinCount", 8}, {"userenv!GetUserProfileDirectoryA", 12},
        {"dsound!DirectSoundCreate8", 12}, {"dsound!DirectSoundCreate", 12}, {"dsound!DirectSoundEnumerateA", 8},
        {"dsound!DirectSoundEnumerateW", 8}, {"dsound!DirectSoundCaptureCreate8", 12},
        {"dsound!DirectSoundCaptureCreate", 12}, {"dsound!DirectSoundCaptureEnumerateA", 8},
        {"dsound!DirectSoundCaptureEnumerateW", 8}, {"dsound!DirectSoundFullDuplexCreate", 40}, {"dsound!GetDeviceID", 8},
    };
    static std::map<std::string, uint32_t> cache;
    const std::string key = dll + "!" + name;
    auto c = cache.find(key);
    if (c != cache.end()) return c->second;
    auto d = kDynamic.find(key);
    auto r = Registry().find(key);
    if (d == kDynamic.end() || r == Registry().end()) return 0;
    return cache[key] = HostThunk(key.c_str(), r->second, kStdcall, d->second);
}

void BindImports() {
    static size_t bound = 0;  // thunks before this index were bound by an earlier call
    int missing = 0;
    std::string list;
    for (size_t i = bound; i < Thunks().size(); ++i) {
        Thunk& t = Thunks()[i];
        if (t.fn) continue;
        auto it = Registry().find(t.dll + "!" + t.name);
        if (it != Registry().end()) {
            t.fn = it->second;
        } else {
            ++missing;
            list += " " + t.dll + "!" + t.name;
        }
    }
    Log("imports: %zu new thunks, %d without a handler (they return 0):%s", Thunks().size() - bound, missing, list.c_str());
    bound = Thunks().size();
}

bool CallImport(Ctx* c, uint32_t target) {
    if (target < kThunkBase || target >= kThunkBase + kThunkSize) return false;
    const uint32_t idx = (target - kThunkBase) / 4;
    if (idx >= Thunks().size()) return false;
    Thunk& t = Thunks()[idx];
    // what the return needs, read before the handler runs (it may block for a long time)
    const uint32_t pop = 4 + (t.conv == kStdcall ? uint32_t(t.arg_bytes) : 0);
    static const bool trace = getenv("RT_TRACE") != nullptr;
    if (trace) Log("[%x] %s!%s(%08x, %08x, %08x) from %08x", rt::CurrentThreadId(), t.dll.c_str(), t.name.c_str(),
                   Arg(c, 0), Arg(c, 1), Arg(c, 2), R32(c->r[4]));
    uint32_t r = 0;
    if (t.fn) {
        r = t.fn(c);
    } else if (!t.warned) {
        t.warned = true;
        Log("imports: unimplemented %s!%s called from %08x (returns 0)", t.dll.c_str(), t.name.c_str(), R32(c->r[4]));
    }
    c->r[0] = r;
    c->r[4] += pop;
    return true;
}

}  // namespace rt

namespace {
std::vector<GuestFnEntry>& FnTable() {
    static std::vector<GuestFnEntry> t;
    return t;
}
}  // namespace

// Lookup for Dispatch: an open-addressing hash of the translated functions (one probe in the common case, where the
// binary search over the sorted table took ~17 dependent loads). Built while the tables register (static
// constructors, before any guest code runs), so lookups need no lock.
namespace {
using FnSlot = GuestFnEntry;  // va 0: empty; the same layout as the call-site caches' entries (GuestIc)
FnSlot* g_slots = nullptr;
uint32_t g_slot_mask = 0;

inline uint32_t SlotOf(uint32_t va) { return (va * 0x9e3779b1u) >> 7; }

void RebuildFnHash() {
    const std::vector<GuestFnEntry>& t = FnTable();
    uint32_t size = 1;
    while (size < t.size() * 2) size <<= 1;
    delete[] g_slots;
    g_slots = new FnSlot[size]();
    g_slot_mask = size - 1;
    for (const GuestFnEntry& e : t) {
        if (!e.va) continue;
        uint32_t i = SlotOf(e.va) & g_slot_mask;
        while (g_slots[i].va && g_slots[i].va != e.va) i = (i + 1) & g_slot_mask;
        g_slots[i] = {e.va, e.fn};
    }
}

inline const FnSlot* FindSlot(uint32_t va) {
    if (!g_slots) return nullptr;
    for (uint32_t i = SlotOf(va) & g_slot_mask;; i = (i + 1) & g_slot_mask) {
        const FnSlot& s = g_slots[i];
        if (s.va == va) return s.fn ? &s : nullptr;
        if (!s.va) return nullptr;
    }
}

// call-site cache entries for import thunks (fn NULL: DispatchImport), one per thunk address, never freed
const GuestFnEntry* ImportEntry(uint32_t va) {
    static std::mutex m;
    static std::unordered_map<uint32_t, GuestFnEntry*> entries;
    std::lock_guard<std::mutex> l(m);
    GuestFnEntry*& e = entries[va];
    if (!e) e = new GuestFnEntry{va, nullptr};
    return e;
}
}  // namespace

extern "C" void RegisterFnTable(const GuestFnEntry* table, uint32_t count) {
    // called by static constructors before main: the images do not overlap, so a merge keeps the order
    std::vector<GuestFnEntry>& t = FnTable();
    t.insert(t.end(), table, table + count);
    std::sort(t.begin(), t.end(), [](const GuestFnEntry& a, const GuestFnEntry& b) { return a.va < b.va; });
    RebuildFnHash();
}

// the last indirect calls of each thread (with esp and ecx), for the crash log
namespace rt {
void DumpRecentCalls() {
    Ctx* c = CurrentCtx();
    if (!c) return;
    for (uint32_t i = 0; i < 32 && i < c->recent_n; ++i) {
        const uint32_t* e = c->recent[(c->recent_n - 1 - i) & 31];
        Log("  recent call %2u: %08x (esp %08x, ecx %08x)", i, e[0], e[1], e[2]);
    }
}
}  // namespace rt

namespace {
void CallChecked(Ctx* c, uint32_t target, GuestFn fn) {
    const uint32_t esp = c->r[4];
    fn(c);
    // a call returns with esp above the return address (ret / ret n): lower means the callee lost stack
    // (a translation or calling convention error); logged once per function
    if (c->r[4] < esp + 4 && R32(esp) != rt::kReturnToHost) {
        static std::mutex m;
        static std::set<uint32_t> seen;
        std::lock_guard<std::mutex> l(m);
        if (seen.insert(target).second) {
            rt::Log("stack: %08x returned to %08x with esp %08x, %d bytes below the call's (thread %x)", target,
                    R32(esp), c->r[4], int(esp + 4 - c->r[4]), rt::CurrentThreadId());
        }
    }
}

// Dispatch's work after the recent-call ring; ic: the call site's cache to fill (null from plain Dispatch)
void DispatchSlow(Ctx* c, uint32_t target, GuestIc* ic) {
    if (const FnSlot* s = FindSlot(target)) {
        if (ic) __atomic_store_n(&ic->e, s, __ATOMIC_RELEASE);
        CallChecked(c, target, s->fn);
        return;
    }
    if (rt::CallImport(c, target)) {
        if (ic) __atomic_store_n(&ic->e, ImportEntry(target), __ATOMIC_RELEASE);
        return;
    }
    // a jump into a function further up this thread's stack (a catch block's continuation): resume it there
    for (EhResume* e = static_cast<EhResume*>(c->eh); e; e = e->prev) {
        if (target >= e->lo && target < e->hi) {
            e->target = target;
            c->eh = e;
            _longjmp(e->jb, 1);
        }
    }
    Untranslated(c, target);
}
}  // namespace

extern "C" void Dispatch(Ctx* c, uint32_t target) {
    {
        uint32_t* e = c->recent[c->recent_n++ & 31];
        e[0] = target;
        e[1] = c->r[4];
        e[2] = c->r[1];
    }
    DispatchSlow(c, target, nullptr);
}

extern "C" void DispatchMiss(Ctx* c, uint32_t target, GuestIc* ic) { DispatchSlow(c, target, ic); }

extern "C" void DispatchImport(Ctx* c, uint32_t target) {
    if (!rt::CallImport(c, target)) DispatchSlow(c, target, nullptr);
}

extern "C" void Untranslated(Ctx* c, uint32_t target) {
    rt::Fatal("untranslated code at %08x (called from %08x, esp %08x)", target, R32(c->r[4]), c->r[4]);
}

// A Core 2 class CPU with SSE (no SSE2, so the CRT keeps its x87 math functions).
extern "C" void Cpuid(Ctx* c) {
    const uint32_t leaf = c->r[0];
    uint32_t a = 0, b = 0, cx = 0, d = 0;
    if (leaf == 0) {
        a = 1;
        memcpy(&b, "Genu", 4);
        memcpy(&d, "ineI", 4);
        memcpy(&cx, "ntel", 4);
    } else if (leaf == 1) {
        a = 0x000006fb;                          // family 6, model 15
        b = 0x00040800;                          // 4 logical processors
        d = (1u << 0) | (1u << 4) | (1u << 8) | (1u << 15) | (1u << 23) | (1u << 24) | (1u << 25);
    } else if (leaf == 0x80000000u) {
        a = 0x80000004u;
    } else if (leaf >= 0x80000002u && leaf <= 0x80000004u) {
        static const char brand[49] = "Apple Silicon (recompiled)                      ";
        memcpy(&a, brand + 16 * (leaf - 0x80000002u), 4);
        memcpy(&b, brand + 16 * (leaf - 0x80000002u) + 4, 4);
        memcpy(&cx, brand + 16 * (leaf - 0x80000002u) + 8, 4);
        memcpy(&d, brand + 16 * (leaf - 0x80000002u) + 12, 4);
    }
    c->r[0] = a;
    c->r[3] = b;
    c->r[1] = cx;
    c->r[2] = d;
}

extern "C" uint64_t Rdtsc(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return uint64_t(ts.tv_sec) * 1000000000ull + uint64_t(ts.tv_nsec);
}

extern "C" void Interrupt(Ctx* c, uint32_t n, uint32_t at) {
    rt::Log("int %u at %08x (esp %08x): ignored", n, at, c->r[4]);
}
