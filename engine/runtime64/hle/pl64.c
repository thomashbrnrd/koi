// nn::pl shared system fonts. The Switch's system fonts are not part of the game: each of the six SharedFontTypes gets
// its own font, loaded when the game first asks for that type, the first of:
//  1. NX_FONT=<file> (.ttf / .otf / .ttc face 0 / .bfttf) - the Standard font only
//  2. the console's own font, extracted from the user's firmware dump (tools/unpack/fwfonts.py) into data/fonts/ (or
//     the rundir's fonts/): .bfttf, or .ttf of the same name
//  3. a system font for that language - TrueType outlines only: CFF ones (Noto Sans CJK) crash the game's font
//     engine. Standard: a Japanese gothic like the console's UD Shin Go (Hiragino Sans W4 on macOS, Yu Gothic on
//     Windows), then Arial / DejaVu Sans; Simplified Chinese: Microsoft YaHei, DengXian, SimHei (Japanese fonts lack
//     many simplified characters, and draw the shared ones in Japanese shapes); Traditional Chinese: Microsoft
//     JhengHei; Korean: Malgun Gothic
//  4. the Standard font
// .bfttf is the console's obfuscated TTF: 8-byte header (magic, size) then every u32 XORed with a fixed key.
// .ttc collections get face 0 copied out as a standalone font (the game's font engine wants one sfnt).
#include <stdlib.h>
#include <string.h>

#include "../rt64.h"


typedef struct { uint64_t addr; uint32_t size; } Font;  // (addr: guest)

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
static void put32(uint8_t *p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }

static uint8_t *read_file(const char *path, size_t *len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    *len = (size_t)ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *p = malloc(*len + 4);
    if (fread(p, 1, *len, f) != *len) { free(p); p = NULL; }
    fclose(f);
    return p;
}

// .bfttf -> TTF in place (returns the new length, 0 if it isn't one)
static size_t bfttf_decode(uint8_t *d, size_t len) {
    static const uint32_t KEY = 0x49621806;
    if (len < 12) return 0;
    for (int swap = 0; swap < 2; swap++) {  // the key's byte order differs between descriptions; accept both
        uint32_t k = swap ? __builtin_bswap32(KEY) : KEY;
        uint32_t w0, w1, w2;
        memcpy(&w0, d, 4); memcpy(&w1, d + 4, 4); memcpy(&w2, d + 8, 4);
        uint32_t size = w1 ^ k, ver = w2 ^ k;
        // the firmware's .bfttf stores the length big-endian (the data's words little-endian): 0x001f55fc as bytes
        if (size == 0 || size > len - 8) size = __builtin_bswap32(size);
        if (size == 0 || size > len - 8 || (ver != 0x00000100u && ver != 0x4F54544Fu)) continue;  // sfnt 1.0 / OTTO
        (void)w0;
        for (size_t i = 0; i + 4 <= size; i += 4) {
            uint32_t w;
            memcpy(&w, d + 8 + i, 4);
            w ^= k;
            memcpy(d + i, &w, 4);
        }
        return size;
    }
    return 0;
}

// .ttc -> face 0 as its own sfnt (table data copied, offsets rewritten)
static uint8_t *ttc_face0(const uint8_t *f, size_t len, size_t *out_len) {
    if (len < 16 || memcmp(f, "ttcf", 4)) return NULL;
    uint32_t o = be32(f + 12);
    if (o + 12 > len) return NULL;
    uint32_t nt = (uint32_t)f[o + 4] << 8 | f[o + 5];
    size_t total = 12 + 16 * nt;
    for (uint32_t i = 0; i < nt; i++) total += (be32(f + o + 12 + 16 * i + 12) + 3) & ~3u;
    uint8_t *out = calloc(1, total);
    memcpy(out, f + o, 12);
    size_t pos = 12 + 16 * nt;
    for (uint32_t i = 0; i < nt; i++) {
        const uint8_t *e = f + o + 12 + 16 * i;
        uint32_t off = be32(e + 8), n = be32(e + 12);
        if ((size_t)off + n > len) { free(out); return NULL; }
        memcpy(out + 12 + 16 * i, e, 8);  // tag, checksum
        put32(out + 12 + 16 * i + 8, (uint32_t)pos);
        put32(out + 12 + 16 * i + 12, n);
        memcpy(out + pos, f + off, n);
        pos += (n + 3) & ~3u;
    }
    *out_len = total;
    return out;
}

