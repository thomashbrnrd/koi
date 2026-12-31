// Vulkan textures: NVN formats, images, change-detected uploads from guest memory, views and samplers
// (counterpart of the texture half of metal.m and the view helpers of renderer.m).
#include <SDL3/SDL_timer.h>
#include <float.h>
#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <zstd.h>

#include "../../waits64.h"
#include "vk.h"
#include "../capture.h"
#include "../astc.h"
#include "../renderer.h"
#include "../texpatch.h"
#include "../redline.h"

// ================================================================== formats
typedef struct { VkFormat vf; uint8_t expand_rgb, alpha_one; } VkFmt;

// DEPTH24_STENCIL8 as itself where the GPU has it for everything the game does with depth (NVIDIA, Intel): half the
// bytes of D32_SFLOAT_S8_UINT (4 instead of 8 per pixel) for every depth test, clear and copy - the game copies its
// full-size depth twice a frame. AMD has no D24S8 attachments: D32S8 there (and on Metal). NX_VK_D24=0: D32S8.
VkFormat vk_depth24_stencil8(void) {
    static VkFormat f;
    if (!f) {
        const char *e = getenv("NX_VK_D24");
        VkFormatProperties p;
        vkGetPhysicalDeviceFormatProperties(g_vk.phys, VK_FORMAT_D24_UNORM_S8_UINT, &p);
        VkFormatFeatureFlags want = VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
                                    VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT |
                                    VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT;
        bool ok = (p.optimalTilingFeatures & want) == want && !(e && !atoi(e));
        f = ok ? VK_FORMAT_D24_UNORM_S8_UINT : VK_FORMAT_D32_SFLOAT_S8_UINT;
        LOG("[vk] depth24 stencil8: %s\n", ok ? "D24_UNORM_S8_UINT" : "D32_SFLOAT_S8_UINT");
    }
    return f;
}

static VkFmt fmt_of(uint32_t f) {
    switch (f) {
    case 0x01: return (VkFmt){VK_FORMAT_R8_UNORM};
    case 0x02: return (VkFmt){VK_FORMAT_R8_SNORM};
    case 0x03: return (VkFmt){VK_FORMAT_R8_UINT};
    case 0x04: return (VkFmt){VK_FORMAT_R8_SINT};
    case 0x05: return (VkFmt){VK_FORMAT_R16_SFLOAT};
    case 0x06: return (VkFmt){VK_FORMAT_R16_UNORM};
    case 0x07: return (VkFmt){VK_FORMAT_R16_SNORM};
    case 0x08: return (VkFmt){VK_FORMAT_R16_UINT};
    case 0x09: return (VkFmt){VK_FORMAT_R16_SINT};
    case 0x0A: return (VkFmt){VK_FORMAT_R32_SFLOAT};
    case 0x0B: return (VkFmt){VK_FORMAT_R32_UINT};
    case 0x0C: return (VkFmt){VK_FORMAT_R32_SINT};
    case 0x0D: return (VkFmt){VK_FORMAT_R8G8_UNORM};
    case 0x0E: return (VkFmt){VK_FORMAT_R8G8_SNORM};
    case 0x0F: return (VkFmt){VK_FORMAT_R8G8_UINT};
    case 0x10: return (VkFmt){VK_FORMAT_R8G8_SINT};
    case 0x11: return (VkFmt){VK_FORMAT_R16G16_SFLOAT};
    case 0x12: return (VkFmt){VK_FORMAT_R16G16_UNORM};
    case 0x13: return (VkFmt){VK_FORMAT_R16G16_SNORM};
    case 0x14: return (VkFmt){VK_FORMAT_R16G16_UINT};
    case 0x15: return (VkFmt){VK_FORMAT_R16G16_SINT};
    case 0x16: return (VkFmt){VK_FORMAT_R32G32_SFLOAT};
    case 0x17: return (VkFmt){VK_FORMAT_R32G32_UINT};
    case 0x18: return (VkFmt){VK_FORMAT_R32G32_SINT};
    case 0x19: return (VkFmt){VK_FORMAT_R8G8B8A8_UNORM, 1, 1};  // RGB8: expanded on upload
    case 0x25: return (VkFmt){VK_FORMAT_R8G8B8A8_UNORM};
    case 0x26: return (VkFmt){VK_FORMAT_R8G8B8A8_SNORM};
    case 0x27: return (VkFmt){VK_FORMAT_R8G8B8A8_UINT};
    case 0x28: return (VkFmt){VK_FORMAT_R8G8B8A8_SINT};
    case 0x29: return (VkFmt){VK_FORMAT_R16G16B16A16_SFLOAT};
    case 0x2A: return (VkFmt){VK_FORMAT_R16G16B16A16_UNORM};
    case 0x2B: return (VkFmt){VK_FORMAT_R16G16B16A16_SNORM};
    case 0x2C: return (VkFmt){VK_FORMAT_R16G16B16A16_UINT};
    case 0x2D: return (VkFmt){VK_FORMAT_R16G16B16A16_SINT};
    case 0x2E: return (VkFmt){VK_FORMAT_R32G32B32A32_SFLOAT};
    case 0x2F: return (VkFmt){VK_FORMAT_R32G32B32A32_UINT};
    case 0x30: return (VkFmt){VK_FORMAT_R32G32B32A32_SINT};
    case 0x31: return (VkFmt){VK_FORMAT_S8_UINT};
    case 0x32: return (VkFmt){VK_FORMAT_D16_UNORM};
    case 0x33: return (VkFmt){VK_FORMAT_D32_SFLOAT};  // DEPTH24 (as on Metal: no 24-bit depth there)
    case 0x34: return (VkFmt){VK_FORMAT_D32_SFLOAT};
    case 0x35: return (VkFmt){vk_depth24_stencil8()};
    case 0x36: return (VkFmt){VK_FORMAT_D32_SFLOAT_S8_UINT};
    case 0x37: return (VkFmt){VK_FORMAT_R8G8B8A8_SRGB, 0, 1};
    case 0x38: return (VkFmt){VK_FORMAT_R8G8B8A8_SRGB};
    case 0x39: return (VkFmt){VK_FORMAT_R4G4B4A4_UNORM_PACK16};   // Metal ABGR4Unorm
    case 0x3A: return (VkFmt){VK_FORMAT_R5G6B5_UNORM_PACK16};     // Metal B5G6R5Unorm
    case 0x3B: return (VkFmt){VK_FORMAT_R5G5B5A1_UNORM_PACK16};   // Metal A1BGR5Unorm
    case 0x3C: return (VkFmt){VK_FORMAT_B5G6R5_UNORM_PACK16};     // (red in the low bits)
    case 0x3D: return (VkFmt){VK_FORMAT_A2B10G10R10_UNORM_PACK32};
    case 0x3E: return (VkFmt){VK_FORMAT_A2B10G10R10_UINT_PACK32};
    case 0x3F: return (VkFmt){VK_FORMAT_B10G11R11_UFLOAT_PACK32};
    case 0x40: return (VkFmt){VK_FORMAT_E5B9G9R9_UFLOAT_PACK32};
    case 0x41: case 0x42: return (VkFmt){VK_FORMAT_BC1_RGBA_UNORM_BLOCK};
    case 0x43: return (VkFmt){VK_FORMAT_BC2_UNORM_BLOCK};
    case 0x44: return (VkFmt){VK_FORMAT_BC3_UNORM_BLOCK};
    case 0x45: case 0x46: return (VkFmt){VK_FORMAT_BC1_RGBA_SRGB_BLOCK};
    case 0x47: return (VkFmt){VK_FORMAT_BC2_SRGB_BLOCK};
    case 0x48: return (VkFmt){VK_FORMAT_BC3_SRGB_BLOCK};
    case 0x49: return (VkFmt){VK_FORMAT_BC4_UNORM_BLOCK};
    case 0x4A: return (VkFmt){VK_FORMAT_BC4_SNORM_BLOCK};
    case 0x4B: return (VkFmt){VK_FORMAT_BC5_UNORM_BLOCK};
    // 0x4C = signed RGTC2; NX_BC5_UNORM=1 decodes it unsigned (see metal.m / notes/PLAN.md)
    case 0x4C: return (VkFmt){ENV("NX_BC5_UNORM") ? VK_FORMAT_BC5_UNORM_BLOCK : VK_FORMAT_BC5_SNORM_BLOCK};
    case 0x4D: return (VkFmt){VK_FORMAT_BC7_UNORM_BLOCK};
    case 0x4E: return (VkFmt){VK_FORMAT_BC7_SRGB_BLOCK};
    case 0x4F: return (VkFmt){VK_FORMAT_BC6H_SFLOAT_BLOCK};
    case 0x50: return (VkFmt){VK_FORMAT_BC6H_UFLOAT_BLOCK};
    case 0x6D: return (VkFmt){VK_FORMAT_R8G8B8A8_UNORM, 0, 1};
    case 0x71: return (VkFmt){VK_FORMAT_R16G16B16A16_SFLOAT, 0, 1};
    case 0x76: return (VkFmt){VK_FORMAT_R32G32B32A32_SFLOAT, 0, 1};
    case 0x79: return (VkFmt){VK_FORMAT_ASTC_4x4_UNORM_BLOCK};
    case 0x7A: return (VkFmt){VK_FORMAT_ASTC_5x4_UNORM_BLOCK};
    case 0x7B: return (VkFmt){VK_FORMAT_ASTC_5x5_UNORM_BLOCK};
    case 0x7C: return (VkFmt){VK_FORMAT_ASTC_6x5_UNORM_BLOCK};
    case 0x7D: return (VkFmt){VK_FORMAT_ASTC_6x6_UNORM_BLOCK};
    case 0x7E: return (VkFmt){VK_FORMAT_ASTC_8x5_UNORM_BLOCK};
    case 0x7F: return (VkFmt){VK_FORMAT_ASTC_8x6_UNORM_BLOCK};
    case 0x80: return (VkFmt){VK_FORMAT_ASTC_8x8_UNORM_BLOCK};
    case 0x81: return (VkFmt){VK_FORMAT_ASTC_10x5_UNORM_BLOCK};
    case 0x82: return (VkFmt){VK_FORMAT_ASTC_10x6_UNORM_BLOCK};
    case 0x83: return (VkFmt){VK_FORMAT_ASTC_10x8_UNORM_BLOCK};
    case 0x84: return (VkFmt){VK_FORMAT_ASTC_10x10_UNORM_BLOCK};
    case 0x85: return (VkFmt){VK_FORMAT_ASTC_12x10_UNORM_BLOCK};
    case 0x86: return (VkFmt){VK_FORMAT_ASTC_12x12_UNORM_BLOCK};
    case 0x87: return (VkFmt){VK_FORMAT_ASTC_4x4_SRGB_BLOCK};
    case 0x88: return (VkFmt){VK_FORMAT_ASTC_5x4_SRGB_BLOCK};
    case 0x89: return (VkFmt){VK_FORMAT_ASTC_5x5_SRGB_BLOCK};
    case 0x8A: return (VkFmt){VK_FORMAT_ASTC_6x5_SRGB_BLOCK};
    case 0x8B: return (VkFmt){VK_FORMAT_ASTC_6x6_SRGB_BLOCK};
    case 0x8C: return (VkFmt){VK_FORMAT_ASTC_8x5_SRGB_BLOCK};
    case 0x8D: return (VkFmt){VK_FORMAT_ASTC_8x6_SRGB_BLOCK};
    case 0x8E: return (VkFmt){VK_FORMAT_ASTC_8x8_SRGB_BLOCK};
    case 0x8F: return (VkFmt){VK_FORMAT_ASTC_10x5_SRGB_BLOCK};
    case 0x90: return (VkFmt){VK_FORMAT_ASTC_10x6_SRGB_BLOCK};
    case 0x91: return (VkFmt){VK_FORMAT_ASTC_10x8_SRGB_BLOCK};
    case 0x92: return (VkFmt){VK_FORMAT_ASTC_10x10_SRGB_BLOCK};
    case 0x93: return (VkFmt){VK_FORMAT_ASTC_12x10_SRGB_BLOCK};
    case 0x94: return (VkFmt){VK_FORMAT_ASTC_12x12_SRGB_BLOCK};
    case 0x95: return (VkFmt){VK_FORMAT_R5G6B5_UNORM_PACK16};
    case 0x96: return (VkFmt){VK_FORMAT_A1R5G5B5_UNORM_PACK16, 0, 1};
    case 0x97: return (VkFmt){VK_FORMAT_A1R5G5B5_UNORM_PACK16};
    case 0x98: return (VkFmt){VK_FORMAT_R5G5B5A1_UNORM_PACK16};
    case 0x99: return (VkFmt){VK_FORMAT_B8G8R8A8_UNORM, 0, 1};
    case 0x9A: return (VkFmt){VK_FORMAT_B8G8R8A8_UNORM};
    case 0x9B: return (VkFmt){VK_FORMAT_B8G8R8A8_SRGB, 0, 1};
    case 0x9C: return (VkFmt){VK_FORMAT_B8G8R8A8_SRGB};
    default: return (VkFmt){VK_FORMAT_R8G8B8A8_UNORM};
    }
}

bool renderer_format_is_depth(uint32_t f) { return f >= 0x31 && f <= 0x36; }
bool renderer_format_has_stencil(uint32_t f) { return f == 0x31 || f == 0x35 || f == 0x36; }
VkFormat vk_format(uint32_t f) { return fmt_of(f).vf; }
bool vk_format_alpha_one(uint32_t f) { return fmt_of(f).alpha_one; }
bool renderer_format_alpha_one(uint32_t f) { return fmt_of(f).alpha_one; }

static VkImageAspectFlags aspect_of(uint32_t f) {
    if (f == 0x31) return VK_IMAGE_ASPECT_STENCIL_BIT;
    if (f == 0x35 || f == 0x36) return VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    if (renderer_format_is_depth(f)) return VK_IMAGE_ASPECT_DEPTH_BIT;
    return VK_IMAGE_ASPECT_COLOR_BIT;
}

static VkFormat srgb_to_unorm(VkFormat f) {  // (storage views: no sRGB format can be stored to)
    switch (f) {
    case VK_FORMAT_R8G8B8A8_SRGB: return VK_FORMAT_R8G8B8A8_UNORM;
    case VK_FORMAT_B8G8R8A8_SRGB: return VK_FORMAT_B8G8R8A8_UNORM;
    case VK_FORMAT_A8B8G8R8_SRGB_PACK32: return VK_FORMAT_A8B8G8R8_UNORM_PACK32;
    case VK_FORMAT_E5B9G9R9_UFLOAT_PACK32: return VK_FORMAT_R32_UINT;  // (Ocarina of Time packs its RGB9E5 itself: the raw word)
    default: return f;
    }
}

static bool format_supports(VkFormat f, VkFormatFeatureFlags want) {
    VkFormatProperties p;
    vkGetPhysicalDeviceFormatProperties(g_vk.phys, f, &p);
    return (p.optimalTilingFeatures & want) == want;
}

// ================================================================== output resolution / per-frame clears
// Same rules as metal.m (see the comments there).
static float g_rs_x = 1, g_rs_y = 1;
void renderer_get_scale(float *sx, float *sy) { *sx = g_rs_x; *sy = g_rs_y; }
void renderer_set_scale(float sx, float sy) { g_rs_x = sx; g_rs_y = sy; }
uint64_t renderer_present_count(void);

// Output-resolution rendering: only for games whose game.toml asks for it ([video] render_scale).
static bool scaling_on(void) {  // (asked for every new image and render target: getenv once)
    static int on = -1;
    if (on < 0) on = nx_render_scale() != 0 && !getenv("NX_NO_SCALE");
    return on;
}

// Targets narrower than this keep the game's size (NX_SCALE_MIN=<width>, else game.toml [video] scale_min_width): a
// post-processing chain whose shaders step by the game's texel size (Mario Kart 8's bloom and exposure) reads a
// scaled one in 2x2 runs of the same texel - blocky glow - and its averages come out too bright.
static uint32_t scale_min_width(void) {
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("NX_SCALE_MIN");
        v = e ? atoi(e) : g_game_scale_min_width;
    }
    return (uint32_t)v;
}

// The shape of what a game renders its frame into: 2D (or a 2D array: Captain Toad's HDR scene target is one of a
// single layer), single-sampled, about 16:9.
static bool tex_screen_shaped(const NvnTexture *t) {
    if ((t->target != 1 && t->target != 4) || t->samples > 1 || t->width < 32 || t->height < 16) return false;
    float a = (float)t->width / (float)t->height;
    return a > 1.74f && a < 1.81f;
}

// Scaled from the start: compressible (how games make their render targets), 2D, single-sampled, at least 16x16 -
// of any shape: a scene target narrower than 16:9 (Captain Toad draws its world into 1776x1080 or 1584x896), the
// half / quarter / ... chain a bloom or blur makes from it, square shadow maps. Not the 1x1 / 2x1 / 128x1 targets
// (averages, lookup rows), whose size is their meaning. NX_SCALE_SCREEN_ONLY=1: only screen-shaped ones (as before).
static bool tex_scalable(const NvnTexture *t) {
    if (!scaling_on() || !(t->flags & 8) || t->width < scale_min_width()) return false;
    static int screen_only = -1;
    if (screen_only < 0) screen_only = getenv("NX_SCALE_SCREEN_ONLY") != NULL;
    if (screen_only) return tex_screen_shaped(t);
    return (t->target == 1 || t->target == 4) && t->samples <= 1 && t->width >= 16 && t->height >= 16;
}

