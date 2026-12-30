// Executes recorded NVN command lists with Metal (the counterpart of nvn/vulkan/exec.c: the same NVN semantics -
// what is drawn, cleared, copied and when - on Metal's model, see mtl.h).
#include "../../front/clock.h"  // (SDL_GetTicksNS etc.: SDL on the desktop, os.h on iOS)
#include <float.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "mtl.h"
#include "../../os.h"
#include "../redline.h"

#define VB_TOP 30     // vertex stream s at buffer slot VB_TOP - s; a stage's own buffers are below ZERO_SLOT
#define ZERO_SLOT 14  // (0, 0, 0, 1) for vertex attributes without a stream (pipeline/shaders_msl.py)
#define NX_FC_DEPTH_M1 0
#define NX_FC_FLIP_Y 1
#define NX_FC_POINT_SIZE 2
#define NX_FC_ALPHA_OP 3 // fragment: uint, the alpha test's comparison (Maxwell AlphaTestOp, 8 always)
#define NX_FC_PAD 16     // + l: the vertex stage outputs a zero varying l a fragment stage reads (shaders_msl.py)
#define NX_ALPHA_SLOT 15 // fragment: float, the alpha test's reference (the SPIR-V's push constant, shaders_msl.py)

static uint64_t stat_draws, stat_skipped, stat_waited, stat_passes, stat_dispatches, stat_wait_ns, stat_flushes, stat_upload_bytes;
static uint64_t stat_feedback, stat_load_clears, stat_feedback_reused;
static _Atomic int stat_compiles;
static uint64_t stat_feedback_mips, stat_pass_kept, stat_ub_copied_bytes, stat_ub_updates, stat_clears_deferred, stat_clears_flushed, stat_stores_skipped, stat_exec_ns, stat_ub_inplace, stat_ub_copied, stat_ub_waits;
static uint64_t op_counts[CMD_COUNT];
extern bool g_debug_frame;
uint32_t nvn_window_origin(void);
uint32_t nvn_depth_mode(void);
bool renderer_origin_lower_left(void) { return nvn_window_origin() == 0; }
void renderer_texture_scale(NvnTexture *t, float *sx, float *sy);
bool renderer_texture_presented(NvnTexture *t);
bool renderer_texture_first_write(NvnTexture *t);
bool renderer_texture_level_fresh(NvnTexture *t);
bool renderer_texture_frame_fresh(NvnTexture *t);
void renderer_texture_mark_presented(NvnTexture *t);
uint64_t renderer_present_count(void);

static void skip_note(int line) {  // NX_LOG_SKIPS=1: the first few skipped draws of each kind (by line)
    static int on = -1, counts[8192];
    if (on < 0) on = getenv("NX_LOG_SKIPS") != NULL;
    if (on && line < 8192 && (counts[line]++ < 3 || counts[line] % 2000 == 0)) LOG("[skip] exec.m:%d (%d so far)\n", line, counts[line]);
}
// A draw not drawn: counted, logged (NX_LOG_SKIPS), and its reason in the frame's draw table (../capture.h)
static const char *fc_skip_why;
static void skip_draw(const char *why, int line) {
    stat_skipped++;
    skip_note(line);
    fc_skip_why = why;
    redline(why, "exec.m:%d", line);
}
#define SKIP_DRAW(why) skip_draw("draw skipped: " why, __LINE__)

// A draw whose program / pipeline is still building is skipped - unless its target is not redrawn every frame (a LUT
// made once at level load: nvn/vulkan/exec.c has the story): then it waits.
static bool rt_every_frame(NvnTexture *t, uint64_t now) {
    TexBackend *b = t ? (TexBackend *)t->backend : NULL;
    if (!b) return false;
    return b->rt_last + 1 == now || (b->rt_last == now && b->rt_prev + 1 == now);
}
static void rt_mark_drawn(NvnTexture *t, uint64_t now) {
    TexBackend *b = t ? (TexBackend *)t->backend : NULL;
    if (!b || b->rt_last == now) return;
    b->rt_prev = b->rt_last;
    b->rt_last = now;
}
static bool await_built(_Atomic int *state) {
    while (atomic_load(state) == 0) SDL_Delay(1);
    return atomic_load(state) == 1;
}
static bool await_build(_Atomic int *state) {
    if (atomic_load(state) == 0) stat_waited++;
    return await_built(state);
}

// ================================================================== submissions
// A submission = an optional upload command buffer + the main one, committed in that order; its number is signalled
// by the main one's completion.
static id<MTLCommandBuffer> cur_cb, cur_up;
static uint64_t submit_seq;            // last committed
static _Atomic uint64_t completed_seq;
static pthread_mutex_t seq_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t done_cond = PTHREAD_COND_INITIALIZER;
static id<MTLRenderCommandEncoder> renc;
static id<MTLComputeCommandEncoder> cenc;
static id<MTLBlitCommandEncoder> benc;
static void ss_forget(void);
static void end_pass(void);
static void pass_why(const char *why);  // (what ends the open pass, for NX_PASSDUMP)

uint64_t mtl_completed_seq(void) { return atomic_load(&completed_seq); }
uint64_t mtl_pending_seq(void) { return submit_seq + 1; }

id<MTLCommandBuffer> mtl_cmd(void) {
    if (!cur_cb) {
        static int why = -1;  // NX_GPU_ERRORS=1: a failed submission names its faulty encoders
        if (why < 0) why = getenv("NX_GPU_ERRORS") != NULL;
        MTLCommandBufferDescriptor *d = [[MTLCommandBufferDescriptor alloc] init];
        d.retainedReferences = NO;
        if (why) d.errorOptions = MTLCommandBufferErrorOptionEncoderExecutionStatus;
        cur_cb = [[g_mtl.queue commandBufferWithDescriptor:d] retain];
        [d release];
    }
    return cur_cb;
}
id<MTLCommandBuffer> mtl_upload_cmd(void) {
    if (!cur_up) cur_up = [[g_mtl.queue commandBufferWithUnretainedReferences] retain];
    return cur_up;
}

static void gather_flush(void);
static void end_encoders(void) {  // (the gathered small passes go on)
    end_pass();
    if (cenc) { [cenc endEncoding]; [cenc release]; cenc = nil; }
    if (benc) { [benc endEncoding]; [benc release]; benc = nil; }
}
void mtl_end_encoders(void) {
    end_encoders();
    gather_flush();
}

id<MTLBlitCommandEncoder> mtl_blit(void) {
    if (benc) return benc;
    pass_why("blit");
    mtl_end_encoders();
    benc = [[mtl_cmd() blitCommandEncoder] retain];
    return benc;
}
static id<MTLComputeCommandEncoder> compute_enc(void) {
    if (cenc) return cenc;
    pass_why("compute");
    mtl_end_encoders();
    cenc = [[mtl_cmd() computeCommandEncoder] retain];
    return cenc;
}

// GPU busy time (the union of the command buffers' GPU intervals: they complete in order on the one queue)
static _Atomic uint64_t stat_gpu_ns;
static double gpu_last_end;
static void gpu_note(id<MTLCommandBuffer> b) {
    double s = b.GPUStartTime, e = b.GPUEndTime;
    if (s < gpu_last_end) s = gpu_last_end;
    if (e > s) atomic_fetch_add(&stat_gpu_ns, (uint64_t)((e - s) * 1e9));
    if (e > gpu_last_end) gpu_last_end = e;
}
uint64_t mtl_stat_tex_bytes;  // (textures.m: CPU texture contents uploaded)

// Guest memory the pending submission's GPU work writes (no-copy buffers: copies into buffers, shader stores): reported
// to the page write tracking (os_wtrack_touch) when encoded and again when done, so CPU-side copies made of it in
// between (texture uploads) are looked at again.
typedef struct { uint64_t addr, size; } GpuWrite;
static GpuWrite *gpu_writes;
static int ngpu_writes, cap_gpu_writes;
// (the same until its submission is done: what is read of it before then is read on the GPU's timeline, not copied)
static struct { uint64_t lo, hi, seq; } *gw_live;
static int ngw_live, cap_gw_live;
static uint64_t gw_lo = UINT64_MAX, gw_hi;  // (what they span: most reads are outside)
static bool gpu_writing(uint64_t addr, uint64_t size) {
    if (addr >= gw_hi || addr + size <= gw_lo) return false;
    for (int i = ngw_live - 1; i >= 0; i--) if (gw_live[i].lo < addr + size && addr < gw_live[i].hi) return true;
    return false;
}
static void gpu_wrote(uint64_t addr, uint64_t size) {
    if (!addr || !size) return;
    for (int i = ngpu_writes - 1; i >= 0 && i >= ngpu_writes - 4; i--)
        if (gpu_writes[i].addr == addr && gpu_writes[i].size == size) return;
    os_wtrack_touch(addr, size);
    if (ngpu_writes == cap_gpu_writes) {
        cap_gpu_writes = cap_gpu_writes ? cap_gpu_writes * 2 : 64;
        gpu_writes = realloc(gpu_writes, cap_gpu_writes * sizeof *gpu_writes);
    }
    gpu_writes[ngpu_writes++] = (GpuWrite){addr, size};
    if (ngw_live == cap_gw_live) gw_live = realloc(gw_live, (cap_gw_live = cap_gw_live ? cap_gw_live * 2 : 64) * sizeof *gw_live);
    gw_live[ngw_live].lo = addr;
    gw_live[ngw_live].hi = addr + size;
    gw_live[ngw_live++].seq = submit_seq + 1;
    gw_lo = MIN(gw_lo, addr);
    gw_hi = MAX(gw_hi, addr + size);
}

static void submit_with(id<CAMetalDrawable> d) {
    pass_why("submit");
    mtl_end_encoders();
    if (!cur_cb && !cur_up && !d) return;
    id<MTLCommandBuffer> cb = mtl_cmd();
    if (d) [cb presentDrawable:d];
    uint64_t seq = submit_seq + 1;
    GpuWrite *gw = gpu_writes;
    int ngw = ngpu_writes;
    gpu_writes = NULL;
    ngpu_writes = cap_gpu_writes = 0;
    int live = 0;
    for (int i = 0; i < ngw_live; i++) if (gw_live[i].seq > atomic_load(&completed_seq)) gw_live[live++] = gw_live[i];
    ngw_live = live;
    gw_lo = UINT64_MAX;
    gw_hi = 0;
    for (int i = 0; i < live; i++) { gw_lo = MIN(gw_lo, gw_live[i].lo); gw_hi = MAX(gw_hi, gw_live[i].hi); }
    [cb addCompletedHandler:^(id<MTLCommandBuffer> b) {
        for (int i = 0; i < ngw; i++) os_wtrack_touch(gw[i].addr, gw[i].size);
        free(gw);
        if (b.status == MTLCommandBufferStatusError) {
            static int n;
            if (n++ < 10) LOG("[mtl] submission %llu failed: %s\n", (unsigned long long)seq, [[b.error localizedDescription] UTF8String]);
            for (id<MTLCommandBufferEncoderInfo> i in b.error.userInfo[MTLCommandBufferEncoderInfoErrorKey])
                if (i.errorState == MTLCommandEncoderErrorStateFaulted) LOG("[mtl]   faulty: %s\n", [i.label UTF8String]);
        }
        pthread_mutex_lock(&seq_lock);
        gpu_note(b);
        if (atomic_load(&completed_seq) < seq) atomic_store(&completed_seq, seq);
        pthread_cond_broadcast(&done_cond);
        pthread_mutex_unlock(&seq_lock);
    }];
    if (cur_up) {
        [cur_up addCompletedHandler:^(id<MTLCommandBuffer> b) { pthread_mutex_lock(&seq_lock); gpu_note(b); pthread_mutex_unlock(&seq_lock); }];
        [cur_up commit];
        [cur_up release];
        cur_up = nil;
    }
    [cb commit];
    [cb release];
    cur_cb = nil;
    pthread_mutex_lock(&seq_lock);
    submit_seq = seq;
    pthread_mutex_unlock(&seq_lock);
    stat_flushes++;
    mtl_collect_dead();
}
void mtl_submit(void) { submit_with(nil); }
void mtl_frame_present(id<CAMetalDrawable> d) { submit_with(d); }
void renderer_submit(void) { mtl_submit(); }
void renderer_events_poll(void) {}  // (events are written at translation here: CMD_SIGNAL_EVENT)
bool renderer_events_unsubmitted(void) { return false; }

void mtl_wait_seq(uint64_t seq) {
    if (!seq || atomic_load(&completed_seq) >= seq) return;
    uint64_t t0 = SDL_GetTicksNS();
    pthread_mutex_lock(&seq_lock);
    while (atomic_load(&completed_seq) < seq) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec += 10;
        if (pthread_cond_timedwait(&done_cond, &seq_lock, &ts)) {
            LOG("[mtl] GPU did not finish submission %llu within 10 s\n", (unsigned long long)seq);
            break;
        }
    }
    pthread_mutex_unlock(&seq_lock);
    stat_wait_ns += SDL_GetTicksNS() - t0;
}

void renderer_flush(void) {
    mtl_submit();
    mtl_wait_seq(submit_seq);
}
void renderer_sync(void) { mtl_wait_seq(submit_seq); }
uint64_t renderer_fence_seq(void) {
    pthread_mutex_lock(&seq_lock);
    uint64_t q = submit_seq + (cur_cb || cur_up ? 1 : 0);
    pthread_mutex_unlock(&seq_lock);
    return q;
}
bool renderer_wait_submitted(uint64_t seq, uint64_t timeout_ns) {  // (as the Vulkan backend's)
    uint64_t end = SDL_GetTicksNS() + timeout_ns;
    while (__atomic_load_n(&submit_seq, __ATOMIC_ACQUIRE) < seq) {
        if (SDL_GetTicksNS() >= end) return false;
        SDL_DelayPrecise(100000);
    }
    return true;
}
void renderer_wait_seq(uint64_t seq) {
    if (!seq) return;
    mtl_wait_seq(seq > submit_seq ? submit_seq : seq);  // (not submitted yet - another thread's: what is submitted)
}

// ---- frame pacing and the game's GPU timing counters (nvn/vulkan/exec.c has the story): the counters get the host
// clock, and while frames don't fit 60 a frame's pair reports at least PACE_SLOW_NS - the game takes its 30 fps mode
#define PACE_SLOW_NS 20000000ull
extern __thread uint64_t g_blocked_ns;
static bool pace_slow;
static uint64_t ns_to_gpu_ticks(uint64_t ns) { return (uint64_t)((unsigned __int128)ns * 384 / 625); }
void mtl_pace_frame(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("NX_PACE"); on = !e || atoi(e) != 0; }
    static uint64_t last, last_wait;
    static uint8_t over[60];
    static int idx, nover, calm;
    static double avg;
    uint64_t now = plat_now_ns(), w = g_blocked_ns;
    uint64_t p = now - last, wt = w - last_wait;
    bool first = !last;
    last = now, last_wait = w;
    if (first || p > 100000000ull) return;
    double busy = (p > wt ? p - wt : 0) / 1e6;
    avg = avg ? avg + (busy - avg) * 0.05 : busy;
    int o = busy > 16.2;
    nover += o - over[idx];
    over[idx] = (uint8_t)o;
    idx = (idx + 1) % 60;
    if (!on) return;
    if (!pace_slow && nover >= 12) {
        pace_slow = true, calm = 0;
        LOG("[pace] frames don't fit 60 fps (%d of the last 60 over 16.2 ms busy): the game's 30 fps mode\n", nover);
    } else if (pace_slow) {
        calm = avg < 13.0 && nover <= 2 ? calm + 1 : 0;
        if (calm >= 120) {
            pace_slow = false, nover = 0;
            memset(over, 0, sizeof over);
            LOG("[pace] 2 s with headroom: back to the game's own choice\n");
        }
    }
}
static uint64_t pace_end_counter(const uint64_t *start_entry, const uint64_t *entry, uint64_t value) {
    if (!pace_slow || !start_entry || (const uint8_t *)entry - (const uint8_t *)start_entry != 16) return value;
    uint64_t min = start_entry[1] + ns_to_gpu_ticks(PACE_SLOW_NS);
    return value < min ? min : value;
}

// ================================================================== transient memory
// 64 MB shared chunks; a chunk is reused once every submission that allocated from it has completed. Each chunk keeps
// 64 KB spare at its end: the translated shaders declare every constant buffer at 64 KB and may read past a short
// binding (inside the chunk, never past it).
#define CHUNK_SIZE (64ull << 20)
#define CHUNK_SPARE (64ull << 10)
typedef struct { id<MTLBuffer> buf; uint8_t *ptr; uint64_t size, used, seq; } Chunk;
static Chunk *chunks;
static int nchunks, active = -1;

MtlSpan mtl_transient(uint64_t size, uint64_t align) {
    if (align < 16) align = 16;
    uint64_t pending = mtl_pending_seq();
    if (active >= 0) {
        Chunk *c = &chunks[active];
        uint64_t off = (c->used + align - 1) & ~(align - 1);
        if (off + size + CHUNK_SPARE <= c->size) {
            c->used = off + size;
            c->seq = pending;
            stat_upload_bytes += size;
            return (MtlSpan){c->buf, off, c->ptr + off};
        }
    }
    uint64_t done = mtl_completed_seq();
    int pick = -1;
    for (int i = 0; i < nchunks; i++)
        if (i != active && chunks[i].seq <= done && chunks[i].size >= size + CHUNK_SPARE) { pick = i; break; }
    if (pick < 0) {
        chunks = realloc(chunks, (nchunks + 1) * sizeof *chunks);
        Chunk *c = &chunks[nchunks];
        memset(c, 0, sizeof *c);
        c->size = size + CHUNK_SPARE > CHUNK_SIZE ? size + CHUNK_SPARE : CHUNK_SIZE;
        c->buf = [g_mtl.dev newBufferWithLength:c->size options:MTLResourceStorageModeShared | MTLResourceCPUCacheModeWriteCombined];
        c->ptr = c->buf.contents;
        pick = nchunks++;
    }
    active = pick;
    chunks[pick].used = size;
    chunks[pick].seq = pending;
    stat_upload_bytes += size;
    return (MtlSpan){chunks[pick].buf, 0, chunks[pick].ptr};
}
MtlSpan mtl_transient_copy(const void *data, uint64_t size, uint64_t align) {
    MtlSpan s = mtl_transient(size ? size : 16, align);
    if (size) memcpy(s.ptr, data, size);
    return s;
}

// Guest memory copied once per submission: draws binding the same range share the copy until an inline uniform
// update of this submission writes into it (gcopy_written: the updates done so far, in order).
#define GCOPY_TAB 4096
static struct { uint64_t addr, size, seq; uint32_t nupd; MtlSpan span; } gcopy[GCOPY_TAB];
static struct { uint64_t lo, hi; } *gcopy_upd;
static uint32_t gcopy_nupd, gcopy_cap, gcopy_seq;
static void guest_copy_written(uint64_t addr, uint64_t size) {
    if (gcopy_seq != (uint32_t)mtl_pending_seq()) { gcopy_seq = (uint32_t)mtl_pending_seq(); gcopy_nupd = 0; }
    if (gcopy_nupd == gcopy_cap) {
        gcopy_cap = gcopy_cap ? gcopy_cap * 2 : 256;
        gcopy_upd = realloc(gcopy_upd, gcopy_cap * sizeof *gcopy_upd);
    }
    gcopy_upd[gcopy_nupd].lo = addr;
    gcopy_upd[gcopy_nupd++].hi = addr + size;
}
static MtlSpan guest_copy(uint64_t addr, uint64_t size) {
    uint64_t seq = mtl_pending_seq(), h = (addr * 0x9E3779B97F4A7C15ull) ^ (size * 0xC2B2AE3D27D4EB4Full);
    uint32_t slot = (uint32_t)(h ^ (h >> 32)) & (GCOPY_TAB - 1);
    uint32_t nupd = gcopy_seq == (uint32_t)seq ? gcopy_nupd : 0;
    if (gcopy[slot].seq == seq && gcopy[slot].addr == addr && gcopy[slot].size == size) {
        bool stale = false;
        for (uint32_t i = gcopy[slot].nupd; i < nupd && !stale; i++) stale = gcopy_upd[i].lo < addr + size && addr < gcopy_upd[i].hi;
        if (!stale) { gcopy[slot].nupd = nupd; return gcopy[slot].span; }
    }
    if (g_fc_on | g_fc_replay) fc_mem(addr, size);
    MtlSpan s = mtl_transient_copy((const void *)GP(addr), size, 256);
    gcopy[slot].addr = addr; gcopy[slot].size = size; gcopy[slot].seq = seq; gcopy[slot].nupd = nupd; gcopy[slot].span = s;
    return s;
}
// Guest memory the GPU reads (vertices, indices, storage, copy sources). In place; but with early fences
// (nvn_early_fences) the game goes on, and writes its buffers again, before the GPU has read them: a copy then, except of
// what the GPU itself is writing and of pages not written for STILL frames (meshes; the pages are write-protected to know).
#define STILL 4
static bool guest_still(uint64_t addr, uint64_t size) {
    static struct { uint64_t addr, size, stamp, frame; uint32_t wait; } tab[16384];  // (frame: protected at / tried again at)
    __typeof__(tab[0]) *e = &tab[((addr ^ size << 20) * 0x9E3779B97F4A7C15ull) >> 50];
    uint64_t now = mtl_frame_counter();
    if (e->addr != addr || e->size != size) { memset(e, 0, sizeof *e); e->addr = addr; e->size = size; }
    if (e->stamp && os_wtrack_since(addr, size, e->stamp)) {
        e->wait = e->wait ? MIN(e->wait * 2, 1024) : 8;
        e->stamp = 0;
        e->frame = now + e->wait;
    }
    if (e->stamp) return now >= e->frame + STILL;
    if (now >= e->frame) { os_wtrack_protect(addr, size); e->stamp = os_wtrack_now(); e->frame = now; }
    return false;
}
id<MTLBuffer> mtl_guest_read(uint64_t addr, uint64_t size, uint64_t *off) {
    if (nvn_early_fences() && addr >= GUEST_LO && addr + size <= GUEST_HI && size <= 4 << 20 && !gpu_writing(addr, size) && !guest_still(addr, size)) {
        MtlSpan s = guest_copy(addr, size);
        *off = s.off;
        return s.buf;
    }
    return mtl_guest_buffer(addr, size, off);
}

// ================================================================== guest memory as GPU buffers
// The guest window in 4 MB pieces, each wrapped (no copy: the GPU reads and writes guest memory) when first needed and
// committed; a range crossing a piece's end gets a wrap of its own (whole host pages). Kept until a reboot.
#define GCH_SHIFT 22
#define GCH (1ull << GCH_SHIFT)
#define NGCH ((GUEST_HI - GUEST_LO) >> GCH_SHIFT)
static id<MTLBuffer> gch[NGCH];
static uint64_t gch_tried[NGCH];  // (frame + 1 of the last failed attempt: retried once a frame)
#define SPANS 256
static struct { uint64_t lo, hi; id<MTLBuffer> buf; } spans[SPANS];
static int nspans, span_rr;

static id<MTLBuffer> wrap(uint64_t lo, uint64_t len) {
    if (!os_readable(lo, len)) return nil;
    return [g_mtl.dev newBufferWithBytesNoCopy:(void *)GP(lo) length:len options:MTLResourceStorageModeShared deallocator:nil];
}

id<MTLBuffer> mtl_guest_buffer(uint64_t addr, uint64_t size, uint64_t *off) {
    if (!size) size = 1;
    if (addr < GUEST_LO || addr + size > GUEST_HI || addr + size < addr) return nil;
    uint64_t c = (addr - GUEST_LO) >> GCH_SHIFT, ce = (addr + size - 1 - GUEST_LO) >> GCH_SHIFT;
    if (c == ce) {
        if (!gch[c]) {
            uint64_t f = mtl_frame_counter() + 1;
            if (gch_tried[c] == f) return nil;
            gch[c] = wrap(GUEST_LO + (c << GCH_SHIFT), GCH);
            if (!gch[c]) { gch_tried[c] = f; return nil; }
        }
        *off = addr - GUEST_LO - (c << GCH_SHIFT);
        if (g_fc_on | g_fc_replay) fc_mem(addr, size);
        return gch[c];
    }
    for (int i = 0; i < nspans; i++)
        if (spans[i].lo <= addr && addr + size <= spans[i].hi) {
            *off = addr - spans[i].lo;
            if (g_fc_on | g_fc_replay) fc_mem(addr, size);
            return spans[i].buf;
        }
    uint64_t pg = 0x4000, lo = addr & ~(pg - 1), hi = (addr + size + pg - 1) & ~(pg - 1);
    id<MTLBuffer> b = wrap(lo, hi - lo);
    if (!b) return nil;
    int k = nspans < SPANS ? nspans++ : span_rr++ % SPANS;
    if (spans[k].buf) {  // (replaced: released once the submissions using it are done)
        id<MTLBuffer> old = spans[k].buf;
        uint64_t seq = mtl_pending_seq();
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
            mtl_wait_seq(seq);
            [old release];
        });
    }
    spans[k].lo = lo; spans[k].hi = hi; spans[k].buf = b;
    *off = addr - lo;
    if (g_fc_on | g_fc_replay) fc_mem(addr, size);
    return b;
}

// ================================================================== worker threads (program / pipeline builds)
// First-use builds run off the render thread; draws needing them are skipped until ready. NX_SYNC_SHADERS=1: built
// on first use, blocking (deterministic tests).
typedef struct Job { void (*fn)(void *); void *arg; struct Job *next; } Job;
static Job *jobs_head, *jobs_tail;
static Job *idle_head, *idle_tail;  // (made ahead: only when the game asks for nothing)
static int idle_running;
static int idle_max = 4;  // (threads making ahead at once: the game is loading meanwhile)
static pthread_mutex_t jobs_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t jobs_cond = PTHREAD_COND_INITIALIZER;
static void *worker(void *a) {
    (void)a;
    for (;;) {
        pthread_mutex_lock(&jobs_lock);
        while (!jobs_head && !(idle_head && idle_running < idle_max)) pthread_cond_wait(&jobs_cond, &jobs_lock);
        bool idle = !jobs_head;
        Job **head = idle ? &idle_head : &jobs_head, *j = *head;
        *head = j->next;
        if (!*head) *(idle ? &idle_tail : &jobs_tail) = NULL;
        idle_running += idle;
        pthread_mutex_unlock(&jobs_lock);
        @autoreleasepool { j->fn(j->arg); }
        free(j);
        if (idle) {
            pthread_mutex_lock(&jobs_lock);
            idle_running--;
            pthread_cond_signal(&jobs_cond);
            pthread_mutex_unlock(&jobs_lock);
        }
    }
    return NULL;
}
static void queue_job(void (*fn)(void *), void *arg, bool idle) {
    static int sync = -1;
    if (sync < 0) sync = getenv("NX_SYNC_SHADERS") != NULL;
    if (sync) { fn(arg); return; }
    static bool started;
    if (!started) {
        started = true;
        int n = SDL_GetNumLogicalCPUCores() - 2;
        if (n < 2) n = 2;
        if (n > 8) n = 8;
        for (int i = 0; i < n; i++) { pthread_t t; pthread_create(&t, NULL, worker, NULL); }
    }
    Job *j = malloc(sizeof *j);
    j->fn = fn; j->arg = arg; j->next = NULL;
    pthread_mutex_lock(&jobs_lock);
    Job **head = idle ? &idle_head : &jobs_head, **tail = idle ? &idle_tail : &jobs_tail;
    if (*tail) (*tail)->next = j; else *head = j;
    *tail = j;
    pthread_cond_signal(&jobs_cond);
    pthread_mutex_unlock(&jobs_lock);
}
static void run_job(void (*fn)(void *), void *arg) { queue_job(fn, arg, false); }

// ================================================================== state (as nvn/vulkan/exec.c)
typedef struct {
    NvnTexture *color[8];
    NvnTextureView cview[8];
    uint8_t has_cview[8];
    int ncolor;
    NvnTexture *depth;
    NvnTextureView dview;
    uint8_t has_dview;
} RtState;

typedef struct { uint64_t addr, size; } Range;

static struct {
    RtState rt;
    bool rt_dirty;
    NvnProgram *program;
    NvnProgram bound;
    uint8_t blend[8][8];
    uint32_t channel_mask;
    uint8_t color_state[4], ds[8], ms[0x18], poly[4];
    float poly_offset[3];
    bool depth_clamp;  // (SetDepthClamp: depth outside the range is clamped, not clipped - shadow maps)
    uint32_t attrib[16];
    int nattrib;
    uint32_t stream[16][2];
    int nstream;
    Range vbuf[16], ubuf[6][18], sbuf[6][16];
    uint64_t tex[6][32], img[6][8], septex[6][128], sepsmp[6][32];
    NvnDescPool *tpool, *spool;
    float viewport[16][4];
    int32_t scissor[16][4];
    float depth_range[16][2];
    float blend_color[4];
    uint32_t stencil_ref[2], stencil_mask[2], stencil_vmask[2];
    bool prim_restart;
    uint32_t restart_index;
    uint64_t copy_row_stride, copy_image_stride;
    float alpha_ref, point_size;
} st;

static void st_defaults(void) {
    memset(&st, 0, sizeof st);
    for (int i = 0; i < 16; i++) {
        st.viewport[i][2] = 1280; st.viewport[i][3] = 720;
        st.scissor[i][2] = 16384; st.scissor[i][3] = 16384;
        st.depth_range[i][1] = 1.0f;
    }
    st.channel_mask = 0xFFFFFFFF;
    st.stencil_mask[0] = st.stencil_mask[1] = 0xFF;
    st.stencil_vmask[0] = st.stencil_vmask[1] = 0xFF;
    st.ds[1] = 1; st.ds[2] = 2;
    st.poly[1] = 1; st.poly[2] = 2;
    st.point_size = 1;
    for (int i = 0; i < 8; i++) { st.blend[i][1] = 2; st.blend[i][2] = 1; st.blend[i][3] = 2; st.blend[i][4] = 1; st.blend[i][5] = 1; st.blend[i][6] = 1; }
}

