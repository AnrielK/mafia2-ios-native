// Sampling profiler: where the guest threads spend their time, to pick the functions worth rewriting as native code
// (src/native). A host thread stops each registered guest thread every 2 ms, reads its program counter and counts it;
// every 30 s the counts are resolved to function names (the translated f_<address>, the native N_*, the runtime's own)
// and the top of the list goes to the log.
#include <algorithm>
#include <cstring>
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

// call chains of the main thread's samples (return addresses from the frame-pointer chain, read while the thread is
// suspended): the report names who waits when the thread is in a wait
struct Chain {
    uint64_t pc[8];
    bool operator==(const Chain& o) const { return memcmp(pc, o.pc, sizeof pc) == 0; }
};
struct ChainHash {
    size_t operator()(const Chain& c) const {
        uint64_t h = 1469598103934665603ull;
        for (uint64_t v : c.pc) h = (h ^ v) * 1099511628211ull;
        return size_t(h);
    }
};
std::unordered_map<Chain, uint32_t, ChainHash> g_main_chains;

// per thread: the guest thread id and start address, and its samples (to see which engine thread is busy)
struct ThreadInfo {
    uint32_t tid = 0, start = 0;
    uint64_t samples = 0;
    std::unordered_map<uint64_t, uint32_t> hits;
};
std::unordered_map<thread_act_t, ThreadInfo> g_info;
std::unordered_map<uint32_t, uint32_t> g_start_of;  // guest thread id -> start address (kept after the thread exits)
thread_local bool t_is_main = false;

// waits of the main thread, by where the guest called from and who ended them
struct WaitKey {
    uint32_t ret, ret2, signaler;
    bool operator==(const WaitKey& o) const { return ret == o.ret && ret2 == o.ret2 && signaler == o.signaler; }
};
struct WaitKeyHash {
    size_t operator()(const WaitKey& k) const { return size_t((uint64_t(k.ret) * 0x9e3779b1u) ^ (uint64_t(k.ret2) << 21) ^ k.signaler); }
};
struct WaitStat {
    uint64_t us = 0;
    uint32_t n = 0;
};
std::mutex g_wait_mu;
std::unordered_map<WaitKey, WaitStat, WaitKeyHash> g_waits;

Chain WalkChain(uint64_t pc, uint64_t fp) {
    Chain c{};
    c.pc[0] = pc;
    for (int i = 1; i < 8 && fp && !(fp & 7); ++i) {
        uint64_t frame[2] = {0, 0};
        vm_size_t got = 0;
        if (vm_read_overwrite(mach_task_self(), vm_address_t(fp), sizeof frame, vm_address_t(frame), &got) != KERN_SUCCESS ||
            got != sizeof frame)
            break;
        c.pc[i] = frame[1] & 0x0000ffffffffffffull;  // strip a pointer authentication signature
        if (frame[0] <= fp) break;  // the chain goes up the stack
        fp = frame[0];
    }
    return c;
}

// a symbol name; private symbols of the system libraries come back as "<redacted>": named by their library then
std::string NameOf(uint64_t pc) {
    Dl_info info{};
    if (!dladdr(reinterpret_cast<void*>(pc), &info)) return "?";
    if (info.dli_sname && strcmp(info.dli_sname, "<redacted>") != 0) return info.dli_sname;
    if (!info.dli_fname) return "?";
    const char* base = strrchr(info.dli_fname, '/');
    return std::string("[") + (base ? base + 1 : info.dli_fname) + "]";
}

bool IsWait(const std::string& n) {
    return n.find("wait") != std::string::npos || n.find("trap") != std::string::npos || n == "__semwait_signal";
}