// Screen-shaped but not compressible (final / display targets; also images the CPU fills, which must keep their
// size): scaled when it is first rendered to, if its contents never came from the CPU (rt_promote).
static void create_image(NvnTexture *t, TexBackend *b);
static void destroy_image(TexBackend *b);
static void rt_promote(NvnTexture *t, TexBackend *b) {
    if (b->scalable || b->uploaded || !scaling_on() || !tex_screen_shaped(t) || t->width < scale_min_width()) return;
    b->scalable = true;
    destroy_image(b);
    create_image(t, b);
    static int n;
    if (n++ < 16)
        LOG("[scale] render target %ux%u fmt %#x flags %#x scaled on first use\n", t->width, t->height, t->format, t->flags);
}

bool renderer_texture_first_write(NvnTexture *t) {
    TexBackend *b = t ? (TexBackend *)t->backend : NULL;
    uint64_t total_frames = renderer_present_count();
    if (!b || !b->presented || (b->sx == b->sy) || b->touched_frame == total_frames + 1) return false;
    b->touched_frame = total_frames + 1;
    return true;
}

static uint32_t g_level_gen = 1;
void vk_level_change_check(void) {
    extern const char *game_level_name(void);
    static char last[64];
    const char *lv = game_level_name();
    if (strncmp(lv, last, sizeof last - 1) != 0) {
        strlcpy(last, lv, sizeof last);
        if (!strncmp(lv, "TelephoneBox", 12) || getenv("NX_CLEAR_ALL_LEVELS")) g_level_gen++;
    }
}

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
    else if (b && b->replaced) { *sx = b->rep_sx; *sy = b->rep_sy; }  // (texture pack image)
    else { *sx = 1; *sy = 1; }
}

// ================================================================== images
void vk_image_init_layout(VkCommandBuffer cb, VkImage img, VkImageAspectFlags aspect) {
    VkImageMemoryBarrier2 b = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
                               .srcStageMask = VK_PIPELINE_STAGE_2_NONE, .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                               .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
                               .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL, .image = img,
                               .subresourceRange = {aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS},
                               .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &b};
    vkCmdPipelineBarrier2(cb, &di);
}

// Images destroyed by the guest are kept until the submissions that may use them have completed.
typedef struct { VkImage img; VmaAllocation mem; VkImageView view; VkBufferView bview; uint64_t seq; } Dead;
static Dead *dead;
static int ndead, cap_dead;
static void views_forget(TexBackend *b);

void vk_collect_dead(void) {
    uint64_t done = vk_completed_seq();
    int k = 0;
    for (int i = 0; i < ndead; i++) {
        if (dead[i].seq > done) { dead[k++] = dead[i]; continue; }
        if (dead[i].view) vkDestroyImageView(g_vk.dev, dead[i].view, NULL);
        else if (dead[i].bview) vkDestroyBufferView(g_vk.dev, dead[i].bview, NULL);
        else vmaDestroyImage(g_vk.vma, dead[i].img, dead[i].mem);
    }
    ndead = k;
}

static void create_image(NvnTexture *t, TexBackend *b) {
    VkFmt mf = fmt_of(t->format);
    b->sx = b->scalable ? g_rs_x : 1;
    b->sy = b->scalable ? g_rs_y : 1;
    uint32_t tw = t->width ? t->width : 1, th = t->height ? t->height : 1;
    if (b->scalable) {
        tw = (uint32_t)lroundf(tw * b->sx); th = (uint32_t)lroundf(th * b->sy);
        if (tw < 1) tw = 1;
        if (th < 1) th = 1;
    }
    VkImageType type = VK_IMAGE_TYPE_2D;
    uint32_t layers = 1, depth = 1;
    switch (t->target) {
    // 1D (array) textures are one-row 2D (array) images: the translated shaders sample them as 2D (Ryujinx)
    case 0: th = 1; break;
    case 2: type = VK_IMAGE_TYPE_3D; depth = t->depth ? t->depth : 1; break;
    case 3: layers = t->height ? t->height : 1; th = 1; break;
    case 4: case 6: layers = t->depth ? t->depth : 1; break;
    case 8: layers = 6; break;
    case 9: layers = t->depth ? t->depth : 6; break;
    default: break;
    }
    uint32_t levels = t->levels ? t->levels : 1;
    {   // never more levels than the size allows (scaled targets, odd guest values)
        uint32_t m = 1, sz = tw > th ? tw : th;
        if (depth > sz) sz = depth;
        while (sz > 1) { sz >>= 1; m++; }
        if (levels > m) levels = m;
    }
    uint32_t samples = t->samples > 1 ? t->samples : 1;
    if (samples > 1) levels = 1;
    VkFormat vf = mf.vf;
    VkFormatFeatureFlags need = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
    b->astc_bw = b->astc_bh = 0;
    if (!format_supports(vf, need)) {
        bool astc = vf >= VK_FORMAT_ASTC_4x4_UNORM_BLOCK && vf <= VK_FORMAT_ASTC_12x12_SRGB_BLOCK;
        const FormatInfo *fi = t->layout.fmt;
        if (astc && fi && fi->bpb == 16) {  // desktop GPUs: decoded on the CPU into an RGBA8 image of the same colour space
            b->astc_bw = fi->bw;
            b->astc_bh = fi->bh;
            b->astc_srgb = t->format >= 0x87;
            vf = b->astc_srgb ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM;
            b->astc_bc = false;
            if (!(fi->bw & 3) && !(fi->bh & 3) && !getenv("NX_ASTC_RGBA")) {
                VkFormat bc = b->astc_srgb ? VK_FORMAT_BC3_SRGB_BLOCK : VK_FORMAT_BC3_UNORM_BLOCK;
                if (format_supports(bc, need)) vf = bc, b->astc_bc = true;
            }
        } else {
            static int nlog;
            if (nlog++ < 20) LOG("[vk] format %d (nvn %#x) not supported: RGBA8 instead\n", vf, t->format);
            vf = VK_FORMAT_R8G8B8A8_UNORM;
        }
    }
    bool depthfmt = renderer_format_is_depth(t->format);
    VkImageUsageFlags usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (depthfmt) usage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    else if (format_supports(vf, VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)) usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    VkImageCreateFlags flags = 0;
    if (!depthfmt) flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;  // format views (NVN texture views, raw sRGB views)
    // NVN_TEXTURE_FLAGS_IMAGE (4): the game binds it as an image (a shader stores to / loads from it: Super Mario
    // Party's character shading). Only those get STORAGE usage - it can cost compression on every other target. An
    // sRGB format has no storage support: its UNORM twin's views do (EXTENDED_USAGE, vk_storage_view).
    // NX_VK_STORAGE_ALL=1: every colour texture - Ocarina of Time's movie network binds plain textures (flags 0, 8) as images;
    // refused, its stores went to a dummy and the picture stayed black.
    static int storage_all = -1;
    if (storage_all < 0) storage_all = getenv("NX_VK_STORAGE_ALL") != NULL;
    if (!depthfmt && samples == 1 && ((t->flags & 4) || storage_all)) {
        if (format_supports(vf, VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT)) {
            usage |= VK_IMAGE_USAGE_STORAGE_BIT;
        } else if (format_supports(srgb_to_unorm(vf), VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT)) {
            usage |= VK_IMAGE_USAGE_STORAGE_BIT;
            flags |= VK_IMAGE_CREATE_EXTENDED_USAGE_BIT;
        }
    }
    if (type == VK_IMAGE_TYPE_2D && layers >= 6 && tw == th && samples == 1) flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    // 3D render targets: a slice is drawn to through a 2D view of it (Captain Toad renders its 8x8x8 colour-grading
    // LUT that way when a level loads)
    if (type == VK_IMAGE_TYPE_3D && (usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)) flags |= VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT;
    if (type == VK_IMAGE_TYPE_3D && g_vk.view2d3d) flags |= VK_IMAGE_CREATE_2D_VIEW_COMPATIBLE_BIT_EXT;
    // A big sparse ASTC texture lives a level down: decoded it is 16 times the guest's memory (the terrain: 18 GB of address
    // space a texture, several GB resident). Level n of the guest is level n - 1 here; normalized coordinates don't notice.
    b->sparse_shift = 0;
    if ((t->flags & 0x20) && b->astc_bw && !b->astc_bc && (uint64_t)tw * th * depth * layers > (1ull << 28) && levels > 1 && !getenv("NX_SPARSE_FULL")) {
        b->sparse_shift = 1;
        tw >>= 1, th >>= 1, levels--;
    }
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .flags = flags, .imageType = type, .format = vf,
                            .extent = {tw, th, depth}, .mipLevels = levels, .arrayLayers = layers,
                            .samples = (VkSampleCountFlagBits)samples, .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = usage,
                            .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    // NVN_TEXTURE_FLAGS_SPARSE too big to back: a sparse image, no memory, reads zero where nothing is bound (Mario Kart
    // World's 8192x8192x68 terrain texture would be 18 GB as RGBA8)
    uint64_t texels = (uint64_t)tw * th * depth * layers;
    VkResult r;
    (void)texels;
    if ((t->flags & 0x20) && t->pool && (t->pool->flags & 0x200) && !depthfmt && samples == 1) {  // (NVN_MEMORY_POOL_FLAGS_VIRTUAL)
        ci.flags |= VK_IMAGE_CREATE_SPARSE_BINDING_BIT | VK_IMAGE_CREATE_SPARSE_RESIDENCY_BIT | VK_IMAGE_CREATE_SPARSE_ALIASED_BIT;
        r = vkCreateImage(g_vk.dev, &ci, NULL, &b->image);
        b->mem = VK_NULL_HANDLE;
        b->unbacked = r == VK_SUCCESS;
        LOG("[vk] sparse image: nvn fmt %#x %ux%ux%u, %u levels: %d\n", t->format, t->width, t->height, t->depth, levels, r);
    } else r = vmaCreateImage(g_vk.vma, &ci, &ai, &b->image, &b->mem, NULL);
    if (r != VK_SUCCESS) {
        LOG("[vk] image creation failed (%d): nvn fmt %#x %ux%ux%u target %u\n", r, t->format, t->width, t->height, t->depth, t->target);
        ci.format = vf = VK_FORMAT_R8G8B8A8_UNORM;
        ci.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                   VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        ci.flags &= ~VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
        VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &b->image, &b->mem, NULL));
        depthfmt = false;
    }
    {   // NX_LOG_TEXMEM: images by guest format and size class, every 1 GB more
        static uint64_t by[256][3], total, next = 1ull << 30;
        static const int on_ = 1;
        uint64_t px = (uint64_t)tw * th * depth * layers * 4 / 3;
        uint64_t sz = px * (b->astc_bw ? 4 : t->layout.fmt && t->layout.fmt->bw == 1 ? t->layout.fmt->bpb : 1);
        if (on_ && !b->unbacked && getenv("NX_LOG_TEXMEM")) {
            by[t->format & 255][0]++;
            by[t->format & 255][1] += sz;
            total += sz;
            if (sz >= (64u << 20)) LOG("[texmem] big: %ux%ux%u fmt %#x flags %#x levels %u: %llu MB\n", tw, th, depth * layers, t->format, t->flags, levels, (unsigned long long)(sz >> 20));
            if (total > next) {
                next += 1ull << 30;
                LOG("[texmem] %llu MB:", (unsigned long long)(total >> 20));
                for (int i = 0; i < 256; i++) if (by[i][1] >> 26) LOG(" %#x:%llux%lluMB", i, (unsigned long long)by[i][0], (unsigned long long)(by[i][1] >> 20));
                LOG("\n");
            }
        }
    }
    if (b->unbacked) {
        extern void vk_sparse_init(TexBackend *b, NvnTexture *t, uint32_t w, uint32_t h, uint32_t levels, uint32_t layers);
        vk_sparse_init(b, t, tw, th, levels, layers);
    }
    b->format = vf;
    b->storage = (ci.usage & VK_IMAGE_USAGE_STORAGE_BIT) != 0;
    b->usage = ci.usage;
    b->width = tw; b->height = th; b->depth = depth; b->layers = layers; b->levels = levels; b->samples = samples;
    b->aspect = depthfmt ? aspect_of(t->format) : VK_IMAGE_ASPECT_COLOR_BIT;
    b->base_type = type == VK_IMAGE_TYPE_1D ? (layers > 1 ? VK_IMAGE_VIEW_TYPE_1D_ARRAY : VK_IMAGE_VIEW_TYPE_1D)
                 : type == VK_IMAGE_TYPE_3D ? VK_IMAGE_VIEW_TYPE_3D
                 : t->target == 8 ? VK_IMAGE_VIEW_TYPE_CUBE : t->target == 9 ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY
                 : layers > 1 || t->target == 4 || t->target == 6 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
    vk_image_init_layout(vk_upload_cmd(), b->image, b->aspect);
    if (depthfmt) {
        // New depth / stencil images start zeroed (as fresh memory reads on Apple GPUs). The game builds its depth
        // pyramid with depth-only copies, so the stencil of those images was never written: whatever the memory
        // held, different per image and per run, then failed or passed the depth-of-field passes' stencil test in
        // patches (flicker that came and went between runs, every other frame, below 1x internal resolution).
        VkCommandBuffer cb = vk_upload_cmd();
        VkClearDepthStencilValue zero = {0.0f, 0};
        VkImageSubresourceRange rg = {b->aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
        vkCmdClearDepthStencilImage(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &rg);
        VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                               .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                               .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT};
        VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
        vkCmdPipelineBarrier2(cb, &di);
    }
}

static void defer(Dead d) {
    if (ndead == cap_dead) { cap_dead = cap_dead ? cap_dead * 2 : 256; dead = realloc(dead, cap_dead * sizeof *dead); }
    d.seq = vk_pending_seq();
    dead[ndead++] = d;
}

void vk_defer_image(VkImage img, VmaAllocation mem) { defer((Dead){.img = img, .mem = mem}); }
void vk_defer_view(VkImageView v) { defer((Dead){.view = v}); }
void vk_defer_buffer_view(VkBufferView v) { defer((Dead){.bview = v}); }

void vk_dl_note_upload(void *img, uint32_t w, uint32_t h, uint32_t lv);  // (exec.c: NX_VK_DEVLOST_TRACE)
void vk_texwrite_note(const char *what, uint32_t w, uint32_t h, uint32_t lv);  // (exec.c: NX_LOG_TEXWRITE)

static uint32_t level_w(const TexBackend *b, uint32_t lv) { uint32_t v = b->width >> lv; return v ? v : 1; }
static uint32_t level_h(const TexBackend *b, uint32_t lv) { uint32_t v = b->height >> lv; return v ? v : 1; }

static void destroy_image(TexBackend *b) {
    if (b->ctwin) { destroy_image(b->ctwin); free(b->ctwin); b->ctwin = NULL; }
    views_forget(b);
    extern void vk_sparse_forget(TexBackend *b);
    vk_sparse_forget(b);
    if (b->image || b->mem) defer((Dead){.img = b->image, .mem = b->mem});  // (never the same allocation twice)
    b->image = VK_NULL_HANDLE;
    b->mem = VK_NULL_HANDLE;
}

// Live game textures: an in-place reboot (vk_textures_reset) destroys them all.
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

// A scaled image made again at another scale (the window resized, full screen): what the old one held, stretched into
// the new one. The game draws some targets once and keeps them (Pikmin 4: after a resize the scenes drew as dark
// silhouettes and stray flat triangles, every frame, until a level reload). In the upload commands, ahead of the
// submission that first uses the new image: the old one's last writes were in earlier submissions (each frame's first
// use of a scaled image comes here).
static void rescale_copy(TexBackend *b, VkImage old, uint32_t ow, uint32_t oh, uint32_t olevels, VkFormat ofmt) {
    if (!old || b->samples > 1 || ofmt != b->format || b->base_type == VK_IMAGE_VIEW_TYPE_3D ||
        !format_supports(b->format, VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT))
        return;
    VkCommandBuffer cb = vk_upload_cmd();
    VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                           .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                           .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    vkCmdPipelineBarrier2(cb, &di);
    uint32_t levels = olevels < b->levels ? olevels : b->levels;
    VkImageBlit r[16];
    uint32_t n = 0;
    for (uint32_t lv = 0; lv < levels && n < 16; lv++, n++) {
        int32_t sw = (int32_t)(ow >> lv ? ow >> lv : 1), sh = (int32_t)(oh >> lv ? oh >> lv : 1);
        r[n] = (VkImageBlit){.srcSubresource = {b->aspect, lv, 0, b->layers}, .srcOffsets = {{0, 0, 0}, {sw, sh, 1}},
                             .dstSubresource = {b->aspect, lv, 0, b->layers},
                             .dstOffsets = {{0, 0, 0}, {(int32_t)level_w(b, lv), (int32_t)level_h(b, lv), 1}}};
    }
    // (nearest: depth, stencil and integer formats can't be filtered; a kept target is stretched once)
    vkCmdBlitImage(cb, old, VK_IMAGE_LAYOUT_GENERAL, b->image, VK_IMAGE_LAYOUT_GENERAL, n, r, VK_FILTER_NEAREST);
    vkCmdPipelineBarrier2(cb, &di);
}

