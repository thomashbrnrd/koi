// Neutral stand-ins for LAS-only features the NVN / Vulkan backend calls (see las_compat.h).
#include <math.h>

#include "las_compat.h"
#include "texpatch.h"

Settings g_settings = {.aspect = ASPECT_ORIGINAL, .res_mode = RES_MATCH, .upscaler = UPSCALE_BILINEAR, .antialias = AA_OFF};

// (defaults, for a modules.c generated before game.toml had [video]: the generated ones replace these)
__attribute__((weak)) const double g_game_render_scale = 0;
__attribute__((weak)) const char g_game_texture_pack[] = "";
__attribute__((weak)) const int g_game_native_w = 1920, g_game_native_h = 1080;
__attribute__((weak)) const int g_game_scale_min_width = 0;

double nx_render_scale(void) {
    static double v = -100;
    if (v == -100) {
        const char *e = getenv("NX_RENDER_SCALE");
        v = e ? atof(e) : g_game_render_scale;
    }
    return v;
}

void settings_load(void) {
    const char *e;
    if ((e = getenv("NX_FULLSCREEN"))) g_settings.fullscreen = atoi(e) != 0;
    double rs = nx_render_scale();  // (game.toml [video] render_scale)
    g_settings.res_mode = rs >= 1 ? (int)fmin(8, floor(rs + 0.5)) : rs == -2 ? RES_DYNAMIC : RES_MATCH;
    if ((e = getenv("NX_RES"))) g_settings.res_mode = atoi(e);
    if ((e = getenv("NX_AA"))) g_settings.antialias = atoi(e);
}

int plat_written_pages(uint64_t addr, uint64_t size, uint64_t *pages, int max, uint64_t *page) {
    return os_written_pages(addr, size, pages, max, page);  // (GetWriteWatch: os_win.c; os_posix.c: none)
}
void os_log_tee_flush(void);
void plat_terminate(void) { os_log_tee_flush(); os_terminate(0); }
const char *plat_symbol(uint64_t pc, uint64_t *offset) { return rt_host_fn_name(pc, offset); }

// ---- start screen / overlay menu / input (none yet)
void menu_render(void *cmd, uint32_t w, uint32_t h) { (void)cmd; (void)w; (void)h; }
void menu_test_open(void) {}
int rt_reboot_requested(void) { return 0; }
void reboot_test_frame(uint64_t frame) { (void)frame; }
void input_frame(uint64_t frame) { (void)frame; }
void fnprof_frame(uint64_t frame) { (void)frame; }
void warp_frame(uint64_t frame) { (void)frame; }
void save_editor_frame(uint64_t frame) { (void)frame; }
const char *game_level_name(void) { return "-"; }

// ---- Link's Awakening specifics: widescreen tweaks, texture patches, randomizer tints (all off)
void widescreen_frame_end(uint64_t frame) { (void)frame; }
void widescreen_set_factor(float f) { (void)f; }
bool widescreen_allowed(void) { return false; }
void widescreen_present_crop(uint64_t frame, double shape, float *crop, double *vx, double *vy, double *vw, double *vh) {
    (void)frame; (void)shape; (void)vx; (void)vy; (void)vw; (void)vh;
    crop[0] = 0; crop[1] = 0; crop[2] = 1; crop[3] = 1;
}
void widescreen_backdrop_seen(uint64_t hash) { (void)hash; }
void widescreen_scene_ubo(const float *u, uint64_t size) { (void)u; (void)size; }
float widescreen_effect_stretch(uint64_t fs_hash) { (void)fs_hash; return 1.0f; }
bool pot_level_active(void) { return false; }
bool pot_glow_active(void) { return false; }
bool pot_tint(const float *m, float tint[8], uint64_t mesh) { (void)m; (void)tint; (void)mesh; return false; }
bool pot_instance_gold(uint64_t v) { (void)v; return false; }
void pot_gold_tint(float tint[8]) { (void)tint; }
void escape_bottle_tint(int kind, const float *ui, uint32_t ui_size, float tint[8]) { (void)kind; (void)ui; (void)ui_size; (void)tint; }
int texpatch_identify(const NvnTexture *t) { (void)t; return -1; }
void texpatch_apply(int id, uint32_t lv, uint8_t *blocks, uint32_t w, uint32_t h, uint32_t row) {
    (void)id; (void)lv; (void)blocks; (void)w; (void)h; (void)row;
}
uint32_t texpatch_generation(void) { return 0; }
bool texpatch_is_item_cursor(int id) { (void)id; return false; }
int texpatch_bottle_kind(int id) { (void)id; return 0; }
int texpatch_heart_kind(int id) { (void)id; return 0; }
void texpatch_heart_tint(int kind, float tint[8]) { (void)kind; (void)tint; }
bool mirror_draw(bool composite) { (void)composite; return false; }
bool pets_hide_item_cursor(void) { return false; }
volatile int g_debug_frame_request;
