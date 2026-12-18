// Sampling profiler: where the guest threads spend their time, to pick the functions worth rewriting as native code
// (src/native). A host thread stops each registered guest thread every 2 ms, reads its program counter and counts it;
// every 30 s the counts are resolved to function names (the translated f_<address>, the native N_*, the runtime's own)
// and the top of the list goes to the log.
#include <algorithm>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "runtime.h"

#if defined(__APPLE__) && defined(__aarch64__)
#include <dlfcn.h>
#include <mach/mach.h>
#include <pthread.h>
#include <unistd.h>

namespace rt {
namespace {
std::mutex g_mu;
std::vector<thread_act_t> g_threads;
std::unordered_map<uint64_t, uint32_t> g_hits;
uint64_t g_samples = 0;

void Report() {
    std::unordered_map<uint64_t, uint32_t> hits;
    uint64_t total;
    {
        std::lock_guard<std::mutex> l(g_mu);
        hits.swap(g_hits);
        total = g_samples;
        g_samples = 0;
    }
    if (!total) return;
    std::unordered_map<std::string, uint32_t> by_fn;
    for (auto& [pc, n] : hits) {
        Dl_info info{};
        std::string name = dladdr(reinterpret_cast<void*>(pc), &info) && info.dli_sname ? info.dli_sname : "?";
        by_fn[name] += n;
    }
    std::vector<std::pair<uint32_t, std::string>> top;
    for (auto& [name, n] : by_fn) top.push_back({n, name});
    std::sort(top.begin(), top.end(), [](auto& a, auto& b) { return a.first > b.first; });
    Log("profile: %llu samples over 30 s (all guest threads; idle waits show as the wait functions)", (unsigned long long)total);
    for (size_t i = 0; i < top.size() && i < 50; ++i)
        Log("profile: %5.2f%% %s", 100.0 * top[i].first / total, top[i].second.c_str());
}

void* SamplerMain(void*) {
    pthread_setname_np("profiler");
    uint32_t ticks = 0;
    for (;;) {
        usleep(2000);
        std::vector<thread_act_t> threads;
        {
            std::lock_guard<std::mutex> l(g_mu);
            threads = g_threads;
        }
        std::vector<uint64_t> pcs;
        for (thread_act_t t : threads) {
            if (thread_suspend(t) != KERN_SUCCESS) continue;
            arm_thread_state64_t st;
            mach_msg_type_number_t n = ARM_THREAD_STATE64_COUNT;
            if (thread_get_state(t, ARM_THREAD_STATE64, reinterpret_cast<thread_state_t>(&st), &n) == KERN_SUCCESS)
                pcs.push_back(arm_thread_state64_get_pc(st));
            thread_resume(t);
        }
        {
            std::lock_guard<std::mutex> l(g_mu);
            for (uint64_t pc : pcs) ++g_hits[pc];
            g_samples += pcs.size();
        }
        if (++ticks >= 15000) {  // 30 s
            ticks = 0;
            Report();
        }
    }
    return nullptr;
}
}  // namespace

void ProfilerRegisterThread() {
    static std::once_flag once;
    std::call_once(once, [] {
        pthread_t th;
        pthread_create(&th, nullptr, SamplerMain, nullptr);
        pthread_detach(th);
    });
    std::lock_guard<std::mutex> l(g_mu);
    g_threads.push_back(pthread_mach_thread_np(pthread_self()));
}

void ProfilerUnregisterThread() {
    const thread_act_t self = pthread_mach_thread_np(pthread_self());
    std::lock_guard<std::mutex> l(g_mu);
    g_threads.erase(std::remove(g_threads.begin(), g_threads.end(), self), g_threads.end());
}
}  // namespace rt
#else
namespace rt {
void ProfilerRegisterThread() {}
void ProfilerUnregisterThread() {}
}  // namespace rt
#endif