static int load_one(const char *path, Font *ft) {
    size_t len;
    uint8_t *d = read_file(path, &len);
    if (!d) return 0;
    size_t n = strlen(path);
    if (n > 6 && !strcasecmp(path + n - 6, ".bfttf")) {
        len = bfttf_decode(d, len);
        if (!len) { LOG("[pl] %s: not a valid .bfttf\n", path); free(d); return 0; }
    } else if (len >= 4 && !memcmp(d, "ttcf", 4)) {
        size_t l2;
        uint8_t *f0 = ttc_face0(d, len, &l2);
        free(d);
        if (!f0) { LOG("[pl] %s: bad font collection\n", path); return 0; }
        d = f0;
        len = l2;
    }
    void *p = hle_alloc(len + 16);
    memcpy(p, d, len);
    free(d);
    ft->addr = H2G(p);
    ft->size = (uint32_t)len;
    LOG("[pl] system font %s (%zu bytes)\n", path, len);
    return 1;
}

// SharedFontType: 0 Standard, 1 ChineseSimple, 2 ChineseSimpleExt, 3 ChineseTraditional, 4 Korean, 5 NintendoExt
#define NFONT 6
static const char *const font_kind[NFONT] = {"Standard", "ChineseSimple", "ChineseSimpleExt", "ChineseTraditional",
                                             "Korean", "NintendoExt"};
// the console's file for each type (fwfonts.py names them as the firmware does)
static const char *const font_dump[NFONT] = {"nintendo_udsg-r_std_003", "nintendo_udsg-r_org_zh-cn_003",
                                             "nintendo_udsg-r_ext_zh-cn_003", "nintendo_udjxh-db_zh-tw_003",
                                             "nintendo_udsg-r_ko_003", "nintendo_ext_003"};
static const char *const font_std_sys[] = {
    "/System/Library/Fonts/ヒラギノ角ゴシック W4.ttc", "C:/Windows/Fonts/YuGothR.ttc", "C:/Windows/Fonts/YuGothM.ttc",
    "/System/Library/Fonts/Supplemental/Arial.ttf", "C:/Windows/Fonts/arial.ttf",
    // Linux: DejaVu Sans (Debian / Ubuntu, Arch, Fedora)
    "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf", "/usr/share/fonts/TTF/DejaVuSans.ttf",
    "/usr/share/fonts/dejavu-sans-fonts/DejaVuSans.ttf", NULL};
static const char *const font_zh_cn_sys[] = {"C:/Windows/Fonts/msyh.ttc", "C:/Windows/Fonts/Deng.ttf",
                                             "C:/Windows/Fonts/simhei.ttf", "/System/Library/Fonts/Hiragino Sans GB.ttc", NULL};
static const char *const font_zh_tw_sys[] = {"C:/Windows/Fonts/msjh.ttc", NULL};
static const char *const font_ko_sys[] = {"C:/Windows/Fonts/malgun.ttf", NULL};
static const char *const *const font_sys[NFONT] = {font_std_sys, font_zh_cn_sys, font_zh_cn_sys, font_zh_tw_sys,
                                                   font_ko_sys, NULL};
static Font fonts[NFONT];
static bool font_tried[NFONT];
static OsMutex font_lock = OS_MUTEX_INIT;