static char stats_text[1024];
static void ahead_save(void);
static uint64_t stat_scanned;
const char *renderer_stats(void) {
    static uint64_t wt_f0;
    uint64_t wt_f, wt_p;
    os_wtrack_stats(&wt_f, &wt_p);
    static int dumps;
    if (dumps++ < 3) {
        LOG("[mtl] command counts:");
        for (int i = 0; i < CMD_COUNT; i++) if (op_counts[i]) LOG(" %d:%llu", i, (unsigned long long)op_counts[i]);
        LOG("\n");
    }
    snprintf(stats_text, sizeof stats_text,
             "%llu draws, %llu skipped (%llu waited), %llu passes (%llu clears as loads, %llu deferred, %llu run alone, %llu kept on "
             "fewer targets, %llu stores skipped), %llu dispatches, %llu submits, wait %.0fms, compile %d, feedback %llu (%llu reused, "
             "%llu other level), upload %.1fMB (textures %.1fMB, constants %.1fMB; %llu constant buffers in place, %llu copied, "
             "%llu updates, %llu waits), looked ahead %llu, write faults %llu, encode %.0fms, gpu %.0fms",
             (unsigned long long)stat_draws, (unsigned long long)stat_skipped, (unsigned long long)stat_waited,
             (unsigned long long)stat_passes, (unsigned long long)stat_load_clears, (unsigned long long)stat_clears_deferred,
             (unsigned long long)stat_clears_flushed, (unsigned long long)stat_pass_kept, (unsigned long long)stat_stores_skipped,
             (unsigned long long)stat_dispatches, (unsigned long long)stat_flushes, stat_wait_ns / 1e6, atomic_exchange(&stat_compiles, 0),
             (unsigned long long)stat_feedback, (unsigned long long)stat_feedback_reused, (unsigned long long)stat_feedback_mips,
             stat_upload_bytes / 1048576.0, mtl_stat_tex_bytes / 1048576.0, stat_ub_copied_bytes / 1048576.0,
             (unsigned long long)stat_ub_inplace, (unsigned long long)stat_ub_copied, (unsigned long long)stat_ub_updates,
             (unsigned long long)stat_ub_waits, (unsigned long long)stat_scanned, (unsigned long long)(wt_f - wt_f0), stat_exec_ns / 1e6,
             atomic_exchange(&stat_gpu_ns, 0) / 1e6);
    wt_f0 = wt_f;
    redline_save();  // (every 2 s: a run killed at its time limit keeps it)
    ahead_save();
    stat_draws = stat_skipped = stat_waited = stat_passes = stat_dispatches = stat_flushes = stat_wait_ns = stat_scanned = 0;
    stat_feedback = stat_upload_bytes = stat_load_clears = mtl_stat_tex_bytes = stat_feedback_reused = stat_feedback_mips = 0;
    stat_clears_deferred = stat_clears_flushed = stat_pass_kept = stat_stores_skipped = 0;
    stat_ub_copied_bytes = stat_ub_updates = stat_exec_ns = stat_ub_inplace = stat_ub_copied = stat_ub_waits = 0;
    return stats_text;
}

// ================================================================== render passes
// A pass is set up (descriptor, attachment formats) when its targets are; its encoder is made at the first draw or
// clear that needs one, so clears that come first become load actions.
static MTLRenderPassDescriptor *pass_rp;
static RtState pass_rt;  // (the targets the open pass was begun with)
static bool pass_open;
static MTLPixelFormat pass_color[8], pass_depth, pass_stencil;
static uint32_t pass_ncolor, pass_samples = 1, pass_w, pass_h;
static float pass_sx = 1, pass_sy = 1;
static int debug_pass_no;

// Redundant-state filter of the current render encoder (forgotten with it)
static struct {
    id pipe, dss;
    int cull, wind, fill;
    float db[3], bc[4];
    MTLViewport vp;
    MTLScissorRect sc;
    uint32_t sref[2];
    id vb[31];
    uint64_t vo[31];
    bool known_db, known_bc, known_vp, known_sc, known_sref;
    int clamp;  // (-1: not set on this encoder)
    id buf[2][31], tex[2][64], smp[2][16];  // (by stage: vertex, fragment; vb[] above is the vertex stage's too)
    uint64_t bo[2][31];
} ss;
static void ss_forget(void) { memset(&ss, 0, sizeof ss); ss.cull = ss.wind = ss.fill = ss.clamp = -1; }

// The frame's tables (F10's capture, nx.py frame: further down, before draw())
static bool renc_ran;                    // (the open pass has had an encoder: it ran)
static FILE *fc_draws, *fc_passes;       // draws.tsv, passes.tsv (NULL: not capturing / replaying)
static uint32_t fc_pass_no, fc_draw_no;  // the frame's passes / draws so far
static void pass_row(bool ran, MTLStoreAction sa[9]);
static void pass_images(void);

// ---- store actions (tile memory -> the texture), decided when the pass ends: an attachment the pass did not write
// (no draw writing it, no clear) is not stored - its memory still holds what was loaded (d2r-mobile's
// DM_NVN_UNWRITTEN_DC, dm/gfx/nvn/nvn_mtl.m, MIT). NX_TBDR=0: everything stored.
static NvnTexture *pass_tex[9];  // the colour attachments, then depth / stencil
static uint64_t pass_wgen0[9];
static uint32_t pass_draws;
static const char *pass_end_why = "?";
static int tbdr_on(void) {
    static int on = -1;
    if (on < 0) on = !getenv("NX_TBDR") || atoi(getenv("NX_TBDR")) != 0;
    return on;
}
static uint64_t pass_dump_lo, pass_dump_hi;  // NX_PASSDUMP=<frame>[-<frame>]: one line per pass of those frames
static bool pass_dumping(void) {
    static int init;
    if (!init) {
        init = 1;
        const char *e = getenv("NX_PASSDUMP");
        if (e) { pass_dump_lo = strtoull(e, (char **)&e, 10); pass_dump_hi = *e == '-' ? strtoull(e + 1, NULL, 10) : pass_dump_lo; }
    }
    uint64_t f = mtl_frame_counter();
    return pass_dump_lo && f >= pass_dump_lo && f <= pass_dump_hi;
}
// A block-compressed render target (Mario Kart 8 Deluxe encodes its reflection probes to BC3 with a draw through an
// uncompressed view): Metal has no such view, so the pass draws one texel a block here, copied into the blocks after it.
MTLPixelFormat mtl_pixel_format(uint32_t f);
static struct { id<MTLTexture> from, to; uint32_t lv, slice, w, h, bpb; } block_rt[8];
static MTLPixelFormat block_format(const NvnTexture *t, const NvnTextureView *v, bool has_view) {
    const FormatInfo *fi = t->layout.fmt, *vi = has_view && (v->setmask & 4) ? nvn_format_info(v->format) : NULL;
    return vi && vi->bw == 1 && vi->bpb == fi->bpb ? mtl_pixel_format(v->format) :
           fi->bpb == 16 ? MTLPixelFormatRGBA32Uint : MTLPixelFormatRG32Uint;
}
static id<MTLTexture> block_target(int i, TexBackend *b, const NvnTexture *t, const NvnTextureView *v, bool has_view, uint32_t lv,
                                   uint32_t slice, uint32_t *ew, uint32_t *eh) {
    const FormatInfo *fi = t->layout.fmt, *vi = has_view && (v->setmask & 4) ? nvn_format_info(v->format) : NULL;
    MTLPixelFormat f = block_format(t, v, has_view);
    static struct { id<MTLTexture> t; } cache[64];
    block_rt[i].lv = lv; block_rt[i].slice = slice; block_rt[i].bpb = fi->bpb;
    block_rt[i].w = *ew; block_rt[i].h = *eh;
    *ew = (*ew + fi->bw - 1) / fi->bw; *eh = (*eh + fi->bh - 1) / fi->bh;
    static int next;
    id<MTLTexture> s = nil;
    for (int k = 0; k < 64 && !s; k++) {
        id<MTLTexture> c = cache[k].t;
        bool used = false;
        for (int j = 0; j < 8; j++) used |= j != i && block_rt[j].from == c;
        if (c && !used && c.width == *ew && c.height == *eh && c.pixelFormat == f) s = c;
    }
    if (!s) {
        MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:f width:*ew height:*eh mipmapped:NO];
        d.usage = MTLTextureUsageRenderTarget;
        d.storageMode = MTLStorageModePrivate;
        s = [g_mtl.dev newTextureWithDescriptor:d];
        cache[next++ % 64].t = s;  // (kept: a command buffer may still use the one it replaces)
        LOG("[mtl] block target %ux%u of %ux%u fmt %#x (view %#x) level %u slice %u\n", *ew, *eh, t->width, t->height, t->format,
            vi ? v->format : 0, lv, slice);
    }
    block_rt[i].from = s; block_rt[i].to = b->tex;
    return s;
}
static void block_targets_copy(void) {
    for (int i = 0; i < 8; i++) {
        if (!block_rt[i].from) continue;
        id<MTLTexture> s = block_rt[i].from;
        uint64_t row = s.width * block_rt[i].bpb, img = row * s.height;
        MtlSpan m = mtl_transient(img, 16);
        id<MTLBlitCommandEncoder> e = [mtl_cmd() blitCommandEncoder];
        [e copyFromTexture:s sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(s.width, s.height, 1)
                  toBuffer:m.buf destinationOffset:m.off destinationBytesPerRow:row destinationBytesPerImage:img];
        [e copyFromBuffer:m.buf sourceOffset:m.off sourceBytesPerRow:row sourceBytesPerImage:img
               sourceSize:MTLSizeMake(block_rt[i].w, block_rt[i].h, 1) toTexture:block_rt[i].to
         destinationSlice:block_rt[i].slice destinationLevel:block_rt[i].lv destinationOrigin:MTLOriginMake(0, 0, 0)];
        [e endEncoding];
        block_rt[i].from = nil;
    }
}

// ---- small passes gathered: a pass costs an Apple GPU some 40 us however small it is, and a racing game lights each kart
// with two passes of 32x32 and 16x16, the six faces of a cube at once: 66 of them took 2.5 ms a frame. Passes like
// these are drawn side by side in one, each starting from a copy of its target, and copied to their targets after it:
// before anything else is encoded, or one of them is read. NX_MTL_NO_GATHER=1: off (A/B).
#define GATHER_CELL 32
#define GATHER_W 1024
#define GATHER_H 128
#define GATHER_MAX (GATHER_W / GATHER_CELL * (GATHER_H / GATHER_CELL))
static id<MTLTexture> gather_tex;
static id<MTLRenderCommandEncoder> gather_enc;
static struct { id<MTLTexture> to; uint32_t lv, w, h, slice[6]; } gather[GATHER_MAX];
static int ngather;
static bool gather_ok, gathered;     // (the next draw may be; the open pass is)
static uint32_t gather_x, gather_y;  // where the open pass is drawn

static bool gather_has(id<MTLTexture> t) {
    for (int i = 0; i < ngather; i++) if (gather[i].to == t) return true;
    return false;
}
static void gather_flush(void) {
    if (!gather_enc) return;
    [gather_enc endEncoding];
    [gather_enc release];
    gather_enc = nil;
    id<MTLBlitCommandEncoder> e = [mtl_cmd() blitCommandEncoder];
    for (int i = 0; i < ngather; i++)
        for (int f = 0; f < 6; f++)
            [e copyFromTexture:gather_tex sourceSlice:f sourceLevel:0
                  sourceOrigin:MTLOriginMake(i % (GATHER_W / GATHER_CELL) * GATHER_CELL, i / (GATHER_W / GATHER_CELL) * GATHER_CELL, 0)
                    sourceSize:MTLSizeMake(gather[i].w, gather[i].h, 1) toTexture:gather[i].to destinationSlice:gather[i].slice[f]
              destinationLevel:gather[i].lv destinationOrigin:MTLOriginMake(0, 0, 0)];
    [e endEncoding];
    ngather = 0;
}
static bool gather_fits(void) {
    static int off = -1;
    if (off < 0) off = getenv("NX_MTL_NO_GATHER") != NULL;
    MTLRenderPassColorAttachmentDescriptor *a = pass_rp.colorAttachments[0];
    if (off || !gather_ok || pass_ncolor != 6 || pass_w > GATHER_CELL || pass_h > GATHER_CELL || pass_samples != 1 ||
        pass_rp.depthAttachment.texture || pass_rp.stencilAttachment.texture || a.texture.textureType != MTLTextureTypeCube ||
        (pass_color[0] != MTLPixelFormatRG11B10Float && pass_color[0] != MTLPixelFormatRGBA16Float)) return false;
    for (int i = 0; i < 6; i++) {
        MTLRenderPassColorAttachmentDescriptor *c = pass_rp.colorAttachments[i];
        if (c.texture != a.texture || c.level != a.level || c.loadAction != MTLLoadActionLoad || !pass_tex[i] || (pass_tex[i]->flags & 0x40)) return false;
    }
    return true;
}
static id<MTLRenderPipelineState> gather_pipeline(void) {  // (draws what the target holds)
    static id<MTLRenderPipelineState> p[2];
    int k = pass_color[0] == MTLPixelFormatRGBA16Float;
    if (p[k]) return p[k];
    MTLRenderPipelineDescriptor *d = [[MTLRenderPipelineDescriptor alloc] init];
    id<MTLFunction> vs = [mtl_builtin_library() newFunctionWithName:@"clear_vs"], fs = [mtl_builtin_library() newFunctionWithName:@"cube_load_fs"];
    d.vertexFunction = vs;
    d.fragmentFunction = fs;
    for (int i = 0; i < 6; i++) d.colorAttachments[i].pixelFormat = pass_color[0];
    NSError *err = nil;
    p[k] = [g_mtl.dev newRenderPipelineStateWithDescriptor:d error:&err];
    if (!p[k]) LOG("[mtl] gather pipeline failed: %s\n", [[err localizedDescription] UTF8String]);
    [vs release];
    [fs release];
    [d release];
    return p[k];
}
static void gather_begin(void) {
    id<MTLTexture> to = pass_rp.colorAttachments[0].texture;
    uint32_t lv = (uint32_t)pass_rp.colorAttachments[0].level;
    if (ngather == GATHER_MAX || (gather_enc && gather_tex.pixelFormat != pass_color[0])) gather_flush();
    for (int i = 0; i < ngather; i++) if (gather[i].to == to && gather[i].lv == lv) { gather_flush(); break; }
    if (!gather_enc) {
        if (gather_tex.pixelFormat != pass_color[0]) {
            id<MTLTexture> old = gather_tex;  // (a submission may still use it)
            if (old) [mtl_cmd() addCompletedHandler:^(id<MTLCommandBuffer> cb) { (void)cb; [old release]; }];
            MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:pass_color[0] width:GATHER_W height:GATHER_H mipmapped:NO];
            d.textureType = MTLTextureType2DArray;
            d.arrayLength = 6;
            d.storageMode = MTLStorageModePrivate;
            d.usage = MTLTextureUsageRenderTarget;
            gather_tex = [g_mtl.dev newTextureWithDescriptor:d];
        }
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        for (int i = 0; i < 6; i++) {
            rp.colorAttachments[i].texture = gather_tex;
            rp.colorAttachments[i].slice = i;
            rp.colorAttachments[i].loadAction = MTLLoadActionDontCare;
            rp.colorAttachments[i].storeAction = MTLStoreActionStore;
        }
        gather_enc = [[mtl_cmd() renderCommandEncoderWithDescriptor:rp] retain];
        stat_passes++;
    }
    gather_x = ngather % (GATHER_W / GATHER_CELL) * GATHER_CELL;
    gather_y = ngather / (GATHER_W / GATHER_CELL) * GATHER_CELL;
    uint32_t p[12] = {gather_x, gather_y, lv};
    gather[ngather].to = to;
    gather[ngather].lv = lv;
    gather[ngather].w = pass_w;
    gather[ngather].h = pass_h;
    for (int i = 0; i < 6; i++) gather[ngather].slice[i] = p[4 + i] = (uint32_t)pass_rp.colorAttachments[i].slice;
    ngather++;
    ss_forget();
    float zero[8] = {0};
    [gather_enc setRenderPipelineState:gather_pipeline()];
    [gather_enc setCullMode:MTLCullModeNone];
    [gather_enc setTriangleFillMode:MTLTriangleFillModeFill];
    [gather_enc setViewport:(MTLViewport){gather_x, gather_y, pass_w, pass_h, 0, 1}];
    [gather_enc setScissorRect:(MTLScissorRect){gather_x, gather_y, pass_w, pass_h}];
    [gather_enc setVertexBytes:zero length:sizeof zero atIndex:0];
    [gather_enc setFragmentBytes:p length:sizeof p atIndex:0];
    [gather_enc setFragmentTexture:to atIndex:0];
    [gather_enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
}

static MTLStoreAction pass_store(int i) {
    if (i < 8 && block_rt[i].from) return MTLStoreActionStore;
    NvnTexture *t = pass_tex[i];
    TexBackend *b = t ? t->backend : NULL;
    if (!tbdr_on() || !b || b->wgen != pass_wgen0[i]) return MTLStoreActionStore;
    stat_stores_skipped++;
    return MTLStoreActionDontCare;
}
static const char *act_name(int load, int a) {
    return load ? (a == MTLLoadActionLoad ? "L" : a == MTLLoadActionClear ? "C" : "-") : (a == MTLStoreActionStore ? "S" : "-");
}

static void pass_why(const char *why) { if (pass_open && !strcmp(pass_end_why, "?")) pass_end_why = why; }

// ---- deferred clears: a pass that only clears (nothing drawn: the game clears each target alone, then binds them all)
// is not run - each clear waits to become the load action of the next pass on that level / slice. Anything else
// that reads or writes the texture first runs it as a pass of its own (mtl_clear_flush). d2r-mobile does the same
// (dm/gfx/nvn/nvn_mtl.m: clears attached to the start of the next pass; MIT).
typedef struct {
    TexBackend *b;
    id<MTLTexture> view;
    uint32_t level, slice;
    bool plane, color, depth, stencil;
    MTLClearColor cc;
    double dval;
    uint32_t sval;
} PendClear;
#define NPEND 32
static PendClear pend[NPEND];
static int npend;

static void pend_drop(int i) {
    [pend[i].view release];
    pend[i] = pend[--npend];
}
static void pend_run(int i) {  // (encoders ended by the caller)
    gather_flush();
    PendClear *p = &pend[i];
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    if (p->color) {
        rp.colorAttachments[0].texture = p->view;
        rp.colorAttachments[0].level = p->level;
        if (p->plane) rp.colorAttachments[0].depthPlane = p->slice; else rp.colorAttachments[0].slice = p->slice;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = p->cc;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    }
    if (p->depth) {
        rp.depthAttachment.texture = p->view;
        rp.depthAttachment.level = p->level;
        rp.depthAttachment.slice = p->slice;
        rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.clearDepth = p->dval;
        rp.depthAttachment.storeAction = MTLStoreActionStore;
    }
    if (p->stencil) {
        rp.stencilAttachment.texture = p->view;
        rp.stencilAttachment.level = p->level;
        rp.stencilAttachment.slice = p->slice;
        rp.stencilAttachment.loadAction = MTLLoadActionClear;
        rp.stencilAttachment.clearStencil = p->sval;
        rp.stencilAttachment.storeAction = MTLStoreActionStore;
    }
    if (p->depth || p->stencil) {  // (the other plane of a packed depth / stencil texture: kept)
        MTLPixelFormat f = p->view.pixelFormat;
#if TARGET_OS_OSX
        bool both = f == MTLPixelFormatDepth32Float_Stencil8 || f == MTLPixelFormatDepth24Unorm_Stencil8;
#else  // (no D24S8 on iOS GPUs)
        bool both = f == MTLPixelFormatDepth32Float_Stencil8;
#endif
        if (both && !p->depth) { rp.depthAttachment.texture = p->view; rp.depthAttachment.level = p->level; rp.depthAttachment.slice = p->slice;
                                 rp.depthAttachment.loadAction = MTLLoadActionLoad; rp.depthAttachment.storeAction = MTLStoreActionStore; }
        if (both && !p->stencil) { rp.stencilAttachment.texture = p->view; rp.stencilAttachment.level = p->level; rp.stencilAttachment.slice = p->slice;
                                   rp.stencilAttachment.loadAction = MTLLoadActionLoad; rp.stencilAttachment.storeAction = MTLStoreActionStore; }
    }
    id<MTLRenderCommandEncoder> e = [mtl_cmd() renderCommandEncoderWithDescriptor:rp];
    [e endEncoding];
    stat_clears_flushed++;
    pend_drop(i);
}
// Run the pending clears of b (NULL: all) - before anything other than a pass reads or writes it
void mtl_clear_flush(TexBackend *b) {
    bool any = false;
    for (int i = 0; i < npend && !any; i++) any = !b || pend[i].b == b;
    if (!any) return;
    pass_why("clear flush");
    mtl_end_encoders();
    st.rt_dirty = true;
    for (int i = npend - 1; i >= 0; i--)
        if (!b || pend[i].b == b) pend_run(i);
}
void mtl_clear_forget(TexBackend *b) {  // (textures.m: its Metal texture is going)
    for (int i = npend - 1; i >= 0; i--) if (pend[i].b == b) pend_drop(i);
}
static int pend_find(TexBackend *b, uint32_t level, uint32_t slice) {
    for (int i = 0; i < npend; i++) if (pend[i].b == b && pend[i].level == level && pend[i].slice == slice) return i;
    return -1;
}
// A pass attachment loading b's level / slice: the pending clear becomes its load action
static bool pend_take(TexBackend *b, uint32_t level, uint32_t slice, PendClear *out) {
    int i = pend_find(b, level, slice);
    if (i < 0) return false;
    *out = pend[i];
    [out->view retain];
    pend_drop(i);
    [out->view autorelease];
    return true;
}
static void pend_add(TexBackend *b, id<MTLTexture> view, uint32_t level, uint32_t slice, bool plane, const PendClear *v) {
    int i = pend_find(b, level, slice);
    if (i < 0) {
        if (npend == NPEND) {  // (full: the oldest runs now - the open pass is over, nothing is encoded meanwhile)
            pend_run(0);
        }
        i = npend++;
        memset(&pend[i], 0, sizeof pend[i]);
        pend[i].b = b;
        pend[i].view = [view retain];
        pend[i].level = level;
        pend[i].slice = slice;
        pend[i].plane = plane;
    }
    PendClear *p = &pend[i];
    if (v->color) { p->color = true; p->cc = v->cc; }
    if (v->depth) { p->depth = true; p->dval = v->dval; }
    if (v->stencil) { p->stencil = true; p->sval = v->sval; }
    stat_clears_deferred++;
}

// The open pass drew nothing: its clears become pending (above), its loads had nothing to do
static void defer_pass_clears(MTLStoreAction sa[9]) {
    for (uint32_t i = 0; i < pass_ncolor && i < 8; i++) {
        MTLRenderPassColorAttachmentDescriptor *a = pass_rp.colorAttachments[i];
        if (!a.texture || a.loadAction != MTLLoadActionClear || !pass_tex[i]) continue;
        TexBackend *b = pass_tex[i]->backend;
        PendClear v = {.color = true, .cc = a.clearColor};
        bool plane = b->base_type == MTLTextureType3D;
        pend_add(b, a.texture, (uint32_t)a.level, (uint32_t)(plane ? a.depthPlane : a.slice), plane, &v);
        sa[i] = MTLStoreActionStore;
    }
    MTLRenderPassDepthAttachmentDescriptor *d = pass_rp.depthAttachment;
    MTLRenderPassStencilAttachmentDescriptor *sd = pass_rp.stencilAttachment;
    bool dc = d.texture && d.loadAction == MTLLoadActionClear, sc = sd.texture && sd.loadAction == MTLLoadActionClear;
    if ((dc || sc) && pass_tex[8]) {
        PendClear v = {.depth = dc, .dval = d.clearDepth, .stencil = sc, .sval = sd.clearStencil};
        id<MTLTexture> view = d.texture ? d.texture : sd.texture;
        uint32_t lv = (uint32_t)(d.texture ? d.level : sd.level), sl = (uint32_t)(d.texture ? d.slice : sd.slice);
        pend_add(pass_tex[8]->backend, view, lv, sl, false, &v);
        sa[8] = MTLStoreActionStore;
    }
}

// Pitch-linear targets in memory the CPU can read: what the pass drew goes back there, in the same submission (the
// Vulkan backend's linear_rt_writeback tells why: the ground under the player's feet). NX_MTL_NO_LINEAR_WB=1: off.
static void linear_rt_writeback(NvnTexture *t, uint32_t lv, uint32_t slice) {
    static int off = -1;
    if (off < 0) off = getenv("NX_MTL_NO_LINEAR_WB") != NULL;
    TexBackend *b = t->backend;
    const FormatInfo *fi = t->layout.fmt;
    if (off || !t->pool || (t->pool->flags & 1) || !(t->pool->flags & 6) || !b || !fi || fi->bw != 1 || fi->bpb == 3 || !fi->bpb) return;
    if (lv || t->depth > 1 || b->is_depth || b->samples > 1 || b->format != mtl_format(t->format) || b->width != t->width || b->height != t->height) return;
    uint64_t row = t->stride ? t->stride : (uint64_t)t->width * fi->bpb, addr = t->addr + slice * tegra_layer_size(&t->layout), at;
    if (!t->addr || row % fi->bpb || row < (uint64_t)t->width * fi->bpb) return;
    uint64_t size = row * (t->height - 1) + (uint64_t)t->width * fi->bpb;
    id<MTLBuffer> buf = mtl_guest_buffer(addr, size, &at);
    if (!buf || at % fi->bpb) return;
    gpu_wrote(addr, size);
    [mtl_blit() copyFromTexture:b->tex sourceSlice:slice sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(t->width, t->height, 1)
                       toBuffer:buf destinationOffset:at destinationBytesPerRow:row destinationBytesPerImage:row * t->height];
}

static void end_pass(void) {
    if (!pass_open) return;
    struct { NvnTexture *t; uint32_t lv, slice; } back[8];
    int nback = 0;
    for (uint32_t i = 0; i < pass_ncolor && i < 8; i++)
        if (pass_tex[i] && (pass_tex[i]->flags & 0x40) && pass_rp.colorAttachments[i].texture)
            back[nback++] = (typeof(back[0])){pass_tex[i], (uint32_t)pass_rp.colorAttachments[i].level, (uint32_t)pass_rp.colorAttachments[i].slice};
    MTLStoreAction sa[9] = {0};
    if (!renc && tbdr_on()) {
        defer_pass_clears(sa);
    } else if (gathered) {
        [renc release];
        renc = nil;
    } else {
        if (!renc) {  // a pass with load actions only (clears): it runs
            gather_flush();
            renc_ran = true;
            renc = [[mtl_cmd() renderCommandEncoderWithDescriptor:pass_rp] retain];
            stat_passes++;
        }
        for (uint32_t i = 0; i < pass_ncolor && i < 8; i++)
            if (pass_rp.colorAttachments[i].texture) [renc setColorStoreAction:(sa[i] = pass_store(i)) atIndex:i];
        sa[8] = pass_store(8);
        if (pass_rp.depthAttachment.texture) [renc setDepthStoreAction:sa[8]];
        if (pass_rp.stencilAttachment.texture) [renc setStencilStoreAction:sa[8]];
        [renc endEncoding];
        [renc release];
        renc = nil;
    }
    if (pass_dumping()) {
        char line[512];
        int n = snprintf(line, sizeof line, "[pass] frame %llu %ux%u draws %u ended by %s:", (unsigned long long)mtl_frame_counter(),
                         pass_w, pass_h, pass_draws, pass_end_why);
        for (uint32_t i = 0; i < pass_ncolor && i < 8 && n < 400; i++)
            if (pass_rp.colorAttachments[i].texture)
                n += snprintf(line + n, sizeof line - n, " c%u %p fmt %d %s%s", i, (void *)pass_tex[i], (int)pass_color[i],
                              act_name(1, (int)pass_rp.colorAttachments[i].loadAction), act_name(0, (int)sa[i]));
        if (pass_rp.depthAttachment.texture || pass_rp.stencilAttachment.texture)
            n += snprintf(line + n, sizeof line - n, " ds %p %s%s", (void *)pass_tex[8],
                          act_name(1, (int)(pass_rp.depthAttachment.texture ? pass_rp.depthAttachment.loadAction : pass_rp.stencilAttachment.loadAction)),
                          act_name(0, (int)sa[8]));
        LOG("%s\n", line);
    }
    bool ran = renc_ran;
    renc_ran = false;
    if (g_fc_on && ran) {  // (attachments loaded: what they held before the frame counts)
        for (uint32_t i = 0; i < pass_ncolor && i < 8; i++)
            if (pass_tex[i] && pass_rp.colorAttachments[i].texture && pass_rp.colorAttachments[i].loadAction == MTLLoadActionLoad)
                fc_tex_loaded(pass_tex[i]);
        if (pass_tex[8] && ((pass_rp.depthAttachment.texture && pass_rp.depthAttachment.loadAction == MTLLoadActionLoad) ||
                            (pass_rp.stencilAttachment.texture && pass_rp.stencilAttachment.loadAction == MTLLoadActionLoad)))
            fc_tex_loaded(pass_tex[8]);
    }
    if (fc_passes) pass_row(ran, sa);
    pass_end_why = "?";
    pass_open = gathered = false;
    memset(&pass_rt, 0, sizeof pass_rt);
    [pass_rp release];
    pass_rp = nil;
    if (ran) block_targets_copy();
    for (int i = 0; ran && i < nback; i++) linear_rt_writeback(back[i].t, back[i].lv, back[i].slice);
    for (int i = 0; i < 8; i++) block_rt[i].from = nil;
    if (fc_passes && ran) gather_flush();  // (the images are of the targets)
    if (fc_passes && ran && (fc_dump_pass() < 0 || fc_dump_pass() == (int)fc_pass_no)) pass_images();
    if (g_debug_frame && st.rt.ncolor && st.rt.color[0] && st.rt.color[0]->backend) {
        char path[128];
        snprintf(path, sizeof path, "build/pass_%03d.png", debug_pass_no++);
        mtl_save_texture(st.rt.color[0]->backend, path);
    }
}

static uint32_t level_extent(uint32_t v, uint32_t lv) { v >>= lv; return v ? v : 1; }

