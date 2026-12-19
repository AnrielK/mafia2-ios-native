// Runtime of the recompiled game: the guest address space, the loaded images, guest threads and the Win32 imports.
//
// Guest memory layout (one flat 4 GiB window, g_mem):
//   0x00010000 ..             TEBs, PEB, process parameters
//   0x00400000 .. 0x0215d000  mafia2.exe at its preferred base (no relocations)
//   0x02200000 .. 0x70000000  arena: VirtualAlloc, heaps, thread stacks
//   0x70000000 .. 0x7e000000  the translated DLLs (PhysX), each at the address it was translated for
//   0x7f000000 ..             import thunks: one address per IAT slot, never executed (Dispatch catches them)
#pragma once
#include <vector>
#include <cstdarg>
#include <cstdint>
#include <cstring>
#include <string>

#include "recomp.h"

namespace rt {

constexpr uint32_t kImageBase = 0x00400000u;
constexpr uint32_t kArenaLo = 0x02200000u;
constexpr uint32_t kArenaHi = 0x70000000u;
constexpr uint32_t kPhysXCoreBase = 0x70000000u;  // the translated DLLs' load addresses
constexpr uint32_t kNxCookingBase = 0x70400000u;
// APEX: APEX_release.dll, then its modules (loaded by name through LoadLibrary)
struct DllSlot {
    const char* module;  // lower-case name without .dll, as in the import lists
    const char* file;
    uint32_t base;
};
constexpr DllSlot kApexDlls[] = {
    {"apex_release", "APEX_release.dll", 0x70500000u},       {"apex_clothing", "APEX_Clothing.dll", 0x70600000u},
    {"apex_destructible", "APEX_Destructible.dll", 0x70700000u}, {"apex_emitter", "APEX_Emitter.dll", 0x70800000u},
    {"apex_iofx", "APEX_IOFX.dll", 0x70900000u},              {"apex_particles", "APEX_Particles.dll", 0x70a00000u},
};
// LoadLibrary of one of the translated DLLs (by file name, any case, any folder): its base, or 0
uint32_t LoadTranslatedDll(const std::string& name);
void GetScreenSize(uint32_t* w, uint32_t* h);
bool SetEventHandle(uint32_t h);
// Sound: the platform opens its audio device and pulls the samples (from its own audio thread)
enum AudioFormat { kAudioS16, kAudioU8, kAudioF32 };
using AudioPullFn = void (*)(uint8_t* out, int bytes);
// slot 0: the game's sound (waveOut / DirectSound), slot 1: the sound of a movie (Bink); each its own device
using AudioOpenFn = bool (*)(int slot, int rate, int channels, AudioFormat format, AudioPullFn pull);
using AudioCloseFn = void (*)(int slot);
void SetAudioOutput(AudioOpenFn open, AudioCloseFn close);
AudioOpenFn AudioOutputOpen();  // null: no audio device (the desktop host)
AudioCloseFn AudioOutputClose();
// the game's cursor as the touch layer put it (window pixels of the game)
void CursorPos(int* x, int* y);
constexpr uint32_t kThunkBase = 0x7f000000u;
constexpr uint32_t kThunkSize = 0x00010000u;
constexpr uint32_t kReturnToHost = 0x7f00fff0u;  // a guest call made by the host returns here

// Runs the game on the calling thread (give it a large stack): game_dir holds pc/mafia2.exe and the data,
// user_dir the saves, settings and logs.
void RunGame(const std::string& game_dir, const std::string& user_dir);

// ---- log ----
void Log(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
// Sampling profiler of the guest threads (profiler.cpp): each guest thread registers itself while it runs.
// start: the guest address the thread started at (the entry point for the main thread), to name it in the report
void ProfilerRegisterThread(uint32_t start);
void ProfilerUnregisterThread();
// a wait of the main thread in WaitForSingleObject / WaitForMultipleObjects: where the guest called it from (return
// addresses), how long it took and which guest thread last signaled the object that ended it (0: a host thread)
bool ProfilerIsMainThread();
void ProfilerMainWait(uint32_t ret, uint32_t ret2, uint32_t signaler, uint64_t us);
[[noreturn]] void Fatal(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void SetLogFile(const std::string& path);

// ---- memory ----
bool ReserveWindow();
// VirtualAlloc-like: page-granular, 64 KiB aligned regions of the arena; at = 0 picks a free place.
uint32_t PageAlloc(uint32_t size, uint32_t at = 0);
bool PageFree(uint32_t addr);
uint32_t PageRegionSize(uint32_t addr);  // size of the region containing addr, 0 if none
bool MapFixed(uint32_t addr, uint32_t size);  // outside the arena (image, thunks)

template <typename T = uint8_t>
inline T* Ptr(uint32_t a) { return reinterpret_cast<T*>(g_mem + a); }
inline uint32_t Guest(const void* p) { return uint32_t(static_cast<const uint8_t*>(p) - g_mem); }
uint32_t GuestStrDup(const char* s);  // copies into the guest heap
std::string GuestStr(uint32_t a);
std::string GuestWStr(uint32_t a);  // UTF-16 -> UTF-8

// ---- guest heap (HeapAlloc / malloc of the imports) ----
uint32_t HeapAllocate(uint32_t size, bool zero = false);
uint32_t HeapRealloc(uint32_t p, uint32_t size);
void HeapRelease(uint32_t p);
uint32_t HeapBlockSize(uint32_t p);

// ---- images ----
struct Image {
    std::string name;
    uint32_t base = 0, size = 0, entry = 0;
    uint32_t tls_dir = 0;
    uint32_t stack_reserve = 0;
};
// Loads mafia2.exe from the game folder at its base and points its IAT at the import thunks.
bool LoadExe(const std::string& path, Image* out);
const Image& MainImage();
// Loads a DLL translated for the address base (tools/recomp with --base), runs its DllMain; returns base, or 0.
uint32_t LoadDll(const std::string& host_path, const std::string& name, uint32_t base);
uint32_t DllExport(const std::string& dll, const std::string& name);
uint32_t DllByBase(uint32_t base, std::string* name);

// ---- imports ----
enum CallConv { kStdcall, kCdecl };
using ImportFn = uint32_t (*)(Ctx* c);
struct ImportReg {
    ImportReg(const char* dll, const char* name, ImportFn fn);
};
#define RT_IMPORT(dll, name)                                              \
    static uint32_t Imp_##dll##_##name(Ctx* c);                           \
    static ::rt::ImportReg reg_##dll##_##name(#dll, #name, Imp_##dll##_##name); \
    static uint32_t Imp_##dll##_##name(Ctx* c)
// The n-th stack argument (0-based) of the import being called.
inline uint32_t Arg(Ctx* c, int n) { return R32(c->r[4] + 4 + 4 * n); }
// edx:eax results
inline uint32_t Ret64(Ctx* c, uint64_t v) { c->r[2] = uint32_t(v >> 32); return uint32_t(v); }
void BindImports();
void DumpRecentCalls();  // this thread's last indirect calls, into the log
uint32_t ProcAddress(const std::string& dll, const std::string& name);  // 0 if unknown  // resolves the thunks to the registered handlers
bool CallImport(Ctx* c, uint32_t target);  // false if target is not a thunk
// Registers a host function at a new thunk address (callbacks, COM vtables): returns the guest address.
uint32_t HostThunk(const char* name, ImportFn fn, CallConv conv, uint32_t arg_bytes);

// ---- threads ----
struct Thread;
Ctx* CurrentCtx();
uint32_t CurrentThreadId();
// Calls guest code at target with stdcall/cdecl arguments from the host; returns eax.
uint32_t CallGuest(uint32_t target, std::initializer_list<uint32_t> args, CallConv conv = kStdcall);
uint32_t NewThreadId();
// Starts a host thread running guest code under the thread id tid (from NewThreadId); false on failure.
bool StartGuestThread(uint32_t start, uint32_t param, uint32_t stack_size, uint32_t tid);
void InitMainThread();
using ThreadExitHook = void (*)(uint32_t tid, uint32_t code);
void SetThreadExitHook(ThreadExitHook h);
// Thrown by ExitThread; caught where the thread started.
struct GuestThreadExit {
    uint32_t code;
};
void SetLastError(uint32_t e);
uint32_t GetLastError();
uint32_t TlsAllocSlot();
uint32_t TebAddr();

// ---- files ----
void SetGameDir(const std::string& game_root, const std::string& user_dir);
// Windows path (absolute, or relative to the current directory) -> host path, matched case-insensitively.
std::string HostPath(const std::string& win_path);
std::string CurrentDirWin();
void SetCurrentDirWin(const std::string& p);
std::string ExePathWin();

// ---- handles ----
struct Object {
    // condition variables of the threads waiting on this object (kernel32_sync.cpp, under its lock): a state change
    // wakes only those threads, not every waiting thread of the process
    std::vector<void*> waiters;
    uint32_t last_signaler = 0;  // the guest thread that last changed the state (set, released), for the profiler
    virtual ~Object() = default;
    virtual bool Signaled(uint32_t tid) { (void)tid; return false; }
    virtual void Acquire(uint32_t tid) { (void)tid; }  // after a successful wait
};
uint32_t NewHandle(Object* o);
template <typename T>
T* HandleAs(uint32_t h);
Object* HandleObject(uint32_t h);
bool CloseObjectHandle(uint32_t h);
void NotifyWaiters();  // after an object's state changed
// WaitForMultipleObjects semantics; returns WAIT_OBJECT_0 + i, WAIT_TIMEOUT or WAIT_FAILED
uint32_t WaitObjects(const uint32_t* handles, uint32_t n, bool all, uint32_t timeout_ms);

template <typename T>
T* HandleAs(uint32_t h) { return dynamic_cast<T*>(HandleObject(h)); }

}  // namespace rt
