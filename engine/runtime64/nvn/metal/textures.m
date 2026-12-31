// Metal textures: NVN formats, textures, change-detected uploads from guest memory, views and samplers (the
// counterpart of nvn/vulkan/textures.c; same rules for what is uploaded when and what is scaled).
// Apple GPUs decode BC and ASTC themselves: every NVN format is uploaded as its blocks.
#include "../../front/clock.h"  // (SDL_GetTicksNS etc.: SDL on the desktop, os.h on iOS)
#include <float.h>
#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include "mtl.h"
#include "../../os.h"
#include "../redline.h"

// ================================================================== formats
typedef struct { MTLPixelFormat pf; uint8_t expand_rgb, alpha_one; } MtlFmt;

static MtlFmt fmt_of(uint32_t f) {
    switch (f) {
    case 0x01: return (MtlFmt){MTLPixelFormatR8Unorm};
    case 0x02: return (MtlFmt){MTLPixelFormatR8Snorm};
    case 0x03: return (MtlFmt){MTLPixelFormatR8Uint};
    case 0x04: return (MtlFmt){MTLPixelFormatR8Sint};
    case 0x05: return (MtlFmt){MTLPixelFormatR16Float};
    case 0x06: return (MtlFmt){MTLPixelFormatR16Unorm};
    case 0x07: return (MtlFmt){MTLPixelFormatR16Snorm};
    case 0x08: return (MtlFmt){MTLPixelFormatR16Uint};
    case 0x09: return (MtlFmt){MTLPixelFormatR16Sint};
    case 0x0A: return (MtlFmt){MTLPixelFormatR32Float};
    case 0x0B: return (MtlFmt){MTLPixelFormatR32Uint};
    case 0x0C: return (MtlFmt){MTLPixelFormatR32Sint};
    case 0x0D: return (MtlFmt){MTLPixelFormatRG8Unorm};
    case 0x0E: return (MtlFmt){MTLPixelFormatRG8Snorm};
    case 0x0F: return (MtlFmt){MTLPixelFormatRG8Uint};
    case 0x10: return (MtlFmt){MTLPixelFormatRG8Sint};
    case 0x11: return (MtlFmt){MTLPixelFormatRG16Float};
    case 0x12: return (MtlFmt){MTLPixelFormatRG16Unorm};
    case 0x13: return (MtlFmt){MTLPixelFormatRG16Snorm};
    case 0x14: return (MtlFmt){MTLPixelFormatRG16Uint};
    case 0x15: return (MtlFmt){MTLPixelFormatRG16Sint};
    case 0x16: return (MtlFmt){MTLPixelFormatRG32Float};
    case 0x17: return (MtlFmt){MTLPixelFormatRG32Uint};
    case 0x18: return (MtlFmt){MTLPixelFormatRG32Sint};
    case 0x19: return (MtlFmt){MTLPixelFormatRGBA8Unorm, 1, 1};  // RGB8: expanded on upload
    case 0x25: return (MtlFmt){MTLPixelFormatRGBA8Unorm};
    case 0x26: return (MtlFmt){MTLPixelFormatRGBA8Snorm};
    case 0x27: return (MtlFmt){MTLPixelFormatRGBA8Uint};
    case 0x28: return (MtlFmt){MTLPixelFormatRGBA8Sint};
    case 0x29: return (MtlFmt){MTLPixelFormatRGBA16Float};
    case 0x2A: return (MtlFmt){MTLPixelFormatRGBA16Unorm};
    case 0x2B: return (MtlFmt){MTLPixelFormatRGBA16Snorm};
    case 0x2C: return (MtlFmt){MTLPixelFormatRGBA16Uint};
    case 0x2D: return (MtlFmt){MTLPixelFormatRGBA16Sint};
    case 0x2E: return (MtlFmt){MTLPixelFormatRGBA32Float};
    case 0x2F: return (MtlFmt){MTLPixelFormatRGBA32Uint};
    case 0x30: return (MtlFmt){MTLPixelFormatRGBA32Sint};
    case 0x31: return (MtlFmt){MTLPixelFormatStencil8};
    case 0x32: return (MtlFmt){MTLPixelFormatDepth16Unorm};
    case 0x33: return (MtlFmt){MTLPixelFormatDepth32Float};  // DEPTH24: no 24-bit depth on Apple GPUs
    case 0x34: return (MtlFmt){MTLPixelFormatDepth32Float};
    case 0x35: return (MtlFmt){MTLPixelFormatDepth32Float_Stencil8};
    case 0x36: return (MtlFmt){MTLPixelFormatDepth32Float_Stencil8};
    case 0x37: return (MtlFmt){MTLPixelFormatRGBA8Unorm_sRGB, 0, 1};
    case 0x38: return (MtlFmt){MTLPixelFormatRGBA8Unorm_sRGB};
    case 0x39: return (MtlFmt){MTLPixelFormatABGR4Unorm};
    case 0x3A: return (MtlFmt){MTLPixelFormatB5G6R5Unorm};
    case 0x3B: return (MtlFmt){MTLPixelFormatA1BGR5Unorm};
    case 0x3C: return (MtlFmt){MTLPixelFormatB5G6R5Unorm};
    case 0x3D: return (MtlFmt){MTLPixelFormatRGB10A2Unorm};
    case 0x3E: return (MtlFmt){MTLPixelFormatRGB10A2Uint};
    case 0x3F: return (MtlFmt){MTLPixelFormatRG11B10Float};
    case 0x40: return (MtlFmt){MTLPixelFormatRGB9E5Float};
    case 0x41: case 0x42: return (MtlFmt){MTLPixelFormatBC1_RGBA};
    case 0x43: return (MtlFmt){MTLPixelFormatBC2_RGBA};
    case 0x44: return (MtlFmt){MTLPixelFormatBC3_RGBA};
    case 0x45: case 0x46: return (MtlFmt){MTLPixelFormatBC1_RGBA_sRGB};
    case 0x47: return (MtlFmt){MTLPixelFormatBC2_RGBA_sRGB};
    case 0x48: return (MtlFmt){MTLPixelFormatBC3_RGBA_sRGB};
    case 0x49: return (MtlFmt){MTLPixelFormatBC4_RUnorm};
    case 0x4A: return (MtlFmt){MTLPixelFormatBC4_RSnorm};
    case 0x4B: return (MtlFmt){MTLPixelFormatBC5_RGUnorm};
    case 0x4C: return (MtlFmt){getenv("NX_BC5_UNORM") ? MTLPixelFormatBC5_RGUnorm : MTLPixelFormatBC5_RGSnorm};
    case 0x4D: return (MtlFmt){MTLPixelFormatBC7_RGBAUnorm};
    case 0x4E: return (MtlFmt){MTLPixelFormatBC7_RGBAUnorm_sRGB};
    case 0x4F: return (MtlFmt){MTLPixelFormatBC6H_RGBFloat};
    case 0x50: return (MtlFmt){MTLPixelFormatBC6H_RGBUfloat};
    case 0x6D: return (MtlFmt){MTLPixelFormatRGBA8Unorm, 0, 1};
    case 0x71: return (MtlFmt){MTLPixelFormatRGBA16Float, 0, 1};
    case 0x76: return (MtlFmt){MTLPixelFormatRGBA32Float, 0, 1};
    case 0x79: return (MtlFmt){MTLPixelFormatASTC_4x4_LDR};
    case 0x7A: return (MtlFmt){MTLPixelFormatASTC_5x4_LDR};
    case 0x7B: return (MtlFmt){MTLPixelFormatASTC_5x5_LDR};
    case 0x7C: return (MtlFmt){MTLPixelFormatASTC_6x5_LDR};
    case 0x7D: return (MtlFmt){MTLPixelFormatASTC_6x6_LDR};
    case 0x7E: return (MtlFmt){MTLPixelFormatASTC_8x5_LDR};
    case 0x7F: return (MtlFmt){MTLPixelFormatASTC_8x6_LDR};
    case 0x80: return (MtlFmt){MTLPixelFormatASTC_8x8_LDR};
    case 0x81: return (MtlFmt){MTLPixelFormatASTC_10x5_LDR};
    case 0x82: return (MtlFmt){MTLPixelFormatASTC_10x6_LDR};
    case 0x83: return (MtlFmt){MTLPixelFormatASTC_10x8_LDR};
    case 0x84: return (MtlFmt){MTLPixelFormatASTC_10x10_LDR};
    case 0x85: return (MtlFmt){MTLPixelFormatASTC_12x10_LDR};
    case 0x86: return (MtlFmt){MTLPixelFormatASTC_12x12_LDR};
    case 0x87: return (MtlFmt){MTLPixelFormatASTC_4x4_sRGB};
    case 0x88: return (MtlFmt){MTLPixelFormatASTC_5x4_sRGB};
    case 0x89: return (MtlFmt){MTLPixelFormatASTC_5x5_sRGB};
    case 0x8A: return (MtlFmt){MTLPixelFormatASTC_6x5_sRGB};
    case 0x8B: return (MtlFmt){MTLPixelFormatASTC_6x6_sRGB};
    case 0x8C: return (MtlFmt){MTLPixelFormatASTC_8x5_sRGB};
    case 0x8D: return (MtlFmt){MTLPixelFormatASTC_8x6_sRGB};
    case 0x8E: return (MtlFmt){MTLPixelFormatASTC_8x8_sRGB};
    case 0x8F: return (MtlFmt){MTLPixelFormatASTC_10x5_sRGB};
    case 0x90: return (MtlFmt){MTLPixelFormatASTC_10x6_sRGB};
    case 0x91: return (MtlFmt){MTLPixelFormatASTC_10x8_sRGB};
    case 0x92: return (MtlFmt){MTLPixelFormatASTC_10x10_sRGB};
    case 0x93: return (MtlFmt){MTLPixelFormatASTC_12x10_sRGB};
    case 0x94: return (MtlFmt){MTLPixelFormatASTC_12x12_sRGB};
    case 0x95: return (MtlFmt){MTLPixelFormatB5G6R5Unorm};
    case 0x96: return (MtlFmt){MTLPixelFormatBGR5A1Unorm, 0, 1};
    case 0x97: return (MtlFmt){MTLPixelFormatBGR5A1Unorm};
    case 0x98: return (MtlFmt){MTLPixelFormatA1BGR5Unorm};
    case 0x99: return (MtlFmt){MTLPixelFormatBGRA8Unorm, 0, 1};
    case 0x9A: return (MtlFmt){MTLPixelFormatBGRA8Unorm};
    case 0x9B: return (MtlFmt){MTLPixelFormatBGRA8Unorm_sRGB, 0, 1};
    case 0x9C: return (MtlFmt){MTLPixelFormatBGRA8Unorm_sRGB};
    default: return (MtlFmt){MTLPixelFormatRGBA8Unorm};
    }
}

