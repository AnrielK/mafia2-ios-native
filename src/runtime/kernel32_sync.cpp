// kernel32: handles, events, mutexes, semaphores, waits, critical sections, interlocked operations, threads, TLS.
//
// All waitable objects share one host mutex. Each waiting thread has its own condition variable, registered on the
// objects it waits for; a state change wakes just those threads, which then recheck their objects
// (WaitForMultipleObjects with "wait all" stays simple and correct). One process-wide condition variable woke all
// ~30 waiting threads on every SetEvent, which cost the main thread several percent.
#include <unistd.h>

#include <chrono>
#include <condition_variable>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "runtime.h"

namespace rt {
namespace {

std::mutex g_mutex;  // guards the handle table and every waitable object's state
std::vector<std::condition_variable*> g_all_waiters;  // for NotifyWaiters (a change it cannot attribute)

// wakes the threads waiting on o; g_mutex held
void WakeLocked(Object* o) {
    o->last_signaler = CurrentThreadId();
    for (void* w : o->waiters) static_cast<std::condition_variable*>(w)->notify_one();
}
std::map<uint32_t, std::shared_ptr<Object>> g_handles;
uint32_t g_next_handle = 0x1000;

constexpr uint32_t WAIT_OBJECT_0 = 0, WAIT_TIMEOUT = 0x102, WAIT_FAILED = 0xffffffffu, INFINITE = 0xffffffffu;
constexpr uint32_t kPseudoProcess = 0xffffffffu, kPseudoThread = 0xfffffffeu;

struct Event : Object {
    bool manual, state;
    Event(bool m, bool s) : manual(m), state(s) {}
    bool Signaled(uint32_t) override { return state; }
    void Acquire(uint32_t) override {
        if (!manual) state = false;
    }
};

struct Mutex : Object {
    uint32_t owner = 0, count = 0;
    bool Signaled(uint32_t tid) override { return count == 0 || owner == tid; }
    void Acquire(uint32_t tid) override {
        owner = tid;
        ++count;
    }
};

struct Semaphore : Object {
    int32_t count, max;
    Semaphore(int32_t c, int32_t m) : count(c), max(m) {}
    bool Signaled(uint32_t) override { return count > 0; }
    void Acquire(uint32_t) override { --count; }
};

struct ThreadObj : Object {
    uint32_t tid = 0;
    bool done = false;
    uint32_t code = 259;  // STILL_ACTIVE
    bool Signaled(uint32_t) override { return done; }
};

std::map<uint32_t, std::weak_ptr<ThreadObj>> g_threads;  // tid -> object
std::map<std::string, std::weak_ptr<Object>> g_named;

void OnThreadExit(uint32_t tid, uint32_t code) {
    std::lock_guard<std::mutex> l(g_mutex);
    auto it = g_threads.find(tid);
    if (it != g_threads.end()) {
        if (auto t = it->second.lock()) {
            t->done = true;
            t->code = code;
            WakeLocked(t.get());
        }
        g_threads.erase(it);
    }
}

uint32_t AddLocked(std::shared_ptr<Object> o) {
    const uint32_t h = g_next_handle;
    g_next_handle += 4;
    g_handles[h] = std::move(o);
    return h;
}

std::shared_ptr<Object> FindLocked(uint32_t h) {
    auto it = g_handles.find(h);
    return it == g_handles.end() ? nullptr : it->second;
}

// Named objects: OpenX/CreateX with a name share the object.
template <typename T, typename F>
uint32_t CreateNamed(uint32_t name_ptr, F make, bool* existed, bool wide = false) {
    std::lock_guard<std::mutex> l(g_mutex);
    *existed = false;
    if (name_ptr) {
        const std::string name = wide ? GuestWStr(name_ptr) : GuestStr(name_ptr);
        auto it = g_named.find(name);
        if (it != g_named.end()) {
            if (auto o = it->second.lock()) {
                *existed = true;
                return AddLocked(o);
            }
        }
        std::shared_ptr<Object> o(make());
        g_named[name] = o;
        return AddLocked(o);
    }
    return AddLocked(std::shared_ptr<Object>(make()));
}

uint32_t OpenNamed(uint32_t name_ptr, bool wide = false) {
    std::lock_guard<std::mutex> l(g_mutex);
    auto it = g_named.find(wide ? GuestWStr(name_ptr) : GuestStr(name_ptr));
    if (it == g_named.end()) return 0;
    auto o = it->second.lock();
    return o ? AddLocked(o) : 0;
}

}  // namespace

uint32_t NewHandle(Object* o) {
    std::lock_guard<std::mutex> l(g_mutex);
    return AddLocked(std::shared_ptr<Object>(o));
}

Object* HandleObject(uint32_t h) {
    std::lock_guard<std::mutex> l(g_mutex);
    auto it = g_handles.find(h);
    return it == g_handles.end() ? nullptr : it->second.get();
}

bool CloseObjectHandle(uint32_t h) {
    std::shared_ptr<Object> keep;  // destroyed outside the lock
    std::lock_guard<std::mutex> l(g_mutex);
    auto it = g_handles.find(h);
    if (it == g_handles.end()) return false;
    keep = std::move(it->second);
    g_handles.erase(it);
    return true;
}

void NotifyWaiters() {
    std::lock_guard<std::mutex> l(g_mutex);
    for (auto* w : g_all_waiters) w->notify_one();
}

uint32_t WaitObjects(const uint32_t* handles, uint32_t n, bool all, uint32_t timeout_ms) {
    const uint32_t tid = CurrentThreadId();
    std::unique_lock<std::mutex> l(g_mutex);
    std::vector<std::shared_ptr<Object>> objs;
    for (uint32_t i = 0; i < n; ++i) {
        auto o = FindLocked(handles[i]);
        if (!o) {
            if (handles[i] == kPseudoThread || handles[i] == kPseudoProcess) return WAIT_TIMEOUT;
            return WAIT_FAILED;
        }
        objs.push_back(o);
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    auto check = [&]() -> uint32_t {
        if (all) {
            for (auto& o : objs) {
                if (!o->Signaled(tid)) return WAIT_TIMEOUT;
            }
            for (auto& o : objs) o->Acquire(tid);
            return WAIT_OBJECT_0;
        }
        for (uint32_t i = 0; i < n; ++i) {
            if (objs[i]->Signaled(tid)) {
                objs[i]->Acquire(tid);
                return WAIT_OBJECT_0 + i;
            }
        }
        return WAIT_TIMEOUT;
    };
    uint32_t r = check();
    if (r != WAIT_TIMEOUT || timeout_ms == 0) return r;
    static thread_local std::condition_variable cv;
    for (auto& o : objs) o->waiters.push_back(&cv);
    g_all_waiters.push_back(&cv);
    for (;;) {
        if (timeout_ms == INFINITE) {
            cv.wait(l);
        } else if (cv.wait_until(l, deadline) == std::cv_status::timeout) {
            r = check();
            break;
        }
        r = check();
        if (r != WAIT_TIMEOUT) break;
    }
    auto drop = [](std::vector<void*>& v, void* p) {
        for (size_t i = 0; i < v.size(); ++i) {
            if (v[i] == p) { v[i] = v.back(); v.pop_back(); return; }
        }
    };
    for (auto& o : objs) drop(o->waiters, &cv);
    for (size_t i = 0; i < g_all_waiters.size(); ++i) {
        if (g_all_waiters[i] == &cv) { g_all_waiters[i] = g_all_waiters.back(); g_all_waiters.pop_back(); break; }
    }
    return r;
}

// ---- handles and waits ----
RT_IMPORT(kernel32, CloseHandle) { return CloseObjectHandle(Arg(c, 0)) ? 1 : 1; }
RT_IMPORT(kernel32, DuplicateHandle) {
    const uint32_t src = Arg(c, 1), out = Arg(c, 3);
    std::lock_guard<std::mutex> l(g_mutex);
    std::shared_ptr<Object> o = FindLocked(src);
    if (!o && src == kPseudoThread) {
        auto t = std::make_shared<ThreadObj>();
        t->tid = CurrentThreadId();
        g_threads[t->tid] = t;
        o = t;
    }
    if (!o) return 0;
    if (out) W32(out, AddLocked(o));
    return 1;
}
// a wait of the main thread, timed for the profiler: the guest's return address, the one of its caller (from the
// ebp chain, when ebp looks like a frame on the stack) and who signaled the object that ended the wait
uint32_t TimedWait(Ctx* c, const uint32_t* hs, uint32_t n, bool all, uint32_t timeout) {
    if (!ProfilerIsMainThread()) return WaitObjects(hs, n, all, timeout);
    const auto t0 = std::chrono::steady_clock::now();
    const uint32_t r = WaitObjects(hs, n, all, timeout);
    const uint64_t us = uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count());
    if (us < 50) return r;
    const uint32_t esp = c->r[4], ebp = c->r[5];
    const uint32_t ret = R32(esp);
    const uint32_t ret2 = ebp > esp && ebp - esp < 0x10000 ? R32(ebp + 4) : 0;
    uint32_t signaler = 0;
    if (r < WAIT_OBJECT_0 + n) {
        std::lock_guard<std::mutex> l(g_mutex);
        if (auto o = FindLocked(hs[all ? 0 : r - WAIT_OBJECT_0])) signaler = o->last_signaler;
    } else {
        signaler = 0xffffffffu;  // timed out
    }
    ProfilerMainWait(ret, ret2, signaler, us);
    return r;
}
RT_IMPORT(kernel32, WaitForSingleObject) {
    const uint32_t h = Arg(c, 0);
    return TimedWait(c, &h, 1, false, Arg(c, 1));
}
RT_IMPORT(kernel32, WaitForMultipleObjects) {
    const uint32_t n = Arg(c, 0);
    std::vector<uint32_t> hs(n);
    for (uint32_t i = 0; i < n; ++i) hs[i] = R32(Arg(c, 1) + 4 * i);
    return TimedWait(c, hs.data(), n, Arg(c, 2) != 0, Arg(c, 3));
}
RT_IMPORT(user32, MsgWaitForMultipleObjects) {
    const uint32_t n = Arg(c, 0);
    std::vector<uint32_t> hs(n);
    for (uint32_t i = 0; i < n; ++i) hs[i] = R32(Arg(c, 1) + 4 * i);
    const uint32_t r = WaitObjects(hs.data(), n, Arg(c, 2) != 0, Arg(c, 3));
    return r;
}

// ---- events, mutexes, semaphores ----
RT_IMPORT(kernel32, CreateEventA) {
    const bool manual = Arg(c, 1) != 0, init = Arg(c, 2) != 0;
    bool existed;
    const uint32_t h = CreateNamed<Event>(Arg(c, 3), [&] { return new Event(manual, init); }, &existed);
    SetLastError(existed ? 183 : 0);
    return h;
}
RT_IMPORT(kernel32, CreateEventW) {
    const bool manual = Arg(c, 1) != 0, init = Arg(c, 2) != 0;
    bool existed;
    const uint32_t h = CreateNamed<Event>(Arg(c, 3), [&] { return new Event(manual, init); }, &existed, true);
    SetLastError(existed ? 183 : 0);
    return h;
}
RT_IMPORT(kernel32, OpenEventA) { return OpenNamed(Arg(c, 2)); }
RT_IMPORT(kernel32, OpenEventW) { return OpenNamed(Arg(c, 2), true); }
bool SetEventHandle(uint32_t h) {
    std::lock_guard<std::mutex> l(g_mutex);
    auto e = std::dynamic_pointer_cast<Event>(FindLocked(h));
    if (!e) return false;
    e->state = true;
    WakeLocked(e.get());
    return true;
}
RT_IMPORT(kernel32, SetEvent) { return SetEventHandle(Arg(c, 0)) ? 1 : 0; }
RT_IMPORT(kernel32, ResetEvent) {
    std::lock_guard<std::mutex> l(g_mutex);
    auto e = std::dynamic_pointer_cast<Event>(FindLocked(Arg(c, 0)));
    if (!e) return 0;
    e->state = false;
    return 1;
}
RT_IMPORT(kernel32, CreateMutexA) {
    const bool own = Arg(c, 1) != 0;
    const uint32_t tid = CurrentThreadId();
    bool existed;
    const uint32_t h = CreateNamed<Mutex>(Arg(c, 2), [&] {
        Mutex* m = new Mutex();
        if (own) m->Acquire(tid);
        return m;
    }, &existed);
    SetLastError(existed ? 183 : 0);
    return h;
}
RT_IMPORT(kernel32, OpenMutexA) { return OpenNamed(Arg(c, 2)); }
RT_IMPORT(kernel32, ReleaseMutex) {
    std::lock_guard<std::mutex> l(g_mutex);
    auto m = std::dynamic_pointer_cast<Mutex>(FindLocked(Arg(c, 0)));
    if (!m || m->owner != CurrentThreadId() || !m->count) return 0;
    if (--m->count == 0) m->owner = 0;
    WakeLocked(m.get());
    return 1;
}
RT_IMPORT(kernel32, CreateSemaphoreA) {
    const int32_t init = int32_t(Arg(c, 1)), max = int32_t(Arg(c, 2));
    bool existed;
    return CreateNamed<Semaphore>(Arg(c, 3), [&] { return new Semaphore(init, max); }, &existed);
}
RT_IMPORT(kernel32, ReleaseSemaphore) {
    std::lock_guard<std::mutex> l(g_mutex);
    auto s = std::dynamic_pointer_cast<Semaphore>(FindLocked(Arg(c, 0)));
    if (!s) return 0;
    if (Arg(c, 2)) W32(Arg(c, 2), uint32_t(s->count));
    if (s->count + int32_t(Arg(c, 1)) > s->max) return 0;
    s->count += int32_t(Arg(c, 1));
    WakeLocked(s.get());
    return 1;
}
// Waitable timers: the game uses one to pace a thread; a timer here is an auto-reset event set by a host thread.
struct Timer : Event {
    Timer() : Event(false, false) {}
};
RT_IMPORT(kernel32, CreateWaitableTimerA) { return NewHandle(new Timer()); }
RT_IMPORT(kernel32, SetWaitableTimer) {
    const uint32_t h = Arg(c, 0);
    int64_t due;
    memcpy(&due, Ptr(Arg(c, 1)), 8);
    const uint32_t period = Arg(c, 2);
    // due < 0: relative, in 100 ns units
    const int64_t first_ms = due < 0 ? -due / 10000 : 0;
    std::thread([h, first_ms, period] {
        std::this_thread::sleep_for(std::chrono::milliseconds(first_ms));
        for (;;) {
            {
                std::lock_guard<std::mutex> l(g_mutex);
                auto t = std::dynamic_pointer_cast<Timer>(FindLocked(h));
                if (!t) return;
                t->state = true;
                WakeLocked(t.get());
            }
            if (!period) return;
            std::this_thread::sleep_for(std::chrono::milliseconds(period));
        }
    }).detach();
    return 1;
}

// ---- critical sections ----
// The CRITICAL_SECTION's DebugInfo field holds (index | 0xc5000000) of a host recursive mutex.
namespace {
std::mutex g_cs_mutex;
std::deque<std::recursive_mutex> g_cs;
constexpr uint32_t kCsTag = 0xc5000000u;

std::recursive_mutex& CsOf(uint32_t cs) {
    uint32_t v = R32(cs);
    if ((v & 0xff000000u) != kCsTag) {
        std::lock_guard<std::mutex> l(g_cs_mutex);
        v = R32(cs);
        if ((v & 0xff000000u) != kCsTag) {
            g_cs.emplace_back();
            v = kCsTag | uint32_t(g_cs.size() - 1);
            W32(cs, v);
        }
    }
    return g_cs[v & 0x00ffffffu];
}
void CsInit(uint32_t cs) {
    memset(Ptr(cs), 0, 24);
    W32(cs + 4, 0xffffffffu);  // LockCount
    CsOf(cs);
}
}  // namespace

RT_IMPORT(kernel32, InitializeCriticalSection) {
    CsInit(Arg(c, 0));
    return 0;
}
RT_IMPORT(kernel32, InitializeCriticalSectionAndSpinCount) {
    CsInit(Arg(c, 0));
    return 1;
}
RT_IMPORT(kernel32, DeleteCriticalSection) { return 0; }  // the host mutex stays (indices are never reused)
RT_IMPORT(kernel32, EnterCriticalSection) {
    const uint32_t cs = Arg(c, 0);
    CsOf(cs).lock();
    W32(cs + 8, R32(cs + 8) + 1);
    W32(cs + 12, CurrentThreadId());
    return 0;
}
RT_IMPORT(kernel32, TryEnterCriticalSection) {
    const uint32_t cs = Arg(c, 0);
    if (!CsOf(cs).try_lock()) return 0;
    W32(cs + 8, R32(cs + 8) + 1);
    W32(cs + 12, CurrentThreadId());
    return 1;
}
RT_IMPORT(kernel32, LeaveCriticalSection) {
    const uint32_t cs = Arg(c, 0);
    const uint32_t n = R32(cs + 8) - 1;
    W32(cs + 8, n);
    if (!n) W32(cs + 12, 0);
    CsOf(cs).unlock();
    return 0;
}

// ---- interlocked ----
RT_IMPORT(kernel32, InterlockedIncrement) { return __atomic_add_fetch(Ptr<uint32_t>(Arg(c, 0)), 1, __ATOMIC_SEQ_CST); }
RT_IMPORT(kernel32, InterlockedDecrement) { return __atomic_sub_fetch(Ptr<uint32_t>(Arg(c, 0)), 1, __ATOMIC_SEQ_CST); }
RT_IMPORT(kernel32, InterlockedExchange) {
    return __atomic_exchange_n(Ptr<uint32_t>(Arg(c, 0)), Arg(c, 1), __ATOMIC_SEQ_CST);
}
RT_IMPORT(kernel32, InterlockedCompareExchange) {
    uint32_t expected = Arg(c, 2);
    __atomic_compare_exchange_n(Ptr<uint32_t>(Arg(c, 0)), &expected, Arg(c, 1), false, __ATOMIC_SEQ_CST,
                                __ATOMIC_SEQ_CST);
    return expected;
}

// ---- threads ----
RT_IMPORT(kernel32, CreateThread) {
    const uint32_t stack = Arg(c, 1), start = Arg(c, 2), param = Arg(c, 3), tid_out = Arg(c, 5);
    auto t = std::make_shared<ThreadObj>();
    t->tid = NewThreadId();
    uint32_t h;
    {
        std::lock_guard<std::mutex> l(g_mutex);
        g_threads[t->tid] = t;
        h = AddLocked(t);
    }
    if (Arg(c, 4) & 4) Log("CreateThread: CREATE_SUSPENDED ignored (thread %x)", t->tid);
    if (!StartGuestThread(start, param, stack, t->tid)) return 0;
    if (tid_out) W32(tid_out, t->tid);
    Log("CreateThread: %08x(%08x) -> thread %x", start, param, t->tid);
    return h;
}
RT_IMPORT(kernel32, ResumeThread) { return 0; }  // threads start running (CREATE_SUSPENDED is not honoured)
RT_IMPORT(kernel32, TerminateThread) {
    Log("TerminateThread(%08x): ignored", Arg(c, 0));
    return 1;
}
RT_IMPORT(kernel32, ExitThread) { throw GuestThreadExit{Arg(c, 0)}; }
RT_IMPORT(kernel32, GetCurrentThread) { return kPseudoThread; }
RT_IMPORT(kernel32, GetCurrentThreadId) { return CurrentThreadId(); }
RT_IMPORT(kernel32, GetCurrentProcess) { return kPseudoProcess; }
RT_IMPORT(kernel32, GetCurrentProcessId) { return 0x1234; }
RT_IMPORT(kernel32, SetThreadPriority) { return 1; }
RT_IMPORT(kernel32, SetThreadAffinityMask) { return 1; }
RT_IMPORT(kernel32, GetProcessAffinityMask) {
    const uint32_t n = std::thread::hardware_concurrency();
    const uint32_t mask = n >= 32 ? 0xffffffffu : (1u << (n ? n : 1)) - 1;
    if (Arg(c, 1)) W32(Arg(c, 1), mask);
    if (Arg(c, 2)) W32(Arg(c, 2), mask);
    return 1;
}
RT_IMPORT(kernel32, Sleep) {
    const uint32_t ms = Arg(c, 0);
    if (ms) {
        std::this_thread::sleep_for(std::chrono::milliseconds(ms));
    } else {
        std::this_thread::yield();
    }
    return 0;
}
RT_IMPORT(kernel32, SwitchToThread) {
    std::this_thread::yield();
    return 1;
}

// ---- TLS (TlsSlots in the TEB) ----
RT_IMPORT(kernel32, TlsAlloc) { return TlsAllocSlot(); }
RT_IMPORT(kernel32, TlsFree) { return 1; }
RT_IMPORT(kernel32, TlsSetValue) {
    if (Arg(c, 0) >= 64) return 0;
    W32(TebAddr() + 0xe10 + 4 * Arg(c, 0), Arg(c, 1));
    return 1;
}
RT_IMPORT(kernel32, TlsGetValue) {
    SetLastError(0);
    return Arg(c, 0) < 64 ? R32(TebAddr() + 0xe10 + 4 * Arg(c, 0)) : 0;
}

namespace {
struct InstallExitHook {
    InstallExitHook() { SetThreadExitHook(OnThreadExit); }
} g_install_exit_hook;
}  // namespace

}  // namespace rt