// A movie frame (renderer_upload_rgba) for a texture that has no image yet - the decoder's thread doesn't make one,
// the image comes with the texture's first use: kept here and handed to the image when it is made. Dropped, every
// texture of a movie's pool showed its empty image the first time it was drawn: a black flash as Pikmin 4's tutorial
// videos (and its title movie) start.
typedef struct { NvnTexture *t; void *rgba; uint32_t w, h, stride; } EarlyFrame;
#define EARLY_MAX 32
static EarlyFrame g_early[EARLY_MAX];
static int g_nearly;  // (entries in use)
static pthread_mutex_t early_lock = PTHREAD_MUTEX_INITIALIZER;
static void early_put(NvnTexture *t, void *rgba, uint32_t w, uint32_t h, uint32_t stride) {
    pthread_mutex_lock(&early_lock);
    int k = -1;
    for (int i = 0; i < EARLY_MAX && k < 0; i++) if (g_early[i].t == t) k = i;  // (a newer frame for it)
    for (int i = 0; i < EARLY_MAX && k < 0; i++) if (!g_early[i].t) k = i, g_nearly++;
    if (k < 0) k = 0;  // (full: the first one goes)
    free(g_early[k].rgba);
    g_early[k] = (EarlyFrame){t, rgba, w, h, stride};
    pthread_mutex_unlock(&early_lock);
}
static EarlyFrame early_take(const NvnTexture *t) {  // (its frame, if any; .rgba is the caller's then)
    EarlyFrame e = {0};
    if (!__atomic_load_n(&g_nearly, __ATOMIC_RELAXED)) return e;
    pthread_mutex_lock(&early_lock);
    for (int i = 0; i < EARLY_MAX; i++)
        if (g_early[i].t == t) { e = g_early[i]; g_early[i] = (EarlyFrame){0}; g_nearly--; break; }
    pthread_mutex_unlock(&early_lock);
    return e;
}

static TexBackend *tex_backend(NvnTexture *t) {
    TexBackend *b = t->backend;
    if (b) {
        if (b->scalable && (b->sx != g_rs_x || b->sy != g_rs_y)) {  // output resolution changed: reallocate
            VkImage old = b->image;
            uint32_t ow = b->width, oh = b->height, olevels = b->levels;
            VkFormat ofmt = b->format;
            destroy_image(b);  // (the old image is freed once the submissions that may use it are done: after the copy)
            create_image(t, b);
            rescale_copy(b, old, ow, oh, olevels, ofmt);
        }
        return b;
    }
    vk_collect_dead();
    b = calloc(1, sizeof *b);
    b->scalable = tex_scalable(t);
    create_image(t, b);
    t->backend = b;
    live_add(t, b);
    EarlyFrame e = early_take(t);  // (a movie frame that came before the image: uploaded at its first use, vk_tex)
    if (e.rgba) {
        b->pending_rgba = e.rgba, b->pending_w = e.w, b->pending_h = e.h, b->pending_stride = e.stride, b->gpu_owned = true;
        static int nlog;
        if (nlog++ < 3) LOG("[vk] movie frame %ux%u kept for texture %p until its image was made (frame %llu)\n", e.w, e.h,
                            (void *)t, (unsigned long long)renderer_present_count());
    }
    static int64_t w = -1;  // (debug) NX_LOG_RT_ADDR: an image made for the watched storage, and what the storage holds
    if (w < 0) w = getenv("NX_LOG_RT_ADDR") ? (int64_t)strtoull(getenv("NX_LOG_RT_ADDR"), NULL, 16) : 0;
    if (w && t->addr == (uint64_t)w) {
        uint64_t total = tegra_total_size(&t->layout), nz = 0;
        for (uint64_t k = 0; k < total; k++) nz += ((const uint8_t *)GP(t->addr))[k] != 0;
        LOG("[rt]   frame %llu: image made for %llx (tex %p): its storage %.1f%% non-zero bytes\n",
            (unsigned long long)renderer_present_count(), (unsigned long long)t->addr, (void *)t, total ? 100.0 * nz / total : 0.0);
    }
    return b;
}

static void texpack_drop(const NvnTexture *t, uint64_t h);
void backend_texture_destroyed(NvnTexture *t) {
    TexBackend *b = t->backend;
    free(early_take(t).rgba);  // (a frame that never got its image: not for the next texture at this address)
    if (b && b->pack_wait) texpack_drop(t, b->pack_wait);  // (its pack image, being read: not kept for nobody)
    if (b && ENV("NX_LOG_RT_ADDR") && t->addr == strtoull(ENV("NX_LOG_RT_ADDR"), NULL, 16))  // (debug)
        LOG("[rt]   frame %llu: image of %llx released (tex %p)\n", (unsigned long long)renderer_present_count(),
            (unsigned long long)t->addr, (void *)t);
    if (b) {
        extern void vk_alias_texture_destroyed(NvnTexture *t);  // (exec.c copy aliases: a source's contents handed over)
        vk_alias_texture_destroyed(t);
        live_remove(b);
        destroy_image(b);
        free(b->pending_rgba);
        free(b);
    }
    t->backend = NULL;
}

// Images of live objects over a shared storage that nothing has used for a while, when another object over that storage
// holds the same or newer texels (exec.c storage_sync copies them back if this one is used again). Luigi's Mansion 3's
// dynamic resolution keeps an object for every size from 1920x1080 down to 1600x900 over each of its targets' memory and
// walks through them as the GPU time changes: an image for each size it had used - 9.7 GB of VRAM after a few minutes,
// 3.8 GB more spilled into system memory, every pass ~50x slower on the GPU, so it lowered the resolution again (new
// sizes, more images) and stayed at 10-15 fps. NX_TRIM_IDLE=<presents>: how long unused (default 60; 0 off).
static void upload_ahead(void);
void backend_textures_trim(void) {
    upload_ahead();
    static int64_t idle = -1;
    if (idle < 0) idle = getenv("NX_TRIM_IDLE") ? atoll(getenv("NX_TRIM_IDLE")) : 60;
    extern int g_nvn_shared_storage;
    uint64_t now = renderer_present_count();
    static uint64_t last;
    if (!idle || !g_nvn_shared_storage || now - last < 30) return;
    last = now;
    extern int nvn_texture_storage_siblings(NvnTexture *t, NvnTexture **out, int max);
    int n = 0;
    uint64_t bytes = 0;
    for (int i = g_nlive; i-- > 0;) {  // (backend_texture_destroyed moves the last entry into the freed slot: walk down)
        NvnTexture *t = g_live[i];
        TexBackend *b = t->backend;
        if (!t->shared_storage || !b || !b->image || b->presented || b->pending_rgba || now - b->used_frame < (uint64_t)idle) continue;
        if (b->gpu_owned && !b->wseq) continue;  // (drawn without storage_written's stamp: its texels may be the only copy)
        NvnTexture *sib[64];
        int ns = nvn_texture_storage_siblings(t, sib, 64), k = 0;
        while (k < ns && !(sib[k]->backend && ((TexBackend *)sib[k]->backend)->image && ((TexBackend *)sib[k]->backend)->wseq >= b->wseq)) k++;
        if (k == ns) continue;  // (no other image holds what this one does)
        VmaAllocationInfo ai;
        vmaGetAllocationInfo(g_vk.vma, b->mem, &ai);
        bytes += ai.size;
        n++;
        backend_texture_destroyed(t);
    }
    static uint64_t total_n, total_bytes;
    total_n += n, total_bytes += bytes;
    static int nlog;
    if (n && (nlog++ < 10 || getenv("NX_LOG_TRIM")))
        LOG("[vk] trim: %d idle images over shared storage released (%.1f MB; %llu, %.0f MB so far)\n", n, bytes / 1048576.0,
            (unsigned long long)total_n, total_bytes / 1048576.0);
}

// Reboot (device.c backend_reset; GPU idle): every game texture and its views go.
void vk_textures_reset(void) {
    int n = g_nlive;
    extern void vk_alias_reset(void);
    vk_alias_reset();
    while (g_nlive > 0) backend_texture_destroyed(g_live[g_nlive - 1]);
    vk_collect_dead();
    LOG("[vk] reboot: %d textures released\n", n);
}

// ================================================================== uploads (same change detection as metal.m)
static uint64_t full_hash_budget, full_hash_budget_frame;

// Four independent lanes (one serial multiply chain ran at ~1.5 bytes/cycle; dynamic textures are hashed every
// frame). Values are only compared within a run.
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

static pthread_mutex_t pending_lock = PTHREAD_MUTEX_INITIALIZER;

static void upload_pending(TexBackend *b) {
    pthread_mutex_lock(&pending_lock);
    void *px = b->pending_rgba;
    uint32_t w = b->pending_w, h = b->pending_h, stride = b->pending_stride;
    b->pending_rgba = NULL;
    pthread_mutex_unlock(&pending_lock);
    if (!px) return;
    static int nlog;
    if (ENV("NX_LOG_MOVIE") && nlog < (atoi(ENV("NX_LOG_MOVIE")) > 1 ? atoi(ENV("NX_LOG_MOVIE")) : 3))  // (=<n>: the first n)
        nlog++, LOG("[vk] frame %llu: pending rgba %ux%u applied to %p (image %ux%u)\n", (unsigned long long)renderer_present_count(),
                    w, h, (void *)b, b->width, b->height);
    if (w > b->width) w = b->width;
    if (h > b->height) h = b->height;
    VkSpan s = vk_transient_copy(px, (uint64_t)stride * h, 16);
    free(px);
    VkBufferImageCopy rg = {.bufferOffset = s.off, .bufferRowLength = stride / 4,
                            .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {w, h, 1}};
    VkCommandBuffer cb = vk_upload_cmd();
    vk_dl_note_upload((void *)b->image, rg.imageExtent.width, rg.imageExtent.height, rg.imageSubresource.mipLevel);
    vk_texwrite_note("upload", b->width, b->height, rg.imageSubresource.mipLevel);
                vkCmdCopyBufferToImage(cb, s.buf, b->image, VK_IMAGE_LAYOUT_GENERAL, 1, &rg);
}

// ================================================================== texture packs
// Replacement textures (game.toml [video] texture_pack, made by tools/texpipe; NX_TEXTURE_PACK=<dir> overrides, =""
// turns it off): <pack>/<key>.dds, key = this file's hash_full of the guest texture's whole storage (every level
// and layer, the upload below computes it anyway) mixed with its size (texpack_key). A texture whose first upload
// has a pack image gets that image instead (any size, BC7 / BC5 / BC4 (UNORM or SNORM) / BC3 / BC1 / RGBA8 with its
// own mips; <key>.dds.zst: the same DDS in a zstd frame, what tools/texpipe writes). Four-channel pack images hold
// what the game's view shows (channel selectors applied), so they are viewed unswizzled; one / two channel ones
// (BC4 / BC5) hold the texture's own channels and are viewed with the game's swizzle, as the guest image is. Their
// size over the guest's is the texture's scale (texelFetch and textureSize, as for scaled render targets). Contents
// that change later, or a texture the GPU renders into, go back to the guest's. NX_TEXPACK_LOG=<file>: every
// upload's key.
typedef struct {
    uint64_t h;
    bool zst;  // <key>.dds.zst
} PackFile;
static PackFile *g_pack;  // the pack's files, sorted by hash
static size_t g_npack;
// <pack>/selectors.txt ("<hash> <s0s1s2s3>", texpipe pack): the selectors a four channel image has baked in, where they
// aren't the identity. The game may keep them on its views and make the texture R,G,B,A (Mario Kart 8 Deluxe: R8 / RG8
// / BC5 luminance + alpha read through (1,1,1,R) / (R,R,R,G) views): those views then map through these, not the
// texture's selectors - mapped through those, (R,R,R,G) took the baked image's R as alpha (white squares on the
// character select's cursor, the item box's roulette gone).
typedef struct {
    uint64_t h;
    uint8_t sel[4];
} PackSel;
static PackSel *g_psel;  // sorted by hash
static size_t g_npsel;
static char g_pack_dir[1024];
static int g_pack_state;  // 0 not looked at, 1 on, -1 off
static FILE *g_pack_log;
static int g_pack_hits;

static int cmp_pack(const void *a, const void *b) {
    uint64_t x = ((const PackFile *)a)->h, y = ((const PackFile *)b)->h;
    return x < y ? -1 : x > y;
}

static void texpack_add(const char *name, bool is_dir, uint64_t size, void *arg) {
    (void)arg, (void)size;
    char *end;
    uint64_t h = strtoull(name, &end, 16);
    if (is_dir || end - name != 16 || (strcmp(end, ".dds") && strcmp(end, ".dds.zst"))) return;
    static size_t cap;
    if (g_npack == cap) { cap = cap ? cap * 2 : 4096; g_pack = realloc(g_pack, cap * sizeof *g_pack); }
    g_pack[g_npack++] = (PackFile){h, end[4] != 0};
}

static bool texpack_on(void) {
    if (g_pack_state) return g_pack_state > 0;
    g_pack_state = -1;
    const char *e = getenv("NX_TEXPACK_LOG");
    if (e && *e) g_pack_log = fopen(e, "w");
    const char *dir = getenv("NX_TEXTURE_PACK");
    if (!dir) dir = g_game_texture_pack;
    if (!dir || !*dir || !strcmp(dir, "0")) return false;
    snprintf(g_pack_dir, sizeof g_pack_dir, "%s", dir);
    os_dir_each(dir, texpack_add, NULL);  // (<16 hex digits>.dds / .dds.zst)
    qsort(g_pack, g_npack, sizeof *g_pack, cmp_pack);
    char sp[1100];
    snprintf(sp, sizeof sp, "%s/selectors.txt", dir);
    FILE *sf = fopen(sp, "r");
    if (sf) {
        char line[64], s[8];
        unsigned long long h;
        size_t cap = 0;
        while (fgets(line, sizeof line, sf)) {
            if (sscanf(line, "%llx %7s", &h, s) != 2 || strlen(s) != 4) continue;
            if (g_npsel == cap) { cap = cap ? cap * 2 : 1024; g_psel = realloc(g_psel, cap * sizeof *g_psel); }
            PackSel *p = &g_psel[g_npsel++];
            p->h = h;
            for (int i = 0; i < 4; i++) p->sel[i] = s[i] >= '0' && s[i] <= '5' ? (uint8_t)(s[i] - '0') : (uint8_t)(2 + i);
        }
        fclose(sf);
        qsort(g_psel, g_npsel, sizeof *g_psel, cmp_pack);  // (the hash first, as in PackFile)
    }
    LOG("[texpack] %s: %zu textures (%zu with baked selectors)\n", dir, g_npack, g_npsel);
    if (g_npack) g_pack_state = 1;
    return g_pack_state > 0;
}

static const PackFile *texpack_find(uint64_t h) {
    size_t lo = 0, hi = g_npack;
    while (lo < hi) {
        size_t m = (lo + hi) / 2;
        if (g_pack[m].h < h) lo = m + 1;
        else hi = m;
    }
    return lo < g_npack && g_pack[lo].h == h ? &g_pack[lo] : NULL;
}

static const uint8_t *texpack_sel(uint64_t h) {
    size_t lo = 0, hi = g_npsel;
    while (lo < hi) {
        size_t m = (lo + hi) / 2;
        if (g_psel[m].h < h) lo = m + 1;
        else hi = m;
    }
    return lo < g_npsel && g_psel[lo].h == h ? g_psel[lo].sel : NULL;
}

// A pack file's DDS bytes (malloc'd; a .dds.zst decompressed), NULL if it can't be read.
static uint8_t *texpack_read(const char *path, bool zst, size_t *n) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *d = len > 0 ? malloc((size_t)len) : NULL;
    bool ok = d && fread(d, 1, (size_t)len, f) == (size_t)len;
    fclose(f);
    if (!ok) { free(d); return NULL; }
    *n = (size_t)len;
    if (!zst) return d;
    unsigned long long size = ZSTD_getFrameContentSize(d, (size_t)len);  // (texpipe writes the size into the frame)
    uint8_t *out = size && size < (1ull << 32) ? malloc((size_t)size) : NULL;
    size_t got = out ? ZSTD_decompress(out, (size_t)size, d, (size_t)len) : 0;
    free(d);
    if (!out || ZSTD_isError(got) || got != size) { free(out); return NULL; }
    *n = got;
    return out;
}

// ---- pack images read off the backend thread. A texture's first upload used to read its pack file and decompress it
// there and then (Smash's 4K pack: tens of MB a texture, thousands of them in a loading screen, the frames standing
// still for it). Now the guest's own image is uploaded, the file goes to the loader threads, and the texture changes
// over to the pack image at its next check once it is read (texpack_poll) - unless its contents changed meanwhile.
// Frame replays and NX_TEXPACK_SYNC=1 read in place (a replay is the same every time).
enum { TPJ_QUEUED = 1, TPJ_READY, TPJ_FAILED };
typedef struct {
    uint64_t key;
    int state;
    bool zst;
    char *path;
    uint8_t *data;
    size_t n;
} PackJob;
#define TPJ_TAB 8192  // (open addressing by key; a full table reads in place)
static PackJob tpj[TPJ_TAB];
static int tpj_n;
static OsMutex tpj_mx = OS_MUTEX_INIT;
static OsCond tpj_cv = OS_COND_INIT;
static uint64_t tpj_queue[TPJ_TAB];
static unsigned tpj_qput, tpj_qget;

