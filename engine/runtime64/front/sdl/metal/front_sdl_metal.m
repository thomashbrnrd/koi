// The desktop front end's window for the Metal backend (macOS): an SDL3 window with a Metal view, and the event loop
// (front.h front_init / front_metal_layer / front_drawable_size / front_run). nvn/metal/device.m sets up the device
// and the layer's format on what this hands it.
#include <SDL3/SDL_metal.h>
#include <stdlib.h>

#include "../front_sdl.h"
#include "../../../nvn/las_compat.h"
#include "../../../rt64.h"

extern const char g_game_title[];  // (the window title, from the generated modules.c)
static SDL_Window *window;
static SDL_MetalView metal_view;

SDL_Window *ui_window(void) { return window; }

void front_init(void) {
    if (window) return;
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, getenv("NX_LAUNCHER") ? "0" : "1");
    settings_load();
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)) FATAL("SDL_Init: %s\n", SDL_GetError());
    int win_w = 1280, win_h = 720;
    if (getenv("NX_WINDOW")) sscanf(getenv("NX_WINDOW"), "%dx%d", &win_w, &win_h);
    SDL_WindowFlags wflags = SDL_WINDOW_METAL | SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY;
    if (getenv("NX_HIDDEN")) wflags |= SDL_WINDOW_HIDDEN;
    {   // scripted test runs open without taking the keyboard focus from whatever the player is doing
        const char *v = getenv("NX_NO_USER_INPUT");
        bool scripted = v ? atoi(v) != 0 : getenv("NX_INPUT") != NULL;
        if (scripted) SDL_SetHint(SDL_HINT_WINDOW_ACTIVATE_WHEN_SHOWN, "0");
    }
    window = SDL_CreateWindow(g_game_title, win_w, win_h, wflags);
    if (!window) FATAL("SDL_CreateWindow: %s\n", SDL_GetError());
    if (g_settings.fullscreen && !getenv("NX_WINDOW") && !getenv("NX_HIDDEN")) SDL_SetWindowFullscreen(window, true);
    metal_view = SDL_Metal_CreateView(window);
}

void *front_metal_layer(void) { return metal_view ? SDL_Metal_GetLayer(metal_view) : NULL; }

void front_drawable_size(int *w, int *h) {
    *w = *h = 0;
    if (window) SDL_GetWindowSizeInPixels(window, w, h);
}

int front_run(void) {
    for (;;) {
        if (rt_reboot_requested()) return rt_reboot_requested();
        SDL_Event e;
        while (SDL_WaitEventTimeout(&e, 16)) {
            if (e.type == SDL_EVENT_QUIT) {
                LOG("window closed\n");
                exit(0);
            }
            if (input_user_blocked(&e)) continue;
            if (menu_handle_event(&e)) continue;
            input_handle_event(&e);
        }
        menu_apply_window_requests(window);
        extern void feedback_ui(void);
        feedback_ui();
    }
}
