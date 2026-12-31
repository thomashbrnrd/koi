// NVN implemented on the host (from runtime/nvn by way of runtime32). Guest NVN objects hold a 64-bit pointer to a
// host object at offset 0; builders and small state objects store their fields directly in guest memory.
//
// nvn_decode() reads the arguments (AAPCS64), by the function's parameter types
// (nvn_sigs.txt), into the same order the 64-bit bodies use: integer / pointer / 64-bit arguments in x[0..],
// floats in f[0..]. Guest addresses stay addresses (GP() makes a host pointer of one).
#pragma once
#include "../kernel64.h"
#include "nvn_sigs.h"  // (generated from nvn_sigs.txt by tools/nvn_sigs.py)
#include "tegra.h"

typedef struct { uint64_t x[8]; float f[8]; } NvnArgs;
void nvn_decode(Cpu *c, const char *sig, NvnArgs *a);
const char *nvn_sig_of(const char *name);  // (by name, at run time; NULL: no entry)

#define NVN(name)                                                                                    \
    static void nvnbody_##name(Cpu *c, NvnArgs *na);                                                 \
    HLE_FUNC(#name, hle_##name) { NvnArgs na_; nvn_decode(c, NVNSIG_##name, &na_); nvnbody_##name(c, &na_); } \
    static void nvnbody_##name(Cpu *c, NvnArgs *na)

#define GP(a) ((void *)G2H(a))  // guest address -> host pointer
#define ADDR(a) H2G(G2H(a))      // guest pointer -> guest address, in full
// argument helpers
#define A(i) (na->x[(i)])
#define AP(i) ((void *)GP(na->x[(i)]))  // (bytes: GNU void * arithmetic; only for non-null arguments: GP(0) is not NULL)
#define AF(i) (na->f[(i)])
#define RET(v) do { c->x[0] = (uint64_t)(v); } while (0)  // (a 32-bit game's r1: arm32_hle_out)
#define RETF(fl) do { float f_ = (fl); uint32_t b_; memcpy(&b_, &f_, 4); c->v[0] = b_; } while (0)
#define HOST(T, guest) ((T *)(uintptr_t)(*(uint64_t *)GP(guest)))
#define SET_HOST(guest, p) (*(uint64_t *)GP(guest) = (uint64_t)(uintptr_t)(p))
#define G(T, base, off) (*(T *)((uint8_t *)GP(base) + (off)))

typedef struct NvnPool {
    uint64_t storage, size;  // storage: guest address
    uint32_t flags;
    uint64_t obj;  // the guest NVNmemoryPool (nvnTextureGetMemoryPool hands it back)
} NvnPool;
// CPU_NO_ACCESS, neither COMPRESSIBLE nor VIRTUAL: the CPU filled this storage before giving it to the pool, the GPU reads it
static inline bool nvn_pool_prefilled(const NvnPool *p) { return p && (p->flags & 0x281) == 1; }

typedef struct NvnTexture {
    TexLayout layout;
    uint32_t target, format, flags, width, height, depth, levels, samples, ds_mode;
    uint8_t swizzle[4];
    uint64_t stride;
    uint64_t addr;  // guest address of texel storage
    NvnPool *pool;
    uint64_t pool_offset;
    void *backend;  // renderer-side texture
    uint64_t debug_id;
    char label[64];
    uint32_t dead_at;  // finalized (objects.c graveyard): present count at the time, 0 = alive
    uint8_t shared_storage;  // another texture object is over the same storage (objects.c; exec.c storage_sync)
    const void *pool_id;     // its pool's identity: pool, kept through a frame capture (whose replay has no pools)
} NvnTexture;

typedef struct {
    uint32_t min_filter, mag_filter, wrap[3], compare_mode, compare_func, reduction;
    float lod_min, lod_max, lod_bias, max_aniso;
    float border[4];
    void *backend;
} NvnSamplerDesc;

// Our layout of the guest NVNtextureView, 16 bytes: the guest object is 0x28 bytes in older SDKs but totk's NVN 55
// keeps one in 16 bytes of stack with another object right after it (main 0x700052f6b0: its pointer overwritten)
typedef struct {
    uint8_t setmask;  // which fields are overridden
    uint8_t base_level, num_levels, target;
    uint16_t min_layer, num_layers;
    uint16_t format;
    uint8_t ds_mode, pad;
    uint8_t swizzle[4];
} NvnTextureView;

typedef struct {
    NvnTexture *tex;
    NvnTextureView view;
    bool has_view;
} NvnTexEntry;

typedef struct NvnDescPool {
    uint64_t addr;
    int count;
    void *entries;  // NvnTexEntry[] or NvnSamplerDesc[]
} NvnDescPool;

typedef struct NvnShaderStage {
    uint32_t stage;           // NVNshaderStage
    uint64_t code_addr;       // GPU (== guest) address of the code
    const uint8_t *control;   // control section: our copy (nvn_control_intern), NVN_CONTROL_SIZE bytes
    uint32_t const_offset, const_size;  // compiler constants (bound as c1), within the code blob
    void *backend;
    // Switch 2 (NVN2: code without the NVN header 0x12345678 - the control magic 0x98761234 is the same): SM86 code - graphics: a 0x80-byte program header and
    // the instructions, compute: the instructions - code_size bytes in all; the work group and shared memory come
    // from the control section (set_shaders)
    bool native;
    uint32_t code_size, local[3], shared;
} NvnShaderStage;

// A compute stage's work group and shared memory bytes (NVN: the control section's +0x748 and +0x754)
static inline uint32_t nvn_cs_layout(const NvnShaderStage *ss, uint32_t local[3]) {
    for (int i = 0; i < 3; i++) {
        local[i] = ss->native ? ss->local[i] : ss->control ? *(const uint32_t *)(ss->control + 0x748 + 4 * i) : 1;
        if (!local[i]) local[i] = 1;
    }
    return ss->native ? ss->shared : ss->control ? *(const uint32_t *)(ss->control + 0x754) : 0;
}
// The control section bytes kept (what's read: constants at 0x6FC/0x700, a compute stage's work group and shared
// memory at 0x748..0x758)
#define NVN_CONTROL_SIZE 0x760
const uint8_t *nvn_control_intern(const void *src);  // (objects.c)

typedef struct NvnProgram {
    NvnShaderStage stages[8];  // (6 task, 7 mesh)
    uint32_t stage_mask;
    void *backend;
} NvnProgram;

typedef struct NvnWindow {
    uint64_t textures[8];  // guest NVNtexture*
    int num, active, interval, next;
    int crop[4];
} NvnWindow;

typedef struct NvnSync {
    volatile int signaled;
    volatile uint64_t seq;  // GPU submission this fence belongs to (renderer_fence_seq), 0 = none
    volatile int pending;   // (NX_ASYNC_SUBMIT) queued for the backend thread, seq not known yet
    volatile uint64_t early;  // (NX_ASYNC_FENCE=early) the previous frame's last submission when it got its seq
} NvnSync;

// ---- command recording (stored in guest command memory)
typedef struct {
    uint64_t mem;    // current command memory chunk (guest address)
    uint64_t size;   // chunk size
    uint64_t used;   // bytes used in chunk
    uint64_t start;  // first record of the list being recorded
    uint64_t callback, callback_data;
    bool recording;
    uint64_t guest;  // the guest NVNcommandBuffer*
    uint64_t jump_at;  // where the list being recorded continues once memory is added (0: none)
    void *ovf_chunks;        // its overflow chunks (host memory, never reused while it lives: cmdbuf.c rec)
    uint64_t ovf_next;       // the next chunk's size (doubles up to OVF_MAX)
    void *pool;              // the NvnPool its command memory last came from (overflow chunks live as long)
    struct Body *body, *body_at;  // the list being recorded: its host records (first chunk, current) (cmdbuf.c Body)
    uint64_t body_used;           // bytes used in body_at
} NvnCmdBuf;

// One recorded command: header, the call's integer and float arguments (decoded: NvnArgs order), copied data.
typedef struct {
    uint32_t op, size;  // size includes the header, multiple of 8
    uint64_t x[7];      // arguments 1..7 (after the command buffer)
    float f[4];         // float arguments 0..3
    uint8_t extra[];
} CmdRec;

enum {
    CMD_END = 0, CMD_JUMP, CMD_CALL,
    CMD_BIND_PROGRAM, CMD_BIND_BLEND, CMD_BIND_CHANNEL_MASK, CMD_BIND_COLOR, CMD_BIND_DEPTH_STENCIL,
    CMD_BIND_MULTISAMPLE, CMD_BIND_POLYGON, CMD_BIND_VERTEX_ATTRIB, CMD_BIND_VERTEX_STREAM,
    CMD_BIND_VERTEX_BUFFERS, CMD_BIND_UNIFORM_BUFFERS, CMD_BIND_STORAGE_BUFFERS, CMD_BIND_TEXTURES,
    CMD_BIND_IMAGES, CMD_SET_TEXTURE_POOL, CMD_SET_SAMPLER_POOL, CMD_SET_RENDER_TARGETS,
    CMD_SET_VIEWPORTS, CMD_SET_SCISSORS, CMD_SET_DEPTH_RANGES, CMD_SET_BLEND_COLOR, CMD_SET_STENCIL,
    CMD_SET_PRIMITIVE_RESTART, CMD_SET_ALPHA_REF, CMD_SET_DEPTH_BOUNDS, CMD_SET_POLYGON_OFFSET,
    CMD_SET_LINE_WIDTH, CMD_SET_POINT_SIZE, CMD_SET_SAMPLE_MASK, CMD_SET_RENDER_ENABLE,
    CMD_CLEAR_COLOR, CMD_CLEAR_DEPTH_STENCIL, CMD_CLEAR_TEXTURE, CMD_CLEAR_BUFFER,
    CMD_DRAW_ARRAYS, CMD_DRAW_ELEMENTS, CMD_DRAW_ARRAYS_INDIRECT, CMD_DRAW_ELEMENTS_INDIRECT,
    CMD_MULTI_DRAW_ARRAYS_INDIRECT, CMD_MULTI_DRAW_ELEMENTS_INDIRECT, CMD_DRAW_MESH_TASKS,
    CMD_DISPATCH, CMD_DISPATCH_INDIRECT,
    CMD_COPY_BUFFER_TO_BUFFER, CMD_COPY_BUFFER_TO_TEXTURE, CMD_COPY_TEXTURE_TO_BUFFER,
    CMD_COPY_TEXTURE_TO_TEXTURE, CMD_DOWNSAMPLE, CMD_UPDATE_UNIFORM_BUFFER, CMD_FENCE_SYNC, CMD_WAIT_SYNC,
    CMD_BARRIER, CMD_SIGNAL_EVENT, CMD_WAIT_EVENT, CMD_REPORT_COUNTER, CMD_DISCARD_COLOR,
    CMD_DISCARD_DEPTH_STENCIL, CMD_SET_COPY_STRIDES, CMD_DRAW_TEXTURE, CMD_RESOLVE_DEPTH,
    CMD_SET_DEPTH_CLAMP, CMD_RESET_COUNTER, CMD_SET_RENDER_ENABLE_COND,
    CMD_BIND_SEPARATE_TEXTURES, CMD_BIND_SEPARATE_SAMPLERS,  // (stage, first, count; handles: st.septex / st.sepsmp)
    // NVN2 nvnCommandBuffer{Graphics,Compute}PushConstants(cb, selector, offset, size, data): x[0] selector, x[1]
    // offset, x[2] size; the data in extra: the GPU's root table (Ampere SET_ROOT_TABLE_SELECTOR / LOAD_ROOT_TABLE);
    // where shaders see it is not known yet - kept in st.push
    CMD_PUSH_GRAPHICS_CONSTANTS, CMD_PUSH_COMPUTE_CONSTANTS,
    CMD_COUNT
};

// NVN 55's Deferred binds (cmdbuf.c): x[3] the guest array, x[5] its length in bytes, x[6] this tag. The array is read
// again when the command runs - the GPU reads it then, and totk fills it after recording (the movie's frame textures:
// recorded once with a placeholder). The executors call this before they use the record.
#define CMD_DEFERRED_TAG 0x444546455252454Eull
// (An array the game has unmapped by then - totk, ~200 s in: the copy made at recording stays.)
void cmd_deferred_gone(const CmdRec *r);  // (cmdbuf.c: logs the first few)
static inline void cmd_refresh_deferred(CmdRec *r) {
    // (the tag alone isn't enough: a record written over an old one keeps whatever x[6] held - only the bind ops, with
    // the copy that fits the record)
    if (r->x[6] != CMD_DEFERRED_TAG || !r->x[3] || !r->x[5]) return;
    if (r->op != CMD_BIND_UNIFORM_BUFFERS && r->op != CMD_BIND_STORAGE_BUFFERS && r->op != CMD_BIND_TEXTURES &&
        r->op != CMD_BIND_IMAGES && r->op != CMD_BIND_SEPARATE_TEXTURES && r->op != CMD_BIND_SEPARATE_SAMPLERS)
        return;
    if (r->x[5] > r->size - sizeof *r || r->x[5] != r->x[2] * (r->op == CMD_BIND_UNIFORM_BUFFERS || r->op == CMD_BIND_STORAGE_BUFFERS ? 16 : 8))
        return;
    if (os_readable(r->x[3], r->x[5])) memcpy(r->extra, (const void *)GP(r->x[3]), r->x[5]);
    else cmd_deferred_gone(r);
}

// renderer backend (vulkan/)
void backend_init(void);
void cmd_ovf_pool_gone(void *pool);  // (cmdbuf.c) a memory pool was finalized: overflow chunks of its lists go
void backend_execute(uint64_t handle);            // run a recorded command list (guest address)
void backend_present(NvnTexture *tex);            // show a texture in the window
// the window's crop (nvnWindowSetCrop, pixels: x, y, w, h) of the texture being presented: the part shown (a game
// drawing 1080p into its 4K window textures says so - Switch 2 Fire Emblem); w 0: the whole texture
extern int32_t g_present_window_crop[4];
void backend_texture_destroyed(NvnTexture *tex);
void backend_textures_trim(void);                 // (each present, objects.c) release images nothing needs any more
void backend_pool_written(uint64_t addr, uint64_t size);  // guest range
void backend_texture_prefetch(NvnTexture *t);  // (the game registered it: textures.c)
void backend_pool_map(uint64_t pool, uint64_t voff, uint64_t size, uint64_t phys, uint64_t poff, uint64_t phys_size);  // nvnMemoryPoolMapVirtual
void nvn_sparse_tile(uint32_t format, uint32_t w, uint32_t h, uint32_t levels, uint32_t *tiled, uint32_t *tile_w, uint32_t *tile_h);
// host-made texels (decoded video, any thread): on the GPU at the texture's next use
void renderer_upload_rgba(NvnTexture *t, const void *rgba, uint32_t w, uint32_t h, uint32_t stride);
void backend_pool_created(uint64_t addr, uint64_t size, uint32_t flags);  // nvnMemoryPoolInitialize (storage, size, flags)
