// Guest heap behind HeapAlloc, LocalAlloc, GlobalAlloc and the CRT: size classes with free lists carved from 4 MiB
// arena chunks; large blocks get their own pages. Every block has a 16-byte header (size, class) and 16-byte
// alignment.
#include <mutex>
#include <vector>

#include "runtime.h"

namespace rt {
namespace {

constexpr uint32_t kHeader = 16;
constexpr uint32_t kChunk = 4u << 20;
constexpr uint32_t kLarge = 256u << 10;  // blocks above this get their own pages
constexpr uint32_t kLargeTag = 0xffffffffu;

std::mutex g_mutex;
uint32_t g_cursor = 0, g_end = 0;
std::vector<uint32_t> g_free_lists;  // class -> first free block (its header address)

uint32_t ClassOf(uint32_t size) {  // 16-byte steps to 1 KiB, then powers of two (quarter steps)
    if (size <= 1024) return (size + 15) / 16;
    uint32_t cls = 64, step = 1024;
    while (size > step) {
        const uint32_t q = step / 4;
        for (int i = 1; i <= 4; ++i) {
            ++cls;
            if (size <= step + q * i) return cls;
        }
        step *= 2;
    }
    return cls;
}

uint32_t ClassSize(uint32_t cls) {
    if (cls <= 64) return cls * 16;
    uint32_t c = 64, step = 1024;
    for (;;) {
        const uint32_t q = step / 4;
        for (int i = 1; i <= 4; ++i) {
            if (++c == cls) return step + q * i;
        }
        step *= 2;
    }
}

}  // namespace

uint32_t HeapAllocate(uint32_t size, bool zero) {
    if (size > kLarge) {
        const uint32_t p = PageAlloc(size + kHeader);
        if (!p) return 0;
        W32(p, size);
        W32(p + 4, kLargeTag);
        return p + kHeader;  // pages come zeroed
    }
    const uint32_t cls = ClassOf(size ? size : 1), csize = ClassSize(cls);
    uint32_t h;
    {
        std::lock_guard<std::mutex> l(g_mutex);
        if (g_free_lists.size() <= cls) g_free_lists.resize(cls + 1, 0);
        h = g_free_lists[cls];
        if (h) {
            g_free_lists[cls] = R32(h + 8);
        } else {
            if (g_cursor + kHeader + csize > g_end) {
                g_cursor = PageAlloc(kChunk);
                if (!g_cursor) return 0;
                g_end = g_cursor + kChunk;
            }
            h = g_cursor;
            g_cursor += kHeader + csize;
        }
    }
    W32(h, size);
    W32(h + 4, cls);
    if (zero) memset(Ptr(h + kHeader), 0, csize);
    return h + kHeader;
}

uint32_t HeapBlockSize(uint32_t p) { return p ? R32(p - kHeader) : 0; }

void HeapRelease(uint32_t p) {
    if (!p) return;
    const uint32_t h = p - kHeader, cls = R32(h + 4);
    if (cls == kLargeTag) {
        PageFree(h);
        return;
    }
    std::lock_guard<std::mutex> l(g_mutex);
    if (cls >= g_free_lists.size()) Fatal("heap: bad free of %08x", p);
    W32(h + 8, g_free_lists[cls]);
    g_free_lists[cls] = h;
}

uint32_t HeapRealloc(uint32_t p, uint32_t size) {
    if (!p) return HeapAllocate(size);
    const uint32_t h = p - kHeader, cls = R32(h + 4), old = R32(h);
    if (cls != kLargeTag && size <= ClassSize(cls) && size > ClassSize(cls) / 2) {
        W32(h, size);
        return p;
    }
    const uint32_t n = HeapAllocate(size);
    if (!n) return 0;
    memcpy(Ptr(n), Ptr(p), old < size ? old : size);
    HeapRelease(p);
    return n;
}

}  // namespace rt
