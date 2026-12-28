// NVN virtual memory pools on Vulkan sparse images. Mario Kart World's terrain: 8192x8192x68 textures in virtual pools (1.4 and
// 5.8 GB of address space) over ~760 MB of physical pools. nvnMemoryPoolMapVirtual puts a physical pool's 64 KB pages under a
// texture's tiles; two virtual pools share a physical one, so a layer filled through one texture shows through the other, and
// re-mapping moves a layer without a copy. So the host follows the guest: each physical page has host memory of its own (a guest
// tile can be several host tiles: ASTC 8x8 is BC3 here, four times its size) and is bound to every image that maps it, as
// Vulkan's aliased sparse residency allows. The memory is the physical pools', whatever the textures' address space. The game
// fills tiles through ordinary copies, so the guest's own tile layout never matters: only its numbering, in the virtual pool:
// layers, in a layer the tiled levels (as many as nvnTextureGetSparseTileLayout said), in a level tiles row by row.
#include "vk.h"
#include "../../rt64.h"

#define CHUNK (256ull << 20)
#define MAX_CHUNKS 64
#define MAX_IMG 512
#define MAX_POOL 1024
#define PER_TILE 16     // (host tiles a guest tile can be: 16 for RGBA8 under ASTC 8x8)
#define GUEST_PAGE 0x10000ull

typedef struct {
    VkImage image;
    uint64_t pool, pool_offset, layer_stride;
    VkExtent3D gran;
    uint32_t tail_first, shift, layers;
    uint32_t w, h, gtw, gth, tiled;  // (guest level 0, tile, tiled levels)
    uint32_t levels;                 // (host)
    VkDeviceSize tail_off, tail_size, tail_stride;
    bool tail_single, fixed_bound, used;
} SpImg;
typedef struct { uint64_t voff, size, phys, poff, phys_size; } Map;
typedef struct { uint64_t pool; Map *m; uint32_t n, cap; } VPool;
typedef struct { uint64_t pool; uint32_t *pages; uint32_t npages; uint32_t *fixed; uint32_t nfixed; } PPool;

static SpImg imgs[MAX_IMG];
static VPool vpools[MAX_POOL];
static PPool ppools[MAX_POOL];
static VkDeviceMemory chunks[MAX_CHUNKS];
static int nchunks;
static uint64_t page_size, bump, pages_used;
static uint32_t mem_type = ~0u;
static VkFence fence;

static inline VkDeviceMemory page_mem(uint32_t p) { return chunks[(uint64_t)p * page_size / CHUNK]; }
static inline VkDeviceSize page_off(uint32_t p) { return (uint64_t)p * page_size % CHUNK; }

static bool new_page(uint32_t *out) {
    if (!nchunks || bump + page_size > CHUNK) {
        if (nchunks == MAX_CHUNKS) return false;
        VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = CHUNK, .memoryTypeIndex = mem_type};
        if (vkAllocateMemory(g_vk.dev, &ai, NULL, &chunks[nchunks]) != VK_SUCCESS) {
            static int nlog;
            if (nlog++ < 4) LOG("[sparse] out of device memory at %d MB\n", nchunks * (int)(CHUNK >> 20));
            return false;
        }
        nchunks++;
        bump = 0;
    }
    *out = (uint32_t)(((uint64_t)(nchunks - 1) * CHUNK + bump) / page_size);
    bump += page_size;
    pages_used++;
    return true;
}
// (debug timing of the driver's sparse binding: 1 s of it at a time)
static uint64_t bind_ns, bind_n, bind_tiles, bind_next = 1000000000ull;
static void bind_note(uint64_t t0, uint32_t n) {
    bind_ns += os_now_ns() - t0, bind_n++, bind_tiles += n;
    if (bind_ns >= bind_next) {
        bind_next += 1000000000ull;
        LOG("[sparse] binding so far: %.1f s, %llu calls, %llu binds, %llu pages\n", bind_ns / 1e9, (unsigned long long)bind_n, (unsigned long long)bind_tiles, (unsigned long long)pages_used);
    }
}
static void flush(VkImage image, VkSparseImageMemoryBind *b, uint32_t n) {
    if (!n) return;
    VkSparseImageMemoryBindInfo ib = {.image = image, .bindCount = n, .pBinds = b};
    VkBindSparseInfo si = {.sType = VK_STRUCTURE_TYPE_BIND_SPARSE_INFO, .imageBindCount = 1, .pImageBinds = &ib};
    uint64_t t0 = os_now_ns();
    VK_CHECK(vkQueueBindSparse(g_vk.queue, 1, &si, fence));
    VK_CHECK(vkWaitForFences(g_vk.dev, 1, &fence, VK_TRUE, ~0ull));
    VK_CHECK(vkResetFences(g_vk.dev, 1, &fence));
    bind_note(t0, n);
}

