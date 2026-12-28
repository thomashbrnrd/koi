// NCE backend (Apple arm64): the game's own AArch64 code runs natively, rewritten offline (tools/nce/patch_nso.py)
// and embedded in the executable (pipeline/nce.py: <title>_nce.S and nce_game.c). docs/IOS.md.
#pragma once
#include "rt64.h"

// A rewritten site that enters the host (tools/nce/patch_nso.py gates.tsv), by its return point's module offset
enum { NCE_SVC, NCE_CNTPCT, NCE_CNTVCT, NCE_HLE };
#define NCE_SVC_VBLANKS 0xB07  // not one of the console's: mov w1, w0 with the vsyncs the last frame took (games/botw/patches.py)
uint32_t rt_frame_vblanks(uint32_t game);
typedef struct NceGate {
    uint32_t ret, orig;  // module offsets: the block's return point, the original instruction
    uint16_t kind, arg;  // svc: its number; cntpct / cntvct: the destination register; hle: 0
    const char *name;    // hle: the function the host implements (its HLE mark in runtime64/hle)
    HostFn fn;           //      and the host function (hle_<mangled>, as the IR backend links it)
} NceGate;

// A rewritten module image, in three pieces placed back at their offsets from the module's base (16 KB aligned):
// [0, w_off) code + the head of ro (r-x), [w_off, x1_off) the rest of ro + data + bss + key page (rw, copy on
// write), [x1_off, size) the patch area (r-x).
typedef struct NceImage {
    const char *name;
    const uint8_t *x0, *w, *x1;
    uint64_t w_off, x1_off, size;
    uint64_t text_size, ro_off, ro_size, data_off, data_size;  // (the NSO's segments; data_size includes bss)
    uint64_t key_page_off;
    const NceGate *gates;  // (sorted by ret)
    uint32_t ngates;
} NceImage;
extern const NceImage g_nce_images[];
extern const int g_nce_nimages;
extern bool g_nce_from_files;  // (pack/pack.c: the images are files, not signed pages of the executable)

void nce_map_module(Module *m, uint64_t base);  // (loader64.c: instead of decompressing the NSO)
void nce_modules_ready(void);                   // (after relocation: key pages, host function indices)
