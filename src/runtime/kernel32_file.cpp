// kernel32: files, directories, paths, the console.
//
// The game sees itself installed at C:\Mafia II with mafia2.exe in C:\Mafia II\pc and the user's documents at
// C:\Users\Player\Documents. Those two prefixes map to the game folder and a writable folder of the app; every
// path component is matched case-insensitively (iOS file systems are case-sensitive, Windows is not).
#include <dirent.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <map>
#include <mutex>
#include <vector>

#include "runtime.h"

namespace rt {

bool access_ok(const std::string& host);

namespace {

const std::string kWinGame = "c:\\mafia ii";
const std::string kWinUser = "c:\\users\\player";
std::string g_game_root, g_user_root;
std::string g_cwd = "C:\\Mafia II\\pc";
std::mutex g_path_mutex;
std::map<std::string, std::vector<std::string>> g_dir_cache;  // host dir -> entries

std::string Lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char ch) { return std::tolower(ch); });
    return s;
}

// Canonical absolute Windows path (backslashes, no . or ..).
std::string WinAbsolute(std::string p) {
    std::replace(p.begin(), p.end(), '/', '\\');
    if (p.size() >= 2 && p[1] == ':') {
        // absolute
    } else if (!p.empty() && p[0] == '\\') {
        p = "C:" + p;
    } else {
        p = g_cwd + "\\" + p;
    }
    std::vector<std::string> parts;
    size_t i = 3;
    std::string drive = p.substr(0, 2);
    while (i <= p.size()) {
        size_t j = p.find('\\', i);
        if (j == std::string::npos) j = p.size();
        std::string part = p.substr(i, j - i);
        if (part == "..") {
            if (!parts.empty()) parts.pop_back();
        } else if (!part.empty() && part != ".") {
            parts.push_back(part);
        }
        i = j + 1;
    }
    std::string out = drive;
    for (auto& s : parts) out += "\\" + s;
    if (parts.empty()) out += "\\";
    return out;
}

const std::vector<std::string>& DirEntries(const std::string& dir) {
    auto it = g_dir_cache.find(dir);
    if (it != g_dir_cache.end()) return it->second;
    std::vector<std::string> names;
    if (DIR* d = opendir(dir.c_str())) {
        while (dirent* e = readdir(d)) names.push_back(e->d_name);
        closedir(d);
    }
    return g_dir_cache[dir] = names;
}

void ForgetDir(const std::string& host_path) {
    std::lock_guard<std::mutex> l(g_path_mutex);
    g_dir_cache.erase(host_path.substr(0, host_path.find_last_of('/')));
}

uint32_t WinTimeOf(const struct timespec& ts, uint32_t out) {
    const uint64_t t = (uint64_t(ts.tv_sec) + 11644473600ull) * 10000000ull + uint64_t(ts.tv_nsec) / 100;
    if (out) memcpy(Ptr(out), &t, 8);
    return 1;
}

}  // namespace

void SetGameDir(const std::string& game_root, const std::string& user_dir) {
    g_game_root = game_root;
    g_user_root = user_dir;
    // the usual folders of a Windows user profile (the game creates only its own subfolders)
    for (const char* d : {"", "/Documents", "/AppData", "/AppData/Roaming", "/AppData/Local", "/Desktop"}) {
        mkdir((user_dir + d).c_str(), 0755);
    }
}
std::string CurrentDirWin() { return g_cwd; }
void SetCurrentDirWin(const std::string& p) { g_cwd = WinAbsolute(p); }
std::string ExePathWin() { return "C:\\Mafia II\\pc\\mafia2.exe"; }