bool renderer_format_is_depth(uint32_t f) { return f >= 0x31 && f <= 0x36; }
bool renderer_format_has_stencil(uint32_t f) { return f == 0x31 || f == 0x35 || f == 0x36; }
MTLPixelFormat mtl_format(uint32_t f) { return fmt_of(f).pf; }
bool mtl_format_alpha_one(uint32_t f) { return fmt_of(f).alpha_one; }
bool renderer_format_alpha_one(uint32_t f) { return fmt_of(f).alpha_one; }

// ================================================================== output resolution / per-frame clears
// The rules of nvn/vulkan/textures.c (see the comments there).
static float g_rs_x = 1, g_rs_y = 1;
void renderer_get_scale(float *sx, float *sy) { *sx = g_rs_x; *sy = g_rs_y; }
void renderer_set_scale(float sx, float sy) { g_rs_x = sx; g_rs_y = sy; }
uint64_t renderer_present_count(void);

static bool scaling_on(void) { return nx_render_scale() != 0 && !getenv("NX_NO_SCALE"); }

static bool tex_screen_shaped(const NvnTexture *t) {
    if ((t->target != 1 && t->target != 4) || t->samples > 1 || t->width < 32 || t->height < 16) return false;
    float a = (float)t->width / (float)t->height;
    return a > 1.74f && a < 1.81f;
}
static bool tex_scalable(const NvnTexture *t) { return scaling_on() && tex_screen_shaped(t) && (t->flags & 8); }

static void create_texture(NvnTexture *t, TexBackend *b);
static void destroy_texture(TexBackend *b);
static void rt_promote(NvnTexture *t, TexBackend *b) {
    if (b->scalable || b->uploaded || !scaling_on() || !tex_screen_shaped(t)) return;
    b->scalable = true;
    destroy_texture(b);
    create_texture(t, b);
    static int n;
    if (n++ < 16) LOG("[scale] render target %ux%u fmt %#x flags %#x scaled on first use\n", t->width, t->height, t->format, t->flags);
}

bool renderer_texture_first_write(NvnTexture *t) {
    TexBackend *b = t ? (TexBackend *)t->backend : NULL;
    uint64_t total_frames = renderer_present_count();
    if (!b || !b->presented || (b->sx == b->sy) || b->touched_frame == total_frames + 1) return false;
    b->touched_frame = total_frames + 1;
    return true;
}

static uint32_t g_level_gen = 1;
bool renderer_texture_frame_fresh(NvnTexture *t) {
    static int on = -1;
    if (on < 0) on = getenv("NX_NO_FRAME_CLEAR") == NULL;
    TexBackend *b = t ? (TexBackend *)t->backend : NULL;
    uint64_t total_frames = renderer_present_count();
    if (!on || !b || !b->scalable || b->frame_cleared == total_frames + 1) return false;
    b->frame_cleared = total_frames + 1;
    return true;
}
bool renderer_texture_level_fresh(NvnTexture *t) {
    TexBackend *b = t ? (TexBackend *)t->backend : NULL;
    static int keep = -1;
    if (keep < 0) keep = getenv("NX_KEEP_TARGETS") != NULL;
    if (!b || keep || b->level_gen == g_level_gen) return false;
    if (!b->scalable) { b->level_gen = g_level_gen; return false; }
    bool fresh = b->level_gen != 0;
    b->level_gen = g_level_gen;
    return fresh;
}
void renderer_texture_mark_presented(NvnTexture *t) {
    TexBackend *b = t ? (TexBackend *)t->backend : NULL;
    if (b) b->presented = true;
}
bool renderer_texture_presented(NvnTexture *t) {
    TexBackend *b = t ? (TexBackend *)t->backend : NULL;
    return b && b->presented;
}
void renderer_texture_scale(NvnTexture *t, float *sx, float *sy) {
    TexBackend *b = t ? (TexBackend *)t->backend : NULL;
    if (b && b->scalable) { *sx = b->sx; *sy = b->sy; }
    else { *sx = 1; *sy = 1; }
}

// ================================================================== textures
// Textures and views released by the game are kept until the submissions that may use them have completed.
typedef struct { id obj; uint64_t seq; } Dead;
static Dead *dead;
static int ndead, cap_dead;
static pthread_mutex_t dead_lock = PTHREAD_MUTEX_INITIALIZER;
static void views_forget(TexBackend *b);

static void defer_release(id o) {  // (o: retained, released once the pending submission is done)
    if (!o) return;
    pthread_mutex_lock(&dead_lock);
    if (ndead == cap_dead) { cap_dead = cap_dead ? cap_dead * 2 : 256; dead = realloc(dead, cap_dead * sizeof *dead); }
    dead[ndead++] = (Dead){o, mtl_pending_seq()};
    pthread_mutex_unlock(&dead_lock);
}
void mtl_collect_dead(void) {
    uint64_t done = mtl_completed_seq();
    pthread_mutex_lock(&dead_lock);
    int k = 0;
    for (int i = 0; i < ndead; i++) {
        if (dead[i].seq > done) { dead[k++] = dead[i]; continue; }
        [dead[i].obj release];
    }
    ndead = k;
    pthread_mutex_unlock(&dead_lock);
}

static uint32_t max_levels(uint32_t w, uint32_t h, uint32_t d) {
    uint32_t m = 1, sz = w > h ? w : h;
    if (d > sz) sz = d;
    while (sz > 1) { sz >>= 1; m++; }
    return m;
}

