// The engine built once for every game (nx.py nce <title> pack): what modules.c, nce_images.c and embed.S hold of a game
// is read from a folder at start (NX_GAME_PACK), so that preparing a game needs no compiler. pipeline/nce.py write_pack.
// (the runtime declares what is filled here as constants: out of this file's sight, or it would land in read-only memory)
#define g_game_modules const_g_game_modules
#define g_game_nmodules const_g_game_nmodules
#define g_game_default_root const_g_game_default_root
#define g_game_save_dir const_g_game_save_dir
#define g_game_title const_g_game_title
#define g_game_display_version const_g_game_display_version
#define g_game_render_scale const_g_game_render_scale
#define g_game_texture_pack const_g_game_texture_pack
#define g_game_native_w const_g_game_native_w
#define g_game_scale_min_width const_g_game_scale_min_width
#define g_game_native_h const_g_game_native_h
#define g_nce_images const_g_nce_images
#define g_nce_nimages const_g_nce_nimages
#define g_hle_active const_g_hle_active
#ifdef NX_CPU_NCE
#include "../nce.h"
#else
#include "../../rt64.h"
#endif
#undef g_game_modules
#undef g_game_nmodules
#undef g_game_default_root
#undef g_game_save_dir
#undef g_game_title
#undef g_game_display_version
#undef g_game_render_scale
#undef g_game_texture_pack
#undef g_game_native_w
#undef g_game_scale_min_width
#undef g_game_native_h
#undef g_nce_images
#undef g_nce_nimages
#undef g_hle_active

#ifdef _WIN32
#include <windows.h>
#define SYMBOL(name) #name
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#define SYMBOL(name) "_" #name
#endif

#define FILLED(decl, sym) __attribute__((nocommon)) decl __asm__(SYMBOL(sym))  // (nocommon: las_compat.c's weak ones would win)
FILLED(GameModule p_modules[16], g_game_modules);
FILLED(int p_nmodules, g_game_nmodules);
FILLED(char p_root[1024], g_game_default_root);
FILLED(char p_save[1024], g_game_save_dir);
FILLED(char p_title[256], g_game_title);
FILLED(char p_version[64], g_game_display_version);
FILLED(double p_scale, g_game_render_scale) = 1;
FILLED(char p_textures[1024], g_game_texture_pack);
FILLED(int p_min_width, g_game_scale_min_width);
FILLED(int p_native_w, g_game_native_w) = 1920;
FILLED(int p_native_h, g_game_native_h) = 1080;
#ifdef NX_CPU_NCE
FILLED(NceImage p_images[16], g_nce_images);
FILLED(int p_nimages, g_nce_nimages);
#endif
FILLED(const char *p_active[512], g_hle_active);

static struct { char *name, *hash; } hashes[512];
static int nhashes, nactive;

#ifdef NX_CPU_NCE
extern const HleImplEntry g_hle_marked[];  // (generated: every native version of a game's own function)
#endif

const char *rt_guest_fn_hash(const char *mangled) {
    for (int i = 0; i < nhashes; i++)
        if (!strcmp(hashes[i].name, mangled)) return hashes[i].hash;
    return NULL;
}

#ifdef NX_CPU_NCE
static HostFn marked(const char *name) {
    for (const HleImplEntry *e = g_hle_marked; e->name; e++)
        if (!strcmp(e->name, name)) return e->fn;
    FATAL("pack: no native version of %s in this engine: prepare the game again\n", name);
}
#endif

