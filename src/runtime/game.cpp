// Starting the game: the guest address space, mafia2.exe, the imports, the main thread, the entry point.
#include "runtime.h"

namespace rt {

void RunGame(const std::string& game_dir, const std::string& user_dir) {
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
    Log("calling the entry point %08x", img.entry);
    const uint32_t r = CallGuest(img.entry, {});
    Log("entry point returned %u", r);
}

}  // namespace rt