// (NVN swizzle and MTLTextureSwizzle: 0 zero, 1 one, 2..5 red to alpha; all zeroes: never set)
static bool channels_moved(int r, int g, int b, int a) { return (r > 1 && r != 2) || (g > 1 && g != 3) || (b > 1 && b != 4) || (a > 1 && a != 5); }

// Allowed without MTLTextureUsagePixelFormatView
bool mtl_same_but_srgb(MTLPixelFormat a, MTLPixelFormat b) {
    if (a > b) { MTLPixelFormat c = a; a = b; b = c; }
    return a == b || (b == a + 1 && (a == MTLPixelFormatRGBA8Unorm || a == MTLPixelFormatBGRA8Unorm));
}

// The screen-sized targets a game reads as another format or with their channels moved, by shape (create_texture): learnt at
// the first such view, for the targets made later; the target itself is made again before it is next drawn to.
static bool viewed_shape(const TexBackend *b, bool add) {
    static struct { uint32_t w, h; int format; } seen[64];
    static int n;
    for (int i = 0; i < n; i++)
        if (seen[i].w == b->game_w && seen[i].h == b->game_h && seen[i].format == b->game_format) return true;
    if (add && n < 64) seen[n].w = b->game_w, seen[n].h = b->game_h, seen[n++].format = b->game_format;
    return false;
}
static void view_promote(NvnTexture *t, TexBackend *b) {
    if (!b->viewed_frame || b->viewed_frame == renderer_present_count() + 1) return;
    b->viewed_frame = 0;
    destroy_texture(b);
    create_texture(t, b);
}

static void create_texture(NvnTexture *t, TexBackend *b) {
    MtlFmt mf = fmt_of(t->format);
    b->game_w = t->width; b->game_h = t->height; b->game_format = (int)t->format;
    b->sx = b->scalable ? g_rs_x : 1;
    b->sy = b->scalable ? g_rs_y : 1;
    uint32_t tw = t->width ? t->width : 1, th = t->height ? t->height : 1;
    if (b->scalable) {
        tw = (uint32_t)lroundf(tw * b->sx); th = (uint32_t)lroundf(th * b->sy);
        if (tw < 1) tw = 1;
        if (th < 1) th = 1;
    }
    MTLTextureType type = MTLTextureType2D;
    uint32_t layers = 1, depth = 1;
    switch (t->target) {
    // 1D (array) textures are one-row 2D (array) textures: the translated shaders sample them as 2D (Ryujinx)
    case 0: th = 1; break;
    case 2: type = MTLTextureType3D; depth = t->depth ? t->depth : 1; break;
    case 3: layers = t->height ? t->height : 1; th = 1; type = MTLTextureType2DArray; break;
    case 4: case 6: layers = t->depth ? t->depth : 1; type = MTLTextureType2DArray; break;
    case 8: layers = 6; type = MTLTextureTypeCube; break;
    case 9: layers = t->depth ? t->depth : 6; type = MTLTextureTypeCubeArray; break;
    default: break;
    }
    if (type == MTLTextureTypeCube && tw != th) type = MTLTextureType2DArray;
    if (type == MTLTextureTypeCubeArray && (tw != th || layers % 6)) type = MTLTextureType2DArray;
    uint32_t levels = t->levels ? t->levels : 1, m = max_levels(tw, th, depth);
    if (levels > m) levels = m;
    uint32_t samples = t->samples > 1 ? t->samples : 1;
    if (samples > 1) { levels = 1; type = layers > 1 ? MTLTextureType2DMultisampleArray : MTLTextureType2DMultisample; }
    MTLTextureDescriptor *d = [[MTLTextureDescriptor alloc] init];
    d.textureType = type;
    d.pixelFormat = mf.pf;
    d.width = tw;
    d.height = th;
    d.depth = depth;
    d.arrayLength = type == MTLTextureTypeCube ? 1 : type == MTLTextureTypeCubeArray ? layers / 6 : layers;
    d.mipmapLevelCount = levels;
    d.sampleCount = samples;
    d.storageMode = MTLStorageModePrivate;
    bool depthfmt = renderer_format_is_depth(t->format);
    bool compressed = t->layout.fmt && t->layout.fmt->bw > 1;
    d.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
    if (!compressed) d.usage |= MTLTextureUsageRenderTarget;
    // Screen-sized targets do without: the GPU may then compress them (Mario Kart, saturated: 35-46 fps to 50-60; Zelda: a
    // third less GPU time). Not those read as another format or with their channels moved: compressed, a small one (Mario
    // Kart's title: the text mask) came out white.
    if (b->scalable && !compressed && !channels_moved(t->swizzle[0], t->swizzle[1], t->swizzle[2], t->swizzle[3]) && !viewed_shape(b, false))
        d.usage &= ~MTLTextureUsagePixelFormatView;
    b->tex = [g_mtl.dev newTextureWithDescriptor:d];
    if (!b->tex) {
        redline("texture creation failed (RGBA8 instead)", "nvn fmt %#x %ux%ux%u target %u", t->format, t->width, t->height, t->depth, t->target);
        LOG("[mtl] texture creation failed: nvn fmt %#x %ux%ux%u target %u: RGBA8 instead\n", t->format, t->width, t->height,
            t->depth, t->target);
        d.pixelFormat = MTLPixelFormatRGBA8Unorm;
        d.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget | MTLTextureUsagePixelFormatView;
        b->tex = [g_mtl.dev newTextureWithDescriptor:d];
        depthfmt = false;
    }
    [d release];
    b->format = b->tex.pixelFormat;
    b->base_type = b->tex.textureType;
    b->width = tw; b->height = th; b->depth = depth; b->layers = layers; b->levels = levels; b->samples = samples;
    b->is_depth = depthfmt && t->format != 0x31;
    b->has_stencil = depthfmt && renderer_format_has_stencil(t->format);
    b->expand_rgb = mf.expand_rgb;
}

static void destroy_texture(TexBackend *b) {
    mtl_clear_forget(b);
    views_forget(b);
    defer_release(b->tex);  // (never the same texture twice)
    b->tex = nil;
}

// Live game textures: an in-place reboot destroys them all.
static NvnTexture **g_live;
static int g_nlive, g_cap_live;
static void live_add(NvnTexture *t, TexBackend *b) {
    if (g_nlive == g_cap_live) { g_cap_live = g_cap_live ? g_cap_live * 2 : 1024; g_live = realloc(g_live, g_cap_live * sizeof *g_live); }
    g_live[g_nlive++] = t;
    b->reg = g_nlive;
}
static void live_remove(TexBackend *b) {
    if (!b->reg) return;
    NvnTexture *last = g_live[--g_nlive];
    g_live[b->reg - 1] = last;
    if (last->backend) ((TexBackend *)last->backend)->reg = b->reg;
    b->reg = 0;
}

static TexBackend *tex_backend(NvnTexture *t) {
    TexBackend *b = t->backend;
    if (b) {
        if (b->scalable && (b->sx != g_rs_x || b->sy != g_rs_y)) {  // output resolution changed: reallocate
            destroy_texture(b);
            create_texture(t, b);
        }
        return b;
    }
    mtl_collect_dead();
    b = calloc(1, sizeof *b);
    b->scalable = tex_scalable(t);
    create_texture(t, b);
    t->backend = b;
    live_add(t, b);
    return b;
}

void backend_texture_destroyed(NvnTexture *t) {
    TexBackend *b = t->backend;
    if (b) {
        live_remove(b);
        destroy_texture(b);
        free(b->pending_rgba);
        free(b);
    }
    t->backend = NULL;
}

void backend_textures_trim(void) {}  // (no storage sync here: nothing shares a storage's image yet)

void mtl_textures_reset(void) {
    int n = g_nlive;
    while (g_nlive > 0) backend_texture_destroyed(g_live[g_nlive - 1]);
    mtl_collect_dead();
    LOG("[mtl] reboot: %d textures released\n", n);
}

// ================================================================== uploads (the change detection of the Vulkan backend)
static uint64_t full_hash_budget, full_hash_budget_frame;

