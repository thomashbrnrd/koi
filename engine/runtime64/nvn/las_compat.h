// What the NVN / Vulkan backend (copied from runtime/nvn) expects from the LAS runtime, for runtime32: platform
// calls mapped onto os.h, the video settings with their defaults, and LAS-only features (texture patches,
// widescreen, menus, randomizer tweaks) as neutral stubs (las_compat.c).
#pragma once
#include <stdbool.h>
#include <stdint.h>

#include "../kernel64.h"

// ---- platform
#define plat_now_ns() os_now_ns()
int plat_written_pages(uint64_t addr, uint64_t size, uint64_t *pages, int max, uint64_t *page);  // -1: no tracking
void plat_terminate(void);
const char *plat_symbol(uint64_t pc, uint64_t *offset);
extern __thread uint64_t g_blocked_ns;  // time this thread spent blocked in the kernel (kernel32.c)
uint64_t kernel_heap_size(void);        // bytes from HEAP_BASE set by SetHeapSize (kernel32.c)
bool kernel_alias_extent(uint64_t *lo, uint64_t *hi);  // physical memory mapped in the alias region (kernel64.c)

// ---- settings (runtime/settings.h): the video options the backend reads
enum { RES_MATCH = 0, RES_DYNAMIC = 9, RES_Q75 = 10, RES_Q25 = 11, RES_Q50 = 12, RES_1440 = 13 };
enum { UPSCALE_BILINEAR = 0, UPSCALE_METALFX = 1, UPSCALE_FSR1 = 2 };
#define UPSCALE_SHARP UPSCALE_METALFX
enum { AA_OFF = 0, AA_SMAA = 1 };
enum { ASPECT_UNLOCKED = 0, ASPECT_ORIGINAL = 1 };
typedef struct {
    int aspect;
    bool fullscreen;
    int res_mode;
    int upscaler;
    int antialias;
    bool show_fps;
    bool mirror_mode;
} Settings;
extern Settings g_settings;
void settings_load(void);
// The game's output resolution setting (game.toml [video] render_scale, or NX_RENDER_SCALE): 0 off (render targets
// at the size the game makes them), N render height 1080 x N, -1 match the window, -2 dynamic.
double nx_render_scale(void);

// ---- window / UI hooks of LAS's start screen and overlay menu (the SDL ones: front/sdl/front_sdl.h)
void menu_render(void *cmd, uint32_t w, uint32_t h);
int rt_reboot_requested(void);
