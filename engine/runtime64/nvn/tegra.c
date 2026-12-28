// Tegra X1 block-linear layout. A GOB is 64 bytes x 8 rows; blocks stack GOBs vertically
// (block height) and in depth (block depth). Levels shrink their block height as they shrink.
#include "tegra.h"

#include <stdlib.h>
#include <string.h>

static uint32_t div_up(uint32_t a, uint32_t b) { return (a + b - 1) / b; }
static uint64_t align_up(uint64_t a, uint64_t b) { return (a + b - 1) / b * b; }

uint32_t tegra_default_block_height_log2(uint32_t height_in_blocks) {
    uint32_t gobs = div_up(height_in_blocks, 8);
    uint32_t log2 = 0;
    while ((1u << log2) < gobs && log2 < 4) log2++;
    return log2;
}

static uint32_t block_depth_for(uint32_t depth) {
    uint32_t log2 = 0;
    while ((1u << log2) < depth && log2 < 5) log2++;
    return log2;
}

void tegra_layout_init(TexLayout *t) {
    uint32_t hb = div_up(t->height, t->fmt->bh);
    t->block_height_log2 = tegra_default_block_height_log2(hb);
    t->block_depth_log2 = t->depth > 1 ? block_depth_for(t->depth) : 0;
    // 3D: a block is at most 16 GOBs, depth first - the block depth up to 16 slices, the block height what is left.
    // Found from the texels the games write: Smash's 16x16x16 RGBA8 colour-grading LUT is one GOB high and 16 deep (two
    // GOBs high, magenta and green stages), Darksiders II's 32x32x32 one too (the default 4 GOBs x 32 slices made every
    // colour of the frame psychedelic; of all heights and depths only 1 x 16 reads as a smooth LUT), Toad's 8x8x8 1 x 8.
    if (t->depth > 1) {
        if (t->block_depth_log2 > 4) t->block_depth_log2 = 4;
        if (t->block_height_log2 > 4 - t->block_depth_log2) t->block_height_log2 = 4 - t->block_depth_log2;
    }
}

// Block height shrinks with the level so a block never exceeds the level height.
static uint32_t level_block_height(uint32_t bh_log2, uint32_t hb) {
    while (bh_log2 > 0 && (8u << (bh_log2 - 1)) >= hb) bh_log2--;
    return bh_log2;
}

static uint32_t level_block_depth(uint32_t bd_log2, uint32_t d) {
    while (bd_log2 > 0 && (1u << (bd_log2 - 1)) >= d) bd_log2--;
    return bd_log2;
}

static uint64_t level_size(const TexLayout *t, uint32_t level, LevelLayout *out) {
    uint32_t w = t->width >> level, h = t->height >> level, d = t->depth >> level;
    if (!w) w = 1;
    if (!h) h = 1;
    if (!d) d = 1;
    uint32_t wb = div_up(w, t->fmt->bw), hb = div_up(h, t->fmt->bh);
    uint32_t bh = level_block_height(t->block_height_log2, hb);
    uint32_t bd = level_block_depth(t->block_depth_log2, d);
    uint32_t gob_rows = 8u << bh, gob_depth = 1u << bd;
    uint64_t width_gobs = div_up(wb * t->fmt->bpb, 64);
    uint64_t size = width_gobs * 512 * (1u << bh) * (1u << bd) * div_up(hb, gob_rows) * div_up(d, gob_depth);
    if (out) {
        out->w = w; out->h = h; out->d = d;
        out->wb = wb; out->hb = hb;
        out->block_height_log2 = bh;
        out->block_depth_log2 = bd;
    }
    return size;
}

LevelLayout tegra_level(const TexLayout *t, uint32_t level) {
    LevelLayout l = {0};
    uint64_t off = 0;
    for (uint32_t i = 0; i < level; i++) off += level_size(t, i, NULL);
    level_size(t, level, &l);
    l.offset = off;
    return l;
}

uint64_t tegra_layer_size(const TexLayout *t) {
    uint64_t size = 0;
    for (uint32_t i = 0; i < t->levels; i++) size += level_size(t, i, NULL);
    if (t->layers > 1) {
        // layers are aligned to the level-0 block size
        uint32_t bh = t->block_height_log2;
        size = align_up(size, 512ull << bh);
    }
    return size;
}

uint64_t tegra_total_size(const TexLayout *t) {
    return tegra_layer_size(t) * (t->layers ? t->layers : 1);
}