static int load_dump(int type, Font *ft) {  // 2: data/fonts (next to data/<title>), the rundir's fonts/
    extern const char *g_game_root;
    char dirs[2][1024];
    snprintf(dirs[0], sizeof dirs[0], "%s/../fonts", g_game_root);
    snprintf(dirs[1], sizeof dirs[1], "fonts");
    static const char *const ext[] = {".bfttf", ".ttf"};
    for (int d = 0; d < 2; d++)
        for (int e = 0; e < 2; e++) {
            char path[1100];
            snprintf(path, sizeof path, "%s/%s%s", dirs[d], font_dump[type], ext[e]);
            if (load_one(path, ft)) return 1;
        }
    return 0;
}

static const Font *font_for(uint64_t type) {
    if (type >= NFONT) type = 0;
    os_mutex_lock(&font_lock);
    if (!font_tried[type]) {
        font_tried[type] = true;
        Font *ft = &fonts[type];
        const char *env = type == 0 ? getenv("NX_FONT") : NULL;
        if (!(env && load_one(env, ft)) && !load_dump((int)type, ft))
            for (const char *const *p = font_sys[type]; p && *p && !ft->addr; p++) load_one(*p, ft);
        if (ft->addr) LOG("[pl]   (shared font %s)\n", font_kind[type]);
        else if (type) LOG("[pl] shared font %s: none of its own, the Standard font stands in\n", font_kind[type]);
    }
    os_mutex_unlock(&font_lock);
    if (fonts[type].addr) return &fonts[type];
    if (type) return font_for(0);
    FATAL("no usable system font substitute\n");
}

HLE_FUNC("_ZN2nn2pl22GetSharedFontLoadStateENS0_14SharedFontTypeE", pl_get_load_state) { c->x[0] = 1; }
HLE_FUNC("_ZN2nn2pl20GetSharedFontAddressENS0_14SharedFontTypeE", pl_get_address) { c->x[0] = font_for(c->x[0])->addr; }
HLE_FUNC("_ZN2nn2pl17GetSharedFontSizeENS0_14SharedFontTypeE", pl_get_size) { c->x[0] = font_for(c->x[0])->size; }

// bool GetSharedFont(int *total, SharedFontData *out, int max, settings::LanguageCode): every font in priority order
// (pl:u GetSharedFontInOrderOfPriority; the order Ryujinx gives, the enum's, whatever the language). SharedFontData
// (the SDK's loop that fills it, Super Mario Party): {u32 type @0, const void *address @8, s64 size @0x10}, 0x18 bytes
HLE_FUNC("_ZN2nn2pl13GetSharedFontEPiPNS0_14SharedFontDataEiNS_8settings12LanguageCodeE", pl_get_shared_font) {
    int max = (int)(int32_t)c->x[2];
    uint8_t *out = c->x[1] ? (uint8_t *)G2H(c->x[1]) : NULL;
    for (int t = 0; t < NFONT && t < max && out; t++) {
        const Font *f = font_for((uint64_t)t);
        if (g_arm32) {  // {u32 type, const void *address, size_t size}
            uint32_t *d = (uint32_t *)out + 3 * t;
            d[0] = (uint32_t)t, d[1] = (uint32_t)f->addr, d[2] = (uint32_t)f->size;
            continue;
        }
        *(uint32_t *)(out + t * 0x18) = (uint32_t)t;
        *(uint64_t *)(out + t * 0x18 + 8) = f->addr;
        *(int64_t *)(out + t * 0x18 + 0x10) = f->size;
    }
    if (c->x[0]) *(int32_t *)G2H(c->x[0]) = NFONT;
    c->x[0] = 1;
}

// the fonts are in place from the start (fonts[] above); VR mode (Labo goggles) never on
HLE_FUNC("_ZN2nn2pl21RequestSharedFontLoadENS0_14SharedFontTypeE", pl_request_font_load) { (void)c; }
HLE_FUNC("_ZN2nn2pl8IsVrModeEv", pl_is_vr_mode) { c->x[0] = 0; }
HLE_FUNC("_ZN2nn2pl11BeginVrModeEv", pl_begin_vr_mode) { (void)c; }
HLE_FUNC("_ZN2nn2pl9EndVrModeEv", pl_end_vr_mode) { (void)c; }
