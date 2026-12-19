// Starting the game: the guest address space, mafia2.exe, the imports, the main thread, the entry point.
#include <execinfo.h>
#include <signal.h>
#include <unistd.h>

#include <cstdlib>

#include "runtime.h"

namespace rt {
namespace {
// A crash writes where it happened: the faulting address (as a guest address when it is in the window), the guest
// thread and the host stack with the translated functions' names (f_<guest address>).
void OnFault(int sig, siginfo_t* si, void*) {
    const uintptr_t a = reinterpret_cast<uintptr_t>(si->si_addr), base = reinterpret_cast<uintptr_t>(g_mem);
    Ctx* c = CurrentCtx();
    if (base && a >= base && a - base < (1ull << 32)) {
        Log("signal %d: guest address %08x, thread %x, esp %08x", sig, uint32_t(a - base), CurrentThreadId(),
            c ? c->r[4] : 0);
    } else {
        Log("signal %d: host address %p, thread %x", sig, si->si_addr, CurrentThreadId());
    }
    if (c) {
        Log("  eax %08x ecx %08x edx %08x ebx %08x esp %08x ebp %08x esi %08x edi %08x", c->r[0], c->r[1], c->r[2],
            c->r[3], c->r[4], c->r[5], c->r[6], c->r[7]);
        DumpRecentCalls();
        for (uint32_t i = 0; i < 96 && c->r[4] && c->r[4] < 0xfffffe00u; i += 4) {
            const uint32_t a = c->r[4] + 4 * i;
            Log("  [esp+%02x] %08x %08x %08x %08x", 4 * i, R32(a), R32(a + 4), R32(a + 8), R32(a + 12));
        }
    }
    void* frames[48];
    const int n = backtrace(frames, 48);
    char** names = backtrace_symbols(frames, n);
    for (int i = 0; i < n && names; ++i) Log("  %s", names[i]);
    signal(sig, SIG_DFL);
    raise(sig);
}
void InstallFaultHandler() {
    static char alt[256 * 1024];
    stack_t ss{};
    ss.ss_sp = alt;
    ss.ss_size = sizeof alt;
    sigaltstack(&ss, nullptr);  // per thread: the guest threads overflow their host stacks at most rarely
    struct sigaction sa{};
    sa.sa_sigaction = OnFault;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    for (int sig : {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGTRAP, SIGABRT}) sigaction(sig, &sa, nullptr);
}
}  // namespace

void RunGame(const std::string& game_dir, const std::string& user_dir) {
    InstallFaultHandler();
    if (!g_mem && !ReserveWindow()) Fatal("cannot reserve the 4 GiB guest address window");
    SetGameDir(game_dir, user_dir);
    Image img;
    if (!LoadExe(HostPath(ExePathWin()), &img)) Fatal("cannot load mafia2.exe from %s/pc", game_dir.c_str());
    // The game's Steam switch (a byte the exe initialises to 1): with it on, start-up asks SteamUser() etc. for
    // objects only the Steam client (or a store's stand-in common.dll) has. Off, the game skips Steam altogether.
    constexpr uint32_t kSteamEnabled = 0x01a95fecu;
    if (R8(kSteamEnabled) == 1) {
        W8(kSteamEnabled, 0);
        Log("steam: off");
    }
    BindImports();
    InitMainThread();
    if (getenv("RT_PHYSX_TEST")) {
        void PhysXSelfTest();
        PhysXSelfTest();
        return;
    }
    Log("calling the entry point %08x", img.entry);
    ProfilerRegisterThread(img.entry);
    const uint32_t r = CallGuest(img.entry, {});
    Log("entry point returned %u", r);
}

}  // namespace rt
