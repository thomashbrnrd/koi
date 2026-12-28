// The frame capture's Vulkan side (../capture.h has the files and the flow; ../capture.c the shared part): the render
// targets' contents before the frame (an image copy recorded at a target's first use, read back at the end, restored
// in the replay), the presented image, and the device without a window for the replay. The texture state is in
// textures.c (fcb_tex_state_*), the executor's state and tables in exec.c (fcb_state_*, fcb_frame_*).
#include <stdlib.h>
#include <string.h>

#include "vk.h"
#include "../capture.h"
#include "../renderer.h"

const char *fcb_name(void) { return "vulkan"; }

void vk_save_texture_raw(TexBackend *b, const char *path);  // (exec.c)
void fcb_save_texture(NvnTexture *t, const char *path) {
    if (t) vk_save_texture_raw(vk_tex(t, true), path);
}

// Bytes per texel block (*bw x *bh texels) of an image format's aspect as buffer copies lay it out; 0: not handled
static uint32_t block_bytes(VkFormat f, VkImageAspectFlags aspect, uint32_t *bw, uint32_t *bh) {
    *bw = *bh = 1;
    if (aspect == VK_IMAGE_ASPECT_STENCIL_BIT) return 1;
    if (aspect == VK_IMAGE_ASPECT_DEPTH_BIT) {
        switch (f) {
        case VK_FORMAT_D16_UNORM: case VK_FORMAT_D16_UNORM_S8_UINT: return 2;
        case VK_FORMAT_X8_D24_UNORM_PACK32: case VK_FORMAT_D24_UNORM_S8_UINT: case VK_FORMAT_D32_SFLOAT: case VK_FORMAT_D32_SFLOAT_S8_UINT: return 4;
        default: return 0;
        }
    }
    if (f >= VK_FORMAT_BC1_RGB_UNORM_BLOCK && f <= VK_FORMAT_BC7_SRGB_BLOCK) {
        *bw = *bh = 4;
        return f <= VK_FORMAT_BC1_RGBA_SRGB_BLOCK || f == VK_FORMAT_BC4_UNORM_BLOCK || f == VK_FORMAT_BC4_SNORM_BLOCK ? 8 : 16;
    }
    if (f == VK_FORMAT_R4G4_UNORM_PACK8 || (f >= VK_FORMAT_R8_UNORM && f <= VK_FORMAT_R8_SRGB)) return 1;
    if ((f >= VK_FORMAT_R4G4B4A4_UNORM_PACK16 && f <= VK_FORMAT_A1R5G5B5_UNORM_PACK16) || (f >= VK_FORMAT_R8G8_UNORM && f <= VK_FORMAT_R8G8_SRGB) ||
        (f >= VK_FORMAT_R16_UNORM && f <= VK_FORMAT_R16_SFLOAT))
        return 2;
    if ((f >= VK_FORMAT_R8G8B8_UNORM && f <= VK_FORMAT_B8G8R8_SRGB)) return 3;
    if ((f >= VK_FORMAT_R8G8B8A8_UNORM && f <= VK_FORMAT_A2B10G10R10_SINT_PACK32) || (f >= VK_FORMAT_R16G16_UNORM && f <= VK_FORMAT_R16G16_SFLOAT) ||
        (f >= VK_FORMAT_R32_UINT && f <= VK_FORMAT_R32_SFLOAT) || f == VK_FORMAT_B10G11R11_UFLOAT_PACK32 || f == VK_FORMAT_E5B9G9R9_UFLOAT_PACK32)
        return 4;
    if (f >= VK_FORMAT_R16G16B16_UNORM && f <= VK_FORMAT_R16G16B16_SFLOAT) return 6;
    if ((f >= VK_FORMAT_R16G16B16A16_UNORM && f <= VK_FORMAT_R16G16B16A16_SFLOAT) || (f >= VK_FORMAT_R32G32_UINT && f <= VK_FORMAT_R32G32_SFLOAT))
        return 8;
    if (f >= VK_FORMAT_R32G32B32_UINT && f <= VK_FORMAT_R32G32B32_SFLOAT) return 12;
    if (f >= VK_FORMAT_R32G32B32A32_UINT && f <= VK_FORMAT_R32G32B32A32_SFLOAT) return 16;
    return 0;
}

