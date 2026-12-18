// Starting the game: the guest address space, mafia2.exe, the imports, the main thread, the entry point.
#include "runtime.h"

namespace rt {

void RunGame(const std::string& game_dir, const std::string& user_dir) {
    if (!g_mem && !ReserveWindow()) Fatal("cannot reserve the 4 GiB guest address window");
    SetGameDir(game_dir, user_dir);
    Image img;
    if (!LoadExe(HostPath(ExePathWin()), &img)) Fatal("cannot load mafia2.exe from %s/pc", game_dir.c_str());
    BindImports();
    InitMainThread();
    Log("calling the entry point %08x", img.entry);
    const uint32_t r = CallGuest(img.entry, {});
    Log("entry point returned %u", r);
}

}  // namespace rt