static uint64_t hash_full(const uint8_t *p, uint64_t n) {
    uint64_t h0 = 0x9E3779B97F4A7C15ull ^ n, h1 = 0xC2B2AE3D27D4EB4Full, h2 = 0x165667B19E3779F9ull, h3 = 0x27D4EB2F165667C5ull;
    uint64_t i = 0;
    for (; i + 32 <= n; i += 32) {
        uint64_t v[4];
        memcpy(v, p + i, 32);
        h0 = (h0 ^ v[0]) * 0x100000001B3ull; h0 ^= h0 >> 29;
        h1 = (h1 ^ v[1]) * 0x100000001B3ull; h1 ^= h1 >> 29;
        h2 = (h2 ^ v[2]) * 0x100000001B3ull; h2 ^= h2 >> 29;
        h3 = (h3 ^ v[3]) * 0x100000001B3ull; h3 ^= h3 >> 29;
    }
    uint64_t h = h0 ^ (h1 * 0x9E3779B97F4A7C15ull) ^ (h2 * 0xC2B2AE3D27D4EB4Full) ^ (h3 * 0x165667B19E3779F9ull);
    for (; i < n; i++) h = (h ^ p[i]) * 0x100000001B3ull;
    return h ^ (h >> 31);
}

static uint64_t fnv_sample(const uint8_t *p, uint64_t n) {
    uint64_t h = 1469598103934665603ull;
    uint64_t step = n > 4096 ? n / 4096 : 1;
    for (uint64_t i = 0; i < n; i += step) { h ^= p[i]; h *= 1099511628211ull; }
    return h ^ n;
}

static uint32_t level_w(const TexBackend *b, uint32_t lv) { uint32_t v = b->width >> lv; return v ? v : 1; }
static uint32_t level_h(const TexBackend *b, uint32_t lv) { uint32_t v = b->height >> lv; return v ? v : 1; }

// a buffer -> texture copy into level lv, slice (layer or, for 3D, the first depth plane) z
static void blit_upload(TexBackend *b, MtlSpan s, uint32_t row, uint32_t img, uint32_t lv, uint32_t slice,
                        uint32_t x, uint32_t y, uint32_t z, uint32_t w, uint32_t h, uint32_t d) {
    extern uint64_t mtl_stat_tex_bytes;
    mtl_stat_tex_bytes += (uint64_t)img * d;
    id<MTLBlitCommandEncoder> e = [mtl_upload_cmd() blitCommandEncoder];
    MTLBlitOption opt = b->format == MTLPixelFormatDepth32Float_Stencil8 ? MTLBlitOptionDepthFromDepthStencil : MTLBlitOptionNone;
    [e copyFromBuffer:s.buf sourceOffset:s.off sourceBytesPerRow:row sourceBytesPerImage:img sourceSize:MTLSizeMake(w, h, d)
            toTexture:b->tex destinationSlice:slice destinationLevel:lv destinationOrigin:MTLOriginMake(x, y, z) options:opt];
    [e endEncoding];
}

// ---- block-linear -> linear on the GPU: one thread per 16-byte sector of a GOB, reading guest memory in place (a no-copy
// buffer) into upload memory, then copied into the texture like a CPU upload. The kernel is d2r-mobile's
// (dm/gfx/tex/nvn_deswizzle_gpu.m, MIT, (c) 2026 jhaizhou); the geometry is tegra.c's copy_surface.
static const char *const DESWZ_MSL =
    "#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "struct P { ulong src_off, dst_off, base, pitch; uint row_bytes, rows, slices, th, td; };\n"
    "kernel void deswz(device const uchar *src [[buffer(0)]], device uchar *dst [[buffer(1)]], constant P& p [[buffer(2)]], uint3 id [[thread_position_in_grid]]) {\n"
    " uint bh = 1u << p.th, bd = 1u << p.td, gobs_x = (p.row_bytes + 63u) >> 6, blocks_y = (p.rows + (8u * bh) - 1u) >> (3u + p.th);\n"
    " uint tid = id.x & 31u, gob_x = id.x >> 5, gob_y = id.y, z = id.z; uint xseg = ((tid >> 4) << 1) | ((tid >> 1) & 1u), y = (gob_y << 3) | (((tid >> 2) & 3u) << 1) | (tid & 1u), x = (gob_x << 6) | (xseg << 4);\n"
    " if (x >= p.row_bytes || y >= p.rows || z >= p.slices) return;\n"
    " uint n = min(16u, p.row_bytes - x); ulong block = 512ul * bh * bd; ulong gob_in_block = ((ulong)(z & (bd - 1u)) << p.th) + (gob_y & (bh - 1u)); ulong so = p.src_off + p.base + ((ulong)(z >> p.td) * gobs_x * blocks_y + (gob_y >> p.th) * gobs_x + gob_x) * block + gob_in_block * 512ul + (ulong)tid * 16ul; ulong doff = p.dst_off + ((ulong)z * p.rows + y) * p.pitch + x;\n"
    " if (n == 16u && ((so | doff) & 15ul) == 0ul) *(device uint4 *)(dst + doff) = *(device const uint4 *)(src + so);\n"
    " else for (uint i = 0; i < n; i++) dst[doff + i] = src[so + i];\n"
    "}\n";
