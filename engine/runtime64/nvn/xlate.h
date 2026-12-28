// The Maxwell shader translator, as the runtime and the offline tool call it (tools/nxshader: eden's shader_recompiler
// with nxnative's backend changes, third_party/eden). One stage in, one shaders.pak entry out: the same bytes
// pipeline/shaders.py packs ahead of time (tools/nxshader/nxxlate.cpp translates them with this same function), so a
// stage the pak lacks and the runtime translates on the spot (nvn/shaders.c, the fallback) is what the next pak has.
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// A texture the stage was seen with: where its handle lives and what was bound there. type: the NVN texture target
// (0 1d, 1 2d, 2 3d, 3 1d array, 4 2d array, 5 2d ms, 6 2d ms array, 7 rectangle, 8 cube, 9 cube array, 10 buffer);
// kind: its format's components (0 float / normalized, 1 sint, 2 uint). Textures not listed are 2D float.
typedef struct {
    uint8_t cbuf, type, kind, pad;
    uint16_t offset;  // (bytes)
} NxsTex;

typedef struct {
    int stage;                 // 0 vertex, 1 fragment, 2 geometry, 3 task, 4 mesh, 5 compute (shaders.h STAGE_*)
    const uint8_t *code;       // graphics: the 0x50-byte program header and the instructions; compute: instructions
    uint32_t code_size;
    const uint8_t *c1;         // the compiler constants (BRX jump tables, folded constants), or NULL
    uint32_t c1_size;
    uint8_t kinds[32];         // vertex: the attributes' component kinds; fragment: the colour targets' (8);
                               // geometry: [0] the input primitive (eden InputTopology: 0 points, 1 lines,
                               // 2 lines adjacency, 3 triangles, 4 triangles adjacency); fragment: [7] = 8 drawn by a mesh
                               // program; mesh: [location * 4 + component] 1 what its fragment stage reads flat
    uint32_t local[3], shared; // compute: work group size, shared memory bytes; task, mesh: threads, vertices, primitives
    int ntex;
    const NxsTex *tex;
    int native;                // 1: Switch 2 (NVN2) code - SM86 instructions, 16 bytes each, lowered to Maxwell first
                               // (third_party/eden frontend/ampere, from eden-nx2); graphics: after a 0x80-byte
                               // program header (the first 0x50 bytes as Maxwell's), compute: no header
} NxsJob;

// The stage's pak entry (malloc'd: free() it), or NULL when it can't be translated (msg: why, one line). notes: the
// translator's warnings, if anything (one per line; may be NULL).
uint8_t *nxs_translate(const NxsJob *job, uint32_t *size, char *msg, size_t msg_cap, char *notes, size_t notes_cap);

// The pak format the entries are in (pipeline/shaders.py PAK_VERSION, nvn/shaders.c)
#define NXS_PAK_VERSION 4

#ifdef __cplusplus
}
#endif