// Switch 2 (T239) GOBs: bits 5 and 6 of an offset inside the GOB trade places - the second 16-byte sector of a row at
// +64 and the odd row pairs at +32 (eden-nx2's NativeGobOffset: offset ^ d << 5 ^ d << 6, d = bit 5 ^ bit 6). On for
// Switch 2 programs (main64.c, the program id); text and textures came out in a checkerboard of their sectors.
bool g_tegra_gob2;

// Offset of byte (x bytes, y rows, z slices) within a block-linear surface.
static inline uint64_t gob_offset(uint32_t xb, uint32_t y, uint32_t z, uint32_t width_gobs, uint32_t bh_log2,
                                  uint32_t bd_log2, uint64_t slice_blocks_rows) {
    uint32_t gob_x = xb >> 6, gob_y = y >> 3;
    uint32_t block_y = gob_y >> bh_log2, gob_in_block_y = gob_y & ((1u << bh_log2) - 1);
    uint32_t block_z = z >> bd_log2, z_in_block = z & ((1u << bd_log2) - 1);
    uint64_t block_size = 512ull << (bh_log2 + bd_log2);
    uint64_t off = ((uint64_t)block_z * slice_blocks_rows + block_y) * width_gobs * block_size;
    off += (uint64_t)gob_x * block_size;
    off += ((uint64_t)z_in_block << bh_log2 | gob_in_block_y) * 512;
    // within the GOB: 64x8 bytes arranged in 16-byte sectors
    uint32_t xi = xb & 63, yi = y & 7;
    if (g_tegra_gob2)
        return off + (((xi >> 5) << 8) | ((yi >> 2) << 7) | (((xi >> 4) & 1) << 6) | (((yi >> 1) & 1) << 5) |
                      ((yi & 1) << 4) | (xi & 0x0F));
    off += ((xi >> 5) << 8) | ((yi >> 1) << 6) | (((xi >> 4) & 1) << 5) | ((yi & 1) << 4) | (xi & 0x0F);
    return off;
}

// GOB by GOB: each GOB's place worked out once, then its 8 rows x 4 sectors of 16 bytes at their fixed spots (as
// gob_offset puts them). The same bytes as copy_surface_ref below (tests/test_tegra.c compares the two), twice as fast
// (16 MB of BC blocks: 0.43 ms against 0.90). NX_TEGRA_REF=1: the reference.
static void copy_surface_ref(const uint8_t *src, uint8_t *dst, uint32_t wb, uint32_t hb, uint32_t d, uint32_t bpb,
                             uint32_t bh_log2, uint32_t bd_log2, bool to_linear);
// (rows of GOBs [gy0, gy1) of every slice: tegra_deswizzle_rows, which threads split a level by)
static void copy_rows(const uint8_t *src, uint8_t *dst, uint32_t wb, uint32_t hb, uint32_t d, uint32_t bpb,
                      uint32_t bh_log2, uint32_t bd_log2, bool to_linear, uint32_t gy0, uint32_t gy1) {
    uint32_t row_bytes = wb * bpb;
    uint32_t width_gobs = (row_bytes + 63) / 64;
    uint32_t gob_rows = 8u << bh_log2;
    uint64_t blocks_rows = (hb + gob_rows - 1) / gob_rows;
    uint64_t block_size = 512ull << (bh_log2 + bd_log2);
    uint32_t gobs_y = (hb + 7) / 8;
    if (gy1 > gobs_y) gy1 = gobs_y;
    const uint32_t s1 = g_tegra_gob2 ? 64 : 32;  // (the second 16-byte sector of a GOB row: gob_offset)
    for (uint32_t z = 0; z < d; z++) {
        uint32_t block_z = z >> bd_log2, z_in_block = z & ((1u << bd_log2) - 1);
        for (uint32_t gy = gy0; gy < gy1; gy++) {
            uint32_t block_y = gy >> bh_log2, gob_in_block_y = gy & ((1u << bh_log2) - 1);
            uint64_t row_base = ((uint64_t)block_z * blocks_rows + block_y) * width_gobs * block_size +
                                ((uint64_t)z_in_block << bh_log2 | gob_in_block_y) * 512;
            uint32_t rows = hb - gy * 8 < 8 ? hb - gy * 8 : 8;
            for (uint32_t gx = 0; gx < width_gobs; gx++) {
                uint64_t gob = row_base + (uint64_t)gx * block_size;
                uint32_t x0 = gx * 64, xn = row_bytes - x0 < 64 ? row_bytes - x0 : 64;
                for (uint32_t yi = 0; yi < rows; yi++) {
                    uint64_t lin_off = ((uint64_t)z * hb + gy * 8 + yi) * row_bytes + x0;
                    uint32_t yo = g_tegra_gob2 ? ((yi >> 2) << 7) | (((yi >> 1) & 1) << 5) | ((yi & 1) << 4)
                                               : ((yi >> 1) << 6) | ((yi & 1) << 4);
                    if (xn == 64) {  // (whole sectors: 0-15, 16-31 at +32 (+64), 32-47 at +256, 48-63 at +288 (+320))
                        const uint64_t g = gob + yo;
                        if (to_linear) {
                            memcpy(dst + lin_off, src + g, 16);
                            memcpy(dst + lin_off + 16, src + g + s1, 16);
                            memcpy(dst + lin_off + 32, src + g + 256, 16);
                            memcpy(dst + lin_off + 48, src + g + 256 + s1, 16);
                        } else {
                            memcpy(dst + g, src + lin_off, 16);
                            memcpy(dst + g + s1, src + lin_off + 16, 16);
                            memcpy(dst + g + 256, src + lin_off + 32, 16);
                            memcpy(dst + g + 256 + s1, src + lin_off + 48, 16);
                        }
                        continue;
                    }
                    for (uint32_t xi = 0; xi < xn; xi += 16) {
                        uint32_t n = xn - xi < 16 ? xn - xi : 16;
                        uint64_t g = gob + yo + (((xi >> 5) << 8) | (((xi >> 4) & 1) ? s1 : 0));
                        if (to_linear) memcpy(dst + lin_off + xi, src + g, n);
                        else memcpy(dst + g, src + lin_off + xi, n);
                    }
                }
            }
        }
    }
}