static id<MTLComputePipelineState> deswz_pipe;
static int deswz_state;  // 0 untried, 1 ready, -1 off (NX_GPU_DESWIZZLE=0, or it failed)
static uint64_t stat_deswz_gpu_bytes;
static bool deswz_ready(void) {
    if (deswz_state) return deswz_state > 0;
    deswz_state = -1;
    const char *e = getenv("NX_GPU_DESWIZZLE");
    if (e && !atoi(e)) return false;
    NSError *err = nil;
    id<MTLLibrary> lib = [g_mtl.dev newLibraryWithSource:@(DESWZ_MSL) options:nil error:&err];
    id<MTLFunction> f = [lib newFunctionWithName:@"deswz"];
    deswz_pipe = f ? [g_mtl.dev newComputePipelineStateWithFunction:f error:&err] : nil;
    [f release];
    [lib release];
    if (!deswz_pipe) LOG("[tex] GPU deswizzle unavailable (%s): on the CPU\n", err ? [[err localizedDescription] UTF8String] : "?");
    else deswz_state = 1;
    return deswz_state > 0;
}
// Encode one level / layer's deswizzle from guest memory at src into dst (pitch: row bytes). false: not here (CPU).
static bool deswz_gpu(uint64_t src, uint64_t src_size, MtlSpan dst, uint32_t row_bytes, uint32_t rows, uint32_t slices, uint32_t th, uint32_t td) {
    if (!deswz_ready() || (dst.off & 15)) return false;
    uint64_t soff = 0;
    id<MTLBuffer> sb = mtl_guest_read(src & ~15ull, src_size + (src & 15), &soff);
    if (!sb) return false;
    struct { uint64_t src_off, dst_off, base, pitch; uint32_t row_bytes, rows, slices, th, td; } p = {
        soff + (src & 15), dst.off, 0, row_bytes, row_bytes, rows, slices, th, td};
    id<MTLComputeCommandEncoder> e = [mtl_upload_cmd() computeCommandEncoder];
    [e setComputePipelineState:deswz_pipe];
    [e setBuffer:sb offset:0 atIndex:0];
    [e setBuffer:dst.buf offset:0 atIndex:1];
    [e setBytes:&p length:sizeof p atIndex:2];
    [e dispatchThreadgroups:MTLSizeMake((row_bytes + 63) >> 6, (rows + 7) >> 3, slices) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
    [e endEncoding];
    stat_deswz_gpu_bytes += (uint64_t)row_bytes * rows * slices;
    return true;
}

static pthread_mutex_t pending_lock = PTHREAD_MUTEX_INITIALIZER;
static void upload_pending(TexBackend *b) {
    pthread_mutex_lock(&pending_lock);
    void *px = b->pending_rgba;
    uint32_t w = b->pending_w, h = b->pending_h, stride = b->pending_stride;
    b->pending_rgba = NULL;
    pthread_mutex_unlock(&pending_lock);
    if (!px) return;
    if (w > b->width) w = b->width;
    if (h > b->height) h = b->height;
    MtlSpan s = mtl_transient_copy(px, (uint64_t)stride * h, 16);
    free(px);
    blit_upload(b, s, stride, stride * h, 0, 0, 0, 0, 0, w, h, 1);
}

static void upload_texture(NvnTexture *t, TexBackend *b) {
    if (!t->addr || t->target == 10) return;
    uint64_t frame = mtl_frame_counter();
    if (b->uploaded && b->checked_frame == frame) return;
    if (b->uploaded && !b->dynamic && !b->wt_stamp && ((frame + ((uintptr_t)b >> 6)) & 7)) return;  // (untracked: every 8th)
    const FormatInfo *fi = t->layout.fmt;
    if (!fi || !fi->bpb) return;
    uint64_t total = tegra_total_size(&t->layout);
    // texels live in the guest heaps or in the alias region (rt64.h); anything else is not CPU texture data
    bool in_heaps = t->addr >= HLE_HEAP && t->addr + total <= GUEST_HI;
    bool in_alias = t->addr >= ALIAS_BASE && t->addr + total <= ALIAS_BASE + ALIAS_SIZE;
    if (!in_heaps && !in_alias) {
        redline("texture storage outside the heaps (not uploaded)", "%ux%u fmt %#x at %llx", t->width, t->height, t->format, (unsigned long long)t->addr);
        static int nlog;
        if (nlog++ < 4)
            LOG("[tex] not uploading %ux%u fmt %#x: storage %llx (%llu bytes) is outside the heaps\n", t->width, t->height,
                t->format, (unsigned long long)t->addr, (unsigned long long)total);
        return;
    }
    b->checked_frame = frame;
    if (t->flags & 0x10) b->dynamic = true;
    // Page write tracking (os_wtrack_*): pages not written since the contents were read need no look at all. The
    // pages are protected before the generation is taken, so a write the read below misses still faults after it.
    bool track = !b->wt_off && in_heaps;
    if (track && b->uploaded && b->wt_stamp && !os_wtrack_since(t->addr, total, b->wt_stamp)) return;
    uint64_t stamp = 0;
    if (track) { os_wtrack_protect(t->addr, total); stamp = os_wtrack_now(); }
    bool was_tracked = b->wt_stamp != 0;
    b->wt_stamp = stamp;
    if (full_hash_budget_frame != frame) { full_hash_budget_frame = frame; full_hash_budget = 4 << 20; }
    const uint8_t *mem = (const uint8_t *)GP(t->addr);
    bool full = b->dynamic || !b->uploaded || was_tracked;
    bool periodic = frame - b->full_frame >= 120 && full_hash_budget >= total;  // (safety net: a full hash now and then)
    if (!full && periodic) { full = true; full_hash_budget -= total; }
    if (!full) {
        uint64_t sh = fnv_sample(mem, total);
        if (sh == b->sample_hash) return;
    }
    // (first upload of a tracked texture: no hash - a later write is what tells it changed, not its contents)
    uint64_t h = track && !b->uploaded ? 0 : hash_full(mem, total);
    b->full_frame = frame;
    b->sample_hash = fnv_sample(mem, total);
    if (was_tracked && b->uploaded) {  // (written: new contents, or the same written again / a neighbour's write)
        bool same = h == b->data_hash;
        b->wt_same = same ? b->wt_same + 1 : 0;
        b->wt_changed = same ? 0 : b->wt_changed + 1;
        if (b->wt_same > 8 || b->wt_changed > 8) {  // (faults each frame for nothing: back to looking every frame)
            b->wt_off = true;
            b->wt_stamp = 0;
        }
    }
    if (b->uploaded && h == b->data_hash) return;
    if (b->uploaded && h != b->data_hash) b->dynamic = true;
    b->data_hash = h;
    b->uploaded = true;
    if (b->format != fmt_of(t->format).pf) return;  // (a fallback texture: nothing sensible to copy)
    if (b->is_depth && b->has_stencil) return;      // (packed depth / stencil: no CPU layout)
    uint32_t layers = t->layout.layers ? t->layout.layers : 1;
    if (layers > b->layers && b->depth == 1) layers = b->layers;
    uint64_t layer_size = tegra_layer_size(&t->layout);
    // pitch-linear rows: NVN_TEXTURE_FLAGS_LINEAR (0x10) or LINEAR_RENDER_TARGET (0x40) - BotW streams each terrain
    // tile's heights and materials as 0x40 textures (stride = a row) and stamps them into its terrain arrays: read as
    // block-linear, every tile came out as stripes, the ground under the water drawn as if see-through
    bool linear = (t->flags & 0x50) != 0;
    uint32_t levels = t->layout.levels < b->levels ? t->layout.levels : b->levels;
    for (uint32_t layer = 0; layer < layers; layer++) {
        for (uint32_t lv = 0; lv < levels; lv++) {
            LevelLayout l = tegra_level(&t->layout, lv);
            uint32_t row = l.wb * fi->bpb;
            uint64_t sz = (uint64_t)row * l.hb * l.d;
            bool expand = b->expand_rgb && fi->bpb == 3;
            uint32_t out_row = expand ? l.wb * 4 : row;
            MtlSpan s = mtl_transient((uint64_t)out_row * l.hb * l.d, 16);
            uint64_t src_addr = t->addr + layer * layer_size + l.offset;
            bool gpu = !linear && !expand && sz >= 16384 &&
                       deswz_gpu(src_addr, total - layer * layer_size - l.offset, s, row, l.hb, l.d, l.block_height_log2, l.block_depth_log2);
            uint8_t *lin = expand ? malloc(sz) : s.ptr;
            const uint8_t *src = (const uint8_t *)GP(src_addr);
            if (gpu) {
            } else if (linear) {
                for (uint32_t y = 0; y < l.hb; y++) memcpy(lin + (uint64_t)y * row, src + (uint64_t)y * t->stride, row);
            } else {
                tegra_deswizzle(src, lin, l.wb, l.hb, l.d, fi->bpb, l.block_height_log2, l.block_depth_log2);
            }
            if (expand) {  // RGB8 -> RGBA8
                uint8_t *o = s.ptr;
                uint64_t n = (uint64_t)l.wb * l.hb * l.d;
                for (uint64_t i = 0; i < n; i++) { o[i * 4] = lin[i * 3]; o[i * 4 + 1] = lin[i * 3 + 1]; o[i * 4 + 2] = lin[i * 3 + 2]; o[i * 4 + 3] = 255; }
                free(lin);
            }
            // the copy stays inside the texture's level: a texture allocated at the internal resolution can still be
            // filled from the CPU (the Vulkan backend's save-slot screenshots)
            uint32_t w = l.w, hh = l.h;
            if (w > level_w(b, lv)) w = level_w(b, lv);
            if (hh > level_h(b, lv)) hh = level_h(b, lv);
            if (fi->bw > 1) {  // (compressed: whole blocks; the edge ones may reach past a level smaller than a block)
                w = ((w + fi->bw - 1) / fi->bw) * fi->bw;
                hh = ((hh + fi->bh - 1) / fi->bh) * fi->bh;
                if (w > level_w(b, lv) && level_w(b, lv) < fi->bw) w = level_w(b, lv);
                if (hh > level_h(b, lv) && level_h(b, lv) < fi->bh) hh = level_h(b, lv);
            }
            bool is3d = b->base_type == MTLTextureType3D;
            uint32_t slice = is3d ? 0 : layer;
            if (b->base_type == MTLTextureTypeCube || b->base_type == MTLTextureTypeCubeArray) slice = layer;
            blit_upload(b, s, out_row, out_row * l.hb, lv, slice, 0, 0, 0, w, hh, is3d ? l.d : 1);
        }
    }
}

// A pitch-linear target the CPU can access starts from its storage (exec.m linear_rt_writeback keeps it up to date): BotW
// makes its terrain tiles again and redraws only a strip of them, the rest came back zero (no grass around the player).
static void linear_target_from_storage(NvnTexture *t, TexBackend *b) {
    if (b->gpu_owned || b->uploaded || !t->pool) return;
    // (New Super Mario Bros. U draws its animated tiles over an atlas read from the disc: its bridges were see-through)
    if (nvn_pool_prefilled(t->pool) && t->addr && !b->is_depth && b->samples <= 1 && !b->scalable && !(scaling_on() && tex_screen_shaped(t))) {
        upload_texture(t, b);
        return;
    }
    if (!(t->flags & 0x40) || (t->pool->flags & 1) || !(t->pool->flags & 6)) return;
    b->wt_off = true;  // (its pages stay writable: the GPU's copies into write-protected ones were lost)
    upload_texture(t, b);
}
TexBackend *mtl_tex(NvnTexture *t, bool for_render) {
    if (g_fc_on) fc_tex_use(t, for_render, t->backend && ((TexBackend *)t->backend)->gpu_owned);
    else if (g_fc_replay) fc_tex_seen(t, for_render, t->backend && ((TexBackend *)t->backend)->gpu_owned);  // (nx.py textures)
    TexBackend *b = tex_backend(t);
    if (b->pending_rgba) upload_pending(b);
    if (for_render) { linear_target_from_storage(t, b); rt_promote(t, b); view_promote(t, b); b->gpu_owned = true; }
    else if (!b->gpu_owned) upload_texture(t, b);
    return b;
}

// (capture.m) the backend state a frame starts from, and the same state again in the replay
void mtl_tex_cap_get(NvnTexture *t, MtlTexCap *c) {
    TexBackend *b = t->backend;
    memset(c, 0, sizeof *c);
    if (!b) return;
    c->has = 1;
    c->scalable = b->scalable; c->presented = b->presented; c->gpu_owned = b->gpu_owned; c->uploaded = b->uploaded;
    c->level_same = b->level_gen == g_level_gen; c->level_zero = b->level_gen == 0;
    c->touched_frame = b->touched_frame; c->frame_cleared = b->frame_cleared;
}
void mtl_tex_cap_set(NvnTexture *t, const MtlTexCap *c) {
    if (!c->has || t->backend) return;
    TexBackend *b = calloc(1, sizeof *b);
    b->scalable = c->scalable;
    create_texture(t, b);
    t->backend = b;
    live_add(t, b);
    b->presented = c->presented; b->gpu_owned = c->gpu_owned;
    b->uploaded = c->uploaded;  // (keeps it from being scaled on first use, as it was not; dynamic: uploaded again here)
    b->dynamic = c->uploaded;
    b->level_gen = c->level_same ? g_level_gen : c->level_zero ? 0 : g_level_gen + 1;
    b->touched_frame = c->touched_frame; b->frame_cleared = c->frame_cleared;
}

void renderer_mark_gpu_owned(NvnTexture *t) {
    TexBackend *b = tex_backend(t);
    linear_target_from_storage(t, b);
    rt_promote(t, b);
    b->gpu_owned = true;
}
bool renderer_is_gpu_owned(NvnTexture *t) { return tex_backend(t)->gpu_owned; }
void backend_texture_prefetch(NvnTexture *t) { (void)t; }
void backend_pool_written(uint64_t addr, uint64_t size) { (void)addr; (void)size; }
void backend_pool_map(uint64_t pool, uint64_t voff, uint64_t size, uint64_t phys, uint64_t poff, uint64_t phys_size) {
    (void)pool; (void)voff; (void)size; (void)phys; (void)poff; (void)phys_size;  // (no sparse images here: vulkan/sparse.c)
}

// Host-produced texel data (decoded video, any thread): applied on the render thread at the texture's next use.
void renderer_upload_rgba(NvnTexture *t, const void *rgba, uint32_t w, uint32_t h, uint32_t stride) {
    TexBackend *b = t->backend;
    if (!b) return;
    void *copy = malloc((size_t)stride * h);
    memcpy(copy, rgba, (size_t)stride * h);
    pthread_mutex_lock(&pending_lock);
    free(b->pending_rgba);
    b->pending_rgba = copy;
    b->pending_w = w; b->pending_h = h; b->pending_stride = stride;
    b->gpu_owned = true;
    pthread_mutex_unlock(&pending_lock);
}

// ================================================================== views
#define VIEW_TAB 16384
typedef struct { TexBackend *b; uint64_t k1, k2; id<MTLTexture> view; } ViewEnt;
static ViewEnt view_tab[VIEW_TAB];
uint32_t mtl_view_gen;  // bumped whenever a cached view may be released (exec.m's per-frame texture memo)

static void views_forget(TexBackend *b) {
    mtl_view_gen++;
    for (int i = 0; i < VIEW_TAB; i++)
        if (view_tab[i].b == b) { defer_release(view_tab[i].view); view_tab[i].b = NULL; view_tab[i].view = nil; }
}

static id<MTLTexture> image_view(TexBackend *b, MTLTextureType type, MTLPixelFormat fmt, uint32_t lv0, uint32_t nlv, uint32_t ly0,
                                 uint32_t nly, MTLTextureSwizzleChannels sw) {
    if (type == b->base_type && fmt == b->format && lv0 == 0 && nlv == b->levels && ly0 == 0 &&
        nly == (b->base_type == MTLTextureType3D ? 1 : b->layers) && sw.red == MTLTextureSwizzleRed && sw.green == MTLTextureSwizzleGreen &&
        sw.blue == MTLTextureSwizzleBlue && sw.alpha == MTLTextureSwizzleAlpha)
        return b->tex;  // (the texture itself)
    uint64_t k1 = (uint64_t)type | (uint64_t)fmt << 8 | (uint64_t)lv0 << 32 | (uint64_t)nlv << 48;
    uint64_t k2 = (uint64_t)ly0 | (uint64_t)nly << 16 | (uint64_t)sw.red << 32 | (uint64_t)sw.green << 40 | (uint64_t)sw.blue << 48 |
                  (uint64_t)sw.alpha << 56;
    uint64_t h = ((uint64_t)(uintptr_t)b * 0x9E3779B97F4A7C15ull) ^ (k1 * 0xC2B2AE3D27D4EB4Full) ^ (k2 * 0x165667B19E3779F9ull);
    uint32_t slot = (uint32_t)(h ^ (h >> 32)) & (VIEW_TAB - 1);
    for (int probe = 0; probe < 16; probe++, slot = (slot + 1) & (VIEW_TAB - 1)) {
        ViewEnt *e = &view_tab[slot];
        if (e->b == b && e->k1 == k1 && e->k2 == k2) return e->view;
        if (!e->b) break;
    }
    if (!(b->tex.usage & MTLTextureUsagePixelFormatView) && !b->viewed_frame &&
        (channels_moved(sw.red, sw.green, sw.blue, sw.alpha) || !mtl_same_but_srgb(b->format, fmt))) {
        LOG("[mtl] target %ux%u fmt %d read as %d, channels %d%d%d%d: no longer compressed\n", b->width, b->height, (int)b->format, (int)fmt,
            sw.red, sw.green, sw.blue, sw.alpha);
        viewed_shape(b, true);
        b->viewed_frame = renderer_present_count() + 1;
    }
    id<MTLTexture> v = [b->tex newTextureViewWithPixelFormat:fmt textureType:type levels:NSMakeRange(lv0, nlv)
                                                      slices:NSMakeRange(ly0, nly) swizzle:sw];
    if (!v) {
        redline("texture view failed", "type %d fmt %d (texture type %d fmt %d) levels %u+%u slices %u+%u", (int)type, (int)fmt,
                (int)b->base_type, (int)b->format, lv0, nlv, ly0, nly);
        static int nfail;
        if (nfail++ < 20) LOG("[mtl] view failed: type %d fmt %d (texture type %d fmt %d) levels %u+%u slices %u+%u\n", (int)type,
                              (int)fmt, (int)b->base_type, (int)b->format, lv0, nlv, ly0, nly);
        return nil;
    }
    ViewEnt *e = &view_tab[slot];
    if (e->b) { defer_release(e->view); mtl_view_gen++; }  // evict (16 probes taken)
    *e = (ViewEnt){b, k1, k2, v};
    return v;
}

static MTLTextureType type_for(int textype) {
    switch (textype) {
    case TEXTYPE_3D: return MTLTextureType3D;
    case TEXTYPE_CUBE: return MTLTextureTypeCube;
    case TEXTYPE_2D_ARRAY: case TEXTYPE_1D_ARRAY: return MTLTextureType2DArray;
    case TEXTYPE_CUBE_ARRAY: return MTLTextureTypeCubeArray;
    case TEXTYPE_2D_MS: return MTLTextureType2DMultisample;
    default: return MTLTextureType2D;  // (1D: one-row 2D)
    }
}

static const MTLTextureSwizzleChannels IDENTITY = {MTLTextureSwizzleRed, MTLTextureSwizzleGreen, MTLTextureSwizzleBlue,
                                                   MTLTextureSwizzleAlpha};

// bytes per pixel of an uncompressed colour format (0: compressed, depth / stencil, or not one of ours)
uint32_t mtl_pixel_size(MTLPixelFormat f) {
    switch (f) {
    case MTLPixelFormatR8Unorm: case MTLPixelFormatR8Snorm: case MTLPixelFormatR8Uint: case MTLPixelFormatR8Sint: return 1;
    case MTLPixelFormatR16Float: case MTLPixelFormatR16Unorm: case MTLPixelFormatR16Snorm: case MTLPixelFormatR16Uint:
    case MTLPixelFormatR16Sint: case MTLPixelFormatRG8Unorm: case MTLPixelFormatRG8Snorm: case MTLPixelFormatRG8Uint:
    case MTLPixelFormatRG8Sint: case MTLPixelFormatB5G6R5Unorm: case MTLPixelFormatA1BGR5Unorm: case MTLPixelFormatABGR4Unorm:
        return 2;
    case MTLPixelFormatR32Float: case MTLPixelFormatR32Uint: case MTLPixelFormatR32Sint: case MTLPixelFormatRG16Float:
    case MTLPixelFormatRG16Unorm: case MTLPixelFormatRG16Snorm: case MTLPixelFormatRG16Uint: case MTLPixelFormatRG16Sint:
    case MTLPixelFormatRGBA8Unorm: case MTLPixelFormatRGBA8Unorm_sRGB: case MTLPixelFormatRGBA8Snorm: case MTLPixelFormatRGBA8Uint:
    case MTLPixelFormatRGBA8Sint: case MTLPixelFormatBGRA8Unorm: case MTLPixelFormatBGRA8Unorm_sRGB: case MTLPixelFormatRGB10A2Unorm:
    case MTLPixelFormatRGB10A2Uint: case MTLPixelFormatRG11B10Float: case MTLPixelFormatRGB9E5Float:
        return 4;
    case MTLPixelFormatRG32Float: case MTLPixelFormatRG32Uint: case MTLPixelFormatRG32Sint: case MTLPixelFormatRGBA16Float:
    case MTLPixelFormatRGBA16Unorm: case MTLPixelFormatRGBA16Snorm: case MTLPixelFormatRGBA16Uint: case MTLPixelFormatRGBA16Sint:
        return 8;
    case MTLPixelFormatRGBA32Float: case MTLPixelFormatRGBA32Uint: case MTLPixelFormatRGBA32Sint: return 16;
    default: return 0;
    }
}

// sRGB and linear views of each other (NVN texture views change the colour space this way)
static bool view_format_ok(MTLPixelFormat a, MTLPixelFormat b) {
    if (a == b) return true;
    MTLPixelFormat pairs[][2] = {{MTLPixelFormatRGBA8Unorm, MTLPixelFormatRGBA8Unorm_sRGB}, {MTLPixelFormatBGRA8Unorm, MTLPixelFormatBGRA8Unorm_sRGB},
                                 {MTLPixelFormatBC1_RGBA, MTLPixelFormatBC1_RGBA_sRGB}, {MTLPixelFormatBC2_RGBA, MTLPixelFormatBC2_RGBA_sRGB},
                                 {MTLPixelFormatBC3_RGBA, MTLPixelFormatBC3_RGBA_sRGB}, {MTLPixelFormatBC7_RGBAUnorm, MTLPixelFormatBC7_RGBAUnorm_sRGB}};
    for (size_t i = 0; i < sizeof pairs / sizeof pairs[0]; i++)
        if ((a == pairs[i][0] && b == pairs[i][1]) || (a == pairs[i][1] && b == pairs[i][0])) return true;
    // other same-size reinterpretations (uint / float views of a colour target): Metal allows them within a
    // bit-size class, which is what NVN views do
    return mtl_pixel_size(a) && mtl_pixel_size(a) == mtl_pixel_size(b);
}

MTLPixelFormat mtl_pixel_format(uint32_t f) { return fmt_of(f).pf; }
bool mtl_view_format_ok(MTLPixelFormat base, MTLPixelFormat view) { return view_format_ok(base, view); }
id<MTLTexture> mtl_view(NvnTexture *t, const NvnTextureView *v, bool has_view, bool render, int want_textype, uint32_t *level,
                        uint32_t *slice) {
    if (level) *level = 0;
    if (slice) *slice = 0;
    if (t->target == 10) {  // (buffer textures: not supported yet, read as zero - as in the Vulkan backend)
        redline("buffer texture not supported (reads zero)", "%u texels fmt %#x", t->width, t->format);
        static int nlog;
        if (nlog++ < 4) LOG("[tex] buffer texture (%u texels, fmt %#x): not supported, reads as zero\n", t->width, t->format);
        return render ? nil : mtl_dummy(want_textype);
    }
    TexBackend *b = mtl_tex(t, render);
    if (!b->tex) return render ? nil : mtl_dummy(want_textype);
    if (!has_view) v = NULL;
    MTLPixelFormat fmt = b->format;
    if (v && (v->setmask & 4) && !b->is_depth && !b->has_stencil) {
        MTLPixelFormat vf = fmt_of(v->format).pf;
        if (fmt_of(t->format).pf == b->format && view_format_ok(b->format, vf)) fmt = vf;
    }
    uint32_t lv0 = v && (v->setmask & 1) ? v->base_level : 0;
    uint32_t nlv = v && (v->setmask & 1) && v->num_levels ? v->num_levels : b->levels - (lv0 < b->levels ? lv0 : 0);
    uint32_t ly0 = v && (v->setmask & 2) ? v->min_layer : 0;
    uint32_t nly = v && (v->setmask & 2) && v->num_layers ? v->num_layers : b->layers - (ly0 < b->layers ? ly0 : 0);
    if (lv0 >= b->levels) lv0 = b->levels - 1;
    if (lv0 + nlv > b->levels) nlv = b->levels - lv0;
    if (ly0 >= b->layers) ly0 = b->layers - 1;
    if (ly0 + nly > b->layers) nly = b->layers - ly0;
    if (render) {  // the texture itself (or a format view of it): the level and the slice / depth plane go to the pass
        if (level) *level = lv0;
        if (b->base_type == MTLTextureType3D) {
            uint32_t d = b->depth >> lv0 ? b->depth >> lv0 : 1, z = v && (v->setmask & 2) ? v->min_layer : 0;
            if (slice) *slice = z < d ? z : d - 1;
        } else if (slice) {
            *slice = ly0;
        }
        if (fmt == b->format) return b->tex;
        MTLTextureType vt = b->base_type == MTLTextureTypeCube || b->base_type == MTLTextureTypeCubeArray ? MTLTextureType2DArray : b->base_type;
        return image_view(b, vt, fmt, 0, b->levels, 0, b->base_type == MTLTextureType3D ? 1 : b->layers, IDENTITY);
    }
    MTLTextureSwizzleChannels sw = IDENTITY;
    if (!b->is_depth && !b->has_stencil && b->samples == 1) {
        const uint8_t *s = v && (v->setmask & 8) ? v->swizzle : t->swizzle;
        uint8_t c[4];
        for (int i = 0; i < 4; i++) c[i] = s[i] <= 5 ? s[i] : (uint8_t)(2 + i);
        if (c[0] || c[1] || c[2] || c[3] || t->format == 0x3C) {  // never set: identity
            if (!(c[0] || c[1] || c[2] || c[3])) for (int i = 0; i < 4; i++) c[i] = (uint8_t)(2 + i);
            if (fmt_of(t->format).alpha_one)
                for (int i = 0; i < 4; i++) if (c[i] == 5) c[i] = 1;
            // NVN swizzle 0 zero, 1 one, 2..5 r,g,b,a == MTLTextureSwizzle
            if (t->format == 0x3C)  // RGB565: red in the low bits, where Metal's only 565 has blue
                for (int i = 0; i < 4; i++) c[i] = c[i] == 2 ? 4 : c[i] == 4 ? 2 : c[i];
            sw = (MTLTextureSwizzleChannels){(MTLTextureSwizzle)c[0], (MTLTextureSwizzle)c[1], (MTLTextureSwizzle)c[2], (MTLTextureSwizzle)c[3]};
        } else if (fmt_of(t->format).alpha_one) {
            sw.alpha = MTLTextureSwizzleOne;
        }
    }
    MTLTextureType want = type_for(want_textype), have = b->base_type;
    if (b->samples > 1) return want == MTLTextureType2DMultisample ? b->tex : mtl_dummy(want_textype);
    if (want == have) {
        if (have == MTLTextureType3D) return image_view(b, want, fmt, lv0, nlv, 0, 1, sw);
        if (have == MTLTextureTypeCube) { ly0 = 0; nly = 6; }
        if (have == MTLTextureTypeCubeArray) { ly0 -= ly0 % 6; nly -= nly % 6; if (!nly) nly = 6; }
        return image_view(b, want, fmt, lv0, nlv, ly0, nly, sw);
    }
    if (want == MTLTextureType2D && (have == MTLTextureType2DArray || have == MTLTextureTypeCube || have == MTLTextureTypeCubeArray))
        return image_view(b, want, fmt, lv0, nlv, ly0, 1, sw);
    if (want == MTLTextureType2DArray && (have == MTLTextureType2D || have == MTLTextureTypeCube || have == MTLTextureTypeCubeArray))
        return image_view(b, want, fmt, lv0, nlv, have == MTLTextureType2D ? 0 : ly0, have == MTLTextureType2D ? 1 : nly, sw);
    if (want == MTLTextureTypeCube && (have == MTLTextureType2DArray || have == MTLTextureTypeCubeArray) && b->layers >= 6 &&
        b->width == b->height)
        return image_view(b, want, fmt, lv0, nlv, ly0 + 6 <= b->layers ? ly0 : 0, 6, sw);
    // (Maxwell: a cube is a cube array of one; a dummy here left Mario Kart 8 Deluxe without its reflections)
    if (want == MTLTextureTypeCubeArray && have == MTLTextureTypeCube) return image_view(b, want, fmt, lv0, nlv, 0, 6, sw);
    redline("texture type mismatch (dummy bound)", "want %d have %d: %ux%ux%u target %u fmt %#x layers %u", (int)want, (int)have,
            t->width, t->height, t->depth, t->target, t->format, b->layers);
    static int nlog;
    extern bool g_debug_frame;
    if (nlog++ < 30 || g_debug_frame)
        LOG("[tex] type mismatch: want %d have %d (%ux%ux%u target %u fmt %#x layers %u)\n", (int)want, (int)have, t->width, t->height,
            t->depth, t->target, t->format, b->layers);
    return mtl_dummy(want_textype);
}

// 1x1 (zero) textures for unbound slots, per type
id<MTLTexture> mtl_dummy(int textype) {
    static id<MTLTexture> dummies[10];
    if (textype < 0 || textype >= 10) textype = TEXTYPE_2D;
    if (dummies[textype]) return dummies[textype];
    MTLTextureType type = type_for(textype);
    if (type == MTLTextureType2DMultisample) type = MTLTextureType2DMultisample;
    MTLTextureDescriptor *d = [[MTLTextureDescriptor alloc] init];
    d.textureType = type;
    d.pixelFormat = MTLPixelFormatRGBA8Unorm;
    d.width = d.height = 1;
    d.arrayLength = 1;
    d.sampleCount = type == MTLTextureType2DMultisample ? 4 : 1;
    d.storageMode = MTLStorageModePrivate;
    d.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
    id<MTLTexture> tex = [g_mtl.dev newTextureWithDescriptor:d];
    [d release];
    // zeroed by a clear pass (private textures start undefined)
    id<MTLCommandBuffer> cb = [g_mtl.queue commandBuffer];
    uint32_t faces = type == MTLTextureTypeCube || type == MTLTextureTypeCubeArray ? 6 : 1;
    for (uint32_t f = 0; f < faces; f++) {
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = tex;
        rp.colorAttachments[0].slice = f;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0);
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        if (type == MTLTextureType2DMultisample) rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        [[cb renderCommandEncoderWithDescriptor:rp] endEncoding];
    }
    [cb commit];
    [cb waitUntilCompleted];
    dummies[textype] = tex;
    return tex;
}