// The planes of an image (texdata.bin's plane 0: colour, depth or a stencil-only image's stencil; 1: the stencil of a
// packed depth / stencil format)
static int planes_of(VkImageAspectFlags a, VkImageAspectFlags out[2]) {
    if (a & VK_IMAGE_ASPECT_DEPTH_BIT) {
        out[0] = VK_IMAGE_ASPECT_DEPTH_BIT;
        if (a & VK_IMAGE_ASPECT_STENCIL_BIT) { out[1] = VK_IMAGE_ASPECT_STENCIL_BIT; return 2; }
        return 1;
    }
    out[0] = a & VK_IMAGE_ASPECT_STENCIL_BIT ? VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
    return 1;
}
static uint32_t ext(uint32_t v, uint32_t lv) { v >>= lv; return v ? v : 1; }

// ================================================================== render targets before the frame
// A texture the GPU owns, at its first use in the frame: copied whole into an image of its own, in the pending
// submission's upload command buffer - after everything submitted before (its full barrier), ahead of this
// submission's own work, and nothing earlier in the frame has used the texture.
typedef struct { VkImage img; VmaAllocation mem; VkFormat format; VkImageAspectFlags aspect; uint32_t w, h, d, layers, levels; } Pre;

void *fcb_pre_copy(NvnTexture *t) {
    TexBackend *b = t->backend;
    if (!b || !b->image) return NULL;
    if (b->samples > 1) {
        static int nlog;
        if (nlog++ < 4) LOG("[frame] multisampled target %ux%u: its contents before the frame are not captured\n", t->width, t->height);
        return NULL;
    }
    Pre *p = calloc(1, sizeof *p);
    p->format = b->format; p->aspect = b->aspect;
    p->w = b->width; p->h = b->height; p->d = b->depth; p->layers = b->layers; p->levels = b->levels;
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = b->depth > 1 ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D,
                            .format = b->format, .extent = {b->width, b->height, b->depth}, .mipLevels = b->levels,
                            .arrayLayers = b->layers, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                            .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    if (b->base_type == VK_IMAGE_VIEW_TYPE_3D) ci.imageType = VK_IMAGE_TYPE_3D;
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    if (vmaCreateImage(g_vk.vma, &ci, &ai, &p->img, &p->mem, NULL) != VK_SUCCESS) {
        LOG("[frame] no copy of target %ux%u (format %d): it starts empty in the replay\n", b->width, b->height, b->format);
        free(p);
        return NULL;
    }
    VkCommandBuffer cb = vk_upload_cmd();
    vk_image_init_layout(cb, p->img, p->aspect);
    VkImageCopy rg[16];
    uint32_t n = 0;
    for (uint32_t lv = 0; lv < b->levels && n < 16; lv++)
        rg[n++] = (VkImageCopy){.srcSubresource = {b->aspect, lv, 0, b->layers}, .dstSubresource = {b->aspect, lv, 0, b->layers},
                                .extent = {ext(b->width, lv), ext(b->height, lv), ext(b->depth, lv)}};
    vkCmdCopyImage(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, p->img, VK_IMAGE_LAYOUT_GENERAL, n, rg);
    return p;
}

void fcb_pre_free(void *copy) {
    Pre *p = copy;
    if (!p) return;
    renderer_flush();  // (the readback, if any, is done; nothing else uses it)
    vmaDestroyImage(g_vk.vma, p->img, p->mem);
    free(p);
}