// Storage seen through two formats: vulkan/exec.c's storage_sync. Mario Kart 8 Deluxe draws its normals into RGB10A2 and
// reads the same memory as RGBA8 (the shadow factor in its top byte); as two textures the road is black.
uint32_t mtl_pixel_size(MTLPixelFormat f);
int nvn_texture_storage_siblings(NvnTexture *t, NvnTexture **out, int max);
bool mtl_same_but_srgb(MTLPixelFormat a, MTLPixelFormat b);
static void copy_through_buffer(TexBackend *s, TexBackend *d, uint32_t bpp) {
    static id<MTLBuffer> buf;
    uint32_t row = s->width * bpp, img = row * s->height;
    if (buf.length < (uint64_t)img * s->depth) {
        [buf release];  // (the command buffers using it retain it)
        buf = [g_mtl.dev newBufferWithLength:(uint64_t)img * s->depth options:MTLResourceStorageModePrivate];
    }
    id<MTLBlitCommandEncoder> e = mtl_blit();
    for (uint32_t ly = 0; ly < s->layers && ly < d->layers; ly++)
        for (uint32_t lv = 0; lv < s->levels && lv < d->levels; lv++) {
            MTLSize sz = MTLSizeMake(level_extent(s->width, lv), level_extent(s->height, lv), level_extent(s->depth, lv));
            [e copyFromTexture:s->tex sourceSlice:ly sourceLevel:lv sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:sz
                      toBuffer:buf destinationOffset:0 destinationBytesPerRow:row destinationBytesPerImage:img];
            [e copyFromBuffer:buf sourceOffset:0 sourceBytesPerRow:row sourceBytesPerImage:img sourceSize:sz
                    toTexture:d->tex destinationSlice:ly destinationLevel:lv destinationOrigin:MTLOriginMake(0, 0, 0)];
        }
}
static bool storage_sync(NvnTexture *t) {  // (true: copied)
    if (!t || !t->shared_storage) return false;
    NvnTexture *src = NULL, *sib[64];  // (Mario Kart 8 Deluxe has over 8 on one: the newest was missed, its "Start Race?" screen pink)
    int n = nvn_texture_storage_siblings(t, sib, 64);
    uint64_t mine = t->backend ? ((TexBackend *)t->backend)->wseq : 0;
    for (int i = 0; i < n; i++) {
        uint64_t w = ((TexBackend *)sib[i]->backend)->wseq;
        if (w > mine && (!src || w > ((TexBackend *)src->backend)->wseq)) src = sib[i];
    }
    if (!src) return false;
    TexBackend *s = src->backend, *d = mtl_tex(t, true);
    d->wseq = s->wseq;
    uint32_t bpp = d->tex ? mtl_pixel_size(d->format) : 0;
    bool same = s->tex && bpp && bpp == mtl_pixel_size(s->format) && s->width == d->width && s->height == d->height &&
                s->depth == d->depth && s->samples == d->samples;
    static uint32_t said[64];
    static int nlog;
    bool seen = false;
    for (int i = 0; i < nlog; i++) seen |= said[i] == (src->format << 16 | t->format << 1 | same);
    if (!seen && nlog < 64) said[nlog++] = src->format << 16 | t->format << 1 | same;
    if (!seen) LOG("[mtl] storage of %#x (%ux%u) read as %#x (%ux%u): %s\n", src->format, s->width, s->height, t->format,
                         d->width, d->height, same ? "copied" : "not copied");
    if (!same) return false;
    mtl_clear_flush(s);
    if (pass_open) pass_end_why = "storage";
    mtl_end_encoders();
    st.rt_dirty = true;
    renderer_mark_gpu_owned(t);
    if (!(s->tex.usage & MTLTextureUsagePixelFormatView) && s->samples == 1 && !mtl_same_but_srgb(s->format, d->format)) {
        copy_through_buffer(s, d, bpp);
        d->wgen++;
        return true;
    }
    id<MTLTexture> v = s->format == d->format ? [s->tex retain] : [s->tex newTextureViewWithPixelFormat:d->format];
    id<MTLBlitCommandEncoder> e = mtl_blit();
    [e copyFromTexture:v sourceSlice:0 sourceLevel:0 toTexture:d->tex destinationSlice:0 destinationLevel:0
            sliceCount:s->layers < d->layers ? s->layers : d->layers levelCount:s->levels < d->levels ? s->levels : d->levels];
    [mtl_cmd() addCompletedHandler:^(id<MTLCommandBuffer> cb) { (void)cb; [v release]; }];
    d->wgen++;
    return true;
}

// The same target at an earlier index too (Zelda, masked off): left out, or a tile's untouched copy lands over the drawn one
static bool rt_repeated(int i) {
    for (int j = 0; j < i; j++)
        if (st.rt.color[j] == st.rt.color[i] && st.rt.has_cview[j] == st.rt.has_cview[i] &&
            (!st.rt.has_cview[i] || !memcmp(&st.rt.cview[j], &st.rt.cview[i], sizeof st.rt.cview[i]))) return true;
    return false;
}

static void begin_pass(void) {
    if (pass_open && !st.rt_dirty) return;
    if (pass_open) pass_end_why = "targets";
    end_encoders();
    bool synced[8] = {0};  // (a target over storage another format wrote: it goes on from those bytes)
    for (int i = 0; i < st.rt.ncolor && i < 8; i++) synced[i] = storage_sync(st.rt.color[i]);
    end_encoders();
    st.rt_dirty = false;
    pass_rt = st.rt;
    pass_rp = [[MTLRenderPassDescriptor alloc] init];
    uint32_t w = 0, minw = UINT32_MAX, minh = UINT32_MAX;
    pass_ncolor = (uint32_t)st.rt.ncolor;
    pass_samples = 1;
    memset(pass_tex, 0, sizeof pass_tex);
    for (int i = 0; i < 8; i++) pass_color[i] = MTLPixelFormatInvalid;
    for (int i = 0; i < st.rt.ncolor; i++) {
        NvnTexture *t = st.rt.color[i];
        if (!t || rt_repeated(i)) continue;
        renderer_mark_gpu_owned(t);
        uint32_t lv = 0, slice = 0;
        id<MTLTexture> v = mtl_view(t, &st.rt.cview[i], st.rt.has_cview[i], true, TEXTYPE_2D, &lv, &slice);
        TexBackend *b = t->backend;
        if (!v) continue;
        uint32_t ew = level_extent(b->width, lv), eh = level_extent(b->height, lv);
        bool blocks = t->layout.fmt && t->layout.fmt->bw > 1;
        if (blocks) { v = block_target(i, b, t, &st.rt.cview[i], st.rt.has_cview[i], lv, slice, &ew, &eh); lv = slice = 0; }
        MTLRenderPassColorAttachmentDescriptor *a = pass_rp.colorAttachments[i];
        a.texture = v;
        a.level = lv;
        if (b->base_type == MTLTextureType3D) a.depthPlane = slice; else a.slice = slice;
        a.loadAction = MTLLoadActionLoad;
        a.storeAction = MTLStoreActionUnknown;  // (decided in end_pass)
        pass_tex[i] = t;
        pass_wgen0[i] = b->wgen;
        bool fresh = (int)renderer_texture_level_fresh(t) | (int)renderer_texture_frame_fresh(t);
        bool first = renderer_texture_first_write(t);  // (each of these notes the frame: asked every time)
        PendClear pc;
        if (blocks) {
            a.loadAction = MTLLoadActionClear;
            b->wgen++;
        } else if (npend && pend_take(b, lv, slice, &pc) && pc.color) {
            a.loadAction = MTLLoadActionClear;
            a.clearColor = pc.cc;
        } else if ((first || fresh) && !synced[i]) {
            a.loadAction = MTLLoadActionClear;
            a.clearColor = MTLClearColorMake(0, 0, 0, fresh ? 0 : 1);
            b->wgen++;
        }
        pass_color[i] = v.pixelFormat;
        if (!w) { renderer_texture_scale(t, &pass_sx, &pass_sy); w = ew; }
        if (ew < minw) minw = ew;
        if (eh < minh) minh = eh;
        pass_samples = b->samples;
    }
    pass_depth = pass_stencil = MTLPixelFormatInvalid;
    pass_tex[8] = st.rt.depth;
    pass_wgen0[8] = st.rt.depth && st.rt.depth->backend ? ((TexBackend *)st.rt.depth->backend)->wgen : 0;
    pass_draws = 0;
    if (st.rt.depth) {
        renderer_mark_gpu_owned(st.rt.depth);
        uint32_t lv = 0, slice = 0;
        id<MTLTexture> v = mtl_view(st.rt.depth, &st.rt.dview, st.rt.has_dview, true, TEXTYPE_2D, &lv, &slice);
        TexBackend *b = st.rt.depth->backend;
        if (v && renderer_format_is_depth(st.rt.depth->format)) {
            if (b->is_depth) {
                pass_rp.depthAttachment.texture = v;
                pass_rp.depthAttachment.level = lv;
                pass_rp.depthAttachment.slice = slice;
                pass_rp.depthAttachment.loadAction = MTLLoadActionLoad;
                pass_rp.depthAttachment.storeAction = MTLStoreActionUnknown;
                pass_depth = v.pixelFormat;
            }
            if (b->has_stencil) {
                pass_rp.stencilAttachment.texture = v;
                pass_rp.stencilAttachment.level = lv;
                pass_rp.stencilAttachment.slice = slice;
                pass_rp.stencilAttachment.loadAction = MTLLoadActionLoad;
                pass_rp.stencilAttachment.storeAction = MTLStoreActionUnknown;
                pass_stencil = v.pixelFormat;
            }
            PendClear pc;
            if (npend && pend_take(b, lv, slice, &pc)) {
                if (pc.depth && pass_rp.depthAttachment.texture) {
                    pass_rp.depthAttachment.loadAction = MTLLoadActionClear;
                    pass_rp.depthAttachment.clearDepth = pc.dval;
                }
                if (pc.stencil && pass_rp.stencilAttachment.texture) {
                    pass_rp.stencilAttachment.loadAction = MTLLoadActionClear;
                    pass_rp.stencilAttachment.clearStencil = pc.sval;
                }
            }
            uint32_t ew = level_extent(b->width, lv), eh = level_extent(b->height, lv);
            if (!w) { renderer_texture_scale(st.rt.depth, &pass_sx, &pass_sy); w = ew; }
            if (ew < minw) minw = ew;
            if (eh < minh) minh = eh;
            if (!pass_ncolor) pass_samples = b->samples;
        }
    }
    if (!w) {  // (no attachments: as big as the viewport, vulkan/exec.c)
        pass_sx = pass_sy = 1;
        float vw = st.viewport[0][0] + st.viewport[0][2], vh = st.viewport[0][1] + st.viewport[0][3];
        minw = vw >= 16 ? (vw < 4096 ? (uint32_t)ceilf(vw) : 4096) : 16;
        minh = vh >= 16 ? (vh < 4096 ? (uint32_t)ceilf(vh) : 4096) : 16;
    }
    pass_w = minw; pass_h = minh;
    fc_pass_no++;
    pass_rp.renderTargetWidth = minw;
    pass_rp.renderTargetHeight = minh;
    if (!w) pass_rp.defaultRasterSampleCount = 1;
    pass_open = true;
}

static id<MTLRenderCommandEncoder> enc(void) {
    if (!renc) {
        renc_ran = true;
        if ((gathered = gather_fits())) {
            gather_begin();
            return renc = [gather_enc retain];
        }
        gather_flush();
        gather_x = gather_y = 0;
        renc = [[mtl_cmd() renderCommandEncoderWithDescriptor:pass_rp] retain];
        stat_passes++;  // (passes run: encoders)
        ss_forget();
    }
    return renc;
}

static void pass_size(int *w, int *h) {
    *w = *h = 0;
    for (int i = 0; i < st.rt.ncolor && !*w; i++)
        if (st.rt.color[i]) { *w = (int)st.rt.color[i]->width; *h = (int)st.rt.color[i]->height; }
    if (!*w && st.rt.depth) { *w = (int)st.rt.depth->width; *h = (int)st.rt.depth->height; }
    *w = (int)lroundf(*w * pass_sx);
    *h = (int)lroundf(*h * pass_sy);
}

static MTLScissorRect scissor_rect(void) {
    int w, h;
    pass_size(&w, &h);
    if (!w) return (MTLScissorRect){0, 0, pass_w, pass_h};
    int x = st.scissor[0][0], y = st.scissor[0][1], sw = st.scissor[0][2], sh = st.scissor[0][3];
    if (pass_sx != 1 || pass_sy != 1) {
        double x0 = floor(x * (double)pass_sx), y0 = floor(y * (double)pass_sy);
        double x1 = sw >= 16384 ? 1e9 : ceil(((double)x + sw) * pass_sx), y1 = sh >= 16384 ? 1e9 : ceil(((double)y + sh) * pass_sy);
        x = (int)x0; y = (int)y0; sw = (int)fmin(x1 - x0, 1e9); sh = (int)fmin(y1 - y0, 1e9);
    }
    if (x < 0) { sw += x; x = 0; }
    if (y < 0) { sh += y; y = 0; }
    if (w > (int)pass_w) w = (int)pass_w;
    if (h > (int)pass_h) h = (int)pass_h;
    if (x >= w || y >= h) { x = y = 0; sw = sh = 0; }
    if (x + sw > w) sw = w - x;
    if (y + sh > h) sh = h - y;
    if (sw < 0) sw = 0;
    if (sh < 0) sh = 0;
    return (MTLScissorRect){(NSUInteger)x, (NSUInteger)y, (NSUInteger)sw, (NSUInteger)sh};
}

static void set_scissor(id<MTLRenderCommandEncoder> e, MTLScissorRect r) {
    if (ss.known_sc && !memcmp(&r, &ss.sc, sizeof r)) return;
    ss.sc = r;
    ss.known_sc = true;
    [e setScissorRect:r];
}
static void set_viewport(id<MTLRenderCommandEncoder> e, float x, float y, float w, float h, float zn, float zf) {
    if (w <= 0) w = 1;
    if (h <= 0) h = 1;
    MTLViewport v = {x, y, w, h, fmin(fmax(zn, 0), 1), fmin(fmax(zf, 0), 1)};
    if (ss.known_vp && !memcmp(&v, &ss.vp, sizeof v)) return;
    ss.vp = v;
    ss.known_vp = true;
    [e setViewport:v];
}

// ================================================================== clears
// The first clears of a pass (before anything was drawn), of a whole attachment and every channel, are its load
// actions; the rest are a triangle over the scissor rectangle.
typedef struct { uint64_t key; id<MTLRenderPipelineState> pipe; } PipeEnt;
#define CLEAR_TAB 256
static PipeEnt clear_tab[CLEAR_TAB];
static id<MTLDepthStencilState> dss_get(bool dt, bool dw, MTLCompareFunction dop, bool sten, const uint32_t f0[6], const uint32_t f1[6]);

static uint64_t hmix(uint64_t h, const void *p, size_t n) {
    const uint8_t *b = p;
    for (size_t i = 0; i < n; i++) { h ^= b[i]; h *= 0x100000001B3ull; }
    return h;
}

static MTLColorWriteMask write_mask(uint32_t m) {  // NVN r=1 g=2 b=4 a=8 -> Metal
    return ((m & 1) ? MTLColorWriteMaskRed : 0) | ((m & 2) ? MTLColorWriteMaskGreen : 0) | ((m & 4) ? MTLColorWriteMaskBlue : 0) |
           ((m & 8) ? MTLColorWriteMaskAlpha : 0);
}

static id<MTLRenderPipelineState> clear_pipeline(int index, int kind, uint32_t mask) {
    uint64_t key = 0xcbf29ce484222325ull;
    int v[4] = {index, kind, (int)mask, (int)pass_samples};
    key = hmix(key, v, sizeof v);
    key = hmix(key, pass_color, sizeof pass_color);
    key = hmix(key, &pass_depth, sizeof pass_depth);
    key = hmix(key, &pass_stencil, sizeof pass_stencil);
    uint32_t slot = (uint32_t)key & (CLEAR_TAB - 1);
    for (int p = 0; p < CLEAR_TAB; p++, slot = (slot + 1) & (CLEAR_TAB - 1)) {
        if (clear_tab[slot].key == key) return clear_tab[slot].pipe;
        if (!clear_tab[slot].key) break;
    }
    MTLRenderPipelineDescriptor *d = [[MTLRenderPipelineDescriptor alloc] init];
    id<MTLFunction> vs = [mtl_builtin_library() newFunctionWithName:@"clear_vs"], fs = nil;
    if (index >= 0) {
        NSString *name = [NSString stringWithFormat:@"clear_%c%d", kind == 1 ? 'i' : kind == 2 ? 'u' : 'f', index];
        fs = [mtl_builtin_library() newFunctionWithName:name];
    }
    d.vertexFunction = vs;
    d.fragmentFunction = fs;
    for (uint32_t i = 0; i < pass_ncolor; i++) {
        d.colorAttachments[i].pixelFormat = pass_color[i];
        d.colorAttachments[i].writeMask = (int)i == index ? write_mask(mask) : MTLColorWriteMaskNone;
    }
    d.depthAttachmentPixelFormat = pass_depth;
    d.stencilAttachmentPixelFormat = pass_stencil;
    d.rasterSampleCount = pass_samples;
    NSError *err = nil;
    id<MTLRenderPipelineState> p = [g_mtl.dev newRenderPipelineStateWithDescriptor:d error:&err];
    if (!p) redline("pipeline failed", "clear: %s", [[err localizedDescription] UTF8String]);
    if (!p) LOG("[mtl] clear pipeline failed: %s\n", [[err localizedDescription] UTF8String]);
    [vs release];
    [fs release];
    [d release];
    clear_tab[slot].key = key;
    clear_tab[slot].pipe = p;
    return p;
}

static uint64_t g_wseq;
static void storage_written(NvnTexture *t) { if (t->shared_storage) ((TexBackend *)t->backend)->wseq = ++g_wseq; }
static void clear(int index, int kind, const void *color, uint32_t mask, bool depth, float dval, bool stencil, uint32_t sval,
                  uint32_t smask) {
    begin_pass();
    NvnTexture *ct = index >= 0 ? (index < st.rt.ncolor ? st.rt.color[index] : NULL) : st.rt.depth;
    if (ct && ct->backend) { ((TexBackend *)ct->backend)->wgen++; storage_written(ct); }
    MTLScissorRect rect = scissor_rect();
    if (!rect.width || !rect.height) return;
    if (index >= 0 && (index >= (int)pass_ncolor || pass_color[index] == MTLPixelFormatInvalid)) return;
    bool whole = rect.x == 0 && rect.y == 0 && rect.width >= pass_w && rect.height >= pass_h;
    bool simple = (index < 0 || (mask & 0xF) == 0xF) && (!stencil || (smask & 0xFF) == 0xFF);
    if (!renc && whole && simple) {  // (nothing drawn yet: the pass starts with these values)
        if (index >= 0) {
            float c[4];
            memcpy(c, color, 16);
            MTLClearColor cc = kind == 1 ? MTLClearColorMake(((int32_t *)c)[0], ((int32_t *)c)[1], ((int32_t *)c)[2], ((int32_t *)c)[3])
                             : kind == 2 ? MTLClearColorMake(((uint32_t *)c)[0], ((uint32_t *)c)[1], ((uint32_t *)c)[2], ((uint32_t *)c)[3])
                                         : MTLClearColorMake(c[0], c[1], c[2], c[3]);
            pass_rp.colorAttachments[index].loadAction = MTLLoadActionClear;
            pass_rp.colorAttachments[index].clearColor = cc;
        }
        if (depth && pass_depth) { pass_rp.depthAttachment.loadAction = MTLLoadActionClear; pass_rp.depthAttachment.clearDepth = dval; }
        if (stencil && pass_stencil) { pass_rp.stencilAttachment.loadAction = MTLLoadActionClear; pass_rp.stencilAttachment.clearStencil = sval; }
        stat_load_clears++;
        return;
    }
    if (index < 0 && !(depth && pass_depth) && !(stencil && pass_stencil)) return;
    id<MTLRenderPipelineState> p = clear_pipeline(index, kind, mask);
    if (!p) return;
    if (gathered) { mtl_end_encoders(); st.rt_dirty = true; begin_pass(); }
    gather_ok = false;
    id<MTLRenderCommandEncoder> e = enc();
    [e setRenderPipelineState:p];
    uint32_t f[6] = {3, 3, 3, 8, 0xFF, smask & 0xFF};  // (stencil: replace with sval, always)
    [e setDepthStencilState:dss_get(depth && pass_depth, depth && pass_depth, MTLCompareFunctionAlways, stencil && pass_stencil, f, f)];
    [e setStencilReferenceValue:sval];
    [e setCullMode:MTLCullModeNone];
    [e setTriangleFillMode:MTLTriangleFillModeFill];
    [e setDepthBias:0 slopeScale:0 clamp:0];
    int w, h;
    pass_size(&w, &h);
    [e setViewport:(MTLViewport){0, 0, w ? w : pass_w, h ? h : pass_h, 0, 1}];
    [e setScissorRect:rect];
    struct { float c[4]; float d, pad[3]; } pc = {{0}, dval, {0}};
    if (color) memcpy(pc.c, color, 16);
    [e setVertexBytes:&pc length:sizeof pc atIndex:0];
    [e setFragmentBytes:&pc length:sizeof pc atIndex:0];
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    ss_forget();
}

// ================================================================== programs
// A program's stages are looked up one by one in shaders.pak (../shaders.c nx_stage_key: the content hash of a
// stage's code and the component kinds of its attributes / colour targets), translated alone (ahead of time by
// pipeline/shader_aot.py, or after a miss) and linked here. The rest of the draw state the translation used to bake in
// is set at run time (tools/nxshader's specialization constants, pipeline/shaders_msl.py): clip-space fixes, the point
// size and the zeroed varyings as vertex function constants, the alpha test's comparison as a fragment one and its
// reference as a fragment buffer. Not there: a miss - skipped and logged for `nx.py run` / `play` to translate.
#define TEX_HANDLE_BASE 0x20
typedef struct {
    const NxProgram *np, *fp;  // the vertex and fragment stages' pak entries (np: a compute program's)
    const NxStage *vi, *fi;
    uint64_t key, vk, fk;   // (fk 0: vertex alone)
    uint32_t pad;           // varyings fi reads that vi does not write: vi outputs them as zero (NX_FC_PAD)
    id<MTLLibrary> lib, flib;
    struct { uint32_t k; float ps; id<MTLFunction> f; } vs[8];  // by (depth -1..1, flipped y, point size): made
    int nvs;                                                   // with the pipeline that first needs them
    id<MTLFunction> fs[9];  // by the alpha test's comparison (1 never .. 8 always), as vs
    struct { uint16_t fetch; uint8_t op, comps; id<MTLFunction> f; } ffs[8];  // the same with own pixels fetched
    int nffs, nown;
    struct { int tex; uint32_t at, len; } own[4];  // fi's textures only read at the pixel drawn, and where in its text
    pthread_mutex_t vs_lock;
    _Atomic int state;      // 0 building, 1 ready, 2 failed / not translated
    _Atomic bool taken;     // someone is at it: whoever needs it first builds it, the others wait
    bool at_far;            // draws at the far plane (find_far_plane)
} Prog;

static id<MTLLibrary> source_library(NSString *src) {
    MTLCompileOptions *o = [[MTLCompileOptions alloc] init];
    o.languageVersion = MTLLanguageVersion3_1;
    o.mathMode = MTLMathModeSafe;  // (as -fno-fast-math)
    NSError *err = nil;
    id<MTLLibrary> lib = [g_mtl.dev newLibraryWithSource:src options:o error:&err];
    [o release];
    if (!lib) LOG("[shader] library failed: %s\n", err ? [[err localizedDescription] UTF8String] : "?");
    return lib;
}

