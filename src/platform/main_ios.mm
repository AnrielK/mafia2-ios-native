// The iOS app: an SDL window with a Metal view, the touch controls, and the recompiled game on its own thread.
//
// The game folder is Documents/game in the app (copy the GOG Mafia II folder there with the Files app or Finder:
// pc/, edit/, ...). Logs, saves and settings go to Documents/user; stderr to Documents/stderr.log.
#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#include <SDL2/SDL.h>
#include <SDL2/SDL_main.h>
#include <SDL2/SDL_metal.h>
#include <pthread.h>
#include <sys/stat.h>

#include <string>

#include "runtime.h"

extern "C" void D3D9Metal_SetView(void* view);
extern "C" void D3D9Metal_SetLogSink(void (*sink)(const char*));
void Bridge_SetHostWindow(void* w);
void IosTouchControlsInstall(SDL_Window* window);
namespace rt {
void SetScreenSize(uint32_t w, uint32_t h);
void SetPhysXDir(const std::string& dir);
}
namespace native {
void InjectKey(int sc, bool down);
void InjectMouseMove(int dx, int dy);
void InjectMouseButton(int button, bool down);
void InjectMouseWheel(int notches);
void SetPad(bool connected, uint16_t buttons, uint8_t lt, uint8_t rt, int16_t lx, int16_t ly, int16_t rx, int16_t ry);
}

namespace {

std::string g_game, g_user;

void* GameThread(void*) {
    rt::RunGame(g_game, g_user);
    return nullptr;
}

void MetalLog(const char* s) { rt::Log("%s", s); }

// SDL game controller -> XInput state
SDL_GameController* g_pad = nullptr;
void UpdatePad() {
    if (!g_pad) {
        native::SetPad(false, 0, 0, 0, 0, 0, 0, 0);
        return;
    }
    auto b = [](SDL_GameControllerButton x) { return SDL_GameControllerGetButton(g_pad, x) != 0; };
    uint16_t buttons = 0;
    if (b(SDL_CONTROLLER_BUTTON_DPAD_UP)) buttons |= 0x0001;
    if (b(SDL_CONTROLLER_BUTTON_DPAD_DOWN)) buttons |= 0x0002;
    if (b(SDL_CONTROLLER_BUTTON_DPAD_LEFT)) buttons |= 0x0004;
    if (b(SDL_CONTROLLER_BUTTON_DPAD_RIGHT)) buttons |= 0x0008;
    if (b(SDL_CONTROLLER_BUTTON_START)) buttons |= 0x0010;
    if (b(SDL_CONTROLLER_BUTTON_BACK)) buttons |= 0x0020;
    if (b(SDL_CONTROLLER_BUTTON_LEFTSTICK)) buttons |= 0x0040;
    if (b(SDL_CONTROLLER_BUTTON_RIGHTSTICK)) buttons |= 0x0080;
    if (b(SDL_CONTROLLER_BUTTON_LEFTSHOULDER)) buttons |= 0x0100;
    if (b(SDL_CONTROLLER_BUTTON_RIGHTSHOULDER)) buttons |= 0x0200;
    if (b(SDL_CONTROLLER_BUTTON_A)) buttons |= 0x1000;
    if (b(SDL_CONTROLLER_BUTTON_B)) buttons |= 0x2000;
    if (b(SDL_CONTROLLER_BUTTON_X)) buttons |= 0x4000;
    if (b(SDL_CONTROLLER_BUTTON_Y)) buttons |= 0x8000;
    auto axis = [](SDL_GameControllerAxis a) { return SDL_GameControllerGetAxis(g_pad, a); };
    auto inv = [](int16_t v) { return int16_t(v == -32768 ? 32767 : -v); };  // XInput: up is positive
    native::SetPad(true, buttons, uint8_t(axis(SDL_CONTROLLER_AXIS_TRIGGERLEFT) >> 7),
                   uint8_t(axis(SDL_CONTROLLER_AXIS_TRIGGERRIGHT) >> 7), axis(SDL_CONTROLLER_AXIS_LEFTX),
                   inv(axis(SDL_CONTROLLER_AXIS_LEFTY)), axis(SDL_CONTROLLER_AXIS_RIGHTX),
                   inv(axis(SDL_CONTROLLER_AXIS_RIGHTY)));
}

}  // namespace

