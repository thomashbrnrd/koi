// ASTC LDR decoder (2D blocks) to RGBA8, for GPUs without native ASTC (desktop NVIDIA / AMD).
// Bit-exact with ARM astcenc's 8-bit (decode_unorm8) decode, -dl (srgb = false) / -ds (srgb = true).
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// blocks: row-major 16-byte blocks covering ceil(width/bw) x ceil(height/bh).
// rgba_out: width*height*4 bytes, tightly packed rows. Values are the 8-bit UNORM results (no sRGB
// -> linear conversion; srgb only selects the sRGB endpoint expansion, which changes rounding).
// Error / illegal blocks and HDR content decode to magenta (FF 00 FF FF).
void astc_decode_ldr(const uint8_t *blocks, uint32_t width, uint32_t height, uint32_t bw, uint32_t bh,
                     bool srgb, uint8_t *rgba_out);

// Several decodes at once (a texture's levels and layers), spread over the decode pool by rows of blocks.
// (bc_out: also BC3 blocks there, rows of (width + 3) / 4 blocks; the block height a multiple of 4)
typedef struct { const uint8_t *blocks; uint32_t width, height; uint8_t *rgba_out; uint8_t *bc_out; } AstcItem;
void bc3_encode_rows(const uint8_t *rgba, uint32_t w, uint32_t h, uint8_t *out, uint32_t y0, uint32_t y1);
void astc_decode_batch(const AstcItem *items, int n, uint32_t bw, uint32_t bh, bool srgb);

// BC3 of a copy's blocks, cached by content (astc.c). prefetch: from the guest's rows (row bytes apart), decoded in the background;
// fetch: packed blocks, n bytes, covering dw x dh texels, the BC3 into out (dw * dh bytes), decoded here if nobody did.
void astc_bc_prefetch(const uint8_t *src, uint64_t row, uint32_t wb, uint32_t hb, uint32_t bw, uint32_t bh, bool srgb);
void astc_bc_fetch(const uint8_t *blocks, size_t n, uint32_t dw, uint32_t dh, uint32_t bw, uint32_t bh, bool srgb, uint8_t *out);
// The same in parts: blocks malloc'ed (taken over) for the background; a look (waits for a decode under way; false: not there); a result.
void astc_bc_prefetch_blocks(uint8_t *blocks, size_t n, uint32_t dw, uint32_t dh, uint32_t bw, uint32_t bh, bool srgb);
bool astc_bc_try(const uint8_t *blocks, size_t n, uint32_t dw, uint32_t dh, uint32_t bw, uint32_t bh, bool srgb, uint8_t *out);
void astc_bc_store(const uint8_t *blocks, size_t n, uint32_t dw, uint32_t dh, uint32_t bw, uint32_t bh, bool srgb, const uint8_t *bc);
// (the same without the copy: bc is malloc'ed, and the cache owns it now)
void astc_bc_keep(const uint8_t *blocks, size_t n, uint32_t dw, uint32_t dh, uint32_t bw, uint32_t bh, bool srgb, uint8_t *bc);

// One block -> bw*bh*4 bytes (rows of bw texels). Returns false for an error block (output magenta).
bool astc_decode_block(const uint8_t block[16], uint32_t bw, uint32_t bh, bool srgb, uint8_t *rgba_out);