static bool texpack_async(void) {
    static int on = -1;
    if (on < 0) on = !g_fc_replay && !(getenv("NX_TEXPACK_SYNC") && atoi(getenv("NX_TEXPACK_SYNC")));
    return on;
}

static PackJob *tpj_slot(uint64_t key, bool add) {  // (tpj_mx held)
    for (unsigned i = (unsigned)(key * 0x9E3779B97F4A7C15ull >> 51) % TPJ_TAB, k = 0; k < TPJ_TAB; i = (i + 1) % TPJ_TAB, k++) {
        if (tpj[i].state && tpj[i].key == key) return &tpj[i];
        if (!tpj[i].state) {
            if (!add || tpj_n >= TPJ_TAB * 3 / 4) return NULL;
            tpj_n++;
            tpj[i].key = key;
            return &tpj[i];
        }
    }
    return NULL;
}

static void tpj_remove(PackJob *j) {  // (tpj_mx held) - and the run after it moved back, as open addressing wants
    unsigned i = (unsigned)(j - tpj);
    free(j->path);
    memset(j, 0, sizeof *j);
    tpj_n--;
    for (unsigned k = (i + 1) % TPJ_TAB; tpj[k].state; k = (k + 1) % TPJ_TAB) {
        PackJob mv = tpj[k];
        memset(&tpj[k], 0, sizeof mv);
        tpj_n--;
        PackJob *to = tpj_slot(mv.key, true);
        *to = mv;
    }
}

// Pack images' read buffers, freed by the loader threads: tens of MB each, and freeing them gives pages back to the
// OS (NtFreeVirtualMemory) - 11% of the backend thread while a race start changed hundreds of images over
static void *tpj_frees[256];
static int tpj_nfree;
static bool tpj_started;
static void texpack_free_later(void *d) {
    os_mutex_lock(&tpj_mx);
    bool queued = tpj_started && tpj_nfree < 256;
    if (queued) tpj_frees[tpj_nfree++] = d, os_cond_signal(&tpj_cv);
    os_mutex_unlock(&tpj_mx);
    if (!queued) free(d);
}

static void tpj_worker(void *arg) {
    (void)arg;
    os_thread_set_name("texpack loader");
    for (;;) {
        os_mutex_lock(&tpj_mx);
        while (tpj_qget == tpj_qput && !tpj_nfree) os_cond_wait(&tpj_cv, &tpj_mx, -1);
        if (tpj_nfree) {
            void *f = tpj_frees[--tpj_nfree];
            os_mutex_unlock(&tpj_mx);
            free(f);
            continue;
        }
        uint64_t key = tpj_queue[tpj_qget++ % TPJ_TAB];
        PackJob *j = tpj_slot(key, false);
        char *path = j ? j->path : NULL;
        bool zst = j && j->zst;
        if (j) j->path = NULL;
        os_mutex_unlock(&tpj_mx);
        if (!path) continue;
        size_t n = 0;
        uint8_t *d = texpack_read(path, zst, &n);
        free(path);
        os_mutex_lock(&tpj_mx);
        j = tpj_slot(key, false);
        if (j) { j->data = d; j->n = n; j->state = d ? TPJ_READY : TPJ_FAILED; }
        else free(d);
        os_mutex_unlock(&tpj_mx);
    }
}

// false: no room (the caller reads it in place)
static bool texpack_queue(uint64_t key, const char *path, bool zst) {
    static bool started;
    os_mutex_lock(&tpj_mx);
    if (!started) {
        started = tpj_started = true;
        for (int i = 0; i < 4; i++) os_thread_create(tpj_worker, NULL, 1 << 20);
    }
    PackJob *j = tpj_slot(key, true);
    bool ok = j && j->state;  // (queued already, for another texture with the same contents)
    if (j && !j->state && tpj_qput - tpj_qget < TPJ_TAB) {
        j->state = TPJ_QUEUED;
        j->zst = zst;
        j->path = strdup(path);
        tpj_queue[tpj_qput++ % TPJ_TAB] = key;
        os_cond_signal(&tpj_cv);
        ok = true;
    } else if (j && !j->state) {
        tpj_remove(j);
    }
    os_mutex_unlock(&tpj_mx);
    return ok;
}

// 1: key's pack image has been read (the caller owns *d; NULL: the read failed), 0: being read, -1: not queued (taken by
// another texture with the same contents)
static int texpack_take(uint64_t key, uint8_t **d, size_t *n) {
    os_mutex_lock(&tpj_mx);
    PackJob *j = tpj_slot(key, false);
    int done = !j ? -1 : j->state >= TPJ_READY;
    if (done > 0) {
        *d = j->data;
        *n = j->n;
        j->data = NULL;
        tpj_remove(j);
    }
    os_mutex_unlock(&tpj_mx);
    return done;
}

static uint64_t texpack_key(const NvnTexture *t, uint64_t h);
static void texpack_drop(const NvnTexture *t, uint64_t h) {  // (a texture destroyed while its pack image is read)
    os_mutex_lock(&tpj_mx);
    PackJob *j = tpj_slot(texpack_key(t, h), false);
    if (j) {
        free(j->data);
        tpj_remove(j);  // (a loader thread still reading it frees what it reads: the key is gone)
    }
    os_mutex_unlock(&tpj_mx);
}

// DDS (with a DX10 header, as texconv writes BCn) -> Vulkan format, bytes per 4x4 block (0: 4 bytes per texel)
static VkFormat dds_format(const uint8_t *d, size_t n, size_t *data_off, uint32_t *block) {
    if (n < 128 || memcmp(d, "DDS ", 4)) return VK_FORMAT_UNDEFINED;
    uint32_t fourcc;
    memcpy(&fourcc, d + 84, 4);
    *data_off = 128;
    uint32_t dxgi = 0;
    if (fourcc == 0x30315844) {  // "DX10"
        if (n < 148) return VK_FORMAT_UNDEFINED;
        memcpy(&dxgi, d + 128, 4);
        *data_off = 148;
    } else if (fourcc == 0x31545844) dxgi = 71;                         // DXT1
    else if (fourcc == 0x35545844) dxgi = 77;                           // DXT5
    else if (fourcc == 0x31495441 || fourcc == 0x55344342) dxgi = 80;   // ATI1 / BC4U
    else if (fourcc == 0x32495441 || fourcc == 0x55354342) dxgi = 83;   // ATI2 / BC5U
    else if (fourcc == 0x53344342) dxgi = 81;                           // BC4S (texconv's BC4_SNORM)
    else if (fourcc == 0x53354342) dxgi = 84;                           // BC5S (texconv's BC5_SNORM)
    else if (!fourcc) dxgi = 28;                                        // (uncompressed: RGBA8)
    switch (dxgi) {
    case 98: *block = 16; return VK_FORMAT_BC7_UNORM_BLOCK;
    case 99: *block = 16; return VK_FORMAT_BC7_SRGB_BLOCK;
    case 83: *block = 16; return VK_FORMAT_BC5_UNORM_BLOCK;
    case 84: *block = 16; return VK_FORMAT_BC5_SNORM_BLOCK;  // (signed normal maps: texpipe encodes them as they are)
    case 80: *block = 8; return VK_FORMAT_BC4_UNORM_BLOCK;
    case 81: *block = 8; return VK_FORMAT_BC4_SNORM_BLOCK;
    case 77: *block = 16; return VK_FORMAT_BC3_UNORM_BLOCK;
    case 78: *block = 16; return VK_FORMAT_BC3_SRGB_BLOCK;
    case 71: *block = 8; return VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
    case 72: *block = 8; return VK_FORMAT_BC1_RGBA_SRGB_BLOCK;
    case 28: *block = 0; return VK_FORMAT_R8G8B8A8_UNORM;
    case 29: *block = 0; return VK_FORMAT_R8G8B8A8_SRGB;
    case 31: *block = 0; return VK_FORMAT_R8G8B8A8_SNORM;
    default: return VK_FORMAT_UNDEFINED;
    }
}

static uint64_t dds_level_size(uint32_t w, uint32_t h, uint32_t block) {
    return block ? (uint64_t)((w + 3) / 4) * ((h + 3) / 4) * block : (uint64_t)w * h * 4;
}

// Back to the guest's own image (its contents changed, or the GPU renders into it); the caller uploads.
static void texpack_revert(NvnTexture *t, TexBackend *b) {
    if (!b->replaced) return;
    b->replaced = 0;
    b->rep_sx = b->rep_sy = 0;
    b->rep_raw = false;
    memset(b->rep_sel, 0, 4);
    destroy_image(b);
    create_image(t, b);
    b->uploaded = false;
}

static uint64_t texpack_key(const NvnTexture *t, uint64_t h) {
    // NX_TEXPACK_LEVEL0=1 (game.toml [env]): the hash of level 0 alone. Tears of the Kingdom's files keep each level by
    // itself, and what's in the storage after level 0 (the small levels' padding) can't be told from them: whole-storage
    // keys matched nothing, level 0 matches. Kept in the backend: a destroyed texture's memory may be something else.
    static int level0 = -1;
    if (level0 < 0) level0 = getenv("NX_TEXPACK_LEVEL0") != NULL;
    TexBackend *b = (TexBackend *)t->backend;
    if (level0 && b) {
        if (!b->pack_l0) {
            uint64_t n = t->layout.levels > 1 ? tegra_level(&t->layout, 1).offset : tegra_layer_size(&t->layout);
            b->pack_l0 = hash_full((const uint8_t *)GP(t->addr), n);
        }
        h = b->pack_l0;
    }
    return h ^ ((((uint64_t)t->width << 32) | t->height) * 0x9E3779B97F4A7C15ull);
}

static bool texpack_build(NvnTexture *t, TexBackend *b, uint64_t h, uint64_t key, uint8_t *d, size_t n);

// (exec.c copy_buffer_to_texture) the GPU is about to write the game's texels into this texture: its own image again,
// for good. Its memory never changes (the copy is the GPU's), so the pack image would stay - and take the copy's
// blocks (the guest's format, the guest's size) into an image of another format and size.
void vk_texpack_drop(NvnTexture *t) {
    TexBackend *b = tex_backend(t);
    static int nlog;
    if ((b->replaced || b->pack_wait) && nlog++ < 16)
        LOG("[texpack] %ux%u fmt %#x at %llx: written by a copy, the guest's image\n", t->width, t->height, t->format,
            (unsigned long long)t->addr);
    b->pack_never = true;
    b->pack_wait = 0;
    texpack_revert(t, b);
}
static bool texpack_queue(uint64_t key, const char *path, bool zst);
static int texpack_take(uint64_t key, uint8_t **d, size_t *n);
static bool texpack_budget_left(void);

static bool texpack_apply(NvnTexture *t, TexBackend *b, uint64_t h, uint64_t total) {
    if (g_pack_log) {
        fprintf(g_pack_log, "%016llx %ux%u fmt %#x levels %u layers %u depth %u bh %u target %u bytes %llu\n",
                (unsigned long long)texpack_key(t, h), t->width, t->height, t->format, t->layout.levels, t->layout.layers, t->depth,
                t->layout.block_height_log2, t->target, (unsigned long long)total);
    }
    if (!texpack_on() || b->gpu_owned || b->pack_never || b->scalable || b->samples > 1 || (t->target != 1 && t->target != 4) ||
        b->layers != 1)
        return false;
    // the pack's key: the data hash and the texture's size (identical bytes, e.g. all-zero storage, in textures of
    // other sizes are other textures); tools/texpipe/rthash.py computes the same
    uint64_t key = texpack_key(t, h);
    const PackFile *pf = texpack_find(key);
    if (!pf) return false;
    char path[1200];
    snprintf(path, sizeof path, "%s/%016llx.dds%s", g_pack_dir, (unsigned long long)key, pf->zst ? ".zst" : "");
    if (!texpack_async()) {  // (frame replays, NX_TEXPACK_SYNC=1: read here, as before)
        size_t n = 0;
        uint8_t *d = texpack_read(path, pf->zst, &n);
        return texpack_build(t, b, h, key, d, n);
    }
    uint8_t *d = NULL;
    size_t n = 0;
    if (texpack_budget_left() && texpack_take(key, &d, &n) > 0) return texpack_build(t, b, h, key, d, n);
    if (!texpack_queue(key, path, pf->zst)) {  // (no room: in place)
        d = texpack_read(path, pf->zst, &n);
        return texpack_build(t, b, h, key, d, n);
    }
    b->pack_wait = h;  // (the guest's image until it is read: texpack_poll)
    return false;
}

// A texture whose pack image the loader threads are reading: changed over to it once it is read, unless its contents
// changed meanwhile (then the guest's image stays, as for a texture the pack doesn't have).
//
// At most NX_TEXPACK_FRAME_MB (default 32) MB of pack images change over in one frame: each is copied whole into the
// upload ring and its decompressed buffer freed, here on the backend thread - Mario Kart 8 Deluxe's race start had
// ~900 MB of them ready at once and stood still for most of a second. The rest wait for the frames after, showing the
// guest's image meanwhile.
static uint64_t g_pack_frame, g_pack_frame_bytes;
static bool texpack_budget_left(void) {
    static uint64_t budget;
    if (!budget) {
        const char *e = getenv("NX_TEXPACK_FRAME_MB");
        budget = (uint64_t)(e && atoi(e) > 0 ? atoi(e) : 32) << 20;
    }
    uint64_t f = vk_frame_counter();
    if (f != g_pack_frame) g_pack_frame = f, g_pack_frame_bytes = 0;
    return g_pack_frame_bytes < budget;
}

static void texpack_poll(NvnTexture *t, TexBackend *b) {
    uint64_t h = b->pack_wait;
    if (b->data_hash != h || b->dynamic || b->replaced) { b->pack_wait = 0; return; }
    if (!texpack_budget_left()) return;  // (this frame's share changed over already: a later frame)
    uint64_t key = texpack_key(t, h);
    uint8_t *d = NULL;
    size_t n = 0;
    int r = texpack_take(key, &d, &n);
    if (!r) return;
    if (r < 0) {  // (another texture took it: read again for this one)
        const PackFile *pf = texpack_find(key);
        char path[1200];
        if (pf) snprintf(path, sizeof path, "%s/%016llx.dds%s", g_pack_dir, (unsigned long long)key, pf->zst ? ".zst" : "");
        if (!pf || !texpack_queue(key, path, pf->zst)) b->pack_wait = 0;
        return;
    }
    b->pack_wait = 0;
    texpack_build(t, b, h, key, d, n);
}

static bool texpack_build(NvnTexture *t, TexBackend *b, uint64_t h, uint64_t key, uint8_t *d, size_t n) {
    g_pack_frame_bytes += n;  // (texpack_budget_left)
    char path[64];
    snprintf(path, sizeof path, "%016llx", (unsigned long long)key);
    bool ok = d != NULL;
    size_t off = 0;
    uint32_t block = 0, w = 0, hh = 0, levels = 1;
    VkFormat vf = ok ? dds_format(d, n, &off, &block) : VK_FORMAT_UNDEFINED;
    if (vf != VK_FORMAT_UNDEFINED) {
        memcpy(&hh, d + 12, 4);
        memcpy(&w, d + 16, 4);
        memcpy(&levels, d + 28, 4);
        if (!levels) levels = 1;
        uint64_t need = 0;
        for (uint32_t lv = 0; lv < levels; lv++) need += dds_level_size(w >> lv ? w >> lv : 1, hh >> lv ? hh >> lv : 1, block);
        if (!w || !hh || off + need > n || !format_supports(vf, VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)) vf = VK_FORMAT_UNDEFINED;
    }
    if (vf == VK_FORMAT_UNDEFINED) {
        static int nbad;
        if (nbad++ < 8) LOG("[texpack] %s: not a usable DDS\n", path);
        free(d);
        return false;
    }
    destroy_image(b);
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = vf,
                            .extent = {w, hh, 1}, .mipLevels = levels, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                            .tiling = VK_IMAGE_TILING_OPTIMAL,
                            .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                            .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &b->image, &b->mem, NULL));
    b->format = vf;
    b->width = w;
    b->height = hh;
    b->depth = 1;
    b->levels = levels;
    b->aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    b->astc_bw = b->astc_bh = 0;
    VkCommandBuffer cb = vk_upload_cmd();
    vk_image_init_layout(cb, b->image, VK_IMAGE_ASPECT_COLOR_BIT);
    size_t at = off;
    for (uint32_t lv = 0; lv < levels; lv++) {
        uint32_t lw = w >> lv ? w >> lv : 1, lh = hh >> lv ? hh >> lv : 1;
        uint64_t sz = dds_level_size(lw, lh, block);
        VkSpan s = vk_transient_copy(d + at, sz, 16);
        VkBufferImageCopy rg = {.bufferOffset = s.off, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, lv, 0, 1},
                                .imageExtent = {lw, lh, 1}};
        vkCmdCopyBufferToImage(cb, s.buf, b->image, VK_IMAGE_LAYOUT_GENERAL, 1, &rg);
        at += sz;
    }
    texpack_free_later(d);
    b->replaced = h;
    b->rep_sx = (float)w / (float)(t->width ? t->width : 1);
    b->rep_sy = (float)hh / (float)(t->height ? t->height : 1);
    b->rep_raw = vf == VK_FORMAT_BC4_UNORM_BLOCK || vf == VK_FORMAT_BC4_SNORM_BLOCK || vf == VK_FORMAT_BC5_UNORM_BLOCK ||
                 vf == VK_FORMAT_BC5_SNORM_BLOCK;  // (the texture's own channels: viewed with its swizzle)
    const uint8_t *sel = b->rep_raw ? NULL : texpack_sel(key);
    if (sel) memcpy(b->rep_sel, sel, 4);
    else memset(b->rep_sel, 0, 4);
    if (g_pack_hits++ < 16)
        LOG("[texpack] %016llx: %ux%u fmt %#x -> %ux%u (%u levels)\n", (unsigned long long)key, t->width, t->height, t->format, w,
            hh, levels);
    return true;
}