// A kept copy read back into texdata.bin: every level, layer and plane
void fcb_pre_write(void *copy, NvnTexture *t, FILE *f) {
    Pre *p = copy;
    VkImageAspectFlags pl[2];
    int npl = planes_of(p->aspect, pl);
    FcTexData hs[512];
    VkBufferImageCopy rg[512];
    int nh = 0;
    uint64_t off = 0;
    for (int k = 0; k < npl; k++)
        for (uint32_t lv = 0; lv < p->levels; lv++)
            for (uint32_t sl = 0; sl < p->layers && nh < 512; sl++) {
                uint32_t bw, bh, bb = block_bytes(p->format, pl[k], &bw, &bh);
                if (!bb) continue;
                uint32_t w = ext(p->w, lv), h = ext(p->h, lv), d = ext(p->d, lv);
                uint32_t bpr = (w + bw - 1) / bw * bb, rows = (h + bh - 1) / bh;
                off = (off + 15) & ~15ull;  // (buffer offsets: a multiple of the block size, and of 4 for depth / stencil)
                hs[nh] = (FcTexData){(uint64_t)(uintptr_t)t, lv, sl, (uint32_t)k, w, h, d, bpr, (uint64_t)bpr * rows * d};
                rg[nh] = (VkBufferImageCopy){.bufferOffset = off, .imageSubresource = {pl[k], lv, sl, 1}, .imageExtent = {w, h, d}};
                off += hs[nh].bytes;
                nh++;
            }
    if (!nh) {
        LOG("[frame] target %ux%u (format %d): no readback for its format, starts empty in the replay\n", p->w, p->h, p->format);
        return;
    }
    VkBuffer buf;
    VmaAllocation mem;
    VmaAllocationInfo info;
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = off, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                  .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
    if (vmaCreateBuffer(g_vk.vma, &bi, &ai, &buf, &mem, &info) != VK_SUCCESS) {
        LOG("[frame] target %ux%u: no memory for its readback (%llu MB)\n", p->w, p->h, (unsigned long long)(off >> 20));
        return;
    }
    vk_end_pass();
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    vkCmdCopyImageToBuffer(cb, p->img, VK_IMAGE_LAYOUT_GENERAL, buf, (uint32_t)nh, rg);
    renderer_flush();
    vmaInvalidateAllocation(g_vk.vma, mem, 0, VK_WHOLE_SIZE);
    for (int k = 0; k < nh; k++) {
        fwrite(&hs[k], sizeof hs[k], 1, f);
        fwrite((const uint8_t *)info.pMappedData + rg[k].bufferOffset, 1, hs[k].bytes, f);
    }
    vmaDestroyBuffer(g_vk.vma, buf, mem);
}

// (replay) one level / layer / plane back into the texture made from its captured state
bool fcb_texdata_restore(NvnTexture *t, const FcTexData *h, const void *data) {
    TexBackend *b = t->backend;
    if (!b || !b->image || b->samples > 1 || h->level >= b->levels || h->slice >= b->layers) return false;
    VkImageAspectFlags pl[2];
    int npl = planes_of(b->aspect, pl);
    if ((int)h->plane >= npl || ext(b->width, h->level) != h->w || ext(b->height, h->level) != h->h || ext(b->depth, h->level) != h->d)
        return false;
    uint32_t bw, bh, bb = block_bytes(b->format, pl[h->plane], &bw, &bh);
    if (!bb || (uint64_t)(h->w + bw - 1) / bw * bb != h->bpr) return false;  // (another format here)
    VkSpan s = vk_transient_copy(data, h->bytes, 16);
    vk_end_pass();
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    VkBufferImageCopy rg = {.bufferOffset = s.off, .imageSubresource = {pl[h->plane], h->level, h->slice, 1}, .imageExtent = {h->w, h->h, h->d}};
    vkCmdCopyBufferToImage(cb, s.buf, b->image, VK_IMAGE_LAYOUT_GENERAL, 1, &rg);
    vk_full_barrier(cb);
    return true;
}

// ================================================================== the replay's device, headless
bool vk_headless_init(void);       // (device.c)
void vk_set_frame_counts(uint64_t presents);
bool fcb_replay_init(void) { return vk_headless_init(); }
void fcb_set_frame_counts(uint64_t presents) { vk_set_frame_counts(presents); }