std::string HostPath(const std::string& win_path) {
    const std::string abs = WinAbsolute(win_path);
    const std::string low = Lower(abs);
    std::string root, rest;
    auto under = [&](const std::string& prefix) {
        return low.compare(0, prefix.size(), prefix) == 0 && (low.size() == prefix.size() || low[prefix.size()] == '\\');
    };
    if (under(kWinGame)) {
        root = g_game_root;
        rest = abs.substr(kWinGame.size());
    } else if (under(kWinUser)) {
        root = g_user_root;
        rest = abs.substr(kWinUser.size());
    } else {
        root = g_user_root + "/other";
        rest = abs.substr(2);
    }
    std::lock_guard<std::mutex> l(g_path_mutex);
    std::string host = root;
    size_t i = 0;
    while (i < rest.size()) {
        if (rest[i] == '\\') {
            ++i;
            continue;
        }
        size_t j = rest.find('\\', i);
        if (j == std::string::npos) j = rest.size();
        const std::string part = rest.substr(i, j - i), lp = Lower(part);
        std::string match = part;
        for (const std::string& e : DirEntries(host)) {
            if (Lower(e) == lp) {
                match = e;
                break;
            }
        }
        host += "/" + match;
        i = j;
    }
    return host;
}

// ---- file objects ----
namespace {
struct File : Object {
    int fd = -1;
    std::string host;
    ~File() override {
        if (fd >= 0) close(fd);
    }
};
constexpr uint32_t INVALID_HANDLE = 0xffffffffu;
constexpr uint32_t kStdIn = 0xfffffff6u, kStdOut = 0xfffffff5u, kStdErr = 0xfffffff4u;

uint32_t OpenFile(const std::string& win, uint32_t access, uint32_t disposition) {
    const std::string host = HostPath(win);
    struct stat st;
    if (stat(host.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
        // directory handles (FILE_FLAG_BACKUP_SEMANTICS) are only used for times
        File* f = new File();
        f->host = host;
        return NewHandle(f);
    }
    const bool write = (access & 0x40000000u) || (access & 0x10000000u);
    const bool read = (access & 0x80000000u) || (access & 0x10000000u) || !write;
    int flags = read && write ? O_RDWR : write ? O_WRONLY : O_RDONLY;
    switch (disposition) {
        case 1: flags |= O_CREAT | O_EXCL; break;   // CREATE_NEW
        case 2: flags |= O_CREAT | O_TRUNC; break;  // CREATE_ALWAYS
        case 3: break;                              // OPEN_EXISTING
        case 4: flags |= O_CREAT; break;            // OPEN_ALWAYS
        case 5: flags |= O_TRUNC; break;            // TRUNCATE_EXISTING
    }
    if (flags & O_CREAT) {
        // create missing parent folders of the user's files
        const std::string dir = host.substr(0, host.find_last_of('/'));
        for (size_t i = 1; i <= dir.size(); ++i) {
            if (i == dir.size() || dir[i] == '/') mkdir(dir.substr(0, i).c_str(), 0755);
        }
    }
    const bool existed = access_ok(host);
    const int fd = open(host.c_str(), flags, 0644);
    if (fd < 0) {
        SetLastError(errno == ENOENT ? 2 : errno == EEXIST ? 80 : 5);
        return INVALID_HANDLE;
    }
    if (flags & O_CREAT) ForgetDir(host);
    SetLastError((disposition == 2 || disposition == 4) && existed ? 183 : 0);
    File* f = new File();
    f->fd = fd;
    f->host = host;
    return NewHandle(f);
}
}  // namespace

bool access_ok(const std::string& host) { return access(host.c_str(), F_OK) == 0; }

RT_IMPORT(kernel32, CreateFileA) {
    const std::string p = GuestStr(Arg(c, 0));
    const uint32_t h = OpenFile(p, Arg(c, 1), Arg(c, 4));
    if (h == INVALID_HANDLE) Log("CreateFileA(%s) failed: %u", p.c_str(), GetLastError());
    return h;
}
RT_IMPORT(kernel32, CreateFileW) {
    const std::string p = GuestWStr(Arg(c, 0));
    const uint32_t h = OpenFile(p, Arg(c, 1), Arg(c, 4));
    if (h == INVALID_HANDLE) Log("CreateFileW(%s) failed: %u", p.c_str(), GetLastError());
    return h;
}
RT_IMPORT(kernel32, OpenFile) {
    // OF_EXIST (0x4000) is the only use: does the file exist?
    const std::string host = HostPath(GuestStr(Arg(c, 0)));
    return access_ok(host) ? 1 : INVALID_HANDLE;
}
RT_IMPORT(kernel32, ReadFile) {
    const uint32_t buf = Arg(c, 1), n = Arg(c, 2), out = Arg(c, 3);
    File* f = HandleAs<File>(Arg(c, 0));
    if (out) W32(out, 0);
    if (!f || f->fd < 0) return 0;
    uint32_t done = 0;
    while (done < n) {
        const ssize_t r = read(f->fd, Ptr(buf + done), n - done);
        if (r <= 0) break;
        done += uint32_t(r);
    }
    if (out) W32(out, done);
    return 1;
}
RT_IMPORT(kernel32, WriteFile) {
    const uint32_t h = Arg(c, 0), buf = Arg(c, 1), n = Arg(c, 2), out = Arg(c, 3);
    if (h == kStdOut || h == kStdErr) {
        Log("[guest] %.*s", int(n), Ptr<const char>(buf));
        if (out) W32(out, n);
        return 1;
    }
    File* f = HandleAs<File>(h);
    if (!f || f->fd < 0) return 0;
    const ssize_t r = write(f->fd, Ptr(buf), n);
    if (out) W32(out, r > 0 ? uint32_t(r) : 0);
    return r >= 0 ? 1 : 0;
}
RT_IMPORT(kernel32, SetFilePointer) {
    File* f = HandleAs<File>(Arg(c, 0));
    if (!f || f->fd < 0) return 0xffffffffu;
    int64_t off = int32_t(Arg(c, 1));
    if (Arg(c, 2)) off = int64_t((uint64_t(R32(Arg(c, 2))) << 32) | Arg(c, 1));
    const off_t r = lseek(f->fd, off, Arg(c, 3) == 0 ? SEEK_SET : Arg(c, 3) == 1 ? SEEK_CUR : SEEK_END);
    if (r < 0) return 0xffffffffu;
    if (Arg(c, 2)) W32(Arg(c, 2), uint32_t(uint64_t(r) >> 32));
    return uint32_t(r);
}
RT_IMPORT(kernel32, GetFileSize) {
    File* f = HandleAs<File>(Arg(c, 0));
    struct stat st;
    if (!f || f->fd < 0 || fstat(f->fd, &st)) return 0xffffffffu;
    if (Arg(c, 1)) W32(Arg(c, 1), uint32_t(uint64_t(st.st_size) >> 32));
    return uint32_t(st.st_size);
}
RT_IMPORT(kernel32, GetFileType) {
    const uint32_t h = Arg(c, 0);
    if (h == kStdIn || h == kStdOut || h == kStdErr) return 2;  // FILE_TYPE_CHAR
    return HandleAs<File>(h) ? 1 : 0;
}
RT_IMPORT(kernel32, FlushFileBuffers) { return 1; }
RT_IMPORT(kernel32, SetEndOfFile) {
    File* f = HandleAs<File>(Arg(c, 0));
    if (!f || f->fd < 0) return 0;
    return ftruncate(f->fd, lseek(f->fd, 0, SEEK_CUR)) == 0 ? 1 : 0;
}
RT_IMPORT(kernel32, GetFileTime) {
    File* f = HandleAs<File>(Arg(c, 0));
    struct stat st;
    if (!f || stat(f->host.c_str(), &st)) return 0;
#ifdef __APPLE__
    const struct timespec m = st.st_mtimespec;
#else
    const struct timespec m = st.st_mtim;
#endif
    WinTimeOf(m, Arg(c, 1));
    WinTimeOf(m, Arg(c, 2));
    WinTimeOf(m, Arg(c, 3));
    return 1;
}
RT_IMPORT(kernel32, SetFileTime) { return 1; }
RT_IMPORT(kernel32, GetFileInformationByHandle) {
    File* f = HandleAs<File>(Arg(c, 0));
    struct stat st;
    if (!f || stat(f->host.c_str(), &st)) return 0;
    const uint32_t o = Arg(c, 1);
    memset(Ptr(o), 0, 52);
    W32(o, S_ISDIR(st.st_mode) ? 0x10 : 0x80);
#ifdef __APPLE__
    const struct timespec m = st.st_mtimespec;
#else
    const struct timespec m = st.st_mtim;
#endif
    WinTimeOf(m, o + 4);
    WinTimeOf(m, o + 12);
    WinTimeOf(m, o + 20);
    W32(o + 32, uint32_t(uint64_t(st.st_size) >> 32));
    W32(o + 36, uint32_t(st.st_size));
    W32(o + 40, 1);
    W32(o + 48, uint32_t(st.st_ino));
    return 1;
}

RT_IMPORT(kernel32, GetFileAttributesA) {
    struct stat st;
    if (stat(HostPath(GuestStr(Arg(c, 0))).c_str(), &st)) {
        SetLastError(2);
        return 0xffffffffu;
    }
    return S_ISDIR(st.st_mode) ? 0x10 : 0x80;
}
RT_IMPORT(kernel32, SetFileAttributesA) { return 1; }
RT_IMPORT(kernel32, GetFileAttributesExA) {
    // WIN32_FILE_ATTRIBUTE_DATA: attributes, creation, access, write FILETIMEs, size high, size low
    struct stat st;
    if (stat(HostPath(GuestStr(Arg(c, 0))).c_str(), &st)) {
        SetLastError(2);
        return 0;
    }
    const uint32_t o = Arg(c, 2);
    W32(o, S_ISDIR(st.st_mode) ? 0x10 : 0x80);
#ifdef __APPLE__
    const struct timespec m = st.st_mtimespec;
#else
    const struct timespec m = st.st_mtim;
#endif
    WinTimeOf(m, o + 4);
    WinTimeOf(m, o + 12);
    WinTimeOf(m, o + 20);
    W32(o + 28, uint32_t(uint64_t(st.st_size) >> 32));
    W32(o + 32, uint32_t(st.st_size));
    return 1;
}
RT_IMPORT(kernel32, CreateDirectoryA) {
    const std::string h = HostPath(GuestStr(Arg(c, 0)));
    const int r = mkdir(h.c_str(), 0755);
    ForgetDir(h);
    if (r && errno == EEXIST) SetLastError(183);
    else if (r) {
        SetLastError(3);  // ERROR_PATH_NOT_FOUND
        Log("CreateDirectoryA(%s) failed: errno %d", GuestStr(Arg(c, 0)).c_str(), errno);
    }
    return r == 0 ? 1 : 0;
}
RT_IMPORT(kernel32, RemoveDirectoryA) {
    const std::string h = HostPath(GuestStr(Arg(c, 0)));
    ForgetDir(h);
    return rmdir(h.c_str()) == 0 ? 1 : 0;
}
RT_IMPORT(kernel32, DeleteFileA) {
    const std::string h = HostPath(GuestStr(Arg(c, 0)));
    ForgetDir(h);
    if (unlink(h.c_str()) == 0) return 1;
    Log("DeleteFileA(%s) failed: errno %d", GuestStr(Arg(c, 0)).c_str(), errno);
    SetLastError(2);
    return 0;
}
RT_IMPORT(kernel32, MoveFileA) {
    const std::string a = HostPath(GuestStr(Arg(c, 0))), b = HostPath(GuestStr(Arg(c, 1)));
    ForgetDir(a);
    ForgetDir(b);
    struct stat st;
    if (stat(b.c_str(), &st) == 0) {  // Windows MoveFile does not overwrite
        Log("MoveFileA(%s -> %s): target exists", GuestStr(Arg(c, 0)).c_str(), GuestStr(Arg(c, 1)).c_str());
        SetLastError(183);
        return 0;
    }
    if (rename(a.c_str(), b.c_str()) == 0) return 1;
    Log("MoveFileA(%s -> %s) failed: errno %d", GuestStr(Arg(c, 0)).c_str(), GuestStr(Arg(c, 1)).c_str(), errno);
    SetLastError(2);
    return 0;
}

// ---- find ----
namespace {
struct Find : Object {
    std::string dir;
    std::vector<std::string> names;
    size_t next = 0;
};
bool FillFindData(Find* f, uint32_t out) {
    // WIN32_FIND_DATAA: attributes, 3 FILETIMEs, size high/low, 2 reserved, cFileName[260], cAlternateFileName[14]
    while (f->next < f->names.size()) {
        const std::string& n = f->names[f->next++];
        struct stat st;
        if (stat((f->dir + "/" + n).c_str(), &st)) continue;
        memset(Ptr(out), 0, 320);
        W32(out, S_ISDIR(st.st_mode) ? 0x10 : 0x80);
        W32(out + 28, uint32_t(uint64_t(st.st_size) >> 32));
        W32(out + 32, uint32_t(st.st_size));
        strncpy(Ptr<char>(out + 44), n.c_str(), 259);
        return true;
    }
    return false;
}
}  // namespace
RT_IMPORT(kernel32, FindFirstFileA) {
    const std::string pat = GuestStr(Arg(c, 0));
    const size_t cut = pat.find_last_of("\\/");
    const std::string dir_win = cut == std::string::npos ? "." : pat.substr(0, cut);
    const std::string mask = Lower(cut == std::string::npos ? pat : pat.substr(cut + 1));
    Find* f = new Find();
    f->dir = HostPath(dir_win);
    if (DIR* d = opendir(f->dir.c_str())) {
        while (dirent* e = readdir(d)) {
            const std::string n = e->d_name;
            if (mask == "*" || mask == "*.*" || fnmatch(mask.c_str(), Lower(n).c_str(), 0) == 0) f->names.push_back(n);
        }
        closedir(d);
    }
    std::sort(f->names.begin(), f->names.end());
    if (!FillFindData(f, Arg(c, 1))) {
        delete f;
        SetLastError(2);
        return 0xffffffffu;
    }
    return NewHandle(f);
}
RT_IMPORT(kernel32, FindNextFileA) {
    Find* f = HandleAs<Find>(Arg(c, 0));
    if (!f || !FillFindData(f, Arg(c, 1))) {
        SetLastError(18);  // ERROR_NO_MORE_FILES
        return 0;
    }
    return 1;
}
RT_IMPORT(kernel32, FindClose) { return CloseObjectHandle(Arg(c, 0)) ? 1 : 0; }

// ---- paths ----
namespace {
uint32_t PutStrA(const std::string& s, uint32_t buf, uint32_t size) {
    if (size <= s.size()) return uint32_t(s.size()) + 1;
    memcpy(Ptr(buf), s.c_str(), s.size() + 1);
    return uint32_t(s.size());
}
uint32_t PutStrW(const std::string& s, uint32_t buf, uint32_t size) {  // ASCII paths only
    if (size <= s.size()) return uint32_t(s.size()) + 1;
    for (size_t i = 0; i <= s.size(); ++i) W16(buf + 2 * uint32_t(i), uint8_t(s.c_str()[i]));
    return uint32_t(s.size());
}
}  // namespace
RT_IMPORT(kernel32, GetFullPathNameA) {
    const std::string full = WinAbsolute(GuestStr(Arg(c, 0)));
    const uint32_t r = PutStrA(full, Arg(c, 2), Arg(c, 1));
    if (Arg(c, 3) && r < Arg(c, 1)) W32(Arg(c, 3), Arg(c, 2) + uint32_t(full.find_last_of('\\') + 1));
    return r;
}
RT_IMPORT(kernel32, GetFullPathNameW) {
    const std::string full = WinAbsolute(GuestWStr(Arg(c, 0)));
    const uint32_t r = PutStrW(full, Arg(c, 2), Arg(c, 1));
    if (Arg(c, 3) && r < Arg(c, 1)) W32(Arg(c, 3), Arg(c, 2) + 2 * uint32_t(full.find_last_of('\\') + 1));
    return r;
}
RT_IMPORT(kernel32, GetCurrentDirectoryA) { return PutStrA(g_cwd, Arg(c, 1), Arg(c, 0)); }
RT_IMPORT(kernel32, GetCurrentDirectoryW) { return PutStrW(g_cwd, Arg(c, 1), Arg(c, 0)); }
RT_IMPORT(kernel32, SetCurrentDirectoryA) {
    SetCurrentDirWin(GuestStr(Arg(c, 0)));
    Log("SetCurrentDirectory: %s", g_cwd.c_str());
    return 1;
}
RT_IMPORT(kernel32, GetModuleFileNameA) {
    const std::string p = Arg(c, 0) == 0 || Arg(c, 0) == kImageBase ? ExePathWin() : "C:\\Mafia II\\pc\\unknown.dll";
    const uint32_t size = Arg(c, 2);
    const uint32_t n = std::min<uint32_t>(uint32_t(p.size()), size ? size - 1 : 0);
    memcpy(Ptr(Arg(c, 1)), p.c_str(), n);
    if (size) W8(Arg(c, 1) + n, 0);
    return n;
}
RT_IMPORT(kernel32, GetModuleFileNameW) {
    const std::string p = ExePathWin();
    const uint32_t size = Arg(c, 2);
    const uint32_t n = std::min<uint32_t>(uint32_t(p.size()), size ? size - 1 : 0);
    for (uint32_t i = 0; i < n; ++i) W16(Arg(c, 1) + 2 * i, uint8_t(p[i]));
    if (size) W16(Arg(c, 1) + 2 * n, 0);
    return n;
}
RT_IMPORT(kernel32, SearchPathA) {
    std::string name = GuestStr(Arg(c, 1)) + GuestStr(Arg(c, 2));
    const std::string dir = Arg(c, 0) ? GuestStr(Arg(c, 0)) : g_cwd;
    const std::string full = WinAbsolute(dir + "\\" + name);
    if (!access_ok(HostPath(full))) return 0;
    const uint32_t r = PutStrA(full, Arg(c, 4), Arg(c, 3));
    if (Arg(c, 5) && r < Arg(c, 3)) W32(Arg(c, 5), Arg(c, 4) + uint32_t(full.find_last_of('\\') + 1));
    return r;
}
RT_IMPORT(kernel32, GetWindowsDirectoryW) { return PutStrW("C:\\Windows", Arg(c, 0), Arg(c, 1)); }
RT_IMPORT(kernel32, GetSystemDirectoryW) { return PutStrW("C:\\Windows\\system32", Arg(c, 0), Arg(c, 1)); }
RT_IMPORT(kernel32, GetSystemDirectoryA) { return PutStrA("C:\\Windows\\system32", Arg(c, 0), Arg(c, 1)); }
RT_IMPORT(kernel32, GetDriveTypeA) { return 3; }  // DRIVE_FIXED
RT_IMPORT(kernel32, GetVolumeInformationA) {
    if (Arg(c, 1) && Arg(c, 2)) PutStrA("MAFIA", Arg(c, 1), Arg(c, 2));
    if (Arg(c, 3)) W32(Arg(c, 3), 0x4d324e31u);
    if (Arg(c, 4)) W32(Arg(c, 4), 255);
    if (Arg(c, 5)) W32(Arg(c, 5), 0x3e700ff);
    if (Arg(c, 6) && Arg(c, 7)) PutStrA("NTFS", Arg(c, 6), Arg(c, 7));
    return 1;
}

// ---- console ----
RT_IMPORT(kernel32, GetStdHandle) { return Arg(c, 0); }
RT_IMPORT(kernel32, SetStdHandle) { return 1; }
RT_IMPORT(kernel32, GetConsoleMode) { return 0; }
RT_IMPORT(kernel32, GetConsoleCP) { return 1252; }
RT_IMPORT(kernel32, GetConsoleOutputCP) { return 1252; }
RT_IMPORT(kernel32, GetConsoleWindow) { return 0; }
RT_IMPORT(kernel32, SetConsoleCtrlHandler) { return 1; }
RT_IMPORT(kernel32, WriteConsoleA) {
    Log("[console] %.*s", int(Arg(c, 2)), Ptr<const char>(Arg(c, 1)));
    if (Arg(c, 3)) W32(Arg(c, 3), Arg(c, 2));
    return 1;
}
RT_IMPORT(kernel32, WriteConsoleW) {
    if (Arg(c, 3)) W32(Arg(c, 3), Arg(c, 2));
    return 1;
}
RT_IMPORT(kernel32, OutputDebugStringA) {
    Log("[debug] %s", GuestStr(Arg(c, 0)).c_str());
    return 0;
}

}  // namespace rt
