// PhysXLoader.dll: what NVIDIA's loader does, for the translated PhysXCore and NxCooking (PhysX 2.8.3).
// Each Nx* export forwards to the core's Np* export (cdecl, same arguments). APEX is not there: NxCreateApexSDK
// fails and the game runs without it. CUDA and Winsock imports of the core report "no device" / "no network".
#include <dirent.h>
#include <strings.h>
#include <sys/stat.h>

#include "runtime.h"

namespace rt {
namespace {

std::string g_dll_dir;  // where PhysXCore_283.dll and NxCooking_283.dll are (app bundle or game/physx)

bool Exists(const std::string& p) {
    struct stat st;
    return stat(p.c_str(), &st) == 0;
}

std::string Find(const char* name) {
    for (const std::string& dir : {g_dll_dir, HostPath("C:\\Mafia II\\physx"), HostPath("C:\\Mafia II\\pc")}) {
        if (dir.empty()) continue;
        if (Exists(dir + "/" + name)) return dir + "/" + name;
        if (DIR* d = opendir(dir.c_str())) {  // any case
            std::string found;
            while (dirent* e = readdir(d)) {
                if (strcasecmp(e->d_name, name) == 0) found = dir + "/" + e->d_name;
            }
            closedir(d);
            if (!found.empty()) return found;
        }
    }
    return {};
}

bool LoadCore() {
    static int state = 0;  // 0 not tried, 1 loaded, 2 failed
    if (state) return state == 1;
    const std::string core = Find("PhysXCore_283.dll"), cook = Find("NxCooking_283.dll");
    state = 2;
    if (core.empty() || cook.empty()) {
        Log("PhysX: PhysXCore_283.dll / NxCooking_283.dll not found");
        return false;
    }
    if (!LoadDll(core, "physxcore", kPhysXCoreBase) || !LoadDll(cook, "nxcooking", kNxCookingBase)) return false;
    state = 1;
    return true;
}

uint32_t Forward(Ctx* c, const char* dll, const char* name, int nargs) {
    if (!LoadCore()) return 0;
    const uint32_t fn = DllExport(dll, name);
    if (!fn) {
        Log("PhysX: %s!%s not found", dll, name);
        return 0;
    }
    uint32_t a[5] = {};
    for (int i = 0; i < nargs && i < 5; ++i) a[i] = Arg(c, i);
    Log("PhysX: %s!%s(%08x, %08x, %08x, %08x, %08x)", dll, name, a[0], a[1], a[2], a[3], a[4]);
    switch (nargs) {
        case 0: return CallGuest(fn, {}, kCdecl);
        case 1: return CallGuest(fn, {a[0]}, kCdecl);
        default: return CallGuest(fn, {a[0], a[1], a[2], a[3], a[4]}, kCdecl);
    }
}

// NxUserOutputStream for an SDK created without one: errors, asserts and prints go to the log.
// Its methods are virtual (thiscall: this in ecx, arguments on the stack, the callee pops them).
uint32_t OS_reportError(Ctx* c) {
    static int n = 0;
    if (++n <= 200) {
        Log("PhysX error %u: %s (%s:%d)", Arg(c, 0), GuestStr(Arg(c, 1)).c_str(),
            Arg(c, 2) ? GuestStr(Arg(c, 2)).c_str() : "?", int(Arg(c, 3)));
    }
    return 0;
}
uint32_t OS_reportAssert(Ctx* c) {
    Log("PhysX assert: %s (%s:%d)", GuestStr(Arg(c, 0)).c_str(), Arg(c, 1) ? GuestStr(Arg(c, 1)).c_str() : "?",
        int(Arg(c, 2)));
    return 0;  // NX_AR_CONTINUE
}
uint32_t OS_print(Ctx* c) {
    Log("PhysX: %s", GuestStr(Arg(c, 0)).c_str());
    return 0;
}
uint32_t OutputStream() {
    static uint32_t obj = 0;
    if (!obj) {
        const uint32_t vt = HeapAllocate(16);
        W32(vt, HostThunk("NxUserOutputStream::reportError", OS_reportError, kStdcall, 16));
        W32(vt + 4, HostThunk("NxUserOutputStream::reportAssertViolation", OS_reportAssert, kStdcall, 12));
        W32(vt + 8, HostThunk("NxUserOutputStream::print", OS_print, kStdcall, 4));
        W32(vt + 12, HostThunk("NxUserOutputStream::~", [](Ctx*) -> uint32_t { return 0; }, kStdcall, 4));
        obj = HeapAllocate(8, true);
        W32(obj, vt);
    }
    return obj;
}

}  // namespace

void SetPhysXDir(const std::string& dir) { g_dll_dir = dir; }

// RT_PHYSX_TEST=1 on the desktop host: the PhysX start-up without the game
void PhysXSelfTest() {
    if (!LoadCore()) return;
    const uint32_t ok = CallGuest(DllExport("nxcooking", "NxInitCooking"), {0, OutputStream()}, kCdecl);
    Log("selftest: NxInitCooking -> %u", ok & 0xff);
}

// NxCreatePhysicsSDK(version, allocator, outputStream, desc, errorCode*)
RT_IMPORT(physxloader, NxCreatePhysicsSDK) {
    static uint32_t scratch = 0;
    if (!scratch) scratch = HeapAllocate(16, true);
    // the core writes *errorCode unconditionally and wants an output stream
    if (!Arg(c, 4)) W32(c->r[4] + 4 + 16, scratch);
    if (!Arg(c, 2)) W32(c->r[4] + 4 + 8, OutputStream());
    const uint32_t sdk = Forward(c, "physxcore", "NpCreatePhysicsSDK", 5);
    Log("PhysX: NxCreatePhysicsSDK(%x) -> %08x (error %u)", Arg(c, 0), sdk, R32(Arg(c, 4)));
    return sdk;
}
RT_IMPORT(physxloader, NxGetPhysicsSDK) { return Forward(c, "physxcore", "NpGetPhysicsSDK", 0); }
RT_IMPORT(physxloader, NxGetFoundationSDK) { return Forward(c, "physxcore", "NpGetFoundationSDK", 0); }
RT_IMPORT(physxloader, NxGetUtilLib) { return Forward(c, "physxcore", "NpGetUtilLib", 0); }
RT_IMPORT(physxloader, NxGetCookingLib) {
    const uint32_t r = Forward(c, "nxcooking", "NxGetCookingInterface", 1);
    Log("PhysX: cooking interface %08x, vtable %08x", r, r ? R32(r) : 0);
    return r;
}

uint32_t LoadTranslatedDll(const std::string& name) {
    std::string base = name.substr(name.find_last_of("/\\") + 1);
    for (auto& ch : base) ch = char(tolower(ch));
    if (base.size() > 4 && base.compare(base.size() - 4, 4, ".dll") == 0) base.resize(base.size() - 4);
    for (const DllSlot& d : kApexDlls) {
        if (base == d.module) {
            if (std::string("apex_release") != d.module && !LoadTranslatedDll("apex_release")) return 0;
            if (!LoadCore()) return 0;
            const std::string path = Find(d.file);
            if (path.empty()) {
                Log("APEX: %s not found", d.file);
                return 0;
            }
            return LoadDll(path, d.module, d.base);
        }
    }
    return 0;
}

// NxCreateApexSDK(desc, errorCode*, version): cdecl
RT_IMPORT(apex_release, NxCreateApexSDK) {
    if (!LoadTranslatedDll("apex_release")) {
        Log("APEX: NxCreateApexSDK -> not available");
        if (Arg(c, 1)) W32(Arg(c, 1), 1);
        return 0;
    }
    const uint32_t r = CallGuest(DllExport("apex_release", "NxCreateApexSDK"), {Arg(c, 0), Arg(c, 1), Arg(c, 2)}, kCdecl);
    Log("APEX: NxCreateApexSDK -> %08x (error %u)", r, Arg(c, 1) ? R32(Arg(c, 1)) : 0);
    return r;
}
RT_IMPORT(apex_release, NxGetApexSDK) {
    if (!LoadTranslatedDll("apex_release")) return 0;
    return CallGuest(DllExport("apex_release", "NxGetApexSDK"), {}, kCdecl);
}

// ---- CUDA runtime: no device ----
namespace {
constexpr uint32_t cudaErrorNoDevice = 38;
uint32_t CudaFail(Ctx*) { return cudaErrorNoDevice; }
}  // namespace
RT_IMPORT(cudart32_30_9, __cudaRegisterFatBinary) {
    static uint32_t handle = 0;
    if (!handle) handle = HeapAllocate(16, true);
    return handle;
}
RT_IMPORT(cudart32_30_9, __cudaUnregisterFatBinary) { return 0; }
RT_IMPORT(cudart32_30_9, __cudaRegisterFunction) { return 0; }
RT_IMPORT(cudart32_30_9, __cudaRegisterVar) { return 0; }
RT_IMPORT(cudart32_30_9, __cudaRegisterShared) { return 0; }
RT_IMPORT(cudart32_30_9, __cudaRegisterTexture) { return 0; }
RT_IMPORT(cudart32_30_9, cudaCreateChannelDesc) {
    memset(Ptr(Arg(c, 0)), 0, 20);  // returned through the hidden pointer
    return Arg(c, 0);
}
RT_IMPORT(cudart32_30_9, cudaGetLastError) { return cudaErrorNoDevice; }
RT_IMPORT(cudart32_30_9, cudaGetDeviceProperties) { return CudaFail(c); }
RT_IMPORT(cudart32_30_9, cudaMalloc) { return CudaFail(c); }
RT_IMPORT(cudart32_30_9, cudaMallocHost) { return CudaFail(c); }

// ---- Winsock (the PhysX visual debugger connection): no network ----
RT_IMPORT(wsock32, WSAStartup) { return 10091; }  // WSASYSNOTREADY
RT_IMPORT(wsock32, WSAGetLastError) { return 10091; }
RT_IMPORT(wsock32, socket) { return 0xffffffffu; }
RT_IMPORT(wsock32, connect) { return 0xffffffffu; }
RT_IMPORT(wsock32, send) { return 0xffffffffu; }
RT_IMPORT(wsock32, recv) { return 0xffffffffu; }
RT_IMPORT(wsock32, closesocket) { return 0; }
RT_IMPORT(wsock32, ioctlsocket) { return 0xffffffffu; }
RT_IMPORT(wsock32, htons) { return ((Arg(c, 0) & 0xff) << 8) | ((Arg(c, 0) >> 8) & 0xff); }
RT_IMPORT(wsock32, inet_addr) { return 0xffffffffu; }
RT_IMPORT(wsock32, gethostbyname) { return 0; }
RT_IMPORT(wsock32, gethostbyaddr) { return 0; }
// Imported by ordinal in some builds of the DLLs
namespace {
uint32_t SockFail(Ctx*) { return 0xffffffffu; }  // SOCKET_ERROR / INVALID_SOCKET
uint32_t SockZero(Ctx*) { return 0; }
uint32_t SockStartup(Ctx*) { return 10091; }
uint32_t SockErr(Ctx*) { return 10091; }
uint32_t SockHtons(Ctx* c) { return ((Arg(c, 0) & 0xff) << 8) | ((Arg(c, 0) >> 8) & 0xff); }
ImportReg g_ws3("wsock32", "#3", SockZero);      // closesocket
ImportReg g_ws4("wsock32", "#4", SockFail);      // connect
ImportReg g_ws9("wsock32", "#9", SockHtons);     // htons
ImportReg g_ws10("wsock32", "#10", SockFail);    // inet_addr
ImportReg g_ws12("wsock32", "#12", SockFail);    // ioctlsocket
ImportReg g_ws16("wsock32", "#16", SockFail);    // recv
ImportReg g_ws19("wsock32", "#19", SockFail);    // send
ImportReg g_ws23("wsock32", "#23", SockFail);    // socket
ImportReg g_ws51("wsock32", "#51", SockZero);    // gethostbyaddr
ImportReg g_ws52("wsock32", "#52", SockZero);    // gethostbyname
ImportReg g_ws111("wsock32", "#111", SockErr);   // WSAGetLastError
ImportReg g_ws115("wsock32", "#115", SockStartup);  // WSAStartup
}  // namespace

}  // namespace rt
