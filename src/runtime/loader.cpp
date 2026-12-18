// Loads mafia2.exe: headers and sections at the preferred base, the IAT pointed at import thunks.
#include <algorithm>
#include <cctype>
#include <fstream>
#include <map>
#include <vector>

#include "runtime.h"

namespace rt {

void AddImportThunk(uint32_t iat, const std::string& dll, const std::string& name);  // imports.cpp

namespace {
Image g_main;

uint32_t U32(const std::vector<uint8_t>& f, size_t o) {
    uint32_t v;
    memcpy(&v, &f[o], 4);
    return v;
}
uint16_t U16(const std::vector<uint8_t>& f, size_t o) {
    uint16_t v;
    memcpy(&v, &f[o], 2);
    return v;
}
}  // namespace

const Image& MainImage() { return g_main; }

bool LoadExe(const std::string& path, Image* out) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        Log("loader: cannot open %s", path.c_str());
        return false;
    }
    std::vector<uint8_t> f((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (f.size() < 0x400 || f[0] != 'M' || f[1] != 'Z') return false;
    const uint32_t pe = U32(f, 0x3c);
    if (U32(f, pe) != 0x4550) return false;
    const uint16_t nsec = U16(f, pe + 6), opt_size = U16(f, pe + 20);
    const uint32_t opt = pe + 24;
    Image img;
    img.name = path.substr(path.find_last_of("/\\") + 1);
    img.base = U32(f, opt + 28);
    img.size = U32(f, opt + 56);
    img.entry = img.base + U32(f, opt + 16);
    img.stack_reserve = U32(f, opt + 72);
    const uint32_t headers = U32(f, opt + 60);
    const uint32_t imp_rva = U32(f, opt + 96 + 8), tls_rva = U32(f, opt + 96 + 9 * 8);
    img.tls_dir = tls_rva ? img.base + tls_rva : 0;
    if (img.base != kImageBase || img.base + img.size > kArenaLo) {
        Log("loader: unexpected image layout %08x+%x", img.base, img.size);
        return false;
    }
    if (!MapFixed(img.base, img.size)) return false;
    memcpy(Ptr(img.base), f.data(), std::min<size_t>(headers, f.size()));
    for (uint16_t i = 0; i < nsec; ++i) {
        const size_t s = opt + opt_size + 40 * i;
        const uint32_t va = U32(f, s + 12), raw_size = U32(f, s + 16), raw = U32(f, s + 20);
        const uint32_t vsize = U32(f, s + 8);
        const uint32_t n = std::min(raw_size, vsize ? vsize : raw_size);
        if (raw && n) memcpy(Ptr(img.base + va), &f[raw], std::min<size_t>(n, f.size() - raw));
    }
    // imports: the IAT (FirstThunk) gets one thunk address per slot
    for (uint32_t d = img.base + imp_rva; imp_rva && R32(d + 12); d += 20) {
        std::string dll = GuestStr(img.base + R32(d + 12));
        std::transform(dll.begin(), dll.end(), dll.begin(), [](unsigned char ch) { return std::tolower(ch); });
        if (dll.size() > 4 && dll.compare(dll.size() - 4, 4, ".dll") == 0) dll.resize(dll.size() - 4);
        const uint32_t names = R32(d) ? img.base + R32(d) : img.base + R32(d + 16);
        for (uint32_t k = 0;; k += 4) {
            const uint32_t e = R32(names + k);
            if (!e) break;
            const uint32_t iat = img.base + R32(d + 16) + k;
            std::string name = (e & 0x80000000u) ? "#" + std::to_string(e & 0xffff) : GuestStr(img.base + e + 2);
            AddImportThunk(iat, dll, name);
        }
    }
    g_main = img;
    if (out) *out = img;
    Log("loader: %s at %08x size %x entry %08x", img.name.c_str(), img.base, img.size, img.entry);
    return true;
}

// ---- DLLs (translated for a fixed load address) ----
namespace {
struct Dll {
    std::string name;
    uint32_t base = 0;
    std::map<std::string, uint32_t> exports;
};
std::map<std::string, Dll> g_dlls;
}  // namespace

uint32_t LoadDll(const std::string& host_path, const std::string& name, uint32_t base) {
    auto have = g_dlls.find(name);
    if (have != g_dlls.end()) return have->second.base;
    std::ifstream in(host_path, std::ios::binary);
    if (!in) {
        Log("loader: cannot open %s", host_path.c_str());
        return 0;
    }
    std::vector<uint8_t> f((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    const uint32_t pe = U32(f, 0x3c);
    const uint16_t nsec = U16(f, pe + 6), opt_size = U16(f, pe + 20);
    const uint32_t opt = pe + 24;
    const uint32_t pref = U32(f, opt + 28), size = U32(f, opt + 56), entry = U32(f, opt + 16);
    const uint32_t headers = U32(f, opt + 60);
    const uint32_t exp_rva = U32(f, opt + 96), imp_rva = U32(f, opt + 96 + 8);
    const uint32_t rel_rva = U32(f, opt + 96 + 5 * 8), rel_size = U32(f, opt + 96 + 5 * 8 + 4);
    if (!MapFixed(base, size)) return 0;
    memcpy(Ptr(base), f.data(), std::min<size_t>(headers, f.size()));
    for (uint16_t i = 0; i < nsec; ++i) {
        const size_t s = opt + opt_size + 40 * i;
        const uint32_t va = U32(f, s + 12), raw_size = U32(f, s + 16), raw = U32(f, s + 20), vsize = U32(f, s + 8);
        const uint32_t n = std::min(raw_size, vsize ? vsize : raw_size);
        if (raw && n) memcpy(Ptr(base + va), &f[raw], std::min<size_t>(n, f.size() - raw));
    }
    // relocations (HIGHLOW only in these images)
    const uint32_t delta = base - pref;
    for (uint32_t b = base + rel_rva; delta && rel_rva && b < base + rel_rva + rel_size;) {
        const uint32_t page = R32(b), bsize = R32(b + 4);
        if (!bsize) break;
        for (uint32_t e = b + 8; e < b + bsize; e += 2) {
            const uint16_t v = R16(e);
            if ((v >> 12) == 3) W32(base + page + (v & 0xfff), R32(base + page + (v & 0xfff)) + delta);
        }
        b += bsize;
    }
    // imports
    for (uint32_t d = base + imp_rva; imp_rva && R32(d + 12); d += 20) {
        std::string dll = GuestStr(base + R32(d + 12));
        std::transform(dll.begin(), dll.end(), dll.begin(), [](unsigned char ch) { return std::tolower(ch); });
        if (dll.size() > 4 && dll.compare(dll.size() - 4, 4, ".dll") == 0) dll.resize(dll.size() - 4);
        const uint32_t names = R32(d) ? base + R32(d) : base + R32(d + 16);
        for (uint32_t k = 0;; k += 4) {
            const uint32_t e = R32(names + k);
            if (!e) break;
            const uint32_t iat = base + R32(d + 16) + k;
            std::string fn = (e & 0x80000000u) ? "#" + std::to_string(e & 0xffff) : GuestStr(base + e + 2);
            if (const uint32_t direct = DllExport(dll, fn)) {
                W32(iat, direct);  // another translated DLL (APEX modules -> APEX_release)
            } else {
                AddImportThunk(iat, dll, fn);
            }
        }
    }
    Dll& dl = g_dlls[name];
    dl.name = name;
    dl.base = base;
    if (exp_rva) {
        const uint32_t ed = base + exp_rva;
        const uint32_t nnames = R32(ed + 24), funcs = base + R32(ed + 28), names = base + R32(ed + 32),
                       ords = base + R32(ed + 36);
        for (uint32_t i = 0; i < nnames; ++i) {
            dl.exports[GuestStr(base + R32(names + 4 * i))] = base + R32(funcs + 4 * R16(ords + 2 * i));
        }
    }
    BindImports();
    Log("loader: %s at %08x (preferred %08x), %zu exports", name.c_str(), base, pref, dl.exports.size());
    if (entry && CallGuest(base + entry, {base, 1, 0}) == 0) Log("loader: %s: DllMain failed", name.c_str());
    return base;
}

uint32_t DllExport(const std::string& dll, const std::string& name) {
    auto d = g_dlls.find(dll);
    if (d == g_dlls.end()) return 0;
    auto e = d->second.exports.find(name);
    return e == d->second.exports.end() ? 0 : e->second;
}

uint32_t DllByBase(uint32_t base, std::string* name) {
    for (auto& kv : g_dlls) {
        if (kv.second.base == base) {
            if (name) *name = kv.first;
            return base;
        }
    }
    return 0;
}

}  // namespace rt