static id<MTLLibrary> program_library(const NxStage *s) {
    size_t len = (size_t)s->nwords * 4;
    if (len >= 4 && !memcmp(s->spv, "MTLB", 4)) {
        NSError *err = nil;
        dispatch_data_t data = dispatch_data_create(s->spv, len, NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
        id<MTLLibrary> lib = [g_mtl.dev newLibraryWithData:data error:&err];
        dispatch_release(data);
        if (!lib) LOG("[shader] library failed: %s\n", err ? [[err localizedDescription] UTF8String] : "?");
        return lib;
    }
    // (MSL, padded with zeros: a game prepared without Xcode, pipeline/shaders_msl.py)
    NSString *src = [[NSString alloc] initWithBytes:s->spv length:strnlen((const char *)s->spv, len) encoding:NSUTF8StringEncoding];
    id<MTLLibrary> lib = source_library(src);
    [src release];
    return lib;
}

// One library per pak entry (a stage is shared by many programs)
#define LIB_TAB 4096
static struct { const NxProgram *e; id<MTLLibrary> lib; bool done; } lib_tab[LIB_TAB];
static pthread_cond_t lib_cond = PTHREAD_COND_INITIALIZER;
static pthread_mutex_t lib_lock = PTHREAD_MUTEX_INITIALIZER;
static id<MTLLibrary> entry_library(const NxProgram *e) {
    uint32_t slot = (uint32_t)((uintptr_t)e >> 4) & (LIB_TAB - 1);
    pthread_mutex_lock(&lib_lock);
    while (lib_tab[slot].e && lib_tab[slot].e != e) slot = (slot + 1) & (LIB_TAB - 1);
    if (lib_tab[slot].e) {  // (made, or being made by another thread)
        while (!lib_tab[slot].done) pthread_cond_wait(&lib_cond, &lib_lock);
        id<MTLLibrary> have = lib_tab[slot].lib;
        pthread_mutex_unlock(&lib_lock);
        return have;
    }
    lib_tab[slot].e = e;
    pthread_mutex_unlock(&lib_lock);
    id<MTLLibrary> lib = program_library(&e->st[0]);
    atomic_fetch_add(&stat_compiles, 1);
    pthread_mutex_lock(&lib_lock);
    lib_tab[slot].lib = lib;
    lib_tab[slot].done = true;
    pthread_cond_broadcast(&lib_cond);
    pthread_mutex_unlock(&lib_lock);
    return lib;
}

// ---- own pixels: a texture read exactly where the draw writes can be a target of the pass, and Apple's GPUs hand that
// pixel to the shader (a [[color(n)]] input): no copy, and the pass goes on. Proved on the text of both stages, for the
// form games use: the clip position made 0..1 by the vertex stage, divided by w in the fragment one.
// NX_MTL_NO_FETCH=1: off.
static const char *only(const char *src, const char *fmt, ...) {  // (NULL: not there, or more than once)
    char s[160];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(s, sizeof s, fmt, ap);
    va_end(ap);
    const char *p = strstr(src, s);
    return p && !strstr(p + 1, s) ? p + strlen(s) : NULL;
}
static bool writes_own_uv(const char *vs, int attr) {
    int x, y, w, w2;
    const char *px = only(vs, "out.out_attr%d.x = ", attr), *py = only(vs, "out.out_attr%d.y = ", attr);
    return px && py && sscanf(px, "spvFMul(spvFAdd(_%d, _%d), 0.5);", &x, &w) == 2 &&
           sscanf(py, "spvFMul(spvFAdd(-_%d, _%d), 0.5);", &y, &w2) == 2 && w == w2 &&
           only(vs, "out.out_attr%d.w = ", attr) && only(vs, "out.out_attr%d.w = _%d;", attr, w) &&
           only(vs, "out.gl_Position.x = ") && only(vs, "out.gl_Position.x = _%d;", x) &&
           only(vs, "out.gl_Position.y = _") && only(vs, "out.gl_Position.y = _%d;", y) &&
           only(vs, "out.gl_Position.w = ") && only(vs, "out.gl_Position.w = _%d;", w);
}
static void find_own_pixels(Prog *p) {
    static int on = -1;
    if (on < 0) on = !getenv("NX_MTL_NO_FETCH") && [g_mtl.dev supportsFamily:MTLGPUFamilyApple7];
    if (!on || !p->fi || !memcmp(p->fi->spv, "MTLB", 4) || !memcmp(p->vi->spv, "MTLB", 4)) return;
    char *fs = strndup((const char *)p->fi->spv, (size_t)p->fi->nwords * 4), *vs = strndup((const char *)p->vi->spv, (size_t)p->vi->nwords * 4);
    for (int i = 0; i < p->fi->ntex && p->nown < 4; i++) {
        const char *e = only(fs, " [[texture(%d)]]", p->fi->tex[i].binding), *b;
        if (!e) continue;
        while (strncmp(e, " [[", 3)) e--;
        for (b = e; b > fs && b[-1] != ' '; b--) {}
        char name[48];
        if (e - b >= (long)sizeof name) continue;
        snprintf(name, sizeof name, "%.*s", (int)(e - b), b);
        int u, v, ax, ay, rx, ry, n = 0;
        const char *at = only(fs, "%s.", name), *uv = only(fs, "%s.sample(%sSmplr, float2(", name, name);
        if (!at || !uv || sscanf(uv, "_%d, _%d))%n", &u, &v, &n) != 2 || !n) continue;
        const char *du = only(fs, "float _%d = ", u), *dv = only(fs, "float _%d = ", v);
        if (!du || !dv || sscanf(du, "spvFMul(in.in_attr%d.x, _%d);", &ax, &rx) != 2 ||
            sscanf(dv, "spvFMul(in.in_attr%d.y, _%d);", &ay, &ry) != 2 || ax != ay || rx != ry ||
            !only(fs, "float _%d = 1.0 / in.in_attr%d.w;", rx, ax) || !only(fs, "float4 in_attr%d [[user(locn%d)]];", ax, ax) ||
            !writes_own_uv(vs, ax)) continue;
        uint32_t start = (uint32_t)(at - fs - strlen(name) - 1), len = (uint32_t)(uv + n - fs) - start;
        int j = p->nown++;
        for (; j > 0 && p->own[j - 1].at < start; j--) p->own[j] = p->own[j - 1];  // (the last in the text first)
        p->own[j] = (typeof(p->own[0])){i, start, len};
    }
    free(fs);
    free(vs);
}
// A sky set at the far plane (z = w): Apple's GPUs round some of its pixels just under 1, and a second one drawn there
// lost its depth test in places (flat pink patches in a blue sky). Its draws are biased past the end, which clamps to 1.
static void find_far_plane(Prog *p) {
    if (!memcmp(p->vi->spv, "MTLB", 4)) return;
    char *vs = strndup((const char *)p->vi->spv, (size_t)p->vi->nwords * 4);
    int z;
    const char *pz = only(vs, "out.gl_Position.z = _");
    p->at_far = pz && sscanf(pz, "%d;", &z) == 1 && only(vs, "out.gl_Position.w = ") && only(vs, "out.gl_Position.w = _%d;", z);
    free(vs);
}
static int format_comps(MTLPixelFormat f) {  // (0: not fetched)
    switch (f) {
    case MTLPixelFormatR8Unorm: case MTLPixelFormatR16Float: case MTLPixelFormatR32Float: return 1;
    case MTLPixelFormatRG8Unorm: case MTLPixelFormatRG16Float: return 2;
    case MTLPixelFormatRG11B10Float: return 3;
    case MTLPixelFormatRGBA8Unorm: case MTLPixelFormatRGBA8Unorm_sRGB: case MTLPixelFormatRGB10A2Unorm: case MTLPixelFormatRGBA16Float: return 4;
    default: return 0;
    }
}
// fi with own[j] read from colour target (fetch >> 4j & 15) - 1, which has (comps >> 2j & 3) + 1 components
static id<MTLLibrary> fetch_library(Prog *p, uint32_t fetch, uint32_t comps) {
    static const char *const pad[4] = {"float4(nx_own%d.x, 0.0, 0.0, 1.0)", "float4(nx_own%d.xy, 0.0, 1.0)", "float4(nx_own%d.xyz, 1.0)", "nx_own%d"};
    NSMutableString *src = [[NSMutableString alloc] initWithBytes:p->fi->spv length:strnlen((const char *)p->fi->spv, (size_t)p->fi->nwords * 4)
                                                         encoding:NSASCIIStringEncoding];
    NSMutableString *args = [NSMutableString string];
    for (int j = 0; j < p->nown; j++) {  // (own: from the end of the text, the places before stay right)
        uint32_t c = fetch >> (4 * j) & 15;
        if (!c) continue;
        [src replaceCharactersInRange:NSMakeRange(p->own[j].at, p->own[j].len)
                           withString:[NSString stringWithFormat:[NSString stringWithUTF8String:pad[comps >> (2 * j) & 3]], j]];
        [args appendFormat:@"float4 nx_own%d [[color(%u)]], ", j, c - 1];
    }
    NSRange m = [src rangeOfString:@" fs_main("];
    if (m.length) [src insertString:args atIndex:NSMaxRange(m)];
    id<MTLLibrary> lib = source_library(src);
    [src release];
    return lib;
}

static void compile_program(void *arg) {
    Prog *p = arg;
    if (atomic_exchange(&p->taken, true)) return;
    find_own_pixels(p);
    find_far_plane(p);
    p->lib = entry_library(p->np);
    p->flib = p->fp ? entry_library(p->fp) : nil;
    bool fs = p->flib && [[p->flib functionNames] containsObject:@"fs_main"];
    if (!p->lib || (p->fi && !fs)) LOG("[shader] program %016llx: no Metal functions\n", (unsigned long long)p->key);
    atomic_store(&p->state, p->lib && (!p->fi || fs) ? 1 : 2);
}

static id<MTLFunction> program_fs(Prog *p, uint32_t alpha_op, uint16_t fetch, const MTLPixelFormat color[8]) {
    if (!p->flib) return nil;
    if (alpha_op < 1 || alpha_op > 8) alpha_op = 8;
    uint8_t comps = 0;
    for (int j = 0; j < 4; j++) if (fetch >> (4 * j) & 15) comps |= (uint8_t)(((format_comps(color[(fetch >> (4 * j) & 15) - 1]) - 1) & 3) << (2 * j));
    pthread_mutex_lock(&p->vs_lock);
    id<MTLFunction> f = fetch ? nil : p->fs[alpha_op];
    for (int i = 0; fetch && i < p->nffs; i++)
        if (p->ffs[i].fetch == fetch && p->ffs[i].op == alpha_op && p->ffs[i].comps == comps) f = p->ffs[i].f;
    if (!f) {
        id<MTLLibrary> lib = fetch ? fetch_library(p, fetch, comps) : p->flib;
        MTLFunctionConstantValues *cv = [[MTLFunctionConstantValues alloc] init];
        [cv setConstantValue:&alpha_op type:MTLDataTypeUInt atIndex:NX_FC_ALPHA_OP];
        NSError *err = nil;
        f = [lib newFunctionWithName:@"fs_main" constantValues:cv error:&err];
        if (!fetch) p->fs[alpha_op] = f;
        else {
            [lib release];
            if (f && p->nffs < 8) p->ffs[p->nffs++] = (typeof(p->ffs[0])){fetch, (uint8_t)alpha_op, comps, f};
        }
        if (!f) LOG("[shader] program %016llx: fragment function: %s\n", (unsigned long long)p->key,
                    err ? [[err localizedDescription] UTF8String] : "?");
        [cv release];
    }
    pthread_mutex_unlock(&p->vs_lock);
    return f;
}

static id<MTLFunction> program_vs(Prog *p, bool depth_m1, bool flip_y, float point_size) {
    uint32_t k = (depth_m1 ? 1 : 0) | (flip_y ? 2 : 0);
    id<MTLFunction> f = nil;
    pthread_mutex_lock(&p->vs_lock);
    for (int i = 0; i < p->nvs; i++)
        if (p->vs[i].k == k && p->vs[i].ps == point_size) { f = p->vs[i].f; break; }
    if (!f) {
        MTLFunctionConstantValues *cv = [[MTLFunctionConstantValues alloc] init];
        bool a = depth_m1, b = flip_y;
        [cv setConstantValue:&a type:MTLDataTypeBool atIndex:NX_FC_DEPTH_M1];
        [cv setConstantValue:&b type:MTLDataTypeBool atIndex:NX_FC_FLIP_Y];
        [cv setConstantValue:&point_size type:MTLDataTypeFloat atIndex:NX_FC_POINT_SIZE];
        for (int l = 0; l < 32; l++) {
            bool on = (p->pad >> l) & 1;
            [cv setConstantValue:&on type:MTLDataTypeBool atIndex:NX_FC_PAD + l];
        }
        NSError *err = nil;
        f = [p->lib newFunctionWithName:@"vs_main" constantValues:cv error:&err];
        if (!f) LOG("[shader] program %016llx: vertex function: %s\n", (unsigned long long)p->key,
                    err ? [[err localizedDescription] UTF8String] : "?");
        [cv release];
        if (f && p->nvs < 8) p->vs[p->nvs++] = (typeof(p->vs[0])){k, point_size, f};
    }
    pthread_mutex_unlock(&p->vs_lock);
    return f;
}

static int attr_kind(uint32_t fmt) {
    switch (fmt) {
    case 0x03: case 0x08: case 0x0B: case 0x0F: case 0x14: case 0x17: case 0x1B: case 0x20: case 0x23:
    case 0x27: case 0x2C: case 0x2F: case 0x3E:
        return 2;
    case 0x04: case 0x09: case 0x0C: case 0x10: case 0x15: case 0x18: case 0x1C: case 0x21: case 0x24:
    case 0x28: case 0x2D: case 0x30:
        return 1;
    default: return 0;
    }
}
static int rt_kind(uint32_t f) {
    switch (f) {
    case 0x03: case 0x08: case 0x0B: case 0x0F: case 0x14: case 0x17: case 0x27: case 0x2C: case 0x2F: case 0x3E: return 2;
    case 0x04: case 0x09: case 0x0C: case 0x10: case 0x15: case 0x18: case 0x28: case 0x2D: case 0x30: return 1;
    default: return 0;
    }
}

// The component kinds a stage's translation depends on (part of its key): vertex attributes, colour targets
static void gfx_kinds(uint8_t attr[32], uint8_t fout[8]) {
    memset(attr, 0, 32);
    memset(fout, 0, 8);
    for (int i = 0; i < st.nattrib && i < 32; i++) attr[i] = (uint8_t)attr_kind(st.attrib[i] & 0xFF);
    for (int i = 0; i < st.rt.ncolor && i < 8; i++) if (st.rt.color[i]) {
        // (through the view it is drawn: an encoder writes blocks as integers)
        const NvnTextureView *v = st.rt.has_cview[i] && (st.rt.cview[i].setmask & 4) ? &st.rt.cview[i] : NULL;
        fout[i] = (uint8_t)rt_kind(v ? v->format : st.rt.color[i]->format);
    }
}

static int bound_textures_json(int stage, char *out, size_t cap, NxsTex *xt) {  // (xt: the same for the fallback, 32)
    static const char *const types[] = {"1d", "2d", "3d", "1darray", "2darray", "2dms", "2dmsarray", "2d", "cube", "cubearray", "buffer"};
    size_t n = 0;
    int nxt = 0;
    out[0] = 0;
    for (int s = 0; s < 32 && n + 64 < cap; s++) {
        uint64_t h = st.tex[stage][s];
        uint32_t tic = h & 0xFFFFF;
        if (!h || !st.tpool || tic >= (uint32_t)st.tpool->count) continue;
        NvnTexture *t = ((NvnTexEntry *)st.tpool->entries)[tic].tex;
        if (!t) continue;
        n += (size_t)snprintf(out + n, cap - n, "%s\"2:%u\": {\"type\": \"%s\"}", n ? ", " : "", TEX_HANDLE_BASE + 8 * s,
                              types[t->target < 11 ? t->target : 1]);
        xt[nxt++] = (NxsTex){.cbuf = 2, .type = (uint8_t)(t->target < 11 ? t->target : 1), .offset = (uint16_t)(TEX_HANDLE_BASE + 8 * s)};
    }
    return nxt;
}
static uint32_t cbuf_use(int stage) {
    uint32_t m = 7;
    for (int i = 0; i < 18; i++) if (st.ubuf[stage][i].addr) m |= 1u << (3 + i);
    return m;
}

#define PROG_TAB 16384
static struct { uint64_t key; Prog *prog; uint32_t gen; } prog_tab[PROG_TAB];  // gen: when a stage was last found missing
static Prog prog_missing = {.state = 2};
static bool draw_must_wait(void);
static bool scanning;  // (the look-ahead, scan_submission)

static Prog *make_program(uint64_t h, uint64_t vk, uint64_t fk, const NxProgram *vp, const NxProgram *fp) {
    Prog *p = calloc(1, sizeof *p);
    pthread_mutex_init(&p->vs_lock, NULL);
    p->np = vp;
    p->fp = fp;
    p->key = h;
    p->vk = vk;
    p->fk = fk;
    p->vi = &vp->st[0];
    p->fi = fp ? &fp->st[0] : NULL;
    p->pad = p->fi ? p->fi->io_mask & ~p->vi->io_mask : 0;
    return p;
}

static uint64_t prog_hash(uint64_t vk, uint64_t fk, bool frag) {
    uint64_t h = vk * 0x9E3779B97F4A7C15ull ^ (frag ? fk : 0x5f5f);
    return h ? h : 1;
}
static uint32_t prog_slot(uint64_t h) {  // its slot, or the free one it goes to
    uint32_t slot = (uint32_t)(h ^ (h >> 31)) & (PROG_TAB - 1);
    while (prog_tab[slot].key && prog_tab[slot].key != h) slot = (slot + 1) & (PROG_TAB - 1);
    return slot;
}

static Prog *get_program(NvnProgram *np) {
    // (geometry / tessellation: none yet; a compute stage bound beside the graphics ones is not part of a draw)
    if (!(np->stage_mask & 1) || (np->stage_mask & 0x1Cu)) return NULL;
    const NxCode *vc = nx_code(&np->stages[0], STAGE_VERTEX);
    const NxCode *fc = (np->stage_mask & 2) ? nx_code(&np->stages[1], STAGE_FRAGMENT) : NULL;
    uint8_t attr[32], fout[8];
    gfx_kinds(attr, fout);
    uint64_t vk = nx_stage_key(vc, STAGE_VERTEX, attr), fk = fc ? nx_stage_key(fc, STAGE_FRAGMENT, fout) : 0;
    uint64_t h = prog_hash(vk, fk, fc);
    uint32_t slot = prog_slot(h);
    uint32_t gen = nx_shader_gen();
    if (prog_tab[slot].key && (prog_tab[slot].prog != &prog_missing || prog_tab[slot].gen == gen)) return prog_tab[slot].prog;
    prog_tab[slot].key = h;
    const NxProgram *vp = nx_program_find(vk), *fp = fc ? nx_program_find(fk) : NULL;
    if (vp && vp->st[0].stage != STAGE_VERTEX) vp = NULL;
    if (fp && fp->st[0].stage != STAGE_FRAGMENT) fp = NULL;
    if (!vp || (fc && !fp)) {
        static char tex[2048];
        static NxsTex xt[32];
        bool one_shot = !scanning && draw_must_wait();
        if (!vp) {
            int nxt = bound_textures_json(0, tex, sizeof tex, xt);
            NxMissStage vs = {vc, tex, "", cbuf_use(0)};
            nx_shader_miss_stage(vk, STAGE_VERTEX, &vs, attr, one_shot);
            NxXlateReq rq = {.code = vc, .stage = STAGE_VERTEX, .kinds = attr, .tex = xt, .ntex = nxt};
            vp = nx_shader_fallback(vk, &rq, one_shot);
        }
        if (fc && !fp) {
            int nxt = bound_textures_json(1, tex, sizeof tex, xt);
            NxMissStage fs = {fc, tex, "", cbuf_use(1)};
            nx_shader_miss_stage(fk, STAGE_FRAGMENT, &fs, fout, one_shot);
            NxXlateReq rq = {.code = fc, .stage = STAGE_FRAGMENT, .kinds = fout, .tex = xt, .ntex = nxt};
            fp = nx_shader_fallback(fk, &rq, one_shot);
        }
        if (scanning && (!vp || (fc && !fp))) {  // (the draw itself asks again)
            prog_tab[slot].prog = &prog_missing;
            prog_tab[slot].gen = gen - 1;
            return &prog_missing;
        }
        if (!vp || (fc && !fp)) {  // (not yet: skipped until a translation lands)
            prog_tab[slot].prog = &prog_missing;
            prog_tab[slot].gen = gen;
            return &prog_missing;
        }
    }
    Prog *p = prog_tab[slot].prog = make_program(h, vk, fk, vp, fp);
    run_job(compile_program, p);
    return p;
}

// ================================================================== fixed function
static MTLVertexFormat vertex_format(uint32_t f) {
    switch (f) {
    case 0x01: return MTLVertexFormatUCharNormalized;
    case 0x02: return MTLVertexFormatCharNormalized;
    case 0x03: return MTLVertexFormatUChar;
    case 0x04: return MTLVertexFormatChar;
    case 0x05: return MTLVertexFormatHalf;
    case 0x06: return MTLVertexFormatUShortNormalized;
    case 0x07: return MTLVertexFormatShortNormalized;
    case 0x08: return MTLVertexFormatUShort;
    case 0x09: return MTLVertexFormatShort;
    case 0x0A: return MTLVertexFormatFloat;
    case 0x0B: return MTLVertexFormatUInt;
    case 0x0C: return MTLVertexFormatInt;
    case 0x0D: return MTLVertexFormatUChar2Normalized;
    case 0x0E: return MTLVertexFormatChar2Normalized;
    case 0x0F: return MTLVertexFormatUChar2;
    case 0x10: return MTLVertexFormatChar2;
    case 0x11: return MTLVertexFormatHalf2;
    case 0x12: return MTLVertexFormatUShort2Normalized;
    case 0x13: return MTLVertexFormatShort2Normalized;
    case 0x14: return MTLVertexFormatUShort2;
    case 0x15: return MTLVertexFormatShort2;
    case 0x16: return MTLVertexFormatFloat2;
    case 0x17: return MTLVertexFormatUInt2;
    case 0x18: return MTLVertexFormatInt2;
    case 0x19: return MTLVertexFormatUChar3Normalized;
    case 0x1A: return MTLVertexFormatChar3Normalized;
    case 0x1B: return MTLVertexFormatUChar3;
    case 0x1C: return MTLVertexFormatChar3;
    case 0x1D: return MTLVertexFormatHalf3;
    case 0x1E: return MTLVertexFormatUShort3Normalized;
    case 0x1F: return MTLVertexFormatShort3Normalized;
    case 0x20: return MTLVertexFormatUShort3;
    case 0x21: return MTLVertexFormatShort3;
    case 0x22: return MTLVertexFormatFloat3;
    case 0x23: return MTLVertexFormatUInt3;
    case 0x24: return MTLVertexFormatInt3;
    case 0x25: return MTLVertexFormatUChar4Normalized;
    case 0x26: return MTLVertexFormatChar4Normalized;
    case 0x27: return MTLVertexFormatUChar4;
    case 0x28: return MTLVertexFormatChar4;
    case 0x29: return MTLVertexFormatHalf4;
    case 0x2A: return MTLVertexFormatUShort4Normalized;
    case 0x2B: return MTLVertexFormatShort4Normalized;
    case 0x2C: return MTLVertexFormatUShort4;
    case 0x2D: return MTLVertexFormatShort4;
    case 0x2E: return MTLVertexFormatFloat4;
    case 0x2F: return MTLVertexFormatUInt4;
    case 0x30: return MTLVertexFormatInt4;
    case 0x3D: return MTLVertexFormatUInt1010102Normalized;
    case 0x69: return MTLVertexFormatInt1010102Normalized;
    case 0x3F: return MTLVertexFormatFloatRG11B10;
    case 0x40: return MTLVertexFormatFloatRGB9E5;
    case 0x51: return MTLVertexFormatUChar;
    default: return MTLVertexFormatFloat4;
    }
}

static MTLBlendFactor blend_factor(uint8_t f) {
    switch (f) {
    case 1: return MTLBlendFactorZero;
    case 2: return MTLBlendFactorOne;
    case 3: return MTLBlendFactorSourceColor;
    case 4: return MTLBlendFactorOneMinusSourceColor;
    case 5: return MTLBlendFactorSourceAlpha;
    case 6: return MTLBlendFactorOneMinusSourceAlpha;
    case 7: return MTLBlendFactorDestinationAlpha;
    case 8: return MTLBlendFactorOneMinusDestinationAlpha;
    case 9: return MTLBlendFactorDestinationColor;
    case 10: return MTLBlendFactorOneMinusDestinationColor;
    case 11: return MTLBlendFactorSourceAlphaSaturated;
    case 0x10: return MTLBlendFactorSource1Color;
    case 0x11: return MTLBlendFactorOneMinusSource1Color;
    case 0x12: return MTLBlendFactorSource1Alpha;
    case 0x13: return MTLBlendFactorOneMinusSource1Alpha;
    case 0x61: return MTLBlendFactorBlendColor;
    case 0x62: return MTLBlendFactorOneMinusBlendColor;
    case 0x63: return MTLBlendFactorBlendAlpha;
    case 0x64: return MTLBlendFactorOneMinusBlendAlpha;
    default: return MTLBlendFactorOne;
    }
}
static MTLBlendOperation blend_op(uint8_t e) {
    switch (e) {
    case 2: return MTLBlendOperationSubtract;
    case 3: return MTLBlendOperationReverseSubtract;
    case 4: return MTLBlendOperationMin;
    case 5: return MTLBlendOperationMax;
    default: return MTLBlendOperationAdd;
    }
}
static MTLCompareFunction compare_fn(uint8_t f) {
    switch (f) {
    case 1: return MTLCompareFunctionNever;
    case 2: return MTLCompareFunctionLess;
    case 3: return MTLCompareFunctionEqual;
    case 4: return MTLCompareFunctionLessEqual;
    case 5: return MTLCompareFunctionGreater;
    case 6: return MTLCompareFunctionNotEqual;
    case 7: return MTLCompareFunctionGreaterEqual;
    default: return MTLCompareFunctionAlways;
    }
}
static MTLStencilOperation stencil_op(uint8_t o) {
    switch (o) {
    case 2: return MTLStencilOperationZero;
    case 3: return MTLStencilOperationReplace;
    case 4: return MTLStencilOperationIncrementClamp;
    case 5: return MTLStencilOperationDecrementClamp;
    case 6: return MTLStencilOperationInvert;
    case 7: return MTLStencilOperationIncrementWrap;
    case 8: return MTLStencilOperationDecrementWrap;
    default: return MTLStencilOperationKeep;
    }
}

// depth / stencil states by value. f: stencil fail, pass, depth fail (NVN ops), compare (NVN), read mask, write mask
#define DSS_TAB 1024
static struct { uint64_t key; id<MTLDepthStencilState> s; } dss_tab[DSS_TAB];
static id<MTLDepthStencilState> dss_get(bool dt, bool dw, MTLCompareFunction dop, bool sten, const uint32_t f0[6], const uint32_t f1[6]) {
    uint32_t k[16] = {dt, dw, (uint32_t)dop, sten};
    if (sten) { memcpy(k + 4, f0, 24); memcpy(k + 10, f1, 24); }
    uint64_t h = hmix(0xcbf29ce484222325ull, k, sizeof k);
    if (!h) h = 1;
    uint32_t slot = (uint32_t)h & (DSS_TAB - 1);
    for (int p = 0; p < DSS_TAB; p++, slot = (slot + 1) & (DSS_TAB - 1)) {
        if (dss_tab[slot].key == h) return dss_tab[slot].s;
        if (!dss_tab[slot].key) break;
    }
    MTLDepthStencilDescriptor *d = [[MTLDepthStencilDescriptor alloc] init];
    d.depthCompareFunction = dt ? dop : MTLCompareFunctionAlways;
    d.depthWriteEnabled = dt && dw;
    if (sten) {
        for (int f = 0; f < 2; f++) {
            const uint32_t *o = f ? f1 : f0;
            MTLStencilDescriptor *s = [[MTLStencilDescriptor alloc] init];
            s.stencilFailureOperation = stencil_op((uint8_t)o[0]);
            s.depthStencilPassOperation = stencil_op((uint8_t)o[1]);
            s.depthFailureOperation = stencil_op((uint8_t)o[2]);
            s.stencilCompareFunction = compare_fn((uint8_t)o[3]);
            s.readMask = o[4];
            s.writeMask = o[5];
            if (f) d.backFaceStencil = s; else d.frontFaceStencil = s;
            [s release];
        }
    }
    id<MTLDepthStencilState> s = [g_mtl.dev newDepthStencilStateWithDescriptor:d];
    [d release];
    dss_tab[slot].key = h;
    dss_tab[slot].s = s;
    return s;
}

// A vertex stream whose stride is not a multiple of 4 (Mario Kart 8 Deluxe: 2 bytes a vertex), which Metal can't fetch: its
// vertices copied out at the next multiple, kept while the guest's bytes stay the same (looked at once a frame).
static id<MTLBuffer> widened(uint64_t addr, uint64_t size, uint32_t stride) {
    static struct { uint64_t addr, size, hash, frame; uint32_t stride; id<MTLBuffer> buf; } tab[512];
    if (size > 16ull << 20) size = 16ull << 20;
    uint32_t w = (stride + 3) & ~3u, n = (uint32_t)(size / stride), at = (uint32_t)((addr * 0x9E3779B97F4A7C15ull) >> 55);
    if (!n) return nil;
    for (int p = 0; p < 7 && tab[at].buf && (tab[at].addr != addr || tab[at].size != size || tab[at].stride != stride); p++) at = (at + 1) & 511;
    bool mine = tab[at].buf && tab[at].addr == addr && tab[at].size == size && tab[at].stride == stride;
    uint64_t f = mtl_frame_counter() + 1;
    if (mine && tab[at].frame == f) return tab[at].buf;
    const uint8_t *src = GP(addr);
    uint64_t h = nx_hash(size, src, size);
    tab[at].frame = f;
    if (mine && tab[at].hash == h) return tab[at].buf;
    id<MTLBuffer> old = tab[at].buf;
    if (old) [mtl_cmd() addCompletedHandler:^(id<MTLCommandBuffer> cb) { (void)cb; [old release]; }];
    tab[at].buf = [g_mtl.dev newBufferWithLength:(uint64_t)n * w options:MTLResourceStorageModeShared];
    tab[at].addr = addr; tab[at].size = size; tab[at].stride = stride; tab[at].hash = h;
    uint8_t *dst = tab[at].buf.contents;
    for (uint32_t i = 0; i < n; i++) memcpy(dst + (uint64_t)i * w, src + (uint64_t)i * stride, stride);
    return tab[at].buf;
}

// ================================================================== graphics pipelines
typedef struct {
    Prog *prog;
    MTLPixelFormat color[8], depth, stencil;
    uint32_t ncolor, samples;
    uint32_t attr_fmt[32], attr_off[32], attr_bind[32];
    uint32_t attr_mask;
    uint32_t stride[17], divisor[17], used_streams;
    uint8_t blend[8][8];
    uint8_t blend_on, a2c, topo_class, depth_m1, flip_y, alpha_op;
    uint16_t fetch;         // own pixels: 4 bits for each of prog's own[], the colour target + 1
    uint32_t write_mask[8];
    float point_size;       // (points; 1 otherwise)
} PipeKey;
typedef struct { PipeKey k; id<MTLRenderPipelineState> pipe; _Atomic int state; _Atomic bool taken; bool noted, asked; } Pipe;
#define PIPE_TAB 32768  // (never full: a game learns thousands as it is played)
static struct { uint64_t key; Pipe *pipe; } pipe_tab[PIPE_TAB];
#define ZERO_STREAM 16

static uint64_t hash_words(uint64_t h, const void *p, size_t n) {
    const uint8_t *b = p;
    for (; n >= 8; n -= 8, b += 8) { uint64_t w; memcpy(&w, b, 8); h = (h ^ w) * 0x9E3779B97F4A7C15ull; h ^= h >> 29; }
    for (; n; n--, b++) { h = (h ^ *b) * 0x100000001B3ull; }
    return h ^ (h >> 32);
}

static void build_pipeline(void *arg) {
    Pipe *pp = arg;
    PipeKey *k = &pp->k;
    if (atomic_exchange(&pp->taken, true)) return;
    compile_program(k->prog);
    if (!await_built(&k->prog->state)) { atomic_store(&pp->state, 2); return; }
    MTLRenderPipelineDescriptor *d = [[MTLRenderPipelineDescriptor alloc] init];
    d.vertexFunction = program_vs(k->prog, k->depth_m1, k->flip_y, k->point_size);
    d.fragmentFunction = k->prog->fi ? program_fs(k->prog, k->alpha_op, k->fetch, k->color) : nil;
    MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
    for (int i = 0; i < 32; i++) {
        if (!(k->attr_mask & (1u << i))) continue;
        vd.attributes[i].format = (MTLVertexFormat)k->attr_fmt[i];
        vd.attributes[i].offset = k->attr_off[i];
        vd.attributes[i].bufferIndex = k->attr_bind[i] == ZERO_STREAM ? ZERO_SLOT : VB_TOP - k->attr_bind[i];
    }
    for (uint32_t s = 0; s < 17; s++) {
        if (!(k->used_streams & (1u << s))) continue;
        uint32_t idx = s == ZERO_STREAM ? ZERO_SLOT : VB_TOP - s;
        if (s == ZERO_STREAM || !k->stride[s]) {
            vd.layouts[idx].stepFunction = MTLVertexStepFunctionConstant;
            vd.layouts[idx].stepRate = 0;
            vd.layouts[idx].stride = 16;
            continue;
        }
        vd.layouts[idx].stride = k->stride[s];
        if (k->divisor[s]) { vd.layouts[idx].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[idx].stepRate = k->divisor[s]; }
        else vd.layouts[idx].stepFunction = MTLVertexStepFunctionPerVertex;
    }
    d.vertexDescriptor = vd;
    for (uint32_t i = 0; i < k->ncolor; i++) {
        MTLRenderPipelineColorAttachmentDescriptor *c = d.colorAttachments[i];
        c.pixelFormat = k->color[i];
        if (k->color[i] == MTLPixelFormatInvalid) continue;
        c.writeMask = write_mask(k->write_mask[i]);
        if ((k->blend_on >> i) & 1) {
            const uint8_t *b = k->blend[i];
            c.blendingEnabled = YES;
            c.sourceRGBBlendFactor = blend_factor(b[1]);
            c.destinationRGBBlendFactor = blend_factor(b[2]);
            c.sourceAlphaBlendFactor = blend_factor(b[3]);
            c.destinationAlphaBlendFactor = blend_factor(b[4]);
            c.rgbBlendOperation = blend_op(b[5]);
            c.alphaBlendOperation = blend_op(b[6]);
        }
    }
    d.depthAttachmentPixelFormat = k->depth;
    d.stencilAttachmentPixelFormat = k->stencil;
    d.rasterSampleCount = k->samples;
    d.alphaToCoverageEnabled = k->a2c;
    // (only points name their class: the translated vertex shaders all write a point size, which Metal refuses
    // with a line or triangle class)
    if (k->topo_class == 0) d.inputPrimitiveTopology = MTLPrimitiveTopologyClassPoint;
    NSError *err = nil;
    bool fns = d.vertexFunction && (!k->prog->fi || d.fragmentFunction);
    pp->pipe = fns ? [g_mtl.dev newRenderPipelineStateWithDescriptor:d error:&err] : nil;
    [d release];
    if (!pp->pipe) {
        static int n;
        redline("pipeline failed", "program %016llx", (unsigned long long)k->prog->key);
        if (n++ < 20) LOG("[mtl] pipeline for program %016llx failed: %s\n", (unsigned long long)k->prog->key,
                          err ? [[err localizedDescription] UTF8String] : "no vertex or fragment function");
    }
    atomic_fetch_add(&stat_compiles, 1);
    atomic_store(&pp->state, pp->pipe ? 1 : 2);
}

// ================================================================== feedback: a texture sampled while it is a target
// of the pass gets a snapshot (a copy made before the pass resumes), as the Vulkan backend does
static NvnTexture *feedback_tex[4];
static id<MTLTexture> feedback_view[4];
static int nfeedback;
// A snapshot stays good while its texture is not written: render target writes bump TexBackend.wgen (draws, clears),
// other writes to textures (copies, blits) bump snap_epoch. Draws sampling an unchanged attachment again reuse it
// without a copy - and without ending the pass (particles reading the depth buffer they are tested against).
// A draw reads the writes before it only after the game's barrier: until the next one the snapshot is as good (Zelda's
// decals write the normals they sample, hundreds a frame).
typedef struct { NvnTexture *key; id<MTLTexture> copy; uint64_t wgen, epoch, barrier; } Snap;
static uint64_t snap_epoch = 1, barrier_seq = 1;
static Snap snaps[16];
static int nsnaps;

static NvnTexture *shader_texture_object(int stage, const NxTexture *t) {
    int slot = t->cbuf == 2 ? ((int)t->offset * 4 - TEX_HANDLE_BASE) / 8 : -1;
    uint64_t h = (slot >= 0 && slot < 32) ? st.tex[stage][slot] : 0;
    uint32_t tic = h & 0xFFFFF;
    if (!h || !st.tpool || tic >= (uint32_t)st.tpool->count) return NULL;
    return ((NvnTexEntry *)st.tpool->entries)[tic].tex;
}
// Does the sampled view v of b include level lv / slice sl? (v not a view of b: assume it does)
static bool view_covers(id<MTLTexture> v, TexBackend *b, uint32_t lv, uint32_t sl) {
    if (!v || !b || v == b->tex || v.parentTexture != b->tex) return true;
    uint32_t l0 = (uint32_t)v.parentRelativeLevel, nl = (uint32_t)v.mipmapLevelCount;
    if (lv < l0 || lv >= l0 + nl) return false;
    if (b->base_type == MTLTextureType3D) return true;
    MTLTextureType t = v.textureType;
    uint32_t s0 = (uint32_t)v.parentRelativeSlice, ns = (uint32_t)v.arrayLength * (t == MTLTextureTypeCube || t == MTLTextureTypeCubeArray ? 6 : 1);
    return sl >= s0 && sl < s0 + ns;
}
// Is t, sampled through view v, a target of r at the level / slice it renders?
static bool is_attachment(NvnTexture *t, id<MTLTexture> v, const RtState *r) {
    uint32_t lv, sl;
    if (t == r->depth) {
        mtl_view(t, &r->dview, r->has_dview, true, TEXTYPE_2D, &lv, &sl);
        if (view_covers(v, t->backend, lv, sl)) return true;
    }
    for (int i = 0; i < r->ncolor; i++)
        if (t == r->color[i]) {
            mtl_view(t, &r->cview[i], r->has_cview[i], true, TEXTYPE_2D, &lv, &sl);
            if (view_covers(v, t->backend, lv, sl)) return true;
        }
    return false;
}
// The new targets are some of the open pass's, at the same indices and through the same views: the pass goes on (the
// game binds one of an MRT set's targets for a draw or two, then all of them again). Draws then write only the
// targets bound (write masks, depth / stencil tests off for a depth buffer not bound).
static bool rt_part_of_pass(void) {
    bool any = false;
    if (st.rt.ncolor > pass_rt.ncolor) return false;
    for (int i = 0; i < st.rt.ncolor; i++) {
        if (!st.rt.color[i]) continue;
        if (st.rt.color[i] != pass_rt.color[i] || st.rt.has_cview[i] != pass_rt.has_cview[i] ||
            (st.rt.has_cview[i] && memcmp(&st.rt.cview[i], &pass_rt.cview[i], sizeof st.rt.cview[i])))
            return false;
        any = true;
    }
    if (st.rt.depth) {
        if (st.rt.depth != pass_rt.depth || st.rt.has_dview != pass_rt.has_dview ||
            (st.rt.has_dview && memcmp(&st.rt.dview, &pass_rt.dview, sizeof st.rt.dview)))
            return false;
        any = true;
    }
    return any;
}

// Which of the program's own pixels (find_own_pixels) are targets bound now, drawn as they are read (PipeKey.fetch)
static uint16_t fetch_slots(Prog *pr) {
    uint16_t m = 0;
    if (!pr->nown || nvn_window_origin() == 0) return 0;
    for (int j = 0; j < pr->nown; j++) {
        const NxTexture *nt = &pr->fi->tex[pr->own[j].tex];
        NvnTexture *t = shader_texture_object(1, nt);
        int c = 0;
        while (c < st.rt.ncolor && c < 8 && st.rt.color[c] != t) c++;
        if (!t || c >= st.rt.ncolor || c >= 8 || !t->backend || ((TexBackend *)t->backend)->samples > 1) continue;
        const float *vp = st.viewport[0];
        if (vp[0] != 0 || vp[1] != 0 || vp[2] != t->width || vp[3] != t->height) continue;
        bool elsewhere = false;  // (read by another texture of the draw too: a snapshot serves both)
        const NxStage *infos[2] = {pr->vi, pr->fi};
        for (int sg = 0; sg < 2; sg++)
            for (int i = 0; i < infos[sg]->ntex; i++)
                elsewhere |= !(sg && i == pr->own[j].tex) && shader_texture_object(sg, &infos[sg]->tex[i]) == t;
        if (elsewhere) continue;
        NvnTexEntry *te = &((NvnTexEntry *)st.tpool->entries)[st.tex[1][((int)nt->offset * 4 - TEX_HANDLE_BASE) / 8] & 0xFFFFF];
        uint32_t lv, sl;
        id<MTLTexture> v = mtl_view(t, &te->view, te->has_view, false, nt->textype, NULL, NULL);
        id<MTLTexture> a = mtl_view(t, &st.rt.cview[c], st.rt.has_cview[c], true, TEXTYPE_2D, &lv, &sl);
        int n = a ? format_comps(a.pixelFormat) : 0;
        if (!v || !n || lv || v.parentRelativeLevel || v.pixelFormat != a.pixelFormat || v.textureType != MTLTextureType2D ||
            !view_covers(v, t->backend, lv, sl)) continue;
        MTLTextureSwizzleChannels z = v.swizzle;
        const MTLTextureSwizzle has[4] = {z.red, z.green, z.blue, z.alpha};
        bool plain = true;
        for (int i = 0; i < 4; i++)
            plain &= has[i] == MTLTextureSwizzleRed + i || (i >= n && has[i] == (i == 3 ? MTLTextureSwizzleOne : MTLTextureSwizzleZero));
        if (plain) m |= (uint16_t)((c + 1) << (4 * j));
    }
    return m;
}

static void resolve_feedback(Prog *pr) {
    nfeedback = 0;
    uint16_t fetch = fetch_slots(pr);
    const NxStage *infos[2] = {pr->vi, pr->fi};
    for (int sg = 0; sg < 2; sg++)
        for (int i = 0; i < (infos[sg] ? infos[sg]->ntex : 0); i++) {
            const NxTexture *nt = &infos[sg]->tex[i];
            NvnTexture *t = shader_texture_object(sg, nt);
            if (npend && t && t->backend) mtl_clear_flush(t->backend);  // (sampled: its pending clear runs first)
            if (!t) continue;
            storage_sync(t);
            if (ngather && t->backend && gather_has(((TexBackend *)t->backend)->tex)) { mtl_end_encoders(); st.rt_dirty = true; }
            if (pass_dumping() && t->width >= 960 && t->backend)
                LOG("[smp] frame %llu %p addr %llx+%llx fmt %#x %ux%u shared %d wseq %llu wgen %llu owned %d\n", (unsigned long long)mtl_frame_counter(), (void *)t,
                    (unsigned long long)t->addr, (unsigned long long)t->pool_offset, t->format, t->width, t->height, t->shared_storage,
                    (unsigned long long)((TexBackend *)t->backend)->wseq, (unsigned long long)((TexBackend *)t->backend)->wgen, ((TexBackend *)t->backend)->gpu_owned);
            bool attached = t == st.rt.depth || t == pass_rt.depth;
            for (int c = 0; c < 8 && !attached; c++) attached = t == st.rt.color[c] || t == pass_rt.color[c];
            if (!attached) continue;
            gather_ok = false;
            id<MTLTexture> v = nil;  // (the view it is sampled through: another level / layer than the one drawn is fine)
            {
                int slot = nt->cbuf == 2 ? ((int)nt->offset * 4 - TEX_HANDLE_BASE) / 8 : -1;
                uint32_t tic = (slot >= 0 && slot < 32 ? st.tex[sg][slot] : 0) & 0xFFFFF;
                NvnTexEntry *te = &((NvnTexEntry *)st.tpool->entries)[tic];
                v = mtl_view(t, &te->view, te->has_view, false, nt->textype, NULL, NULL);
            }
            if (!is_attachment(t, v, &st.rt)) {
                // (only a target of the pass going on with fewer targets: it ends instead, no copy)
                if (pass_open && !st.rt_dirty && is_attachment(t, v, &pass_rt)) st.rt_dirty = true;
                else stat_feedback_mips++;
                continue;
            }
            bool have = false, own = false;
            for (int j = 0; sg && j < pr->nown; j++) own |= pr->own[j].tex == i && (fetch >> (4 * j) & 15);
            for (int k = 0; k < nfeedback; k++) have |= feedback_tex[k] == t;
            if (have || nfeedback == 4) continue;
            if (own) {  // (the shader does not read the texture)
                feedback_tex[nfeedback] = t;
                feedback_view[nfeedback++] = mtl_dummy(TEXTYPE_2D);
                continue;
            }
            TexBackend *src = mtl_tex(t, true);
            Snap *s = NULL;
            for (int k = 0; k < nsnaps; k++) if (snaps[k].key == t) s = &snaps[k];
            if (!s) {
                static int rr;
                s = nsnaps < 16 ? &snaps[nsnaps++] : &snaps[rr++ & 15];
                s->key = t;
            }
            if (s->copy && (s->wgen == src->wgen || s->barrier == barrier_seq) && s->epoch == snap_epoch && s->copy.width == src->tex.width &&
                s->copy.height == src->tex.height && s->copy.pixelFormat == src->format) {  // (unchanged: reused)
                stat_feedback_reused++;
                feedback_tex[nfeedback] = t;
                feedback_view[nfeedback++] = s->copy;
                continue;
            }
            if (s->copy && (s->copy.width != src->tex.width || s->copy.height != src->tex.height || s->copy.pixelFormat != src->format ||
                            s->copy.sampleCount != src->tex.sampleCount)) {
                id<MTLTexture> old = s->copy;  // (a submission may still read it)
                [mtl_cmd() addCompletedHandler:^(id<MTLCommandBuffer> cb) { (void)cb; [old release]; }];
                s->copy = nil;
            }
            if (!s->copy) {
                MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:src->format width:src->tex.width
                                                                                            height:src->tex.height mipmapped:NO];
                d.storageMode = MTLStorageModePrivate;
                d.usage = MTLTextureUsageShaderRead;
                s->copy = [g_mtl.dev newTextureWithDescriptor:d];
            }
            stat_feedback++;
            if (pass_open) pass_end_why = "feedback";
            mtl_end_encoders();
            st.rt_dirty = true;
            id<MTLBlitCommandEncoder> b = mtl_blit();
            [b copyFromTexture:src->tex sourceSlice:0 sourceLevel:0 toTexture:s->copy destinationSlice:0 destinationLevel:0
                    sliceCount:1 levelCount:1];
            s->wgen = src->wgen;
            s->epoch = snap_epoch;
            s->barrier = barrier_seq;
            feedback_tex[nfeedback] = t;
            feedback_view[nfeedback++] = s->copy;
        }
}

