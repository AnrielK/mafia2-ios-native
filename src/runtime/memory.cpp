// Guest address space: a 4 GiB window reserved inaccessible at startup; parts become read/write as the guest
// allocates them (the kernel commits pages on first touch, which is close enough to VirtualAlloc's reserve/commit).
// On iOS the window needs the extended-virtual-addressing entitlement.
#include <sys/mman.h>

#include <map>
#include <mutex>

#include "runtime.h"

uint8_t* g_mem = nullptr;

namespace rt {
namespace {

constexpr uint64_t kWindow = 1ull << 32;
constexpr uint32_t kGranule = 0x10000u;

std::mutex g_mutex;
std::map<uint32_t, uint32_t> g_free;  // start -> size
std::map<uint32_t, uint32_t> g_used;  // start -> size

uint32_t RoundUp(uint32_t v, uint32_t a) { return (v + a - 1) & ~(a - 1); }

bool MapRw(uint32_t a, uint32_t size) {
    return mmap(g_mem + a, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1,
                0) != MAP_FAILED;
}
void Unmap(uint32_t a, uint32_t size) {
    mmap(g_mem + a, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0);
}

uint32_t AllocLocked(uint32_t size, uint32_t at) {
    size = RoundUp(size ? size : 1, kGranule);
    if (at) {
        {
            auto u = g_used.upper_bound(at);
            if (u != g_used.begin() && at < std::prev(u)->first + std::prev(u)->second) {
                return at & ~0xfffu;  // committing pages inside an existing reservation: they are there already
            }
        }
        at &= ~(kGranule - 1);
        auto f = g_free.upper_bound(at);
        if (f == g_free.begin()) return 0;
        --f;
        const uint32_t fs = f->first, fsz = f->second;
        if (uint64_t(at) + size > uint64_t(fs) + fsz) return 0;
        if (!MapRw(at, size)) return 0;
        g_free.erase(f);
        if (at > fs) g_free[fs] = at - fs;
        if (at + size < fs + fsz) g_free[at + size] = fs + fsz - (at + size);
        g_used[at] = size;
        return at;
    }
    for (auto f = g_free.begin(); f != g_free.end(); ++f) {
        if (f->second >= size) {
            const uint32_t a = f->first, rest = f->second - size;
            if (!MapRw(a, size)) return 0;
            g_free.erase(f);
            if (rest) g_free[a + size] = rest;
            g_used[a] = size;
            return a;
        }
    }
    return 0;
}

}  // namespace

bool ReserveWindow() {
    void* p = mmap(nullptr, kWindow, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) return false;
    g_mem = static_cast<uint8_t*>(p);
    g_free[kArenaLo] = kArenaHi - kArenaLo;
    return true;
}

uint32_t PageAlloc(uint32_t size, uint32_t at) {
    std::lock_guard<std::mutex> l(g_mutex);
    return AllocLocked(size, at);
}

bool PageFree(uint32_t addr) {
    std::lock_guard<std::mutex> l(g_mutex);
    auto u = g_used.find(addr);
    if (u == g_used.end()) return false;
    uint32_t a = u->first, size = u->second;
    g_used.erase(u);
    Unmap(a, size);
    auto next = g_free.find(a + size);
    if (next != g_free.end()) {
        size += next->second;
        g_free.erase(next);
    }
    auto prev = g_free.lower_bound(a);
    if (prev != g_free.begin() && std::prev(prev)->first + std::prev(prev)->second == a) {
        --prev;
        prev->second += size;
    } else {
        g_free[a] = size;
    }
    return true;
}

uint32_t PageRegionSize(uint32_t addr) {
    std::lock_guard<std::mutex> l(g_mutex);
    auto u = g_used.upper_bound(addr);
    if (u == g_used.begin()) return 0;
    --u;
    return addr < u->first + u->second ? u->second : 0;
}

bool MapFixed(uint32_t addr, uint32_t size) {
    const uint32_t a = addr & ~0xfffu;
    return MapRw(a, RoundUp(addr + size - a, 0x1000u));
}

std::string GuestStr(uint32_t a) {
    if (!a) return {};
    return std::string(Ptr<const char>(a));
}

std::string GuestWStr(uint32_t a) {
    std::string out;
    if (!a) return out;
    for (;; a += 2) {
        uint32_t ch = R16(a);
        if (!ch) break;
        if (ch >= 0xd800 && ch < 0xdc00) {
            const uint32_t lo = R16(a + 2);
            if (lo >= 0xdc00 && lo < 0xe000) {
                ch = 0x10000 + ((ch - 0xd800) << 10) + (lo - 0xdc00);
                a += 2;
            }
        }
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
    return out;
}

uint32_t GuestStrDup(const char* s) {
    const uint32_t n = uint32_t(strlen(s)) + 1;
    const uint32_t p = HeapAllocate(n);
    memcpy(Ptr(p), s, n);
    return p;
}

}  // namespace rt
