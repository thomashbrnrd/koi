// What pipeline/build.py write_modules_c() writes for a game, with no game in it (CMakeLists.txt, Windows)
#include "rt64.h"
const GameModule g_game_modules[1] = {0};
const int g_game_nmodules = 0;
const double g_game_render_scale = 1;
const char g_game_texture_pack[] = "", g_game_default_root[] = "", g_game_save_dir[] = "save", g_game_title[] = "Koi", g_game_display_version[] = "";
const int g_game_native_w = 1920, g_game_native_h = 1080;
const char *const g_hle_active[] = {0};
const char *rt_guest_fn_hash(const char *mangled) { return (void)mangled, NULL; }