// ================================================================== resource binding
#define DRV_SIZE 0x800
#define TEXBANK_SIZE 0x670  // (cbuf 2 up to the last separate sampler handle: vulkan/exec.c's layout)
#define IMG_HANDLE_BASE 0x120
#define SEPTEX_HANDLE_BASE 0x168
#define SEPSMP_HANDLE_BASE 0x568
typedef struct {
    int stage;
    uint32_t gx, gy, gz;
    bool have_drv, have_tex;
    uint32_t drv[DRV_SIZE / 4], tex[TEXBANK_SIZE / 4];
} Cbufs;

static const uint32_t *cbuf_drv(Cbufs *c) {  // cbuf 0: the storage buffer table (as nvn/vulkan/exec.c)
    if (c->have_drv) return c->drv;
    c->have_drv = true;
    uint32_t *drv = c->drv;
    memset(drv, 0, DRV_SIZE);
    int stage = c->stage;
    if (stage == 5) {
        drv[0x200 / 4] = c->gx; drv[0x204 / 4] = c->gy; drv[0x208 / 4] = c->gz;
        for (int i = 0; i < 16; i++) {
            uint32_t *u = &drv[(0x210 + 16 * i) / 4];
            u[0] = (uint32_t)st.ubuf[5][i].addr; u[1] = (uint32_t)(st.ubuf[5][i].addr >> 32); u[2] = (uint32_t)st.ubuf[5][i].size;
            uint32_t *e = &drv[(0x310 + 16 * i) / 4];
            e[0] = (uint32_t)st.sbuf[5][i].addr; e[1] = (uint32_t)(st.sbuf[5][i].addr >> 32); e[2] = (uint32_t)st.sbuf[5][i].size;
        }
        const NvnShaderStage *ss = st.program ? &st.program->stages[5] : NULL;
        if (ss && ss->native && ss->control) {
            // NVN2 compute: the program's own table from 0x80 - as many uniform buffers ({address, size}, 16 bytes) as
            // control +0xb1 says, then storage buffers (+0xb2), texture handles (+0xb3, 8 bytes), image handles (+0xb6),
            // each the slots from 0 (as nvn/vulkan/exec.c)
            const uint8_t *ct = ss->control;
            uint32_t o = 0x80;
            for (int i = 0; i < ct[0xb1] && i < 16 && o + 16 <= 0x200; i++, o += 16) {
                drv[o / 4] = (uint32_t)st.ubuf[5][i].addr; drv[o / 4 + 1] = (uint32_t)(st.ubuf[5][i].addr >> 32);
                drv[o / 4 + 2] = (uint32_t)st.ubuf[5][i].size;
            }
            for (int i = 0; i < ct[0xb2] && i < 16 && o + 16 <= 0x200; i++, o += 16) {
                drv[o / 4] = (uint32_t)st.sbuf[5][i].addr; drv[o / 4 + 1] = (uint32_t)(st.sbuf[5][i].addr >> 32);
                drv[o / 4 + 2] = (uint32_t)st.sbuf[5][i].size;
            }
            for (int i = 0; i < ct[0xb3] && i < 32 && o + 8 <= 0x200; i++, o += 8) {
                drv[o / 4] = (uint32_t)st.tex[5][i]; drv[o / 4 + 1] = (uint32_t)(st.tex[5][i] >> 32);
            }
            for (int i = 0; i < ct[0xb6] && i < 8 && o + 8 <= 0x200; i++, o += 8) {
                drv[o / 4] = (uint32_t)st.img[5][i]; drv[o / 4 + 1] = (uint32_t)(st.img[5][i] >> 32);
            }
        }
    } else {
        uint32_t base = 0x110 + 0x100 * (stage == 1 ? 4 : 0);
        for (int i = 0; i < 16; i++) {
            uint32_t *e = &drv[(base + 16 * i) / 4];
            e[0] = (uint32_t)st.sbuf[stage][i].addr;
            e[1] = (uint32_t)(st.sbuf[stage][i].addr >> 32);
            e[2] = (uint32_t)st.sbuf[stage][i].size;
        }
    }
    return drv;
}
static const uint32_t *cbuf_tex(Cbufs *c) {  // cbuf 2: the bound textures' handles
    if (c->have_tex) return c->tex;
    c->have_tex = true;
    memset(c->tex, 0, TEXBANK_SIZE);
    for (int s = 0; s < 32; s++) {
        uint64_t h = st.tex[c->stage][s];
        c->tex[(TEX_HANDLE_BASE + 8 * s) / 4] = (uint32_t)h;
        c->tex[(TEX_HANDLE_BASE + 8 * s) / 4 + 1] = (uint32_t)(h >> 32);
    }
    // (then, as vulkan/exec.c: the images, the separate textures, the separate samplers)
    memcpy(&c->tex[IMG_HANDLE_BASE / 4], st.img[c->stage], sizeof st.img[0]);
    memcpy(&c->tex[SEPTEX_HANDLE_BASE / 4], st.septex[c->stage], sizeof st.septex[0]);
    memcpy(&c->tex[SEPSMP_HANDLE_BASE / 4], st.sepsmp[c->stage], sizeof st.sepsmp[0]);
    return c->tex;
}
static uint32_t cbuf_word(Cbufs *c, int k, uint32_t off) {
    if (k == 0) return off + 4 <= DRV_SIZE ? cbuf_drv(c)[off / 4] : 0;
    if (k == 2) return off + 4 <= TEXBANK_SIZE ? cbuf_tex(c)[off / 4] : 0;
    if (k == 1) {
        NvnShaderStage *ss_ = &st.program->stages[c->stage];
        return off + 4 <= ss_->const_size ? *(const uint32_t *)GP(ss_->code_addr + ss_->const_offset + off) : 0;
    }
    Range r = k >= 3 && k < 21 ? st.ubuf[c->stage][k - 3] : (Range){0, 0};
    if (r.addr && off + 4 <= r.size && (g_fc_on | g_fc_replay)) fc_mem(r.addr + off, 4);
    return r.addr && off + 4 <= r.size ? *(const uint32_t *)GP(r.addr + off) : 0;
}

// ---- uniform buffers in place
// NVN's GPU reads a uniform buffer when the draw runs. Ours does too, in guest memory (no-copy buffers) - except where
// an inline UpdateUniformBuffer of the same submission writes it: those writes are done by the CPU while encoding
// (exec_list), so draws on either side of one must see their own copy. The submission's update ranges are collected
// before it is encoded (ub_scan); an update to a range an earlier submission still on the GPU reads in place waits
// for it (ub_inflight: host pages -> the last submission that bound them in place). NX_UBO_COPY=1: always copy.
#define UB_PAGE_SHIFT 12
#define UB_INFLIGHT 32768
static struct { uint64_t page, seq; } ub_inflight[UB_INFLIGHT];
typedef struct { uint64_t lo, hi; } UbRange;
static UbRange *ub_upd;  // (sorted and merged by ub_begin)
static int ub_nupd, ub_cap_upd;
static bool ub_all_copy;  // (too many updates to look through, or NX_UBO_COPY)

static void ub_scan(uint64_t p, int depth) {
    for (int guard = 0; guard < 10000000; guard++) {
        CmdRec *r = (CmdRec *)GP(p);
        if (r->op == CMD_END) return;
        if (r->op == CMD_JUMP) { p = r->x[0]; continue; }
        if (r->op == CMD_CALL) {
            const uint64_t *h = (const uint64_t *)r->extra;
            for (uint64_t i = 0; i < r->x[0] && depth < 8; i++) ub_scan(h[i], depth + 1);
        } else if (r->op == CMD_UPDATE_UNIFORM_BUFFER) {
            if (ub_nupd == ub_cap_upd) {
                ub_cap_upd = ub_cap_upd ? ub_cap_upd * 2 : 256;
                ub_upd = realloc(ub_upd, ub_cap_upd * sizeof *ub_upd);
            }
            uint64_t a = r->x[0] + r->x[2];
            stat_ub_updates++;
            ub_upd[ub_nupd].lo = a;
            ub_upd[ub_nupd++].hi = a + r->x[3];
        }
        p += r->size;
    }
}
static bool ub_updated(uint64_t lo, uint64_t hi) {
    if (ub_all_copy) return true;
    int a = 0, b = ub_nupd;
    while (a < b) { int m = (a + b) / 2; if (ub_upd[m].hi <= lo) a = m + 1; else b = m; }
    return a < ub_nupd && ub_upd[a].lo < hi;
}
static int ub_cmp(const void *a, const void *b) {
    uint64_t x = ((const UbRange *)a)->lo, y = ((const UbRange *)b)->lo;
    return x < y ? -1 : x > y;
}
static uint32_t ub_slot(uint64_t page) { return (uint32_t)((page * 0x9E3779B97F4A7C15ull) >> 49) & (UB_INFLIGHT - 1); }
static void ub_note_inplace(uint64_t lo, uint64_t hi, uint64_t seq) {
    uint64_t done = mtl_completed_seq();
    for (uint64_t pg = lo >> UB_PAGE_SHIFT; pg <= (hi - 1) >> UB_PAGE_SHIFT; pg++) {
        uint32_t i = ub_slot(pg);
        for (int n = 0; n < UB_INFLIGHT; n++, i = (i + 1) & (UB_INFLIGHT - 1)) {
            // (an empty slot, this page, or one whose submission is done: dropped from the chain is harmless, as
            // lookups go on past done entries - only empty slots end a chain)
            if (!ub_inflight[i].page || ub_inflight[i].page == pg + 1 || ub_inflight[i].seq <= done) {
                ub_inflight[i].page = pg + 1;
                ub_inflight[i].seq = seq;
                break;
            }
        }
    }
}
static uint64_t ub_inflight_seq(uint64_t lo, uint64_t hi) {  // the last submission reading [lo, hi) in place
    uint64_t done = mtl_completed_seq(), seq = 0;
    for (uint64_t pg = lo >> UB_PAGE_SHIFT; pg <= (hi - 1) >> UB_PAGE_SHIFT; pg++)
        for (uint32_t i = ub_slot(pg), n = 0; n < UB_INFLIGHT && ub_inflight[i].page; n++, i = (i + 1) & (UB_INFLIGHT - 1))
            if (ub_inflight[i].page == pg + 1 && ub_inflight[i].seq > done && ub_inflight[i].seq > seq) seq = ub_inflight[i].seq;
    return seq;
}
// Before a submission is encoded: its update ranges, and a wait for earlier submissions reading them in place
static void ub_begin(uint64_t handle) {
    static int copy_always = -1;
    if (copy_always < 0) copy_always = getenv("NX_UBO_COPY") != NULL || nvn_early_fences();
    ub_nupd = 0;
    ub_all_copy = copy_always;
    if (ub_all_copy) return;
    ub_scan(handle, 0);
    if (ub_nupd) qsort(ub_upd, ub_nupd, sizeof *ub_upd, ub_cmp);
    int n = 0;
    for (int i = 0; i < ub_nupd; i++) {
        if (n && ub_upd[i].lo <= ub_upd[n - 1].hi) { if (ub_upd[i].hi > ub_upd[n - 1].hi) ub_upd[n - 1].hi = ub_upd[i].hi; }
        else ub_upd[n++] = ub_upd[i];
    }
    ub_nupd = n;
    uint64_t wait = 0;
    for (int i = 0; i < ub_nupd; i++) {
        uint64_t q = ub_inflight_seq(ub_upd[i].lo, ub_upd[i].hi);
        if (q > wait) wait = q;
    }
    if (wait) { stat_ub_waits++; mtl_submit(); mtl_wait_seq(wait); }
}

// a constant buffer's contents for this draw: in guest memory where it can be (above), else a copy padded with zeros
// to 256 bytes. read: the stage reads nothing past it (BotW updates 64 bytes of a 64 KB block 220 times a frame)
static MtlSpan cbuf_span(Cbufs *c, int k, uint32_t read) {
    static const uint8_t zeros[256];
    if (k == 0 || k == 2) {  // (made up here: one copy for draws in a row with the same contents)
        static struct { uint64_t seq; MtlSpan span; uint32_t n, data[DRV_SIZE / 4]; } last[6][2];
        const uint32_t *p = k == 0 ? cbuf_drv(c) : cbuf_tex(c);
        uint32_t n = MIN(read, k == 0 ? DRV_SIZE : TEXBANK_SIZE);
        __typeof__(last[0][0]) *l = &last[c->stage < 6 ? c->stage : 5][k == 2];
        uint64_t seq = mtl_pending_seq();
        if (l->seq == seq && l->n >= n && !memcmp(l->data, p, n)) return l->span;
        l->seq = seq;
        l->n = n;
        memcpy(l->data, p, n);
        return l->span = mtl_transient_copy(p, n, 256);
    }
    const uint8_t *p = NULL;
    uint64_t addr = 0, size = 0;
    if (k == 1) {
        NvnShaderStage *ss_ = &st.program->stages[c->stage];
        addr = ss_->code_addr + ss_->const_offset;
        size = ss_->const_size;
    } else {
        Range r = k >= 3 && k < 21 ? st.ubuf[c->stage][k - 3] : (Range){0, 0};
        addr = r.addr;
        size = r.size > 0x10000 ? 0x10000 : r.size;
    }
    if (!addr || !size) return mtl_transient_copy(zeros, 256, 256);
    if (k >= 3 && addr % 256 == 0 && size >= 256 && (!ub_updated(addr, addr + MIN(read, size)) || (ub_all_copy && gpu_writing(addr, MIN(read, size))))) {
        // (64 KB reachable from the offset: the translated code declares every constant buffer that long)
        uint64_t off = 0;
        id<MTLBuffer> b = mtl_guest_buffer(addr, 0x10000, &off);
        if (b) {
            ub_note_inplace(addr, addr + size, mtl_pending_seq());
            stat_ub_inplace++;
            return (MtlSpan){b, off, NULL};
        }
    }
    size = MIN(read, size);
    if (k >= 3) { stat_ub_copied++; stat_ub_copied_bytes += size; }
    if (size < 256) {
        MtlSpan s = mtl_transient(256, 256);
        if (g_fc_on | g_fc_replay) fc_mem(addr, size);
        p = (const uint8_t *)GP(addr);
        memcpy(s.ptr, p, size);
        memset((uint8_t *)s.ptr + size, 0, 256 - size);
        return s;
    }
    return guest_copy(addr, (size + 15) & ~15ull);
}

// a storage buffer from its constant buffer's {address, size}: in place in guest memory (from the 256-aligned base the
// translated code addresses it from); out of reach: a zeroed scratch buffer
static id<MTLBuffer> sbuf_get(Cbufs *c, const NxSbuf *s, uint64_t *off) {
    uint32_t o = s->cb_offset * 4u;
    uint64_t addr = cbuf_word(c, s->cb_slot, o) | (uint64_t)cbuf_word(c, s->cb_slot, o + 4) << 32;
    uint64_t size = cbuf_word(c, s->cb_slot, o + 8);
    uint64_t base = addr & ~255ull, len = addr + size - base;
    if (len < 256) len = 256;
    id<MTLBuffer> b = !addr ? nil : s->write ? mtl_guest_buffer(base, len, off) : mtl_guest_read(base, len, off);
    if (b && s->write) gpu_wrote(addr, size);
    if (b) return b;
    if (addr && size) {
        redline("storage buffer out of the GPU's reach (reads zero)", "%llx + %llu", (unsigned long long)addr, (unsigned long long)size);
        static int nlog;
        if (nlog++ < 16) LOG("[mtl] storage buffer %llx + %llu out of the GPU's reach: reads zero, stores dropped\n",
                             (unsigned long long)addr, (unsigned long long)size);
    }
    static id<MTLBuffer> zbuf;
    if (!zbuf) zbuf = [g_mtl.dev newBufferWithLength:65536 options:MTLResourceStorageModePrivate];
    *off = 0;
    return zbuf;
}

static uint32_t tex_packed_id(Cbufs *c, const NxTexture *t, int e) {  // (as vulkan/exec.c's: the pak v4 records)
    if (t->handle_type == 4) return (uint32_t)e | (uint32_t)e << 20;  // (an array over the texture pool)
    uint32_t h = cbuf_word(c, t->cbuf, t->offset * 4u + ((uint32_t)e << t->size_shift)) << t->shift;
    if (t->handle_type == 0) return h;
    return h | cbuf_word(c, t->samp_cbuf, t->samp_offset * 4u) << t->samp_shift;
}

static float tex_sc[2][64][2];
static void texture_info(Cbufs *c, const NxTexture *t, int e, id<MTLTexture> *tex, id<MTLSamplerState> *smp, float sc[2]) {
    uint32_t id_ = tex_packed_id(c, t, e);
    uint32_t tic = id_ & 0xFFFFF, tsc = id_ >> 20;
    *tex = nil;
    *smp = nil;
    sc[0] = sc[1] = 1;
    if (id_ && st.tpool && tic < (uint32_t)st.tpool->count) {
        NvnTexEntry *te = &((NvnTexEntry *)st.tpool->entries)[tic];
        if (te->tex) {
            *tex = mtl_view(te->tex, &te->view, te->has_view, false, t->textype, NULL, NULL);
            renderer_texture_scale(te->tex, &sc[0], &sc[1]);
            for (int k = 0; k < nfeedback; k++)
                if (te->tex == feedback_tex[k] && t->textype == TEXTYPE_2D) *tex = feedback_view[k];
        }
    }
    if (id_ && st.spool && tsc < (uint32_t)st.spool->count) *smp = mtl_sampler(&((NvnSamplerDesc *)st.spool->entries)[tsc]);
    if (!*tex) *tex = mtl_dummy(t->textype);
    if (!*smp) *smp = mtl_default_sampler(true);
}

// Ryujinx's support buffer (as nvn/vulkan/exec.c SupportBuf: the layout the translated code reads)
typedef struct {
    int32_t alpha_test[4];
    int32_t is_bgra[8][4];
    float viewport_inverse[4];
    float viewport_size[4];
    int32_t frag_scale_count[4];
    float render_scale[73][4];
    int32_t tfe_offset[4];
    int32_t tfe_vertex_count[4];
    float nx_frag[4];
    float nx_mirror[4];
    float nx_tint[8];
} SupportBuf;
_Static_assert(sizeof(SupportBuf) == 1456, "Ryujinx support buffer layout");

static void support_fill(SupportBuf *b, const NxStage *vi, const NxStage *fi, const float frag[4]) {
    memset(b, 0, sizeof *b);
    int nf = fi ? (fi->ntex < 64 ? fi->ntex : 64) : 0, nv = vi ? (vi->ntex < 64 ? vi->ntex : 64) : 0;
    for (int i = 0; i < 73; i++) b->render_scale[i][0] = 1;
    for (int i = 0; i < nf && 1 + i < 73; i++) b->render_scale[1 + i][0] = tex_sc[1][i][0];
    for (int i = 0; i < nv && 1 + nf + i < 73; i++) b->render_scale[1 + nf + i][0] = tex_sc[0][i][0];
    b->frag_scale_count[0] = nf;
    b->viewport_size[0] = (float)pass_w; b->viewport_size[1] = (float)pass_h; b->viewport_size[2] = 1;
    b->viewport_inverse[0] = pass_w ? 2.0f / pass_w : 0; b->viewport_inverse[1] = pass_h ? 2.0f / pass_h : 0;
    b->nx_frag[0] = frag ? frag[0] : 1; b->nx_frag[1] = frag ? frag[1] : 1; b->nx_frag[2] = frag ? frag[2] : 0; b->nx_frag[3] = frag ? frag[3] : 0;
    b->nx_mirror[1] = 1.0f;
}

// The resources of one stage (0 vertex, 1 fragment, 5 compute) at their Metal slots
typedef struct { id<MTLRenderCommandEncoder> r; id<MTLComputeCommandEncoder> c; int which; } Binder;  // which: 0 vs, 1 fs, 2 cs
// (render stages skip what the encoder has bound already: ss)
static inline void bind_buf(Binder *b, id<MTLBuffer> buf, uint64_t off, uint32_t slot) {
    if (b->which < 2 && slot < 31) {
        if (ss.buf[b->which][slot] == buf && ss.bo[b->which][slot] == off) return;
        ss.buf[b->which][slot] = buf;
        ss.bo[b->which][slot] = off;
        if (b->which == 0) { ss.vb[slot] = nil; }  // (shared with the vertex streams' filter)
    }
    if (b->which == 0) [b->r setVertexBuffer:buf offset:off atIndex:slot];
    else if (b->which == 1) [b->r setFragmentBuffer:buf offset:off atIndex:slot];
    else [b->c setBuffer:buf offset:off atIndex:slot];
}
static inline void bind_bytes(Binder *b, const void *p, uint32_t n, uint32_t slot) {
    if (b->which < 2 && slot < 31) ss.buf[b->which][slot] = nil;
    if (b->which == 0) [b->r setVertexBytes:p length:n atIndex:slot];
    else if (b->which == 1) [b->r setFragmentBytes:p length:n atIndex:slot];
    else [b->c setBytes:p length:n atIndex:slot];
}
static inline void bind_tex(Binder *b, id<MTLTexture> t, uint32_t slot) {
    if (b->which < 2 && slot < 64) {
        if (ss.tex[b->which][slot] == t) return;
        ss.tex[b->which][slot] = t;
    }
    if (b->which == 0) [b->r setVertexTexture:t atIndex:slot];
    else if (b->which == 1) [b->r setFragmentTexture:t atIndex:slot];
    else [b->c setTexture:t atIndex:slot];
}
static inline void bind_smp(Binder *b, id<MTLSamplerState> s, uint32_t slot) {
    if (b->which < 2 && slot < 16) {
        if (ss.smp[b->which][slot] == s) return;
        ss.smp[b->which][slot] = s;
    }
    if (b->which == 0) [b->r setVertexSamplerState:s atIndex:slot];
    else if (b->which == 1) [b->r setFragmentSamplerState:s atIndex:slot];
    else [b->c setSamplerState:s atIndex:slot];
}

