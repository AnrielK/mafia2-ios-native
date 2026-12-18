// Desktop host for testing the runtime: runs the recompiled game without graphics.
//   m2host <game folder> [user folder]
#include <pthread.h>
#include <sys/stat.h>

#include "runtime.h"

namespace {
struct Args {
    std::string game, user;
};

void* GameThread(void* p) {
    const Args& a = *static_cast<Args*>(p);
    rt::SetGameDir(a.game, a.user);
    rt::Image img;
    if (!rt::LoadExe(rt::HostPath(rt::ExePathWin()), &img)) rt::Fatal("cannot load mafia2.exe from %s/pc", a.game.c_str());
    rt::BindImports();
    rt::InitMainThread();
    rt::Log("calling the entry point %08x", img.entry);
    const uint32_t r = rt::CallGuest(img.entry, {});
    rt::Log("entry point returned %u", r);
    return nullptr;
}
}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: %s <game folder> [user folder]\n", argv[0]);
        return 2;
    }
    static Args a{argv[1], argc > 2 ? argv[2] : std::string(argv[1]) + "/user"};
    mkdir(a.user.c_str(), 0755);
    rt::SetLogFile(a.user + "/mafia2-native.log");
    if (!rt::ReserveWindow()) rt::Fatal("cannot reserve the 4 GiB guest window");
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 256u << 20);
    pthread_t th;
    pthread_create(&th, &attr, GameThread, &a);
    pthread_join(th, nullptr);
    return 0;
}
