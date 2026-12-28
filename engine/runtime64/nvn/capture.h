// A frame captured whole for an offline replay (F10 -> snap_<n>_frame/; `nx.py frame` replays it), shared by the
// backends: capture.c holds what doesn't depend on the GPU API (the records, the guest pages, the objects, the files
// and the replay's driver); each backend (nvn/metal/capture.m, nvn/vulkan/capture.c) supplies the fcb_* hooks below
// for the parts that do (its texture state, the render targets' contents, its device without a window).
//
// What a capture holds (the frame after the F10, from one present to the next):
//   stream.bin   the records the backend's exec_list ran, in order (CMD_JUMP / CMD_CALL followed, so one flat list), a
//                CMD_END after each submission; records that talk to the CPU (fences, counters) are no-ops (CMD_BARRIER)
//   state.bin    the backend executor's state at the frame's start (bound program, targets, pools, ...: its `st`)
//   objects.bin  the host objects the records and the state point at, by their address then (textures with their
//                backend state, texture / sampler pools, programs), and which textures the frame used
//   mem.bin      every guest page the frame read (or wrote in place), as it was when first touched: vertex, index,
//                constant and storage buffers, texture storage, shader code; `nx.py play` compresses it (mem.bin.zst)
//   texdata.bin  render targets as they were before the frame, for those it reads first (sampled, loaded, copied
//                into a part): copied on the GPU at their first use, read back at the end (FcTexData records)
//   meta.txt     the backend, the frame number, window origin / depth modes, render scale, the guest heap's extent,
//                the presented texture
//   draws.tsv, passes.tsv, final.bmp   what the live frame did (the backend's frame tables); passes/*.bmp, each pass's
//                images, only with NX_FRAME_PASS_IMAGES=1 (hundreds of them: the replay makes the same ones on demand)
// The replay (fc_replay: the game's executable with NX_FRAME_REPLAY, no game code runs) maps the pages back at their
// addresses, makes the objects again (pointers in records and state translated), restores the targets and runs the
// records through the same executor, headless, its shaders and pipelines built before the draws that need them; its
// tables and images go to NX_FRAME_OUT. A capture replays on the backend that made it (texdata.bin and state.bin are
// that backend's).
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include "nvn.h"

extern int g_fc_on;      // capturing the frame being made
extern int g_fc_replay;  // this process replays a capture
void fc_begin(const char *dir);          // (backend_present, after F10's snapshot) capture the next frame into dir
void fc_end(NvnTexture *presented);      // (backend_present) the captured frame is presented: write it out
void fc_mem(uint64_t addr, uint64_t size);         // guest memory the frame reads (or writes where it is)
#define FC_MEM(addr, size) do { if (g_fc_on | g_fc_replay) fc_mem((addr), (size)); } while (0)
void fc_record(const CmdRec *r);                   // (exec_list) a record as it runs
void fc_submit_begin(void);                        // (backend_execute) a submission starts
void fc_submit_end(void);                          // (backend_execute) the end of a submission
// (the backend's texture lookup, capturing or replaying) before each use of a texture; gpu_owned: its contents are the
// GPU's (a render target, a copy destination), not the CPU's texels in guest memory
void fc_tex_use(NvnTexture *t, bool for_render, bool gpu_owned);
void fc_tex_loaded(NvnTexture *t);                 // its contents from before this frame are read (a load, a copy into a part)
void fc_tex_ref(NvnTexture *t);                    // an object the frame refers to
void fc_pool_ref(NvnDescPool *p, bool textures);
void fc_prog_code(const NvnProgram *np);           // the code and control sections of a program's stages
const char *fc_out_dir(void);                      // where tables and images go (NULL: nothing is captured / replayed)
uint32_t fc_tex_name(NvnTexture *t);               // a texture's name in the tables (the same in capture and replay)
bool fc_draw_disabled(uint32_t draw);              // (replay: --disable-draws)
int fc_dump_pass(void);                            // (replay: --pass) -1 every pass
long fc_dump_draw(void);                           // (replay: --dump) -1 none
int fc_replay(const char *dir);                    // (main64.c, NX_FRAME_REPLAY) the replay process
// draws.tsv / passes.tsv in fc_out_dir() with their header rows (the same columns on every backend), and passes/
FILE *fc_table_open(const char *name);
bool fc_pass_images(void);  // each pass's images (passes/): a replay's (--pass: that one), the live capture's on request
// (replay, the backend's texture lookup while the frame runs) a texture the frame reads; with NX_FRAME_TEXTURES the
// replay ends with textures.tsv and textures/<name>.bmp, each one as the frame left it (nx.py textures)
void fc_tex_seen(NvnTexture *t, bool for_render, bool gpu_owned);

// texdata.bin: a level / slice / plane (0 colour or depth, 1 the stencil of a packed format) of a target, `bytes` of
// tightly packed rows (bpr bytes each: a row of blocks for compressed formats; w x h in texels) after this header
typedef struct { uint64_t tex; uint32_t level, slice, plane, w, h, d, bpr; uint64_t bytes; } FcTexData;

// ---- what each backend supplies
const char *fcb_name(void);                        // "metal", "vulkan": meta.txt's backend
void fcb_frame_begin(void);                        // (fc_begin) the frame starts from here: pending work resolved, tables open
void fcb_frame_end(void);                          // (fc_end, replay) the tables are done
void fcb_gpuprof(bool on);                         // (replay, NX_FRAME_GPUPROF) on: time the next translation per pass on the GPU; off: log it
size_t fcb_state_save(void *out, size_t cap);      // the executor's state (registering what it refers to: fc_tex_ref ...)
void fcb_state_load(const void *in, size_t n, void *(*reloc)(uint64_t orig));
size_t fcb_tex_state_get(NvnTexture *t, void *out, size_t cap);  // a texture's backend state the frame starts from
void fcb_tex_state_set(NvnTexture *t, const void *in, size_t n);  // (replay) the same, made again
void *fcb_pre_copy(NvnTexture *t);                 // a copy of a GPU-owned texture's contents now (NULL: none)
void fcb_pre_write(void *copy, NvnTexture *t, FILE *f);  // that copy read back into texdata.bin
void fcb_pre_free(void *copy);
bool fcb_texdata_restore(NvnTexture *t, const FcTexData *h, const void *data);  // (replay) false: doesn't fit t here
void fcb_save_texture(NvnTexture *t, const char *path);  // a colour texture as BMP (raw bytes: sRGB not decoded)
bool fcb_replay_init(void);                        // (replay) the device without a window, the executor, the shaders
void fcb_set_frame_counts(uint64_t presents);      // (replay) the present counters as the captured frame began
