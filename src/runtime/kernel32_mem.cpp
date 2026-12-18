// kernel32: heaps, virtual memory, global memory, memory status, file mappings (anonymous only).
#include <unistd.h>

#include "runtime.h"

namespace rt {
namespace {
constexpr uint32_t kProcessHeap = 0x00150000u;  // a handle value only: every heap is the one guest heap
constexpr uint32_t HEAP_ZERO_MEMORY = 8;
}  // namespace

RT_IMPORT(kernel32, GetProcessHeap) { return kProcessHeap; }
RT_IMPORT(kernel32, HeapCreate) { return kProcessHeap + 0x10000; }
RT_IMPORT(kernel32, HeapDestroy) { return 1; }
RT_IMPORT(kernel32, HeapAlloc) { return HeapAllocate(Arg(c, 2), (Arg(c, 1) & HEAP_ZERO_MEMORY) != 0); }
RT_IMPORT(kernel32, HeapFree) {
    HeapRelease(Arg(c, 2));
    return 1;
}
RT_IMPORT(kernel32, HeapReAlloc) {
    const uint32_t p = Arg(c, 2), size = Arg(c, 3);
    const uint32_t old = HeapBlockSize(p);
    const uint32_t n = HeapRealloc(p, size);
    if (n && (Arg(c, 1) & HEAP_ZERO_MEMORY) && size > old) memset(Ptr(n + old), 0, size - old);
    return n;
}
RT_IMPORT(kernel32, HeapSize) { return HeapBlockSize(Arg(c, 2)); }

RT_IMPORT(kernel32, GlobalAlloc) { return HeapAllocate(Arg(c, 1), (Arg(c, 0) & 0x40) != 0); }
RT_IMPORT(kernel32, LocalAlloc) { return HeapAllocate(Arg(c, 1), (Arg(c, 0) & 0x40) != 0); }
RT_IMPORT(kernel32, LocalFree) {
    if (Arg(c, 0)) HeapRelease(Arg(c, 0));
    return 0;
}
RT_IMPORT(kernel32, GlobalLock) { return Arg(c, 0); }
RT_IMPORT(kernel32, GlobalUnlock) { return 1; }

// VirtualAlloc: MEM_RESERVE and MEM_COMMIT both map (pages are committed on first touch anyway).
RT_IMPORT(kernel32, VirtualAlloc) {
    const uint32_t a = PageAlloc(Arg(c, 1), Arg(c, 0));
    if (!a) {
        Log("VirtualAlloc(%08x, %x) failed", Arg(c, 0), Arg(c, 1));
        SetLastError(8);
    }
    return a;
}
RT_IMPORT(kernel32, VirtualFree) {
    const uint32_t type = Arg(c, 2);
    if (type & 0x8000) return PageFree(Arg(c, 0)) ? 1 : 0;  // MEM_RELEASE
    return 1;                                                // MEM_DECOMMIT: keep the pages
}
RT_IMPORT(kernel32, VirtualProtect) {
    if (Arg(c, 3)) W32(Arg(c, 3), 0x04);  // PAGE_READWRITE
    return 1;
}
RT_IMPORT(kernel32, VirtualQuery) {
    // MEMORY_BASIC_INFORMATION: BaseAddress, AllocationBase, AllocationProtect, RegionSize, State, Protect, Type
    const uint32_t a = Arg(c, 0), out = Arg(c, 1);
    memset(Ptr(out), 0, 28);
    const uint32_t size = PageRegionSize(a);
    W32(out, a & ~0xfffu);
    W32(out + 4, a & ~0xffffu);
    W32(out + 8, 4);
    W32(out + 12, size ? size : 0x1000);
    W32(out + 16, size || (a >= kImageBase && a < kArenaLo) ? 0x1000 : 0x10000);  // MEM_COMMIT / MEM_FREE
    W32(out + 20, 4);
    W32(out + 24, 0x20000);
    return 28;
}
RT_IMPORT(kernel32, GlobalMemoryStatusEx) {
    const uint32_t m = Arg(c, 0);
    const uint64_t total = 2048ull << 20, avail = 1536ull << 20;
    W32(m + 4, 40);  // dwMemoryLoad
    auto w64 = [&](uint32_t off, uint64_t v) { memcpy(Ptr(m + off), &v, 8); };
    w64(8, total);
    w64(16, avail);
    w64(24, 4096ull << 20);
    w64(32, 3072ull << 20);
    w64(40, 2048ull << 20);
    w64(48, 1536ull << 20);
    w64(56, 0);
    return 1;
}
RT_IMPORT(kernel32, GetSystemInfo) {
    const uint32_t s = Arg(c, 0);
    memset(Ptr(s), 0, 36);
    W32(s + 4, 0x1000);           // page size
    W32(s + 8, 0x10000);          // min address
    W32(s + 12, 0x7ffeffffu);     // max address
    W32(s + 16, 0xf);             // active processor mask
    W32(s + 20, 4);               // processors
    W32(s + 24, 586);             // PROCESSOR_INTEL_PENTIUM
    W32(s + 28, 0x10000);         // allocation granularity
    W16(s + 32, 6);
    return 0;
}

// File mappings: only page-file backed (shared memory between processes, which the game uses for a single-
// instance check), so a mapping is a block of guest memory.
namespace {
struct Mapping : Object {
    uint32_t addr = 0, size = 0;
};
}  // namespace
RT_IMPORT(kernel32, CreateFileMappingA) {
    Mapping* m = new Mapping();
    m->size = Arg(c, 4) ? Arg(c, 4) : 0x10000;
    m->addr = PageAlloc(m->size);
    SetLastError(0);
    return NewHandle(m);
}
RT_IMPORT(kernel32, OpenFileMappingA) { return 0; }
RT_IMPORT(kernel32, MapViewOfFile) {
    Mapping* m = HandleAs<Mapping>(Arg(c, 0));
    return m ? m->addr + Arg(c, 3) : 0;
}
RT_IMPORT(kernel32, UnmapViewOfFile) { return 1; }

}  // namespace rt
