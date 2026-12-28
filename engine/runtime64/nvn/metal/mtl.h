// Metal backend for the NVN layer (macOS, and later iOS): the counterpart of nvn/vulkan, built for Apple's unified
// memory instead of emulating Vulkan. Files: device.m (window, CAMetalLayer, present, screenshots, the UI loop),
// textures.m (formats, textures, uploads, views, samplers), exec.m (command lists: passes, draws, clears, copies,
// compute). Shaders are translated offline into metallibs (pipeline/shaders_msl.py) and packed in shaders.pak
// (../shaders.h); the runtime compiles only its own few built-in shaders, from source.
//
// What differs from the Vulkan backend, and why it is faster here:
//   - guest memory is the GPU's: the heap is wrapped as no-copy MTLBuffers (4 MB chunks, made as first needed), so
//     vertex, index and storage buffers are read in place - no copies, no vertex cache;
//   - hazards are Metal's to track (no barriers); encoders end where Vulkan ended render passes;
//   - a pass's first clears become its load actions (tile memory), not draws;
//   - constant buffers are still copied when encoded: NVN's inline UpdateUniformBuffer writes guest memory at record
//     time, so later draws of the same list must not see what earlier draws read.
// Compiled without ARC (-fno-objc-arc): Metal objects kept in C structs are retained / released by hand; every entry
// point from the game's threads runs in an autorelease pool.
#pragma once
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#include <stdbool.h>
#include <stdint.h>

#include "../las_compat.h"
#include "../renderer.h"
#include "../shaders.h"

typedef struct {
    id<MTLDevice> dev;
    id<MTLCommandQueue> queue;
    CAMetalLayer *layer;
} MtlG;
extern MtlG g_mtl;

// ---- submissions (exec.m)
id<MTLCommandBuffer> mtl_cmd(void);         // the pending submission's command buffer
id<MTLCommandBuffer> mtl_upload_cmd(void);  // its uploads: committed just before it
uint64_t mtl_pending_seq(void);             // the number the pending submission will get
uint64_t mtl_completed_seq(void);
void mtl_wait_seq(uint64_t seq);
void mtl_end_encoders(void);                // ends the open render / compute / blit encoder
id<MTLBlitCommandEncoder> mtl_blit(void);   // a blit encoder on the main command buffer (ends the others)
void mtl_submit(void);                      // commit the pending submission (if any)
void mtl_frame_present(id<CAMetalDrawable> d);  // (device.m) present with the pending submission

// Transient GPU-visible memory, alive until the submission it was allocated in has completed.
typedef struct { id<MTLBuffer> buf; uint64_t off; void *ptr; } MtlSpan;
MtlSpan mtl_transient(uint64_t size, uint64_t align);
MtlSpan mtl_transient_copy(const void *data, uint64_t size, uint64_t align);

// Guest memory as a GPU buffer, in place: the buffer and offset holding [addr, addr + size), nil where it can't be
// (not committed, or past what can be wrapped).
id<MTLBuffer> mtl_guest_buffer(uint64_t addr, uint64_t size, uint64_t *off);
id<MTLBuffer> mtl_guest_read(uint64_t addr, uint64_t size, uint64_t *off);  // (as above, to read: a copy where the game may write before the GPU has read)
bool nvn_early_fences(void);  // (../objects.c: fences are signaled before the GPU is done)