static void copy_surface(const uint8_t *src, uint8_t *dst, uint32_t wb, uint32_t hb, uint32_t d, uint32_t bpb,
                         uint32_t bh_log2, uint32_t bd_log2, bool to_linear) {
    static int ref = -1;
    if (ref < 0) ref = getenv("NX_TEGRA_REF") != NULL;
    if (ref) { copy_surface_ref(src, dst, wb, hb, d, bpb, bh_log2, bd_log2, to_linear); return; }
    copy_rows(src, dst, wb, hb, d, bpb, bh_log2, bd_log2, to_linear, 0, (hb + 7) / 8);
}

void tegra_deswizzle_rows(const uint8_t *src, uint8_t *dst, uint32_t wb, uint32_t hb, uint32_t d, uint32_t bpb,
                          uint32_t bh_log2, uint32_t bd_log2, uint32_t gy0, uint32_t gy1) {
    copy_rows(src, dst, wb, hb, d, bpb, bh_log2, bd_log2, true, gy0, gy1);
}

static void copy_surface_ref(const uint8_t *src, uint8_t *dst, uint32_t wb, uint32_t hb, uint32_t d, uint32_t bpb,
                             uint32_t bh_log2, uint32_t bd_log2, bool to_linear) {
    uint32_t row_bytes = wb * bpb;
    uint32_t width_gobs = (row_bytes + 63) / 64;
    uint32_t gob_rows = 8u << bh_log2;
    uint64_t blocks_rows = (hb + gob_rows - 1) / gob_rows;
    for (uint32_t z = 0; z < d; z++) {
        for (uint32_t y = 0; y < hb; y++) {
            uint8_t *lin = dst + ((uint64_t)z * hb + y) * row_bytes;
            const uint8_t *lin_src = src + ((uint64_t)z * hb + y) * row_bytes;
            // 16-byte runs are contiguous in both layouts
            for (uint32_t x = 0; x < row_bytes; x += 16) {
                uint32_t n = row_bytes - x < 16 ? row_bytes - x : 16;
                uint64_t o = gob_offset(x, y, z, width_gobs, bh_log2, bd_log2, blocks_rows);
                if (to_linear) memcpy(lin + x, src + o, n);
                else memcpy(dst + o, lin_src + x, n);
            }
        }
    }
}

void tegra_deswizzle(const uint8_t *src, uint8_t *dst, uint32_t wb, uint32_t hb, uint32_t d, uint32_t bpb,
                     uint32_t bh_log2, uint32_t bd_log2) {
    copy_surface(src, dst, wb, hb, d, bpb, bh_log2, bd_log2, true);
}

void tegra_swizzle(const uint8_t *src, uint8_t *dst, uint32_t wb, uint32_t hb, uint32_t d, uint32_t bpb,
                   uint32_t bh_log2, uint32_t bd_log2) {
    copy_surface(src, dst, wb, hb, d, bpb, bh_log2, bd_log2, false);
}