static id<MTLTexture> dummy_texel_buffer(void) {
    static id<MTLTexture> t;
    if (!t) {
        MTLTextureDescriptor *d = [MTLTextureDescriptor textureBufferDescriptorWithPixelFormat:MTLPixelFormatR32Uint width:1024
                                                                               resourceOptions:MTLResourceStorageModePrivate
                                                                                         usage:MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite];
        t = [g_mtl.dev newTextureWithDescriptor:d];
        LOG("[mtl] a shader uses a texel buffer: not supported yet, reads zero\n");
    }
    return t;
}

// textures first (their scales go into the support buffer): resolved into tex_sc[sg]
static void stage_textures(Cbufs *c, const NxStage *si, Binder *b) {
    int sg = c->stage == 1 ? 1 : 0;
    for (int i = 0; si && i < si->ntex && i < 64; i++) {
        const NxTexture *t = &si->tex[i];
        bool buffer = (t->type & 0xFF) == RYU_TEX_BUFFER;
        for (int e = 0; e < t->array; e++) {
            id<MTLTexture> tex;
            id<MTLSamplerState> smp;
            float sc[2];
            if (buffer) { bind_tex(b, dummy_texel_buffer(), t->binding + e); continue; }
            texture_info(c, t, e, &tex, &smp, sc);
            if (!e) { tex_sc[sg][i][0] = sc[0]; tex_sc[sg][i][1] = sc[1]; }
            if (t->is_image) {
                redline("storage image not supported (dummy bound)", "binding %d", t->binding + e);
                static int nlog;
                if (nlog++ < 4) LOG("[mtl] a shader uses a storage image: not supported yet\n");
                bind_tex(b, mtl_dummy(t->textype), t->binding + e);
                continue;
            }
            if ((t->type & 0xFF) == 0) { bind_smp(b, smp, t->binding + e); continue; }  // (a separate sampler)
            bind_tex(b, tex, t->binding + e);
            if (!t->separate) bind_smp(b, smp, t->binding + e);
        }
    }
}

static void stage_buffers(Cbufs *c, const NxStage *si, Binder *b, const SupportBuf *sup) {
    if (!si) return;
    if (si->uses_support) {
        static SupportBuf last[2];  // (what the encoder's stage has at slot 0, while ss.buf marks it kCFNull)
        if (b->which == 2 || ss.buf[b->which][0] != (id)kCFNull || memcmp(&last[b->which], sup, sizeof *sup)) {
            bind_bytes(b, sup, sizeof *sup, 0);
            if (b->which < 2) { last[b->which] = *sup; ss.buf[b->which][0] = (id)kCFNull; }
        }
    }
    for (int i = 0; i < si->ncbuf; i++) {
        MtlSpan s = cbuf_span(c, si->cbuf[i].slot, si->cbuf[i].size);
        bind_buf(b, s.buf, s.off, si->cbuf[i].binding);
    }
    for (int i = 0; i < si->nsbuf; i++) {
        uint64_t off = 0;
        id<MTLBuffer> buf = sbuf_get(c, &si->sbuf[i], &off);
        bind_buf(b, buf, off, si->sbuf[i].binding);
    }
}

// ================================================================== compute
typedef struct { Prog p; id<MTLComputePipelineState> pipe; } CsProg;
static void build_compute(void *arg) {
    CsProg *cp = arg;
    if (atomic_exchange(&cp->p.taken, true)) return;
    id<MTLLibrary> lib = program_library(cp->p.vi);
    id<MTLFunction> f = lib ? [lib newFunctionWithName:@"cs_main"] : nil;
    NSError *err = nil;
    cp->pipe = f ? [g_mtl.dev newComputePipelineStateWithFunction:f error:&err] : nil;
    if (!cp->pipe) redline("compute pipeline failed", "%s", err ? [[err localizedDescription] UTF8String] : "no function");
    if (!cp->pipe) LOG("[compute] pipeline failed: %s\n", err ? [[err localizedDescription] UTF8String] : "no function");
    [f release];
    cp->p.lib = lib;
    atomic_fetch_add(&stat_compiles, 1);
    atomic_store(&cp->p.state, cp->pipe ? 1 : 2);
}

static struct { uint64_t key; CsProg *cp; } g_cs_tab[1024];
static int g_cs_n;
static CsProg cs_missing = {.p.state = 2};

static CsProg *cs_add(uint64_t key, const NxProgram *pp) {  // (NULL: the table is full)
    if (g_cs_n == 1024) return NULL;
    CsProg *cp = calloc(1, sizeof *cp);
    cp->p.np = pp;
    cp->p.vi = &pp->st[0];
    g_cs_tab[g_cs_n].key = key;
    g_cs_tab[g_cs_n++].cp = cp;
    return cp;
}
static void ahead_note(const PipeKey *k, uint64_t cs);

static CsProg *compute_program(NvnProgram *np) {
    NvnShaderStage *ss_ = &np->stages[5];
    if (!ss_->code_addr) return NULL;
    const NxCode *code = nx_code(ss_, STAGE_COMPUTE);
    uint64_t key = code->hash ? code->hash : 1;
    for (int i = 0; i < g_cs_n; i++) if (g_cs_tab[i].key == key) return g_cs_tab[i].cp;
    const NxProgram *pp = nx_program_find(key);
    CsProg *cp = &cs_missing;
    if (!pp) {
        uint32_t local[3], shared = nvn_cs_layout(ss_, local);
        static char tex[2048];
        static NxsTex xt[32];
        int nxt = bound_textures_json(5, tex, sizeof tex, xt);
        NxMissStage cs = {code, tex, "", cbuf_use(5)};
        nx_shader_miss_cs(key, &cs, local, shared);
        // (waited for: a skipped dispatch leaves what it computes unwritten for good)
        NxXlateReq rq = {.code = code, .stage = STAGE_COMPUTE, .tex = xt, .ntex = nxt, .local = {local[0], local[1], local[2]}, .shared = shared};
        pp = nx_shader_fallback(key, &rq, true);
    }
    if (pp && (cp = cs_add(key, pp))) {
        ahead_note(NULL, key);
        run_job(build_compute, cp);
    } else if (g_cs_n < 1024) {
        g_cs_tab[g_cs_n].key = key;
        g_cs_tab[g_cs_n++].cp = cp;
    }
    return cp;
}

static void dispatch_compute(uint32_t gx, uint32_t gy, uint32_t gz) {
    if (!st.program || !gx || !gy || !gz) return;
    CsProg *cp = compute_program(st.program);
    if (cp && atomic_load(&cp->p.state) == 0) { build_compute(cp); await_build(&cp->p.state); }  // (a compute pass may run once and never again: see the Vulkan backend's dispatch)
    if (!cp || atomic_load(&cp->p.state) != 1) { SKIP_DRAW("compute program missing or failed"); return; }
    const NxStage *si = cp->p.vi;
    Cbufs cbs = {.stage = 5, .gx = gx, .gy = gy, .gz = gz};
    nfeedback = 0;
    for (int i = 0; i < si->ntex; i++) {
        NvnTexture *t = shader_texture_object(5, &si->tex[i]);
        if (npend && t && t->backend) mtl_clear_flush(t->backend);
        storage_sync(t);
    }
    id<MTLComputeCommandEncoder> e = compute_enc();
    st.rt_dirty = true;  // (the pass is ended: it begins again at the next draw)
    [e setComputePipelineState:cp->pipe];
    Binder b = {.c = e, .which = 2};
    stage_textures(&cbs, si, &b);
    SupportBuf sup;
    support_fill(&sup, si, NULL, NULL);
    stage_buffers(&cbs, si, &b, &sup);
    const uint32_t *l = cp->p.np->local;
    [e dispatchThreadgroups:MTLSizeMake(gx, gy, gz) threadsPerThreadgroup:MTLSizeMake(l[0], l[1], l[2])];
    stat_dispatches++;
}

// ================================================================== draws
static bool draw_must_wait(void) {
    if (g_fc_replay) return true;  // (a replay draws everything: nothing is skipped for being built)
    uint64_t now = renderer_present_count() + 1;
    for (int i = 0; i < st.rt.ncolor; i++)
        if (st.rt.color[i] && !rt_every_frame(st.rt.color[i], now)) return true;
    return st.rt.depth && !rt_every_frame(st.rt.depth, now);
}

// Quads / fans / polygons as a 32-bit triangle index list
static uint32_t *expand_indices(uint32_t mode, uint32_t count, const void *indices, int itype, uint32_t first, uint32_t *out_count) {
    uint32_t tris = mode == 7 ? count / 4 * 2 : count >= 3 ? count - 2 : 0;
    uint32_t *out = malloc(tris * 3 * 4 + 4);
    uint32_t n = 0;
#define IDX(i) (indices ? (itype == 0 ? ((const uint8_t *)indices)[i] : itype == 1 ? ((const uint16_t *)indices)[i] : ((const uint32_t *)indices)[i]) : first + (i))
    if (mode == 7) {
        for (uint32_t q = 0; q + 3 < count; q += 4) {
            out[n++] = IDX(q); out[n++] = IDX(q + 1); out[n++] = IDX(q + 2);
            out[n++] = IDX(q); out[n++] = IDX(q + 2); out[n++] = IDX(q + 3);
        }
    } else {
        for (uint32_t i = 1; i + 1 < count; i++) { out[n++] = IDX(0); out[n++] = IDX(i); out[n++] = IDX(i + 1); }
    }
#undef IDX
    *out_count = n;
    return out;
}

static bool topology(uint32_t mode, MTLPrimitiveType *t, uint8_t *cls) {
    switch (mode) {
    case 0: *t = MTLPrimitiveTypePoint; *cls = 0; return true;
    case 1: *t = MTLPrimitiveTypeLine; *cls = 1; return true;
    case 3: *t = MTLPrimitiveTypeLineStrip; *cls = 1; return true;
    case 4: *t = MTLPrimitiveTypeTriangle; *cls = 2; return true;
    case 5: *t = MTLPrimitiveTypeTriangleStrip; *cls = 2; return true;
    default: *t = MTLPrimitiveTypeTriangle; *cls = 2; return false;
    }
}


// ================================================================== the frame's tables (../capture.h)
// For F10's capture and `nx.py frame`: draws.tsv, a row per draw (drawn or skipped and why, program, state, textures);
// passes.tsv, a row per pass; passes/pass_<n>_c<i>.bmp, each colour target as its pass left it; --dump <draw>:
// draw_<n>/ with that draw's inputs (buffers, textures, the targets before and after).
static Prog *fc_cur_prog;
static PipeKey fc_cur_key;
static bool fc_have_key;

static void tex_name(char *o, size_t n, NvnTexture *t) {
    if (!t) { snprintf(o, n, "-"); return; }
    snprintf(o, n, "%08x:%ux%u:%#x", fc_tex_name(t), t->width, t->height, t->format);
}
static void stage_keys(uint64_t *vk, uint64_t *fk) {
    *vk = *fk = 0;
    NvnProgram *np = st.program;
    if (!np || !(np->stage_mask & 1) || (np->stage_mask & 0x1Cu)) return;
    uint8_t attr[32], fout[8];
    gfx_kinds(attr, fout);
    *vk = nx_stage_key(nx_code(&np->stages[0], STAGE_VERTEX), STAGE_VERTEX, attr);
    if (np->stage_mask & 2) *fk = nx_stage_key(nx_code(&np->stages[1], STAGE_FRAGMENT), STAGE_FRAGMENT, fout);
}
// a stage's textures as the draw binds them: b<binding>=<texture>[/s<sampler>], or the bound handles without a program
static int stage_tex_list(int sg, char *o, size_t cap) {
    size_t n = 0;
    o[0] = 0;
    const NxStage *si = fc_cur_prog ? (sg ? fc_cur_prog->fi : fc_cur_prog->vi) : NULL;
    if (si) {
        Cbufs c = {.stage = sg};
        for (int i = 0; i < si->ntex && n + 80 < cap; i++) {
            const NxTexture *t = &si->tex[i];
            uint32_t id_ = tex_packed_id(&c, t, 0), tic = id_ & 0xFFFFF, tsc = id_ >> 20;
            NvnTexture *tx = id_ && st.tpool && tic < (uint32_t)st.tpool->count ? ((NvnTexEntry *)st.tpool->entries)[tic].tex : NULL;
            char nm[64];
            tex_name(nm, sizeof nm, tx);
            n += (size_t)snprintf(o + n, cap - n, "%sb%u=%s/s%u", n ? " " : "", t->binding, nm, tsc);
        }
    } else {
        for (int sl = 0; sl < 32 && n + 40 < cap; sl++)
            if (st.tex[sg][sl]) n += (size_t)snprintf(o + n, cap - n, "%sh%d=%llx", n ? " " : "", sl, (unsigned long long)st.tex[sg][sl]);
    }
    if (!n) snprintf(o, cap, "-");
    return (int)n;
}
static void draw_row(CmdRec *r, bool indexed) {
    char rt[600], ds[64], blend[400], vt[2048], ft[2048];
    size_t n = 0;
    for (int i = 0; i < st.rt.ncolor && n + 64 < sizeof rt; i++) {
        char nm[64];
        tex_name(nm, sizeof nm, st.rt.color[i]);
        n += (size_t)snprintf(rt + n, sizeof rt - n, "%sc%d=%s", n ? " " : "", i, nm);
    }
    if (!n) snprintf(rt, sizeof rt, "-");
    tex_name(ds, sizeof ds, st.rt.depth);
    n = 0;
    blend[0] = 0;
    if (fc_have_key)
        for (int i = 0; i < 8; i++)
            if ((fc_cur_key.blend_on >> i) & 1) {
                const uint8_t *b = fc_cur_key.blend[i];
                n += (size_t)snprintf(blend + n, sizeof blend - n, "%s%d:%x/%x/%x,%x/%x/%x", n ? " " : "", i, b[1], b[2], b[5], b[3], b[4], b[6]);
            }
    if (!n) snprintf(blend, sizeof blend, "-");
    char wm[80] = "-";
    if (fc_have_key) {
        n = 0;
        for (uint32_t i = 0; i < fc_cur_key.ncolor && i < 8; i++) n += (size_t)snprintf(wm + n, sizeof wm - n, "%x", fc_cur_key.write_mask[i]);
    }
    stage_tex_list(0, vt, sizeof vt);
    stage_tex_list(1, ft, sizeof ft);
    uint64_t vk, fk;
    stage_keys(&vk, &fk);
    uint32_t count = (uint32_t)r->x[2], inst = (uint32_t)(indexed ? r->x[6] : r->x[4]);
    fprintf(fc_draws,
            "%u\t%u\t%s\t%s\t%016llx\t%016llx\t%u\t%u\t%u\t%s\t%s\t%s\t%s\t%u/%u/%u/%u\t%u/%x/%02x\t%u/%u/%u/%u\t%x\t"
            "%g,%g,%g,%g\t%d,%d,%d,%d\t%s\t%s\n",
            fc_draw_no - 1, fc_pass_no, fc_skip_why ? "skipped" : "drawn", fc_skip_why ? fc_skip_why + (strncmp(fc_skip_why, "draw skipped: ", 14) ? 0 : 14) : "-",
            (unsigned long long)vk, (unsigned long long)fk, (uint32_t)r->x[0], count, inst ? inst : 1, rt, ds, blend, wm,
            st.ds[0], st.ds[1], st.ds[2], st.ds[3], st.stencil_ref[0], st.ds[4], st.stencil_mask[0] & 0xFF,
            st.poly[0], st.poly[1], st.poly[2], st.poly[3], st.color_state[0], st.viewport[0][0], st.viewport[0][1], st.viewport[0][2],
            st.viewport[0][3], st.scissor[0][0], st.scissor[0][1], st.scissor[0][2], st.scissor[0][3], vt, ft);
}
static void pass_row(bool ran, MTLStoreAction sa[9]) {
    char att[700];
    size_t n = 0;
    att[0] = 0;
    for (uint32_t i = 0; i < pass_ncolor && i < 8 && n + 90 < sizeof att; i++) {
        if (!pass_rp.colorAttachments[i].texture) continue;
        char nm[64];
        tex_name(nm, sizeof nm, pass_tex[i]);
        n += (size_t)snprintf(att + n, sizeof att - n, "%sc%u=%s:mtl%d:%s%s", n ? " " : "", i, nm, (int)pass_color[i],
                              act_name(1, (int)pass_rp.colorAttachments[i].loadAction), act_name(0, (int)sa[i]));
    }
    if (pass_rp.depthAttachment.texture || pass_rp.stencilAttachment.texture) {
        char nm[64];
        tex_name(nm, sizeof nm, pass_tex[8]);
        n += (size_t)snprintf(att + n, sizeof att - n, "%sds=%s:%s%s", n ? " " : "", nm,
                              act_name(1, (int)(pass_rp.depthAttachment.texture ? pass_rp.depthAttachment.loadAction : pass_rp.stencilAttachment.loadAction)),
                              act_name(0, (int)sa[8]));
    }
    fprintf(fc_passes, "%u\t%ux%u\t%u\t%u\t%s\t%s\t%s\n", fc_pass_no, pass_w, pass_h, pass_samples, pass_draws,
            ran ? "ran" : "deferred", pass_end_why, n ? att : "-");
}
static void pass_images(void) {
    char path[1200];
    if (!fc_pass_images()) return;  // (the live capture: only on request, ../capture.c)
    for (uint32_t i = 0; i < pass_ncolor && i < 8; i++) {
        NvnTexture *t = pass_tex[i];
        if (!t || !t->backend) continue;
        snprintf(path, sizeof path, "%s/passes/pass_%03u_c%u.bmp", fc_out_dir(), fc_pass_no, i);
        mtl_save_texture(t->backend, path);
    }
}
static void save_raw(const char *dir, const char *name, uint64_t addr, uint64_t size) {
    char path[1200];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    FILE *f = fopen(path, "wb");
    if (!f) return;
    if (addr && size && os_readable(addr, size)) fwrite((const void *)GP(addr), 1, size, f);
    fclose(f);
}
static void draw_dir(char *out, size_t n) { snprintf(out, n, "%s/draw_%u", fc_out_dir(), fc_draw_no - 1); }
static void dump_targets(const char *when) {
    char dir[1100], path[1200];
    draw_dir(dir, sizeof dir);
    for (int i = 0; i < st.rt.ncolor; i++)
        if (st.rt.color[i] && st.rt.color[i]->backend) {
            snprintf(path, sizeof path, "%s/rt_%s_c%d.bmp", dir, when, i);
            mtl_save_texture(st.rt.color[i]->backend, path);
        }
}
// --dump: the draw's inputs before it runs (its state, buffers and textures as files), the targets before and after
static void dump_draw_inputs(Prog *pr, CmdRec *r, bool indexed) {
    char dir[1100], path[1200], name[64];
    draw_dir(dir, sizeof dir);
    os_dir_make(dir);
    snprintf(path, sizeof path, "%s/inputs.txt", dir);
    FILE *f = fopen(path, "w");
    if (!f) return;
    uint64_t vk, fk;
    stage_keys(&vk, &fk);
    fprintf(f, "draw %u (pass %u, about to begin: the next pass if the targets change)\nprogram %016llx: vertex %016llx fragment %016llx\n",
            fc_draw_no - 1, fc_pass_no, (unsigned long long)pr->key, (unsigned long long)vk, (unsigned long long)fk);
    fprintf(f, "%s mode %llu count %llu args %llx %llx %llx %llx %llx %llx\n", indexed ? "elements" : "arrays",
            (unsigned long long)r->x[0], (unsigned long long)r->x[2], (unsigned long long)r->x[1], (unsigned long long)r->x[3],
            (unsigned long long)r->x[4], (unsigned long long)r->x[5], (unsigned long long)r->x[6], 0ull);
    fprintf(f, "blend enable mask %#x, blend [i]: on fn srcRGB dstRGB srcA dstA opRGB opA:\n", st.color_state[0]);
    for (int i = 0; i < 8; i++) fprintf(f, "  [%d] %02x %02x %02x %02x %02x %02x %02x %02x\n", i, st.blend[i][0], st.blend[i][1], st.blend[i][2],
                                        st.blend[i][3], st.blend[i][4], st.blend[i][5], st.blend[i][6], st.blend[i][7]);
    fprintf(f, "channel mask %08x, color state %02x %02x %02x %02x, alpha ref %g\n", st.channel_mask, st.color_state[0], st.color_state[1],
            st.color_state[2], st.color_state[3], st.alpha_ref);
    fprintf(f, "depth/stencil %02x %02x %02x %02x %02x %02x %02x %02x, stencil ref %u/%u mask %x/%x vmask %x/%x\n", st.ds[0], st.ds[1], st.ds[2],
            st.ds[3], st.ds[4], st.ds[5], st.ds[6], st.ds[7], st.stencil_ref[0], st.stencil_ref[1], st.stencil_mask[0], st.stencil_mask[1],
            st.stencil_vmask[0], st.stencil_vmask[1]);
    fprintf(f, "polygon %02x %02x %02x %02x offset %g %g %g, multisample a2c %u\n", st.poly[0], st.poly[1], st.poly[2], st.poly[3],
            st.poly_offset[0], st.poly_offset[1], st.poly_offset[2], st.ms[0xC]);
    fprintf(f, "viewport %g %g %g %g depth %g..%g scissor %d %d %d %d\n", st.viewport[0][0], st.viewport[0][1], st.viewport[0][2], st.viewport[0][3],
            st.depth_range[0][0], st.depth_range[0][1], st.scissor[0][0], st.scissor[0][1], st.scissor[0][2], st.scissor[0][3]);
    for (int i = 0; i < st.nattrib; i++) fprintf(f, "attrib %d: fmt %#x stream %u offset %u\n", i, st.attrib[i] & 0xFF, (st.attrib[i] >> 8) & 0x1F, st.attrib[i] >> 13);
    for (int i = 0; i < st.nstream; i++) {
        fprintf(f, "stream %d: stride %u divisor %u buffer %llx + %llu -> vb_%d.bin\n", i, st.stream[i][0], st.stream[i][1],
                (unsigned long long)st.vbuf[i].addr, (unsigned long long)st.vbuf[i].size, i);
        snprintf(name, sizeof name, "vb_%d.bin", i);
        save_raw(dir, name, st.vbuf[i].addr, st.vbuf[i].size > (16u << 20) ? 16u << 20 : st.vbuf[i].size);
    }
    if (indexed) {
        uint64_t isz = r->x[1] == 0 ? 1 : r->x[1] == 1 ? 2 : 4;
        fprintf(f, "indices %llx type %llu -> ib.bin\n", (unsigned long long)r->x[3], (unsigned long long)r->x[1]);
        save_raw(dir, "ib.bin", r->x[3], isz * r->x[2]);
    }
    for (int sg = 0; sg < 2; sg++) {
        for (int i = 0; i < 18; i++) {
            if (!st.ubuf[sg][i].addr) continue;
            fprintf(f, "%s constant buffer %d (c%d): %llx + %llu -> cb_%d_%d.bin\n", sg ? "fragment" : "vertex", i, i + 3,
                    (unsigned long long)st.ubuf[sg][i].addr, (unsigned long long)st.ubuf[sg][i].size, sg, i + 3);
            snprintf(name, sizeof name, "cb_%d_%d.bin", sg, i + 3);
            save_raw(dir, name, st.ubuf[sg][i].addr, st.ubuf[sg][i].size > 0x10000 ? 0x10000 : st.ubuf[sg][i].size);
        }
        for (int i = 0; i < 16; i++)
            if (st.sbuf[sg][i].addr)
                fprintf(f, "%s storage buffer %d: %llx + %llu\n", sg ? "fragment" : "vertex", i, (unsigned long long)st.sbuf[sg][i].addr,
                        (unsigned long long)st.sbuf[sg][i].size);
        const NxStage *si = sg ? pr->fi : pr->vi;
        Cbufs c = {.stage = sg};
        for (int i = 0; si && i < si->ntex; i++) {
            const NxTexture *t = &si->tex[i];
            uint32_t id_ = tex_packed_id(&c, t, 0), tic = id_ & 0xFFFFF, tsc = id_ >> 20;
            NvnTexEntry *te = id_ && st.tpool && tic < (uint32_t)st.tpool->count ? &((NvnTexEntry *)st.tpool->entries)[tic] : NULL;
            NvnTexture *tx = te ? te->tex : NULL;
            char nm[64];
            tex_name(nm, sizeof nm, tx);
            fprintf(f, "%s texture binding %u: handle %08x tic %u tsc %u -> %s '%s' levels %u target %u%s", sg ? "fragment" : "vertex", t->binding,
                    id_, tic, tsc, nm, tx ? tx->label : "", tx ? tx->levels : 0, tx ? tx->target : 0, te && te->has_view ? " (view)" : "");
            if (id_ && st.spool && tsc < (uint32_t)st.spool->count) {
                NvnSamplerDesc *sd = &((NvnSamplerDesc *)st.spool->entries)[tsc];
                fprintf(f, " sampler min %u mag %u wrap %u/%u/%u lod %g..%g bias %g aniso %g", sd->min_filter, sd->mag_filter, sd->wrap[0],
                        sd->wrap[1], sd->wrap[2], sd->lod_min, sd->lod_max, sd->lod_bias, sd->max_aniso);
            }
            fprintf(f, "\n");
            if (tx) {
                TexBackend *b = mtl_tex(tx, false);
                snprintf(path, sizeof path, "%s/tex_%s_b%u.bmp", dir, sg ? "fs" : "vs", t->binding);
                mtl_save_texture(b, path);
            }
        }
    }
    fclose(f);
    dump_targets("before");
}
static void dump_draw_after(void) { dump_targets("after"); }

// (fc_begin: ../capture.c) the frame starts from here; (fc_end) its tables are done
void mtl_exec_frame_begin(void) {
    mtl_clear_flush(NULL);  // (a pending clear from the frame before: run, so the frame starts from its contents)
    snap_epoch++;
    fc_pass_no = fc_draw_no = 0;
    fc_draws = fc_table_open("draws.tsv");  // (NULL: nothing captured / replayed)
    fc_passes = fc_table_open("passes.tsv");
}
void mtl_exec_frame_end(void) {
    if (fc_draws) fclose(fc_draws);
    if (fc_passes) fclose(fc_passes);
    fc_draws = fc_passes = NULL;
}
size_t mtl_exec_state_save(void *out, size_t cap) {
    if (cap < sizeof st) return 0;
    memcpy(out, &st, sizeof st);
    for (int i = 0; i < 8; i++) fc_tex_ref(st.rt.color[i]);
    fc_tex_ref(st.rt.depth);
    fc_pool_ref(st.tpool, true);
    fc_pool_ref(st.spool, false);
    fc_prog_code(&st.bound);
    return sizeof st;
}
void mtl_exec_state_load(const void *in, size_t n, void *(*reloc)(uint64_t orig)) {
    if (n != sizeof st) { LOG("[frame] exec state of %zu bytes, %zu here: another build made it\n", n, sizeof st); return; }
    memcpy(&st, in, n);
    for (int i = 0; i < 8; i++) st.rt.color[i] = reloc((uint64_t)(uintptr_t)st.rt.color[i]);
    st.rt.depth = reloc((uint64_t)(uintptr_t)st.rt.depth);
    st.tpool = reloc((uint64_t)(uintptr_t)st.tpool);
    st.spool = reloc((uint64_t)(uintptr_t)st.spool);
    st.program = st.program ? &st.bound : NULL;
    for (int i = 0; i < 6; i++) st.bound.stages[i].backend = NULL;
    st.bound.backend = NULL;
    st.rt_dirty = true;
}

static Pipe *pipe_get(const PipeKey *k) {
    uint64_t ph = hash_words(0xcbf29ce484222325ull, k, sizeof *k);
    if (!ph) ph = 1;
    uint32_t slot = (uint32_t)(ph ^ (ph >> 29)) & (PIPE_TAB - 1);
    while (pipe_tab[slot].key && pipe_tab[slot].key != ph) slot = (slot + 1) & (PIPE_TAB - 1);
    if (!pipe_tab[slot].pipe) {
        pipe_tab[slot].key = ph;
        pipe_tab[slot].pipe = calloc(1, sizeof(Pipe));
        pipe_tab[slot].pipe->k = *k;
    }
    return pipe_tab[slot].pipe;
}

// The pipeline of a draw with the state bound now, in the pass begun (pass_*)
static void pipe_key(PipeKey *k, Prog *pr, uint8_t cls, bool flip_y) {
    memset(k, 0, sizeof *k);
    k->prog = pr;
    k->ncolor = pass_ncolor;
    memcpy(k->color, pass_color, sizeof k->color);
    k->depth = pass_depth;
    k->stencil = pass_stencil;
    k->samples = pass_samples;
    for (int i = 0; i < 32; i++) {
        if (!(pr->vi->attr_mask & (1u << i))) continue;
        k->attr_mask |= 1u << i;
        uint32_t a = i < st.nattrib ? st.attrib[i] : 0x2E;
        uint32_t fmt = a & 0xFF, stream = (a >> 8) & 0x1F, off = a >> 13;
        if (i >= st.nattrib || fmt == 0 || stream >= 16) {  // unbound: (0, 0, 0, 1) from the constant stream
            k->attr_fmt[i] = MTLVertexFormatFloat4;
            k->attr_bind[i] = ZERO_STREAM;
            k->used_streams |= 1u << ZERO_STREAM;
            continue;
        }
        k->attr_fmt[i] = vertex_format(fmt);
        k->attr_off[i] = off;
        k->attr_bind[i] = stream;
        k->used_streams |= 1u << stream;
    }
    for (int s = 0; s < 16; s++) {
        if (!(k->used_streams & (1u << s))) continue;
        k->stride[s] = s < st.nstream ? st.stream[s][0] : 0;
        k->divisor[s] = s < st.nstream && k->stride[s] ? st.stream[s][1] : 0;
        k->stride[s] = (k->stride[s] + 3) & ~3u;  // (Metal: a multiple of 4; the vertices are spread out to match, widened())
    }
    for (uint32_t i = 0; i < k->ncolor && i < 8; i++) {
        if (!st.rt.color[i] || st.rt.color[i] != pass_rt.color[i] || k->color[i] == MTLPixelFormatInvalid) continue;
        k->write_mask[i] = pr->fi && ((pr->fi->out_mask >> (i * 4)) & 0xF) ? (st.channel_mask >> (i * 4)) & 0xF : 0;
        if (((st.color_state[0] >> i) & 1) && !rt_kind(st.rt.color[i]->format)) {
            k->blend_on |= (uint8_t)(1u << i);
            memcpy(k->blend[i], st.blend[i], 8);
        }
    }
    k->a2c = st.ms[0xC] != 0;
    k->depth_m1 = nvn_depth_mode() == 0;
    k->flip_y = flip_y;
    k->alpha_op = pr->fi && st.color_state[2] >= 1 && st.color_state[2] <= 8 ? st.color_state[2] : 8;  // (AlphaTestOp)
    k->fetch = fetch_slots(pr);
    k->topo_class = cls;
    k->point_size = cls == 0 ? st.point_size : 1.0f;
}

