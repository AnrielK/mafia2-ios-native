// The window side: the CAMetalLayer behind the SDL window the bridge passes as HWND, and its sizes.
#include <SDL2/SDL.h>
#include <SDL2/SDL_metal.h>

namespace d3d9mtl {

static SDL_MetalView g_view = nullptr;

void* WindowLayer(void* hwnd) {
    SDL_Window* w = static_cast<SDL_Window*>(hwnd);
    if (!w) return nullptr;
    if (!g_view) g_view = SDL_Metal_CreateView(w);  // main.cpp creates it on the main thread; this is the fallback
    return g_view ? SDL_Metal_GetLayer(g_view) : nullptr;
}

// drawable size in pixels, window size in the units the host's window code uses (SDL window coordinates)
void WindowSizes(void* hwnd, int* dw, int* dh, int* ww, int* wh) {
    SDL_Window* w = static_cast<SDL_Window*>(hwnd);
    *dw = *dh = *ww = *wh = 0;
    if (!w) return;
    SDL_Metal_GetDrawableSize(w, dw, dh);
    SDL_GetWindowSize(w, ww, wh);
}

}  // namespace d3d9mtl

// main.cpp: the Metal view made on the main thread right after the window (UIKit/AppKit want that)
extern "C" void D3D9Metal_SetView(void* view) { d3d9mtl::g_view = static_cast<SDL_MetalView>(view); }