// ================================================================== samplers
static MTLCompareFunction compare_op(uint32_t f) {
    switch (f) {
    case 1: return MTLCompareFunctionNever;
    case 2: return MTLCompareFunctionLess;
    case 3: return MTLCompareFunctionEqual;
    case 4: return MTLCompareFunctionLessEqual;
    case 5: return MTLCompareFunctionGreater;
    case 6: return MTLCompareFunctionNotEqual;
    case 7: return MTLCompareFunctionGreaterEqual;
    default: return MTLCompareFunctionAlways;
    }
}

id<MTLSamplerState> mtl_sampler(NvnSamplerDesc *d) {
    if (d->backend) return (id<MTLSamplerState>)d->backend;
    MTLSamplerDescriptor *s = [[MTLSamplerDescriptor alloc] init];
    s.magFilter = d->mag_filter == 1 ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
    uint32_t mf = d->min_filter;
    s.minFilter = (mf == 1 || mf == 3 || mf == 5) ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
    s.mipFilter = mf <= 1 ? MTLSamplerMipFilterNotMipmapped : (mf == 4 || mf == 5) ? MTLSamplerMipFilterLinear : MTLSamplerMipFilterNearest;
    MTLSamplerAddressMode modes[3];
    bool border = false;
    for (int i = 0; i < 3; i++) {
        switch (d->wrap[i]) {
        case 0: case 7: modes[i] = MTLSamplerAddressModeClampToEdge; break;
        case 1: modes[i] = MTLSamplerAddressModeRepeat; break;
        case 2: case 3: modes[i] = MTLSamplerAddressModeMirrorClampToEdge; break;
        case 4: case 5: modes[i] = MTLSamplerAddressModeClampToBorderColor; border = true; break;
        case 6: modes[i] = MTLSamplerAddressModeMirrorRepeat; break;
        default: modes[i] = MTLSamplerAddressModeRepeat;
        }
    }
    s.sAddressMode = modes[0]; s.tAddressMode = modes[1]; s.rAddressMode = modes[2];
    if (border) {  // (Metal has three border colours: the nearest)
        const float *c = d->border;
        s.borderColor = c[3] < 0.5f ? MTLSamplerBorderColorTransparentBlack
                      : (c[0] + c[1] + c[2] > 1.5f) ? MTLSamplerBorderColorOpaqueWhite : MTLSamplerBorderColorOpaqueBlack;
    }
    s.lodMinClamp = d->lod_min > 0 ? d->lod_min : 0;
    s.lodMaxClamp = d->lod_max > 1000 ? FLT_MAX : d->lod_max;
    if (mf <= 1) s.lodMaxClamp = s.lodMinClamp + 0.25f;  // not mipmapped: stay on the base level
    if (s.lodMaxClamp < s.lodMinClamp) s.lodMaxClamp = s.lodMinClamp;
    if (d->max_aniso > 1) s.maxAnisotropy = (NSUInteger)fminf(d->max_aniso, 16);
    if (d->compare_mode) s.compareFunction = getenv("NX_NO_SHADOW") ? MTLCompareFunctionAlways : compare_op(d->compare_func);
    s.supportArgumentBuffers = NO;
    id<MTLSamplerState> st = [g_mtl.dev newSamplerStateWithDescriptor:s];
    [s release];
    d->backend = (void *)st;  // (kept: sampler pools are rewritten in place, and an old state stays valid)
    return st;
}

id<MTLSamplerState> mtl_default_sampler(bool linear) {
    static id<MTLSamplerState> s[2];
    if (!s[linear]) {
        MTLSamplerDescriptor *d = [[MTLSamplerDescriptor alloc] init];
        d.minFilter = d.magFilter = linear ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
        d.sAddressMode = d.tAddressMode = d.rAddressMode = MTLSamplerAddressModeClampToEdge;
        s[linear] = [g_mtl.dev newSamplerStateWithDescriptor:d];
        [d release];
    }
    return s[linear];
}
