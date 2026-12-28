// NVN shader stages, shared by the backends: rundir/shaders.pak (translated ahead of time, pipeline/shaders.py),
// stage keys, the fallback for a stage the pak lacks, and the miss log that feeds the next pak. One translator does
// both: tools/nxshader (eden's shader_recompiler, xlate.h) - nxxlate ahead of time, nxs_translate here on a worker
// thread (nx_shader_fallback). A stage looked up by key and not found is a miss: the draw is skipped until the
// fallback has it (the next frame or so), and a job is logged to rundir/shader_misses.jsonl (code blobs in
// rundir/shader_in/) for the next pak. What a stage's code is depends on the backend: SPIR-V with Vulkan descriptor
// bindings (nvn/vulkan), or a metallib with Metal slots (pipeline/shaders_msl.py, nvn/metal; no fallback there yet).
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "nvn.h"
#include "xlate.h"

// Shader stages (NVN's order) and the texture view types a shader samples (NxTexture.textype)
enum { STAGE_VERTEX = 0, STAGE_FRAGMENT = 1, STAGE_GEOMETRY = 2, STAGE_TESS_CTRL = 3, STAGE_TESS_EVAL = 4,
       STAGE_COMPUTE = 5 };
enum { STAGE_TASK = 3, STAGE_MESH = 4 };  // (the translator's numbers: no tessellation here. NVN2 binds them as stages 6 and 7)
enum { TEXTYPE_1D, TEXTYPE_2D, TEXTYPE_3D, TEXTYPE_CUBE, TEXTYPE_2D_ARRAY, TEXTYPE_CUBE_ARRAY, TEXTYPE_1D_ARRAY,
       TEXTYPE_BUFFER, TEXTYPE_2D_MS };

// Ryujinx SamplerType: dimension in the low byte, plus these flags
enum { RYU_TEX_1D = 1, RYU_TEX_BUFFER = 2, RYU_TEX_2D = 3, RYU_TEX_3D = 4, RYU_TEX_CUBE = 5,
       RYU_TEX_ARRAY = 1 << 8, RYU_TEX_MS = 1 << 9, RYU_TEX_SHADOW = 1 << 10 };

typedef struct {
    uint16_t binding, type;         // binding: the descriptor binding (Vulkan) or the Metal slot; type: Ryujinx SamplerType
    uint8_t cbuf, samp_cbuf;        // where the handle lives: cbuf 2 = the bound textures (NVN's handle bank)
    uint16_t offset, samp_offset;   // word offsets of the handle and of a second handle word in their cbufs
    uint16_t array;                 // descriptors (1: not an array)
    uint8_t handle_type, format;    // 0 one handle word, 1 two OR'ed, 4 the pool array, 5 in a storage buffer; Ryujinx TextureFormat (images)
    uint8_t shift, samp_shift;      // handle = word << shift | word2 << samp_shift
    uint8_t size_shift;             // an array element's handle is 1 << size_shift bytes after the previous one
    bool separate, is_image, needs_scale, image_store, image_float;  // (image_float: converts as its format says)
    uint8_t textype;                // TEXTYPE_* of the view to bind
} NxTexture;

typedef struct { uint16_t binding; uint8_t slot; uint32_t size; } NxCbuf;  // size: the stage reads nothing past it
typedef struct { uint16_t binding; uint8_t slot, cb_slot; uint16_t cb_offset; bool write; } NxSbuf;