static VPool *vpool_of(uint64_t pool) {
    for (int i = 0; i < MAX_POOL; i++) if (vpools[i].pool == pool) return &vpools[i];
    for (int i = 0; i < MAX_POOL; i++) if (!vpools[i].pool) { vpools[i].pool = pool; return &vpools[i]; }
    FATAL("sparse: more than %d virtual pools\n", MAX_POOL);
}
static PPool *ppool_of(uint64_t pool, uint64_t size) {
    for (int i = 0; i < MAX_POOL; i++) if (ppools[i].pool == pool) return &ppools[i];
    for (int i = 0; i < MAX_POOL; i++)
        if (!ppools[i].pool) {
            ppools[i].pool = pool;
            ppools[i].npages = (uint32_t)((size + GUEST_PAGE - 1) / GUEST_PAGE * PER_TILE);
            ppools[i].pages = calloc(ppools[i].npages, sizeof(uint32_t));
            return &ppools[i];
        }
    FATAL("sparse: more than %d physical pools\n", MAX_POOL);
}

// What the guest's tiles don't reach: the levels past its tiled ones, as far as the host's mip tail, and the tail. The pages belong to
// the physical pool, so the images aliased over it share them: the game fills these levels through one and samples the other.
static void bind_fixed(SpImg *im, PPool *pp) {
    if (im->fixed_bound) return;
    im->fixed_bound = true;
    uint32_t sub_w = im->gran.width, sub_h = im->gran.height, k = 0;
    enum { BATCH = 512 };
    static VkSparseImageMemoryBind bb[BATCH];
    uint32_t n = 0;
    uint32_t first = im->tiled > im->shift ? im->tiled - im->shift : 0;
    uint32_t mid = 0;
    for (uint32_t l = first; l < im->tail_first && l < im->levels; l++) {
        uint32_t hw = (im->w >> im->shift) >> l, hh = (im->h >> im->shift) >> l;
        mid += ((hw + sub_w - 1) / sub_w) * ((hh + sub_h - 1) / sub_h);
    }
    uint32_t tails = im->tail_first >= im->levels ? 0 : im->tail_single ? 1 : im->layers;
    uint32_t per = im->tail_first >= im->levels ? 0 : (uint32_t)((im->tail_size + page_size - 1) / page_size);
    uint32_t total = mid * im->layers + tails * per;
    if (total > pp->nfixed || !pp->fixed) {  // (a pool can hold a one-level texture first and a full mip chain later: the pages grow)
        pp->fixed = realloc(pp->fixed, (total ? total : 1) * sizeof(uint32_t));
        for (uint32_t i = pp->nfixed; i < total; i++) {
            uint32_t p;
            pp->fixed[i] = 0;
            if (!new_page(&p)) { LOG("[sparse] no memory for the low levels%c", 10); break; }
            pp->fixed[i] = p + 1;
        }
        pp->nfixed = total > pp->nfixed ? total : pp->nfixed;
    }
    if (total > pp->nfixed) total = pp->nfixed;
    for (uint32_t layer = 0; layer < im->layers; layer++)
        for (uint32_t l = first; l < im->tail_first && l < im->levels; l++) {
            uint32_t hw = (im->w >> im->shift) >> l, hh = (im->h >> im->shift) >> l;
            for (uint32_t y = 0; y < hh; y += sub_h)
                for (uint32_t x = 0; x < hw; x += sub_w) {
                    if (k >= total || !pp->fixed[k]) { k++; continue; }
                    uint32_t p = pp->fixed[k++] - 1;
                    bb[n++] = (VkSparseImageMemoryBind){.subresource = {VK_IMAGE_ASPECT_COLOR_BIT, l, layer}, .offset = {(int32_t)x, (int32_t)y, 0},
                                                        .extent = {hw - x < sub_w ? hw - x : sub_w, hh - y < sub_h ? hh - y : sub_h, 1},
                                                        .memory = page_mem(p), .memoryOffset = page_off(p)};
                    if (n == BATCH) { flush(im->image, bb, n); n = 0; }
                }
        }
    flush(im->image, bb, n);
    if (tails) {
        VkSparseMemoryBind *mb = calloc((size_t)tails * per, sizeof *mb);
        uint32_t nb = 0;
        for (uint32_t l = 0; l < tails; l++)
            for (uint32_t i = 0; i < per; i++) {
                if (k >= total || !pp->fixed[k]) { k++; continue; }
                uint32_t p = pp->fixed[k++] - 1;
                uint64_t o = (uint64_t)i * page_size, left = im->tail_size - o;
                mb[nb++] = (VkSparseMemoryBind){.resourceOffset = im->tail_off + (uint64_t)l * im->tail_stride + o,
                                                .size = left < page_size ? left : page_size, .memory = page_mem(p), .memoryOffset = page_off(p)};
            }
        if (nb) {  // (no binds at all is an error)
            VkSparseImageOpaqueMemoryBindInfo ob = {.image = im->image, .bindCount = nb, .pBinds = mb};
            VkBindSparseInfo si = {.sType = VK_STRUCTURE_TYPE_BIND_SPARSE_INFO, .imageOpaqueBindCount = 1, .pImageOpaqueBinds = &ob};
            uint64_t t0 = os_now_ns();
            VK_CHECK(vkQueueBindSparse(g_vk.queue, 1, &si, fence));
            VK_CHECK(vkWaitForFences(g_vk.dev, 1, &fence, VK_TRUE, ~0ull));
            VK_CHECK(vkResetFences(g_vk.dev, 1, &fence));
            bind_note(t0, nb);
        }
        free(mb);
    }
}