// ---- pipelines made ahead (cache/mtl_pipelines.bin): each pipeline a run makes is noted - its stages' keys and its
// state, no game bytes - and made again when the next run starts, before a draw waits for it. The list may also come
// with the game's preparation. NX_MTL_NO_AHEAD=1: off.
typedef struct { uint64_t vk, fk, cs; PipeKey k; } AheadRec;  // (k.prog NULL; cs: a compute program alone)
#define AHEAD_FILE "cache/mtl_pipelines.bin"
#define AHEAD_MAGIC (0x4B504C00u + 1)  // (+1: the version of PipeKey)
static AheadRec *ahead;  // (render thread; the saver gets a copy)
static size_t ahead_n, ahead_cap, ahead_saved;
static uint64_t ahead_t0;
static _Atomic int ahead_left;

static bool ahead_on(void) {
    static int on = -1;
    if (on < 0) on = !getenv("NX_MTL_NO_AHEAD") && !g_fc_replay;
    return on;
}

static void ahead_add(const AheadRec *r) {
    if (ahead_n == ahead_cap) ahead = realloc(ahead, (ahead_cap = ahead_cap ? ahead_cap * 2 : 1024) * sizeof *ahead);
    ahead[ahead_n++] = *r;
}

static void ahead_note(const PipeKey *k, uint64_t cs) {  // (once per pipeline: when it is made)
    if (!ahead_on()) return;
    AheadRec r;
    memset(&r, 0, sizeof r);
    r.cs = cs;
    if (k) {
        r.k = *k;
        r.vk = k->prog->vk;
        r.fk = k->prog->fi ? k->prog->fk : 0;
        r.k.prog = NULL;
    }
    ahead_add(&r);
}

static void ahead_done(size_t n) {  // (n: the count, from the thread that queued them)
    static _Atomic size_t count;
    if (n) atomic_store(&count, n);
    if (atomic_fetch_sub(&ahead_left, 1) == 1)
        LOG("[mtl] pipelines made ahead: %zu in %.0f ms\n", atomic_load(&count), (SDL_GetTicksNS() - ahead_t0) / 1e6);
}
static void ahead_pipeline(void *arg) { build_pipeline(arg); ahead_done(0); }
static void ahead_compute(void *arg) { build_compute(arg); ahead_done(0); }

static void ahead_make(const AheadRec *a) {  // (a stage the pak doesn't have: forgotten, a draw notes it again)
    if (a->cs) {
        for (int i = 0; i < g_cs_n; i++) if (g_cs_tab[i].key == a->cs) return;
        const NxProgram *pp = nx_program_find(a->cs);
        CsProg *cp = pp ? cs_add(a->cs, pp) : NULL;
        if (!cp) return;
        atomic_fetch_add(&ahead_left, 1);
        queue_job(ahead_compute, cp, true);
    } else {
        uint64_t h = prog_hash(a->vk, a->fk, a->fk != 0);
        uint32_t slot = prog_slot(h);
        if (!prog_tab[slot].key) {
            const NxProgram *vp = nx_program_find(a->vk), *fp = a->fk ? nx_program_find(a->fk) : NULL;
            if (!vp || vp->st[0].stage != STAGE_VERTEX || (a->fk && (!fp || fp->st[0].stage != STAGE_FRAGMENT))) return;
            prog_tab[slot].key = h;
            prog_tab[slot].prog = make_program(h, a->vk, a->fk, vp, fp);
        }
        PipeKey k = a->k;
        k.prog = prog_tab[slot].prog;
        Pipe *p = pipe_get(&k);
        if (p->noted) return;  // (in both files)
        p->noted = true;
        atomic_fetch_add(&ahead_left, 1);
        queue_job(ahead_pipeline, p, true);
    }
    ahead_add(a);
}

static void ahead_start(void) {
    if (!ahead_on()) return;
    ahead_t0 = SDL_GetTicksNS();
    atomic_store(&ahead_left, 1);
    static const char *const files[] = {"mtl_pipelines.bin", AHEAD_FILE};  // (the preparation's, this Mac's)
    for (int i = 0; i < 2; i++) {
        FILE *f = fopen(files[i], "rb");
        if (!f) continue;
        uint32_t head[2] = {0};
        AheadRec r;
        if (fread(head, sizeof head, 1, f) == 1 && head[0] == AHEAD_MAGIC && head[1] == sizeof r)
            while (fread(&r, sizeof r, 1, f) == 1) ahead_make(&r);
        fclose(f);
    }
    ahead_saved = ahead_n;
    ahead_done(ahead_n);
}

// NX_PREPARE=1 (main64.c): the known pipelines made without the game, at its preparation; macOS keeps them.
// NX_PREPARE=<i>/<n>: instead, part i of n of the pak's shaders that are MSL text. macOS compiles text one at a time in
// a process, so a preparation runs n of these side by side first.
int renderer_prepare(void) {
    extern bool fcb_replay_init(void);
    if (!fcb_replay_init()) return 1;
    pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);  // (macOS's compilers take it: what the player does goes first)
    unsigned part, parts;
    if (sscanf(getenv("NX_PREPARE"), "%u/%u", &part, &parts) == 2 && parts) {
        uint32_t n = 0;
        uint64_t t0 = SDL_GetTicksNS();
        const NxProgram *e;
        for (uint32_t i = part % parts; (e = nx_program_at(i)); i += parts) {
            if (e->st[0].nwords && !memcmp(e->st[0].spv, "MTLB", 4)) continue;
            @autoreleasepool { [program_library(&e->st[0]) release]; }
            n++;
            if (write(1, ".", 1)) {}  // (pipeline/nce.py counts them)
        }
        LOG("[mtl] shader text compiled: %u libraries in %.0f ms\n", n, (SDL_GetTicksNS() - t0) / 1e6);
        return 0;
    }
    ahead_start();
    while (atomic_load(&ahead_left) > 0) SDL_Delay(10);
    return 0;
}

typedef struct { size_t n; AheadRec r[]; } AheadCopy;
static void ahead_write(void *arg) {
    AheadCopy *c = arg;
    os_dir_make("cache");
    uint32_t head[2] = {AHEAD_MAGIC, sizeof(AheadRec)};
    FILE *f = fopen(AHEAD_FILE ".tmp", "wb");
    bool ok = f && fwrite(head, sizeof head, 1, f) == 1 && fwrite(c->r, sizeof *c->r, c->n, f) == c->n;
    if (f) ok &= fclose(f) == 0;
    if (ok) rename(AHEAD_FILE ".tmp", AHEAD_FILE);
    free(c);
}
static void ahead_save(void) {  // (at most every 10 s, off the render thread: a killed run keeps its list)
    static uint64_t last;
    uint64_t now = SDL_GetTicksNS();
    if (ahead_n == ahead_saved || now - last < 10000000000ull) return;
    last = now;
    AheadCopy *c = malloc(sizeof *c + ahead_n * sizeof *ahead);
    c->n = ahead_saved = ahead_n;
    memcpy(c->r, ahead, ahead_n * sizeof *ahead);
    run_job(ahead_write, c);
}

// ---- the look-ahead: a draw that has to wait for its pipeline (targets drawn once, the first frame of a level) reads
// the rest of its submission first, for the state each draw will have, and starts every pipeline it lacks: they are
// built side by side and not one per wait. Only the bound state is followed; nothing is drawn, a wrong guess is a
// pipeline not used. NX_MTL_NO_SCAN=1: off.
static uint64_t scan_handle;
static typeof(st) scan_st;  // (the state the submission began with)

static MTLPixelFormat target_format(NvnTexture *t, const NvnTextureView *v, bool has_view) {  // as mtl_view(render) gives
    TexBackend *b = t->backend;
    if (t->layout.fmt && t->layout.fmt->bw > 1) return block_format(t, v, has_view);
    MTLPixelFormat f = b && b->tex ? b->format : mtl_format(t->format);
    if (has_view && (v->setmask & 4) && !renderer_format_is_depth(t->format) && mtl_format(t->format) == f &&
        mtl_view_format_ok(f, mtl_format(v->format))) f = mtl_format(v->format);
    return f;
}

static void scan_draw(CmdRec *r) {
    if (!st.program) return;
    Prog *pr = get_program(st.program);
    if (!pr || pr == &prog_missing) return;
    MTLPrimitiveType topo;
    uint8_t cls;
    topology((uint32_t)r->x[0], &topo, &cls);
    if (st.rt_dirty) {  // (the formats begin_pass will find)
        st.rt_dirty = false;
        pass_rt = st.rt;
        pass_ncolor = (uint32_t)st.rt.ncolor;
        pass_samples = 1;
        for (int i = 0; i < 8; i++) {
            NvnTexture *t = i < st.rt.ncolor ? st.rt.color[i] : NULL;
            pass_color[i] = t && !rt_repeated(i) ? target_format(t, &st.rt.cview[i], st.rt.has_cview[i]) : MTLPixelFormatInvalid;
            if (t) pass_samples = t->samples > 1 ? t->samples : 1;
        }
        NvnTexture *z = st.rt.depth;
        pass_depth = pass_stencil = MTLPixelFormatInvalid;
        if (z && renderer_format_is_depth(z->format)) {
            pass_depth = target_format(z, NULL, false);
            if (renderer_format_has_stencil(z->format)) pass_stencil = pass_depth;
            if (!st.rt.ncolor) pass_samples = z->samples > 1 ? z->samples : 1;
        }
    }
    PipeKey k;
    pipe_key(&k, pr, cls, nvn_window_origin() == 0);
    Pipe *pp = pipe_get(&k);
    if (!pp->asked && atomic_load(&pp->state) == 0) { stat_scanned++; pp->asked = true; run_job(build_pipeline, pp); }
}

static void exec_list(uint64_t handle, int depth);
static void scan_submission(void) {  // (once per submission: scan_handle is cleared)
    static int on = -1;
    if (on < 0) on = !getenv("NX_MTL_NO_SCAN") && !g_fc_replay && !g_fc_on;
    if (!scan_handle || !on) return;
    uint64_t h = scan_handle;
    scan_handle = 0;
    static typeof(st) now;
    now = st;
    RtState prt = pass_rt;
    MTLPixelFormat pc[8], pd = pass_depth, ps = pass_stencil;
    memcpy(pc, pass_color, sizeof pc);
    uint32_t pn = pass_ncolor, psm = pass_samples;
    st = scan_st;
    if (st.program) st.program = &st.bound;
    st.rt_dirty = true;
    scanning = true;
    exec_list(h, 0);
    scanning = false;
    st = now;
    pass_rt = prt;
    pass_depth = pd; pass_stencil = ps;
    memcpy(pass_color, pc, sizeof pc);
    pass_ncolor = pn; pass_samples = psm;
}

static void draw_inner(CmdRec *r, bool indexed) {
    if (!st.program) { SKIP_DRAW("no program bound"); return; }
    bool flip_y = nvn_window_origin() == 0;
    Prog *pr = get_program(st.program);
    bool must_wait = draw_must_wait();
    if (pr && must_wait && atomic_load(&pr->state) == 0) { scan_submission(); compile_program(pr); await_build(&pr->state); }
    if (!pr) { SKIP_DRAW("geometry / tessellation stages"); return; }
    if (pr == &prog_missing) { SKIP_DRAW("shader missing (not translated)"); return; }
    if (atomic_load(&pr->state) == 0) { SKIP_DRAW("shader still compiling"); return; }
    if (atomic_load(&pr->state) != 1) { SKIP_DRAW("shader failed to compile"); return; }
    fc_cur_prog = pr;
    if (fc_dump_draw() == (long)fc_draw_no - 1) dump_draw_inputs(pr, r, indexed);
    uint32_t mode = (uint32_t)r->x[0];
    MTLPrimitiveType topo;
    uint8_t cls;
    bool native = topology(mode, &topo, &cls);
    if (!native && mode != 6 && mode != 7 && mode != 9) { SKIP_DRAW("primitive mode not supported"); return; }
    gather_ok = !(pr->fi && pr->fi->uses_frag_coord);
    resolve_feedback(pr);
    if (gathered && !gather_ok) { mtl_end_encoders(); st.rt_dirty = true; }
    begin_pass();
    // (NVNface 3, FRONT_AND_BACK: every triangle culled, which Metal has no mode for)
    if (st.poly[0] == 3 && cls == 2) return;

    // ---- pipeline
    PipeKey k;
    pipe_key(&k, pr, cls, flip_y);
    Pipe *pp = pipe_get(&k);
    if (!pp->asked && atomic_load(&pp->state) == 0) { pp->asked = true; run_job(build_pipeline, pp); }  // (before those made ahead)
    if (!pp->noted) { pp->noted = true; ahead_note(&k, 0); }
    if (must_wait && atomic_load(&pp->state) == 0) { scan_submission(); build_pipeline(pp); }  // (not behind the queue: here)
    if (must_wait) await_build(&pp->state);
    fc_cur_key = k;
    fc_have_key = true;
    if (atomic_load(&pp->state) != 1) {
        if (atomic_load(&pp->state) == 0) SKIP_DRAW("pipeline still building");
        else SKIP_DRAW("pipeline failed");
        return;
    }
    {
        uint64_t now = renderer_present_count() + 1;
        for (int i = 0; i < st.rt.ncolor; i++) rt_mark_drawn(st.rt.color[i], now);
        rt_mark_drawn(st.rt.depth, now);
    }
    id<MTLRenderCommandEncoder> e = enc();
    if (ss.pipe != pp->pipe) { ss.pipe = pp->pipe; [e setRenderPipelineState:pp->pipe]; }

    // ---- depth / stencil
    bool own_ds = st.rt.depth && st.rt.depth == pass_rt.depth;  // (a pass going on with a part of its targets: not these)
    bool dt = st.ds[0] && pass_depth && own_ds;
    bool dw = dt && st.ds[1];
    MTLCompareFunction dop = dt ? compare_fn(st.ds[2]) : MTLCompareFunctionAlways;
    bool sten = st.ds[3] && pass_stencil && own_ds;
    uint32_t f[2][6];
    if (sten) {
        uint32_t ops = st.ds[5] | st.ds[6] << 8 | st.ds[7] << 16;
        for (int fc = 0; fc < 2; fc++) {
            uint32_t o = fc ? ops >> 12 : ops;
            f[fc][0] = o & 0xF; f[fc][1] = (o >> 8) & 0xF; f[fc][2] = (o >> 4) & 0xF;
            f[fc][3] = fc ? st.ds[4] >> 4 : st.ds[4] & 0xF;
            f[fc][4] = st.stencil_vmask[fc] & 0xFF; f[fc][5] = st.stencil_mask[fc] & 0xFF;
        }
    }
    id<MTLDepthStencilState> ds = dss_get(dt, dw, dop, sten, f[0], f[1]);
    if (ss.dss != ds) { ss.dss = ds; [e setDepthStencilState:ds]; }
    if (sten && (!ss.known_sref || ss.sref[0] != st.stencil_ref[0] || ss.sref[1] != st.stencil_ref[1])) {
        ss.sref[0] = st.stencil_ref[0]; ss.sref[1] = st.stencil_ref[1]; ss.known_sref = true;
        [e setStencilFrontReferenceValue:st.stencil_ref[0] & 0xFF backReferenceValue:st.stencil_ref[1] & 0xFF];
    }
    if (!ss.known_bc || memcmp(ss.bc, st.blend_color, sizeof ss.bc)) {
        memcpy(ss.bc, st.blend_color, sizeof ss.bc);
        ss.known_bc = true;
        [e setBlendColorRed:st.blend_color[0] green:st.blend_color[1] blue:st.blend_color[2] alpha:st.blend_color[3]];
    }

    // ---- rasterizer
    uint8_t cull = st.poly[0];
    int cm = cull == 1 ? MTLCullModeFront : cull == 2 ? MTLCullModeBack : MTLCullModeNone;
    if (ss.cull != cm) { ss.cull = cm; [e setCullMode:(MTLCullMode)cm]; }
    bool ccw = st.poly[1] == 1;
    int wind = (ccw != flip_y) ? MTLWindingCounterClockwise : MTLWindingClockwise;
    if (ss.wind != wind) { ss.wind = wind; [e setFrontFacingWinding:(MTLWinding)wind]; }
    int fill = st.poly[2] == 1 ? MTLTriangleFillModeLines : MTLTriangleFillModeFill;
    if (ss.fill != fill) { ss.fill = fill; [e setTriangleFillMode:(MTLTriangleFillMode)fill]; }
    {
        float db[3] = {0, 0, 0};
        if (st.poly[3] & 4) memcpy(db, st.poly_offset, sizeof db);
        else if (pr->at_far) db[1] = 16;
        if (!ss.known_db || memcmp(ss.db, db, sizeof db)) {
            memcpy(ss.db, db, sizeof db);
            ss.known_db = true;
            [e setDepthBias:db[1] slopeScale:db[0] clamp:db[2]];
        }
    }
    if (ss.clamp != (int)st.depth_clamp) {
        ss.clamp = st.depth_clamp;
        [e setDepthClipMode:st.depth_clamp ? MTLDepthClipModeClamp : MTLDepthClipModeClip];
    }

    // ---- viewport, scissor
    float *vp = st.viewport[0];
    set_viewport(e, vp[0] * pass_sx + gather_x, vp[1] * pass_sy + gather_y, vp[2] * pass_sx, vp[3] * pass_sy, st.depth_range[0][0], st.depth_range[0][1]);
    MTLScissorRect sc = scissor_rect();
    sc.x += gather_x; sc.y += gather_y;
    set_scissor(e, sc);

    // ---- resources
    Cbufs vcb, fcb;  // (not cleared, 7 KB a draw: cbuf_drv and cbuf_tex fill their tables when read)
    vcb.stage = 0; vcb.have_drv = vcb.have_tex = false;
    fcb.stage = 1; fcb.have_drv = fcb.have_tex = false;
    Binder vb_ = {.r = e, .which = 0}, fb_ = {.r = e, .which = 1};
    stage_textures(&vcb, pr->vi, &vb_);
    stage_textures(&fcb, pr->fi, &fb_);
    float frag[4] = {pass_sx, pass_sy, 0, 0};
    SupportBuf sup;
    if ((pr->vi && pr->vi->uses_support) || (pr->fi && pr->fi->uses_support)) support_fill(&sup, pr->vi, pr->fi, frag);
    stage_buffers(&vcb, pr->vi, &vb_, &sup);
    stage_buffers(&fcb, pr->fi, &fb_, &sup);
    if (pr->fi) {  // (the alpha test's reference; its comparison: the fragment function's NX_FC_ALPHA_OP)
        float ref[4] = {k.alpha_op != 8 ? st.alpha_ref : 0, 0, 0, 0};
        [e setFragmentBytes:ref length:sizeof ref atIndex:NX_ALPHA_SLOT];
    }

    // ---- indices
    uint32_t first = 0, count = (uint32_t)r->x[2], inst, base_inst;
    int32_t base_vertex = 0;
    id<MTLBuffer> ib = nil;
    uint64_t ioff = 0;
    MTLIndexType itype_m = MTLIndexTypeUInt32;
    uint32_t icount = 0;
    bool use_index = indexed || !native;
    if (!indexed) {
        first = (uint32_t)r->x[1]; base_inst = (uint32_t)r->x[3]; inst = (uint32_t)r->x[4] ? (uint32_t)r->x[4] : 1;
        if (!native) {
            uint32_t *x = expand_indices(mode, count, NULL, 0, first, &icount);
            MtlSpan s = mtl_transient_copy(x, (uint64_t)icount * 4 + 4, 4);
            free(x);
            ib = s.buf; ioff = s.off;
        }
    } else {
        uint32_t itype = (uint32_t)r->x[1];
        uint64_t iaddr = r->x[3];
        base_vertex = (int32_t)r->x[4];
        base_inst = (uint32_t)r->x[5];
        inst = (uint32_t)r->x[6] ? (uint32_t)r->x[6] : 1;
        const void *src = (const void *)GP(iaddr);
        if (g_fc_on | g_fc_replay) fc_mem(iaddr, (uint64_t)count * (itype == 0 ? 1 : itype == 1 ? 2 : 4));
        if (native && itype != 0) {
            uint32_t isz = itype == 1 ? 2 : 4;
            itype_m = itype == 1 ? MTLIndexTypeUInt16 : MTLIndexTypeUInt32;
            icount = count;
            ib = iaddr % 4 == 0 ? mtl_guest_read(iaddr, (uint64_t)count * isz, &ioff) : nil;
            if (!ib) { MtlSpan s = mtl_transient_copy(src, (uint64_t)count * isz + 4, 4); ib = s.buf; ioff = s.off; }
        } else if (native) {  // 8-bit indices: widened to 16
            MtlSpan s = mtl_transient((uint64_t)count * 2 + 4, 4);
            uint16_t *w = s.ptr;
            const uint8_t *s8 = src;
            for (uint32_t i = 0; i < count; i++) w[i] = s8[i] == 0xFF && st.prim_restart ? 0xFFFF : s8[i];
            itype_m = MTLIndexTypeUInt16;
            icount = count;
            ib = s.buf; ioff = s.off;
        } else {
            uint32_t *x = expand_indices(mode, count, src, (int)itype, 0, &icount);
            MtlSpan s = mtl_transient_copy(x, (uint64_t)icount * 4 + 4, 4);
            free(x);
            ib = s.buf; ioff = s.off;
        }
    }

    // ---- vertex streams: in place in guest memory
    for (int s = 0; s < 17; s++) {
        if (!(k.used_streams & (1u << s))) continue;
        uint32_t slot = s == ZERO_STREAM ? ZERO_SLOT : VB_TOP - s;
        if (s == ZERO_STREAM) {
            static const float zero[4] = {0, 0, 0, 1};
            if (ss.vb[slot] == (id)kCFBooleanTrue) continue;
            [e setVertexBytes:zero length:16 atIndex:slot];
            ss.vb[slot] = (id)kCFBooleanTrue;  // (marks the zero stream)
            ss.buf[0][slot] = nil;
            continue;
        }
        Range v = st.vbuf[s];
        uint64_t off = 0;
        uint32_t gst = s < st.nstream ? st.stream[s][0] : 0;
        id<MTLBuffer> buf = v.addr && gst & 3 ? widened(v.addr, v.size, gst) : v.addr && v.addr % 4 == 0 ? mtl_guest_read(v.addr, v.size ? v.size : 16, &off) : nil;
        if (!buf) {
            static const uint8_t zero[256];
            if (v.addr && (g_fc_on | g_fc_replay)) fc_mem(v.addr, v.size ? (v.size > (64ull << 20) ? 64ull << 20 : v.size) : 16);
            MtlSpan sp = v.addr ? mtl_transient_copy((const void *)GP(v.addr), v.size ? (v.size > (64ull << 20) ? 64ull << 20 : v.size) : 16, 16)
                                : mtl_transient_copy(zero, 256, 16);
            buf = sp.buf;
            off = sp.off;
        }
        if (ss.vb[slot] == buf && ss.vo[slot] == off) continue;
        ss.vb[slot] = buf;
        ss.vo[slot] = off;
        ss.buf[0][slot] = nil;
        [e setVertexBuffer:buf offset:off atIndex:slot];
    }

    // ---- draw
    MTLPrimitiveType pt = native ? topo : MTLPrimitiveTypeTriangle;
    if (!use_index)
        [e drawPrimitives:pt vertexStart:first vertexCount:count instanceCount:inst baseInstance:base_inst];
    else
        [e drawIndexedPrimitives:pt indexCount:icount indexType:itype_m indexBuffer:ib indexBufferOffset:ioff instanceCount:inst
                      baseVertex:base_vertex baseInstance:base_inst];
    stat_draws++;
    pass_draws++;
    for (uint32_t i = 0; i < pass_ncolor && i < 8; i++)
        if (k.write_mask[i] && st.rt.color[i] && st.rt.color[i]->backend) { ((TexBackend *)st.rt.color[i]->backend)->wgen++; storage_written(st.rt.color[i]); }
    if (st.rt.depth && st.rt.depth->backend && (dw || sten)) ((TexBackend *)st.rt.depth->backend)->wgen++;
    if (fc_dump_draw() == (long)fc_draw_no - 1) dump_draw_after();
}
static void draw(CmdRec *r, bool indexed) {
    if (ENV("NX_TEXREG_FRAME") && (uint32_t)atoi(ENV("NX_TEXREG_FRAME")) == (uint32_t)renderer_present_count()) {
        static int ndraw;
        LOG("[texreg] draw %d rec %p prog %llx(host) fs tex[8] %llx tex[1] %llx\n", ndraw++, (void *)r,
            (unsigned long long)(uintptr_t)st.program, (unsigned long long)st.tex[1][8],
            (unsigned long long)st.tex[1][1]);
    }
    fc_draw_no++;
    fc_skip_why = NULL;
    fc_cur_prog = NULL;
    fc_have_key = false;
    if (g_fc_replay && fc_draw_disabled(fc_draw_no - 1)) skip_draw("draw skipped: disabled (replay)", __LINE__);
    else draw_inner(r, indexed);
    if (fc_draws) draw_row(r, indexed);
}

// ================================================================== texture copies
typedef struct { uint64_t tex; NvnTextureView view; uint8_t has_view; int32_t region[6]; } TexRefRec;

static void copy_region_dims(NvnTexture *t, const TexRefRec *ref, const FormatInfo **fi, int32_t rg[6], int *level, uint64_t *row,
                             uint64_t *img) {
    *fi = nvn_format_info(t->format);
    memcpy(rg, ref->region, sizeof ref->region);
    if (!rg[3]) rg[3] = (int32_t)t->width;
    if (!rg[4]) rg[4] = (int32_t)t->height;
    if (!rg[5]) rg[5] = 1;
    *level = ref->has_view && (ref->view.setmask & 1) ? ref->view.base_level : 0;
    uint32_t wb = ((uint32_t)rg[3] + (*fi)->bw - 1) / (*fi)->bw, hb = ((uint32_t)rg[4] + (*fi)->bh - 1) / (*fi)->bh;
    *row = st.copy_row_stride ? st.copy_row_stride : (uint64_t)wb * (*fi)->bpb;
    *img = st.copy_image_stride ? st.copy_image_stride : *row * hb;
}

static void copy_buffer_to_texture(uint64_t src, const TexRefRec *dst) {
    snap_epoch++;
    NvnTexture *t = (NvnTexture *)(uintptr_t)dst->tex;
    if (npend && t && t->backend) mtl_clear_flush(t->backend);
    if (!t || !src) return;
    const FormatInfo *fi;
    int32_t rg[6];
    int level;
    uint64_t row, img;
    copy_region_dims(t, dst, &fi, rg, &level, &row, &img);
    if (!fi || !fi->bpb) return;
    TexBackend *b = mtl_tex(t, false);  // (prior CPU contents uploaded first)
    renderer_mark_gpu_owned(t);
    if (b->is_depth && b->has_stencil) return;
    bool array = b->layers > 1 && b->depth == 1;
    uint32_t hb = ((uint32_t)rg[4] + fi->bh - 1) / fi->bh, wb = ((uint32_t)rg[3] + fi->bw - 1) / fi->bw;
    uint32_t out_bpb = fi->bpb == 3 ? 4 : fi->bpb;
    uint32_t nz = (uint32_t)rg[5];
    uint64_t out_row = (uint64_t)wb * out_bpb;
    if (pass_dumping()) {
        const uint8_t *m = (const uint8_t *)GP(src);
        uint64_t sum = 0;
        for (uint64_t k = 0; k < row * hb; k++) sum += m[k];
        LOG("[copy] frame %llu %llx (mean byte %.1f) -> %p fmt %#x %ux%ux%u at %d,%d,%d size %dx%dx%d level %d row %llu\n", (unsigned long long)mtl_frame_counter(),
            (unsigned long long)src, (double)sum / (double)(row * hb), (void *)t, t->format, t->width, t->height, t->depth, rg[0], rg[1], rg[2], rg[3], rg[4], rg[5], level,
            (unsigned long long)row);
    }
    MtlSpan s = mtl_transient(out_row * hb * nz, 16);
    if (g_fc_on | g_fc_replay) fc_mem(src, (uint64_t)(nz - 1) * img + (uint64_t)(hb - 1) * row + (uint64_t)wb * fi->bpb);
    b->wgen++;
    for (uint32_t z = 0; z < nz; z++)
        for (uint32_t y = 0; y < hb; y++) {
            const uint8_t *sr = (const uint8_t *)GP(src + (uint64_t)z * img + (uint64_t)y * row);
            uint8_t *dr = (uint8_t *)s.ptr + ((uint64_t)z * hb + y) * out_row;
            if (out_bpb == fi->bpb) memcpy(dr, sr, out_row);
            else for (uint32_t x = 0; x < wb; x++) { memcpy(dr + x * 4, sr + x * 3, 3); dr[x * 4 + 3] = 255; }
        }
    id<MTLBlitCommandEncoder> e = mtl_blit();
    st.rt_dirty = true;
    for (uint32_t z = 0; z < (array ? nz : 1); z++)
        [e copyFromBuffer:s.buf sourceOffset:s.off + (uint64_t)z * out_row * hb sourceBytesPerRow:out_row sourceBytesPerImage:out_row * hb
               sourceSize:MTLSizeMake(rg[3], rg[4], array ? 1 : nz) toTexture:b->tex destinationSlice:array ? rg[2] + z : 0
         destinationLevel:level destinationOrigin:MTLOriginMake(rg[0], rg[1], array ? 0 : rg[2])];
}