uint64_t prof_tex_checks, prof_tex_samples, prof_tex_full, prof_tex_full_bytes, prof_tex_dyn, prof_tex_watch_skips;
// A level's block-linear texels to linear rows on a few threads (the calling one too), by rows of GOBs - each row's
// destination is its own: Mario Kart 8 Deluxe's race start uploads ~200 MB of new textures in one frame, ~120 ms of
// it here on the backend thread alone. Levels under 1 MB stay on this thread (waking the pool costs more).
// NX_DESWIZZLE_THREADS=<n> (0: none).
typedef struct {
    const uint8_t *src;
    uint8_t *dst;
    uint32_t wb, hb, d, bpb, bh, bd, rows, step;
    volatile long next, done;
} DeswzJob;
static OsMutex dz_lock = OS_MUTEX_INIT;
static OsCond dz_cond = OS_COND_INIT;
static DeswzJob *dz_job;
static uint64_t dz_gen;
static int dz_active, dz_workers = -1;

static void dz_run(DeswzJob *j) {
    long r;
    while ((r = __atomic_fetch_add(&j->next, (long)j->step, __ATOMIC_RELAXED)) < (long)j->rows) {
        uint32_t r1 = (uint32_t)r + j->step < j->rows ? (uint32_t)r + j->step : j->rows;
        tegra_deswizzle_rows(j->src, j->dst, j->wb, j->hb, j->d, j->bpb, j->bh, j->bd, (uint32_t)r, r1);
        __atomic_fetch_add(&j->done, (long)(r1 - (uint32_t)r), __ATOMIC_RELEASE);
    }
}

static void dz_worker(void *arg) {
    (void)arg;
    os_thread_set_name("deswizzle");
    uint64_t seen = 0;
    for (;;) {
        os_mutex_lock(&dz_lock);
        while (!dz_job || dz_gen == seen) os_cond_wait(&dz_cond, &dz_lock, -1);
        DeswzJob *j = dz_job;
        seen = dz_gen;
        dz_active++;
        os_mutex_unlock(&dz_lock);
        dz_run(j);
        os_mutex_lock(&dz_lock);
        dz_active--;
        os_mutex_unlock(&dz_lock);
    }
}

static void deswizzle_level(const uint8_t *src, uint8_t *dst, uint32_t wb, uint32_t hb, uint32_t d, uint32_t bpb, uint32_t bh,
                            uint32_t bd) {
    uint32_t rows = (hb + 7) / 8;
    uint64_t bytes = (uint64_t)wb * bpb * hb * d;
    bool pooled = false;
    DeswzJob j = {src, dst, wb, hb, d, bpb, bh, bd, rows, 0, 0, 0};
    if (bytes >= (1u << 20) && rows >= 8) {
        os_mutex_lock(&dz_lock);
        if (dz_workers < 0) {
            const char *e = getenv("NX_DESWIZZLE_THREADS");
            int c = e ? atoi(e) : os_cpu_count() / 4;
            dz_workers = c < 0 ? 0 : c > 6 ? 6 : c;
            for (int i = 0; i < dz_workers; i++) os_thread_create(dz_worker, NULL, 256 << 10);
        }
        if (dz_workers && !dz_job) {
            j.step = rows / (uint32_t)(4 * (dz_workers + 1)) ? rows / (uint32_t)(4 * (dz_workers + 1)) : 1;
            dz_job = &j;
            dz_gen++;
            pooled = true;
            os_cond_broadcast(&dz_cond);
        }
        os_mutex_unlock(&dz_lock);
    }
    if (!pooled) {
        tegra_deswizzle(src, dst, wb, hb, d, bpb, bh, bd);
        return;
    }
    dz_run(&j);
    while (__atomic_load_n(&j.done, __ATOMIC_ACQUIRE) < (long)rows) os_yield();
    os_mutex_lock(&dz_lock);  // (the job is on this stack: no worker may still hold it once this returns)
    dz_job = NULL;
    os_mutex_unlock(&dz_lock);
    while (__atomic_load_n(&dz_active, __ATOMIC_ACQUIRE)) os_yield();
}

static bool all_zero(const uint8_t *p, uint64_t n) {
    return !p[0] && !memcmp(p, p + 1, n - 1);
}

