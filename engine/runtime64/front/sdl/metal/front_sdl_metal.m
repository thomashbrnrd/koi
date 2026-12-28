// The desktop front end's window for the Metal backend (macOS): an SDL3 window with a Metal view, and the event loop
// (front.h front_init / front_metal_layer / front_drawable_size / front_run). nvn/metal/device.m sets up the device
// and the layer's format on what this hands it.
#include <SDL3/SDL_metal.h>
#include <IOSurface/IOSurface.h>
#include <Metal/Metal.h>
#include <stdio.h>
#include <stdlib.h>

#include "../front_sdl.h"
#include "../../../nvn/las_compat.h"
#include "../../../rt64.h"

extern const char g_game_title[];  // (the window title, from the generated modules.c)
static SDL_Window *window;
static SDL_MetalView metal_view;

// Started by Koï: no window. The frames go into images shared between processes, and Koï shows them by their number.
// (A layer of ours shown there, CAContext and CALayerHost, stays empty on macOS 27.)
enum { SHARED = 4 };
static struct { IOSurfaceRef surface; id<MTLTexture> texture; } shared[SHARED];

void *front_shared_image(void *device, int w, int h) {
    static int next;
    if (w <= 0 || h <= 0) return NULL;
    for (int i = 0; i < SHARED - 1; i++) {  // (never the last one given: Koï may not show it yet)
        int k = (next + i) % SHARED;
        if (shared[k].surface && IOSurfaceIsInUse(shared[k].surface)) continue;
        if (!shared[k].surface || (int)shared[k].texture.width != w || (int)shared[k].texture.height != h) {
            [shared[k].texture release];
            if (shared[k].surface) CFRelease(shared[k].surface);
            // (IOSurfaceIsGlobal is deprecated: the other way, a Mach port, needs a service of its own)
            shared[k].surface = IOSurfaceCreate((CFDictionaryRef)@{
                (id)kIOSurfaceWidth : @(w), (id)kIOSurfaceHeight : @(h), (id)kIOSurfaceBytesPerElement : @4,
                (id)kIOSurfacePixelFormat : @((uint32_t)'BGRA'), @"IOSurfaceIsGlobal" : @YES});
            MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                         width:w height:h mipmapped:NO];
            d.usage = MTLTextureUsageRenderTarget;
            shared[k].texture = shared[k].surface ? [(id<MTLDevice>)device newTextureWithDescriptor:d iosurface:shared[k].surface plane:0] : nil;
        }
        next = (k + 1) % SHARED;
        return shared[k].texture;
    }
    return NULL;
}

void front_shared_show(void *texture) {
    printf("frame %u\n", IOSurfaceGetID([(id<MTLTexture>)texture iosurface]));
    fflush(stdout);
}

SDL_Window *ui_window(void) { return window; }

void front_init(void) {
    if (window) return;
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    if (front_launched()) SDL_SetHint(SDL_HINT_MAC_BACKGROUND_APP, "1");
    settings_load();
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)) FATAL("SDL_Init: %s\n", SDL_GetError());
    if (front_launched()) {
        front_listen();
        return;
    }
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
    if (front_launched()) front_koi_size(w, h);
    else if (window) SDL_GetWindowSizeInPixels(window, w, h);
}

int front_run(void) {
    for (;;) {
        if (rt_reboot_requested()) return rt_reboot_requested();
        SDL_Event e;
        while (SDL_WaitEventTimeout(&e, 16)) {
            if (e.type == SDL_EVENT_QUIT) {
                LOG("window closed\n");
                extern void audio_end(void);
                audio_end();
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