void Print(const char* title, std::unordered_map<uint64_t, uint32_t>& hits, uint64_t total, bool busy_only) {
    std::unordered_map<std::string, uint32_t> by_fn;
    for (auto& [pc, n] : hits) by_fn[NameOf(pc)] += n;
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
    std::unordered_map<Chain, uint32_t, ChainHash> chains;
    {
        std::lock_guard<std::mutex> l(g_mu);
        chains.swap(g_main_chains);
    }
    if (main_total) {
        // waits, by the first frames in this program above the system wait call
        Dl_info self{};
        dladdr(reinterpret_cast<void*>(&Report), &self);
        std::unordered_map<std::string, uint32_t> by;
        for (auto& [c, n] : chains) {
            if (!IsWait(NameOf(c.pc[0]))) continue;
            std::string key;
            int shown = 0;
            for (int i = 1; i < 8 && c.pc[i] && shown < 4; ++i) {
                Dl_info info{};
                if (!dladdr(reinterpret_cast<void*>(c.pc[i] - 1), &info) || info.dli_fbase != self.dli_fbase) continue;
                if (shown++) key += " < ";
                key += info.dli_sname ? info.dli_sname : "?";
            }
            by[key.empty() ? NameOf(c.pc[0]) : key] += n;
        }
        std::vector<std::pair<uint32_t, std::string>> v;
        for (auto& [k, n] : by) v.push_back({n, k});
        std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.first > b.first; });
        for (size_t i = 0; i < v.size() && i < 12; ++i)
            Log("profile main wait: %5.2f%% %s", 100.0 * v[i].first / main_total, v[i].second.c_str());
    }
    // main-thread waits by caller, as milliseconds a second of the 30 s window
    {
        std::unordered_map<WaitKey, WaitStat, WaitKeyHash> waits;
        std::unordered_map<uint32_t, uint32_t> start_of;
        {
            std::lock_guard<std::mutex> l(g_wait_mu);
            waits.swap(g_waits);
        }
        {
            std::lock_guard<std::mutex> l(g_mu);
            start_of = g_start_of;
        }
        std::vector<std::pair<WaitKey, WaitStat>> v(waits.begin(), waits.end());
        std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.second.us > b.second.us; });
        for (size_t i = 0; i < v.size() && i < 10; ++i) {
            const WaitKey& k = v[i].first;
            char who[64];
            if (k.signaler == 0xffffffffu) snprintf(who, sizeof who, "timed out");
            else if (!k.signaler) snprintf(who, sizeof who, "signaled by a host thread");
            else snprintf(who, sizeof who, "signaled by thread %x (start %08x)", k.signaler, start_of[k.signaler]);
            Log("main waits: %6.1f ms/s, %6u waits, avg %.2f ms, called from %08x < %08x, %s", v[i].second.us / 30000.0,
                v[i].second.n, v[i].second.us / 1000.0 / v[i].second.n, k.ret, k.ret2, who);
        }
    }
    // the busiest threads, each with its top functions
    {
        std::vector<ThreadInfo> infos;
        {
            std::lock_guard<std::mutex> l(g_mu);
            for (auto& [t, ti] : g_info) {
                infos.push_back(ti);
                ti.hits.clear();
                ti.samples = 0;
            }
        }
        struct Row {
            uint32_t tid, start;
            uint64_t samples, busy;
            std::vector<std::pair<uint32_t, std::string>> top;
        };
        std::vector<Row> rows;
        for (auto& ti : infos) {
            if (!ti.samples) continue;
            std::unordered_map<std::string, uint32_t> by;
            uint64_t busy = 0;
            for (auto& [pc, n] : ti.hits) {
                std::string name = NameOf(pc);
                if (IsWait(name)) continue;
                by[name] += n;
                busy += n;
            }
            Row r{ti.tid, ti.start, ti.samples, busy, {}};
            for (auto& [k, n] : by) r.top.push_back({n, k});
            std::sort(r.top.begin(), r.top.end(), [](auto& a, auto& b) { return a.first > b.first; });
            if (r.top.size() > 6) r.top.resize(6);
            rows.push_back(std::move(r));
        }
        std::sort(rows.begin(), rows.end(), [](auto& a, auto& b) { return a.busy * b.samples > b.busy * a.samples; });
        for (size_t i = 0; i < rows.size() && i < 10; ++i) {
            const Row& r = rows[i];
            std::string out;
            for (auto& [n, name] : r.top) {
                char b[160];
                snprintf(b, sizeof b, "%s%s %.1f%%", out.empty() ? "" : ", ", name.c_str(), 100.0 * n / r.samples);
                out += b;
            }
            Log("thread %x (start %08x): busy %.1f%%: %s", r.tid, r.start, 100.0 * r.busy / r.samples, out.c_str());
        }
    }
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
        std::vector<thread_act_t> who;
        uint64_t main_pc = 0;
        Chain main_chain{};
        for (thread_act_t t : threads) {
            if (thread_suspend(t) != KERN_SUCCESS) continue;
            arm_thread_state64_t st;
            mach_msg_type_number_t n = ARM_THREAD_STATE64_COUNT;
            if (thread_get_state(t, ARM_THREAD_STATE64, reinterpret_cast<thread_state_t>(&st), &n) == KERN_SUCCESS) {
                pcs.push_back(arm_thread_state64_get_pc(st));
                who.push_back(t);
                if (t == g_main) {
                    main_pc = pcs.back();
                    main_chain = WalkChain(main_pc, arm_thread_state64_get_fp(st));
                }
            }
            thread_resume(t);
        }
        {
            std::lock_guard<std::mutex> l(g_mu);
            for (size_t i = 0; i < pcs.size(); ++i) {
                ++g_hits[pcs[i]];
                auto it = g_info.find(who[i]);
                if (it != g_info.end()) {
                    ++it->second.hits[pcs[i]];
                    ++it->second.samples;
                }
            }
            g_samples += pcs.size();
            if (main_pc) {
                ++g_main_hits[main_pc];
                ++g_main_samples;
                if (g_frame_main.size() < 20000) g_frame_main.push_back(main_pc);
                ++g_main_chains[main_chain];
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

void ProfilerRegisterThread(uint32_t start) {
    static std::once_flag once;
    std::call_once(once, [] {
        pthread_t th;
        pthread_create(&th, nullptr, SamplerMain, nullptr);
        pthread_detach(th);
    });
    std::lock_guard<std::mutex> l(g_mu);
    g_threads.push_back(pthread_mach_thread_np(pthread_self()));
    if (g_main == MACH_PORT_NULL) {
        g_main = g_threads.back();
        t_is_main = true;
    }
    ThreadInfo& ti = g_info[g_threads.back()];
    ti.tid = CurrentThreadId();
    ti.start = start;
    g_start_of[ti.tid] = start;
}

bool ProfilerIsMainThread() { return t_is_main; }

void ProfilerMainWait(uint32_t ret, uint32_t ret2, uint32_t signaler, uint64_t us) {
    std::lock_guard<std::mutex> l(g_wait_mu);
    WaitStat& w = g_waits[WaitKey{ret, ret2, signaler}];
    w.us += us;
    ++w.n;
}

void ProfilerUnregisterThread() {
    const thread_act_t self = pthread_mach_thread_np(pthread_self());
    std::lock_guard<std::mutex> l(g_mu);
    g_threads.erase(std::remove(g_threads.begin(), g_threads.end(), self), g_threads.end());
    g_info.erase(self);
}
}  // namespace rt
#else
namespace rt {
void FrameMark(uint32_t) {}
void ProfilerRegisterThread(uint32_t) {}
void ProfilerUnregisterThread() {}
bool ProfilerIsMainThread() { return false; }
void ProfilerMainWait(uint32_t, uint32_t, uint32_t, uint64_t) {}
}  // namespace rt
#endif

extern "C" void rt_FrameMark(uint32_t ms) { rt::FrameMark(ms); }