static void upload_texture(NvnTexture *t, TexBackend *b) {
    if (b->unbacked) return;  // (a sparse image: nothing bound)
    if (!t->addr || t->target == 10) return;
    if (b->pack_wait && b->uploaded) texpack_poll(t, b);
    uint64_t frame = vk_frame_counter();
    if (b->uploaded && b->checked_frame == frame) return;
    static int every = -1;  // NX_VK_TEX_EVERY_FRAME=1: (debug) every texture checked at every use, not 1 frame in 8
    if (every < 0) every = getenv("NX_VK_TEX_EVERY_FRAME") != NULL;
    if (!every && b->uploaded && !b->dynamic && !b->recheck && !b->ahead && ((frame + ((uintptr_t)b >> 6)) & 7)) return;
    const FormatInfo *fi = t->layout.fmt;
    if (!fi || !fi->bpb) return;
    VkFmt mf = fmt_of(t->format);
    uint64_t total = tegra_total_size(&t->layout);
    // Texels live in the guest heaps (HLE_HEAP .. GUEST_HI in rt64.h) or in memory nn::os's virtual address manager
    // mapped in the alias region (Smash's allocator); anything else is not CPU texture data
    bool in_heaps = t->addr >= HLE_HEAP && t->addr + total <= GUEST_HI;
    bool in_alias = t->addr >= ALIAS_BASE && t->addr + total <= ALIAS_BASE + ALIAS_SIZE;
    if (in_alias && !g_fc_replay) {
        extern bool kernel_alias_readable(uint64_t addr, uint64_t size);
        if (!kernel_alias_readable(t->addr, total)) {  // (part of it never mapped yet: not committed, a fault to read)
            static int nlog;
            if (nlog++ < 4)
                LOG("[tex] not uploading %ux%ux%u fmt %#x yet: storage %llx (%llu bytes) is not all mapped\n", t->width,
                    t->height, t->depth, t->format, (unsigned long long)t->addr, (unsigned long long)total);
            return;
        }
    }
    if (!in_heaps && !in_alias) {
        static int nlog;
        if (nlog++ < 4)
            LOG("[tex] not uploading %ux%u fmt %#x: storage %llx (%llu bytes) is outside the heaps\n", t->width, t->height,
                t->format, (unsigned long long)t->addr, (unsigned long long)total);
        return;
    }
    if (g_fc_replay) {  // (a frame replay has only the memory its capture kept: a target first drawn in the frame, its
        extern bool os_readable(uint64_t addr, uint64_t size);  // storage never read live, isn't there - LM3's replays crashed)
        if (!os_readable(t->addr, total)) return;
    }
    b->checked_frame = frame;
    prof_tex_checks++;
    if (ENV("NX_TEX_STAT") && t->format == atoi(ENV("NX_TEX_STAT")) && frame % 300 == 0) {  // (debug)
        const uint8_t *m = (const uint8_t *)GP(t->addr);
        uint64_t nz = 0;
        for (uint64_t i = 0; i < total; i++) nz += m[i] != 0;
        LOG("[tex] stat %ux%u fmt %#x at %llx: %llu of %llu bytes non-zero\n", t->width, t->height, t->format,
            (unsigned long long)t->addr, (unsigned long long)nz, (unsigned long long)total);
    }
    if (t->flags & 0x10) b->dynamic = true;
    if (full_hash_budget_frame != frame) { full_hash_budget_frame = frame; full_hash_budget = 4 << 20; }
    const uint8_t *mem = (const uint8_t *)GP(t->addr);
    static int always_full = -1;
    if (always_full < 0) always_full = getenv("NX_TEX_FULLHASH") ? 1 : 0;
    bool full = b->dynamic || !b->uploaded || always_full || b->recheck;
    bool periodic = frame - b->full_frame >= 120 && full_hash_budget >= total;  // (safety net: a full hash now and then)
    if (!full && periodic) { full = true; full_hash_budget -= total; }
    if (!b->tp) b->tp = texpatch_identify(t) + 1;  // (button prompts / Hero Mode icon: re-uploaded when their look changes)
    bool restyle = b->tp > 0 && b->uploaded && b->tp_gen != texpatch_generation();
    // The OS's page write tracking (exec.c vk_pages_changed, shared with the vertex cache): texture memory the CPU
    // hasn't written since the last check is not hashed at all (dynamic textures were fully hashed every frame,
    // ~2.4 MB a frame in the overworld). The periodic full hash stays as a safety net. NX_VK_TEX_WATCH=0: off.
    static int watch = -1;
    if (watch < 0) { const char *e = getenv("NX_VK_TEX_WATCH"); watch = !e || atoi(e) != 0; }
    if (watch && !always_full) {
        extern int vk_pages_changed(uint64_t addr, uint64_t size, uint32_t since, uint32_t *now);
        uint32_t now = 0;
        int ch = vk_pages_changed(t->addr, total, b->wgen, &now);
        if (ch >= 0) {
            b->wgen = now;
            if (!ch && b->uploaded && !restyle && !b->recheck) {
                b->ahead = false;
                if (!periodic) { prof_tex_watch_skips++; return; }
                if (b->dynamic) full_hash_budget -= total;  // (the others took theirs above)
            }
        }
    }
    if (!full && !restyle && !b->ahead) {
        prof_tex_samples++;
        uint64_t sh = fnv_sample(mem, total);
        if (sh == b->sample_hash) return;
    }
    prof_tex_full++; prof_tex_full_bytes += total; if (b->dynamic) prof_tex_dyn++;
    nx_event_add(NXE_TEX_UPLOAD_BYTES, total);
    uint64_t h = hash_full(mem, total);
    b->full_frame = frame;
    b->sample_hash = fnv_sample(mem, total);
    if (b->replaced && h != b->replaced) texpack_revert(t, b);  // (texture pack: contents changed, the guest's again)
    if (b->uploaded && h == b->data_hash && !restyle) return;
    if (b->uploaded && h != b->data_hash && !b->recheck && !b->ahead) b->dynamic = true;
    b->recheck = b->ahead = false;
    if (!b->uploaded && !b->dynamic && texpack_apply(t, b, h, total)) {  // (a texture pack image instead)
        b->data_hash = h;
        b->uploaded = true;
        return;
    }
    if (b->tp > 0) b->tp_gen = texpatch_generation();
    bool first = !b->uploaded;
    b->data_hash = h;
    b->uploaded = true;
    if (b->format != mf.vf && !b->astc_bw) return;  // unsupported format: nothing sensible to copy
    VkCommandBuffer cb = vk_upload_cmd();
    // (a new target read before it is drawn: Mario Kart 8 Deluxe's race start sent 96 MB of zeros)
    if (first && total >= (1u << 20) && fi->bw == 1 && !mf.expand_rgb && b->aspect == VK_IMAGE_ASPECT_COLOR_BIT && !b->astc_bw && all_zero(mem, total)) {
        VkClearColorValue zero = {0};
        VkImageSubresourceRange rg = {VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
        vkCmdClearColorImage(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &rg);
        return;
    }
    uint32_t layers = t->layout.layers ? t->layout.layers : 1;
    if (layers > b->layers && b->depth == 1) layers = b->layers;
    uint64_t layer_size = tegra_layer_size(&t->layout);
    // pitch-linear rows: NVN_TEXTURE_FLAGS_LINEAR (0x10) or LINEAR_RENDER_TARGET (0x40) - BotW streams each terrain
    // tile's heights and materials as 0x40 textures (stride = a row) and stamps them into its terrain arrays: read as
    // block-linear, every tile came out as stripes, the ground under the water drawn as if see-through
    bool linear = (t->flags & 0x50) != 0;
    uint32_t levels = t->layout.levels < b->levels ? t->layout.levels : b->levels;
    if (b->astc_bw) {  // blocks -> linear block rows -> RGBA8 texels: every level and layer decoded as one batch
        int n = (int)(layers * levels), k = 0;
        AstcItem *items = malloc(sizeof *items * (size_t)n);
        VkBufferImageCopy *rg = malloc(sizeof *rg * (size_t)n);
        VkBuffer *buf = malloc(sizeof *buf * (size_t)n);  // (each span's buffer: the transient ring may change chunks)
        size_t *nb = malloc(sizeof *nb * (size_t)n);
        // The BC3 is encoded into ordinary memory and copied to the span afterwards: the ring is write-combined, and the tile
        // cache reading its copy back from there ran at ~60 MB/s. Ocarina of Time's 1.5 GB after its movie: 27 s of black screen.
        uint8_t **span = malloc(sizeof *span * (size_t)n);
        for (uint32_t layer = 0; layer < layers; layer++) {
            for (uint32_t lv = 0; lv < levels; lv++, k++) {
                LevelLayout l = tegra_level(&t->layout, lv);
                const uint8_t *src = (const uint8_t *)GP(t->addr) + layer * layer_size + l.offset;
                uint8_t *blocks = malloc((uint64_t)l.wb * l.hb * 16);
                if (linear) for (uint32_t y = 0; y < l.hb; y++) memcpy(blocks + (uint64_t)y * l.wb * 16, src + (uint64_t)y * t->stride, l.wb * 16);
                else tegra_deswizzle(src, blocks, l.wb, l.hb, 1, 16, l.block_height_log2, l.block_depth_log2);
                if (b->tp > 0 && layer == 0) texpatch_apply(b->tp - 1, lv, blocks, l.w, l.h, l.wb * 16);
                {   // NX_ASTC_DUMP=<address hex> (debug): that texture's level 0 blocks, in rows, as astc_<address>.bin
                    static uint64_t want = ~0ull;
                    if (want == ~0ull) want = getenv("NX_ASTC_DUMP") ? strtoull(getenv("NX_ASTC_DUMP"), NULL, 16) : 0;
                    if (want && t->addr == want && lv == 0 && layer == 0) {
                        char path[64];
                        snprintf(path, sizeof path, "astc_%llx.bin", (unsigned long long)want);
                        FILE *f = fopen(path, "wb");
                        if (f) fwrite(blocks, 16, (size_t)l.wb * l.hb, f), fclose(f);
                    }
                }
                uint32_t rw = l.w, rh = l.h;
                VkSpan s;
                if (b->astc_bc) {   // (the decode into a scratch image, BC3 into the span)
                    rw = (l.w + 3) & ~3u, rh = (l.h + 3) & ~3u;
                    s = vk_transient((uint64_t)rw * rh, 16);
                    nb[k] = (size_t)l.wb * l.hb * 16;
                    if (astc_bc_try(blocks, nb[k], l.w, l.h, b->astc_bw, b->astc_bh, b->astc_srgb, s.ptr))
                        items[k] = (AstcItem){blocks, 0, 0, NULL, NULL};  // (height 0: no rows for the batch)
                    else
                        items[k] = (AstcItem){blocks, l.w, l.h, malloc((uint64_t)rw * rh * 4), malloc((uint64_t)rw * rh)};
                } else {
                    s = vk_transient((uint64_t)l.w * l.h * 4, 16);
                    items[k] = (AstcItem){blocks, l.w, l.h, s.ptr, NULL};
                }
                buf[k] = s.buf;
                span[k] = s.ptr;
                rg[k] = (VkBufferImageCopy){.bufferOffset = s.off, .bufferRowLength = rw, .bufferImageHeight = rh,
                                            .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, lv, layer, 1},
                                            .imageExtent = {l.w < level_w(b, lv) ? l.w : level_w(b, lv), l.h < level_h(b, lv) ? l.h : level_h(b, lv), 1}};
            }
        }
        uint64_t decode_t0 = os_now_ns();
        astc_decode_batch(items, n, b->astc_bw, b->astc_bh, b->astc_srgb);
        {
            uint64_t ms = (os_now_ns() - decode_t0) / 1000000, todo = 0;
            for (k = 0; k < n; k++) todo += items[k].height != 0;
            if (ms >= 100) LOG("[astc] upload took %llu ms: %ux%u x%u layers, %u levels, fmt %#x, flags %#x, %llu of %d items to decode\n", (unsigned long long)ms, t->width, t->height, layers, levels, t->format, t->flags, (unsigned long long)todo, n);
        }
        for (k = 0; k < n; k++) {
            if (items[k].bc_out) {
                memcpy(span[k], items[k].bc_out, (size_t)rg[k].bufferRowLength * rg[k].bufferImageHeight);
                astc_bc_keep(items[k].blocks, nb[k], items[k].width, items[k].height, b->astc_bw, b->astc_bh, b->astc_srgb, items[k].bc_out);
                free(items[k].rgba_out);
            }
            free((void *)items[k].blocks);
            vk_dl_note_upload((void *)b->image, rg[k].imageExtent.width, rg[k].imageExtent.height, rg[k].imageSubresource.mipLevel);
            vk_texwrite_note("upload", b->width, b->height, rg[k].imageSubresource.mipLevel);
            vkCmdCopyBufferToImage(cb, buf[k], b->image, VK_IMAGE_LAYOUT_GENERAL, 1, &rg[k]);
        }
        free(items), free(rg), free(buf), free(nb), free(span);
        return;
    }
    for (uint32_t layer = 0; layer < layers; layer++) {
        for (uint32_t lv = 0; lv < levels; lv++) {
            LevelLayout l = tegra_level(&t->layout, lv);
            uint32_t row = l.wb * fi->bpb;
            uint64_t sz = (uint64_t)row * l.hb * l.d;
            bool expand = mf.expand_rgb && fi->bpb == 3;
            uint32_t out_row = expand ? l.wb * 4 : row;
            VkSpan s = vk_transient((uint64_t)out_row * l.hb * l.d, 16);
            uint8_t *lin = expand ? malloc(sz) : s.ptr;
            const uint8_t *src = (const uint8_t *)GP(t->addr) + layer * layer_size + l.offset;
            extern bool vk_deswizzle_gpu(uint64_t src, uint64_t src_size, VkSpan dst, uint32_t row_bytes, uint32_t rows,
                                         uint32_t slices, uint32_t th, uint32_t td);
            if (linear) {
                for (uint32_t y = 0; y < l.hb; y++) memcpy(lin + (uint64_t)y * row, src + (uint64_t)y * t->stride, row);
            } else if (expand || (b->tp > 0 && layer == 0) || ENV("NX_DUMP_3D") ||
                       !vk_deswizzle_gpu(t->addr + layer * layer_size + l.offset, tegra_level(&t->layout, lv + 1).offset - l.offset,
                                         s, row, l.hb, l.d, l.block_height_log2, l.block_depth_log2)) {
                // (on the CPU: what it changes or reads after - RGB8 expanded, patched texels, a 3D dump - or what the
                // GPU's whole-sector copy doesn't fit)
                extern uint64_t g_deswz_cpu_bytes, g_deswz_why[4];
                if (expand || (b->tp > 0 && layer == 0)) g_deswz_why[3]++;
                g_deswz_cpu_bytes += (uint64_t)row * l.hb * l.d;
                deswizzle_level(src, lin, l.wb, l.hb, l.d, fi->bpb, l.block_height_log2, l.block_depth_log2);
            }
            if (b->tp > 0 && layer == 0) texpatch_apply(b->tp - 1, lv, lin, l.w, l.h, row);
            if (l.d > 1 && lv == 0 && ENV("NX_DUMP_3D")) {  // (debug) a 3D texture's texels as uploaded
                char path[128];
                snprintf(path, sizeof path, "build/tex3d_%llx_%ux%ux%u_f%x.raw", (unsigned long long)t->addr, l.w, l.h, l.d, t->format);
                FILE *f = fopen(path, "wb");
                if (f) { fwrite(lin, 1, (size_t)l.wb * l.hb * l.d * fi->bpb, f); fclose(f); }
                // (and the level's bytes as the game left them, .src: other block heights / depths tried offline)
                snprintf(path + strlen(path) - 4, 8, ".src");
                if ((f = fopen(path, "wb"))) { fwrite(src, 1, (size_t)tegra_level(&t->layout, lv + 1).offset - l.offset, f); fclose(f); }
                LOG("[tex] 3D upload %s (%s, block height %u depth %u (log2))\n", path, linear ? "linear" : "block linear",
                    l.block_height_log2, l.block_depth_log2);
            }
            if (expand) {  // RGB8 -> RGBA8
                uint8_t *o = s.ptr;
                uint64_t n = (uint64_t)l.wb * l.hb * l.d;
                for (uint64_t i = 0; i < n; i++) { o[i * 4] = lin[i * 3]; o[i * 4 + 1] = lin[i * 3 + 1]; o[i * 4 + 2] = lin[i * 3 + 2]; o[i * 4 + 3] = 255; }
                free(lin);
            }
            uint32_t w = l.w, hh = l.h, d = l.d;
            // the copy stays inside the image's level: a texture allocated at the internal resolution (16:9, render
            // target sized) can still be filled from the CPU - the save slots' screenshots on the title screen. Its
            // full-size data overran the scaled image (only the width was clamped): GPU writes past the allocation,
            // a device loss below 1x after a seed switch.
            if (w > level_w(b, lv)) w = level_w(b, lv);
            if (hh > level_h(b, lv)) hh = level_h(b, lv);
            VkBufferImageCopy rg = {.bufferOffset = s.off, .bufferRowLength = l.wb * fi->bw, .bufferImageHeight = l.hb * fi->bh,
                                    .imageSubresource = {b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : b->aspect, lv,
                                                         b->depth > 1 ? 0 : layer, 1},
                                    .imageExtent = {w, b->base_type == VK_IMAGE_VIEW_TYPE_1D || b->base_type == VK_IMAGE_VIEW_TYPE_1D_ARRAY ? 1 : hh,
                                                    b->depth > 1 ? d : 1}};
            if (b->aspect == (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) continue;  // packed D/S: no CPU layout
            vk_dl_note_upload((void *)b->image, rg.imageExtent.width, rg.imageExtent.height, rg.imageSubresource.mipLevel);
            vk_texwrite_note("upload", b->width, b->height, rg.imageSubresource.mipLevel);
                vkCmdCopyBufferToImage(cb, s.buf, b->image, VK_IMAGE_LAYOUT_GENERAL, 1, &rg);
        }
    }
}

// A level's textures, sent a few at a time while it loads: all at their first draw, the race start of Mario Kart 8 Deluxe
// stood still for half a second. Only when many are waiting: a game that streams a few as it goes sends them when drawn.
#define AHEAD_MAX 8192
#define AHEAD_MIN (16ull << 20)  // bytes waiting
#define AHEAD_NS 4000000         // a frame
static struct { NvnTexture *t; uint64_t bytes; } ahead_q[AHEAD_MAX];  // (textures are never freed: objects.c graveyard)
static uint32_t ahead_head, ahead_tail;
static uint64_t ahead_bytes;
static OsMutex ahead_lock = OS_MUTEX_INIT;
static void ahead_add(NvnTexture *t) {  // (game thread)
    if (t->backend) return;
    os_mutex_lock(&ahead_lock);
    if (ahead_tail - ahead_head < AHEAD_MAX) {
        ahead_q[ahead_tail % AHEAD_MAX].t = t;
        ahead_bytes += ahead_q[ahead_tail++ % AHEAD_MAX].bytes = tegra_total_size(&t->layout);
    }
    os_mutex_unlock(&ahead_lock);
}
static NvnTexture *ahead_next(void) {
    NvnTexture *t = NULL;
    os_mutex_lock(&ahead_lock);
    if (ahead_head != ahead_tail) {
        t = ahead_q[ahead_head % AHEAD_MAX].t;
        ahead_bytes -= ahead_q[ahead_head++ % AHEAD_MAX].bytes;
    }
    os_mutex_unlock(&ahead_lock);
    return t;
}
static void upload_ahead(void) {
    if (g_fc_replay || __atomic_load_n(&ahead_bytes, __ATOMIC_RELAXED) < AHEAD_MIN) return;
    uint64_t t0 = os_now_ns();
    for (NvnTexture *t; os_now_ns() - t0 < AHEAD_NS && (t = ahead_next());) {
        if (t->dead_at || t->backend) continue;
        TexBackend *b = tex_backend(t);
        b->used_frame = renderer_present_count();
        upload_texture(t, b);
        b->ahead = b->uploaded;
        b->checked_frame = 0;
    }
}

static void linear_target_from_storage(NvnTexture *t, TexBackend *b);
TexBackend *vk_tex(NvnTexture *t, bool for_render) {
    if (g_fc_on | g_fc_replay) fc_tex_use(t, for_render, t->backend && ((TexBackend *)t->backend)->gpu_owned);  // (frame capture)
    TexBackend *b = tex_backend(t);
    b->used_frame = renderer_present_count();
    if (b->pending_rgba) upload_pending(b);
    if (for_render) {
        linear_target_from_storage(t, b);
        texpack_revert(t, b);
        rt_promote(t, b);
        b->gpu_owned = true;
    }
    else if (!b->gpu_owned) {
        extern uint64_t prof_up_ns;
        uint64_t t0 = prof_up_ns != ~0ull ? SDL_GetTicksNS() : 0;
        upload_texture(t, b);
        if (prof_up_ns != ~0ull) prof_up_ns += SDL_GetTicksNS() - t0;
    }
    return b;
}

TexBackend *vk_color_twin(TexBackend *b) {
    if (b->ctwin) return b->ctwin;
    VkFormat f = b->format == VK_FORMAT_D16_UNORM ? VK_FORMAT_R16_UNORM : b->format == VK_FORMAT_D32_SFLOAT ? VK_FORMAT_R32_SFLOAT
                                                                                                            : VK_FORMAT_UNDEFINED;
    if (!f || !b->image || b->samples > 1 || b->depth > 1) return NULL;
    TexBackend *c = calloc(1, sizeof *c);
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = f,
                            .extent = {b->width, b->height, 1}, .mipLevels = b->levels, .arrayLayers = b->layers,
                            .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                            .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                     VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                            .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    if (vmaCreateImage(g_vk.vma, &ci, &ai, &c->image, &c->mem, NULL) != VK_SUCCESS) { free(c); return NULL; }
    c->format = f;
    c->usage = ci.usage;
    c->width = b->width; c->height = b->height; c->depth = 1; c->layers = b->layers; c->levels = b->levels; c->samples = 1;
    c->aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    c->base_type = b->layers > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
    c->gpu_owned = true;
    vk_image_init_layout(vk_upload_cmd(), c->image, VK_IMAGE_ASPECT_COLOR_BIT);
    b->ctwin = c;
    return c;
}

// (frame capture, ../capture.h) the backend state a frame starts from, and the same state again in the replay
typedef struct {
    uint8_t has, scalable, presented, gpu_owned, uploaded, dynamic, level_same, level_zero, replaced, pad[7];
    uint64_t touched_frame, frame_cleared, rt_last, rt_prev;
} VkTexCap;
size_t fcb_tex_state_get(NvnTexture *t, void *out, size_t cap) {
    TexBackend *b = t->backend;
    VkTexCap c;
    memset(&c, 0, sizeof c);
    if (cap < sizeof c) return 0;
    if (b) {
        c.has = 1;
        c.scalable = b->scalable; c.presented = b->presented; c.gpu_owned = b->gpu_owned; c.uploaded = b->uploaded;
        c.dynamic = b->dynamic; c.replaced = b->replaced != 0;
        c.level_same = b->level_gen == g_level_gen; c.level_zero = b->level_gen == 0;
        c.touched_frame = b->touched_frame; c.frame_cleared = b->frame_cleared; c.rt_last = b->rt_last; c.rt_prev = b->rt_prev;
    }
    memcpy(out, &c, sizeof c);
    return sizeof c;
}
void fcb_tex_state_set(NvnTexture *t, const void *in, size_t n) {
    VkTexCap c;
    if (!t || n < sizeof c || t->backend) return;
    memcpy(&c, in, sizeof c);
    if (!c.has) return;
    TexBackend *b = calloc(1, sizeof *b);
    b->scalable = c.scalable;
    create_image(t, b);
    t->backend = b;
    live_add(t, b);
    b->presented = c.presented; b->gpu_owned = c.gpu_owned;
    // uploaded: keeps it from being scaled on first use, as it was not; its contents are checked whole at the first
    // use all the same (recheck). A texture pack image is looked up again (as at a first upload).
    b->uploaded = c.uploaded && !c.replaced;
    b->dynamic = c.dynamic;
    b->recheck = c.uploaded;
    b->level_gen = c.level_same ? g_level_gen : c.level_zero ? 0 : g_level_gen + 1;
    b->touched_frame = c.touched_frame; b->frame_cleared = c.frame_cleared; b->rt_last = c.rt_last; b->rt_prev = c.rt_prev;
}

// A pitch-linear target the CPU can access (exec.c linear_rt_writeback copies what the GPU draws back to its
// storage): its storage holds its texels, as on the console. An image made for it anew - first use, or after the
// graveyard released the old one (objects.c: agl re-initializes BotW's terrain tiles in place, more than GRAVE_FRAMES
// apart) - starts from that storage, not empty: BotW redraws only a strip of a tile it re-uses, and the rest of the
// tile came back zero (the CPU's terrain queries read 0 there: Link sank into the grass).
//
// Block-linear targets the same, when their storage is the game's memory (guest heap, or a pool the CPU can access)
// and nothing has been uploaded to them yet: a fresh image's memory is whatever the allocator had (images freed
// before), not what the game put there. Mario Kart 8 Deluxe zeroes its reflection probes' BC3 cube array (128x128x48)
// with the CPU while a course loads, then renders into a few of its layers only: the rest - unused probes, and the
// probes not baked yet - kept recycled VRAM, mostly a uniform mid grey that its RGBM decode (x1024) took for very
// bright light: screens, signs and karts white-hot, worse the more images had come and gone before (texture pack,
// output resolution). Scaled targets (no image the guest's size to upload to), multisampled and depth ones not.
static void linear_target_from_storage(NvnTexture *t, TexBackend *b) {
    if (b->gpu_owned || b->uploaded) return;
    if ((t->flags & 0x40) && t->pool && !(t->pool->flags & 1) && (t->pool->flags & 6)) {
        upload_texture(t, b);
        return;
    }
    // Memory only the GPU sees: nothing to read, but cleared on the console. Mario Kart 8 Deluxe draws 2 of the 5 levels of its
    // light cubes and shades with a little of the third: recycled VRAM there turned walls bright blue.
    bool prefilled = nvn_pool_prefilled(t->pool);
    if (t->addr && t->pool && !prefilled && ((t->pool->flags & 1) || !(t->pool->flags & 6)) && b->image && !b->unbacked && b->samples <= 1 &&
        b->levels > 1 && b->aspect == VK_IMAGE_ASPECT_COLOR_BIT && t->layout.fmt && t->layout.fmt->bw == 1) {
        VkClearColorValue zero = {0};
        VkImageSubresourceRange all = {VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
        vkCmdClearColorImage(vk_upload_cmd(), b->image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &all);
        return;
    }
    static int off = -1;  // NX_NO_RT_FROM_STORAGE=1: block-linear targets start from a fresh image, as before
    if (off < 0) off = getenv("NX_NO_RT_FROM_STORAGE") != NULL;
    if (off || !t->addr || (t->pool && !prefilled && ((t->pool->flags & 1) || !(t->pool->flags & 6))) || b->scalable || b->samples > 1 ||
        b->aspect != VK_IMAGE_ASPECT_COLOR_BIT || t->target == 10 || (scaling_on() && tex_screen_shaped(t)))
        return;  // (screen-shaped: rt_promote scales it next - one never uploaded)
    b->pack_never = true;  // (a render target: its own texels, never a pack image)
    upload_texture(t, b);
}

void renderer_mark_gpu_owned(NvnTexture *t) {  // (a render target or copy destination: rt_promote first)
    TexBackend *b = tex_backend(t);
    linear_target_from_storage(t, b);
    texpack_revert(t, b);
    rt_promote(t, b);
    b->gpu_owned = true;
}
bool renderer_is_gpu_owned(NvnTexture *t) { return tex_backend(t)->gpu_owned; }
void backend_pool_written(uint64_t addr, uint64_t size) { (void)addr; (void)size; }
// A texture the game just registered: its ASTC levels start decoding now, the backend needs them a frame later (astc.c). Game thread.
void backend_texture_prefetch(NvnTexture *t) {
    if (getenv("NX_NO_TEX_PREFETCH")) return;
    const FormatInfo *fi = nvn_format_info(t->format);
    if (fi && fi->bw > 1 && t->format < 0x79 && t->addr && !(t->flags & 0x70)) ahead_add(t);  // (compressed: never drawn into)
    if (!fi || fi->bpb != 16 || fi->bw < 4 || (fi->bw & 3) || (fi->bh & 3) || t->format < 0x79 || t->format > 0x94 || !t->addr) return;
    if ((t->flags & 0x70) || t->layout.layers > 16 || (t->pool && (t->pool->flags & 0x200))) return;
    static struct { const NvnTexture *t; uint64_t addr, first; } seen[8192];
    uint32_t i = (uint32_t)(((uintptr_t)t >> 5) ^ (t->addr >> 9)) % 8192;
    uint64_t first;
    memcpy(&first, (const void *)GP(t->addr), 8);
    if (seen[i].t == t && seen[i].addr == t->addr && seen[i].first == first) return;
    seen[i].t = t, seen[i].addr = t->addr, seen[i].first = first;
    if (!first) return;  // (not loaded yet)
    uint64_t layer_size = tegra_layer_size(&t->layout);
    uint32_t layers = t->layout.layers ? t->layout.layers : 1;
    for (uint32_t layer = 0; layer < layers; layer++)
        for (uint32_t lv = 0; lv < t->layout.levels; lv++) {
            LevelLayout l = tegra_level(&t->layout, lv);
            size_t n = (size_t)l.wb * l.hb * 16;
            if (n > (1u << 20)) continue;  // (astc_bc_prefetch_blocks wouldn't take it)
            uint8_t *blocks = malloc(n);
            tegra_deswizzle((const uint8_t *)GP(t->addr) + layer * layer_size + l.offset, blocks, l.wb, l.hb, 1, 16, l.block_height_log2, l.block_depth_log2);
            astc_bc_prefetch_blocks(blocks, n, l.w, l.h, fi->bw, fi->bh, t->format >= 0x87);
        }
}
void backend_pool_map(uint64_t pool, uint64_t voff, uint64_t size, uint64_t phys, uint64_t poff, uint64_t phys_size) {
    extern void vk_sparse_map(uint64_t pool, uint64_t voff, uint64_t size, uint64_t phys, uint64_t poff, uint64_t phys_size);
    vk_sparse_map(pool, voff, size, phys, poff, phys_size);
}

// Host-produced texel data (decoded video, any thread): applied on the render thread at the texture's next use.
void renderer_upload_rgba(NvnTexture *t, const void *rgba, uint32_t w, uint32_t h, uint32_t stride) {
    TexBackend *b = t->backend;
    static int nlog;
    if (nlog < 3 && ENV("NX_LOG_MOVIE")) nlog++, LOG("[vk] upload_rgba %p %ux%u: backend %p\n", (void *)t, w, h, (void *)b);
    void *copy = malloc((size_t)stride * h);
    memcpy(copy, rgba, (size_t)stride * h);
    if (!b) {  // no image yet (the first frames into a texture the GPU hasn't used): kept for it (early_put)
        early_put(t, copy, w, h, stride);
        return;
    }
    pthread_mutex_lock(&pending_lock);
    free(b->pending_rgba);
    b->pending_rgba = copy;
    b->pending_w = w; b->pending_h = h; b->pending_stride = stride;
    b->gpu_owned = true;
    pthread_mutex_unlock(&pending_lock);
}

// ================================================================== views
#define VIEW_TAB 16384
typedef struct { TexBackend *b; uint64_t k1, k2; VkImageView view; } ViewEnt;
static ViewEnt view_tab[VIEW_TAB];

// Views may still be referenced by submitted or pending work: destroyed once that has completed.
void vk_views_forget(TexBackend *b) { views_forget(b); }
uint32_t vk_view_gen;  // bumped whenever a cached view may be destroyed (exec.c's per-frame texture memo)
static void views_forget(TexBackend *b) {
    vk_view_gen++;
    for (int i = 0; i < VIEW_TAB; i++)
        if (view_tab[i].b == b) { defer((Dead){.view = view_tab[i].view}); view_tab[i].b = NULL; view_tab[i].view = VK_NULL_HANDLE; }
}

static VkImageView solid_3d_view(uint32_t rgba, int textype);
VkImageView vk_image_view(TexBackend *b, VkImageViewType type, VkFormat fmt, uint32_t lv0, uint32_t nlv, uint32_t ly0,
                          uint32_t nly, VkComponentMapping sw, VkImageAspectFlags aspect) {
    uint64_t k1 = (uint64_t)type | (uint64_t)fmt << 8 | (uint64_t)lv0 << 40 | (uint64_t)nlv << 48 | (uint64_t)aspect << 56;
    uint64_t k2 = (uint64_t)ly0 | (uint64_t)nly << 16 | (uint64_t)sw.r << 32 | (uint64_t)sw.g << 40 | (uint64_t)sw.b << 48 | (uint64_t)sw.a << 56;
    uint64_t h = ((uint64_t)(uintptr_t)b * 0x9E3779B97F4A7C15ull) ^ (k1 * 0xC2B2AE3D27D4EB4Full) ^ (k2 * 0x165667B19E3779F9ull);
    uint32_t slot = (uint32_t)(h ^ (h >> 32)) & (VIEW_TAB - 1);
    for (int probe = 0; probe < 16; probe++, slot = (slot + 1) & (VIEW_TAB - 1)) {
        ViewEnt *e = &view_tab[slot];
        if (e->b == b && e->k1 == k1 && e->k2 == k2) return e->view;
        if (!e->b) break;
    }
    extern uint64_t prof_views_created;
    prof_views_created++;
    VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = b->image, .viewType = type,
                                .format = fmt, .components = sw, .subresourceRange = {aspect, lv0, nlv, ly0, nly}};
    // a storage image's view in a format that can't be stored to (its sRGB or other sampled views): the usage it
    // inherits would include STORAGE (VUID-VkImageViewCreateInfo-usage-02275)
    VkImageViewUsageCreateInfo vu = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO, .usage = b->usage & ~VK_IMAGE_USAGE_STORAGE_BIT};
    if (b->storage && b->usage && !format_supports(fmt, VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT)) vi.pNext = &vu;
    VkImageView v;
    if (vkCreateImageView(g_vk.dev, &vi, NULL, &v) != VK_SUCCESS) {
        static int nfail;
        if (nfail++ < 20) LOG("[vk] view failed: type %d fmt %d (image fmt %d) levels %u+%u layers %u+%u\n", type, fmt, b->format, lv0, nlv, ly0, nly);
        return VK_NULL_HANDLE;
    }
    ViewEnt *e = &view_tab[slot];
    if (e->b) { defer((Dead){.view = e->view}); vk_view_gen++; }  // evict (16 probes taken)
    *e = (ViewEnt){b, k1, k2, v};
    return v;
}