typedef struct {
    int stage;                      // STAGE_VERTEX / STAGE_FRAGMENT / STAGE_GEOMETRY / STAGE_COMPUTE
    uint32_t attr_mask;             // vertex: input locations read; geometry: the generic varyings read
    uint32_t out_mask;              // fragment: components written, 4 bits per colour target
    uint32_t cbuf_mask;             // constant buffers read (bit = hardware cbuf index)
    bool uses_frag_coord, uses_instance_id;
    bool uses_gmem_store;           // writes a storage buffer
    bool uses_support;              // (Metal) reads Ryujinx's support buffer, bound at slot 0
    uint32_t io_mask;               // (a stage translated alone) the generic varyings it writes (vertex,
                                    // geometry) or reads (fragment), by location
    int ncbuf, nsbuf, ntex;         // ntex: textures, then images
    NxCbuf cbuf[18];
    NxSbuf sbuf[16];
    NxTexture tex[64];
    const uint32_t *spv;            // (inside the pak) the stage's code: SPIR-V (Vulkan) or a metallib (Metal: the
    uint32_t nwords;                //  program's library, the same for both stages), in 32-bit words
} NxStage;

typedef struct {
    uint64_t key;
    int nstages;                    // graphics: vertex (+ fragment); compute: 1
    uint32_t local[3];              // compute work group size
    NxStage st[2];
} NxProgram;

void nx_shaders_init(void);  // (reads rundir/shaders.pak once)
// NULL: neither in shaders.pak nor translated by the fallback yet (a miss: log it with nx_shader_miss_*)
const NxProgram *nx_program_find(uint64_t key);
const NxProgram *nx_program_at(uint32_t i);  // (the pak's entries in order; NULL: past the last)
uint64_t nx_hash(uint64_t h, const void *p, size_t n);

// A stage's code as the translator takes it: the blob (graphics: SPH + instructions; compute: instructions) and the
// compiler constants after it (c1: BRX jump tables). Content-hashed once per code address.
typedef struct {
    uint64_t addr, size, c1_addr, c1_size;
    uint64_t hash;                  // of the code and c1 bytes
    uint32_t sph_mask;              // from the shader header: vertex: the attributes it loads; fragment: the colour
                                    // targets it writes
    uint8_t native;                 // Switch 2 SM86 code (xlate.h NxsJob.native)
} NxCode;
const NxCode *nx_code(const NvnShaderStage *ss, int stage);

// The key of a stage translated alone (both backends; pipeline/shader_aot.py makes the same keys offline): its code
// hash and the component kinds (0 float, 1 sint, 2 uint) of what it exchanges with fixed function - vertex: kinds[32]
// of the attributes, fragment: kinds[8] of the colour targets - where the shader header says it uses them; geometry:
// kinds[0], the input primitive (xlate.h).
uint64_t nx_stage_key(const NxCode *c, int stage, const uint8_t *kinds);

// The job a miss logs (tools/ryuxlate's format). tex/img: "<cbuf>:<offset>" -> type / format, as JSON members
// (may be empty).
typedef struct { const NxCode *code; const char *tex, *img; uint32_t cbuf_use; const uint32_t *local; } NxMissStage;  // (local: task, mesh)
void nx_shader_miss_stage(uint64_t key, int stage, const NxMissStage *s, const uint8_t *kinds, bool one_shot);
void nx_shader_miss_cs(uint64_t key, const NxMissStage *cs, const uint32_t local[3], uint32_t shared);

// The fallback: a stage the pak lacks, translated on a worker thread with what the miss saw (the job the pak's next
// build translates the same way). Starts it once per key and returns the stage when it is there; NULL until then
// (skip the draw) and for good if it can't be translated (logged once). wait: block until it is done (a one-shot
// target). Off (NX_SHADER_XLATE=0: nx.py run, so a run's misses reproduce): always NULL.
typedef struct {
    const NxCode *code;
    int stage;
    const uint8_t *kinds;           // vertex: 32 attributes, fragment: 8 colour targets
    const NxsTex *tex;              // the textures bound (types, integer formats)
    int ntex;
    uint32_t local[3], shared;      // compute
} NxXlateReq;
const NxProgram *nx_shader_fallback(uint64_t key, const NxXlateReq *r, bool wait);
const NxProgram *nx_shader_retranslate(uint64_t key, const NxXlateReq *r);
bool nx_shader_fallback_on(void);
uint32_t nx_shader_gen(void);  // bumped whenever a translation lands: a cache of missing programs looks again