// ---- textures (textures.m)
typedef struct TexBackend {
    id<MTLTexture> tex;
    MTLPixelFormat format;
    MTLTextureType base_type;
    uint32_t width, height, depth, layers, levels, samples;
    bool is_depth, has_stencil;
    bool gpu_owned, uploaded, dynamic;
    uint64_t data_hash, sample_hash, checked_frame, full_frame;
    uint64_t wt_stamp;          // write generation its contents were read at (os_wtrack_*; 0: not tracked)
    uint8_t wt_changed, wt_same;  // consecutive checks the pages were written with new / the same contents
    bool wt_off;                // written too often (streamed, or shares pages with hot data): hashed instead
    bool scalable, presented;
    uint64_t touched_frame, frame_cleared;
    uint32_t game_w, game_h; int game_format;  // (as the game made it)
    uint64_t viewed_frame;                     // first read as another format or with its channels moved, compressed (0: no)
    uint64_t rt_last, rt_prev;  // present counts + 1 of the last two frames it was a render target (exec.m)
    uint32_t level_gen;
    uint64_t wgen;              // bumped by each draw / clear that may write it as a render target (exec.m)
    uint64_t wseq;              // when it was last written among the objects over its storage (exec.m storage_sync)
    float sx, sy;
    void *pending_rgba;         // host-produced pixels (video) waiting to be uploaded on the render thread
    uint32_t pending_w, pending_h, pending_stride;
    bool expand_rgb;            // RGB8: expanded to RGBA8 on upload
    int reg;                    // slot in textures.m's live list + 1 (a reboot destroys them all)
} TexBackend;

TexBackend *mtl_tex(NvnTexture *t, bool for_render);  // the texture (uploads CPU contents unless for_render)
MTLPixelFormat mtl_format(uint32_t nvn_format);
bool mtl_view_format_ok(MTLPixelFormat base, MTLPixelFormat view);
bool mtl_format_alpha_one(uint32_t nvn_format);
// A view of t (optionally through an NVN texture view) to sample as want_textype, or for rendering (render: one level
// and layer; *slice gets the layer / depth plane, *level the level, of the texture returned).
id<MTLTexture> mtl_view(NvnTexture *t, const NvnTextureView *v, bool has_view, bool render, int want_textype,
                        uint32_t *level, uint32_t *slice);
id<MTLTexture> mtl_dummy(int textype);
id<MTLSamplerState> mtl_sampler(NvnSamplerDesc *d);
id<MTLSamplerState> mtl_default_sampler(bool linear);
void mtl_collect_dead(void);
uint64_t mtl_frame_counter(void);
void mtl_save_texture(TexBackend *b, const char *path);  // (device.m) the image as BMP, raw bytes (sRGB not decoded)
void mtl_save_bgra(const char *path, const uint8_t *rgba, uint32_t w, uint32_t h);
id<MTLLibrary> mtl_builtin_library(void);  // (device.m) the runtime's own shaders
void mtl_clear_flush(TexBackend *b);   // (exec.m) run b's deferred clears (NULL: all) before reading / writing it
void mtl_clear_forget(TexBackend *b);  // (exec.m) b's Metal texture is going: its deferred clears with it

// ---- frame capture and offline replay (../capture.h: the shared part; capture.m: Metal's hooks). F10 captures the
// next frame whole into snap_<n>_frame/; `nx.py frame` replays it in this process without the game (main64.c:
// NX_FRAME_REPLAY), through the same exec.m.
#include "../capture.h"
// exec.m's state for the capture: saved at the frame's start (registering what it refers to), loaded in the replay
size_t mtl_exec_state_save(void *out, size_t cap);
void mtl_exec_state_load(const void *in, size_t n, void *(*reloc)(uint64_t orig));
void mtl_exec_frame_begin(void);                   // (fc_begin) pending clears run, frame counters reset, tables open
void mtl_exec_frame_end(void);                     // (fc_end) the tables are done
// textures.m: a texture's backend state the frame starts from
typedef struct {
    uint8_t has, scalable, presented, gpu_owned, uploaded, level_same, level_zero, pad;
    uint64_t touched_frame, frame_cleared;
} MtlTexCap;
void mtl_tex_cap_get(NvnTexture *t, MtlTexCap *c);
void mtl_tex_cap_set(NvnTexture *t, const MtlTexCap *c);
void mtl_set_frame_counts(uint64_t presents);      // (device.m: the replay starts at the captured frame)