static void copy_texture_to_buffer(const TexRefRec *src, uint64_t dst) {
    NvnTexture *t = (NvnTexture *)(uintptr_t)src->tex;
    if (npend && t && t->backend) mtl_clear_flush(t->backend);
    if (!t || !dst || dst < HEAP_BASE) return;
    const FormatInfo *fi;
    int32_t rg[6];
    int level;
    uint64_t row, img;
    copy_region_dims(t, src, &fi, rg, &level, &row, &img);
    if (!fi || !fi->bpb || fi->bpb == 3 || row % fi->bpb) return;
    TexBackend *b = mtl_tex(t, false);
    float tsx, tsy;
    renderer_texture_scale(t, &tsx, &tsy);
    if (tsx != 1 || tsy != 1) {  // (scaled allocation: the CPU expects the guest's size; not drawn down yet)
        redline("texture -> buffer copy from a scaled render target dropped", "%ux%u fmt %#x", t->width, t->height, t->format);
        static int nlog;
        if (nlog++ < 4) LOG("[mtl] texture -> buffer copy from a scaled render target skipped\n");
        return;
    }
    bool array = b->layers > 1 && b->depth == 1;
    uint32_t nz = (uint32_t)rg[5];
    uint64_t total = img * nz, off = 0;
    // into guest memory in place when it can be (the GPU writes it when the copy runs: NVN's timing); else read back
    id<MTLBuffer> out = dst % 16 == 0 ? mtl_guest_buffer(dst, total, &off) : nil;
    if (out) gpu_wrote(dst, total);
    MtlSpan rb = {0};
    if (!out) { rb = mtl_transient(total, 16); out = rb.buf; off = rb.off; }
    id<MTLBlitCommandEncoder> e = mtl_blit();
    st.rt_dirty = true;
    MTLBlitOption opt = b->format == MTLPixelFormatDepth32Float_Stencil8 ? MTLBlitOptionDepthFromDepthStencil : MTLBlitOptionNone;
    for (uint32_t z = 0; z < (array ? nz : 1); z++)
        [e copyFromTexture:b->tex sourceSlice:array ? rg[2] + z : 0 sourceLevel:level sourceOrigin:MTLOriginMake(rg[0], rg[1], array ? 0 : rg[2])
                sourceSize:MTLSizeMake(rg[3], rg[4], array ? 1 : nz) toBuffer:out destinationOffset:off + z * img destinationBytesPerRow:row
         destinationBytesPerImage:img options:opt];
    if (rb.buf) {
        if (g_fc_on | g_fc_replay) fc_mem(dst, total);
        renderer_flush();  // the CPU may read the result right after the fence
        memcpy((void *)GP(dst), rb.ptr, total);
    }
}

// a scaled / converting copy as a draw (built-in blit shaders)
static void blit_draw(TexBackend *s, uint32_t slv, uint32_t sly, int sx0, int sy0, int sw, int sh, TexBackend *d, uint32_t dlv, uint32_t dly,
                      int dx0, int dy0, int dw, int dh, bool linear) {
    bool depth = d->is_depth;
    if (depth != s->is_depth) return;
    if (s->base_type == MTLTextureType3D) { redline("scaled copy from a 3D texture dropped", "%ux%u", s->width, s->height); return; }
    static struct { MTLPixelFormat f; id<MTLRenderPipelineState> p; } cache[16];
    id<MTLRenderPipelineState> p = nil;
    for (int i = 0; i < 16; i++) if (cache[i].p && cache[i].f == d->format) p = cache[i].p;
    if (!p) {
        MTLRenderPipelineDescriptor *pd = [[MTLRenderPipelineDescriptor alloc] init];
        id<MTLFunction> vs = [mtl_builtin_library() newFunctionWithName:@"blit_vs"];
        id<MTLFunction> fs = [mtl_builtin_library() newFunctionWithName:depth ? @"blit_depth_fs" : @"blit_color_fs"];
        pd.vertexFunction = vs;
        pd.fragmentFunction = fs;
        if (depth) {
            pd.depthAttachmentPixelFormat = d->format;
            if (d->has_stencil) pd.stencilAttachmentPixelFormat = d->format;
        } else {
            pd.colorAttachments[0].pixelFormat = d->format;
        }
        NSError *err = nil;
        p = [g_mtl.dev newRenderPipelineStateWithDescriptor:pd error:&err];
        if (!p) redline("pipeline failed", "blit fmt %d", (int)d->format);
        if (!p) LOG("[mtl] blit pipeline (fmt %d) failed: %s\n", (int)d->format, [[err localizedDescription] UTF8String]);
        [vs release];
        [fs release];
        [pd release];
        for (int i = 0; i < 16; i++) if (!cache[i].p) { cache[i].f = d->format; cache[i].p = p; break; }
        if (!p) return;
    }
    mtl_end_encoders();
    st.rt_dirty = true;
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    if (depth) {
        rp.depthAttachment.texture = d->tex;
        rp.depthAttachment.level = dlv;
        rp.depthAttachment.slice = dly;
        rp.depthAttachment.loadAction = MTLLoadActionLoad;
        rp.depthAttachment.storeAction = MTLStoreActionStore;
        if (d->has_stencil) {
            rp.stencilAttachment.texture = d->tex;
            rp.stencilAttachment.level = dlv;
            rp.stencilAttachment.slice = dly;
            rp.stencilAttachment.loadAction = MTLLoadActionLoad;
            rp.stencilAttachment.storeAction = MTLStoreActionStore;
        }
    } else {
        rp.colorAttachments[0].texture = d->tex;
        rp.colorAttachments[0].level = dlv;
        if (d->base_type == MTLTextureType3D) rp.colorAttachments[0].depthPlane = dly;
        else rp.colorAttachments[0].slice = dly;
        rp.colorAttachments[0].loadAction = MTLLoadActionLoad;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    }
    id<MTLRenderCommandEncoder> e = [mtl_cmd() renderCommandEncoderWithDescriptor:rp];
    [e setRenderPipelineState:p];
    static id<MTLDepthStencilState> dwrite;
    if (!dwrite) {
        MTLDepthStencilDescriptor *dd = [[MTLDepthStencilDescriptor alloc] init];
        dd.depthCompareFunction = MTLCompareFunctionAlways;
        dd.depthWriteEnabled = YES;
        dwrite = [g_mtl.dev newDepthStencilStateWithDescriptor:dd];
        [dd release];
    }
    if (depth) [e setDepthStencilState:dwrite];
    [e setViewport:(MTLViewport){dx0, dy0, dw, dh, 0, 1}];
    uint32_t lw = s->width >> slv ? s->width >> slv : 1, lh = s->height >> slv ? s->height >> slv : 1;
    struct { float uv[4]; float lod, pad[3]; } bp = {{(float)sx0 / lw, (float)sy0 / lh, (float)(sx0 + sw) / lw, (float)(sy0 + sh) / lh}, (float)slv, {0}};
    [e setVertexBytes:&bp length:sizeof bp atIndex:0];
    [e setFragmentBytes:&bp length:sizeof bp atIndex:0];
    MTLPixelFormat sf = s->format;
    id<MTLTexture> src = s->tex;
    id<MTLTexture> view = nil;
    if (s->base_type != MTLTextureType2D || (depth && s->has_stencil)) {  // (one layer as 2D; depth of a depth / stencil)
        view = [s->tex newTextureViewWithPixelFormat:depth && s->has_stencil ? MTLPixelFormatDepth32Float_Stencil8 : sf
                                         textureType:MTLTextureType2D levels:NSMakeRange(0, s->levels) slices:NSMakeRange(sly, 1)];
        src = view;
    }
    [e setFragmentTexture:src atIndex:0];
    [e setFragmentSamplerState:mtl_default_sampler(linear) atIndex:0];
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [e endEncoding];
    if (view) {
        uint64_t seq = mtl_pending_seq();
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{ mtl_wait_seq(seq); [view release]; });
    }
}

static void copy_texture(const TexRefRec *src, const TexRefRec *dst, uint64_t flags) {
    snap_epoch++;
    if (npend) {
        NvnTexture *a = (NvnTexture *)(uintptr_t)src->tex, *b = (NvnTexture *)(uintptr_t)dst->tex;
        if (a && a->backend) mtl_clear_flush(a->backend);
        if (b && b->backend) mtl_clear_flush(b->backend);
    }
    NvnTexture *st_ = (NvnTexture *)(uintptr_t)src->tex, *dt = (NvnTexture *)(uintptr_t)dst->tex;
    if (!st_ || !dt) return;
    TexBackend *s = mtl_tex(st_, false), *d = mtl_tex(dt, true);
    renderer_mark_gpu_owned(dt);
    d->wgen++;
    if (g_fc_on) fc_tex_loaded(dt);
    if (renderer_texture_presented(dt) && st_->width == dt->width && st_->height == dt->height) renderer_texture_mark_presented(st_);
    renderer_texture_first_write(dt);
    renderer_texture_level_fresh(dt);
    const int32_t *sr = src->region, *dr = dst->region;
    float ssx, ssy, dsx, dsy;
    renderer_texture_scale(st_, &ssx, &ssy);
    renderer_texture_scale(dt, &dsx, &dsy);
    int sx0 = (int)lroundf(sr[0] * ssx), sy0 = (int)lroundf(sr[1] * ssy);
    int dx0 = (int)lroundf(dr[0] * dsx), dy0 = (int)lroundf(dr[1] * dsy);
    int sw = sr[3] ? (int)lroundf(sr[3] * ssx) : (int)s->width, sh = sr[4] ? (int)lroundf(sr[4] * ssy) : (int)s->height;
    int dw = dr[3] ? (int)lroundf(dr[3] * dsx) : (int)d->width, dh = dr[4] ? (int)lroundf(dr[4] * dsy) : (int)d->height;
    uint32_t slv = src->has_view && (src->view.setmask & 1) ? src->view.base_level : 0;
    uint32_t dlv = dst->has_view && (dst->view.setmask & 1) ? dst->view.base_level : 0;
    uint32_t sly = src->has_view && (src->view.setmask & 2) ? src->view.min_layer : 0;
    // the regions' z: the layer, or a 3D texture's depth plane (GRID copies its colour table plane by plane)
    uint32_t nz = sr[5] > 0 ? (uint32_t)sr[5] : dr[5] > 0 ? (uint32_t)dr[5] : s->depth > 1 || d->depth > 1 ? UINT32_MAX : 1;
    uint32_t dly = dst->has_view && (dst->view.setmask & 2) ? dst->view.min_layer : 0;
    sly += (uint32_t)sr[2];
    dly += (uint32_t)dr[2];
    if (slv >= s->levels || dlv >= d->levels) return;
    bool s3 = s->base_type == MTLTextureType3D, d3 = d->base_type == MTLTextureType3D;
    uint32_t snz = s3 ? level_extent(s->depth, slv) : s->layers, dnz = d3 ? level_extent(d->depth, dlv) : d->layers;
    if (sly >= snz || dly >= dnz) return;
    if (nz > snz - sly) nz = snz - sly;
    if (nz > dnz - dly) nz = dnz - dly;
    {   // whole-image regions are the level's extent; every region stays inside its level
        int slw = (int)level_extent(s->width, slv), slh = (int)level_extent(s->height, slv);
        int dlw = (int)level_extent(d->width, dlv), dlh = (int)level_extent(d->height, dlv);
        if (!sr[3]) sw = slw - sx0;
        if (!sr[4]) sh = slh - sy0;
        if (!dr[3]) dw = dlw - dx0;
        if (!dr[4]) dh = dlh - dy0;
        if (sx0 + sw > slw) sw = slw - sx0;
        if (sy0 + sh > slh) sh = slh - sy0;
        if (dx0 + dw > dlw) dw = dlw - dx0;
        if (dy0 + dh > dlh) dh = dlh - dy0;
        if (sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0) return;
    }
    if (s->samples > 1 && d->samples == 1) {  // (a resolve: the whole image, as a pass's multisample store)
        mtl_end_encoders();
        st.rt_dirty = true;
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = s->tex;
        rp.colorAttachments[0].loadAction = MTLLoadActionLoad;
        rp.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
        rp.colorAttachments[0].resolveTexture = d->tex;
        rp.colorAttachments[0].resolveLevel = dlv;
        rp.colorAttachments[0].resolveSlice = dly;
        [[mtl_cmd() renderCommandEncoderWithDescriptor:rp] endEncoding];
        return;
    }
    if (s->samples != d->samples) return;
    bool mirror_x = flags & 4, mirror_y = flags & 8;  // (NVN_COPY_FLAGS_MIRROR_X / Y: a reversed source region in the draw)
    if (!mirror_x && !mirror_y && sw == dw && sh == dh && s->format == d->format) {
        id<MTLBlitCommandEncoder> e = mtl_blit();
        st.rt_dirty = true;
        for (uint32_t z = 0; z < nz; z++, sly++, dly++)
            [e copyFromTexture:s->tex sourceSlice:s3 ? 0 : sly sourceLevel:slv sourceOrigin:MTLOriginMake(sx0, sy0, s3 ? sly : 0)
                    sourceSize:MTLSizeMake(sw, sh, 1) toTexture:d->tex destinationSlice:d3 ? 0 : dly destinationLevel:dlv
             destinationOrigin:MTLOriginMake(dx0, dy0, d3 ? dly : 0)];
        return;
    }
    bool depth = s->is_depth || d->is_depth;
    if (depth && s->format != d->format) return;
    for (uint32_t z = 0; z < nz; z++, sly++, dly++)
        blit_draw(s, slv, sly, mirror_x ? sx0 + sw : sx0, mirror_y ? sy0 + sh : sy0, mirror_x ? -sw : sw, mirror_y ? -sh : sh, d, dlv, dly, dx0, dy0, dw, dh,
                  (flags & 1) && !depth && !rt_kind(st_->format));
}

// ================================================================== executor
uint64_t cmd_resolve(uint64_t h);  // (cmdbuf.c: the list at a handle as the running job was submitted)
static bool scan_follows(int op) {
    switch (op) {
    case CMD_END: case CMD_JUMP: case CMD_CALL: case CMD_BIND_PROGRAM: case CMD_BIND_BLEND: case CMD_BIND_CHANNEL_MASK:
    case CMD_BIND_COLOR: case CMD_BIND_MULTISAMPLE: case CMD_BIND_VERTEX_ATTRIB: case CMD_BIND_VERTEX_STREAM:
    case CMD_BIND_UNIFORM_BUFFERS: case CMD_BIND_TEXTURES: case CMD_SET_TEXTURE_POOL: case CMD_SET_RENDER_TARGETS:
    case CMD_SET_POINT_SIZE: return true;
    default: return false;
    }
}

static void exec_list(uint64_t handle, int depth) {
    uint64_t p = handle;
    for (int guard = 0; guard < 10000000; guard++) {
        CmdRec *r = (CmdRec *)GP(p);
        void *x = r->extra;
        if (scanning) {  // (the look-ahead: what binds state is followed, a draw is looked at, the rest is passed over)
            if (r->op == CMD_DRAW_ARRAYS || r->op == CMD_DRAW_ELEMENTS) scan_draw(r);
            if (!scan_follows(r->op)) { p += r->size; continue; }
        }
        if (!scanning && r->op < CMD_COUNT) op_counts[r->op]++;
        if (!g_fc_replay) cmd_refresh_deferred(r);
        if (g_fc_on && r->op > CMD_CALL) fc_record(r);
        switch (r->op) {
        case CMD_END: return;
        case CMD_JUMP:
            p = r->x[0];
            continue;
        case CMD_CALL: {
            const uint64_t *h = x;
            if (ENV("NX_TEXREG_FRAME") && (uint32_t)atoi(ENV("NX_TEXREG_FRAME")) == (uint32_t)renderer_present_count())
                for (uint64_t i = 0; i < r->x[0]; i++)
                    LOG("[texreg] call at exec: rec %p (depth %d) -> list %llx\n", (void *)r, depth, (unsigned long long)h[i]);
            for (uint64_t i = 0; i < r->x[0] && depth < 8; i++) exec_list(cmd_resolve(h[i]), depth + 1);
            break;
        }
        case CMD_BIND_PROGRAM: {
            const NvnProgram *np = (const NvnProgram *)(uintptr_t)r->x[0];
            for (int i = 0; i < 6; i++) {
                if (!(r->x[1] & (1u << i))) continue;
                if (np && (np->stage_mask & (1u << i))) {
                    st.bound.stages[i] = np->stages[i];
                    st.bound.stage_mask |= 1u << i;
                } else {
                    memset(&st.bound.stages[i], 0, sizeof st.bound.stages[i]);
                    st.bound.stage_mask &= ~(1u << i);
                }
            }
            st.program = st.bound.stage_mask ? &st.bound : NULL;
            break;
        }
        case CMD_BIND_BLEND: { uint8_t *b = x; memcpy(st.blend[b[0] & 7], b, 8); break; }
        case CMD_BIND_CHANNEL_MASK: memcpy(&st.channel_mask, x, 4); break;
        case CMD_BIND_COLOR: memcpy(st.color_state, x, 4); break;
        case CMD_BIND_DEPTH_STENCIL: memcpy(st.ds, x, 8); break;
        case CMD_BIND_MULTISAMPLE: memcpy(st.ms, x, 0x18); break;
        case CMD_BIND_POLYGON: memcpy(st.poly, x, 4); break;
        case CMD_BIND_VERTEX_ATTRIB:
            st.nattrib = (int)r->x[0] > 16 ? 16 : (int)r->x[0];
            memcpy(st.attrib, x, st.nattrib * 4);
            break;
        case CMD_BIND_VERTEX_STREAM:
            st.nstream = (int)r->x[0] > 16 ? 16 : (int)r->x[0];
            memcpy(st.stream, x, st.nstream * 8);
            break;
        case CMD_BIND_VERTEX_BUFFERS:
            for (uint64_t i = 0; i < r->x[1] && r->x[0] + i < 16; i++) memcpy(&st.vbuf[r->x[0] + i], (uint8_t *)x + i * 16, 16);
            break;
        case CMD_BIND_UNIFORM_BUFFERS:
            for (uint64_t i = 0; i < r->x[2] && r->x[1] + i < 18 && r->x[0] < 6; i++)
                memcpy(&st.ubuf[r->x[0]][r->x[1] + i], (uint8_t *)x + i * 16, 16);
            break;
        case CMD_BIND_STORAGE_BUFFERS:
            for (uint64_t i = 0; i < r->x[2] && r->x[1] + i < 16 && r->x[0] < 6; i++)
                memcpy(&st.sbuf[r->x[0]][r->x[1] + i], (uint8_t *)x + i * 16, 16);
            break;
        case CMD_BIND_TEXTURES:
            for (uint64_t i = 0; i < r->x[2] && r->x[1] + i < 32 && r->x[0] < 6; i++) memcpy(&st.tex[r->x[0]][r->x[1] + i], (uint8_t *)x + i * 8, 8);
            if (ENV("NX_LOG_TEXREG")) {  // (a handle into the per-frame descriptor ring, registered frames ago: cmdbuf.c)
                extern uint32_t g_texreg_frame[1 << 20];
                extern uint16_t g_texreg_count[1 << 20];
                uint32_t now = (uint32_t)renderer_present_count();
                static int nlog;
                for (uint64_t i = 0; i < r->x[2]; i++) {
                    uint64_t h;
                    memcpy(&h, (uint8_t *)x + i * 8, 8);
                    uint32_t slot = (uint32_t)(h & 0xFFFFF);
                    static uint32_t wlast;
                    if (atoi(ENV("NX_LOG_TEXREG")) == (int)slot && wlast != now) {
                        wlast = now;
                        LOG("[texreg] bind (executed) frame %u stage %llu binding %llu: slot %u registered at %u (rec %p)\n", now,
                            (unsigned long long)r->x[0], (unsigned long long)(r->x[1] + i), slot, g_texreg_frame[slot], (void *)r);
                    }
                    const char *fr = ENV("NX_TEXREG_FRAME");  // (every stale bind of that one frame, not just the first 200)
                    bool all = fr && (uint32_t)atoi(fr) == now;
                    if (g_texreg_count[slot] >= 2 && now - g_texreg_frame[slot] > 2 && (all || nlog++ < 200))
                        LOG("[texreg] STALE at exec: frame %u stage %llu binding %llu handle %llx: slot %u last registered at frame %u (rec %p)\n",
                            now, (unsigned long long)r->x[0], (unsigned long long)(r->x[1] + i), (unsigned long long)h, slot,
                            g_texreg_frame[slot], (void *)r);
                }
            }
            break;
        case CMD_BIND_IMAGES:
            for (uint64_t i = 0; i < r->x[2] && r->x[1] + i < 8 && r->x[0] < 6; i++) memcpy(&st.img[r->x[0]][r->x[1] + i], (uint8_t *)x + i * 8, 8);
            break;
        case CMD_BIND_SEPARATE_TEXTURES:
            for (uint64_t i = 0; i < r->x[2] && r->x[1] + i < 128 && r->x[0] < 6; i++) memcpy(&st.septex[r->x[0]][r->x[1] + i], (uint8_t *)x + i * 8, 8);
            break;
        case CMD_BIND_SEPARATE_SAMPLERS:
            for (uint64_t i = 0; i < r->x[2] && r->x[1] + i < 32 && r->x[0] < 6; i++) memcpy(&st.sepsmp[r->x[0]][r->x[1] + i], (uint8_t *)x + i * 8, 8);
            break;
        case CMD_SET_TEXTURE_POOL: st.tpool = (NvnDescPool *)(uintptr_t)r->x[0]; break;
        case CMD_SET_SAMPLER_POOL: st.spool = (NvnDescPool *)(uintptr_t)r->x[0]; break;
        case CMD_SET_RENDER_TARGETS: {
            const struct { uint64_t tex[8]; NvnTextureView views[8]; uint8_t has_view[8]; uint64_t depth;
                           NvnTextureView dview; uint8_t has_dview; } *rt = x;
            RtState prev = st.rt;  // (the same targets again: keep the pass)
            memset(&st.rt, 0, sizeof st.rt);
            st.rt.ncolor = (int)r->x[0] > 8 ? 8 : (int)r->x[0];
            for (int i = 0; i < st.rt.ncolor; i++) {
                st.rt.color[i] = (NvnTexture *)(uintptr_t)rt->tex[i];
                st.rt.cview[i] = rt->views[i];
                st.rt.has_cview[i] = rt->has_view[i];
            }
            st.rt.depth = (NvnTexture *)(uintptr_t)rt->depth;
            st.rt.dview = rt->dview;
            st.rt.has_dview = rt->has_dview;
            if (memcmp(&prev, &st.rt, sizeof prev)) st.rt_dirty = true;
            if (st.rt_dirty && (pass_open || scanning) && tbdr_on() && rt_part_of_pass()) { st.rt_dirty = false; stat_pass_kept++; }
            break;
        }
        case CMD_SET_VIEWPORTS:
            for (uint64_t i = 0; i < r->x[1] && r->x[0] + i < 16; i++) memcpy(st.viewport[r->x[0] + i], (uint8_t *)x + i * 16, 16);
            break;
        case CMD_SET_SCISSORS:
            for (uint64_t i = 0; i < r->x[1] && r->x[0] + i < 16; i++) memcpy(st.scissor[r->x[0] + i], (uint8_t *)x + i * 16, 16);
            break;
        case CMD_SET_DEPTH_RANGES:
            for (uint64_t i = 0; i < r->x[1] && r->x[0] + i < 16; i++) memcpy(st.depth_range[r->x[0] + i], (uint8_t *)x + i * 8, 8);
            break;
        case CMD_SET_BLEND_COLOR: memcpy(st.blend_color, x, 16); break;
        case CMD_SET_STENCIL: {
            int face = (int)r->x[0];
            for (int f = 0; f < 2; f++) {
                if (!(face & (1 << f))) continue;
                if (r->x[6] == 0) st.stencil_ref[f] = (uint32_t)r->x[1];
                else if (r->x[6] == 1) st.stencil_mask[f] = (uint32_t)r->x[1];
                else st.stencil_vmask[f] = (uint32_t)r->x[1];
            }
            break;
        }
        case CMD_SET_POLYGON_OFFSET: memcpy(st.poly_offset, r->f, sizeof st.poly_offset); break;
        case CMD_SET_ALPHA_REF: st.alpha_ref = r->f[0]; break;
        case CMD_SET_POINT_SIZE: st.point_size = r->f[0]; break;
        case CMD_SET_PRIMITIVE_RESTART: st.prim_restart = r->x[0] != 0; st.restart_index = (uint32_t)r->x[1]; break;
        case CMD_SET_DEPTH_CLAMP: st.depth_clamp = r->x[0] != 0; break;
        case CMD_SET_COPY_STRIDES: st.copy_row_stride = r->x[0]; st.copy_image_stride = r->x[1]; break;
        case CMD_CLEAR_COLOR: {
            int index = (int)r->x[0];
            if (index < st.rt.ncolor && st.rt.color[index]) clear(index, (int)r->x[5], x, (uint32_t)r->x[2], false, 0, false, 0, 0);
            break;
        }
        case CMD_CLEAR_TEXTURE: {  // a render-target clear of the texture alone
            snap_epoch++;
            const struct { uint64_t tex; NvnTextureView view; uint8_t has_view; int32_t region[6]; float color[4]; } *ct = x;
            NvnTexture *t = (NvnTexture *)(uintptr_t)ct->tex;
            if (!t) break;
            if (npend && t->backend) mtl_clear_flush(t->backend);
            RtState saved = st.rt;
            int32_t sc[4];
            memcpy(sc, st.scissor[0], sizeof sc);
            mtl_end_encoders();
            memset(&st.rt, 0, sizeof st.rt);
            st.rt.ncolor = 1;
            st.rt.color[0] = t;
            if (ct->has_view) { st.rt.cview[0] = ct->view; st.rt.has_cview[0] = 1; }
            st.rt_dirty = true;
            const int32_t *rg = ct->region;
            if (rg[3] > 0 && rg[4] > 0) { st.scissor[0][0] = rg[0]; st.scissor[0][1] = rg[1]; st.scissor[0][2] = rg[3]; st.scissor[0][3] = rg[4]; }
            else { st.scissor[0][0] = st.scissor[0][1] = 0; st.scissor[0][2] = st.scissor[0][3] = 16384; }
            clear(0, (int)r->x[6], ct->color, (uint32_t)r->x[4] ? (uint32_t)r->x[4] : 0xF, false, 0, false, 0, 0);
            mtl_end_encoders();
            st.rt = saved;
            memcpy(st.scissor[0], sc, sizeof sc);
            st.rt_dirty = true;
            break;
        }
        case CMD_CLEAR_DEPTH_STENCIL:
            if (st.rt.depth) {
                bool has_stencil = renderer_format_has_stencil(st.rt.depth->format);
                clear(-1, 0, NULL, 0, r->x[0] != 0, r->f[0], has_stencil && r->x[2] != 0, (uint32_t)r->x[1], (uint32_t)r->x[2]);
            }
            break;
        case CMD_BARRIER: barrier_seq++; break;
        case CMD_DISPATCH: dispatch_compute((uint32_t)r->x[0], (uint32_t)r->x[1], (uint32_t)r->x[2]); break;
        case CMD_DRAW_ARRAYS: draw(r, false); break;
        case CMD_DRAW_ELEMENTS: draw(r, true); break;
        case CMD_UPDATE_UNIFORM_BUFFER:
            if (g_fc_on | g_fc_replay) fc_mem(r->x[0] + r->x[2], r->x[3]);
            memcpy((void *)GP(r->x[0] + r->x[2]), x, r->x[3]);
            guest_copy_written(r->x[0] + r->x[2], r->x[3]);  // (copies of constant buffers it falls in are stale now)
            break;
        case CMD_FENCE_SYNC: {
            extern void nvn_sync_set_seq(uint64_t guest, uint64_t seq);
            if (r->x[0]) nvn_sync_set_seq(r->x[0], renderer_fence_seq());
            break;
        }
        case CMD_SIGNAL_EVENT: if (r->x[0]) {  // (event, mode, location, flags, value) now, at translation: the Vulkan
            uint32_t *p = (uint32_t *)GP(*(const uint64_t *)GP(r->x[0]));  // backend waits for the GPU (exec.c ev_push)
            *p = r->x[1] == 1 ? *p + (uint32_t)r->x[4] : (uint32_t)r->x[4];
            break;
        }
        case CMD_REPORT_COUNTER: {  // the host clock (the game times its GPU work with these: frame pacing above)
            uint64_t *out = (uint64_t *)GP(r->x[1]);
            if (!out) break;
            out[0] = 0;
            out[1] = ns_to_gpu_ticks(plat_now_ns());
            static uint64_t *prev_out;
            out[1] = pace_end_counter(prev_out, out, out[1]);
            prev_out = out;
            break;
        }
        case CMD_COPY_TEXTURE_TO_TEXTURE: { const TexRefRec *t = x; copy_texture(&t[0], &t[1], r->x[6]); break; }
        case CMD_DOWNSAMPLE: { const TexRefRec *t = x; copy_texture(&t[0], &t[1], 1); break; }
        case CMD_COPY_BUFFER_TO_TEXTURE: copy_buffer_to_texture(r->x[0], x); break;
        case CMD_COPY_TEXTURE_TO_BUFFER: copy_texture_to_buffer(x, r->x[3]); break;
        case CMD_COPY_BUFFER_TO_BUFFER: {  // on the GPU's timeline, in guest memory, where both sides can be wrapped
            uint64_t so = 0, dof = 0;
            id<MTLBuffer> sb = r->x[0] % 4 == 0 ? mtl_guest_read(r->x[0], r->x[2], &so) : nil;
            id<MTLBuffer> db = sb && r->x[1] % 4 == 0 && r->x[2] % 4 == 0 ? mtl_guest_buffer(r->x[1], r->x[2], &dof) : nil;
            if (sb && db) {
                st.rt_dirty = true;
                gpu_wrote(r->x[1], r->x[2]);
                [mtl_blit() copyFromBuffer:sb sourceOffset:so toBuffer:db destinationOffset:dof size:r->x[2]];
            } else {
                if (g_fc_on | g_fc_replay) { fc_mem(r->x[0], r->x[2]); fc_mem(r->x[1], r->x[2]); }
                renderer_flush();
                memmove((void *)GP(r->x[1]), (void *)GP(r->x[0]), r->x[2]);
            }
            break;
        }
        default: break;
        }
        p += r->size;
    }
}

void backend_execute(uint64_t handle) {
    @autoreleasepool {
        uint64_t t0 = SDL_GetTicksNS();
        if (g_fc_on) fc_submit_begin();
        static bool started;
        if (!started) { started = true; ahead_start(); }
        ub_begin(handle);
        scan_handle = cmd_resolve(handle);
        scan_st = st;
        exec_list(cmd_resolve(handle), 0);
        scan_handle = 0;
        mtl_submit();
        if (g_fc_on) fc_submit_end();
        stat_exec_ns += SDL_GetTicksNS() - t0;
    }
}

void backend_pool_created(uint64_t addr, uint64_t size, uint32_t flags) { (void)addr, (void)size, (void)flags; }

void mtl_exec_init(void) {
    st_defaults();
    ss_forget();
}

void mtl_exec_reset(void) {
    while (npend) pend_drop(npend - 1);
    for (uint64_t c = 0; c < NGCH; c++) { [gch[c] release]; gch[c] = nil; gch_tried[c] = 0; }
    for (int i = 0; i < nspans; i++) [spans[i].buf release];
    nspans = 0;
    st_defaults();
}