static VkImageViewType view_type_for(int textype) {
    switch (textype) {
    case TEXTYPE_1D: return VK_IMAGE_VIEW_TYPE_1D;
    case TEXTYPE_3D: return VK_IMAGE_VIEW_TYPE_3D;
    case TEXTYPE_CUBE: return VK_IMAGE_VIEW_TYPE_CUBE;
    case TEXTYPE_2D_ARRAY: return VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    case TEXTYPE_CUBE_ARRAY: return VK_IMAGE_VIEW_TYPE_CUBE_ARRAY;
    case TEXTYPE_1D_ARRAY: return VK_IMAGE_VIEW_TYPE_1D_ARRAY;
    default: return VK_IMAGE_VIEW_TYPE_2D;
    }
}

static const VkComponentMapping IDENTITY = {VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
                                            VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY};

// render: attachment view (one level, one layer). Otherwise a sampled view of type want_textype (TEXTYPE_*),
// with the NVN component swizzle, converting between compatible types the way renderer.m does.
uint32_t g_vk_view_skip_level;
static bool tex_drawn(NvnTexture *t) { return t->backend && ((TexBackend *)t->backend)->gpu_owned; }
// A render target with all its layers, for a pass whose geometry stage picks the layer (gl_Layer): a 2D array of the
// view's layers, or of a 3D target's slices at the view's level (from the view's first layer: NVN's views of a 3D
// target count slices as layers). *n: how many.
VkImageView vk_view_layered(NvnTexture *t, const NvnTextureView *v, bool has_view, uint32_t *n) {
    *n = 1;
    if (t->target == 10) return VK_NULL_HANDLE;
    TexBackend *b = vk_tex(t, true);
    if (!has_view) v = NULL;
    VkFormat fmt = b->format;
    if (v && (v->setmask & 4) && !(b->aspect & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) &&
        vk_format(t->format) == b->format)
        fmt = fmt_of(v->format).vf;
    uint32_t lv0 = v && (v->setmask & 1) ? v->base_level : 0;
    if (lv0 >= b->levels) lv0 = b->levels - 1;
    uint32_t count = b->base_type == VK_IMAGE_VIEW_TYPE_3D ? (b->depth >> lv0 ? b->depth >> lv0 : 1) : b->layers;
    uint32_t ly0 = v && (v->setmask & 2) ? v->min_layer : 0;
    if (ly0 >= count) ly0 = count - 1;
    uint32_t nly = v && (v->setmask & 2) && v->num_layers ? v->num_layers : count - ly0;
    if (ly0 + nly > count) nly = count - ly0;
    *n = nly;
    return vk_image_view(b, VK_IMAGE_VIEW_TYPE_2D_ARRAY, fmt, lv0, 1, ly0, nly, IDENTITY, b->aspect);
}

VkImageView vk_view(NvnTexture *t, const NvnTextureView *v, bool has_view, bool render, int want_textype) {
    // NVN_TEXTURE_TARGET_BUFFER: texel buffers aren't supported yet (they would want VkBufferViews and buffer
    // samplers in the shaders). As images they can be far wider than Vulkan allows (Fire Emblem: Three Houses binds
    // a 1M-texel R32 one) and lose the device, so: a dummy, reading zero.
    if (t->target == 10) {
        static int nlog;
        if (nlog++ < 4) LOG("[tex] buffer texture (%u texels, fmt %#x): not supported, reads as zero\n", t->width, t->format);
        return render ? VK_NULL_HANDLE : vk_dummy_view(want_textype);
    }
    TexBackend *b = vk_tex(t, render);
    if (!render && !t->addr && !b->gpu_owned) {  // (never drawn, GPU-only memory: what another object drew there -
        extern NvnTexture *nvn_texture_drawn_alias(NvnTexture *t, bool (*drawn)(NvnTexture *));  // objects.c)
        NvnTexture *o = nvn_texture_drawn_alias(t, tex_drawn);
        if (o) b = vk_tex(o, false);
    }
    if (!has_view) v = NULL;
    VkFormat fmt = b->format;
    if (v && (v->setmask & 4) && !(b->aspect & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT))) {
        VkFormat vf = fmt_of(v->format).vf;
        if (vk_format(t->format) == b->format) fmt = vf;  // (fallback images keep their own format)
    }
    uint32_t lv0 = v && (v->setmask & 1) ? v->base_level : 0;
    uint32_t nlv = v && (v->setmask & 1) && v->num_levels ? v->num_levels : b->levels - (lv0 < b->levels ? lv0 : 0);
    uint32_t ly0 = v && (v->setmask & 2) ? v->min_layer : 0;
    uint32_t nly = v && (v->setmask & 2) && v->num_layers ? v->num_layers : b->layers - (ly0 < b->layers ? ly0 : 0);
    if (lv0 >= b->levels) lv0 = b->levels - 1;
    if (lv0 + nlv > b->levels) nlv = b->levels - lv0;
    if (ly0 >= b->layers) ly0 = b->layers - 1;
    if (ly0 + nly > b->layers) nly = b->layers - ly0;
    if (!render && g_vk_view_skip_level) {  // (exec.c resolve_feedback: that level is the draw's own target)
        uint32_t L = g_vk_view_skip_level - 1;
        if (lv0 == L) return vk_dummy_view(want_textype);
        if (lv0 < L && lv0 + nlv > L) nlv = L - lv0;
    }
    if (render) {
        if (b->base_type == VK_IMAGE_VIEW_TYPE_3D) {  // one depth slice (the view's first layer), as a 2D image
            uint32_t d = b->depth >> lv0 ? b->depth >> lv0 : 1, z = v && (v->setmask & 2) ? v->min_layer : 0;
            static int nlog;
            if (nlog++ < 16)
                LOG("[tex] 3D render target %ux%ux%u fmt %#x: slice %u (view layers %u+%u, mask %#x)\n", t->width, t->height,
                    t->depth, t->format, z, v ? v->min_layer : 0, v ? v->num_layers : 0, v ? v->setmask : 0);
            return vk_image_view(b, VK_IMAGE_VIEW_TYPE_2D, fmt, lv0, 1, z < d ? z : d - 1, 1, IDENTITY, b->aspect);
        }
        return vk_image_view(b, VK_IMAGE_VIEW_TYPE_2D, fmt, lv0, 1, ly0, 1, IDENTITY, b->aspect);
    }
    VkImageAspectFlags aspect = b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : b->aspect;
    VkComponentMapping sw = IDENTITY;
    if ((!b->replaced || b->rep_raw) && !(b->aspect & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) && b->samples == 1) {
        const uint8_t *s = v && (v->setmask & 8) ? v->swizzle : t->swizzle;
        uint8_t c[4];
        for (int i = 0; i < 4; i++) c[i] = s[i] <= 5 ? s[i] : (uint8_t)(2 + i);
        if (c[0] || c[1] || c[2] || c[3]) {  // never set: identity
            if (fmt_of(t->format).alpha_one)
                for (int i = 0; i < 4; i++) if (c[i] == 5) c[i] = 1;
            // NVN swizzle 0 zero, 1 one, 2..5 r,g,b,a == VkComponentSwizzle - 1
            sw = (VkComponentMapping){(VkComponentSwizzle)(c[0] + 1), (VkComponentSwizzle)(c[1] + 1), (VkComponentSwizzle)(c[2] + 1),
                                      (VkComponentSwizzle)(c[3] + 1)};
        } else if (fmt_of(t->format).alpha_one) {
            sw.a = VK_COMPONENT_SWIZZLE_ONE;
        }
    } else if (b->replaced && v && (v->setmask & 8) && (v->swizzle[0] | v->swizzle[1] | v->swizzle[2] | v->swizzle[3]) &&
               memcmp(v->swizzle,
                      (b->rep_sel[0] | b->rep_sel[1] | b->rep_sel[2] | b->rep_sel[3]) ? b->rep_sel
                      : (t->swizzle[0] | t->swizzle[1] | t->swizzle[2] | t->swizzle[3]) ? t->swizzle
                                                                                         : (const uint8_t[]){2, 3, 4, 5},
                      4)) {
        // A pack image holds what the texture's own selectors show (texpipe bakes them in: the ones selectors.txt
        // names, else the texture's); a view with selectors of its own picks the texture's raw channels: each one
        // found among the baked selectors, constants as they are (Mario Kart 8 Deluxe reads BC1 masks through
        // (R, G, 0, 0) views: their pack images gave B / A instead).
        const uint8_t id[4] = {2, 3, 4, 5};
        const uint8_t *ts = (b->rep_sel[0] | b->rep_sel[1] | b->rep_sel[2] | b->rep_sel[3]) ? b->rep_sel
                            : (t->swizzle[0] | t->swizzle[1] | t->swizzle[2] | t->swizzle[3]) ? t->swizzle
                                                                                               : id;
        uint8_t c[4];
        for (int i = 0; i < 4; i++) {
            uint8_t want = v->swizzle[i];
            c[i] = want <= 1 ? want : (uint8_t)(2 + i);
            if (want >= 2 && want <= 5)
                for (int j = 0; j < 4; j++)
                    if (ts[j] == want) { c[i] = (uint8_t)(2 + j); break; }
        }
        sw = (VkComponentMapping){(VkComponentSwizzle)(c[0] + 1), (VkComponentSwizzle)(c[1] + 1), (VkComponentSwizzle)(c[2] + 1),
                                  (VkComponentSwizzle)(c[3] + 1)};
    }
    VkImageViewType want = view_type_for(want_textype);
    VkImageViewType have = b->base_type;
    if (b->samples > 1) return vk_dummy_view(want_textype);  // multisampled images can't be sampled as 2D
    if (want == have) {
        if (have == VK_IMAGE_VIEW_TYPE_CUBE) nly = 6;
        return vk_image_view(b, want, fmt, lv0, nlv, ly0, nly, sw, aspect);
    }
    if (want == VK_IMAGE_VIEW_TYPE_2D && (have == VK_IMAGE_VIEW_TYPE_2D_ARRAY || have == VK_IMAGE_VIEW_TYPE_CUBE))
        return vk_image_view(b, want, fmt, lv0, nlv, ly0, 1, sw, aspect);
    if (want == VK_IMAGE_VIEW_TYPE_2D_ARRAY && (have == VK_IMAGE_VIEW_TYPE_2D || have == VK_IMAGE_VIEW_TYPE_CUBE))
        return vk_image_view(b, want, fmt, lv0, nlv, ly0, have == VK_IMAGE_VIEW_TYPE_CUBE ? nly : 1, sw, aspect);
    // A cube array read as what it is underneath (Mario Kart World's probes: faces as layers, or one cube): the ambient light of
    // everything drawn with those read zero, nearly black
    if (have == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY) {
        if (want == VK_IMAGE_VIEW_TYPE_2D_ARRAY) return vk_image_view(b, want, fmt, lv0, nlv, ly0, nly, sw, aspect);
        if (want == VK_IMAGE_VIEW_TYPE_2D) return vk_image_view(b, want, fmt, lv0, nlv, ly0, 1, sw, aspect);
        if (want == VK_IMAGE_VIEW_TYPE_CUBE) return vk_image_view(b, want, fmt, lv0, nlv, ly0, 6, sw, aspect);
    }
    if (want == VK_IMAGE_VIEW_TYPE_CUBE && have == VK_IMAGE_VIEW_TYPE_2D_ARRAY && b->layers >= 6 && b->width == b->height)
        return vk_image_view(b, want, fmt, lv0, nlv, ly0 + 6 <= b->layers ? ly0 : 0, 6, sw, aspect);
    // A slice of a 3D texture sampled as 2D (Mario Kart World's 56x32x256 volumes, by a one-sample blit)
    if (want == VK_IMAGE_VIEW_TYPE_2D && have == VK_IMAGE_VIEW_TYPE_3D && g_vk.view2d3d) {
        uint32_t d = b->depth >> lv0 ? b->depth >> lv0 : 1, z = v && (v->setmask & 2) ? v->min_layer : 0;
        return vk_image_view(b, want, fmt, lv0, 1, z < d ? z : d - 1, 1, sw, aspect);
    }
    // A small 2D placeholder bound where the program samples 3D (Ocarina of Time's 4x4 RGBA8 default for an optional volume): Vulkan has
    // no such view, so a 1x1x1 volume of its first texel, not the black of a dummy
    if (want == VK_IMAGE_VIEW_TYPE_3D && have == VK_IMAGE_VIEW_TYPE_2D && t->format == 0x25 && t->width <= 8 && t->height <= 8)
        return solid_3d_view(*(const uint32_t *)GP(t->addr), want_textype);
    if (want == VK_IMAGE_VIEW_TYPE_1D_ARRAY && have == VK_IMAGE_VIEW_TYPE_1D)
        return vk_image_view(b, want, fmt, lv0, nlv, 0, 1, sw, aspect);
    // A cube read through a cube-array sampler (Maxwell: a cube is a cube array of one) - BotW's environment cube
    // mip chain: a dummy here left its mips black, the ambient light and the exposure built on them at zero, and every
    // lit surface dark. A square 2D array of 6n layers reads as n cubes the same way.
    if (want == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY && g_vk.cube_array) {
        if (have == VK_IMAGE_VIEW_TYPE_CUBE) return vk_image_view(b, want, fmt, lv0, nlv, 0, 6, sw, aspect);
        if (have == VK_IMAGE_VIEW_TYPE_2D_ARRAY && b->width == b->height && b->layers >= 6) {
            uint32_t n6 = (nly / 6) * 6;
            if (n6) return vk_image_view(b, want, fmt, lv0, nlv, ly0, n6, sw, aspect);
        }
    }
    {
        extern uint64_t vk_cur_fs_key(void);
        extern int g_tex_set, g_tex_binding;
        redline("texture type mismatch (reads zero)", "want %d have %d (%ux%u layers %u fmt %#x) fs %016llx set %d binding %d tex at %llx pool+%llx",
                want, have, t->width, t->height, b->layers, t->format, (unsigned long long)vk_cur_fs_key(), g_tex_set, g_tex_binding,
                (unsigned long long)t->addr, (unsigned long long)t->pool_offset);
    }
    static int nlog;
    extern bool g_debug_frame;  // (F9 / NX_DEBUG_FRAME: every mismatch of that frame, past the startup cap)
    if (nlog++ < 30 || g_debug_frame) LOG("[tex] type mismatch: want %d have %d (%ux%ux%u target %u fmt %#x layers %u)\n", want, have, t->width,
                         t->height, t->depth, t->target, t->format, b->layers);
    return vk_dummy_view(want_textype);
}