int main(int argc, char** argv) {
    (void)argc;
    (void)argv;
    NSString* docs = NSSearchPathForDirectoriesInDomains(NSDocumentDirectory, NSUserDomainMask, YES).firstObject;
    g_game = std::string(docs.UTF8String) + "/game";
    g_user = std::string(docs.UTF8String) + "/user";
    mkdir(g_game.c_str(), 0755);
    mkdir(g_user.c_str(), 0755);
    freopen((std::string(docs.UTF8String) + "/stderr.log").c_str(), "w", stderr);
    setvbuf(stderr, nullptr, _IOLBF, 0);
    rt::SetLogFile(std::string(docs.UTF8String) + "/mafia2-native.log");
    struct stat tst;
    if (stat((g_user + "/trace").c_str(), &tst) == 0) setenv("RT_TRACE", "1", 1);  // a file named trace: log every import call
    rt::Log("Mafia II native (recompiled), game folder %s", g_game.c_str());
    rt::SetPhysXDir(std::string(NSBundle.mainBundle.bundlePath.UTF8String) + "/physx");

    SDL_SetHint(SDL_HINT_ORIENTATIONS, "LandscapeLeft LandscapeRight");
    SDL_SetHint(SDL_HINT_IOS_HIDE_HOME_INDICATOR, "2");
    SDL_SetHint(SDL_HINT_TOUCH_MOUSE_EVENTS, "0");
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMECONTROLLER | SDL_INIT_EVENTS) != 0) {
        rt::Log("SDL_Init: %s", SDL_GetError());
        return 1;
    }
    SDL_Window* win = SDL_CreateWindow("Mafia II", 0, 0, 0, 0,
                                       SDL_WINDOW_FULLSCREEN | SDL_WINDOW_BORDERLESS | SDL_WINDOW_ALLOW_HIGHDPI |
                                           SDL_WINDOW_METAL);
    if (!win) {
        rt::Log("SDL_CreateWindow: %s", SDL_GetError());
        return 1;
    }
    D3D9Metal_SetLogSink(MetalLog);
    D3D9Metal_SetView(SDL_Metal_CreateView(win));
    Bridge_SetHostWindow(win);
    int dw = 0, dh = 0;
    SDL_Metal_GetDrawableSize(win, &dw, &dh);
    rt::SetScreenSize(uint32_t(dw), uint32_t(dh));
    rt::Log("drawable %dx%d", dw, dh);
    IosTouchControlsInstall(win);

    struct stat st;
    if (stat((g_game + "/pc/mafia2.exe").c_str(), &st) != 0) {
        rt::Log("no game: copy the Mafia II folder into Documents/game (pc/mafia2.exe missing)");
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Mafia II",
                                 "Copy the Mafia II game folder (pc, edit, ...) into this app's folder \"game\" "
                                 "with the Files app or Finder, then start the app again.",
                                 win);
    } else {
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setstacksize(&attr, 256u << 20);
        pthread_t th;
        pthread_create(&th, &attr, GameThread, nullptr);
        pthread_attr_destroy(&attr);
    }

    for (;;) {
        SDL_Event e;
        while (SDL_WaitEventTimeout(&e, 8)) {
            switch (e.type) {
                case SDL_QUIT: return 0;
                case SDL_KEYDOWN:
                case SDL_KEYUP:
                    if (!e.key.repeat) native::InjectKey(e.key.keysym.scancode, e.type == SDL_KEYDOWN);
                    break;
                case SDL_MOUSEMOTION:
                    if (e.motion.which != SDL_TOUCH_MOUSEID) native::InjectMouseMove(e.motion.xrel, e.motion.yrel);
                    break;
                case SDL_MOUSEBUTTONDOWN:
                case SDL_MOUSEBUTTONUP:
                    if (e.button.which != SDL_TOUCH_MOUSEID) native::InjectMouseButton(e.button.button, e.type == SDL_MOUSEBUTTONDOWN);
                    break;
                case SDL_MOUSEWHEEL: native::InjectMouseWheel(e.wheel.y); break;
                case SDL_CONTROLLERDEVICEADDED:
                    if (!g_pad) g_pad = SDL_GameControllerOpen(e.cdevice.which);
                    break;
                case SDL_CONTROLLERDEVICEREMOVED:
                    if (g_pad && SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(g_pad)) == e.cdevice.which) {
                        SDL_GameControllerClose(g_pad);
                        g_pad = nullptr;
                    }
                    break;
                default: break;
            }
        }
        UpdatePad();
    }
}
