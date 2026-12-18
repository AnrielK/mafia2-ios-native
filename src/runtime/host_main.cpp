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
    rt::RunGame(a.game, a.user);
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
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 256u << 20);
    pthread_t th;
    pthread_create(&th, &attr, GameThread, &a);
    pthread_join(th, nullptr);
    return 0;
}
