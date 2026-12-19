// Guest threads. Each runs on its own host pthread with a large host stack (every guest call is a host call) and a
// guest stack in the arena; fs points at its TEB:
//   +0x00 SEH chain  +0x04 stack base  +0x08 stack limit  +0x18 self  +0x20 pid  +0x24 tid
//   +0x2c static TLS array  +0x30 PEB  +0x34 last error  +0xe10 TlsSlots[64]
#include <pthread.h>

#include <atomic>
#include <mutex>

#include "runtime.h"

namespace rt {
namespace {

constexpr size_t kHostStack = 64u << 20;
constexpr uint32_t kPid = 0x1234;

thread_local Ctx* t_ctx = nullptr;
thread_local uint32_t t_tid = 0;
std::atomic<uint32_t> g_next_tid{0x100};
uint32_t g_peb = 0;
std::mutex g_tls_mutex;
ThreadExitHook g_exit_hook = nullptr;
uint64_t g_tls_used = 0;

uint32_t MakePeb() {
    const uint32_t p = PageAlloc(0x1000);
    W32(p + 0x08, kImageBase);  // ImageBaseAddress
    W32(p + 0x18, 0);           // ProcessHeap (set by the kernel32 heap code)
    return p;
}

uint32_t MakeTeb(uint32_t stack_lo, uint32_t stack_hi, uint32_t tid) {
    if (!g_peb) g_peb = MakePeb();
    const uint32_t teb = PageAlloc(0x2000);
    W32(teb + 0x00, 0xffffffffu);
    W32(teb + 0x04, stack_hi);
    W32(teb + 0x08, stack_lo);
    W32(teb + 0x18, teb);
    W32(teb + 0x20, kPid);
    W32(teb + 0x24, tid);
    W32(teb + 0x30, g_peb);
    // static TLS of the exe (IMAGE_TLS_DIRECTORY32: start, end, index address, callbacks, zero fill)
    const uint32_t dir = MainImage().tls_dir;
    if (dir) {
        const uint32_t start = R32(dir), end = R32(dir + 4), index_at = R32(dir + 8), zero = R32(dir + 16);
        const uint32_t block = HeapAllocate(end - start + zero + 16, true);
        memcpy(Ptr(block), Ptr(start), end - start);
        const uint32_t array = teb + 0x1000;
        W32(array, block);
        W32(teb + 0x2c, array);
        W32(index_at, 0);
    }
    return teb;
}

struct Start {
    uint32_t start, param, stack, stack_size, tid;
};

void* ThreadMain(void* p) {
    Start s = *static_cast<Start*>(p);
    delete static_cast<Start*>(p);
    Ctx* c = new Ctx();
    memset(c, 0, sizeof *c);
    c->fpu_cw = 0x27f;
    c->mxcsr = 0x1f80;
    c->r[4] = s.stack + s.stack_size - 16;
    c->fs_base = MakeTeb(s.stack, s.stack + s.stack_size, s.tid);
    t_ctx = c;
    t_tid = s.tid;
    uint32_t code;
    ProfilerRegisterThread(s.start);
    try {
        code = CallGuest(s.start, {s.param});
    } catch (const GuestThreadExit& e) {
        code = e.code;
    }
    ProfilerUnregisterThread();
    Log("thread %x: exited with %u", s.tid, code);
    if (g_exit_hook) g_exit_hook(s.tid, code);
    return nullptr;
}

}  // namespace

Ctx* CurrentCtx() { return t_ctx; }
void SetThreadExitHook(ThreadExitHook h) { g_exit_hook = h; }
void SetLastError(uint32_t e) { if (t_ctx) W32(t_ctx->fs_base + 0x34, e); }
uint32_t GetLastError() { return t_ctx ? R32(t_ctx->fs_base + 0x34) : 0; }
uint32_t CurrentThreadId() { return t_tid; }
uint32_t TebAddr() { return t_ctx ? t_ctx->fs_base : 0; }

uint32_t TlsAllocSlot() {
    std::lock_guard<std::mutex> l(g_tls_mutex);
    for (uint32_t i = 0; i < 64; ++i) {
        if (!(g_tls_used & (1ull << i))) {
            g_tls_used |= 1ull << i;
            return i;
        }
    }
    return 0xffffffffu;
}

void InitMainThread() {
    const uint32_t size = MainImage().stack_reserve ? MainImage().stack_reserve : (1u << 20);
    const uint32_t stack = PageAlloc(size);
    Ctx* c = new Ctx();
    memset(c, 0, sizeof *c);
    c->fpu_cw = 0x27f;
    c->mxcsr = 0x1f80;
    c->r[4] = stack + size - 16;
    t_tid = g_next_tid++;
    c->fs_base = MakeTeb(stack, stack + size, t_tid);
    t_ctx = c;
}

uint32_t CallGuest(uint32_t target, std::initializer_list<uint32_t> args, CallConv conv) {
    Ctx* c = t_ctx;
    const uint32_t saved_esp = c->r[4];
    for (auto it = args.end(); it != args.begin();) {
        --it;
        c->r[4] -= 4;
        W32(c->r[4], *it);
    }
    c->r[4] -= 4;
    W32(c->r[4], kReturnToHost);
    Dispatch(c, target);
    const uint32_t eax = c->r[0];
    if (conv == kCdecl) c->r[4] += 4 * uint32_t(args.size());
    if (c->r[4] != saved_esp) {
        Log("CallGuest %08x: esp %08x after the call, %08x before", target, c->r[4], saved_esp);
        c->r[4] = saved_esp;
    }
    return eax;
}

uint32_t NewThreadId() { return g_next_tid++; }

bool StartGuestThread(uint32_t start, uint32_t param, uint32_t stack_size, uint32_t tid) {
    if (stack_size < (256u << 10)) stack_size = 1u << 20;
    Start* s = new Start{start, param, PageAlloc(stack_size), stack_size, tid};
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, kHostStack);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_t th;
    const bool ok = pthread_create(&th, &attr, ThreadMain, s) == 0;
    pthread_attr_destroy(&attr);
    if (!ok) delete s;
    return ok;
}

}  // namespace rt