// 1x1 black textures for unbound slots, per type
// formatless: the shader stores / loads an image of unknown format, as floats holding the registers' bits (Ryujinx's
// translation); Maxwell's formatless access moves those bits as they are. A float view of the same component width
// does that bit for bit for 32-bit components (Super Mario Party's RGBA32UI target, written by such a shader).
static VkFormat raw_float_twin(VkFormat f) {
    switch (f) {
    case VK_FORMAT_R32_UINT: case VK_FORMAT_R32_SINT: return VK_FORMAT_R32_SFLOAT;
    case VK_FORMAT_R32G32_UINT: case VK_FORMAT_R32G32_SINT: return VK_FORMAT_R32G32_SFLOAT;
    case VK_FORMAT_R32G32B32A32_UINT: case VK_FORMAT_R32G32B32A32_SINT: return VK_FORMAT_R32G32B32A32_SFLOAT;
    default: return f;
    }
}

VkImageView vk_storage_view(NvnTexture *t, const NvnTextureView *v, bool has_view, int want_textype, bool formatless, bool written) {
    if (t->target == 10) return VK_NULL_HANDLE;  // (texel buffers: vk_view)
    // Written by the stage: the GPU's from now on (no CPU upload over it). Only loaded: the game may fill it from the
    // CPU (Super Mario Party's RGBA32UI tables, walked as chains: left unuploaded they never ended - the GPU hung)
    TexBackend *b = vk_tex(t, written);
    if (!b->storage) return VK_NULL_HANDLE;
    if (!has_view) v = NULL;
    VkFormat fmt = b->format;
    if (v && (v->setmask & 4)) fmt = fmt_of(v->format).vf;
    fmt = srgb_to_unorm(fmt);
    // (formatless: the translated shader moves raw bits as uint - pipeline/shaders_spv.py _image_raw_bits - so the view
    // is the image's own uint format; NX_VK_RAW_FLOAT=1: the old float twin, for a pak patched before that)
    if (formatless && ENV("NX_VK_RAW_FLOAT")) fmt = raw_float_twin(fmt);
    if (!format_supports(fmt, VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT)) return VK_NULL_HANDLE;
    uint32_t lv0 = v && (v->setmask & 1) ? v->base_level : 0;
    if (lv0 >= b->levels) lv0 = 0;
    VkImageViewType type = view_type_for(want_textype);
    uint32_t ly0 = 0, nly = b->depth > 1 ? 1 : b->layers;
    // (a layer count of 0: the rest of the layers, as the sampled views take it - Fire Emblem Fortune's Weave's deinterleaved
    // AO writes 4 layers through one: read as 1, layers 1-3 stayed empty and the picture was a dot grid)
    if (v && (v->setmask & 2)) { ly0 = v->min_layer; nly = v->num_layers ? v->num_layers : b->layers - (ly0 < b->layers ? ly0 : 0); }
    if (type == VK_IMAGE_VIEW_TYPE_2D || type == VK_IMAGE_VIEW_TYPE_1D) nly = 1;
    if (type == VK_IMAGE_VIEW_TYPE_3D) ly0 = 0, nly = 1;
    if (ly0 + nly > b->layers) ly0 = 0, nly = type == VK_IMAGE_VIEW_TYPE_2D ? 1 : b->layers;
    if (getenv("NX_LOG_IMAGES") && b->layers > 1) {  // (debug) a layered image's storage view, once
        static const TexBackend *seen[32];
        static int nseen;
        int k = 0;
        while (k < nseen && seen[k] != b) k++;
        if (k == nseen && nseen < 32) {
            seen[nseen++] = b;
            LOG("[vk] storage view %ux%u: image %u layers (depth %u), view type %d, layers %u+%u (view setmask %#x min %u num %u)\n",
                b->width, b->height, b->layers, b->depth, (int)type, ly0, nly, v ? v->setmask : 0, v ? v->min_layer : 0,
                v ? v->num_layers : 0);
        }
    }
    return vk_image_view(b, type, fmt, lv0, 1, ly0, nly, IDENTITY, VK_IMAGE_ASPECT_COLOR_BIT);
}

VkImageView vk_dummy_view(int textype) {
    static TexBackend dummies[10];
    static VkImageView views[10];
    if (textype < 0 || textype >= 10) textype = TEXTYPE_2D;
    if (views[textype]) return views[textype];
    TexBackend *b = &dummies[textype];
    VkImageViewType vt = view_type_for(textype);
    bool cube = vt == VK_IMAGE_VIEW_TYPE_CUBE || vt == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY;
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .flags = cube ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0,
                            .imageType = vt == VK_IMAGE_VIEW_TYPE_3D ? VK_IMAGE_TYPE_3D
                                       : vt == VK_IMAGE_VIEW_TYPE_1D || vt == VK_IMAGE_VIEW_TYPE_1D_ARRAY ? VK_IMAGE_TYPE_1D : VK_IMAGE_TYPE_2D,
                            .format = VK_FORMAT_R8G8B8A8_UNORM, .extent = {1, 1, 1}, .mipLevels = 1, .arrayLayers = cube ? 6 : 1,
                            .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                            .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &b->image, &b->mem, NULL));
    VkCommandBuffer cb = vk_upload_cmd();
    vk_image_init_layout(cb, b->image, VK_IMAGE_ASPECT_COLOR_BIT);
    VkClearColorValue zero = {{0, 0, 0, 0}};
    VkImageSubresourceRange all = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, cube ? 6 : 1};
    vkCmdClearColorImage(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &all);
    b->format = VK_FORMAT_R8G8B8A8_UNORM;
    b->levels = 1;
    b->layers = cube ? 6 : 1;
    views[textype] = vk_image_view(b, vt, b->format, 0, 1, 0, cube ? 6 : 1, IDENTITY, VK_IMAGE_ASPECT_COLOR_BIT);
    return views[textype];
}

static VkImageView solid_3d_view(uint32_t rgba, int textype) {
    static struct { uint32_t rgba; VkImageView view; TexBackend b; } tab[8];
    static int n;
    for (int i = 0; i < n; i++)
        if (tab[i].rgba == rgba) return tab[i].view;
    if (n == 8) return vk_dummy_view(textype);
    TexBackend *b = &tab[n].b;
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_3D, .format = VK_FORMAT_R8G8B8A8_UNORM,
                            .extent = {1, 1, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                            .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &b->image, &b->mem, NULL));
    VkCommandBuffer cb = vk_upload_cmd();
    vk_image_init_layout(cb, b->image, VK_IMAGE_ASPECT_COLOR_BIT);
    VkClearColorValue c = {{(rgba & 255) / 255.0f, (rgba >> 8 & 255) / 255.0f, (rgba >> 16 & 255) / 255.0f, (rgba >> 24) / 255.0f}};
    VkImageSubresourceRange all = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdClearColorImage(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, &c, 1, &all);
    b->format = VK_FORMAT_R8G8B8A8_UNORM;
    b->levels = 1;
    b->layers = 1;
    tab[n].rgba = rgba;
    tab[n].view = vk_image_view(b, VK_IMAGE_VIEW_TYPE_3D, b->format, 0, 1, 0, 1, IDENTITY, VK_IMAGE_ASPECT_COLOR_BIT);
    return tab[n++].view;
}

VkImageView vk_dummy_depth_view(int textype) {
    static TexBackend dummies[10];
    static VkImageView views[10];
    if (textype < 0 || textype >= 10) textype = TEXTYPE_2D;
    if (views[textype]) return views[textype];
    TexBackend *b = &dummies[textype];
    VkImageViewType vt = view_type_for(textype);
    if (vt != VK_IMAGE_VIEW_TYPE_2D_ARRAY && vt != VK_IMAGE_VIEW_TYPE_CUBE && vt != VK_IMAGE_VIEW_TYPE_CUBE_ARRAY) vt = VK_IMAGE_VIEW_TYPE_2D;
    bool cube = vt == VK_IMAGE_VIEW_TYPE_CUBE || vt == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY;
    uint32_t layers = cube ? 6 : 1;
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .flags = cube ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0,
                            .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_D16_UNORM, .extent = {1, 1, 1}, .mipLevels = 1,
                            .arrayLayers = layers, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                            .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &b->image, &b->mem, NULL));
    VkCommandBuffer cb = vk_upload_cmd();
    vk_image_init_layout(cb, b->image, VK_IMAGE_ASPECT_DEPTH_BIT);
    VkClearDepthStencilValue one = {1.0f, 0};
    VkImageSubresourceRange all = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, layers};
    vkCmdClearDepthStencilImage(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, &one, 1, &all);
    b->format = VK_FORMAT_D16_UNORM;
    b->aspect = VK_IMAGE_ASPECT_DEPTH_BIT;
    b->levels = 1;
    b->layers = layers;
    views[textype] = vk_image_view(b, vt, b->format, 0, 1, 0, layers, IDENTITY, VK_IMAGE_ASPECT_DEPTH_BIT);
    return views[textype];
}

// A 1x1 storage image for an image binding with nothing storable behind it (stores outside an image are discarded,
// loads read zero): the sampled dummy above can't be one - binding it as a storage image lost the device. kind: 0
// float, 1 uint, 2 sint (the shader's image type has to match the view's numeric type). 2D and 2D array only.
VkImageView vk_dummy_storage_view(int kind, bool array) {
    static TexBackend dummies[3][2];
    static VkImageView views[3][2];
    if (kind < 0 || kind > 2) kind = 0;
    if (views[kind][array]) return views[kind][array];
    static const VkFormat f[3] = {VK_FORMAT_R32G32B32A32_SFLOAT, VK_FORMAT_R32G32B32A32_UINT, VK_FORMAT_R32G32B32A32_SINT};
    TexBackend *b = &dummies[kind][array];
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = f[kind],
                            .extent = {1, 1, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                            .tiling = VK_IMAGE_TILING_OPTIMAL,
                            .usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &b->image, &b->mem, NULL));
    VkCommandBuffer cb = vk_upload_cmd();
    vk_image_init_layout(cb, b->image, VK_IMAGE_ASPECT_COLOR_BIT);
    VkClearColorValue zero = {{0, 0, 0, 0}};
    VkImageSubresourceRange all = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdClearColorImage(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &all);
    b->format = f[kind];
    b->levels = b->layers = 1;
    b->storage = true;
    b->usage = ci.usage;
    views[kind][array] = vk_image_view(b, array ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D, b->format, 0, 1, 0, 1,
                                       IDENTITY, VK_IMAGE_ASPECT_COLOR_BIT);
    return views[kind][array];
}

// ================================================================== samplers
static VkCompareOp compare_op(uint32_t f) {
    switch (f) {
    case 1: return VK_COMPARE_OP_NEVER;
    case 2: return VK_COMPARE_OP_LESS;
    case 3: return VK_COMPARE_OP_EQUAL;
    case 4: return VK_COMPARE_OP_LESS_OR_EQUAL;
    case 5: return VK_COMPARE_OP_GREATER;
    case 6: return VK_COMPARE_OP_NOT_EQUAL;
    case 7: return VK_COMPARE_OP_GREATER_OR_EQUAL;
    default: return VK_COMPARE_OP_ALWAYS;
    }
}

VkSampler vk_sampler(NvnSamplerDesc *d) {
    if (d->backend) return (VkSampler)d->backend;
    VkSamplerCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.magFilter = d->mag_filter == 1 ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    uint32_t mf = d->min_filter;
    si.minFilter = (mf == 1 || mf == 3 || mf == 5) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    si.mipmapMode = mf == 4 || mf == 5 ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    VkSamplerAddressMode modes[3];
    bool border = false;
    for (int i = 0; i < 3; i++) {
        switch (d->wrap[i]) {
        case 0: case 7: modes[i] = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE; break;
        case 1: modes[i] = VK_SAMPLER_ADDRESS_MODE_REPEAT; break;
        case 2: case 3: modes[i] = VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE; break;
        case 4: case 5: modes[i] = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER; border = true; break;
        case 6: modes[i] = VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT; break;
        default: modes[i] = VK_SAMPLER_ADDRESS_MODE_REPEAT;
        }
    }
    si.addressModeU = modes[0]; si.addressModeV = modes[1]; si.addressModeW = modes[2];
    si.minLod = d->lod_min;
    si.maxLod = d->lod_max > 1000 ? VK_LOD_CLAMP_NONE : d->lod_max;
    if (mf <= 1) si.maxLod = si.minLod + 0.25f;  // not mipmapped: stay on the base level
    if (si.maxLod < si.minLod) si.maxLod = si.minLod;
    si.mipLodBias = d->lod_bias;
    if (d->max_aniso > 1) { si.anisotropyEnable = VK_TRUE; si.maxAnisotropy = fminf(d->max_aniso, 16); }
    static float lodmin = -1;
    if (lodmin < 0) lodmin = getenv("NX_LOD_MIN") ? (float)atof(getenv("NX_LOD_MIN")) : 0;
    if (lodmin > 0 && mf > 1) si.minLod = fmaxf(si.minLod, lodmin);
    static int stest = -1;
    if (stest < 0) stest = getenv("NX_SAMPLER_TEST") != NULL;
    if (stest && mf > 1) { si.minLod = 0; si.maxLod = VK_LOD_CLAMP_NONE; si.anisotropyEnable = VK_TRUE; si.maxAnisotropy = 16; }
    if (d->compare_mode) {
        si.compareEnable = VK_TRUE;
        si.compareOp = ENV("NX_NO_SHADOW") ? VK_COMPARE_OP_ALWAYS : compare_op(d->compare_func);
    }
    VkSamplerCustomBorderColorCreateInfoEXT cb = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CUSTOM_BORDER_COLOR_CREATE_INFO_EXT};
    if (border) {
        const float *c = d->border;
        if (c[0] == 0 && c[1] == 0 && c[2] == 0 && c[3] == 0) si.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
        else if (c[0] == 0 && c[1] == 0 && c[2] == 0 && c[3] == 1) si.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
        else if (c[0] == 1 && c[1] == 1 && c[2] == 1 && c[3] == 1) si.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
        else if (g_vk.custom_border) {
            memcpy(cb.customBorderColor.float32, c, 16);
            si.borderColor = VK_BORDER_COLOR_FLOAT_CUSTOM_EXT;
            si.pNext = &cb;
        } else si.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    }
    VkSampler s;
    VK_CHECK(vkCreateSampler(g_vk.dev, &si, NULL, &s));
    d->backend = (void *)s;
    return s;
}

VkSampler vk_default_sampler(bool linear) {
    static VkSampler s[2];
    if (!s[linear]) {
        VkSamplerCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
                                  .magFilter = linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
                                  .minFilter = linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
                                  .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                                  .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                                  .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .maxLod = 0.25f};
        VK_CHECK(vkCreateSampler(g_vk.dev, &si, NULL, &s[linear]));
    }
    return s[linear];
}
