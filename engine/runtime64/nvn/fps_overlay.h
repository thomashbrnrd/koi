// The frame-rate overlay (F11, or NX_SHOW_FPS=1 from the start; NX_FPS_CORNER picks the corner, NX_FPS_ALPHA the
// panel's opacity, NX_FPS_DETAIL how much it shows - nxhub's settings set these): frames per second, the frame times,
// the resolution the game renders at and its size in the window, a graph of the last frame times and, in detail, the
// CPU, GPU, RAM and VRAM this game takes - drawn into the window over the game's image - never into the game's own
// textures, so F10 snapshots, thumbnails and frame captures don't show it. Shared by the backends: this file measures and lays out the overlay as rectangles in
// window pixels; a backend blends them over the window image in order (Vulkan: exec.c vk_overlay_draw).
#pragma once
#include <stdbool.h>
#include <stdint.h>

enum { FPS_BG, FPS_SHADOW, FPS_TEXT, FPS_DIM, FPS_LINE, FPS_OK, FPS_WARN, FPS_BAD, FPS_NCOLOR };
void fps_overlay_color(uint8_t color, float rgba[4]);  // (straight alpha: the background's is NX_FPS_ALPHA)

typedef struct { int32_t x, y, w, h; uint8_t color; } FpsRect;
#define FPS_MAX_RECTS 4096

void fps_overlay_frame(void);   // (backend_present) a frame was presented
// (backend_present) the game image's size as rendered (its texels: the render scale applied) and as shown in the window
void fps_overlay_res(uint32_t render_w, uint32_t render_h, uint32_t shown_w, uint32_t shown_h);
bool fps_overlay_on(void);
void fps_overlay_toggle(void);  // (input_hotkey, F11)
// The overlay for a window of w x h pixels, in drawing order (later ones blend over earlier ones). Returns the count
// (at most max).
int fps_overlay_rects(uint32_t w, uint32_t h, FpsRect *out, int max);