// Guest pages [m->voff, + size) of an image's pool under its tiles
static void apply(SpImg *im, const Map *m) {
    enum { BATCH = 512 };
    static VkSparseImageMemoryBind bb[BATCH];
    uint32_t n = 0;
    PPool *pp = m->phys ? ppool_of(m->phys, m->phys_size) : NULL;
    if (pp) bind_fixed(im, pp);
    uint32_t sub_w = im->gran.width, sub_h = im->gran.height;
    uint32_t gtw = im->gtw >> im->shift, gth = im->gth >> im->shift;  // (a guest tile on this image)
    uint32_t fx = gtw / sub_w ? gtw / sub_w : 1, fy = gth / sub_h ? gth / sub_h : 1;
    for (uint64_t off = 0; off < m->size; off += GUEST_PAGE) {
        uint64_t v = m->voff + off;
        if (v < im->pool_offset) continue;
        v -= im->pool_offset;
        uint32_t layer = (uint32_t)(v / im->layer_stride);
        if (layer >= im->layers) continue;
        uint64_t ti = v % im->layer_stride / GUEST_PAGE;
        uint32_t level = 0, tx = 0, ty = 0;
        for (; level < im->tiled; level++) {
            uint32_t lw = im->w >> level, lh = im->h >> level;
            tx = (lw + im->gtw - 1) / im->gtw, ty = (lh + im->gth - 1) / im->gth;
            if (ti < (uint64_t)tx * ty) break;
            ti -= (uint64_t)tx * ty;
        }
        if (level == im->tiled || level < im->shift) continue;
        uint32_t hl = level - im->shift;
        if (hl >= im->tail_first) continue;
        uint32_t gx = (uint32_t)(ti % tx), gy = (uint32_t)(ti / tx);
        uint32_t hw = im->w >> level, hh = im->h >> level;  // (the host level: guest level `level`'s size)
        for (uint32_t j = 0; j < fy; j++)
            for (uint32_t i = 0; i < fx; i++) {
                uint32_t x = (gx * fx + i) * sub_w, y = (gy * fy + j) * sub_h;
                if (x >= hw || y >= hh) continue;
                VkDeviceMemory mem = VK_NULL_HANDLE;
                VkDeviceSize mo = 0;
                if (pp) {
                    uint64_t k = (m->poff + off) / GUEST_PAGE * PER_TILE + j * fx + i;
                    if (k >= pp->npages) continue;
                    if (!pp->pages[k]) {
                        uint32_t p;
                        if (!new_page(&p)) continue;
                        pp->pages[k] = p + 1;
                    }
                    mem = page_mem(pp->pages[k] - 1), mo = page_off(pp->pages[k] - 1);
                }
                bb[n++] = (VkSparseImageMemoryBind){.subresource = {VK_IMAGE_ASPECT_COLOR_BIT, hl, layer}, .offset = {(int32_t)x, (int32_t)y, 0},
                                                    .extent = {hw - x < sub_w ? hw - x : sub_w, hh - y < sub_h ? hh - y : sub_h, 1},
                                                    .memory = mem, .memoryOffset = mo};
                if (n == BATCH) { flush(im->image, bb, n); n = 0; }
            }
    }
    flush(im->image, bb, n);
}

