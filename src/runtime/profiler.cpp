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
// the game's main thread (the first to register: the one that runs the entry point) is reported on its own, since
// the dozens of idle worker threads drown it in the overall numbers
thread_act_t g_main = MACH_PORT_NULL;
std::unordered_map<uint64_t, uint32_t> g_main_hits;
uint64_t g_main_samples = 0;

// samples of the current frame (rt_FrameMark at each Present): a slow frame lists where the game thread was during it
std::vector<uint64_t> g_frame_main, g_frame_other;

std::string NameOf(uint64_t pc) {
    Dl_info info{};
    return dladdr(reinterpret_cast<void*>(pc), &info) && info.dli_sname ? info.dli_sname : "?";
}

bool IsWait(const std::string& n) {
    return n.find("wait") != std::string::npos || n.find("trap") != std::string::npos || n == "__semwait_signal";
}

void Print(const char* title, std::unordered_map<uint64_t, uint32_t>& hits, uint64_t total, bool busy_only) {
    std::unordered_map<std::string, uint32_t> by_fn;
    for (auto& [pc, n] : hits) {
        Dl_info info{};
        std::string name = dladdr(reinterpret_cast<void*>(pc), &info) && info.dli_sname ? info.dli_sname : "?";
        by_fn[name] += n;
    }
    uint64_t waits = 0;
    std::vector<std::pair<uint32_t, std::string>> top;
    for (auto& [name, n] : by_fn) {
        if (busy_only && IsWait(name)) { waits += n; continue; }
        top.push_back({n, name});
    }
    std::sort(top.begin(), top.end(), [](auto& a, auto& b) { return a.first > b.first; });
    Log("profile %s: %llu samples, %.1f%% waiting", title, (unsigned long long)total, total ? 100.0 * waits / total : 0.0);
    for (size_t i = 0; i < top.size() && i < 40; ++i)
        Log("profile %s: %5.2f%% %s", title, 100.0 * top[i].first / total, top[i].second.c_str());
}

void Report() {
    std::unordered_map<uint64_t, uint32_t> hits, main_hits;
    uint64_t total, main_total;
    {
        std::lock_guard<std::mutex> l(g_mu);
        hits.swap(g_hits);
        main_hits.swap(g_main_hits);
        total = g_samples;
        main_total = g_main_samples;
        g_samples = g_main_samples = 0;
    }
    if (main_total) Print("main", main_hits, main_total, true);
    if (!total) return;
    Print("all", hits, total, true);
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
        uint64_t main_pc = 0;
        for (thread_act_t t : threads) {
            if (thread_suspend(t) != KERN_SUCCESS) continue;
            arm_thread_state64_t st;
            mach_msg_type_number_t n = ARM_THREAD_STATE64_COUNT;
            if (thread_get_state(t, ARM_THREAD_STATE64, reinterpret_cast<thread_state_t>(&st), &n) == KERN_SUCCESS) {
                pcs.push_back(arm_thread_state64_get_pc(st));
                if (t == g_main) main_pc = pcs.back();
            }
            thread_resume(t);
        }
        {
            std::lock_guard<std::mutex> l(g_mu);
            for (uint64_t pc : pcs) ++g_hits[pc];
            g_samples += pcs.size();
            if (main_pc) {
                ++g_main_hits[main_pc];
                ++g_main_samples;
                if (g_frame_main.size() < 20000) g_frame_main.push_back(main_pc);
            }
            for (uint64_t pc : pcs) {
                if (pc != main_pc && g_frame_other.size() < 100000) g_frame_other.push_back(pc);
            }
        }
        if (++ticks >= 15000) {  // 30 s
            ticks = 0;
            Report();
        }
    }
    return nullptr;
}
}  // namespace

void FrameMark(uint32_t ms) {
    std::vector<uint64_t> main, other;
    {
        std::lock_guard<std::mutex> l(g_mu);
        main.swap(g_frame_main);
        other.swap(g_frame_other);
    }
    if (ms < 100 || main.empty()) return;
    static uint32_t reported = 0;
    if (++reported > 200) return;  // a long session does not fill the log
    auto top = [](const std::vector<uint64_t>& pcs, bool busy_only, size_t n) {
        std::unordered_map<std::string, uint32_t> by;
        for (uint64_t pc : pcs) by[NameOf(pc)]++;
        std::vector<std::pair<uint32_t, std::string>> v;
        for (auto& [k, c] : by) {
            if (busy_only && IsWait(k)) continue;
            v.push_back({c, k});
        }
        std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.first > b.first; });
        std::string out;
        for (size_t i = 0; i < v.size() && i < n; ++i) {
            char b[160];
            snprintf(b, sizeof b, "%s%s %u", i ? ", " : "", v[i].second.c_str(), v[i].first * 2);
            out += b;
        }
        return out;
    };
    Log("hitch %u ms, game thread (ms): %s", ms, top(main, false, 12).c_str());
    Log("hitch %u ms, other threads busy (ms): %s", ms, top(other, true, 8).c_str());
}

void ProfilerRegisterThread() {
    static std::once_flag once;
    std::call_once(once, [] {
        pthread_t th;
        pthread_create(&th, nullptr, SamplerMain, nullptr);
        pthread_detach(th);
    });
    std::lock_guard<std::mutex> l(g_mu);
    g_threads.push_back(pthread_mach_thread_np(pthread_self()));
    if (g_main == MACH_PORT_NULL) g_main = g_threads.back();
}

void ProfilerUnregisterThread() {
    const thread_act_t self = pthread_mach_thread_np(pthread_self());
    std::lock_guard<std::mutex> l(g_mu);
    g_threads.erase(std::remove(g_threads.begin(), g_threads.end(), self), g_threads.end());
}
}  // namespace rt
#else
namespace rt {
void FrameMark(uint32_t) {}
void ProfilerRegisterThread() {}
void ProfilerUnregisterThread() {}
}  // namespace rt
#endif

extern "C" void rt_FrameMark(uint32_t ms) { rt::FrameMark(ms); }