__attribute__((constructor)) static void pack_read(void) {
    const char *dir = getenv("NX_GAME_PACK");
    char path[1200], line[2048], a[1024], b[1024];
    if (!dir) FATAL("NX_GAME_PACK: the folder of a prepared game\n");
    snprintf(path, sizeof path, "%s/game.txt", dir);
    FILE *f = fopen(path, "r");
    if (!f) FATAL("pack: cannot read %s\n", path);
#ifdef NX_CPU_NCE
    NceGate *gates = NULL;
    NceImage *img = NULL;
    uint32_t cap = 0;
#else  // the game's code, translated for this processor: a library that calls back into this program
    snprintf(path, sizeof path, "%s/game.dll", dir);
    HMODULE code = LoadLibraryA(path);
    if (!code) FATAL("pack: cannot load %s (%lu)\n", path, GetLastError());
#endif
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\n")] = 0;
        char *v = strchr(line, ' ');
        if (!v) continue;
        *v++ = 0;
        if (!strcmp(line, "title")) snprintf(p_title, sizeof p_title, "%s", v);
        else if (!strcmp(line, "root")) snprintf(p_root, sizeof p_root, "%s", v);
        else if (!strcmp(line, "save")) snprintf(p_save, sizeof p_save, "%s", v);
        else if (!strcmp(line, "version")) snprintf(p_version, sizeof p_version, "%s", v);
        else if (!strcmp(line, "textures")) snprintf(p_textures, sizeof p_textures, "%s", v);
        else if (!strcmp(line, "env") && sscanf(v, "%1023s %1023[^\n]", a, b) == 2) setenv(a, b, 0);
        else if (!strcmp(line, "scale")) p_scale = atof(v);
        else if (!strcmp(line, "min_width")) p_min_width = atoi(v);
        else if (!strcmp(line, "native")) sscanf(v, "%d %d", &p_native_w, &p_native_h);
        else if (!strcmp(line, "hash") && nhashes < 512 && sscanf(v, "%1023s %1023s", a, b) == 2) {
            hashes[nhashes].name = strdup(a);
            hashes[nhashes++].hash = strdup(b);
        } else if (!strcmp(line, "active") && nactive < 511) p_active[nactive++] = strdup(v);
#ifndef NX_CPU_NCE
        else if (!strcmp(line, "module")) {
            unsigned long long base;
            if (p_nmodules == 16 || sscanf(v, "%1023s %llx", a, &base) != 2) FATAL("pack: %s\n", v);
            const void *table[3];
            for (int i = 0; i < 3; i++) {
                snprintf(b, sizeof b, "%.1000s%s", a, (const char *[]){"_fn_addrs", "_fn_ptrs", "_fn_count"}[i]);
                if (!(table[i] = (const void *)GetProcAddress(code, b))) FATAL("pack: no %s in the game's code\n", b);
            }
            p_modules[p_nmodules++] = (GameModule){strdup(a), base, table[0], table[1], table[2]};
        }
#else
        else if (!strcmp(line, "module")) {
            unsigned long long n[10];
            if (p_nimages == 16 || sscanf(v, "%1023s %llx %llx %llx %llx %llx %llx %llx %llx %llx %llx", a, n, n + 1, n + 2,
                       n + 3, n + 4, n + 5, n + 6, n + 7, n + 8, n + 9) < 11) FATAL("pack: %s\n", v);
            snprintf(path, sizeof path, "%s/%s.patched.bin", dir, a);
            int fd = open(path, O_RDONLY);
            struct stat st;
            if (fd < 0 || fstat(fd, &st) || (uint64_t)st.st_size != n[3]) FATAL("pack: %s is missing or cut short\n", path);
            uint8_t *p = mmap(NULL, n[3], PROT_READ, MAP_PRIVATE, fd, 0);
            close(fd);
            if (p == MAP_FAILED) FATAL("pack: cannot map %s\n", path);
            img = &p_images[p_nimages++];
            *img = (NceImage){strdup(a), p, p + n[1], p + n[2], n[1], n[2], n[3], n[4], n[5], n[6], n[7], n[8], n[9], NULL, 0};
            p_modules[p_nmodules++] = (GameModule){img->name, n[0]};
            gates = NULL;
            cap = 0;
        } else if (!strcmp(line, "gate") && img) {
            unsigned ret, orig, kind, arg;
            a[0] = 0;
            if (sscanf(v, "%x %x %u %u %1023s", &ret, &orig, &kind, &arg, a) < 4) FATAL("pack: gate %s\n", v);
            if (img->ngates == cap) img->gates = gates = realloc(gates, (cap = cap ? cap * 2 : 256) * sizeof *gates);
            gates[img->ngates++] = (NceGate){ret, orig, (uint16_t)kind, (uint16_t)arg, a[0] ? strdup(a) : NULL,
                                             kind == NCE_HLE ? marked(a) : NULL};
        }
#endif
    }
    fclose(f);
#ifdef NX_CPU_NCE
    g_nce_from_files = true;
#endif
}