// nvnMemoryPoolMapVirtual, in order with the submissions
void vk_sparse_map(uint64_t pool, uint64_t voff, uint64_t size, uint64_t phys, uint64_t poff, uint64_t phys_size) {
    VPool *v = vpool_of(pool);
    if (v->n == v->cap) { v->cap = v->cap ? v->cap * 2 : 64; v->m = realloc(v->m, v->cap * sizeof *v->m); }
    v->m[v->n++] = (Map){voff, size, phys, poff, phys_size};
    for (int i = 0; i < MAX_IMG; i++)
        if (imgs[i].used && imgs[i].pool == pool) apply(&imgs[i], &v->m[v->n - 1]);
    static uint64_t last;
    if (pages_used >> 12 != last) { last = pages_used >> 12; LOG("[sparse] %llu MB of tiles\n", (unsigned long long)(pages_used * page_size >> 20)); }
}

// A new sparse image: its mip tails (read by every far pixel) bound at once, then what the pool already maps
void vk_sparse_init(TexBackend *b, NvnTexture *t, uint32_t w, uint32_t h, uint32_t levels, uint32_t layers) {
    if (!fence) {
        VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        VK_CHECK(vkCreateFence(g_vk.dev, &fi, NULL, &fence));
    }
    uint32_t id = 0;
    while (id < MAX_IMG && imgs[id].used) id++;
    if (id == MAX_IMG) FATAL("sparse: more than %d images\n", MAX_IMG);
    VkMemoryRequirements mr;
    vkGetImageMemoryRequirements(g_vk.dev, b->image, &mr);
    uint32_t n = 0;
    vkGetImageSparseMemoryRequirements(g_vk.dev, b->image, &n, NULL);
    VkSparseImageMemoryRequirements rq[4];
    if (n > 4) n = 4;
    vkGetImageSparseMemoryRequirements(g_vk.dev, b->image, &n, rq);
    if (!n) { LOG("[sparse] no sparse requirements\n"); return; }
    if (!page_size) {
        page_size = mr.alignment;
        VkPhysicalDeviceMemoryProperties mp;
        vkGetPhysicalDeviceMemoryProperties(g_vk.phys, &mp);
        for (uint32_t i = 0; i < mp.memoryTypeCount && mem_type == ~0u; i++)
            if ((mr.memoryTypeBits >> i & 1) && (mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) mem_type = i;
    }
    uint32_t gtw, gth, tiled;
    nvn_sparse_tile(t->format, t->width, t->height, t->levels, &tiled, &gtw, &gth);
    uint64_t stride = 0;
    for (uint32_t l = 0; l < tiled; l++)
        stride += (uint64_t)(((t->width >> l) + gtw - 1) / gtw) * (((t->height >> l) + gth - 1) / gth) * GUEST_PAGE;
    imgs[id] = (SpImg){.image = b->image, .pool = t->pool ? t->pool->obj : 0, .pool_offset = t->pool_offset, .layer_stride = stride,
                       .gran = rq[0].formatProperties.imageGranularity, .tail_first = rq[0].imageMipTailFirstLod, .shift = b->sparse_shift,
                       .layers = layers, .w = t->width, .h = t->height, .gtw = gtw, .gth = gth, .tiled = tiled, .used = true};
    b->sparse_id = id + 1;
    LOG("[sparse] image %u: %ux%u x%u, %u levels (pool %llx): host tile %ux%u, tail from level %u; guest tile %ux%u, %u tiled levels, layer %llx\n",
        id, w, h, layers, levels, (unsigned long long)imgs[id].pool, imgs[id].gran.width, imgs[id].gran.height, rq[0].imageMipTailFirstLod,
        gtw, gth, tiled, (unsigned long long)stride);
    imgs[id].levels = levels;
    imgs[id].tail_off = rq[0].imageMipTailOffset, imgs[id].tail_size = rq[0].imageMipTailSize, imgs[id].tail_stride = rq[0].imageMipTailStride;
    imgs[id].tail_single = rq[0].formatProperties.flags & VK_SPARSE_IMAGE_FORMAT_SINGLE_MIPTAIL_BIT;
    VPool *v = vpool_of(imgs[id].pool);
    for (uint32_t i = 0; i < v->n; i++) apply(&imgs[id], &v->m[i]);
}

void vk_sparse_forget(TexBackend *b) {
    if (b->sparse_id) imgs[b->sparse_id - 1].used = false;
    b->sparse_id = 0;
}
