// Executes recorded NVN command lists with Vulkan (port of renderer.m; same structure, same behaviour).
#include <SDL3/SDL_atomic.h>
#include <SDL3/SDL_cpuinfo.h>
#include <SDL3/SDL_timer.h>
#include <float.h>
#include <math.h>
#include <stdarg.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "../astc.h"
#include "../capture.h"
#include "../las_compat.h"
#include "../redline.h"
#include "shaders.h"
#include "vk.h"
#include "ngx_vk.h"
#include "../renderer.h"
#include "../../waits64.h"


static uint64_t stat_draws, stat_skipped, stat_passes, stat_dispatches, stat_wait_ns, stat_flushes, stat_feedback_copies;
static uint64_t stat_fb_direct, stat_fb_breaks;  // (NX_VK_FEEDBACK=direct: attachments sampled in place, passes restarted for it)
static uint64_t stat_upload_bytes;
static void amem_base_init(void);  // (global memory in the alias region: below gmem_info)
static bool gmem_mode(void);       // (the heap in chunks or whole: below)
// NX_LOG_SKIPS=1: the first few skipped draws / dispatches of each kind (by the exec.c line that skipped them)
static void skip_note(int line) {
    static int on = -1, counts[8192];
    if (on < 0) on = getenv("NX_LOG_SKIPS") != NULL;
    if (on && line < 8192 && (counts[line]++ < 3 || counts[line] % 2000 == 0))
        LOG("[skip] exec.c:%d (%d so far)\n", line, counts[line]);
}
// why: the draws table's reason (frame capture / replay: capture.h), "exec.c:<line>" when not given
static const char *fc_skip_why;
static const char *skip_why(const char *why, int line) {
    static char b[32];
    if (*why) return why;
    snprintf(b, sizeof b, "exec.c:%d", line);
    return b;
}
#define SKIP_DRAW(...) do { stat_skipped++; skip_note(__LINE__); fc_skip_why = skip_why("" __VA_ARGS__, __LINE__); } while (0)

// A draw whose shaders / pipeline are still building is skipped - harmless when its target is drawn again next frame,
// but a target drawn once or now and then keeps the gap for good: Captain Toad renders a level's colour-grading LUT
// (8x8x8, eight slices as eight targets) once when the level loads, and a skipped draw left the LUT, and with it the
// whole tone-mapped scene, black. Such draws wait for the build instead: a target not drawn to in the previous frame.
static uint64_t stat_waited_draws;
static bool rt_every_frame(NvnTexture *t, uint64_t now) {  // now: present count + 1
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
// waits for a build (state 0 -> 1 ready / 2 failed); true: ready
// NX_VK_PROF=1: render-thread time per category in the fps log (exec = whole command lists, draw = draw(),
// sets = descriptor sets incl. cbuf copies, vtx = index scan + vertex copies, submit = vkQueueSubmit2)
static int prof = -1;
static uint64_t prof_exec, prof_draw, prof_sets, prof_vtx, prof_submit, prof_pre, prof_key, prof_dyn, prof_tex, prof_up, prof_gpu;
static VkQueryPool prof_qp;
static uint64_t cum_exec, cum_wait, cum_draws, cum_submits;  // (profiling) never reset: hitch log
static uint32_t prof_end_line[4096];  // passes ended, by the exec.c line that ended them (0: submit / present)
uint64_t prof_views_created;  // textures.c vk_image_view cache misses
// (NX_VK_PROF) transient bytes by what they hold: UPK(kind, allocation) tags them
enum { UPK_OTHER, UPK_UBO, UPK_C1, UPK_DRV, UPK_TEX, UPK_SUP, UPK_VTX, UPK_IDX, UPK_N };
static const char *const upk_name[UPK_N] = {"other", "ubo", "c1", "drv", "tex", "support", "vertex", "index"};
static uint64_t upk_bytes[UPK_N], upk_n[UPK_N];
static int up_kind;
#define UPK(k, e) ({ up_kind = (k); __typeof__(e) upk_r_ = (e); up_kind = UPK_OTHER; upk_r_; })
uint64_t prof_up_ns = ~0ull;  // textures.c upload checks (~0: profiling off)
#define PROF_T0() uint64_t prof_t0_ = prof ? SDL_GetTicksNS() : 0
#define PROF_ADD(v) do { if (prof) v += SDL_GetTicksNS() - prof_t0_; } while (0)
static _Atomic int stat_compiles;
static _Atomic uint64_t stat_shader_ns, stat_pipe_ns;  // time building programs (translate + SPIR-V + modules) / pipelines
static _Atomic int stat_pipes_new;  // pipelines created since the pipeline cache was last saved
static _Atomic int warm_dirty;  // (programs made ahead: this run noted new ones - saved with the pipeline cache)
static _Atomic int stat_pipes_cached;  // pipelines taken from the cache at once (build_pipeline cache_only), per stats line
static uint64_t op_counts[CMD_COUNT];
bool g_debug_frame;
static char stats_text[2048];
void vk_collect_dead(void);

// ================================================================== submissions
// A submission = optional upload command buffer + the main one, signalling the timeline with its number.
#define SUBS 8
typedef struct {
    VkCommandBuffer main, upload;
    bool main_begun, upload_begun, ts;  // ts: GPU timestamps written (profiling)
    uint64_t seq;
    VkDescriptorPool pools[16];
    int npools, cur_pool;
} Sub;
static Sub subs[SUBS];
static int cur_sub;
static void ss_forget(void);
static uint64_t submit_seq;  // last submitted
static pthread_mutex_t seq_lock = PTHREAD_MUTEX_INITIALIZER;
static bool in_pass;
static bool pass_layered, pass_want_layered;
static NvnTexture *g_fstex_src;              // (NX_LOG_FS_TEX: the composite's largest input, and how often it was drawn)
static int g_fstex_passes, g_fstex_draws;  // (the pass has every layer of its targets: a geometry stage's draws)
static uint64_t g_pass_seq = 1, g_all_written;  // (passes begun, each after a full barrier; NX_VK_FEEDBACK=direct)
static uint64_t g_last_submit_ns;  // (NX_VK_CHUNK_MS)
static void occ_cmd_begin(VkCommandBuffer cb);   // (occlusion counters / conditional rendering, below)
static void occ_pass_end(void);
static bool occ_pass_records(void), occ_flush_records(void);  // (they would record something)
static void occ_flush(VkCommandBuffer cb);

uint64_t vk_completed_seq(void) {
    uint64_t v = 0;
    vkGetSemaphoreCounterValue(g_vk.dev, g_vk.timeline, &v);
    return v;
}

// (NX_VK_PROF) waits on the GPU by cause: the caller names it in wait_why just before waiting
static __thread const char *wait_why;
static struct { const char *why; uint64_t ns, n; } wait_tab[12];
static pthread_mutex_t wait_tab_lock = PTHREAD_MUTEX_INITIALIZER;
static void wait_account(uint64_t ns) {
    const char *why = wait_why ? wait_why : "other";
    wait_why = NULL;
    pthread_mutex_lock(&wait_tab_lock);
    for (int i = 0; i < 12; i++)
        if (!wait_tab[i].why || wait_tab[i].why == why) { wait_tab[i].why = why; wait_tab[i].ns += ns; wait_tab[i].n++; break; }
    pthread_mutex_unlock(&wait_tab_lock);
}

static void cq_resolve_done(uint64_t done);

void vk_wait_seq(uint64_t seq) {
    if (!seq) { wait_why = NULL; return; }
    VkSemaphoreWaitInfo wi = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, .semaphoreCount = 1, .pSemaphores = &g_vk.timeline,
                              .pValues = &seq};
    uint64_t t0 = SDL_GetTicksNS();
    VkResult r = vkWaitSemaphores(g_vk.dev, &wi, 10ull * 1000000000ull);
    stat_wait_ns += SDL_GetTicksNS() - t0;
    cum_wait += SDL_GetTicksNS() - t0;
    wait_account(SDL_GetTicksNS() - t0);
    if (nx_wait_thread == 1) nx_wait_add(NXW_BACKEND_GPU, SDL_GetTicksNS() - t0);
    if (r == VK_TIMEOUT) LOG("[vk] GPU did not finish submission %llu within 10 s (device lost?)\n", (unsigned long long)seq);
    else if (r == VK_SUCCESS) cq_resolve_done(seq);  // (the game reads its timing counters after waiting)
    else {
        extern void vk_devlost_dump(void);
        vk_devlost_dump();
        vk_device_fault_report();
        FATAL("vkWaitSemaphores: %d (device lost)\n", r);
    }
}

uint64_t vk_pending_seq(void) { return submit_seq + 1; }

// ---- the game's GPU timing counters (nvnCommandBufferReportCounter, two per frame)
// The game times its GPU work with these and drops to 30 fps when frames look slow. They used to get the host clock
// at translation time, so our command translation counted as GPU time: busy scenes (outdoors, ~400 draws) looked slow
// and the game locked itself at 30 even on fast GPUs, at any resolution. Now each counter also records a GPU
// timestamp at its place in the command stream; once that submission is done (the game waits on its fence before
// reading - on the Switch the GPU writes them too) the GPU time replaces the provisional host value, in the host
// clock's terms (offset calibrated at each resolve: a timestamp can't be later than the moment its submission is seen
// done). NX_VK_COUNTER=cpu: host clock only; =frozen: one value per presented frame (test); =legacy: the host
// clock in ns instead of GPU ticks, as before (test: reproduces the locked 30).
#define CQ_MAX 64
typedef struct { VkQueryPool pool; uint32_t n; uint64_t seq; uint64_t *out[CQ_MAX]; } CounterQ;
static CounterQ cq[SUBS];
static pthread_mutex_t cq_lock = PTHREAD_MUTEX_INITIALIZER;
static int64_t cq_offset;  // host ns - GPU ns (the smallest seen)
// Counter timestamps are in the Switch GPU's ticks (614.4 MHz): the game converts the difference to ns itself
// (x 625 / 384). Writing ns made every GPU time look 1.63x as long.
static uint64_t ns_to_gpu_ticks(uint64_t ns) { return (uint64_t)((unsigned __int128)ns * 384 / 625); }
static bool cq_calibrated;
static int counter_mode = -1;  // 0 cpu, 1 frozen, 2 gpu
static uint64_t stat_counters_gpu;

static int vk_counter_mode(void) {
    if (counter_mode < 0) {
        const char *e = getenv("NX_VK_COUNTER");
        counter_mode = e && !strcmp(e, "cpu") ? 0 : e && !strcmp(e, "frozen") ? 1 : e && !strcmp(e, "legacy") ? 3 : 2;
        if (counter_mode == 2 && !g_vk.props.limits.timestampComputeAndGraphics) counter_mode = 0;
    }
    return counter_mode;
}

// ---- frame pacing: the game's own 30 fps mode when we can't hold 60
// The game advances its world one fixed step per frame in its 60 fps mode, and two steps per frame in its 30 fps mode
// (measured: Link walks twice as far per frame there) - so a 60-mode frame that takes 20 ms plays in slow motion, while
// the 30 mode plays at full speed. The game picks its mode from these counters (GPU time per frame), as on the Switch;
// but our frames can be slow for reasons its GPU time doesn't show (command translation, a slower CPU). So each
// presented frame's busy time is measured (present to present, minus the time the presenting thread was blocked in
// kernel waits and sleeps: idle - the game waits for vsync through its own threads); when
// frames don't fit 60 (12 of the last 60 over 16.2 ms), the counters report a frame of at least PACE_SLOW_NS: the game
// takes its 30 fps mode, at full speed. Back to the real times after 2 s with headroom (busy under 13 ms on average,
// at most 2 of the last 60 frames over). The game itself also tries 60 again now and then.
// NX_PACE=0: off.
#define PACE_SLOW_NS 20000000ull
extern __thread uint64_t g_blocked_ns;  // kernel.c: this thread's time blocked in waits / sleeps
static bool pace_slow;
static uint64_t stat_pace_over;

void vk_pace_frame(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("NX_PACE"); on = !e || atoi(e) != 0; }
    static uint64_t last, last_wait;
    static uint8_t over[60];
    static int idx, nover, calm;
    static double avg;  // busy ms, moving average (~20 frames)
    uint64_t now = plat_now_ns(), w = g_blocked_ns;
    uint64_t p = now - last, wt = w - last_wait;
    bool first = !last;
    last = now, last_wait = w;
    if (first || p > 100000000ull) return;  // (loading, a hitch: not a pace)
    double busy = (p > wt ? p - wt : 0) / 1e6;
    avg = avg ? avg + (busy - avg) * 0.05 : busy;
    static int log = -1;  // NX_LOG_PACE=1: each frame's period, vsync wait and busy time
    if (log < 0) log = getenv("NX_LOG_PACE") != NULL;
    if (log) LOG("[pace] period %.2f blocked %.2f busy %.2f ms\n", p / 1e6, wt / 1e6, busy);
    int o = busy > 16.2;
    stat_pace_over += o;
    nover += o - over[idx];
    over[idx] = (uint8_t)o;
    idx = (idx + 1) % 60;
    if (!on) return;  // (measured and counted all the same: NX_LOG_PACE, the stats)
    if (!pace_slow && nover >= 12) {
        pace_slow = true, calm = 0;
        LOG("[pace] frames don't fit 60 fps (%d of the last 60 over 16.2 ms busy): the game's 30 fps mode\n", nover);
    } else if (pace_slow) {
        // headroom: busy well under a 60 fps frame on average, hardly a frame over (single spikes are normal play)
        calm = avg < 13.0 && nover <= 2 ? calm + 1 : 0;
        if (calm >= 120) {
            pace_slow = false, nover = 0;
            memset(over, 0, sizeof over);
            LOG("[pace] 2 s with headroom: back to the game's own choice\n");
        }
    }
}

// a pair's end counter (the 16 bytes after its start) is at least PACE_SLOW_NS after it while pace_slow
static uint64_t pace_end_counter(const uint64_t *start_entry, const uint64_t *entry, uint64_t value) {
    if (!pace_slow || !start_entry || (const uint8_t *)entry - (const uint8_t *)start_entry != 16) return value;
    uint64_t min = start_entry[1] + ns_to_gpu_ticks(PACE_SLOW_NS);
    return value < min ? min : value;
}

// ---- nvnCommandBufferSignalEvent: the value reaches the event's memory once the GPU is done with the work before it
// (the submission it was translated into). Games poll it (nvnEventGetValue) to know which frames' resources they may
// reuse: Unreal's NVN RHI gives its freed texture IDs back that way - never written, its pool of 524288 ran out after
// a few minutes ("The TextureID pool has run out", Pikmin 4). Mode 0 writes the value, 1 adds it.
typedef struct { uint64_t addr, seq; uint32_t mode, value; } PendingEvent;
#define EV_MAX 256
static PendingEvent ev_q[EV_MAX];
static int ev_n;
static pthread_mutex_t ev_lock = PTHREAD_MUTEX_INITIALIZER;
static void ev_write(const PendingEvent *e) {
    uint32_t *p = (uint32_t *)GP(e->addr);
    *p = e->mode == 1 ? *p + e->value : e->value;
}
static void ev_done(uint64_t done) {  // every event whose submission is done, in the order they were signalled
    if (!__atomic_load_n(&ev_n, __ATOMIC_RELAXED)) return;
    pthread_mutex_lock(&ev_lock);
    int k = 0;
    for (int i = 0; i < ev_n; i++)
        if (ev_q[i].seq <= done) ev_write(&ev_q[i]);
        else ev_q[k++] = ev_q[i];
    ev_n = k;
    pthread_mutex_unlock(&ev_lock);
}
static void ev_push(uint64_t event, uint32_t mode, uint32_t value, uint64_t seq) {
    if (!event) return;
    pthread_mutex_lock(&ev_lock);
    if (ev_n == EV_MAX) {  // (full - nobody polls: the oldest now)
        ev_write(&ev_q[0]);
        memmove(ev_q, ev_q + 1, sizeof ev_q[0] * --ev_n);
    }
    PendingEvent e = {.addr = *(const uint64_t *)GP(event), .seq = seq, .mode = mode, .value = value};
    ev_q[ev_n++] = e;
    pthread_mutex_unlock(&ev_lock);
    static int n;  // (debug) NX_LOG_EVENTS: cmdbuf.c / objects.c log the game's side
    if (getenv("NX_LOG_EVENTS") && n++ < 200)
        LOG("[event] SignalEvent executed: memory %llx value %u, submission %llu (done: %llu)\n",
            (unsigned long long)e.addr, value, (unsigned long long)seq, (unsigned long long)vk_completed_seq());
}
// (objects.c nvnEventGetValue) the events of the submissions the GPU has finished since
void renderer_events_poll(void) { ev_done(vk_completed_seq()); }
// (objects.c nvnEventGetValue) an event's signal is in work not handed to the GPU yet (the submission being built: we
// send several of the game's submits at once). The game polling for it would wait forever - Pikmin 4's RHI spun at
// its frame end, waiting for a texture-ID batch, on the loading screen; the caller submits.
bool renderer_events_unsubmitted(void) {
    if (!__atomic_load_n(&ev_n, __ATOMIC_RELAXED)) return false;
    pthread_mutex_lock(&seq_lock);
    uint64_t s = submit_seq;
    pthread_mutex_unlock(&seq_lock);
    pthread_mutex_lock(&ev_lock);
    bool any = false;
    for (int i = 0; i < ev_n && !any; i++) any = ev_q[i].seq > s;
    pthread_mutex_unlock(&ev_lock);
    return any;
}

static void cq_resolve(int i) {  // (cq_lock held) submission slot i is done: its counters get their GPU times
    CounterQ *q = &cq[i];
    if (!q->n) return;
    uint64_t t[CQ_MAX];
    if (vkGetQueryPoolResults(g_vk.dev, q->pool, 0, q->n, sizeof t, t, 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
        double per = g_vk.props.limits.timestampPeriod;
        int64_t cand = (int64_t)plat_now_ns() - (int64_t)((double)t[q->n - 1] * per);
        if (!cq_calibrated || cand < cq_offset) cq_offset = cand, cq_calibrated = true;
        static int log = -1;  // NX_LOG_COUNTER=1: the host (provisional) and GPU times of each counter
        if (log < 0) log = getenv("NX_LOG_COUNTER") != NULL;
        for (uint32_t k = 0; k < q->n; k++) {
            uint64_t gpu = ns_to_gpu_ticks((uint64_t)((int64_t)((double)t[k] * per) + cq_offset));
            if (log) LOG("[counter] seq %llu #%u at %llx host %.3f gpu %.3f ms\n", (unsigned long long)q->seq, k,
                         (unsigned long long)(uintptr_t)q->out[k], q->out[k][1] * 625.0 / 384 / 1e6, gpu * 625.0 / 384 / 1e6);
            q->out[k][1] = pace_end_counter(k ? q->out[k - 1] : NULL, q->out[k], gpu);
        }
        stat_counters_gpu += q->n;
    }
    q->n = 0;
}

static void cq_resolve_done(uint64_t done) {  // every slot whose submission is done
    ev_done(done);
    pthread_mutex_lock(&cq_lock);
    for (int i = 0; i < SUBS; i++) if (cq[i].n && cq[i].seq <= done) cq_resolve(i);
    pthread_mutex_unlock(&cq_lock);
}

static Sub *sub(void) {
    Sub *s = &subs[cur_sub];
    if (s->seq != submit_seq + 1) {  // slot reused: its previous submission must be done
        wait_why = "ring slot";
        vk_wait_seq(s->seq);
        cq_resolve_done(s->seq);
        if (s->ts) {  // (profiling) GPU time of that submission
            uint64_t t[2];
            if (vkGetQueryPoolResults(g_vk.dev, prof_qp, (uint32_t)cur_sub * 2, 2, sizeof t, t, 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS && t[1] > t[0])
                prof_gpu += (uint64_t)((double)(t[1] - t[0]) * g_vk.props.limits.timestampPeriod);
            s->ts = false;
        }
        for (int i = 0; i < s->npools; i++) vkResetDescriptorPool(g_vk.dev, s->pools[i], 0);
        s->cur_pool = 0;
        s->seq = submit_seq + 1;
        s->main_begun = s->upload_begun = false;
    }
    return s;
}

static void begin_cb(VkCommandBuffer *cb, bool *begun, VkCommandPool pool) {
    if (*begun) return;
    if (!*cb) {
        VkCommandBufferAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool,
                                          .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
        VK_CHECK(vkAllocateCommandBuffers(g_vk.dev, &ai, cb));
    }
    VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    VK_CHECK(vkBeginCommandBuffer(*cb, &bi));
    *begun = true;
}

static void gp_mark(VkCommandBuffer cb, const char *fmt, ...);
static int rq_mode = -1;  // (NX_VK_RECORDER, below)
static bool rq_on(void);
static void rq_sync(void);
static void rq_new_cb(VkCommandBuffer cb);
static VkCommandBuffer vk_cmd_raw(void);
VkCommandBuffer vk_cmd(void) {  // (the main command buffer, to record into here: the recorder's queue done first)
    if (rq_mode > 0) rq_sync();
    return vk_cmd_raw();
}
static VkCommandBuffer vk_cmd_raw(void) {
    Sub *s = sub();
    if (!s->main_begun) {
        begin_cb(&s->main, &s->main_begun, g_vk.pool);
        if (rq_mode > 0) rq_new_cb(s->main);
        ss_forget();  // (a new command buffer starts with no state)
        occ_cmd_begin(s->main);
        if (vk_counter_mode() == 2) {  // this slot's timing counter queries (reset outside any render pass)
            CounterQ *q = &cq[cur_sub];
            if (!q->pool) {
                VkQueryPoolCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP,
                                            .queryCount = CQ_MAX};
                if (vkCreateQueryPool(g_vk.dev, &qi, NULL, &q->pool) != VK_SUCCESS) q->pool = VK_NULL_HANDLE;
            }
            pthread_mutex_lock(&cq_lock);
            q->n = 0;  // (resolved when the slot was freed: sub())
            q->seq = s->seq;
            pthread_mutex_unlock(&cq_lock);
            if (q->pool) vkCmdResetQueryPool(s->main, q->pool, 0, CQ_MAX);
        }
        gp_mark(s->main, "(submission start; includes GPU idle before it)");
        if (prof && prof_qp) {
            vkCmdResetQueryPool(s->main, prof_qp, (uint32_t)cur_sub * 2, 2);
            vkCmdWriteTimestamp2(s->main, VK_PIPELINE_STAGE_2_NONE, prof_qp, (uint32_t)cur_sub * 2);
            s->ts = true;
        }
    }
    return s->main;
}

VkCommandBuffer vk_upload_cmd(void) {
    Sub *s = sub();
    if (!s->upload_begun) {
        static VkCommandPool up_pool;  // (a pool is used by one thread at a time: the main command buffers' may be the recorder's)
        if (!up_pool) {
            VkCommandPoolCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                          .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = g_vk.qfam};
            VK_CHECK(vkCreateCommandPool(g_vk.dev, &pi, NULL, &up_pool));
        }
        begin_cb(&s->upload, &s->upload_begun, up_pool);
        // after everything submitted before it: a submission's commands may start while the previous one's still run,
        // and these copies overwrite what those may read (textures being replaced, vertex cache pages)
        vk_full_barrier(s->upload);
    }
    return s->upload;
}

void vk_full_barrier(VkCommandBuffer cb) {
    VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                           .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                           .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    vkCmdPipelineBarrier2(cb, &di);
}

// Within a pass: what its draws so far wrote to the attachments can be read, at the same pixel, by those after
// (VK_KHR_dynamic_rendering_local_read allows a barrier there, between these stages only).
static void pass_barrier(VkCommandBuffer cb) {
    VkPipelineStageFlags2 stages = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
                                   VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
    VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = stages, .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT,
                           .dstStageMask = stages, .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .dependencyFlags = VK_DEPENDENCY_BY_REGION_BIT,
                           .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    vkCmdPipelineBarrier2(cb, &di);
}

// ================================================================== NX_VK_RECORDER=1: the draws' Vulkan calls on a thread of their own
// About half of translating a frame is the driver's (allocating and writing descriptor sets, the vkCmd* calls) and a
// third ours. With this on, the draw path (passes, barriers, pipeline and dynamic state, descriptor sets, vertex / index
// buffers, draws) only queues those calls (rc_*), and a recorder thread makes them in order, into the same command
// buffer; everything else that records (vk_cmd), allocates sets on the translating thread or submits first waits for
// the queue to empty, so the order stays the one the translation chose.
enum { RQ_CB, RQ_WRAP, RQ_BEGIN_RENDERING, RQ_END_RENDERING, RQ_BARRIER, RQ_PASS_BARRIER, RQ_PIPE, RQ_DT, RQ_DW, RQ_DOP, RQ_STEN, RQ_SFACE,
       RQ_BC, RQ_CULL, RQ_FF, RQ_TOPO, RQ_PRE, RQ_DBE, RQ_DB, RQ_VP, RQ_SC, RQ_SETS, RQ_PUSH, RQ_IB, RQ_VB2, RQ_VB, RQ_DRAW,
       RQ_DRAWI, RQ_DRAWIND, RQ_DRAWMESH, RQ_CLEAR, RQ_QBEGIN, RQ_QEND };
typedef struct { uint32_t op, size; } RqHdr;
#define RQ_SIZE (64u << 20)
static uint8_t *rq_buf;
static _Atomic uint64_t rq_head, rq_tail;  // bytes queued (translating thread), recorded (recorder)
static _Atomic int rq_sleeping;
static pthread_mutex_t rq_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t rq_cond = PTHREAD_COND_INITIALIZER;
static _Thread_local bool rq_is_recorder;
static uint64_t rq_wpos;  // (translating thread) where the entry being written goes
static VkCommandBuffer rq_rec_cb;  // (recorder) the command buffer it records into
static void *rq_thread(void *a);
static bool rq_on(void) {
    if (rq_mode < 0) {
        rq_mode = getenv("NX_VK_RECORDER") && atoi(getenv("NX_VK_RECORDER"));
        if (rq_mode) {
            rq_buf = malloc(RQ_SIZE);
            pthread_t t;
            pthread_create(&t, NULL, rq_thread, NULL);
        }
    }
    return rq_mode;
}
static void rq_sync(void) {  // (translating thread) every queued call made
    if (rq_mode <= 0 || rq_is_recorder) return;
    uint64_t h = atomic_load(&rq_head);
    if (atomic_load_explicit(&rq_tail, memory_order_acquire) >= h) return;
    uint64_t t0 = SDL_GetTicksNS();
    for (int spins = 0; atomic_load_explicit(&rq_tail, memory_order_acquire) < h; spins++)
        if (spins < 20000) SDL_CPUPauseInstruction(); else SDL_Delay(0);
    nx_wait_add(NXW_BACKEND_RECORDER, SDL_GetTicksNS() - t0);
}
static void *rq_push(uint32_t op, uint32_t size) {  // (translating thread) room for an entry; rq_commit publishes it
    size = (uint32_t)((sizeof(RqHdr) + size + 15) & ~15u);
    uint64_t h = atomic_load_explicit(&rq_head, memory_order_relaxed), at = h % RQ_SIZE;
    if (at + size > RQ_SIZE) {  // (no room before the end: a wrap entry, on from the start)
        while (h + (RQ_SIZE - at) + size - atomic_load_explicit(&rq_tail, memory_order_acquire) > RQ_SIZE) SDL_CPUPauseInstruction();
        ((RqHdr *)(rq_buf + at))->op = RQ_WRAP, ((RqHdr *)(rq_buf + at))->size = (uint32_t)(RQ_SIZE - at);
        h += RQ_SIZE - at;
        atomic_store(&rq_head, h);
        at = 0;
    }
    while (h + size - atomic_load_explicit(&rq_tail, memory_order_acquire) > RQ_SIZE) SDL_CPUPauseInstruction();
    RqHdr *e = (RqHdr *)(rq_buf + at);
    e->op = op, e->size = size;
    rq_wpos = h + size;
    return e + 1;
}
static void rq_commit(void) {
    atomic_store(&rq_head, rq_wpos);
    if (atomic_load(&rq_sleeping)) { pthread_mutex_lock(&rq_lock); pthread_cond_signal(&rq_cond); pthread_mutex_unlock(&rq_lock); }
}
#define RQ_PUT(op, T, ...) do { T *e_ = rq_push(op, sizeof(T)); *e_ = (T){__VA_ARGS__}; rq_commit(); } while (0)
typedef struct { VkBool32 v; } RqBool;
typedef struct { uint32_t v; } RqU32;
typedef struct { VkStencilFaceFlags face; uint32_t v[7]; } RqFace;
typedef struct { float v[4]; } RqF4;
typedef struct { VkViewport vp; } RqVp;
typedef struct { VkRect2D r; } RqSc;
typedef struct { VkPipeline p; } RqPipe;
typedef struct { VkPipelineLayout l; float ref; } RqPush;
typedef struct { VkBuffer b; VkDeviceSize o; VkIndexType t; } RqIb;
typedef struct { uint32_t s; VkBuffer b; VkDeviceSize o, sz; } RqVb;
typedef struct { uint32_t a, b, c, d; int32_t e; } RqDraw;
typedef struct { VkCommandBuffer cb; } RqCb;
typedef struct { VkClearAttachment a[2]; VkClearRect r; uint32_t n; } RqClear;
typedef struct { VkQueryPool pool; uint32_t idx; } RqQuery;
typedef struct { VkRenderingInfo ri; VkRenderingAttachmentInfo ca[8], da, sa; bool has_d, has_s; } RqBegin;

static void rq_record(RqHdr *e);
static void *rq_thread(void *a) {
    (void)a;
    rq_is_recorder = true;
    nx_wait_thread = 2;
    os_thread_set_name("nvn recorder (NX_VK_RECORDER)");
    os_thread_set_urgent();
    for (;;) {
        uint64_t t = atomic_load_explicit(&rq_tail, memory_order_relaxed);
        uint64_t t_idle = atomic_load(&rq_head) == t ? SDL_GetTicksNS() : 0;
        for (int spins = 0; atomic_load(&rq_head) == t;) {
            if (++spins < 4000) { SDL_CPUPauseInstruction(); continue; }
            pthread_mutex_lock(&rq_lock);
            atomic_store(&rq_sleeping, 1);
            while (atomic_load(&rq_head) == t) pthread_cond_wait(&rq_cond, &rq_lock);
            atomic_store(&rq_sleeping, 0);
            pthread_mutex_unlock(&rq_lock);
        }
        if (t_idle) nx_wait_add(NXW_RECORDER_IDLE, SDL_GetTicksNS() - t_idle);
        for (uint64_t h = atomic_load_explicit(&rq_head, memory_order_acquire); t < h;) {
            RqHdr *e = (RqHdr *)(rq_buf + t % RQ_SIZE);
            if (e->op != RQ_WRAP) rq_record(e);
            t += e->size;
            atomic_store_explicit(&rq_tail, t, memory_order_release);
        }
    }
    return NULL;
}

// The draw path's calls: made at once (recorder off) or queued
static void rc_pipe(VkPipeline p) { if (!rq_on()) vkCmdBindPipeline(vk_cmd(), VK_PIPELINE_BIND_POINT_GRAPHICS, p); else RQ_PUT(RQ_PIPE, RqPipe, p); }
static void rc_bool(int op, VkBool32 v) {
    if (rq_on()) { RQ_PUT(op, RqBool, v); return; }
    VkCommandBuffer cb = vk_cmd();
    switch (op) {
    case RQ_DT: vkCmdSetDepthTestEnable(cb, v); break;
    case RQ_DW: vkCmdSetDepthWriteEnable(cb, v); break;
    case RQ_STEN: vkCmdSetStencilTestEnable(cb, v); break;
    case RQ_PRE: vkCmdSetPrimitiveRestartEnable(cb, v); break;
    case RQ_DBE: vkCmdSetDepthBiasEnable(cb, v); break;
    }
}
static void rc_u32(int op, uint32_t v) {
    if (rq_on()) { RQ_PUT(op, RqU32, v); return; }
    VkCommandBuffer cb = vk_cmd();
    switch (op) {
    case RQ_DOP: vkCmdSetDepthCompareOp(cb, (VkCompareOp)v); break;
    case RQ_CULL: vkCmdSetCullMode(cb, (VkCullModeFlags)v); break;
    case RQ_FF: vkCmdSetFrontFace(cb, (VkFrontFace)v); break;
    case RQ_TOPO: vkCmdSetPrimitiveTopology(cb, (VkPrimitiveTopology)v); break;
    }
}
static void rq_face(VkCommandBuffer cb, VkStencilFaceFlags face, const uint32_t v[7]) {
    vkCmdSetStencilOp(cb, face, (VkStencilOp)v[0], (VkStencilOp)v[1], (VkStencilOp)v[2], (VkCompareOp)v[3]);
    vkCmdSetStencilCompareMask(cb, face, v[4]);
    vkCmdSetStencilWriteMask(cb, face, v[5]);
    vkCmdSetStencilReference(cb, face, v[6]);
}
static void rc_face(VkStencilFaceFlags face, const uint32_t v[7]) {
    if (!rq_on()) { rq_face(vk_cmd(), face, v); return; }
    RqFace *e = rq_push(RQ_SFACE, sizeof *e);
    e->face = face;
    memcpy(e->v, v, sizeof e->v);
    rq_commit();
}
static void rc_bc(const float c[4]) {
    if (!rq_on()) { vkCmdSetBlendConstants(vk_cmd(), c); return; }
    RqF4 *e = rq_push(RQ_BC, sizeof *e);
    memcpy(e->v, c, 16);
    rq_commit();
}
static void rc_db(const float f[3]) {  // (constant, clamp, slope: vkCmdSetDepthBias(f[1], f[2], f[0]))
    if (!rq_on()) { vkCmdSetDepthBias(vk_cmd(), f[1], f[2], f[0]); return; }
    RqF4 *e = rq_push(RQ_DB, sizeof *e);
    memcpy(e->v, f, 12);
    rq_commit();
}
static void rc_vp(const VkViewport *vp) { if (!rq_on()) vkCmdSetViewport(vk_cmd(), 0, 1, vp); else RQ_PUT(RQ_VP, RqVp, *vp); }
static void rc_sc(const VkRect2D *r) { if (!rq_on()) vkCmdSetScissor(vk_cmd(), 0, 1, r); else RQ_PUT(RQ_SC, RqSc, *r); }
static void rc_push(VkPipelineLayout l, float ref) {
    if (!rq_on()) vkCmdPushConstants(vk_cmd(), l, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 4, &ref);
    else RQ_PUT(RQ_PUSH, RqPush, l, ref);
}
static void rc_ib(VkBuffer b, VkDeviceSize o, VkIndexType t) { if (!rq_on()) vkCmdBindIndexBuffer(vk_cmd(), b, o, t); else RQ_PUT(RQ_IB, RqIb, b, o, t); }
static void rc_vb2(uint32_t s, VkBuffer b, VkDeviceSize o, VkDeviceSize sz) {
    if (!rq_on()) vkCmdBindVertexBuffers2(vk_cmd(), s, 1, &b, &o, &sz, NULL);
    else RQ_PUT(RQ_VB2, RqVb, s, b, o, sz);
}
static void rc_vb(uint32_t s, VkBuffer b, VkDeviceSize o) { if (!rq_on()) vkCmdBindVertexBuffers(vk_cmd(), s, 1, &b, &o); else RQ_PUT(RQ_VB, RqVb, s, b, o, 0); }
static void rc_draw(uint32_t count, uint32_t inst, uint32_t first, uint32_t base_inst) {
    if (!rq_on()) vkCmdDraw(vk_cmd(), count, inst, first, base_inst);
    else RQ_PUT(RQ_DRAW, RqDraw, count, inst, first, base_inst, 0);
}
static void rc_drawi(uint32_t count, uint32_t inst, int32_t base_vertex, uint32_t base_inst) {
    if (!rq_on()) vkCmdDrawIndexed(vk_cmd(), count, inst, 0, base_vertex, base_inst);
    else RQ_PUT(RQ_DRAWI, RqDraw, count, inst, 0, base_inst, base_vertex);
}
static PFN_vkCmdDrawMeshTasksIndirectEXT mesh_draw_indirect;
static VkBuffer mesh_ring;  // (draw_mesh: an indirect draw's { x, y, z })
static VkDeviceSize mesh_ring_at;
static void rc_drawmesh(uint32_t groups) {
    if (mesh_ring && mesh_draw_indirect) { mesh_draw_indirect(vk_cmd(), mesh_ring, mesh_ring_at, 1, 16); return; }
    if (!rq_on()) g_vk.draw_mesh(vk_cmd(), groups, 1, 1);
    else RQ_PUT(RQ_DRAWMESH, RqDraw, groups, 0, 0, 0, 0);
}
typedef struct { VkBuffer b, cb; VkDeviceSize o, co; uint32_t n, stride, indexed; } RqInd;
static void rq_drawind(VkCommandBuffer cb, const RqInd *r) {
    if (r->cb && r->indexed) vkCmdDrawIndexedIndirectCount(cb, r->b, r->o, r->cb, r->co, r->n, r->stride);
    else if (r->cb) vkCmdDrawIndirectCount(cb, r->b, r->o, r->cb, r->co, r->n, r->stride);
    else if (r->indexed) vkCmdDrawIndexedIndirect(cb, r->b, r->o, r->n, r->stride);
    else vkCmdDrawIndirect(cb, r->b, r->o, r->n, r->stride);
}
static void rc_drawind(const RqInd *r) {
    if (!rq_on()) rq_drawind(vk_cmd(), r);
    else { RqInd *e = rq_push(RQ_DRAWIND, sizeof *e); *e = *r; rq_commit(); }
}
static void rc_clear(const RqClear *c) {
    if (!rq_on()) vkCmdClearAttachments(vk_cmd(), c->n, c->a, 1, &c->r);
    else { RqClear *e = rq_push(RQ_CLEAR, sizeof *e); *e = *c; rq_commit(); }
}
static void rq_qbegin(VkCommandBuffer cb, const RqQuery *q) {
    vkCmdBeginQuery(cb, q->pool, q->idx, g_vk.occl_precise ? VK_QUERY_CONTROL_PRECISE_BIT : 0);
}
static void rc_qbegin(VkQueryPool p, uint32_t i) { if (!rq_on()) rq_qbegin(vk_cmd(), &(RqQuery){p, i}); else RQ_PUT(RQ_QBEGIN, RqQuery, p, i); }
static void rc_qend(VkQueryPool p, uint32_t i) { if (!rq_on()) vkCmdEndQuery(vk_cmd(), p, i); else RQ_PUT(RQ_QEND, RqQuery, p, i); }
static void rc_barrier(void) { if (!rq_on()) vk_full_barrier(vk_cmd()); else { rq_push(RQ_BARRIER, 0); rq_commit(); } }
static void rc_pass_barrier(void) { if (!rq_on()) pass_barrier(vk_cmd()); else { rq_push(RQ_PASS_BARRIER, 0); rq_commit(); } }
static void rc_end_rendering(void) { if (!rq_on()) vkCmdEndRendering(vk_cmd()); else { rq_push(RQ_END_RENDERING, 0); rq_commit(); } }
static void rc_begin_rendering(const VkRenderingInfo *ri) {
    if (!rq_on()) { vkCmdBeginRendering(vk_cmd(), ri); return; }
    RqBegin *e = rq_push(RQ_BEGIN_RENDERING, sizeof *e);
    e->ri = *ri;
    memcpy(e->ca, ri->pColorAttachments, ri->colorAttachmentCount * sizeof *e->ca);
    e->has_d = ri->pDepthAttachment != NULL, e->has_s = ri->pStencilAttachment != NULL;
    if (e->has_d) e->da = *ri->pDepthAttachment;
    if (e->has_s) e->sa = *ri->pStencilAttachment;
    rq_commit();
}
// Descriptor sets (graphics): sets first..first+n-1 of a program - allocated, written and bound, by the recorder when on.
// A write's infos follow it: buffers, images or texel buffer views (kind 0 / 1 / 2).
typedef struct { uint32_t binding, count, type, kind; } RqWrite;
typedef struct { VkPipelineLayout layout; uint32_t first, n; VkDescriptorSetLayout sl[3]; uint32_t nw[3], bytes; } RqSets;
VkDescriptorSet vk_alloc_set(VkDescriptorSetLayout layout);
static void rq_sets_record(VkCommandBuffer cb, const RqSets *h) {
    const uint8_t *p = (const uint8_t *)(h + 1);
    VkDescriptorSet ds[3];
    static _Thread_local VkWriteDescriptorSet w[128];
    for (uint32_t k = 0; k < h->n; k++) {
        ds[k] = vk_alloc_set(h->sl[k]);
        for (uint32_t i = 0; i < h->nw[k]; i++) {
            const RqWrite *rw = (const RqWrite *)p;
            p += sizeof *rw;
            w[i] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds[k], .dstBinding = rw->binding,
                                          .descriptorCount = rw->count, .descriptorType = (VkDescriptorType)rw->type};
            if (rw->kind == 0) { w[i].pBufferInfo = (const VkDescriptorBufferInfo *)p; p += rw->count * sizeof(VkDescriptorBufferInfo); }
            else if (rw->kind == 1) { w[i].pImageInfo = (const VkDescriptorImageInfo *)p; p += rw->count * sizeof(VkDescriptorImageInfo); }
            else { w[i].pTexelBufferView = (const VkBufferView *)p; p += rw->count * sizeof(VkBufferView); }
        }
        if (h->nw[k]) vkUpdateDescriptorSets(g_vk.dev, h->nw[k], w, 0, NULL);
    }
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, h->layout, h->first, h->n, ds, 0, NULL);
}
static uint8_t *rq_writes_put(uint8_t *p, const VkWriteDescriptorSet *w, int n) {
    for (int i = 0; i < n; i++) {
        RqWrite *rw = (RqWrite *)p;
        p += sizeof *rw;
        rw->binding = w[i].dstBinding, rw->count = w[i].descriptorCount, rw->type = w[i].descriptorType;
        size_t sz;
        if (w[i].pBufferInfo) rw->kind = 0, sz = w[i].descriptorCount * sizeof(VkDescriptorBufferInfo), memcpy(p, w[i].pBufferInfo, sz);
        else if (w[i].pImageInfo) rw->kind = 1, sz = w[i].descriptorCount * sizeof(VkDescriptorImageInfo), memcpy(p, w[i].pImageInfo, sz);
        else rw->kind = 2, sz = w[i].descriptorCount * sizeof(VkBufferView), memcpy(p, w[i].pTexelBufferView, sz);
        p += sz;
    }
    return p;
}

static void rq_record(RqHdr *e) {  // (recorder)
    void *d = e + 1;
    VkCommandBuffer cb = rq_rec_cb;
    switch (e->op) {
    case RQ_CB: rq_rec_cb = ((RqCb *)d)->cb; break;
    case RQ_BEGIN_RENDERING: {
        RqBegin *b = d;
        b->ri.pColorAttachments = b->ca;
        b->ri.pDepthAttachment = b->has_d ? &b->da : NULL;
        b->ri.pStencilAttachment = b->has_s ? &b->sa : NULL;
        vkCmdBeginRendering(cb, &b->ri);
        break;
    }
    case RQ_END_RENDERING: vkCmdEndRendering(cb); break;
    case RQ_BARRIER: vk_full_barrier(cb); break;
    case RQ_PASS_BARRIER: pass_barrier(cb); break;
    case RQ_PIPE: vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, ((RqPipe *)d)->p); break;
    case RQ_DT: vkCmdSetDepthTestEnable(cb, ((RqBool *)d)->v); break;
    case RQ_DW: vkCmdSetDepthWriteEnable(cb, ((RqBool *)d)->v); break;
    case RQ_STEN: vkCmdSetStencilTestEnable(cb, ((RqBool *)d)->v); break;
    case RQ_PRE: vkCmdSetPrimitiveRestartEnable(cb, ((RqBool *)d)->v); break;
    case RQ_DBE: vkCmdSetDepthBiasEnable(cb, ((RqBool *)d)->v); break;
    case RQ_DOP: vkCmdSetDepthCompareOp(cb, (VkCompareOp)((RqU32 *)d)->v); break;
    case RQ_CULL: vkCmdSetCullMode(cb, (VkCullModeFlags)((RqU32 *)d)->v); break;
    case RQ_FF: vkCmdSetFrontFace(cb, (VkFrontFace)((RqU32 *)d)->v); break;
    case RQ_TOPO: vkCmdSetPrimitiveTopology(cb, (VkPrimitiveTopology)((RqU32 *)d)->v); break;
    case RQ_SFACE: rq_face(cb, ((RqFace *)d)->face, ((RqFace *)d)->v); break;
    case RQ_BC: vkCmdSetBlendConstants(cb, ((RqF4 *)d)->v); break;
    case RQ_DB: { const float *f = ((RqF4 *)d)->v; vkCmdSetDepthBias(cb, f[1], f[2], f[0]); break; }
    case RQ_VP: vkCmdSetViewport(cb, 0, 1, &((RqVp *)d)->vp); break;
    case RQ_SC: vkCmdSetScissor(cb, 0, 1, &((RqSc *)d)->r); break;
    case RQ_SETS: rq_sets_record(cb, d); break;
    case RQ_PUSH: vkCmdPushConstants(cb, ((RqPush *)d)->l, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 4, &((RqPush *)d)->ref); break;
    case RQ_IB: vkCmdBindIndexBuffer(cb, ((RqIb *)d)->b, ((RqIb *)d)->o, ((RqIb *)d)->t); break;
    case RQ_VB2: { RqVb *v = d; vkCmdBindVertexBuffers2(cb, v->s, 1, &v->b, &v->o, &v->sz, NULL); break; }
    case RQ_VB: { RqVb *v = d; vkCmdBindVertexBuffers(cb, v->s, 1, &v->b, &v->o); break; }
    case RQ_DRAW: { RqDraw *r = d; vkCmdDraw(cb, r->a, r->b, r->c, r->d); break; }
    case RQ_DRAWI: { RqDraw *r = d; vkCmdDrawIndexed(cb, r->a, r->b, r->c, r->e, r->d); break; }
    case RQ_DRAWIND: rq_drawind(cb, d); break;
    case RQ_DRAWMESH: g_vk.draw_mesh(cb, ((RqDraw *)d)->a, 1, 1); break;
    case RQ_CLEAR: { RqClear *c = d; vkCmdClearAttachments(cb, c->n, c->a, 1, &c->r); break; }
    case RQ_QBEGIN: rq_qbegin(cb, d); break;
    case RQ_QEND: vkCmdEndQuery(cb, ((RqQuery *)d)->pool, ((RqQuery *)d)->idx); break;
    }
}
static void rq_new_cb(VkCommandBuffer cb) { RQ_PUT(RQ_CB, RqCb, cb); }  // (the recorder records into it from now on)
static VkCommandBuffer rq_cb(void) {  // (draw path) the main command buffer begun - its calls go through rc_*
    return rq_mode > 0 ? vk_cmd_raw() : vk_cmd();
}

static void ring_retire(void);
void vc_flush(void);

// ---- NX_GPUPROF_AT=<frame>: GPU time per pass / dispatch / copy of that frame, logged as "[gpuprof]".
// A timestamp (ALL_COMMANDS: after everything before it) at each mark; a row = the work since the previous mark.
bool g_gpuprof_frame;
static VkQueryPool gp_qp;
static int gp_n;
#define GP_MAX 4096
static char gp_label[GP_MAX][112];
static uint32_t gp_draws[GP_MAX];
// NX_VK_DEVLOST_TRACE=1: the last 256 GPU operations (draws too), dumped on device loss (with NX_SYNC_SUBMIT=1 the
// dump ends with the command list that faulted).
static char dl_ring[256][128];
static unsigned dl_n;
static int dl_on = -1;
static void dl_note(const char *fmt, ...) {
    if (dl_on < 0) dl_on = getenv("NX_VK_DEVLOST_TRACE") ? atoi(getenv("NX_VK_DEVLOST_TRACE")) : 0;
    if (!dl_on) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(dl_ring[dl_n++ & 255], sizeof dl_ring[0], fmt, ap);
    va_end(ap);
}
void vk_dl_note_upload(void *img, uint32_t w, uint32_t h, uint32_t lv) { dl_note("  upload %p %ux%u lv%u", img, w, h, lv); }
// NX_LOG_TEXWRITE=<w>x<h>: every write to an image of that size - CPU uploads, render targets, copies, blits - with the
// present count: who writes a texture, how often, from which frame on (the terrain's 1024x1024 height map: whether
// something keeps changing it while the player stands still)
uint64_t renderer_present_count(void);
void vk_texwrite_note(const char *what, uint32_t w, uint32_t h, uint32_t lv) {
    static int on = -1;
    static unsigned ww, hh;
    if (on < 0) {
        const char *e = getenv("NX_LOG_TEXWRITE");
        on = e && sscanf(e, "%ux%u", &ww, &hh) == 2;
    }
    if (on && w == ww && h == hh)
        LOG("[texwrite] frame %llu %s %ux%u lv%u\n", (unsigned long long)renderer_present_count(), what, w, h, lv);
}
void vk_devlost_dump(void) {
    {   // (always) the device-local memory the allocator thinks is in use: a leak of images shows here
        VmaBudget bud[VK_MAX_MEMORY_HEAPS];
        vmaGetHeapBudgets(g_vk.vma, bud);
        VkPhysicalDeviceMemoryProperties mp;
        vkGetPhysicalDeviceMemoryProperties(g_vk.phys, &mp);
        for (uint32_t h = 0; h < mp.memoryHeapCount; h++)
            LOG("[vk] memory heap %u (%s): %llu MB used by allocations (%llu MB in %u blocks), budget %llu MB, usage %llu MB\n", h,
                mp.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT ? "device-local" : "host", (unsigned long long)(bud[h].statistics.allocationBytes >> 20),
                (unsigned long long)(bud[h].statistics.blockBytes >> 20), bud[h].statistics.blockCount, (unsigned long long)(bud[h].budget >> 20),
                (unsigned long long)(bud[h].usage >> 20));
    }
    if (!dl_on) return;
    LOG("[vk] last GPU operations before the device loss (oldest first):\n");
    for (unsigned i = dl_n > 256 ? dl_n - 256 : 0; i < dl_n; i++) LOG("[vk]   #%u %s\n", i, dl_ring[i & 255]);
    if (!g_vk.get_checkpoints) { LOG("[vk] (no VK_NV_device_diagnostic_checkpoints: which operation the GPU was in is not known)\n"); return; }
    uint32_t n = 0;
    g_vk.get_checkpoints(g_vk.queue, &n, NULL);
    VkCheckpointDataNV cd[16];
    if (n > 16) n = 16;
    for (uint32_t i = 0; i < n; i++) cd[i] = (VkCheckpointDataNV){.sType = VK_STRUCTURE_TYPE_CHECKPOINT_DATA_NV};
    g_vk.get_checkpoints(g_vk.queue, &n, cd);
    LOG("[vk] GPU checkpoints at the loss (%u): marker m reached = entries 0..m-1 done, entry m is what it was running\n", n);
    for (uint32_t i = 0; i < n; i++) {
        uintptr_t m = (uintptr_t)cd[i].pCheckpointMarker;
        LOG("[vk]   stage %#x reached marker %llu\n", (unsigned)cd[i].stage, (unsigned long long)m);
        for (uintptr_t k = m ? m - 1 : 0; k <= m + 1; k++)
            LOG("[vk]     %s #%llu: %s\n", k < m ? "done   " : k == m ? "RUNNING" : "next   ", (unsigned long long)k,
                k < dl_n && dl_n - k <= 256 ? dl_ring[k & 255] : "(not in the last 256)");
    }
}
// A checkpoint after the operation just noted (VK_NV_device_diagnostic_checkpoints): its marker is the number of entries
// noted so far, so the GPU having reached marker m means entries 0..m-1 are done and entry m is what it was running.
static void dl_cp(VkCommandBuffer cb) {
    if (dl_on > 0 && g_vk.set_checkpoint) g_vk.set_checkpoint(cb, (const void *)(uintptr_t)dl_n);
}
// A noted operation with its checkpoint, for the code outside exec.c (device.c's presentation: the commands after the game's
// last draw run in the same command buffer, and a device loss there looked like "after the last draw").
void vk_dl_mark(VkCommandBuffer cb, const char *fmt, ...) {
    char s[128];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(s, sizeof s, fmt, ap);
    va_end(ap);
    dl_note("%s", s);
    dl_cp(cb);
}
static void gp_mark(VkCommandBuffer cb, const char *fmt, ...) {
    if (!g_gpuprof_frame || gp_n >= GP_MAX - 1) return;
    if (!gp_qp) {
        VkQueryPoolCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = GP_MAX};
        if (vkCreateQueryPool(g_vk.dev, &qi, NULL, &gp_qp) != VK_SUCCESS) { g_gpuprof_frame = false; return; }
    }
    if (!gp_n) vkCmdResetQueryPool(cb, gp_qp, 0, GP_MAX);
    vkCmdWriteTimestamp2(cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, gp_qp, (uint32_t)gp_n);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(gp_label[gp_n], sizeof gp_label[0], fmt, ap);
    va_end(ap);
    gp_draws[gp_n] = 0;
    gp_n++;
}
void renderer_flush(void);
void vk_gpuprof_report(void) {
    if (!gp_n) return;
    renderer_flush();
    static uint64_t t[GP_MAX];
    if (vkGetQueryPoolResults(g_vk.dev, gp_qp, 0, (uint32_t)gp_n, sizeof t, t, 8, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) == VK_SUCCESS) {
        double per = g_vk.props.limits.timestampPeriod / 1e6, total = (t[gp_n - 1] - t[0]) * per;
        LOG("[gpuprof] %d marks, %.2f ms first to last (rows: the work after each mark, until the next)\n", gp_n, total);
        for (int i = 0; i + 1 < gp_n; i++) {
            double ms = (t[i + 1] - t[i]) * per;
            LOG("[gpuprof] %6.3f ms %5.1f%%  %s%s", ms, 100 * ms / (total > 0 ? total : 1), gp_label[i], gp_draws[i] ? "" : "\n");
            if (gp_draws[i]) LOG(", %u draws\n", gp_draws[i]);
        }
    }
    gp_n = 0;
}

// Submit the pending work (if any). wait/signal: binary semaphores for presentation (may be null).
void vk_submit_extra(VkSemaphore wait, VkSemaphore signal, VkCommandBuffer extra) {
    (void)extra;
    vk_end_pass();
    rq_sync();
    Sub *s = sub();
    if (!s->main_begun && !s->upload_begun && !wait && !signal) return;
    VkCommandBufferSubmitInfo cbs[2];
    int n = 0;
    vc_flush();
    if (s->upload_begun) {
        vk_full_barrier(s->upload);  // uploads complete before anything in the main buffer reads them
        VK_CHECK(vkEndCommandBuffer(s->upload));
        cbs[n++] = (VkCommandBufferSubmitInfo){.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = s->upload};
    }
    vk_cmd();  // (an empty main buffer still carries the semaphores)
    if (s->ts) vkCmdWriteTimestamp2(s->main, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, prof_qp, (uint32_t)cur_sub * 2 + 1);
    VK_CHECK(vkEndCommandBuffer(s->main));
    cbs[n++] = (VkCommandBufferSubmitInfo){.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = s->main};
    VkSemaphoreSubmitInfo sig[2] = {{.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = g_vk.timeline,
                                     .value = submit_seq + 1, .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT},
                                    {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = signal,
                                     .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT}};
    VkSemaphoreSubmitInfo wt = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = wait,
                                .stageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT};
    VkSubmitInfo2 si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2, .commandBufferInfoCount = (uint32_t)n, .pCommandBufferInfos = cbs,
                        .signalSemaphoreInfoCount = signal ? 2 : 1, .pSignalSemaphoreInfos = sig,
                        .waitSemaphoreInfoCount = wait ? 1 : 0, .pWaitSemaphoreInfos = &wt};
    {
        PROF_T0();
        dl_note("submit %llu", (unsigned long long)submit_seq + 1);
        VkResult sr = vkQueueSubmit2(g_vk.queue, 1, &si, VK_NULL_HANDLE);
        if (sr == VK_ERROR_DEVICE_LOST) {
            vk_devlost_dump();
            extern void vk_device_fault_report(void);  // (VK_EXT_device_fault: what the driver says faulted)
            vk_device_fault_report();
        }
        VK_CHECK(sr);
        PROF_ADD(prof_submit);
    }
    pthread_mutex_lock(&seq_lock);
    submit_seq++;
    pthread_mutex_unlock(&seq_lock);
    {   // (debug) NX_VK_SERIAL=1: each submission done on the GPU before the CPU goes on - no frames overlapping there
        static int serial = -1;
        if (serial < 0) serial = getenv("NX_VK_SERIAL") != NULL;
        if (serial) vk_wait_seq(submit_seq);
    }
    cur_sub = (cur_sub + 1) % SUBS;
    if (rq_mode > 0) (void)sub();  // (NX_VK_RECORDER: the slot's reset now, while the recorder is idle)
    stat_flushes++;
    g_last_submit_ns = SDL_GetTicksNS();
    cum_submits++;
    ring_retire();
    vk_collect_dead();
}

void renderer_submit(void) { vk_submit_extra(VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE); }

void renderer_flush(void) {
    renderer_submit();
    if (!wait_why) wait_why = "flush";
    vk_wait_seq(submit_seq);
}

void renderer_sync(void) {
    pthread_mutex_lock(&seq_lock);
    uint64_t s = submit_seq;
    pthread_mutex_unlock(&seq_lock);
    wait_why = "QueueFinish / sync all";
    vk_wait_seq(s);
}

uint64_t renderer_fence_seq(void) {
    pthread_mutex_lock(&seq_lock);
    uint64_t q = submit_seq + (subs[cur_sub].main_begun || subs[cur_sub].upload_begun ? 1 : 0);
    pthread_mutex_unlock(&seq_lock);
    return q;
}

void renderer_wait_seq(uint64_t seq) {
    if (!seq) return;
    pthread_mutex_lock(&seq_lock);
    uint64_t s = submit_seq;
    pthread_mutex_unlock(&seq_lock);
    wait_why = seq > s ? "SyncWait (fence not submitted yet)" : "SyncWait";
    vk_wait_seq(seq > s ? s : seq);  // not submitted yet (other thread): everything submitted so far
}

// (NX_ASYNC_SUBMIT, objects.c) up to timeout_ns for submission `seq` to have been submitted by the backend thread
// (a fence recorded in a command list gets the number of the submission being built): false when it hasn't been
bool renderer_wait_submitted(uint64_t seq, uint64_t timeout_ns) {
    uint64_t end = SDL_GetTicksNS() + timeout_ns;
    for (;;) {
        pthread_mutex_lock(&seq_lock);
        bool ok = submit_seq >= seq;
        pthread_mutex_unlock(&seq_lock);
        if (ok) return true;
        if (SDL_GetTicksNS() >= end) return false;
        SDL_DelayPrecise(100000);  // (0.1 ms: the backend thread submits it within its current chunk)
    }
}

VkDescriptorSet vk_alloc_set(VkDescriptorSetLayout layout) {
    if (rq_mode > 0 && !rq_is_recorder) rq_sync();  // (the pools are the recorder's meanwhile)
    Sub *s = sub();
    for (;;) {
        if (s->cur_pool == s->npools) {
            if (s->npools == 16) FATAL("descriptor pools exhausted\n");
            VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 32768}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 4096},
                                            {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 32768},
                                            {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1024}, {VK_DESCRIPTOR_TYPE_SAMPLER, 1024},
                                            {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1024},  // (images a stage writes / loads)
                                            {VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, 256}, {VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, 256}};
            VkDescriptorPoolCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 8192,
                                             .poolSizeCount = (uint32_t)(sizeof sizes / sizeof *sizes), .pPoolSizes = sizes};
            VK_CHECK(vkCreateDescriptorPool(g_vk.dev, &ci, NULL, &s->pools[s->npools++]));
        }
        VkDescriptorSetAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                          .descriptorPool = s->pools[s->cur_pool], .descriptorSetCount = 1, .pSetLayouts = &layout};
        VkDescriptorSet set;
        VkResult r = vkAllocateDescriptorSets(g_vk.dev, &ai, &set);
        if (r == VK_SUCCESS) return set;
        s->cur_pool++;
    }
}

// ================================================================== transient memory ring
// 16 MB host-visible chunks (device-local when the GPU exposes resizable BAR); a chunk is reused once every
// submission that allocated from it has completed, and given back after CHUNK_IDLE submissions without use (a loading's).
#define CHUNK_SIZE (16ull << 20)
#define CHUNK_IDLE 600
typedef struct { VkBuffer buf; VmaAllocation mem; uint8_t *ptr; uint64_t size, used, seq; } Chunk;
static Chunk *chunks;
static int nchunks, active = -1;

static int new_chunk(uint64_t size) {
    chunks = realloc(chunks, (nchunks + 1) * sizeof *chunks);
    Chunk *c = &chunks[nchunks];
    memset(c, 0, sizeof *c);
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size,
                             .usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                                      VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                      VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO,
                                  .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT |
                                           VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT};  // (given back whole)
    if (getenv("NX_VK_RING_SYSMEM")) ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;  // (test: a GPU without resizable BAR)
    VmaAllocationInfo info;
    VK_CHECK(vmaCreateBuffer(g_vk.vma, &bi, &ai, &c->buf, &c->mem, &info));
    c->ptr = info.pMappedData;
    c->size = size;
    static bool told;
    if (!told) {  // where the ring lives: device-local (resizable BAR) or system memory read across PCIe
        VkMemoryPropertyFlags f;
        vmaGetMemoryTypeProperties(g_vk.vma, info.memoryType, &f);
        told = true;
        LOG("[vk] transient ring: memory type %u (%s%s%s)\n", info.memoryType, f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT ? "device-local " : "system memory ",
            f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT ? "host-visible " : "", f & VK_MEMORY_PROPERTY_HOST_CACHED_BIT ? "cached" : "");
    }
    return nchunks++;
}

static void ring_retire(void) {}  // chunks are recycled lazily in vk_transient

VkSpan vk_transient(uint64_t size, uint64_t align) {
    if (align < 16) align = 16;
    uint64_t pending = vk_pending_seq();
    if (active >= 0) {
        Chunk *c = &chunks[active];
        uint64_t off = (c->used + align - 1) & ~(align - 1);
        if (off + size <= c->size) {
            c->used = off + size;
            c->seq = pending;
            stat_upload_bytes += size;
            upk_bytes[up_kind] += size; upk_n[up_kind]++;
            return (VkSpan){c->buf, off, c->ptr + off};
        }
    }
    uint64_t done = vk_completed_seq();
    int pick = -1;
    for (int i = 0; i < nchunks; i++)
        if (i != active && chunks[i].seq + CHUNK_IDLE < done) {  // (one at a time)
            vmaDestroyBuffer(g_vk.vma, chunks[i].buf, chunks[i].mem);
            chunks[i] = chunks[--nchunks];
            if (active == nchunks) active = i;
            break;
        }
    for (int i = 0; i < nchunks; i++)
        if (i != active && chunks[i].seq <= done && chunks[i].size >= size) { pick = i; break; }
    if (pick < 0) pick = new_chunk(size > CHUNK_SIZE ? size : CHUNK_SIZE);
    active = pick;
    chunks[pick].used = size;
    chunks[pick].seq = pending;
    stat_upload_bytes += size;
    upk_bytes[up_kind] += size; upk_n[up_kind]++;
    return (VkSpan){chunks[pick].buf, 0, chunks[pick].ptr};
}

// GPU -> CPU copies: the ring is write-combined (often device-local over the BAR), where CPU reads crawl (a
// 1280x720 screenshot took 7 s). Readbacks use one host-cached buffer instead. Every user waits for the GPU and
// reads the data before the next readback (render thread), so a single grow-only buffer suffices.
VkSpan vk_readback(uint64_t size) {
    static VkBuffer buf;
    static VmaAllocation mem;
    static uint8_t *ptr;
    static uint64_t cap;
    if (size > cap) {
        if (buf) { vk_wait_seq(submit_seq); vmaDestroyBuffer(g_vk.vma, buf, mem); }
        cap = (size + (16 << 20) - 1) & ~((16ull << 20) - 1);
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = cap, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                      .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
        VmaAllocationInfo info;
        VK_CHECK(vmaCreateBuffer(g_vk.vma, &bi, &ai, &buf, &mem, &info));
        ptr = info.pMappedData;
    }
    return (VkSpan){buf, 0, ptr};
}

VkSpan vk_transient_copy(const void *data, uint64_t size, uint64_t align) {
    VkSpan s = vk_transient(size ? size : 16, align);
    if (size) memcpy(s.ptr, data, size);
    return s;
}

// Per-draw constants that usually repeat the previous draw's (support buffer, driver constants, texture handles):
// reuse that copy while it's identical, within one submission. slot: one per kind of data.
enum { DEDUPE_SUPPORT, DEDUPE_TEX_V, DEDUPE_TEX_F, DEDUPE_TEX_C, DEDUPE_DRV_V, DEDUPE_DRV_F, DEDUPE_DRV_C, DEDUPE_SLOTS };
static VkSpan copy_dedupe(int slot, const void *data, uint64_t size, uint64_t align) {
    static struct { uint64_t seq, size; uint8_t data[0x800]; VkSpan span; } last[DEDUPE_SLOTS];
    uint64_t seq = vk_pending_seq();
    if (size > sizeof last[0].data) return vk_transient_copy(data, size, align);
    if (last[slot].seq == seq && last[slot].size == size && !memcmp(last[slot].data, data, size)) return last[slot].span;
    VkSpan s = vk_transient_copy(data, size, align);
    last[slot].seq = seq; last[slot].size = size; memcpy(last[slot].data, data, size); last[slot].span = s;
    return s;
}

// Guest memory copied once per submission: draws binding the same range share the copy until an inline uniform update
// of this submission writes into it (guest_copy_written: the updates done so far, in order).
#define GCOPY_TAB 4096
static struct GCopy { uint64_t addr, size, seq, used; uint32_t nupd; VkSpan span; } gcopy[GCOPY_TAB];  // (used: guest_copy_used)
static uint64_t gcopy_gen;  // bumped to drop every shared copy (guest memory written mid-list)
static struct { uint64_t lo, hi; } *gcopy_upd;
static uint32_t gcopy_nupd, gcopy_cap;
static uint64_t gcopy_upd_seq;
static uint64_t gcopy_now(void) {
    uint64_t seq = vk_pending_seq() + (gcopy_gen << 40);
    if (gcopy_upd_seq != seq) gcopy_upd_seq = seq, gcopy_nupd = 0;
    return seq;
}
static void guest_copy_written(uint64_t addr, uint64_t size) {
    gcopy_now();
    if (gcopy_nupd == gcopy_cap) {
        gcopy_cap = gcopy_cap ? gcopy_cap * 2 : 256;
        gcopy_upd = realloc(gcopy_upd, gcopy_cap * sizeof *gcopy_upd);
    }
    gcopy_upd[gcopy_nupd].lo = addr;
    gcopy_upd[gcopy_nupd++].hi = addr + size;
}
static bool gcopy_stale(struct GCopy *e, uint64_t size) {  // (written since its last use; its `used` then covers the writes)
    bool stale = false;
    for (; e->nupd < gcopy_nupd; e->nupd++) {
        uint64_t lo = gcopy_upd[e->nupd].lo, hi = gcopy_upd[e->nupd].hi;
        if (lo >= e->addr + size || hi <= e->addr) continue;
        stale = true;
        if (hi - e->addr > e->used) e->used = hi - e->addr < size ? hi - e->addr : size;
    }
    return stale;
}
static VkSpan guest_copy_pad(uint64_t addr, uint64_t have, uint64_t size) {  // (have bytes, then zeros up to size)
    FC_MEM(addr, have);
    uint64_t key = have == size ? size : size | have << 32 | 1ull << 63;
    uint64_t seq = gcopy_now(), h = (addr * 0x9E3779B97F4A7C15ull) ^ (key * 0xC2B2AE3D27D4EB4Full);
    uint32_t slot = (uint32_t)(h ^ (h >> 32)) & (GCOPY_TAB - 1);
    static int noshare = -1;  // (debug) NX_VK_NO_GCOPY_SHARE=1: a copy per binding
    if (noshare < 0) noshare = getenv("NX_VK_NO_GCOPY_SHARE") != NULL;
    if (!noshare && gcopy[slot].seq == seq && gcopy[slot].addr == addr && gcopy[slot].size == key && !gcopy_stale(&gcopy[slot], have)) return gcopy[slot].span;
    VkSpan s = vk_transient(size ? size : 16, 256);
    memcpy(s.ptr, (const void *)GP(addr), have);
    if (size > have) memset((uint8_t *)s.ptr + have, 0, size - have);
    gcopy[slot].addr = addr; gcopy[slot].size = key; gcopy[slot].seq = seq; gcopy[slot].span = s;
    gcopy[slot].nupd = gcopy_nupd;
    return s;
}
static VkSpan guest_copy(uint64_t addr, uint64_t size) { return guest_copy_pad(addr, size, size); }
// A large constant buffer up to its last byte that isn't zero (*size: what was copied; robust access reads zero past it):
// BotW updates 256 bytes of one 64 KB buffer between draws, 220 times a frame, and fills 431 bytes of it.
static VkSpan guest_copy_used(uint64_t addr, uint64_t *size) {
    uint64_t key = *size | 1ull << 62, seq = gcopy_now(), h = addr * 0x9E3779B97F4A7C15ull ^ key;
    struct GCopy *e = &gcopy[(uint32_t)(h ^ (h >> 32)) & (GCOPY_TAB - 1)];
    bool known = e->seq == seq && e->addr == addr && e->size == key;
    if (!known || gcopy_stale(e, *size)) {
        if (!known) {
            FC_MEM(addr, *size);
            const uint8_t *p = (const uint8_t *)GP(addr);
            uint64_t n = *size, v[4];
            for (; n >= 32; n -= 32) { memcpy(v, p + n - 32, 32); if (v[0] | v[1] | v[2] | v[3]) break; }
            *e = (struct GCopy){.addr = addr, .size = key, .seq = seq, .used = n};
        }
        uint64_t n = (e->used + 511) & ~255ull;  // (a line of zeros after it)
        e->used = n < *size ? n : *size;
        e->nupd = gcopy_nupd;
        e->span = vk_transient_copy((const void *)GP(addr), e->used, 256);
    }
    *size = e->used;
    return e->span;
}

// ================================================================== worker threads (shader module / pipeline builds)
// First-use builds run off the render thread; draws needing them are skipped until ready (as on Metal).
// NX_SYNC_SHADERS=1 builds on first use, blocking (deterministic tests).
typedef struct Job { void (*fn)(void *); void *arg; struct Job *next; } Job;
static Job *jobs_head, *jobs_tail;
static pthread_mutex_t jobs_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t jobs_cond = PTHREAD_COND_INITIALIZER;

static void *worker(void *a) {
    (void)a;
    for (;;) {
        pthread_mutex_lock(&jobs_lock);
        while (!jobs_head) pthread_cond_wait(&jobs_cond, &jobs_lock);
        Job *j = jobs_head;
        jobs_head = j->next;
        if (!jobs_head) jobs_tail = NULL;
        pthread_mutex_unlock(&jobs_lock);
        j->fn(j->arg);
        free(j);
    }
    return NULL;
}

static bool sync_shaders(void) {
    static int v = -1;
    if (v < 0) v = getenv("NX_SYNC_SHADERS") != NULL;
    return v || g_fc_replay;  // (a frame replay: every draw drawn, the same each time)
}

static void run_job(void (*fn)(void *), void *arg) {
    if (sync_shaders()) { fn(arg); return; }
    static bool started;
    if (!started) {
        started = true;
        // first entry into an area builds dozens of pipelines at once: use most of the CPU (draws wait for them)
        int n = SDL_GetNumLogicalCPUCores() - 4;
        if (n < 4) n = 4;
        if (n > 16) n = 16;
        for (int i = 0; i < n; i++) { pthread_t t; pthread_create(&t, NULL, worker, NULL); }
    }
    Job *j = malloc(sizeof *j);
    j->fn = fn; j->arg = arg; j->next = NULL;
    pthread_mutex_lock(&jobs_lock);
    if (jobs_tail) jobs_tail->next = j; else jobs_head = j;
    jobs_tail = j;
    pthread_cond_signal(&jobs_cond);
    pthread_mutex_unlock(&jobs_lock);
}

// A draw that must not be skipped (exec.c draw_must_wait) waits for its program or pipeline: a build still in the
// queue is taken out and run here, at once - not left behind other builds for a worker to reach, with this thread
// asleep in 1 ms steps (SDL_Delay(1) is 1-2 ms on Windows) meanwhile. Mario Kart 8 Deluxe's race start bakes its
// reflection probes with ~110 programs never seen before, each waited for in turn: ~250 ms of a frame that stood
// still. A build a worker has already begun is waited for by yielding.
static bool await_job(_Atomic int *state, void (*fn)(void *), void *arg) {
    if (atomic_load(state) != 0) return atomic_load(state) == 1;
    stat_waited_draws++;
    Job *mine = NULL;
    pthread_mutex_lock(&jobs_lock);
    for (Job **pj = &jobs_head, *prev = NULL; *pj; prev = *pj, pj = &(*pj)->next)
        if ((*pj)->fn == fn && (*pj)->arg == arg) {
            mine = *pj;
            *pj = mine->next;
            if (jobs_tail == mine) jobs_tail = prev;
            break;
        }
    pthread_mutex_unlock(&jobs_lock);
    if (mine) {
        mine->fn(mine->arg);
        free(mine);
    }
    for (int spin = 0; atomic_load(state) == 0; spin++) {
        if (spin < 2000) SDL_CPUPauseInstruction();
        else if (spin < 20000) os_yield();
        else SDL_Delay(1);
    }
    return atomic_load(state) == 1;
}

// ================================================================== state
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

#define PUSH_SIZE 0x500  // (an offset up to 0xff words and 0x100 bytes)
static struct {
    RtState rt;
    bool rt_dirty;
    NvnProgram *program;  // &bound when any stage is bound, else NULL
    NvnProgram bound;     // the stages bound so far: NVN binds per stage (BindProgram(program, stage bits))
    uint8_t blend[8][8];
    uint32_t channel_mask;
    uint8_t color_state[4], ds[8], ms[0x18], poly[4];
    float poly_offset[3];
    bool depth_clamp;  // (SetDepthClamp: depth outside the range is clamped, not clipped - shadow maps)
    uint32_t attrib[16];
    int nattrib;
    uint32_t stream[16][2];
    int nstream;
    Range vbuf[16], ubuf[8][18], sbuf[8][16];
    uint64_t tex[8][32], img[8][8], septex[8][128], sepsmp[8][32];  // (separate textures / samplers: cbuf_tex)
    NvnDescPool *tpool, *spool;
    float viewport[16][4];
    int32_t scissor[16][4];
    float depth_range[16][2];
    float blend_color[4];
    uint32_t stencil_ref[2], stencil_mask[2], stencil_vmask[2];
    bool prim_restart;
    uint32_t restart_index;
    uint64_t copy_row_stride, copy_image_stride;
    float alpha_ref, point_size;  // (at run time: a push constant, a specialization constant - pipeline/shaders_spv.py)
    uint8_t push[2][PUSH_SIZE];   // NVN2 push constants (root table), graphics and compute (CMD_PUSH_*_CONSTANTS)
} st;

uint32_t nvn_window_origin(void);
uint32_t nvn_depth_mode(void);
bool renderer_origin_lower_left(void) { return nvn_window_origin() == 0; }

// (NX_VK_PROF) called once per presented frame: frames over 50 ms are logged with where their time went.
// present_ns: time in backend_present's acquire/blit/present.
void vk_prof_frame(uint64_t frame, uint64_t present_ns) {
    if (!prof) return;
    static uint64_t last_t, l_exec, l_wait, l_draws, l_subs;
    uint64_t now = SDL_GetTicksNS();
    static uint64_t hitch_ns;  // (NX_HITCH_MS=<ms>: the threshold, default 50)
    if (!hitch_ns) hitch_ns = (getenv("NX_HITCH_MS") ? (uint64_t)atoi(getenv("NX_HITCH_MS")) : 50) * 1000000ull;
    if (last_t && now - last_t > hitch_ns) {
        uint64_t dt = now - last_t, ex = cum_exec - l_exec, wt = cum_wait - l_wait;
        LOG("[hitch] frame %llu: %.0f ms = backend exec %.1f (of which GPU waits %.1f) + present %.1f + other %.1f; %llu draws, "
            "%llu submits, compiles %d pending\n", (unsigned long long)frame, dt / 1e6, ex / 1e6, wt / 1e6, present_ns / 1e6,
            ((double)dt - ex - present_ns) / 1e6, (unsigned long long)(cum_draws - l_draws), (unsigned long long)(cum_submits - l_subs),
            atomic_load(&stat_compiles));
    }
    last_t = now; l_exec = cum_exec; l_wait = cum_wait; l_draws = cum_draws; l_subs = cum_submits;
}

const char *renderer_stats(void) {
    static int dumps;
    if (dumps++ < 3) {
        LOG("[vk] command counts:");
        for (int i = 0; i < CMD_COUNT; i++) if (op_counts[i]) LOG(" %d:%llu", i, (unsigned long long)op_counts[i]);
        LOG("\n");
    }
    snprintf(stats_text, sizeof stats_text,
             "%llu draws, %llu skipped (%llu waited), %llu passes, %llu dispatches, %llu flushes, wait %.0fms, compile %d (shaders %.0fms, "
             "pipelines %.0fms, %d from the cache at once), fbcopy %llu, fbdirect %llu (%llu restarts), upload %.1fMB",
             (unsigned long long)stat_draws, (unsigned long long)stat_skipped, (unsigned long long)stat_waited_draws, (unsigned long long)stat_passes,
             (unsigned long long)stat_dispatches, (unsigned long long)stat_flushes, (double)stat_wait_ns / 1e6,
             atomic_exchange(&stat_compiles, 0), atomic_exchange(&stat_shader_ns, 0) / 1e6, atomic_exchange(&stat_pipe_ns, 0) / 1e6,
             atomic_exchange(&stat_pipes_cached, 0), (unsigned long long)stat_feedback_copies, (unsigned long long)stat_fb_direct, (unsigned long long)stat_fb_breaks,
             (double)stat_upload_bytes / 1048576.0);
    {   // (block-linear texels made linear: on the GPU, on the CPU - and why not the GPU)
        extern uint64_t g_deswz_gpu_bytes, g_deswz_cpu_bytes, g_deswz_why[4];
        if (g_deswz_gpu_bytes) {  // (NX_GPU_DESWIZZLE=1)
            size_t n = strlen(stats_text);
            snprintf(stats_text + n, sizeof stats_text - n, " (deswizzled on the GPU %.1fMB, CPU %.1fMB: rows %llu, align %llu, memory %llu, kept %llu)",
                     g_deswz_gpu_bytes / 1048576.0, g_deswz_cpu_bytes / 1048576.0, (unsigned long long)g_deswz_why[0],
                     (unsigned long long)g_deswz_why[1], (unsigned long long)g_deswz_why[2], (unsigned long long)g_deswz_why[3]);
        }
        g_deswz_gpu_bytes = g_deswz_cpu_bytes = 0;
        memset(g_deswz_why, 0, sizeof g_deswz_why);
    }
    stat_fb_direct = stat_fb_breaks = 0;
    {   // The pipeline cache (cache/vk_pipelines.bin) was saved only at exit, and a killed or crashed run kept nothing:
        // now also every 10 s while new pipelines appear (VkPipelineCache is synchronized internally), on the saver
        // thread (device.c: a save here was a 170 ms frame).
        static uint64_t last_save;
        uint64_t now = SDL_GetTicksNS();
        if ((atomic_load(&stat_pipes_new) || atomic_load(&warm_dirty)) && now - last_save > 10000000000ull) {
            extern void vk_pipeline_cache_save_async(void);
            atomic_store(&stat_pipes_new, 0);
            vk_pipeline_cache_save_async();
            last_save = now;
        }
    }
    stat_feedback_copies = stat_upload_bytes = 0;
    {
        extern void vk_alias_stats(void);
        vk_alias_stats();
    }
    if (prof) {
        prof_up = prof_up_ns;
        prof_up_ns = 0;
        size_t n = strlen(stats_text);
        extern uint64_t g_vk_acquire_ns, g_vk_present_ns;  // (device.c: the window image's acquire and present)
        snprintf(stats_text + n, sizeof stats_text - n, " | gpu %.0f cpu exec %.0f draw %.0f (pre %.0f key %.0f dyn %.0f sets %.0f tex %.0f (upload %.0f) vtx %.0f) submit %.0f ms"
                 " acquire %.0f present %.0f ms",
                 prof_gpu / 1e6, prof_exec / 1e6, prof_draw / 1e6, prof_pre / 1e6, prof_key / 1e6, prof_dyn / 1e6, prof_sets / 1e6,
                 prof_tex / 1e6, prof_up / 1e6, prof_vtx / 1e6, prof_submit / 1e6, g_vk_acquire_ns / 1e6, g_vk_present_ns / 1e6);
        g_vk_acquire_ns = g_vk_present_ns = 0;
        extern uint64_t prof_tex_checks, prof_tex_samples, prof_tex_full, prof_tex_full_bytes, prof_tex_dyn;
        n = strlen(stats_text);
        snprintf(stats_text + n, sizeof stats_text - n, " | tex checks %llu samples %llu full %llu (%.1f MB, dynamic %llu)",
                 (unsigned long long)prof_tex_checks, (unsigned long long)prof_tex_samples, (unsigned long long)prof_tex_full,
                 prof_tex_full_bytes / 1048576.0, (unsigned long long)prof_tex_dyn);
        n = strlen(stats_text);
        snprintf(stats_text + n, sizeof stats_text - n, " | pass ends:");
        for (int l = 0; l < 4096; l++)
            if (prof_end_line[l] > 20) { n = strlen(stats_text); snprintf(stats_text + n, sizeof stats_text - n, " %d:%u", l, prof_end_line[l]); }
        memset(prof_end_line, 0, sizeof prof_end_line);
        n = strlen(stats_text);
        snprintf(stats_text + n, sizeof stats_text - n, " | views created %llu | counters gpu %llu | pace %s, %llu frames over", (unsigned long long)prof_views_created,
                 (unsigned long long)stat_counters_gpu, pace_slow ? "30" : "60", (unsigned long long)stat_pace_over);
        stat_counters_gpu = stat_pace_over = 0;
        {
            extern uint64_t prof_vc_hits, prof_vc_bypass, prof_vc_copied, prof_vc_queries, prof_vc_scan_pages, prof_vc_scan_ns;
            n = strlen(stats_text);
            snprintf(stats_text + n, sizeof stats_text - n,  " | vcache %llu hit %llu in place %.1f MB copied, %llu queries %.2f ms, %llu pages written",
                     (unsigned long long)prof_vc_hits, (unsigned long long)prof_vc_bypass, prof_vc_copied / 1048576.0,
                     (unsigned long long)prof_vc_queries, prof_vc_scan_ns / 1e6, (unsigned long long)prof_vc_scan_pages);
            prof_vc_hits = prof_vc_bypass = prof_vc_copied = prof_vc_queries = prof_vc_scan_pages = prof_vc_scan_ns = 0;
            extern uint64_t prof_tex_watch_skips;
            n = strlen(stats_text);
            snprintf(stats_text + n, sizeof stats_text - n, " | tex unwritten %llu", (unsigned long long)prof_tex_watch_skips);
            prof_tex_watch_skips = 0;
            for (int i = 0; i < UPK_N; i++) {
                n = strlen(stats_text);
                snprintf(stats_text + n, sizeof stats_text - n, "%s%s %.1f MB (%llu)", i ? ", " : " | transient:", upk_name[i],
                         upk_bytes[i] / 1048576.0, (unsigned long long)upk_n[i]);
                upk_bytes[i] = upk_n[i] = 0;
            }
        }
        pthread_mutex_lock(&wait_tab_lock);
        for (int i = 0; i < 12 && wait_tab[i].why; i++) {
            n = strlen(stats_text);
            snprintf(stats_text + n, sizeof stats_text - n, "%s%s %llux %.0f ms", i ? "," : " | waits:", wait_tab[i].why,
                     (unsigned long long)wait_tab[i].n, wait_tab[i].ns / 1e6);
        }
        memset(wait_tab, 0, sizeof wait_tab);
        pthread_mutex_unlock(&wait_tab_lock);
        prof_views_created = 0;
        prof_tex_checks = prof_tex_samples = prof_tex_full = prof_tex_full_bytes = prof_tex_dyn = 0;
        prof_exec = prof_draw = prof_sets = prof_vtx = prof_submit = prof_pre = prof_key = prof_dyn = prof_tex = prof_up = prof_gpu = 0;
    }
    stat_draws = stat_skipped = stat_waited_draws = stat_passes = stat_dispatches = stat_flushes = stat_wait_ns = 0;
    return stats_text;
}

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

void vk_exec_init(void) {
    prof = getenv("NX_VK_PROF") != NULL;
    (void)rq_on();  // (NX_VK_RECORDER: its thread, before any command buffer begins)
    if (prof) {
        prof_up_ns = 0;
        VkQueryPoolCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = SUBS * 2};
        if (vkCreateQueryPool(g_vk.dev, &qi, NULL, &prof_qp) != VK_SUCCESS) prof_qp = VK_NULL_HANDLE;
    }
    st_defaults();
}

void renderer_texture_scale(NvnTexture *t, float *sx, float *sy);
bool renderer_texture_presented(NvnTexture *t);
bool renderer_texture_first_write(NvnTexture *t);
bool renderer_texture_level_fresh(NvnTexture *t);
bool renderer_texture_frame_fresh(NvnTexture *t);
void renderer_texture_mark_presented(NvnTexture *t);
uint64_t renderer_present_count(void);
void renderer_save_texture_tex(TexBackend *b, const char *path);
static float pass_sx = 1, pass_sy = 1;
static float vp_sx = 1, vp_sy = 1, vp_ox = 0, vp_oy = 0;
static float tex_sc[3][64][2];
static uint32_t tex_wh[3][64][2];

// ================================================================== render passes
static VkFormat pass_color[8], pass_depth, pass_stencil;
static uint32_t pass_ncolor, pass_samples = 1, pass_w, pass_h;
static int debug_pass_no;

// Redundant-state filter: what draw() last set in the current command buffer, so unchanged pipeline binds, dynamic
// state and vertex / index buffer binds are not recorded again (a draw used to issue ~20 vkCmd* calls; most repeat the
// previous draw's). Forgotten (ss_forget) whenever something else may have recorded state: a new command buffer, a new
// render pass (present, ImGui, post-processing and copies all run between game passes) and the clear pipeline.
// Descriptor sets are not filtered: every draw writes new ones (sharing identical sets within a submission was tried:
// a third matched, but comparing them cost more than allocating and writing them on NVIDIA).
// NX_VK_STATE_FILTER=0: every draw sets everything, as before.
enum { SS_PIPE = 1 << 0, SS_DT = 1 << 1, SS_DW = 1 << 2, SS_DOP = 1 << 3, SS_STEN = 1 << 4, SS_SFACE0 = 1 << 5, SS_SFACE1 = 1 << 6,
       SS_BC = 1 << 7, SS_CULL = 1 << 8, SS_FF = 1 << 9, SS_TOPO = 1 << 10, SS_PRE = 1 << 11, SS_DBE = 1 << 12, SS_DB = 1 << 13,
       SS_VP = 1 << 14, SS_SC = 1 << 15, SS_IB = 1 << 16 };
static struct {
    uint32_t known;  // SS_* bits: the value below is what the command buffer has
    uint32_t vb_known;  // per vertex binding
    VkPipeline pipe;
    VkBool32 dt, dw, sten, pre, dbe;
    VkCompareOp dop;
    uint32_t sface[2][7];  // fail, pass, depth fail, compare, compare mask, write mask, reference
    float bc[4], db[3];
    VkCullModeFlags cull;
    VkFrontFace ff;
    VkPrimitiveTopology topo;
    VkViewport vp;
    VkRect2D sc;
    VkBuffer ib; VkDeviceSize io; VkIndexType it;
    VkBuffer vb[17]; VkDeviceSize vo[17], vsz[17];
} ss;
static int ss_on = -1;
static void ss_forget(void) { ss.known = 0; ss.vb_known = 0; }

// ---- the frame's tables (frame capture / replay, ../capture.h; written below, "the frame's tables"): draws.tsv,
// passes.tsv, passes/pass_<n>_c<i>.bmp
static FILE *fc_draws, *fc_passes;         // (NULL: not capturing / replaying)
static uint32_t fc_pass_no, fc_draw_no, fc_pass_draws;  // the frame's passes / draws so far, the current pass's draws
static NvnTexture *pass_tex[9];            // the current pass's attachments (8: depth / stencil)
static bool pass_load[9];                  // ... loaded (else cleared)
static TexBackend *pass_twin[8];           // ... a depth texture drawn into as colour: the twin image drawn into (vk_color_twin)
static void twin_copy(TexBackend *d, TexBackend *c, uint32_t lv, uint32_t ly, bool to_twin);
static uint32_t pass_lv[8], pass_layer[8]; // ... the level and layer drawn into (color)
static void linear_rt_writeback(VkCommandBuffer cb, NvnTexture *t, uint32_t lv, uint32_t layer);
static bool writes_to_hit(uint64_t addr, uint64_t size, const char *what, uint64_t code);
static double vk_level_nonzero_bpb(TexBackend *b, uint32_t level, uint32_t layer, uint32_t bpb);
static void pass_end_tables(int line);
static bool ss_enabled(void) {
    if (ss_on < 0) { const char *e = getenv("NX_VK_STATE_FILTER"); ss_on = !e || atoi(e) != 0; }
    return ss_on;
}
// true: the state must be recorded (and is remembered as known)
static inline bool ss_need(uint32_t bit, bool same) {
    if (ss_on && (ss.known & bit) && same) return false;
    ss.known |= bit;
    return true;
}

static void vk_end_pass_at(int line);
void vk_end_pass(void) { vk_end_pass_at(0); }
#define vk_end_pass() vk_end_pass_at(__LINE__)
static void gdraw_flush(void);
static int gdraw_mapped_line;
static void vk_end_pass_at(int line) {
    if (gdraw_mapped_line) gdraw_mapped_line = line ? line : -1;
    if (!in_pass) { gdraw_flush(); return; }  // (a draw's placed storage buffers whose pass never began)
    if (prof && line < 4096) prof_end_line[line]++;
    if (occ_pass_records()) occ_pass_end();
    rc_end_rendering();
    in_pass = false;
    if (occ_flush_records()) occ_flush(vk_cmd());
    gdraw_flush();  // (storage buffers the pass's draws wrote in device memory: back to the heap)
    for (uint32_t i = 0; i < pass_ncolor && i < 8; i++)  // (depth textures drawn into as colour: their twins' texels back)
        if (pass_twin[i] && pass_tex[i] && pass_tex[i]->backend && ((TexBackend *)pass_tex[i]->backend)->ctwin == pass_twin[i])
            twin_copy(pass_tex[i]->backend, pass_twin[i], pass_lv[i], pass_layer[i], false);
    for (uint32_t i = 0; i < pass_ncolor && i < 8; i++)
        if (pass_tex[i] && (pass_tex[i]->flags & 0x40)) linear_rt_writeback(vk_cmd(), pass_tex[i], pass_lv[i], pass_layer[i]);
    {   // (debug) NX_LOG_RT_ADDR + NX_LOG_RT_SRC: what the watched target holds after each pass into it (a readback)
        static int64_t w = -1;
        if (w < 0) w = getenv("NX_LOG_RT_ADDR") && getenv("NX_LOG_RT_SRC") ? (int64_t)strtoull(getenv("NX_LOG_RT_ADDR"), NULL, 16) : 0;
        if (w && pass_ncolor && pass_tex[0] && pass_tex[0]->addr == (uint64_t)w && pass_tex[0]->backend)
            LOG("[rt]   frame %llu pass end (line %d, %s): target level 0 %.1f%% non-zero\n", (unsigned long long)renderer_present_count(),
                line, pass_load[0] ? "loaded" : "CLEARED at begin",
                100 * vk_level_nonzero_bpb(pass_tex[0]->backend, 0, 0, pass_tex[0]->layout.fmt ? pass_tex[0]->layout.fmt->bpb : 0));
    }
    {   // (debug) NX_RT_TRAP=1 [NX_RT_TRAP_FROM=<frame>]: each target (and depth) in a pool the CPU can access, its storage
        // protected once drawn into - the first CPU access is logged (os_win.c os_trap_range): which GPU outputs the
        // game's CPU reads. Windows only.
        static int on = -1;
        static uint64_t from;
        if (on < 0) on = getenv("NX_RT_TRAP") != NULL, from = getenv("NX_RT_TRAP_FROM") ? strtoull(getenv("NX_RT_TRAP_FROM"), NULL, 10) : 0;
#ifdef _WIN32
        if (on && renderer_present_count() >= from)
            for (int i = 0; i < 9; i++) {
                NvnTexture *t = pass_tex[i];
                if (!t || !t->addr || !t->pool || (t->pool->flags & 1) || !(t->pool->flags & 6)) continue;
                void os_trap_range(uint64_t addr, uint64_t size, const char *what);
                char what[96];
                snprintf(what, sizeof what, "%s %ux%ux%u fmt %#x flags %#x pool %#x", i == 8 ? "depth" : "color", t->width,
                         t->height, t->depth, t->format, t->flags, t->pool->flags);
                os_trap_range(t->addr, tegra_total_size(&t->layout), what);
            }
#endif
    }
    if (fc_passes) pass_end_tables(line);
    fc_pass_no++;
    if (g_debug_frame && st.rt.ncolor && st.rt.color[0] && st.rt.color[0]->backend) {
        char path[256];
        static uint64_t debug_pass_frame = ~0ull;
        static int multi = -1;
        if (multi < 0) multi = getenv("NX_DEBUG_FRAMES") != NULL;
        if (multi && renderer_present_count() != debug_pass_frame) { debug_pass_frame = renderer_present_count(); debug_pass_no = 0; }
        if (multi) snprintf(path, sizeof path, "build/pass_%llu_%03d.png", (unsigned long long)debug_pass_frame, debug_pass_no++);
        else snprintf(path, sizeof path, "build/pass_%03d.png", debug_pass_no++);
        renderer_save_texture_tex(st.rt.color[0]->backend, path);
        void vk_log_raw_texels(TexBackend *b, const char *label);  // (the PNG is 8-bit RGB: no alpha, floats clamped)
        vk_log_raw_texels(st.rt.color[0]->backend, path);
    }
}

static uint32_t level_extent(uint32_t v, uint32_t lv) { v >>= lv; return v ? v : 1; }

// A depth texture drawn into as a colour target: on the console D16 and R16 (D32F and R32F) are the same texels, and
// Luigi's Mansion 3 copies each light's cached static shadows into its D16 shadow map with a shader writing R16 to it,
// then draws the moving objects with the map as depth. Bound as a colour attachment the depth image is undefined
// (VUID-VkRenderingInfo-colorAttachmentCount-06087): on NVIDIA the copy landed now and then, the lobby's shadows came
// and went - the lights flickered. The pass draws into a colour twin instead (vk_color_twin), loaded from the depth
// image before it and copied back after it - through a buffer: an image copy can't go between colour and depth.
static VkBuffer twin_buf;
static VmaAllocation twin_mem;
static VkDeviceSize twin_size;
static void twin_copy(TexBackend *d, TexBackend *c, uint32_t lv, uint32_t ly, bool to_twin) {
    uint32_t w = level_extent(d->width, lv), h = level_extent(d->height, lv);
    VkDeviceSize need = (VkDeviceSize)w * h * (d->format == VK_FORMAT_D16_UNORM ? 2 : 4);
    if (need > twin_size) {  // (grows rarely: the submissions using the old one done first)
        if (twin_buf) { renderer_flush(); vmaDestroyBuffer(g_vk.vma, twin_buf, twin_mem); }
        if (need < (8u << 20)) need = 8u << 20;
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = need,
                                 .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        if (vmaCreateBuffer(g_vk.vma, &bi, &ai, &twin_buf, &twin_mem, NULL) != VK_SUCCESS) { twin_buf = VK_NULL_HANDLE; twin_size = 0; return; }
        twin_size = need;
    }
    VkCommandBuffer cb = vk_cmd();
    VkBufferImageCopy dr = {.imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, lv, ly, 1}, .imageExtent = {w, h, 1}};
    VkBufferImageCopy cr = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, lv, ly, 1}, .imageExtent = {w, h, 1}};
    vk_full_barrier(cb);
    if (to_twin) vkCmdCopyImageToBuffer(cb, d->image, VK_IMAGE_LAYOUT_GENERAL, twin_buf, 1, &dr);
    else vkCmdCopyImageToBuffer(cb, c->image, VK_IMAGE_LAYOUT_GENERAL, twin_buf, 1, &cr);
    vk_full_barrier(cb);
    if (to_twin) vkCmdCopyBufferToImage(cb, twin_buf, c->image, VK_IMAGE_LAYOUT_GENERAL, 1, &cr);
    else vkCmdCopyBufferToImage(cb, twin_buf, d->image, VK_IMAGE_LAYOUT_GENERAL, 1, &dr);
    vk_full_barrier(cb);
}

static void begin_pass(void) {
    if (in_pass && !st.rt_dirty) return;
    // (only an open pass: with none, vk_end_pass is gdraw_flush - which sent back and dropped the ranges the draw that
    // begins this pass had just placed (gdraw_map), so its stores stayed in gdraw_buf: totk's material tiles were lost
    // that way, every pixel shaded as one material - Link and Zelda black)
    if (in_pass) vk_end_pass();
    if (dl_on == 2) renderer_flush();  // (NX_VK_DEVLOST_TRACE=2: each pass its own submission)
    {   // NX_VK_CHUNK_MS=<ms>: at a pass boundary, the work translated in the last <ms> goes to the GPU (not waited on), so
        // the GPU runs along the translation instead of after it: a frame is done on the GPU shortly after its last
        // command is translated. BotW waits for the GPU at the end of every frame (sead's waitForGpuDone_): ~13 ms of
        // translation then ~7 ms of GPU did not fit 60 fps, the two side by side do.
        // Not while the draw beginning this pass has its storage buffers placed (gdraw_map): the submission ends the pass
        // (gdraw_flush) and empties the table, the draw then stored into gdraw_buf and nothing copied it back - totk's
        // material tiles lost whenever the 2 ms fell there, the frame dark (the one-frame flicker; NOTES.md 2026-10-23).
        static int64_t chunk_ns = -1;
        if (chunk_ns < 0) chunk_ns = getenv("NX_VK_CHUNK_MS") ? (int64_t)(atof(getenv("NX_VK_CHUNK_MS")) * 1e6) : 0;
        if (chunk_ns && !gdraw_mapped_line && SDL_GetTicksNS() - g_last_submit_ns >= (uint64_t)chunk_ns) renderer_submit();
    }
    st.rt_dirty = false;
    (void)rq_cb();
    rc_barrier();  // passes, copies and dispatches see each other's results
    g_pass_seq++;  // (after the barrier: NX_VK_FEEDBACK=direct)
    {
        NvnTexture *t0n = st.rt.ncolor ? st.rt.color[0] : NULL;
        dl_note("pass %d color %ux%u fmt %#x depth %p", st.rt.ncolor, t0n ? t0n->width : 0, t0n ? t0n->height : 0, t0n ? t0n->format : 0,
                (void *)st.rt.depth);
        if (dl_on > 0) dl_cp(vk_cmd());
        for (int i = 0; i < st.rt.ncolor; i++)
            if (st.rt.color[i]) vk_texwrite_note("draw into", st.rt.color[i]->width, st.rt.color[i]->height, 0);
    }
    if (g_gpuprof_frame) {
        NvnTexture *t0 = st.rt.ncolor ? st.rt.color[0] : NULL;
        gp_mark(vk_cmd(), "pass: %d color %ux%u fmt %#x, depth %s", st.rt.ncolor, t0 ? t0->width : 0, t0 ? t0->height : 0,
                t0 ? t0->format : 0, st.rt.depth ? "yes" : "no");
    }
    VkRenderingAttachmentInfo ca[8], da = {0}, sa = {0};
    uint32_t w = 0, minw = UINT32_MAX, minh = UINT32_MAX;  // w: first attachment seen
    pass_ncolor = (uint32_t)st.rt.ncolor;
    pass_samples = 1;
    memset(pass_tex, 0, sizeof pass_tex);
    fc_pass_draws = 0;
    // (layered: each target as a 2D array of its layers - a 3D target's slices - for a geometry stage's gl_Layer; the
    // pass has as many layers as its target with the fewest)
    pass_layered = pass_want_layered;
    uint32_t nlayers = UINT32_MAX;
    for (int i = 0; i < st.rt.ncolor; i++) {
        NvnTexture *t = st.rt.color[i];
        ca[i] = (VkRenderingAttachmentInfo){.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        pass_color[i] = VK_FORMAT_UNDEFINED;
        pass_twin[i] = NULL;
        if (!t) continue;
        static int64_t rt_watch = -1;  // NX_LOG_RT_ADDR=<guest addr>: every pass rendering into that storage (level, layer)
        if (rt_watch < 0) rt_watch = getenv("NX_LOG_RT_ADDR") ? (int64_t)strtoull(getenv("NX_LOG_RT_ADDR"), NULL, 16) : 0;
        static int64_t rt_watch_off = -1;  // NX_LOG_RT_POOLOFF=<offset>: the same, for pool storage at that offset (any pool)
        if (rt_watch_off < 0) rt_watch_off = getenv("NX_LOG_RT_POOLOFF") ? (int64_t)strtoull(getenv("NX_LOG_RT_POOLOFF"), NULL, 16) : 0;
        static int rt_cubes = -1;  // NX_LOG_RT_CUBES=1: the same for every cube target
        if (rt_cubes < 0) rt_cubes = getenv("NX_LOG_RT_CUBES") != NULL;
        static uint64_t rt_watch_size;  // NX_LOG_RT_SIZE=<bytes, hex>: targets anywhere in [addr, addr + size) (default 8 MB)
        if (!rt_watch_size) rt_watch_size = getenv("NX_LOG_RT_SIZE") ? strtoull(getenv("NX_LOG_RT_SIZE"), NULL, 16) : 0x800000;
        if ((rt_watch && t->addr && t->addr < (uint64_t)rt_watch + rt_watch_size &&
             t->addr + tegra_total_size(&t->layout) > (uint64_t)rt_watch) || (rt_watch_off && !t->addr && t->pool_offset == (uint64_t)rt_watch_off) ||
            (rt_cubes && t->target == 8)) {
            static int n;
            const NvnTextureView *cv = st.rt.has_cview[i] ? &st.rt.cview[i] : NULL;
            if (n++ < 200000 && (!cv || !(cv->setmask & 1) || !cv->base_level))  // (level 0 only: mipmaps would drown it)
                LOG("[rt] frame %llu: target %d %ux%u fmt %#x target %u levels %u addr %llx pool %p+%llx tex %p, view level %u layer %u\n",
                    (unsigned long long)renderer_present_count(), i, t->width, t->height, t->format, t->target, t->levels,
                    (unsigned long long)t->addr, (void *)t->pool, (unsigned long long)t->pool_offset, (void *)t,
                    cv && (cv->setmask & 1) ? cv->base_level : 0, cv && (cv->setmask & 2) ? cv->min_layer : 0);
        }
        renderer_mark_gpu_owned(t);
        if (t->addr) writes_to_hit(t->addr, tegra_total_size(&t->layout), "render target", (uint64_t)t->format << 32 | t->width);
        uint32_t nl = 1;
        VkImageView v = pass_layered ? vk_view_layered(t, &st.rt.cview[i], st.rt.has_cview[i], &nl)
                                     : vk_view(t, &st.rt.cview[i], st.rt.has_cview[i], true, TEXTYPE_2D);
        TexBackend *b = t->backend;
        if (!v) continue;
        if (nl < nlayers) nlayers = nl;
        ca[i].imageView = v;
        ca[i].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        ca[i].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        ca[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        bool fresh = (int)renderer_texture_level_fresh(t) | (int)renderer_texture_frame_fresh(t);  // both: each marks its state
        if ((renderer_texture_first_write(t) || fresh) && !ENV("NX_VK_NO_FRESH_CLEAR")) {
            ca[i].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
            ca[i].clearValue.color.float32[3] = fresh ? 0.0f : 1.0f;
        }
        pass_tex[i] = t;
        pass_lv[i] = st.rt.has_cview[i] && (st.rt.cview[i].setmask & 1) ? st.rt.cview[i].base_level : 0;
        pass_layer[i] = st.rt.has_cview[i] && (st.rt.cview[i].setmask & 2) ? st.rt.cview[i].min_layer : 0;
        pass_load[i] = ca[i].loadOp == VK_ATTACHMENT_LOAD_OP_LOAD;
        if (pass_load[i] && g_fc_on) fc_tex_loaded(t);  // (what it held before the frame counts)
        pass_color[i] = st.rt.has_cview[i] && (st.rt.cview[i].setmask & 4) && vk_format(t->format) == b->format
                      ? vk_format(st.rt.cview[i].format) : b->format;
        static int twins = -1;  // NX_VK_NO_COLOR_TWIN=1: the depth image itself, as before (A/B)
        if (twins < 0) twins = getenv("NX_VK_NO_COLOR_TWIN") == NULL;
        TexBackend *tw = twins && (b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) ? vk_color_twin(b) : NULL;
        if (tw) {
            if (pass_load[i]) twin_copy(b, tw, pass_lv[i], pass_layer[i], true);
            VkImageView tv = vk_image_view(tw, VK_IMAGE_VIEW_TYPE_2D, tw->format, pass_lv[i], 1, pass_layer[i], 1,
                                           (VkComponentMapping){0}, VK_IMAGE_ASPECT_COLOR_BIT);
            if (tv) {
                ca[i].imageView = tv;
                pass_color[i] = tw->format;
                pass_twin[i] = tw;
                static int nlog;
                if (nlog++ < 4) LOG("[vk] depth texture %ux%u fmt %#x drawn into as colour: through a %s twin\n", t->width, t->height,
                                    t->format, tw->format == VK_FORMAT_R16_UNORM ? "R16" : "R32F");
            }
        }
        uint32_t lv = st.rt.has_cview[i] && (st.rt.cview[i].setmask & 1) ? st.rt.cview[i].base_level : 0;
        uint32_t ew = level_extent(b->width, lv), eh = level_extent(b->height, lv);
        if (!w) { renderer_texture_scale(t, &pass_sx, &pass_sy); w = ew; }
        if (ew < minw) minw = ew;
        if (eh < minh) minh = eh;
        pass_samples = b->samples;
    }
    pass_depth = pass_stencil = VK_FORMAT_UNDEFINED;
    bool has_d = false, has_s = false;
    if (st.rt.depth) {
        renderer_mark_gpu_owned(st.rt.depth);
        uint32_t nl = 1;
        VkImageView v = pass_layered ? vk_view_layered(st.rt.depth, &st.rt.dview, st.rt.has_dview, &nl)
                                     : vk_view(st.rt.depth, &st.rt.dview, st.rt.has_dview, true, TEXTYPE_2D);
        TexBackend *b = st.rt.depth->backend;
        if (v && renderer_format_is_depth(st.rt.depth->format)) {
            if (nl < nlayers) nlayers = nl;
            VkRenderingAttachmentInfo a = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = v,
                                           .imageLayout = VK_IMAGE_LAYOUT_GENERAL, .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
                                           .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
            if (b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) { da = a; has_d = true; pass_depth = b->format; }
            if (b->aspect & VK_IMAGE_ASPECT_STENCIL_BIT) { sa = a; has_s = true; pass_stencil = b->format; }
            pass_tex[8] = st.rt.depth;
            pass_load[8] = true;
            if (g_fc_on) fc_tex_loaded(st.rt.depth);
            uint32_t lv = st.rt.has_dview && (st.rt.dview.setmask & 1) ? st.rt.dview.base_level : 0;
            uint32_t ew = level_extent(b->width, lv), eh = level_extent(b->height, lv);
            if (!w) { renderer_texture_scale(st.rt.depth, &pass_sx, &pass_sy); w = ew; }
            if (ew < minw) minw = ew;
            if (eh < minh) minh = eh;
            if (!pass_ncolor) pass_samples = b->samples;
        }
    }
    // No attachments (a fragment program that only stores to images: Fire Emblem Fortune's Weave's half-resolution
    // ambient occlusion): as big as the viewport, which is also the render area the program reads (16x16 drew its
    // corner alone); at most 4096, every Vulkan device's smallest maxFramebufferWidth / Height
    if (!w) {
        pass_sx = pass_sy = 1;
        float vw = st.viewport[0][0] + st.viewport[0][2], vh = st.viewport[0][1] + st.viewport[0][3];
        minw = vw >= 16 ? (vw < 4096 ? (uint32_t)ceilf(vw) : 4096) : 16;
        minh = vh >= 16 ? (vh < 4096 ? (uint32_t)ceilf(vh) : 4096) : 16;
    }
    pass_w = minw; pass_h = minh;

    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {minw, minh}},
                          .layerCount = pass_layered && nlayers != UINT32_MAX ? nlayers : 1,
                          .colorAttachmentCount = pass_ncolor, .pColorAttachments = ca,
                          .pDepthAttachment = has_d ? &da : NULL, .pStencilAttachment = has_s ? &sa : NULL};
    for (int i = 0; i < st.rt.ncolor; i++)
        if (g_fstex_src && st.rt.color[i] == g_fstex_src) g_fstex_passes++;
    {   // (debug) NX_LOG_PASSES=<from frame>:<frames>: each pass of those frames - its targets as draws.tsv names them
        static long from = -2, nfr;
        if (from == -2) {
            const char *e = getenv("NX_LOG_PASSES");
            from = e ? atol(e) : -1;
            nfr = e && strchr(e, ':') ? atol(strchr(e, ':') + 1) : 4;
        }
        long f = (long)renderer_present_count();
        if (from >= 0 && f >= from && f < from + nfr) {
            char line[256];
            size_t o = 0;
            for (int i = 0; i < st.rt.ncolor && o + 40 < sizeof line; i++)
                if (st.rt.color[i]) o += (size_t)snprintf(line + o, sizeof line - o, " c%d=%08x:%ux%u", i, fc_tex_name(st.rt.color[i]),
                                                         st.rt.color[i]->width, st.rt.color[i]->height);
            if (st.rt.depth) o += (size_t)snprintf(line + o, sizeof line - o, " ds=%08x", fc_tex_name(st.rt.depth));
            line[o] = 0;
            LOG("[passes] frame %ld:%s\n", f, line);
        }
    }
    rc_begin_rendering(&ri);
    ss_forget();  // (whatever ran between the passes may have set its own state)
    in_pass = true;
    vp_sx = pass_sx; vp_sy = pass_sy; vp_ox = 0; vp_oy = 0;
    stat_passes++;
}

static void pass_size(int *w, int *h) {
    *w = *h = 0;
    for (int i = 0; i < st.rt.ncolor && !*w; i++)
        if (st.rt.color[i]) { *w = (int)st.rt.color[i]->width; *h = (int)st.rt.color[i]->height; }
    if (!*w && st.rt.depth) { *w = (int)st.rt.depth->width; *h = (int)st.rt.depth->height; }
    *w = (int)lroundf(*w * pass_sx);
    *h = (int)lroundf(*h * pass_sy);
}

static VkRect2D scissor_rect(void) {
    int w, h;
    pass_size(&w, &h);
    if (!w) return (VkRect2D){{0, 0}, {pass_w, pass_h}};
    int x = st.scissor[0][0], y = st.scissor[0][1], sw = st.scissor[0][2], sh = st.scissor[0][3];
    if (vp_sx != 1 || vp_sy != 1 || vp_ox != 0 || vp_oy != 0) {
        double x0 = floor(x * (double)vp_sx + vp_ox), y0 = floor(y * (double)vp_sy + vp_oy);
        double x1 = ceil(((double)x + sw) * vp_sx + vp_ox), y1 = ceil(((double)y + sh) * vp_sy + vp_oy);
        if (sw >= 16384) x1 = 1e9;
        if (sh >= 16384) y1 = 1e9;
        if (x1 > 1e9) x1 = 1e9;
        if (y1 > 1e9) y1 = 1e9;
        x = (int)x0; y = (int)y0; sw = (int)(x1 - x0); sh = (int)(y1 - y0);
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
    return (VkRect2D){{x, y}, {(uint32_t)sw, (uint32_t)sh}};
}

static void apply_scissor(void) {
    VkRect2D r = scissor_rect();
    if (!ss_need(SS_SC, !memcmp(&r, &ss.sc, sizeof r))) return;
    ss.sc = r;
    rc_sc(&r);
}

// Metal convention (y up in NDC, origin top-left) through a negative-height viewport. flip_y (NVN's lower-left
// window origin): a positive-height one, mirroring y (the translated code's clip space is the game's).
static void set_viewport_y(float x, float y, float w, float h, float zn, float zf, bool flip_y) {
    if (w <= 0) w = 1;
    if (h == 0) h = 1;
    VkViewport vp = flip_y ? (VkViewport){x, y, w, h, fminf(fmaxf(zn, 0), 1), fminf(fmaxf(zf, 0), 1)}
                           : (VkViewport){x, y + h, w, -h, fminf(fmaxf(zn, 0), 1), fminf(fmaxf(zf, 0), 1)};
    if (!ss_need(SS_VP, !memcmp(&vp, &ss.vp, sizeof vp))) return;
    ss.vp = vp;
    rc_vp(&vp);
}
static void set_viewport(float x, float y, float w, float h, float zn, float zf) { set_viewport_y(x, y, w, h, zn, zf, false); }

// ================================================================== clears
static VkPipelineLayout pc_layout(void) {  // push constants only (clears)
    static VkPipelineLayout l;
    if (!l) {
        VkPushConstantRange r = {VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32};
        VkPipelineLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .pushConstantRangeCount = 1,
                                         .pPushConstantRanges = &r};
        VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &ci, NULL, &l));
    }
    return l;
}

static const VkDynamicState DYN[] = {
    VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_DEPTH_BIAS, VK_DYNAMIC_STATE_BLEND_CONSTANTS,
    VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE,
    VK_DYNAMIC_STATE_CULL_MODE, VK_DYNAMIC_STATE_FRONT_FACE, VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY,
    VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE, VK_DYNAMIC_STATE_DEPTH_COMPARE_OP,
    VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_OP, VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE,
    VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE};
#define NDYN (sizeof DYN / sizeof DYN[0])

// Fixed-function state that isn't part of a pipeline is set explicitly on every bind (it persists across pipelines).
static void dyn_defaults(VkCommandBuffer cb) {
    vkCmdSetDepthBias(cb, 0, 0, 0);
    vkCmdSetDepthBiasEnable(cb, VK_FALSE);
    float bc[4] = {0, 0, 0, 0};
    vkCmdSetBlendConstants(cb, bc);
    vkCmdSetStencilCompareMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0xFF);
    vkCmdSetStencilWriteMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0xFF);
    vkCmdSetStencilReference(cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0);
    vkCmdSetCullMode(cb, VK_CULL_MODE_NONE);
    vkCmdSetFrontFace(cb, VK_FRONT_FACE_COUNTER_CLOCKWISE);
    vkCmdSetPrimitiveTopology(cb, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
    vkCmdSetDepthTestEnable(cb, VK_FALSE);
    vkCmdSetDepthWriteEnable(cb, VK_FALSE);
    vkCmdSetDepthCompareOp(cb, VK_COMPARE_OP_ALWAYS);
    vkCmdSetStencilTestEnable(cb, VK_FALSE);
    vkCmdSetStencilOp(cb, VK_STENCIL_FACE_FRONT_AND_BACK, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP,
                      VK_COMPARE_OP_ALWAYS);
    vkCmdSetPrimitiveRestartEnable(cb, VK_FALSE);
}

typedef struct { uint64_t key; VkPipeline pipe; } PipeEnt;
#define CLEAR_TAB 256
static PipeEnt clear_tab[CLEAR_TAB];

static VkPipeline clear_pipeline(int index, int kind, uint32_t mask, bool depth, bool stencil) {
    uint64_t key = 0xcbf29ce484222325ull;
#define MIX(v) do { uint64_t v_ = (uint64_t)(v); for (int b_ = 0; b_ < 8; b_++) { key ^= (v_ >> (b_ * 8)) & 0xFF; key *= 0x100000001B3ull; } } while (0)
    MIX(index); MIX(kind); MIX(mask); MIX(depth); MIX(stencil); MIX(pass_ncolor); MIX(pass_depth); MIX(pass_stencil); MIX(pass_samples);
    for (uint32_t i = 0; i < pass_ncolor; i++) MIX(pass_color[i]);
    uint32_t slot = (uint32_t)key & (CLEAR_TAB - 1);
    for (int p = 0; p < CLEAR_TAB; p++, slot = (slot + 1) & (CLEAR_TAB - 1)) {
        if (clear_tab[slot].key == key) return clear_tab[slot].pipe;
        if (!clear_tab[slot].key) break;
    }
    char fsname[32];
    if (index >= 0) snprintf(fsname, sizeof fsname, "clear.frag.%c%d", kind == 1 ? 'i' : kind == 2 ? 'u' : 'f', index);
    else snprintf(fsname, sizeof fsname, "clear.frag.none");
    VkPipelineShaderStageCreateInfo stages[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
         .module = vk_builtin_shader("clear.vert"), .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
         .module = vk_builtin_shader(fsname), .pName = "main"}};
    VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                 .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineViewportStateCreateInfo vs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                 .polygonMode = VK_POLYGON_MODE_FILL, .lineWidth = 1};
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                               .rasterizationSamples = (VkSampleCountFlagBits)pass_samples};
    VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkPipelineColorBlendAttachmentState cba[8] = {0};
    for (uint32_t i = 0; i < pass_ncolor; i++)
        if ((int)i == index) cba[i].colorWriteMask = mask & 0xF;
    VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                                              .attachmentCount = pass_ncolor, .pAttachments = cba};
    VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
                                           .dynamicStateCount = NDYN, .pDynamicStates = DYN};
    VkPipelineRenderingCreateInfo rinfo = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = pass_ncolor,
                                           .pColorAttachmentFormats = pass_color, .depthAttachmentFormat = pass_depth,
                                           .stencilAttachmentFormat = pass_stencil};
    VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &rinfo, .stageCount = 2,
                                       .pStages = stages, .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vs,
                                       .pRasterizationState = &rs, .pMultisampleState = &ms, .pDepthStencilState = &ds,
                                       .pColorBlendState = &cb, .pDynamicState = &dy, .layout = pc_layout()};
    VkPipeline p = VK_NULL_HANDLE;
    if (vkCreateGraphicsPipelines(g_vk.dev, vk_pcache(), 1, &pi, NULL, &p) != VK_SUCCESS) LOG("[vk] clear pipeline failed\n");
    clear_tab[slot].key = key;
    clear_tab[slot].pipe = p;
    return p;
}

static bool render_disabled, cond_cpu_off;  // (occlusion counters and conditional rendering, below)
static void occ_cond_apply(void);
// A clear is rendering: SetRenderEnable(false) and a conditional apply to it as to draws (vkCmdClearAttachments and the
// clear pipeline's draw are both subject to conditional rendering once it is begun). Luigi's Mansion 3 clears a shadow
// map and draws its static geometry again only when the frame's flag says its cache is stale, else copies the cache in:
// the clear ran either way, the map came out empty but for the moving objects - the lights' shadows gone, flickering
// whenever the flags changed (each dynamic resolution step).
static void clear(int index, int kind, const void *color, uint32_t mask, bool depth, float dval, bool stencil, uint32_t sval,
                  uint32_t smask) {
    if (render_disabled || cond_cpu_off) return;
    begin_pass();
    (void)rq_cb();
    occ_cond_apply();
    vp_sx = pass_sx; vp_sy = pass_sy; vp_ox = 0; vp_oy = 0;
    VkRect2D rect = scissor_rect();
    if (!rect.extent.width || !rect.extent.height) return;
    if (index >= 0 && (index >= (int)pass_ncolor || pass_color[index] == VK_FORMAT_UNDEFINED)) return;
    bool simple = (index < 0 || (mask & 0xF) == 0xF) && (!stencil || (smask & 0xFF) == 0xFF);
    if (simple) {
        RqClear c = {.r = {rect, 0, 1}};
        VkClearAttachment *a = c.a;
        uint32_t n = 0;
        if (index >= 0) {
            a[n] = (VkClearAttachment){.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .colorAttachment = (uint32_t)index};
            memcpy(a[n].clearValue.color.float32, color, 16);
            n++;
        }
        VkImageAspectFlags dsa = (depth && pass_depth ? VK_IMAGE_ASPECT_DEPTH_BIT : 0) | (stencil && pass_stencil ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
        if (dsa) a[n++] = (VkClearAttachment){.aspectMask = dsa, .clearValue.depthStencil = {dval, sval}};
        c.n = n;
        if (n) rc_clear(&c);
        return;
    }
    VkPipeline p = clear_pipeline(index, kind, mask, depth, stencil);
    if (!p) return;
    VkCommandBuffer cb = vk_cmd();
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    ss_forget();  // (its own pipeline and state: the next draw sets everything again)
    dyn_defaults(cb);
    if (depth) { vkCmdSetDepthTestEnable(cb, VK_TRUE); vkCmdSetDepthWriteEnable(cb, VK_TRUE); }
    if (stencil) {
        vkCmdSetStencilTestEnable(cb, VK_TRUE);
        vkCmdSetStencilOp(cb, VK_STENCIL_FACE_FRONT_AND_BACK, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_REPLACE, VK_STENCIL_OP_REPLACE,
                          VK_COMPARE_OP_ALWAYS);
        vkCmdSetStencilWriteMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, smask);
        vkCmdSetStencilReference(cb, VK_STENCIL_FACE_FRONT_AND_BACK, sval);
    }
    int w, h;
    pass_size(&w, &h);
    VkViewport vp = {0, 0, (float)(w ? w : (int)pass_w), (float)(h ? h : (int)pass_h), 0, 1};
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdSetScissor(cb, 0, 1, &rect);
    float pc[8] = {0};
    if (color) memcpy(pc, color, 16);
    pc[4] = dval;
    vkCmdPushConstants(cb, pc_layout(), VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32, pc);
    vkCmdDraw(cb, 3, 1, 0, 0);
}

// ================================================================== programs
// A program's stages are looked up one by one in rundir/shaders.pak (../shaders.c nx_stage_key: the content hash of a
// stage's code and the component kinds of its attributes / colour targets), translated alone (ahead of time by
// pipeline/shader_aot.py, or after a miss) and linked here. The rest of the draw state the translation used to bake in
// is set at run time (tools/nxshader, the backend's nxnative: changes in third_party/eden): the point size, the alpha
// test's comparison and the zeroed varyings as specialization constants (SPEC_*), the alpha reference as a push
// constant. Not there: a miss - logged for the next pak (pipeline/shaders.py), and translated by the fallback on a
// worker thread (../shaders.c nx_shader_fallback); the draw is skipped until it lands (a one-shot target waits for it).
#define MAX_BIND 128
#define TEX_HANDLE_BASE 0x20  // NVN's texture handles in cbuf 2: 8 bytes per bound slot from here (= what st.tex holds)
#define IMG_HANDLE_BASE 0x120 // and its image handles, after the 32 texture slots (st.img; Super Mario Party's shaders)
#define SEPTEX_HANDLE_BASE 0x168  // then 128 separate texture handles (st.septex), then 32 separate sampler handles
#define SEPSMP_HANDLE_BASE 0x568  // (st.sepsmp): where Unreal's shaders (Pikmin 4) read binding 0 of each
#define SPEC_POINT_SIZE 2     // vertex: float, the point size
#define SPEC_ALPHA_OP 3       // fragment: uint, the alpha test (Maxwell AlphaTestOp, 8 always)
#define SPEC_PAD 16           // + l, vertex / geometry: bool, write zero to varying l (the next stage reads it, this
                              // one does not write it)
typedef struct {
    const NxProgram *np, *fp, *gp;  // the vertex, fragment and geometry stages' pak entries (np: a compute program's)
    const NxStage *vi, *fi;  // fi: NULL for a vertex shader alone (depth-only draws: an empty fragment stage)
    const NxStage *gi;       // the geometry stage, or NULL
    uint64_t key;
    uint32_t pad;            // varyings the stage after vi reads that vi does not write: vi writes them as zero (SPEC_PAD)
    uint32_t gpad;           // the same for gi: varyings fi reads that gi does not write
    VkShaderModule vs, fs, gs;
    VkBindingInfo binds[MAX_BIND];
    int nbinds;
    VkDescriptorSetLayout set_layout[3];
    VkPipelineLayout layout;
    bool uses_tint;          // writes colour target 0 as float: the per-draw tint applies (support buffer)
    bool mesh;               // vs / vi: the mesh stage, gs / gi: the task stage
    _Atomic int state;       // 0 building, 1 ready, 2 failed / not translated
} Prog;

// set 0: the support buffer (binding 0) + the vertex or compute stage; set 1 (graphics): the fragment stage, and its
// push constant (the alpha test's reference); set 2: the geometry stage s2, when there is one (nsets 3)
static VkPipelineLayout make_layout(Prog *p, const NxStage *s0, VkShaderStageFlags f0, const NxStage *s1, const NxStage *s2,
                                    int nsets) {
    p->binds[0] = (VkBindingInfo){0, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
                                  f0 | (nsets > 1 ? VK_SHADER_STAGE_FRAGMENT_BIT : 0) | (s2 ? (p->mesh ? VK_SHADER_STAGE_TASK_BIT_EXT : VK_SHADER_STAGE_GEOMETRY_BIT) : 0)};
    p->nbinds = 1 + nx_stage_bindings(s0, 0, f0, p->binds + 1, MAX_BIND - 1);
    if (s1) p->nbinds += nx_stage_bindings(s1, 1, VK_SHADER_STAGE_FRAGMENT_BIT, p->binds + p->nbinds, MAX_BIND - p->nbinds);
    if (s2) p->nbinds += nx_stage_bindings(s2, 2, p->mesh ? VK_SHADER_STAGE_TASK_BIT_EXT : VK_SHADER_STAGE_GEOMETRY_BIT, p->binds + p->nbinds, MAX_BIND - p->nbinds);
    for (int i = 0; i < nsets; i++) p->set_layout[i] = vk_set_layout(p->binds, p->nbinds, (uint32_t)i);
    VkPushConstantRange pc = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, 4};
    VkPipelineLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = (uint32_t)nsets,
                                     .pSetLayouts = p->set_layout, .pushConstantRangeCount = nsets > 1, .pPushConstantRanges = &pc};
    VkPipelineLayout l;
    VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &ci, NULL, &l));
    return l;
}

// One module per pak entry (a stage is shared by many programs)
#define MOD_TAB 8192
static struct { const NxProgram *e; VkShaderModule m; } mod_tab[MOD_TAB];
static pthread_mutex_t mod_lock = PTHREAD_MUTEX_INITIALIZER;
static VkShaderModule stage_module(const NxProgram *e) {
    uint32_t slot = (uint32_t)((uintptr_t)e >> 4) & (MOD_TAB - 1);
    pthread_mutex_lock(&mod_lock);
    while (mod_tab[slot].e && mod_tab[slot].e != e) slot = (slot + 1) & (MOD_TAB - 1);
    if (!mod_tab[slot].e) {
        mod_tab[slot].e = e;
        mod_tab[slot].m = vk_module(e->st[0].spv, e->st[0].nwords);
    }
    VkShaderModule m = mod_tab[slot].m;
    pthread_mutex_unlock(&mod_lock);
    return m;
}

static void compile_program(void *arg) {
    Prog *p = arg;
    uint64_t t0_ = SDL_GetTicksNS();
    snprintf(os_thread_doing, sizeof os_thread_doing, "making the shader modules of vs %016llx fs %016llx gs %016llx (the driver)",
             (unsigned long long)p->np->key, (unsigned long long)(p->fp ? p->fp->key : 0), (unsigned long long)(p->gp ? p->gp->key : 0));
    p->vs = stage_module(p->np);
    p->fs = p->fp ? stage_module(p->fp) : vk_builtin_shader("clear.frag.none");
    p->gs = p->gp ? stage_module(p->gp) : VK_NULL_HANDLE;
    os_thread_doing[0] = 0;
    p->layout = make_layout(p, p->vi, p->mesh ? VK_SHADER_STAGE_MESH_BIT_EXT : VK_SHADER_STAGE_VERTEX_BIT, p->fi, p->gi, p->gi ? 3 : 2);
    atomic_fetch_add(&stat_compiles, 1);
    atomic_fetch_add(&stat_shader_ns, SDL_GetTicksNS() - t0_);
    nx_event_add(NXE_COMPILES, 1), nx_event_add(NXE_COMPILE_NS, SDL_GetTicksNS() - t0_);
    bool ok = p->vs && p->fs && (!p->gp || p->gs);
    if (!ok) LOG("[shader] program %016llx: shader module creation failed\n", (unsigned long long)p->key);
    atomic_store(&p->state, ok ? 1 : 2);
}

static int attr_kind(uint32_t fmt);
static int rt_kind(uint32_t f);

// The component kinds a stage's translation depends on (part of its key): vertex attributes, colour targets
static void gfx_kinds(uint8_t attr[32], uint8_t fout[8]) {
    memset(attr, 0, 32);
    memset(fout, 0, 8);
    for (int i = 0; i < st.nattrib && i < 32; i++) attr[i] = (uint8_t)attr_kind(st.attrib[i] & 0xFF);
    for (int i = 0; i < st.rt.ncolor && i < 8; i++) if (st.rt.color[i]) fout[i] = (uint8_t)rt_kind(st.rt.color[i]->format);
}

static uint8_t alpha_op(void) {  // (NVN's alpha test function = Ryujinx AlphaTestOp; 8 always)
    return st.color_state[2] >= 1 && st.color_state[2] <= 8 ? st.color_state[2] : 8;
}

// The textures bound to a stage, by where their handles live ("2:<byte offset>"), with their types and whether their
// formats are integer: JSON members for a miss's job, and the same for the fallback (xt, up to 64; returns how many)
// - the translator declares each texture with its type and numeric kind
static int bound_textures_json(int stage, char *out, size_t cap, NxsTex *xt) {
    static const char *const types[] = {"1d", "2d", "3d", "1darray", "2darray", "2dms", "2dmsarray", "2d", "cube", "cubearray", "buffer"};
    size_t n = 0;
    int nxt = 0;
    out[0] = 0;
    // (every handle table of cbuf 2: a shader may sample an image's or a separate texture's handle - Pikmin 4's 3D
    // volume compute reads 2:288, image 0, and was translated as 2D, the type of a texture "not seen at run time")
    const struct { const uint64_t *h; int count; uint32_t base; } tabs[] = {
        {st.tex[stage], 32, TEX_HANDLE_BASE}, {st.img[stage], 8, IMG_HANDLE_BASE}, {st.septex[stage], 128, SEPTEX_HANDLE_BASE}};
    for (int k = 0; k < 3; k++)
        for (int s = 0; s < tabs[k].count && n + 64 < cap; s++) {
            uint64_t h = tabs[k].h[s];
            uint32_t tic = h & 0xFFFFF;
            if (!h || !st.tpool || tic >= (uint32_t)st.tpool->count) continue;
            NvnTexture *t = ((NvnTexEntry *)st.tpool->entries)[tic].tex;
            if (!t) continue;
            int kind = rt_kind(t->format);
            n += (size_t)snprintf(out + n, cap - n, "%s\"2:%u\": {\"type\": \"%s\"%s}", n ? ", " : "", tabs[k].base + 8 * s,
                                  types[t->target < 11 ? t->target : 1], kind == 1 ? ", \"int\": 1" : kind == 2 ? ", \"int\": 2" : "");
            if (nxt < 64)
                xt[nxt++] = (NxsTex){.cbuf = 2, .type = (uint8_t)(t->target < 11 ? t->target : 1), .kind = (uint8_t)kind,
                                     .offset = (uint16_t)(tabs[k].base + 8 * s)};
        }
    return nxt;
}

static uint32_t cbuf_use(int stage) {  // constant buffers bound to a stage (c0 driver, c1 constants, c2 handles, c3+ ubufs)
    uint32_t m = 7;
    for (int i = 0; i < 18; i++) if (st.ubuf[stage][i].addr) m |= 1u << (3 + i);
    return m;
}

// ---- programs made ahead (cache/vk_programs.bin): every graphics program a run makes is noted - its key and its
// stages' keys in the pak - and saved beside the pipeline cache. The next run makes them again on a thread of its own
// from the start, so a draw meeting a program for the first time finds its shader modules and layout ready instead
// of making them there and then: Mario Kart 8 Deluxe's race start met ~110 new programs in one frame (~90 ms of it).
// Programs with a geometry stage (keyed by the draw's primitive) are not. NX_VK_NO_PROG_WARM=1: off.
typedef struct { uint64_t h, vk, fk; uint8_t tint, pad[7]; } WarmRec;
#define WARM_TAB 16384
static struct { uint64_t h; Prog *p; } warm_tab[WARM_TAB];  // made ahead, by program key (warm_lock)
static WarmRec *warm_recs;  // what the cache file had and what this run made: saved (warm_lock)
static size_t warm_n, warm_cap;
static pthread_mutex_t warm_lock = PTHREAD_MUTEX_INITIALIZER;

static bool warm_on(void) {
    static int on = -1;
    if (on < 0) on = !getenv("NX_VK_NO_PROG_WARM") && !g_fc_replay;
    return on;
}

static void warm_note(const WarmRec *r) {  // (warm_lock held)
    for (size_t i = 0; i < warm_n; i++) if (warm_recs[i].h == r->h && warm_recs[i].tint == r->tint) return;
    if (warm_n == warm_cap) warm_recs = realloc(warm_recs, (warm_cap = warm_cap ? warm_cap * 2 : 1024) * sizeof *warm_recs);
    warm_recs[warm_n++] = *r;
}

static Prog *warm_prog(const WarmRec *r) {  // a program from its stages' keys, as get_program makes it
    const NxProgram *vp = nx_program_find(r->vk), *fp = r->fk ? nx_program_find(r->fk) : NULL;
    if (!vp || vp->nstages != 1 || vp->st[0].stage != STAGE_VERTEX) return NULL;
    if (r->fk && (!fp || fp->nstages != 1 || fp->st[0].stage != STAGE_FRAGMENT)) return NULL;
    Prog *p = calloc(1, sizeof *p);
    p->np = vp;
    p->fp = fp;
    p->key = r->h;
    p->vi = &vp->st[0];
    p->fi = fp ? &fp->st[0] : NULL;
    p->pad = (p->fi ? p->fi->io_mask : 0) & ~p->vi->io_mask;
    p->uses_tint = r->tint;
    return p;
}

static void warm_give(Prog *p) {
    pthread_mutex_lock(&warm_lock);
    uint32_t s = (uint32_t)(p->key ^ (p->key >> 29) ^ p->uses_tint) & (WARM_TAB - 1);
    for (uint32_t k = 0; k < WARM_TAB && warm_tab[s].h; k++) s = (s + 1) & (WARM_TAB - 1);
    if (!warm_tab[s].h) warm_tab[s].h = p->key, warm_tab[s].p = p;
    pthread_mutex_unlock(&warm_lock);
}

static void known_pipelines(void);

static void warm_thread(void *arg) {
    (void)arg;
    os_thread_set_name("vk program warm-up");
    pthread_mutex_lock(&warm_lock);
    size_t n = warm_n;
    WarmRec *recs = malloc((n ? n : 1) * sizeof *recs);
    memcpy(recs, warm_recs, n * sizeof *recs);
    pthread_mutex_unlock(&warm_lock);
    uint64_t t0 = SDL_GetTicksNS();
    int made = 0;
    for (size_t i = 0; i < n; i++) {
        Prog *p = warm_prog(&recs[i]);
        if (!p) continue;
        compile_program(p);
        if (atomic_load(&p->state) != 1) continue;
        warm_give(p), made++;
    }
    free(recs);
    LOG("[vk] programs made ahead: %d of %zu in %.0f ms\n", made, n, (SDL_GetTicksNS() - t0) / 1e6);
    known_pipelines();
}

static void warm_start(void) {  // (the first get_program: the pak and the device are there)
    static bool started;
    if (started || !warm_on()) return;
    started = true;
    FILE *f = fopen("cache/vk_programs.bin", "rb");
    if (f) {
        WarmRec r;
        pthread_mutex_lock(&warm_lock);
        while (fread(&r, sizeof r, 1, f) == 1) warm_note(&r);
        pthread_mutex_unlock(&warm_lock);
        fclose(f);
    }
    os_thread_create(warm_thread, NULL, 1 << 20);
}

static Prog *warm_take(uint64_t h, bool tint) {  // a program made ahead, ready (else NULL: made here as before)
    Prog *p = NULL;
    pthread_mutex_lock(&warm_lock);
    uint32_t s = (uint32_t)(h ^ (h >> 29) ^ tint) & (WARM_TAB - 1);
    for (uint32_t k = 0; k < WARM_TAB && warm_tab[s].h; k++, s = (s + 1) & (WARM_TAB - 1))
        if (warm_tab[s].h == h && warm_tab[s].p && warm_tab[s].p->uses_tint == tint) { p = warm_tab[s].p; warm_tab[s].p = NULL; break; }
    pthread_mutex_unlock(&warm_lock);
    return p;
}

// (device.c, with the pipeline cache) the programs this run made, and the file's: for the next run
void vk_programs_save(void) {
    if (!warm_on()) return;
    os_dir_make("cache");
    pthread_mutex_lock(&warm_lock);
    FILE *f = warm_n ? fopen("cache/vk_programs.bin.tmp", "wb") : NULL;
    bool ok = f && fwrite(warm_recs, sizeof *warm_recs, warm_n, f) == warm_n;
    if (f) fclose(f);
    if (ok) { remove("cache/vk_programs.bin"); rename("cache/vk_programs.bin.tmp", "cache/vk_programs.bin"); }
    if (ok) atomic_store(&warm_dirty, 0);
    pthread_mutex_unlock(&warm_lock);
}

int renderer_prepare(void) { return 0; }  // (NX_PREPARE: Metal's so far; here the first run fills the cache)

#define PROG_TAB 16384
static struct { uint64_t key; Prog *prog; uint32_t gen; } prog_tab[PROG_TAB];
// (programs not in the pak: their key maps here once the miss is logged, until the fallback has their stages - gen:
// nx_shader_gen() when it last looked)
static Prog prog_missing = {.state = 2};
static bool draw_must_wait(void);
// (draw_, before get_program: the draw's primitive as a geometry stage takes it, eden InputTopology - 0 points,
// 1 lines, 3 triangles; part of the geometry stage's key)
static uint8_t gs_topo = 3;

static Prog *get_program(NvnProgram *np) {
    // (vertex alone: depth-only; tessellation: none yet). The compute stage is not part of a draw: a compute program
    // bound earlier stays bound beside the graphics stages (BotW's terrain drew nothing while it did)
    bool mesh = np->stage_mask & 0x80;  // (a task and a mesh stage: the mesh stage goes where the vertex's would, the task where the geometry's)
    if (mesh && !g_vk.draw_mesh) return NULL;
    if (!mesh && (!(np->stage_mask & 1) || (np->stage_mask & 0x18u) || ((np->stage_mask & 4) && !g_vk.geometry))) {
        if (ENV("NX_LOG_SKIPS")) {  // (debug) which stage combinations are skipped, drawing to what
            static uint32_t seen[64];
            static int nseen;
            uint32_t key = np->stage_mask | (st.rt.ncolor && st.rt.color[0] ? st.rt.color[0]->width << 8 : 0);
            bool known = false;
            for (int i = 0; i < nseen; i++) known |= seen[i] == key;
            if (!known && nseen < 64) {
                seen[nseen++] = key;
                LOG("[skip] program stages %#x (vs %llx gs %llx) rt %d %ux%u depth %p\n", np->stage_mask,
                    (unsigned long long)np->stages[0].code_addr, (unsigned long long)np->stages[2].code_addr, st.rt.ncolor,
                    st.rt.ncolor && st.rt.color[0] ? st.rt.color[0]->width : 0, st.rt.ncolor && st.rt.color[0] ? st.rt.color[0]->height : 0,
                    (void *)st.rt.depth);
                for (int i = 0; i < 8; i++)  // (each stage's NVN header magic and SPH word 0: what set_shaders made of it)
                    if (np->stage_mask & (1u << i) && np->stages[i].code_addr) {
                        const uint32_t *w = (const uint32_t *)GP(np->stages[i].code_addr);
                        LOG("[skip]   stage %d code %llx: %08x %08x %08x %08x | sph %08x %08x\n", i,
                            (unsigned long long)np->stages[i].code_addr, w[0], w[1], w[2], w[3], w[12], w[13]);
                        const uint32_t *k = (const uint32_t *)np->stages[i].control;
                        if (k)
                            for (int j = 0; j < NVN_CONTROL_SIZE / 4; j += 8)
                                if (k[j] | k[j + 1] | k[j + 2] | k[j + 3] | k[j + 4] | k[j + 5] | k[j + 6] | k[j + 7])
                                    LOG("[skip]     ctl+%03x: %08x %08x %08x %08x %08x %08x %08x %08x\n", j * 4, k[j], k[j + 1],
                                        k[j + 2], k[j + 3], k[j + 4], k[j + 5], k[j + 6], k[j + 7]);
                    }
            }
        }
        return NULL;
    }
    uint8_t attr[32], fout[8];
    gfx_kinds(attr, fout);
    // (memo: the last program of these stages and kinds - each draw looked its code up twice under a lock and hashed
    // two keys)
    const NvnShaderStage *s0 = &np->stages[mesh ? 7 : 0], *s1 = (np->stage_mask & 2) ? &np->stages[1] : NULL;
    const int vst = mesh ? STAGE_MESH : STAGE_VERTEX, gst = mesh ? STAGE_TASK : STAGE_GEOMETRY, vsl = mesh ? 7 : 0, gsl = mesh ? 6 : 2;
    static struct { uint64_t va, fa; const uint8_t *vctl, *fctl; uint32_t vo, fo; uint8_t attr[32], fout[8]; Prog *p; } pm[256];
    uint64_t fa = s1 ? s1->code_addr : 0;
    uint32_t mi = (uint32_t)((s0->code_addr ^ fa * 31) >> 4) * 0x9E3779B1u >> 24;
    const uint8_t *fctl = s1 ? s1->control : NULL;
    uint32_t fo = s1 ? s1->const_offset : 0;
    bool geo = np->stage_mask & (mesh ? 0x40 : 4);  // (a geometry stage: rare - not memoized, its key has the draw's primitive)
    if (!geo && pm[mi].p && pm[mi].va == s0->code_addr && pm[mi].fa == fa && pm[mi].vctl == s0->control && pm[mi].fctl == fctl &&
        pm[mi].vo == s0->const_offset && pm[mi].fo == fo && !memcmp(pm[mi].attr, attr, 32) && !memcmp(pm[mi].fout, fout, 8))
        return pm[mi].p;
    const NxCode *vc = nx_code(s0, vst);
    const NxCode *fc = (np->stage_mask & 2) ? nx_code(&np->stages[1], STAGE_FRAGMENT) : NULL;
    const NxCode *gc = geo ? nx_code(&np->stages[gsl], gst) : NULL;
    uint32_t mlocal[3] = {0}, tlocal[3] = {0};
    if (mesh) {
        // What the fragment stage reads flat (program header: its input map, 2 bits a component from word 6, 1 = constant) are the mesh
        // program's per-primitive outputs. Control +0x58: threads, and +0x60 the outputs: vertices, primitives << 16
        memset(attr, 0, sizeof attr);
        if (fc && fc->size >= 0x50) {
            const uint32_t *sph = (const uint32_t *)GP(fc->addr);
            for (int i = 0; i < 32; i++) attr[i] = ((sph[6 + i / 16] >> (i % 16 * 2)) & 3) == 1;
        }
        fout[7] = 8;
        mlocal[0] = s0->local[0] & 0xFFFF, mlocal[1] = s0->local[2] & 0xFFFF, mlocal[2] = s0->local[2] >> 16;
        tlocal[0] = np->stages[gsl].local[0] & 0xFFFF;
    }
    uint8_t topo[8] = {gs_topo};
    uint64_t vk = nx_stage_key(vc, vst, attr), fk = fc ? nx_stage_key(fc, STAGE_FRAGMENT, fout) : 0;
    uint64_t gk = gc ? nx_stage_key(gc, gst, topo) : 0;
    uint64_t h = vk * 0x9E3779B97F4A7C15ull ^ (fc ? fk : 0x5f5f) ^ gk * 0xC2B2AE3D27D4EB4Full;
    if (!h) h = 1;
    uint32_t slot = (uint32_t)(h ^ (h >> 31)) & (PROG_TAB - 1);
    while (prog_tab[slot].key && prog_tab[slot].key != h) slot = (slot + 1) & (PROG_TAB - 1);
    if (!geo && prog_tab[slot].key && prog_tab[slot].prog != &prog_missing) {
        pm[mi].va = s0->code_addr; pm[mi].fa = fa; pm[mi].vctl = s0->control; pm[mi].fctl = fctl; pm[mi].vo = s0->const_offset;
        pm[mi].fo = fo; memcpy(pm[mi].attr, attr, 32); memcpy(pm[mi].fout, fout, 8); pm[mi].p = prog_tab[slot].prog;
    }
    uint32_t gen = nx_shader_gen();
    if (prog_tab[slot].key && (prog_tab[slot].prog != &prog_missing || prog_tab[slot].gen == gen)) return prog_tab[slot].prog;
    prog_tab[slot].key = h;
    const NxProgram *vp = nx_program_find(vk), *fp = fc ? nx_program_find(fk) : NULL, *gp = gc ? nx_program_find(gk) : NULL;
    if (vp && (vp->nstages != 1 || vp->st[0].stage != vst)) vp = NULL;
    if (fp && (fp->nstages != 1 || fp->st[0].stage != STAGE_FRAGMENT)) fp = NULL;
    if (gp && (gp->nstages != 1 || gp->st[0].stage != gst)) gp = NULL;
    if (!vp || (fc && !fp) || (gc && !gp)) {  // a miss: logged for the next pak, and translated by the fallback (../shaders.c)
        static char tex[2048];
        static NxsTex xt[64];
        bool one_shot = draw_must_wait();
        if (!vp) {
            int nxt = bound_textures_json(vsl, tex, sizeof tex, xt);
            NxMissStage vs = {vc, tex, "", cbuf_use(vsl), mesh ? mlocal : NULL};
            nx_shader_miss_stage(vk, vst, &vs, attr, one_shot);
            NxXlateReq rq = {.code = vc, .stage = vst, .kinds = attr, .tex = xt, .ntex = nxt, .local = {mlocal[0], mlocal[1], mlocal[2]}};
            vp = nx_shader_fallback(vk, &rq, one_shot);
        }
        if (fc && !fp) {
            int nxt = bound_textures_json(1, tex, sizeof tex, xt);
            NxMissStage fs = {fc, tex, "", cbuf_use(1)};
            nx_shader_miss_stage(fk, STAGE_FRAGMENT, &fs, fout, one_shot);
            NxXlateReq rq = {.code = fc, .stage = STAGE_FRAGMENT, .kinds = fout, .tex = xt, .ntex = nxt};
            fp = nx_shader_fallback(fk, &rq, one_shot);
        }
        if (gc && !gp) {
            int nxt = bound_textures_json(gsl, tex, sizeof tex, xt);
            NxMissStage gs = {gc, tex, "", cbuf_use(gsl), mesh ? tlocal : NULL};
            nx_shader_miss_stage(gk, gst, &gs, topo, one_shot);
            NxXlateReq rq = {.code = gc, .stage = gst, .kinds = topo, .tex = xt, .ntex = nxt, .local = {tlocal[0], tlocal[1], tlocal[2]}};
            gp = nx_shader_fallback(gk, &rq, one_shot);
        }
        if (!vp || (fc && !fp) || (gc && !gp)) {  // (not yet: skipped until a translation lands, nx_shader_gen)
            prog_tab[slot].prog = &prog_missing;
            prog_tab[slot].gen = gen;
            return &prog_missing;
        }
    }
    bool tint = fp && (fp->st[0].out_mask & 7) && st.rt.ncolor && st.rt.color[0] && fout[0] == 0;
    if (!geo && !mesh) {  // (made ahead: cache/vk_programs.bin)
        warm_start();
        if (warm_on()) {
            pthread_mutex_lock(&warm_lock);
            size_t had = warm_n;
            warm_note(&(WarmRec){.h = h, .vk = vk, .fk = fc ? fk : 0, .tint = tint});
            if (warm_n != had) atomic_store(&warm_dirty, 1);
            pthread_mutex_unlock(&warm_lock);
        }
        Prog *w = warm_on() ? warm_take(h, tint) : NULL;
        if (w) {
            prog_tab[slot].prog = w;
            return w;
        }
    }
    Prog *p = calloc(1, sizeof *p);
    p->np = vp;
    p->fp = fp;
    p->key = h;
    p->vi = &vp->st[0];
    p->fi = fp ? &fp->st[0] : NULL;
    p->gp = gp;
    p->gi = gp ? &gp->st[0] : NULL;
    p->mesh = mesh;
    p->pad = mesh ? 0 : (p->gi ? p->gi->attr_mask : p->fi ? p->fi->io_mask : 0) & ~p->vi->io_mask;
    p->gpad = !mesh && p->gi && p->fi ? p->fi->io_mask & ~p->gi->io_mask : 0;
    p->uses_tint = p->fi && (p->fi->out_mask & 7) && st.rt.ncolor && st.rt.color[0] && fout[0] == 0;
    prog_tab[slot].prog = p;
    run_job(compile_program, p);
    return p;
}

// ================================================================== vertex formats / fixed function tables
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

static VkFormat vertex_format(uint32_t f) {
    switch (f) {
    case 0x01: return VK_FORMAT_R8_UNORM;
    case 0x02: return VK_FORMAT_R8_SNORM;
    case 0x03: return VK_FORMAT_R8_UINT;
    case 0x04: return VK_FORMAT_R8_SINT;
    case 0x05: return VK_FORMAT_R16_SFLOAT;
    case 0x06: return VK_FORMAT_R16_UNORM;
    case 0x07: return VK_FORMAT_R16_SNORM;
    case 0x08: return VK_FORMAT_R16_UINT;
    case 0x09: return VK_FORMAT_R16_SINT;
    case 0x0A: return VK_FORMAT_R32_SFLOAT;
    case 0x0B: return VK_FORMAT_R32_UINT;
    case 0x0C: return VK_FORMAT_R32_SINT;
    case 0x0D: return VK_FORMAT_R8G8_UNORM;
    case 0x0E: return VK_FORMAT_R8G8_SNORM;
    case 0x0F: return VK_FORMAT_R8G8_UINT;
    case 0x10: return VK_FORMAT_R8G8_SINT;
    case 0x11: return VK_FORMAT_R16G16_SFLOAT;
    case 0x12: return VK_FORMAT_R16G16_UNORM;
    case 0x13: return VK_FORMAT_R16G16_SNORM;
    case 0x14: return VK_FORMAT_R16G16_UINT;
    case 0x15: return VK_FORMAT_R16G16_SINT;
    case 0x16: return VK_FORMAT_R32G32_SFLOAT;
    case 0x17: return VK_FORMAT_R32G32_UINT;
    case 0x18: return VK_FORMAT_R32G32_SINT;
    case 0x19: return VK_FORMAT_R8G8B8_UNORM;
    case 0x1A: return VK_FORMAT_R8G8B8_SNORM;
    case 0x1B: return VK_FORMAT_R8G8B8_UINT;
    case 0x1C: return VK_FORMAT_R8G8B8_SINT;
    case 0x1D: return VK_FORMAT_R16G16B16_SFLOAT;
    case 0x1E: return VK_FORMAT_R16G16B16_UNORM;
    case 0x1F: return VK_FORMAT_R16G16B16_SNORM;
    case 0x20: return VK_FORMAT_R16G16B16_UINT;
    case 0x21: return VK_FORMAT_R16G16B16_SINT;
    case 0x22: return VK_FORMAT_R32G32B32_SFLOAT;
    case 0x23: return VK_FORMAT_R32G32B32_UINT;
    case 0x24: return VK_FORMAT_R32G32B32_SINT;
    case 0x25: return VK_FORMAT_R8G8B8A8_UNORM;
    case 0x26: return VK_FORMAT_R8G8B8A8_SNORM;
    case 0x27: return VK_FORMAT_R8G8B8A8_UINT;
    case 0x28: return VK_FORMAT_R8G8B8A8_SINT;
    case 0x29: return VK_FORMAT_R16G16B16A16_SFLOAT;
    case 0x2A: return VK_FORMAT_R16G16B16A16_UNORM;
    case 0x2B: return VK_FORMAT_R16G16B16A16_SNORM;
    case 0x2C: return VK_FORMAT_R16G16B16A16_UINT;
    case 0x2D: return VK_FORMAT_R16G16B16A16_SINT;
    case 0x2E: return VK_FORMAT_R32G32B32A32_SFLOAT;
    case 0x2F: return VK_FORMAT_R32G32B32A32_UINT;
    case 0x30: return VK_FORMAT_R32G32B32A32_SINT;
    case 0x3D: return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    case 0x69: return VK_FORMAT_A2B10G10R10_SNORM_PACK32;
    case 0x3F: return VK_FORMAT_B10G11R11_UFLOAT_PACK32;
    case 0x40: return VK_FORMAT_E5B9G9R9_UFLOAT_PACK32;
    case 0x51: return VK_FORMAT_R8_UINT;
    default: return VK_FORMAT_R32G32B32A32_SFLOAT;
    }
}

// 3-component 8/16-bit vertex formats aren't universally supported: read 4 components instead.
static VkFormat vertex_format_supported(VkFormat f) {
    static uint8_t known[256];  // 1 ok, 2 not
    uint32_t i = f < 256 ? f : 0;
    if (!known[i]) {
        VkFormatProperties p;
        vkGetPhysicalDeviceFormatProperties(g_vk.phys, f, &p);
        known[i] = (p.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT) ? 1 : 2;
    }
    if (known[i] == 1) return f;
    { static uint8_t told[256]; if (!told[i]++) LOG("[vk] vertex format %d unsupported: read as 4 components\n", f); }
    switch (f) {
    case VK_FORMAT_R8G8B8_UNORM: return VK_FORMAT_R8G8B8A8_UNORM;
    case VK_FORMAT_R8G8B8_SNORM: return VK_FORMAT_R8G8B8A8_SNORM;
    case VK_FORMAT_R8G8B8_UINT: return VK_FORMAT_R8G8B8A8_UINT;
    case VK_FORMAT_R8G8B8_SINT: return VK_FORMAT_R8G8B8A8_SINT;
    case VK_FORMAT_R16G16B16_SFLOAT: return VK_FORMAT_R16G16B16A16_SFLOAT;
    case VK_FORMAT_R16G16B16_UNORM: return VK_FORMAT_R16G16B16A16_UNORM;
    case VK_FORMAT_R16G16B16_SNORM: return VK_FORMAT_R16G16B16A16_SNORM;
    case VK_FORMAT_R16G16B16_UINT: return VK_FORMAT_R16G16B16A16_UINT;
    case VK_FORMAT_R16G16B16_SINT: return VK_FORMAT_R16G16B16A16_SINT;
    default: return VK_FORMAT_R32G32B32A32_SFLOAT;
    }
}

static VkBlendFactor blend_factor(uint8_t f) {
    switch (f) {
    case 1: return VK_BLEND_FACTOR_ZERO;
    case 2: return VK_BLEND_FACTOR_ONE;
    case 3: return VK_BLEND_FACTOR_SRC_COLOR;
    case 4: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    case 5: return VK_BLEND_FACTOR_SRC_ALPHA;
    case 6: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case 7: return VK_BLEND_FACTOR_DST_ALPHA;
    case 8: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    case 9: return VK_BLEND_FACTOR_DST_COLOR;
    case 10: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
    case 11: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
    case 0x10: return VK_BLEND_FACTOR_SRC1_COLOR;
    case 0x11: return VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR;
    case 0x12: return VK_BLEND_FACTOR_SRC1_ALPHA;
    case 0x13: return VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA;
    case 0x61: return VK_BLEND_FACTOR_CONSTANT_COLOR;
    case 0x62: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
    case 0x63: return VK_BLEND_FACTOR_CONSTANT_ALPHA;
    case 0x64: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
    default: {
        static uint8_t warned[256];
        if (!warned[f]++) LOG("[vk] unknown blend factor %#x\n", f);
        return VK_BLEND_FACTOR_ONE;
    }
    }
}

static VkBlendOp blend_op(uint8_t e) {
    switch (e) {
    case 2: return VK_BLEND_OP_SUBTRACT;
    case 3: return VK_BLEND_OP_REVERSE_SUBTRACT;
    case 4: return VK_BLEND_OP_MIN;
    case 5: return VK_BLEND_OP_MAX;
    default: return VK_BLEND_OP_ADD;
    }
}

static VkCompareOp compare_fn(uint8_t f) {
    static int eq_as = -1;  // NX_DEPTH_EQUAL_AS=always|le|ge (experiment): what an EQUAL depth test becomes
    if (eq_as < 0) {
        const char *e = getenv("NX_DEPTH_EQUAL_AS");
        eq_as = !e ? VK_COMPARE_OP_EQUAL : !strcmp(e, "le") ? VK_COMPARE_OP_LESS_OR_EQUAL
              : !strcmp(e, "ge") ? VK_COMPARE_OP_GREATER_OR_EQUAL : VK_COMPARE_OP_ALWAYS;
    }
    switch (f) {
    case 1: return VK_COMPARE_OP_NEVER;
    case 2: return VK_COMPARE_OP_LESS;
    case 3: return (VkCompareOp)eq_as;
    case 4: return VK_COMPARE_OP_LESS_OR_EQUAL;
    case 5: return VK_COMPARE_OP_GREATER;
    case 6: return VK_COMPARE_OP_NOT_EQUAL;
    case 7: return VK_COMPARE_OP_GREATER_OR_EQUAL;
    default: return VK_COMPARE_OP_ALWAYS;
    }
}

static VkStencilOp stencil_op(uint8_t o) {
    switch (o) {
    case 2: return VK_STENCIL_OP_ZERO;
    case 3: return VK_STENCIL_OP_REPLACE;
    case 4: return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
    case 5: return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
    case 6: return VK_STENCIL_OP_INVERT;
    case 7: return VK_STENCIL_OP_INCREMENT_AND_WRAP;
    case 8: return VK_STENCIL_OP_DECREMENT_AND_WRAP;
    default: return VK_STENCIL_OP_KEEP;
    }
}

static int rt_kind(uint32_t f) {
    switch (f) {
    case 0x03: case 0x08: case 0x0B: case 0x0F: case 0x14: case 0x17: case 0x27: case 0x2C: case 0x2F: case 0x3E: return 2;
    case 0x04: case 0x09: case 0x0C: case 0x10: case 0x15: case 0x18: case 0x28: case 0x2D: case 0x30: return 1;
    default: return 0;
    }
}

// ================================================================== graphics pipelines
// Everything a pipeline bakes in, captured by value so it can be built on a worker thread.
#define ZERO_BINDING 16
typedef struct {
    Prog *prog;
    VkFormat color[8], depth, stencil;
    uint32_t ncolor, samples;
    uint32_t attr_fmt[32], attr_off[32], attr_bind[32];
    uint32_t attr_mask;
    uint32_t stride[17], divisor[17], used_streams;
    uint8_t blend[8][8];
    uint8_t blend_on, a2c, topo_class, poly_fill;
    uint8_t depth_m1;  // NVN depth mode -1..1 (VK_EXT_depth_clip_control negativeOneToOne)
    uint8_t depth_clamp;  // (rasterization depthClampEnable)
    uint8_t alpha_op;  // (fragment: SPEC_ALPHA_OP)
    uint32_t write_mask[8];
    float point_size;  // (vertex: SPEC_POINT_SIZE; points only, 1 otherwise)
} PipeKey;

// state: 0 building, 1 ready, 2 failed. cache_only: build_pipeline only takes it from the pipeline cache (on the
// translating thread, at the draw that first needs it) - else it stays 0 and goes to the background builders
typedef struct { PipeKey k; uint64_t hash; VkPipeline pipe; _Atomic int state; bool cache_only; _Atomic bool taken; } Pipe;
#define PIPE_TAB 32768  // (never full: a game learns thousands as it is played)
static struct { uint64_t key; Pipe *pipe; } pipe_tab[PIPE_TAB];

// 8 bytes a step (PipeKey is ~700 bytes, hashed per draw); in-memory tables only - hmix values are compared with
// stored constants (fragment-shader hashes) and must not change.
static uint64_t hash_words(uint64_t h, const void *p, size_t n) {
    const uint8_t *b = p;
    for (; n >= 8; n -= 8, b += 8) { uint64_t w; memcpy(&w, b, 8); h = (h ^ w) * 0x9E3779B97F4A7C15ull; h ^= h >> 29; }
    for (; n; n--, b++) { h = (h ^ *b) * 0x100000001B3ull; }
    return h ^ (h >> 32);
}

static uint64_t pipe_hash(const PipeKey *k) {
    enum { W = sizeof *k / 32 * 32 };
    uint64_t l[4] = {0xcbf29ce484222325ull, 0x84222325cbf29ce4ull, 0x9E3779B97F4A7C15ull, 0xC2B2AE3D27D4EB4Full}, w[4];
    for (size_t o = 0; o < W; o += 32) {  // (four lanes: each step of one waits for its multiplication, a draw's time counts)
        memcpy(w, (const uint8_t *)k + o, 32);
        for (int i = 0; i < 4; i++) l[i] = (l[i] ^ w[i]) * 0x9E3779B97F4A7C15ull, l[i] ^= l[i] >> 29;
    }
    uint64_t h = hash_words(hash_words(0, l, sizeof l), (const uint8_t *)k + W, sizeof *k - W);
    return h ? h : 1;
}

static uint64_t hmix(uint64_t h, const void *p, size_t n) {
    const uint8_t *b = p;
    for (size_t i = 0; i < n; i++) { h ^= b[i]; h *= 0x100000001B3ull; }
    return h;
}

static VkPrimitiveTopology topo_class_base(uint8_t c) {
    return c == 0 ? VK_PRIMITIVE_TOPOLOGY_POINT_LIST : c == 1 ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
}

static void build_pipeline(void *arg) {
    Pipe *pp = arg;
    PipeKey *k = &pp->k;
    VkPipelineShaderStageRequiredSubgroupSizeCreateInfo sg = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO,
                                                              .requiredSubgroupSize = 32};
    // the draw state the stages read as specialization constants (pipeline/shaders_spv.py)
    struct { float point_size; VkBool32 pad[32]; } vsd = {k->point_size, {0}};
    VkSpecializationMapEntry vme[33] = {{SPEC_POINT_SIZE, 0, 4}};
    uint32_t nvme = 1;
    for (uint32_t l = 0; l < 32; l++)
        if ((k->prog->pad >> l) & 1) {
            vsd.pad[l] = VK_TRUE;
            vme[nvme++] = (VkSpecializationMapEntry){SPEC_PAD + l, 4 + 4 * l, 4};
        }
    struct { float point_size; VkBool32 pad[32]; } gsd = {k->point_size, {0}};  // (the geometry stage's: the same, gpad)
    VkSpecializationMapEntry gme[33] = {{SPEC_POINT_SIZE, 0, 4}};
    uint32_t ngme = 1;
    for (uint32_t l = 0; l < 32; l++)
        if ((k->prog->gpad >> l) & 1) {
            gsd.pad[l] = VK_TRUE;
            gme[ngme++] = (VkSpecializationMapEntry){SPEC_PAD + l, 4 + 4 * l, 4};
        }
    uint32_t fsd = k->alpha_op;
    VkSpecializationMapEntry fme = {SPEC_ALPHA_OP, 0, 4};
    VkSpecializationInfo vsi = {nvme, vme, sizeof vsd, &vsd}, fsi = {1, &fme, 4, &fsd}, gsi = {ngme, gme, sizeof gsd, &gsd};
    VkPipelineShaderStageCreateInfo stages[3] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = k->prog->vs, .pName = "main",
         .pNext = (g_vk.subgroup32 & VK_SHADER_STAGE_VERTEX_BIT) ? &sg : NULL, .pSpecializationInfo = &vsi},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = k->prog->fs, .pName = "main",
         .pNext = (g_vk.subgroup32 & VK_SHADER_STAGE_FRAGMENT_BIT) ? &sg : NULL, .pSpecializationInfo = k->prog->fi ? &fsi : NULL},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_GEOMETRY_BIT, .module = k->prog->gs, .pName = "main",
         .pNext = (g_vk.subgroup32 & VK_SHADER_STAGE_GEOMETRY_BIT) ? &sg : NULL, .pSpecializationInfo = &gsi}};
    VkVertexInputAttributeDescription va[32];
    VkVertexInputBindingDescription vb[17];
    VkVertexInputBindingDivisorDescriptionEXT vd[17];
    uint32_t na = 0, nb = 0, nd = 0;
    for (int i = 0; i < 32; i++)
        if (k->attr_mask & (1u << i)) va[na++] = (VkVertexInputAttributeDescription){(uint32_t)i, k->attr_bind[i], k->attr_fmt[i], k->attr_off[i]};
    for (uint32_t s = 0; s < 17; s++) {
        if (!(k->used_streams & (1u << s))) continue;
        bool inst = k->divisor[s] != 0;
        vb[nb++] = (VkVertexInputBindingDescription){s, k->stride[s], inst ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX};
        if (inst && k->divisor[s] > 1 && g_vk.divisor) vd[nd++] = (VkVertexInputBindingDivisorDescriptionEXT){s, k->divisor[s]};
    }
    VkPipelineVertexInputDivisorStateCreateInfoEXT dvi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO_EXT,
                                                          .vertexBindingDivisorCount = nd, .pVertexBindingDivisors = vd};
    if (k->prog->mesh) {
        stages[0].stage = VK_SHADER_STAGE_MESH_BIT_EXT, stages[0].pNext = NULL, stages[0].pSpecializationInfo = NULL;
        stages[2].stage = VK_SHADER_STAGE_TASK_BIT_EXT, stages[2].pNext = NULL, stages[2].pSpecializationInfo = NULL;
    }
    VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, .pNext = nd ? &dvi : NULL,
                                               .vertexBindingDescriptionCount = nb, .pVertexBindingDescriptions = vb,
                                               .vertexAttributeDescriptionCount = na, .pVertexAttributeDescriptions = va};
    VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                 .topology = topo_class_base(k->topo_class)};
    VkPipelineViewportDepthClipControlCreateInfoEXT dcc = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_DEPTH_CLIP_CONTROL_CREATE_INFO_EXT,
                                                           .negativeOneToOne = VK_TRUE};
    VkPipelineViewportStateCreateInfo vs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .pNext = k->depth_m1 ? &dcc : NULL,
                                            .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                 .depthClampEnable = k->depth_clamp,
                                                 .polygonMode = k->poly_fill ? VK_POLYGON_MODE_FILL : VK_POLYGON_MODE_LINE, .lineWidth = 1};
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                               .rasterizationSamples = (VkSampleCountFlagBits)k->samples, .alphaToCoverageEnable = k->a2c};
    VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkPipelineColorBlendAttachmentState cba[8] = {0};
    for (uint32_t i = 0; i < k->ncolor; i++) {
        cba[i].colorWriteMask = k->write_mask[i];
        if ((k->blend_on >> i) & 1) {
            const uint8_t *b = k->blend[i];
            cba[i].blendEnable = VK_TRUE;
            cba[i].srcColorBlendFactor = blend_factor(b[1]);
            cba[i].dstColorBlendFactor = blend_factor(b[2]);
            cba[i].srcAlphaBlendFactor = blend_factor(b[3]);
            cba[i].dstAlphaBlendFactor = blend_factor(b[4]);
            cba[i].colorBlendOp = blend_op(b[5]);
            cba[i].alphaBlendOp = blend_op(b[6]);
        }
    }
    VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                                              .attachmentCount = k->ncolor, .pAttachments = cba};
    VkDynamicState dyn[NDYN];  // (mesh pipelines have no input assembly to be dynamic)
    uint32_t ndyn = 0;
    for (uint32_t i = 0; i < NDYN; i++)
        if (!k->prog->mesh || (DYN[i] != VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY && DYN[i] != VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE)) dyn[ndyn++] = DYN[i];
    VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
                                           .dynamicStateCount = ndyn, .pDynamicStates = dyn};
    VkPipelineRenderingCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = k->ncolor,
                                        .pColorAttachmentFormats = k->color, .depthAttachmentFormat = k->depth,
                                        .stencilAttachmentFormat = k->stencil};
    VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri,
                                       .stageCount = k->prog->gs ? 3 : 2,
                                       .pStages = stages, .pVertexInputState = k->prog->mesh ? NULL : &vi,
                                       .pInputAssemblyState = k->prog->mesh ? NULL : &ia, .pViewportState = &vs,
                                       .pRasterizationState = &rs, .pMultisampleState = &ms, .pDepthStencilState = &ds,
                                       .pColorBlendState = &cb, .pDynamicState = &dy, .layout = k->prog->layout};
    if (pp->cache_only) {  // (cached or nothing: the driver fails at once where it would have to compile)
        pi.flags |= VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT;
        uint64_t t0 = SDL_GetTicksNS();
        VkResult r = vkCreateGraphicsPipelines(g_vk.dev, vk_pcache(), 1, &pi, NULL, &pp->pipe);
        atomic_fetch_add(&stat_pipe_ns, SDL_GetTicksNS() - t0);
        if (r == VK_SUCCESS) {
            atomic_fetch_add(&stat_pipes_cached, 1);
            atomic_store(&pp->state, 1);
        } else {
            pp->pipe = VK_NULL_HANDLE;  // (VK_PIPELINE_COMPILE_REQUIRED: the caller queues the real build)
        }
        return;
    }
    snprintf(os_thread_doing, sizeof os_thread_doing,
             "building a pipeline in the driver: vs %016llx fs %016llx, %u colour targets (fmt %d %d), depth fmt %d, %u samples, "
             "topology class %u, blend %#x, attributes %#x, alpha test %u", (unsigned long long)k->prog->np->key,
             (unsigned long long)(k->prog->fp ? k->prog->fp->key : 0), k->ncolor, k->color[0], k->color[1], k->depth, k->samples,
             k->topo_class, k->blend_on, k->attr_mask, k->alpha_op);
    uint64_t t0_ = SDL_GetTicksNS();
    VkResult r = vkCreateGraphicsPipelines(g_vk.dev, vk_pcache(), 1, &pi, NULL, &pp->pipe);
    os_thread_doing[0] = 0;
    atomic_fetch_add(&stat_pipe_ns, SDL_GetTicksNS() - t0_);
    nx_event_add(NXE_COMPILES, 1), nx_event_add(NXE_COMPILE_NS, SDL_GetTicksNS() - t0_);
    atomic_fetch_add(&stat_pipes_new, 1);
    if (r != VK_SUCCESS) {
        static int n;
        if (n++ < 10) LOG("[vk] pipeline creation failed: %d\n", r);
    }
    atomic_fetch_add(&stat_compiles, 1);
    atomic_store(&pp->state, r == VK_SUCCESS ? 1 : 2);
}

// ---- known pipelines (mtl_pipelines.bin, which comes with a game): what earlier runs drew with, noted by the Metal back
// end (metal/exec.m AheadRec: the same state but for its formats). Built in the background as the game starts, and
// handed to the draws: a first visit no longer stops for them. NX_VK_NO_KNOWN=1: off.
typedef struct {
    uint64_t vk, fk, cs, prog, color[8], depth, stencil;
    uint32_t ncolor, samples, attr_fmt[32], attr_off[32], attr_bind[32], attr_mask, stride[17], divisor[17], used_streams;
    uint8_t blend[8][8], blend_on, a2c, topo_class, depth_m1, flip_y, alpha_op, pad[2];
    uint32_t write_mask[8];
    float point_size;
} KnownRec;
_Static_assert(sizeof(KnownRec) == 760, "metal/exec.m AheadRec");
static Pipe *known;
static _Atomic size_t known_next, known_left;
static size_t known_n;
static uint64_t known_t0;
static struct { uint64_t key; Pipe *pipe; } known_tab[PIPE_TAB];  // (by key, as pipe_tab; read once known_left is set)

static Pipe *known_take(uint64_t ph) {
    if (!atomic_load(&known_left)) return NULL;
    for (uint32_t s = (uint32_t)(ph ^ (ph >> 29)) & (PIPE_TAB - 1); known_tab[s].key; s = (s + 1) & (PIPE_TAB - 1))
        if (known_tab[s].key == ph) return known_tab[s].pipe;
    return NULL;
}

static VkFormat known_format(uint64_t mtl) {
    switch (mtl) {
    case 10: return VK_FORMAT_R8_UNORM;
    case 20: return VK_FORMAT_R16_UNORM;
    case 25: return VK_FORMAT_R16_SFLOAT;
    case 30: return VK_FORMAT_R8G8_UNORM;
    case 55: return VK_FORMAT_R32_SFLOAT;
    case 70: return VK_FORMAT_R8G8B8A8_UNORM;
    case 71: return VK_FORMAT_R8G8B8A8_SRGB;
    case 90: return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    case 92: return VK_FORMAT_B10G11R11_UFLOAT_PACK32;
    case 105: return VK_FORMAT_R32G32_SFLOAT;
    case 110: return VK_FORMAT_R16G16B16A16_UNORM;
    case 113: return VK_FORMAT_R16G16B16A16_UINT;
    case 115: return VK_FORMAT_R16G16B16A16_SFLOAT;
    case 123: return VK_FORMAT_R32G32B32A32_UINT;
    case 125: return VK_FORMAT_R32G32B32A32_SFLOAT;
    case 250: return VK_FORMAT_D16_UNORM;
    case 252: return VK_FORMAT_D32_SFLOAT;
    case 260: return vk_depth24_stencil8();
    default: return VK_FORMAT_UNDEFINED;
    }
}

static bool known_key(PipeKey *k, const KnownRec *r) {
    static const uint8_t nvn[56] = {  // (the NVN vertex format of each of Metal's)
        0,    0x0F, 0x1B, 0x27, 0x10, 0x1C, 0x28, 0x0D, 0x19, 0x25, 0x0E, 0x1A, 0x26, 0x14, 0x20, 0x2C, 0x15, 0x21, 0x2D,
        0x12, 0x1E, 0x2A, 0x13, 0x1F, 0x2B, 0x11, 0x1D, 0x29, 0x0A, 0x16, 0x22, 0x2E, 0x0C, 0x18, 0x24, 0x30, 0x0B, 0x17,
        0x23, 0x2F, 0x69, 0x3D, 0,    0,    0,    0x03, 0x04, 0x01, 0x02, 0x08, 0x09, 0x06, 0x07, 0x05, 0x3F, 0x40};
    memset(k, 0, sizeof *k);
    k->ncolor = r->ncolor, k->samples = r->samples;
    for (int i = 0; i < 8; i++)
        if (r->color[i] && !(k->color[i] = known_format(r->color[i]))) return false;
    if (r->depth && !(k->depth = known_format(r->depth))) return false;
    if (r->stencil) k->stencil = k->depth;
    k->attr_mask = r->attr_mask, k->used_streams = r->used_streams;
    for (int i = 0; i < 32; i++) {
        if (!(r->attr_mask & (1u << i))) continue;
        if (r->attr_fmt[i] >= 56 || !nvn[r->attr_fmt[i]]) return false;
        k->attr_fmt[i] = r->attr_bind[i] == ZERO_BINDING ? VK_FORMAT_R32G32B32A32_SFLOAT : vertex_format_supported(vertex_format(nvn[r->attr_fmt[i]]));
        k->attr_off[i] = r->attr_off[i], k->attr_bind[i] = r->attr_bind[i];
    }
    memcpy(k->stride, r->stride, sizeof k->stride);
    for (int i = 0; i < 17; i++) k->divisor[i] = r->divisor[i] > 1 && !g_vk.divisor ? 1 : r->divisor[i];
    memcpy(k->blend, r->blend, sizeof k->blend);
    k->blend_on = r->blend_on, k->a2c = r->a2c, k->topo_class = r->topo_class, k->depth_m1 = r->depth_m1, k->alpha_op = r->alpha_op;
    k->poly_fill = 1;
    memcpy(k->write_mask, r->write_mask, sizeof k->write_mask);
    k->point_size = r->point_size;
    return true;
}

static void known_builder(void *arg) {
    (void)arg;
    os_thread_set_name("vk known pipelines");
    for (size_t i; (i = atomic_fetch_add(&known_next, 1)) < known_n;) {
        Pipe *p = &known[i];
        if (!atomic_exchange(&p->taken, true)) {  // (else a draw came first)
            p->cache_only = g_vk.cache_control;  // (there from an earlier run: not a new one to save)
            build_pipeline(p);
            p->cache_only = false;
            if (atomic_load(&p->state) == 0) build_pipeline(p);
        }
        if (atomic_fetch_sub(&known_left, 1) == 2)  // (never 0 again: known_take)
            LOG("[vk] known pipelines: %zu in %.0f ms\n", known_n, (SDL_GetTicksNS() - known_t0) / 1e6);
    }
}

static void known_pipelines(void) {  // (the warm-up's thread)
    FILE *f = getenv("NX_VK_NO_KNOWN") ? NULL : fopen("mtl_pipelines.bin", "rb");
    if (!f) return;
    known_t0 = SDL_GetTicksNS();
    uint32_t head[2] = {0};
    static struct { uint64_t h; Prog *p; } progs[WARM_TAB];
    size_t cap = 0;
    KnownRec r;
    if (fread(head, sizeof head, 1, f) == 1 && head[0] == 0x4B504C01u && head[1] == sizeof r)
        while (fread(&r, sizeof r, 1, f) == 1) {
            PipeKey k;
            if (r.cs || !known_key(&k, &r)) continue;
            uint64_t h = r.vk * 0x9E3779B97F4A7C15ull ^ (r.fk ? r.fk : 0x5f5f);  // (as get_program)
            uint32_t s = (uint32_t)(h ^ (h >> 31)) & (WARM_TAB - 1);
            while (progs[s].h && progs[s].h != h) s = (s + 1) & (WARM_TAB - 1);
            if (!progs[s].h) {
                progs[s].h = h;
                progs[s].p = warm_prog(&(WarmRec){.h = h, .vk = r.vk, .fk = r.fk});
                if (progs[s].p) {
                    int kind = r.color[0] == 113 || r.color[0] == 123;  // (whole numbers)
                    progs[s].p->uses_tint = progs[s].p->fi && (progs[s].p->fi->out_mask & 7) && r.ncolor && r.color[0] && !kind;
                    compile_program(progs[s].p);
                    if (atomic_load(&progs[s].p->state) == 1) warm_give(progs[s].p);
                }
            }
            if (!progs[s].p || atomic_load(&progs[s].p->state) != 1) continue;
            k.prog = progs[s].p;
            if (known_n == cap) known = realloc(known, (cap = cap ? cap * 2 : 1024) * sizeof *known);
            memset(&known[known_n], 0, sizeof *known);
            known[known_n++].k = k;
        }
    fclose(f);
    if (!known_n) return;
    for (size_t i = 0; i < known_n && i < PIPE_TAB / 2; i++) {
        uint64_t ph = pipe_hash(&known[i].k);
        uint32_t s = (uint32_t)(ph ^ (ph >> 29)) & (PIPE_TAB - 1);
        while (known_tab[s].key && known_tab[s].key != ph) s = (s + 1) & (PIPE_TAB - 1);
        known_tab[s].key = ph, known_tab[s].pipe = &known[i];
    }
    atomic_store(&known_left, known_n + 1);
    int n = SDL_GetNumLogicalCPUCores() / 2;
    for (int i = 0; i < (n < 2 ? 2 : n); i++) os_thread_create(known_builder, NULL, 1 << 20);
}

// ================================================================== feedback snapshots (renderer.m resolve_feedback)
static NvnTexture *feedback_tex[4];
static VkImageView feedback_view[4];
static VkImageView feedback_aview[4];  // (the snapshot as a 2D array: every layer; NULL: a 2D source)
static uint32_t feedback_skip[4];  // (target level + 1: t sampled itself, through views without that level; 0: the snapshot)
static int nfeedback;
static uint64_t g_cur_fs_hash;
static NvnTexture *snap_tex[8];
static bool snap_ok[8];
static const char *snap_why[8];
static const char *snap_reason = "?";
static void snapshots_invalidate(NvnTexture *t) {
    for (int i = 0; i < 8; i++) if ((!t || snap_tex[i] == t) && snap_ok[i]) { snap_ok[i] = false; snap_why[i] = snap_reason; }
    if (!t) g_all_written = g_pass_seq;  // (clears, copies, dispatches: everything written, in this pass if one is open)
}

// ---- NX_VK_FEEDBACK=direct: a draw that samples one of its attachments samples the attachment itself, as eden does
// (a barrier, no copy). Every pass begins after a full barrier (begin_pass), so an attachment written before the
// current pass began is safe to sample; one written in it restarts the pass first, and one sampled in it restarts the
// pass before it is written (a read and a later write of one image in a pass are not ordered). A draw may write the
// colour target it samples (BotW's G-buffer draws, 477 a frame, read the targets they blend into): each fragment reads
// its pixel before writing it, and overlapping triangles of one draw are unordered on the console too. The copy stays
// for a draw writing the depth it samples. g_pass_seq numbers the passes; per texture, the passes of its last draw
// write and direct read (unknown: written in this one).
typedef struct { NvnTexture *t; uint64_t w, s; } FbRec;
static FbRec fb_rec[64];  // (32 sets of 2, by texture address)
static NvnTexture *fb_sampled[4];  // (this draw's direct reads, noted in the pass it runs in: fb_after_begin)
static int nfb_sampled;
static bool fb_direct_on(void) {
    static int on = -1;
    if (on < 0) on = getenv("NX_VK_FEEDBACK") && !strcmp(getenv("NX_VK_FEEDBACK"), "direct");
    return on;
}
static uint64_t fb_last(const FbRec *r) { return !r->t ? 0 : r->w > r->s ? r->w : r->s; }
static FbRec *fb_find(NvnTexture *t, bool make) {  // (make: a free record of its set, else the less recently used one)
    FbRec *a = &fb_rec[(((uint32_t)((uintptr_t)t >> 4) * 0x9E3779B1u) >> 27) * 2], *b = a + 1;
    if (a->t == t) return a;
    if (b->t == t) return b;
    if (!make) return NULL;
    FbRec *v = fb_last(a) <= fb_last(b) ? a : b;
    *v = (FbRec){.t = t};
    return v;
}
// (a barrier in the open pass where the driver allows it - only fragment stages can wait there -, else a new pass)
static void fb_order(bool vertex) {
    stat_fb_breaks++;
    if (vertex || !g_vk.pass_barrier) { st.rt_dirty = true; return; }
    rc_pass_barrier();
    g_pass_seq++;
}
static void fb_sample_direct(NvnTexture *t, bool vertex) {
    stat_fb_direct++;
    if (in_pass && !st.rt_dirty) {  // (otherwise begin_pass starts a new pass: its barrier)
        FbRec *r = fb_find(t, false);
        uint64_t w = r ? r->w : g_pass_seq;
        if (g_all_written > w) w = g_all_written;
        if (w == g_pass_seq) fb_order(vertex);
    }
    if (nfb_sampled < 4) fb_sampled[nfb_sampled++] = t;
}
static void fb_before_writes(void) {  // (the draw's attachment writes: after a direct read of them in this pass, a new pass)
    if (!fb_direct_on() || !in_pass || st.rt_dirty) return;
    NvnTexture *wt[9];
    int n = 0;
    if (st.rt.depth && st.ds[0] && st.ds[1]) wt[n++] = st.rt.depth;
    for (int c = 0; c < st.rt.ncolor; c++) if (st.rt.color[c] && ((st.channel_mask >> (c * 4)) & 0xF)) wt[n++] = st.rt.color[c];
    for (int i = 0; i < n; i++) {
        FbRec *r = fb_find(wt[i], false);
        if (r && r->s == g_pass_seq) { fb_order(true); return; }
    }
}
static void fb_after_begin(void) {  // (begin_pass done: the pass this draw runs in)
    if (!fb_direct_on()) return;
    if (st.rt.depth && st.ds[0] && st.ds[1]) fb_find(st.rt.depth, true)->w = g_pass_seq;
    for (int c = 0; c < st.rt.ncolor; c++)
        if (st.rt.color[c] && ((st.channel_mask >> (c * 4)) & 0xF)) fb_find(st.rt.color[c], true)->w = g_pass_seq;
    for (int i = 0; i < nfb_sampled; i++) fb_find(fb_sampled[i], true)->s = g_pass_seq;
    nfb_sampled = 0;
}

typedef struct { NvnTexture *key; TexBackend copy; } Snap;
static Snap snaps[16];
static int nsnaps, snaps_rr, snap_tex_rr;  // (round robin: the next to reuse when full)

static NvnTexture *shader_texture_object(int stage, const NxTexture *t) {  // (bound textures: their handles in cbuf 2)
    int slot = t->cbuf == 2 ? ((int)t->offset * 4 - TEX_HANDLE_BASE) / 8 : -1;
    uint64_t h = (slot >= 0 && slot < 32) ? st.tex[stage][slot] : 0;
    uint32_t tic = h & 0xFFFFF;
    if (!h || !st.tpool || tic >= (uint32_t)st.tpool->count) return NULL;
    return ((NvnTexEntry *)st.tpool->entries)[tic].tex;
}

static bool is_attachment(NvnTexture *t) {
    if (!t) return false;
    if (t == st.rt.depth) return true;
    for (int i = 0; i < st.rt.ncolor; i++) if (t == st.rt.color[i]) return true;
    return false;
}

static TexBackend *snapshot_image(NvnTexture *t, TexBackend *src) {
    Snap *s = NULL;
    for (int i = 0; i < nsnaps; i++) if (snaps[i].key == t) s = &snaps[i];
    if (!s) {
        if (nsnaps == 16) s = &snaps[snaps_rr++ & 15]; else s = &snaps[nsnaps++];
        s->key = t;
    }
    TexBackend *d = &s->copy;
    uint32_t layers = src->depth == 1 && src->samples == 1 ? src->layers : 1;  // (an array: every layer, at the level read)
    if (d->image && (d->width != src->width || d->height != src->height || d->format != src->format || d->layers != layers)) {
        vk_views_forget(d);  // (resolution change)
        vk_defer_image(d->image, d->mem);
        d->image = VK_NULL_HANDLE;
        d->mem = VK_NULL_HANDLE;
    }
    if (!d->image) {
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = src->format,
                                .extent = {src->width, src->height, 1}, .mipLevels = 1, .arrayLayers = layers,
                                .samples = (VkSampleCountFlagBits)src->samples, .tiling = VK_IMAGE_TILING_OPTIMAL,
                                .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &d->image, &d->mem, NULL));
        d->format = src->format; d->width = src->width; d->height = src->height; d->depth = 1; d->layers = layers; d->levels = 1;
        d->samples = src->samples; d->aspect = src->aspect; d->base_type = layers > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
        vk_image_init_layout(vk_cmd(), d->image, d->aspect);
    }
    return d;
}

// (debug frames) a depth image's depth values as a greyscale PGM, stretched over its own min..max
static void debug_save_depth(TexBackend *b, const char *path) {
    if (!b || !b->image || !(b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) || b->format != VK_FORMAT_D32_SFLOAT_S8_UINT) return;
    uint64_t n = (uint64_t)b->width * b->height;
    VkSpan out = vk_readback(n * 4);
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    VkBufferImageCopy c = {.bufferOffset = out.off, .imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1},
                           .imageExtent = {b->width, b->height, 1}};
    vkCmdCopyImageToBuffer(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, out.buf, 1, &c);
    renderer_flush();
    const float *d = out.ptr;
    float lo = 1e30f, hi = -1e30f;
    for (uint64_t i = 0; i < n; i++) { if (d[i] < lo) lo = d[i]; if (d[i] > hi) hi = d[i]; }
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fprintf(f, "P5 %u %u 255\n", b->width, b->height);
    for (uint64_t i = 0; i < n; i++) fputc(hi > lo ? (int)((d[i] - lo) / (hi - lo) * 255.0f) : 0, f);
    fclose(f);
    LOG("[vk] saved %s (%ux%u depth %.6f..%.6f)\n", path, b->width, b->height, lo, hi);
}

// (debug) NX_COPY_TRACE=<frame>: draws' attachments / sampled textures, copies and snapshots of that frame ("[ct]")
static bool ct_on(void) {
    static const char *e = (const char *)1;
    if (e == (const char *)1) e = getenv("NX_COPY_TRACE");
    if (!e) return false;
    static uint64_t memo_f = ~0ull;
    static bool memo;
    uint64_t f = renderer_present_count();
    if (f == memo_f) return memo;
    memo_f = f;
    memo = false;
    for (const char *p = e; *p;) {
        if ((uint64_t)strtoll(p, (char **)&p, 10) == f) { memo = true; break; }
        if (*p == ',') p++; else break;
    }
    if (memo) LOG("[ct] ===== frame %llu\n", (unsigned long long)f);
    return memo;
}
static void ct_draw(Prog *pr, const char *what) {
    LOG("[ct] %s fs %016llx rt", what, (unsigned long long)g_cur_fs_hash);
    for (int i = 0; i < st.rt.ncolor; i++) if (st.rt.color[i]) LOG(" c%d=%p/%#x", i, (void *)st.rt.color[i], st.rt.color[i]->format);
    if (st.rt.depth) LOG(" d=%p/%#x%s", (void *)st.rt.depth, st.rt.depth->format, st.ds[0] && st.ds[1] ? "W" : "");
    LOG(" cm %08x vp %.0f %.0f %.0f %.0f sc %d %d %d %d | tex", st.channel_mask, st.viewport[0][0], st.viewport[0][1], st.viewport[0][2],
        st.viewport[0][3], st.scissor[0][0], st.scissor[0][1], st.scissor[0][2], st.scissor[0][3]);
    const NxStage *infos[2] = {pr->vi, pr->fi};
    for (int sg = 0; sg < 2; sg++)
        for (int i = 0; i < (infos[sg] ? infos[sg]->ntex : 0); i++) {
            NvnTexture *t = shader_texture_object(sg, &infos[sg]->tex[i]);
            if (t) LOG(" %s%p/%#x", sg ? "" : "v:", (void *)t, t->format);
        }
    LOG("\n");
}

// ================================================================== copy elision (depth copies)
// The game copies its main depth buffer whole, every frame, into textures that are then only sampled while the
// source keeps its depth (the water / transparency depth input), or that get their depth cleared right away
// (stencil kept). At 3x internal resolution each such copy is ~0.15 ms of pure bandwidth. Instead of copying, the
// destination becomes an alias: sampling it (and copying from it) reads the source's image. The alias ends before
// anything changes either side:
//   - the source is about to be overwritten whole (both aspects cleared): the two images swap - the destination
//     keeps the contents without a copy, the source is cleared in the destination's old image;
//   - the destination is about to be overwritten in some aspects (its depth cleared): only the other aspects are
//     copied (stencil, a quarter of the bytes);
//   - anything else (a draw writing depth / stencil, a partial clear, a copy or upload into either, the
//     destination bound as an attachment, a texture freed or reallocated): the real copy is made first.
// Only same-size, same-format, single-level, single-sample depth/stencil images, whole-image copies.
// NX_VK_COPY_OPT=0: always copy (the old behaviour).
typedef struct { NvnTexture *src, *dst; VkImage simg, dimg; } CopyAlias;
extern uint32_t vk_view_gen;
static CopyAlias aliases[8];
static int naliases;
static uint64_t stat_alias_made, stat_alias_renamed, stat_alias_partial, stat_alias_copied;

static int copy_opt(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("NX_VK_COPY_OPT"); on = e && *e ? atoi(e) : 1; }
    return on;
}

// still valid: both textures keep the images the alias was made with (a resolution change reallocates them)
static bool alias_valid(const CopyAlias *a) {
    const TexBackend *s = a->src->backend, *d = a->dst->backend;
    return s && d && s->image == a->simg && d->image == a->dimg;
}

static void alias_drop(int i) {
    aliases[i] = aliases[--naliases];
    vk_view_gen++;  // (exec.c's per-frame view memo: the destination's views change)
}

// the real copy of the aspects asked for, into the destination's own image
static void alias_copy(CopyAlias *a, VkImageAspectFlags aspects, const char *why) {
    TexBackend *s = a->src->backend, *d = a->dst->backend;
    aspects &= d->aspect;
    if (!aspects) return;
    vk_end_pass();
    st.rt_dirty = true;
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    gp_mark(cb, "copy texture (deferred, %s%s) %ux%u", why, aspects == d->aspect ? "" : ", stencil only", a->dst->width, a->dst->height);
    VkImageCopy c = {.srcSubresource = {aspects, 0, 0, 1}, .dstSubresource = {aspects, 0, 0, 1}, .extent = {d->width, d->height, 1}};
    vkCmdCopyImage(cb, s->image, VK_IMAGE_LAYOUT_GENERAL, d->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
    if (aspects == d->aspect) stat_alias_copied++; else stat_alias_partial++;
    if (ct_on()) LOG("[ct] alias copy %p -> %p aspects %#x (%s)\n", (void *)a->src, (void *)a->dst, aspects, why);
}

// t is about to be written; full: the aspects of it the write overwrites whole (0: unknown / partial)
static void alias_before_write(NvnTexture *t, VkImageAspectFlags full, const char *why) {
    if (!naliases || !t) return;
    for (int i = naliases - 1; i >= 0; i--) {
        CopyAlias *a = &aliases[i];
        if (!alias_valid(a)) { alias_drop(i); continue; }
        if (a->dst != t) continue;
        // (NX_VK_COPY_OPT=2: all aspects even then - for comparing the stencil-only copy's cost)
        alias_copy(a, ((TexBackend *)t->backend)->aspect & (copy_opt() == 2 ? ~0u : ~full), why);
        alias_drop(i);
    }
    NvnTexture *heir = NULL;  // t overwritten whole: one destination can take its image instead of a copy
    if (t->backend && (((TexBackend *)t->backend)->aspect & ~full) == 0)
        for (int i = 0; i < naliases && !heir; i++) if (aliases[i].src == t) heir = aliases[i].dst;
    for (int i = naliases - 1; i >= 0; i--) {
        CopyAlias *a = &aliases[i];
        if (a->src != t || a->dst == heir) continue;
        alias_copy(a, ((TexBackend *)a->dst->backend)->aspect, why);
        alias_drop(i);
    }
    int rename = -1;
    for (int i = 0; i < naliases; i++) if (heir && aliases[i].src == t && aliases[i].dst == heir) rename = i;
    if (rename >= 0) {
        CopyAlias *a = &aliases[rename];
        TexBackend *s = a->src->backend, *d = a->dst->backend;
        vk_end_pass();
        st.rt_dirty = true;
        VkImage im = s->image; s->image = d->image; d->image = im;
        VmaAllocation m = s->mem; s->mem = d->mem; d->mem = m;
        vk_views_forget(s);
        vk_views_forget(d);
        stat_alias_renamed++;
        if (ct_on()) LOG("[ct] alias rename %p -> %p (%s)\n", (void *)a->src, (void *)a->dst, why);
        alias_drop(rename);
    }
}

// the texture whose image holds t's contents (t itself unless it is an alias)
static NvnTexture *alias_read(NvnTexture *t) {
    for (int i = 0; i < naliases; i++)
        if (aliases[i].dst == t) {
            if (alias_valid(&aliases[i])) return aliases[i].src;
            alias_drop(i);
            return t;
        }
    return t;
}

// copy_texture: a whole-image copy that can be an alias instead (true: done)
static bool alias_make(NvnTexture *src, NvnTexture *dst, TexBackend *s, TexBackend *d) {
    if (!copy_opt() || src == dst) return false;
    if (!(s->aspect & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT))) return false;
    if (s->format != d->format || s->width != d->width || s->height != d->height || s->aspect != d->aspect || s->levels != 1 ||
        d->levels != 1 || s->layers != 1 || d->layers != 1 || s->depth != 1 || d->depth != 1 || s->samples != 1 || d->samples != 1 ||
        s->base_type != d->base_type || s->presented || d->presented || !s->image || !d->image || !s->gpu_owned || !d->gpu_owned)
        return false;
    // the destination's previous contents (or alias) are replaced whole; a destination that is itself the source of
    // aliases gets those resolved first
    alias_before_write(dst, d->aspect, "copy dst");
    src = alias_read(src);  // (a copy of an alias: of its source)
    s = src->backend;
    if (src == dst) return true;  // (copied back onto itself)
    if (naliases == (int)(sizeof aliases / sizeof aliases[0])) return false;
    aliases[naliases++] = (CopyAlias){src, dst, s->image, d->image};
    vk_view_gen++;
    stat_alias_made++;
    return true;
}

// textures.c: t is being freed - an alias source hands its contents over first
void vk_alias_texture_destroyed(NvnTexture *t) {
    if (naliases) alias_before_write(t, 0, "freed");
}
void vk_alias_reset(void) { naliases = 0; }  // (reboot: every texture goes)

// (renderer_stats, once per stats interval) copies made aliases / renamed / partly or fully copied later
void vk_alias_stats(void) {
    static int n;
    if (!stat_alias_made || (n++ > 5 && n % 30)) return;
    LOG("[vk] copy alias: %llu made, %llu renamed, %llu stencil-only, %llu copied later (live %d)\n",
        (unsigned long long)stat_alias_made, (unsigned long long)stat_alias_renamed, (unsigned long long)stat_alias_partial,
        (unsigned long long)stat_alias_copied, naliases);
    stat_alias_made = stat_alias_renamed = stat_alias_partial = stat_alias_copied = 0;
}

// draws: attachments written (or a destination bound at all) end the aliases involved
static void alias_draw_check(void) {
    if (!naliases) return;
    for (int i = 0; i < st.rt.ncolor; i++)
        if (st.rt.color[i]) alias_before_write(st.rt.color[i], 0, "color target");
    NvnTexture *d = st.rt.depth;
    if (!d) return;
    bool writes = (st.ds[0] && st.ds[1]) || (st.ds[3] && ((st.stencil_mask[0] | st.stencil_mask[1]) & 0xFF));
    bool is_dst = false;
    for (int i = 0; i < naliases; i++) is_dst |= aliases[i].dst == d;
    if (writes || is_dst) alias_before_write(d, 0, writes ? "depth write" : "dst bound");
}

// ================================================================== storage seen through two formats
// On the console a texture is a description of memory: two objects of different formats over one storage are the
// same bytes read two ways. Here each object has its own image, so the bytes go across by copy: before a texture
// with shared_storage (objects.c) is sampled or written, the newest image another format has written over its
// storage - same size, levels and samples, colour, the same host texel size: a bit copy is what the console's memory
// holds - is copied into it. Mario Kart 8 Deluxe draws its normals into an RGB10A2 target and reads the same memory
// as RGBA8 (the shadow factor in the top byte); as two images the RGBA8 read zero, every lit surface was lit at a
// tenth (the factor's floor) - a black road. NX_VK_NO_STORAGE_SYNC=1: off (A/B).
static uint64_t g_wseq;
static uint32_t host_texel_bytes(VkFormat f) {
    switch (f) {
    case VK_FORMAT_R8_UNORM: case VK_FORMAT_R8_SNORM: case VK_FORMAT_R8_UINT: case VK_FORMAT_R8_SINT: return 1;
    case VK_FORMAT_R8G8_UNORM: case VK_FORMAT_R8G8_SNORM: case VK_FORMAT_R8G8_UINT: case VK_FORMAT_R8G8_SINT:
    case VK_FORMAT_R16_UNORM: case VK_FORMAT_R16_SNORM: case VK_FORMAT_R16_UINT: case VK_FORMAT_R16_SINT: case VK_FORMAT_R16_SFLOAT:
    case VK_FORMAT_R5G6B5_UNORM_PACK16: case VK_FORMAT_B5G6R5_UNORM_PACK16: case VK_FORMAT_A1R5G5B5_UNORM_PACK16:
    case VK_FORMAT_R5G5B5A1_UNORM_PACK16: case VK_FORMAT_R4G4B4A4_UNORM_PACK16: return 2;
    case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_R8G8B8A8_SNORM: case VK_FORMAT_R8G8B8A8_UINT: case VK_FORMAT_R8G8B8A8_SINT:
    case VK_FORMAT_R8G8B8A8_SRGB: case VK_FORMAT_B8G8R8A8_UNORM: case VK_FORMAT_B8G8R8A8_SRGB:
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32: case VK_FORMAT_A2B10G10R10_UINT_PACK32: case VK_FORMAT_B10G11R11_UFLOAT_PACK32:
    case VK_FORMAT_E5B9G9R9_UFLOAT_PACK32: case VK_FORMAT_R16G16_UNORM: case VK_FORMAT_R16G16_SNORM: case VK_FORMAT_R16G16_UINT:
    case VK_FORMAT_R16G16_SINT: case VK_FORMAT_R16G16_SFLOAT: case VK_FORMAT_R32_UINT: case VK_FORMAT_R32_SINT:
    case VK_FORMAT_R32_SFLOAT: return 4;
    case VK_FORMAT_R16G16B16A16_UNORM: case VK_FORMAT_R16G16B16A16_SNORM: case VK_FORMAT_R16G16B16A16_UINT:
    case VK_FORMAT_R16G16B16A16_SINT: case VK_FORMAT_R16G16B16A16_SFLOAT: case VK_FORMAT_R32G32_UINT: case VK_FORMAT_R32G32_SINT:
    case VK_FORMAT_R32G32_SFLOAT: return 8;
    case VK_FORMAT_R32G32B32A32_UINT: case VK_FORMAT_R32G32B32A32_SINT: case VK_FORMAT_R32G32B32A32_SFLOAT: return 16;
    default: return 0;  // (compressed, depth, anything else: not copied across)
    }
}
static bool storage_sync_on(void) {
    static int off = -1;
    if (off < 0) off = getenv("NX_VK_NO_STORAGE_SYNC") != NULL;
    return !off;
}
// The latest write to each shared storage (by its memory: address, else pool and offset): storage_sync looks at the
// other objects over a storage only when it was written after the object's own image - not at every draw that samples
// it (the walk over the objects took 15% of the backend thread while a course loaded).
#define SW_TAB 4096
static struct { uint64_t key, seq; } sw_tab[SW_TAB];
static uint32_t sw_n;  // (entries; at 3/4 no more are added, and a storage not in it is always looked at)
static uint64_t storage_key(const NvnTexture *t) {
    return t->addr ? t->addr : ((uint64_t)(uintptr_t)t->pool_id ^ (t->pool_offset * 0x9E3779B97F4A7C15ull)) | 1;
}
static uint64_t *storage_seq(const NvnTexture *t, bool add) {  // (null: not in the table and not added)
    uint64_t k = storage_key(t);
    for (uint32_t i = (uint32_t)((k * 0x9E3779B97F4A7C15ull) >> 52) % SW_TAB, n = 0; n < SW_TAB; i = (i + 1) % SW_TAB, n++) {
        if (sw_tab[i].key == k) return &sw_tab[i].seq;
        if (!sw_tab[i].key) {
            if (!add || sw_n >= SW_TAB * 3 / 4) return NULL;
            sw_n++;
            sw_tab[i].key = k;
            return &sw_tab[i].seq;
        }
    }
    return NULL;  // (full: storage_sync then always looks)
}
// t's image is being written by the GPU (a draw into it, a clear, a copy, a compute store)
static void storage_written(NvnTexture *t) {
    if (!t || !t->shared_storage || !t->backend) return;
    ((TexBackend *)t->backend)->wseq = ++g_wseq;
    uint64_t *q = storage_seq(t, true);
    if (q) *q = g_wseq;
}
// before t is sampled or written: what another format wrote over its storage since t's image last was
static void storage_sync(NvnTexture *t) {
    if (!t || !t->shared_storage || !storage_sync_on()) return;
    {   // (nothing written over its storage since its own image was: nothing to copy)
        uint64_t *q = storage_seq(t, false), mine_ = t->backend ? ((TexBackend *)t->backend)->wseq : 0;
        bool full = !q && sw_n >= SW_TAB * 3 / 4;  // (a full table: look)
        if (!full && (!q || *q <= mine_)) return;
    }
    extern int nvn_texture_storage_siblings(NvnTexture *t, NvnTexture **out, int max);
    NvnTexture *sib[8];
    int n = nvn_texture_storage_siblings(t, sib, 8);
    uint64_t mine = t->backend ? ((TexBackend *)t->backend)->wseq : 0;
    NvnTexture *src = NULL;
    for (int i = 0; i < n; i++) {
        uint64_t w = ((TexBackend *)sib[i]->backend)->wseq;
        if (w > mine && (!src || w > ((TexBackend *)src->backend)->wseq)) src = sib[i];
    }
    if (!src) return;
    TexBackend *s = src->backend;
    TexBackend *d = vk_tex(t, true);  // (GPU-owned from now on: the copy is its contents, not the CPU's)
    d->wseq = s->wseq;  // (in step, copied or not: not looked at again until one of them is written)
    VkImageAspectFlags color = VK_IMAGE_ASPECT_COLOR_BIT;
    uint32_t tb = host_texel_bytes(d->format);
    // (sizes may differ: Luigi's Mansion 3's dynamic resolution keeps objects of every size from 1920x1080 down to
    // 1600x900 over one memory, fills the whole of one and reads it through another with 0..1 coordinates - its TAA
    // writes 1920x1080, the next pass reads that through the 1600x900 object; a half-size buffer drawn at 960x540 is
    // read as 800x450. The picture is scaled across: copying the top-left overlap read a corner, zoomed in 1600/1920
    // a step, and its depth of field laid that over the scene - the opening's second, see-through picture)
    if (!s->image || !d->image || s->aspect != color || d->aspect != color || !tb || tb != host_texel_bytes(s->format) ||
        s->depth != d->depth || s->samples != d->samples) {
        static int nlog;
        if (nlog++ < 8 || (getenv("NX_LOG_STORAGE_SYNC") && nlog < 200))
            LOG("[vk] storage shared by formats %#x and %#x: not copied (%ux%u %s vs %ux%u %s, %u/%u bytes a texel)\n", src->format,
                t->format, s->width, s->height, s->aspect == color ? "colour" : "depth", d->width, d->height,
                d->aspect == color ? "colour" : "depth", host_texel_bytes(s->format), tb);
        return;
    }
    uint32_t levels = s->levels < d->levels ? s->levels : d->levels, layers = s->layers < d->layers ? s->layers : d->layers;
    bool scaled = (s->width != d->width || s->height != d->height) && s->samples == 1;
    VkImageCopy rg[16];
    VkImageBlit bl[16];
    uint32_t nr = 0;
    for (uint32_t lv = 0; lv < levels && nr < 16; lv++, nr++) {
        if (scaled)
            bl[nr] = (VkImageBlit){.srcSubresource = {color, lv, 0, layers}, .dstSubresource = {color, lv, 0, layers},
                                   .srcOffsets = {{0, 0, 0}, {(int32_t)level_extent(s->width, lv), (int32_t)level_extent(s->height, lv),
                                                              (int32_t)level_extent(s->depth, lv)}},
                                   .dstOffsets = {{0, 0, 0}, {(int32_t)level_extent(d->width, lv), (int32_t)level_extent(d->height, lv),
                                                              (int32_t)level_extent(d->depth, lv)}}};
        else
            rg[nr] = (VkImageCopy){.srcSubresource = {color, lv, 0, layers}, .dstSubresource = {color, lv, 0, layers},
                                   .extent = {level_extent(d->width < s->width ? d->width : s->width, lv),
                                              level_extent(d->height < s->height ? d->height : s->height, lv), level_extent(d->depth, lv)}};
    }
    vk_end_pass();
    st.rt_dirty = true;
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    gp_mark(cb, "storage sync %ux%u f%#x -> %ux%u f%#x", s->width, s->height, src->format, d->width, d->height, t->format);
    if (scaled)  // (integer formats can't be filtered)
        vkCmdBlitImage(cb, s->image, VK_IMAGE_LAYOUT_GENERAL, d->image, VK_IMAGE_LAYOUT_GENERAL, nr, bl,
                       rt_kind(t->format) || rt_kind(src->format) ? VK_FILTER_NEAREST : VK_FILTER_LINEAR);
    else
        vkCmdCopyImage(cb, s->image, VK_IMAGE_LAYOUT_GENERAL, d->image, VK_IMAGE_LAYOUT_GENERAL, nr, rg);
    // (the copy is this image's write for the frame: a pass into it next must load it, not take it for an untouched
    // target and clear it - the fresh-target clears below mark their state when asked; Mario Kart 8 Deluxe's decal
    // target came out cleared, its shadow factor 0, the road black)
    (void)renderer_texture_frame_fresh(t), (void)renderer_texture_level_fresh(t), (void)renderer_texture_first_write(t);
    if (ct_on()) LOG("[ct] storage sync %p f%#x -> %p f%#x %ux%u\n", (void *)src, src->format, (void *)t, t->format, d->width, d->height);
    static int nlog;
    if (nlog++ < 4)
        LOG("[vk] storage shared by formats %#x and %#x (%ux%u): the newer one's bits copied across\n", src->format, t->format,
            d->width, d->height);
}
// a draw / dispatch: what it reads and writes in step with their storage's other formats, its writes stamped
static void storage_sync_stage_textures(int stage, const NxStage *si, bool *stores) {
    for (int i = 0; si && i < si->ntex; i++) {
        NvnTexture *t = shader_texture_object(stage, &si->tex[i]);
        if (t && t->shared_storage) {
            storage_sync(t);
            if (si->tex[i].is_image && si->tex[i].image_store) storage_written(t), *stores = true;
        }
    }
}

static double vk_level_nonzero(TexBackend *b, uint32_t level, uint32_t layer);
static double vk_level_nonzero_bpb(TexBackend *b, uint32_t level, uint32_t layer, uint32_t bpb);
static void resolve_feedback(Prog *pr) {
    nfeedback = 0;
    nfb_sampled = 0;
    static int off = -1;
    if (off < 0) off = getenv("NX_NO_FEEDBACK") != NULL;
    if (off) return;
    const NxStage *infos[2] = {pr->vi, pr->fi};
    static int64_t rt_watch = -1;  // NX_LOG_RT_ADDR: what a draw into that storage samples (type, view, itself?)
    if (rt_watch < 0) rt_watch = getenv("NX_LOG_RT_ADDR") ? (int64_t)strtoull(getenv("NX_LOG_RT_ADDR"), NULL, 16) : 0;
    static int rt_cubes = -1;
    if (rt_cubes < 0) rt_cubes = getenv("NX_LOG_RT_CUBES") != NULL;
    if (st.rt.ncolor && st.rt.color[0] && pr->fi &&
        ((rt_watch && st.rt.color[0]->addr == (uint64_t)rt_watch) || (rt_cubes && st.rt.color[0]->target == 8))) {
        static int n;
        for (int i = 0; i < pr->fi->ntex && n < 20000; i++) {
            const NxTexture *nt = &pr->fi->tex[i];
            int slot = nt->cbuf == 2 ? ((int)nt->offset * 4 - TEX_HANDLE_BASE) / 8 : -1;
            uint64_t h = (slot >= 0 && slot < 32) ? st.tex[1][slot] : 0;
            uint32_t tic = h & 0xFFFFF;
            NvnTexEntry *te = h && st.tpool && tic < (uint32_t)st.tpool->count ? &((NvnTexEntry *)st.tpool->entries)[tic] : NULL;
            NvnTexture *t = te ? te->tex : NULL;
            n++;
            LOG("[rt]   frame %llu draw samples b%u textype %d: %ux%u target %u levels %u addr %llx pool %p+%llx tex %p%s view %s level %u+%u layer %u+%u\n",
                (unsigned long long)renderer_present_count(), nt->binding, nt->textype, t ? t->width : 0, t ? t->height : 0,
                t ? t->target : 0, t ? t->levels : 0, t ? (unsigned long long)t->addr : 0ull, t ? (void *)t->pool : NULL,
                t ? (unsigned long long)t->pool_offset : 0ull, (void *)t, t && is_attachment(t) ? " (its own target)" : "",
                te && te->has_view ? "yes" : "no", te && te->has_view && (te->view.setmask & 1) ? te->view.base_level : 0,
                te && te->has_view && (te->view.setmask & 1) ? te->view.num_levels : 0,
                te && te->has_view && (te->view.setmask & 2) ? te->view.min_layer : 0,
                te && te->has_view && (te->view.setmask & 2) ? te->view.num_layers : 0);
            if (rt_cubes && t && t->target == 8 && t->backend)  // (what it holds: face 0, level 0)
                LOG("[rt]     sampled cube level 0 face 0: %.1f%% non-zero\n", 100 * vk_level_nonzero(t->backend, 0, 0));
            if (rt_watch && t && t->addr && getenv("NX_LOG_RT_SRC")) {  // (debug) the sampled texture: the CPU's texels
                // (guest memory) against the GPU's copy (level 0 now) - a source the backend never uploaded samples zero
                uint64_t total = tegra_total_size(&t->layout), nz = 0;
                const uint8_t *m = (const uint8_t *)GP(t->addr);
                for (uint64_t k = 0; k < total; k += 2) nz += m[k] | m[k + 1];
                TexBackend *tb = t->backend;
                uint32_t tsc = (uint32_t)(h >> 20) & 0xFFF;
                const NvnSamplerDesc *sd = st.spool && tsc < (uint32_t)st.spool->count ? &((NvnSamplerDesc *)st.spool->entries)[tsc] : NULL;
                LOG("[rt]     sampler %u: wrap %u %u min %u mag %u border %g %g %g %g; vs %llx fs %llx\n", tsc, sd ? sd->wrap[0] : 99,
                    sd ? sd->wrap[1] : 99, sd ? sd->min_filter : 99, sd ? sd->mag_filter : 99, sd ? sd->border[0] : 0.0, sd ? sd->border[1] : 0.0,
                    sd ? sd->border[2] : 0.0, sd ? sd->border[3] : 0.0, (unsigned long long)(st.program ? st.program->stages[0].code_addr : 0),
                    (unsigned long long)(st.program ? st.program->stages[1].code_addr : 0));
                LOG("[rt]     its guest memory %.1f%% non-zero; backend %s uploaded %d gpu_owned %d dynamic %d: GPU level 0 %.1f%% non-zero\n",
                    total ? 200.0 * nz / total : 0.0, tb ? "yes" : "none", tb ? tb->uploaded : 0, tb ? tb->gpu_owned : 0,
                    tb ? tb->dynamic : 0, tb && tb->image ? 100 * vk_level_nonzero_bpb(tb, 0, 0, t->layout.fmt ? t->layout.fmt->bpb : 0) : -1.0);
            }
        }
        NvnTexture *d = st.rt.color[0];
        const NvnTextureView *cv = st.rt.has_cview[0] ? &st.rt.cview[0] : NULL;
        uint32_t lv = cv && (cv->setmask & 1) ? cv->base_level : 0, ly = cv && (cv->setmask & 2) ? cv->min_layer : 0;
        if (rt_cubes && d->target == 8 && d->backend && lv > 0 && n < 20000)
            LOG("[rt]     target level %u face %u: its level %u holds %.1f%% non-zero\n", lv, ly, lv - 1,
                100 * vk_level_nonzero(d->backend, lv - 1, ly));
    }
    for (int sg = 0; sg < 2; sg++)
        for (int i = 0; i < (infos[sg] ? infos[sg]->ntex : 0); i++) {
            NvnTexture *t = shader_texture_object(sg, &infos[sg]->tex[i]);
            if (!is_attachment(t)) continue;
            bool have = false;
            for (int k = 0; k < nfeedback; k++) have |= feedback_tex[k] == t;
            if (have || nfeedback == 4) continue;
            // The colour target is another level of t (mipmaps drawn from the level above): t is sampled itself, through
            // views that leave the target's level out - every layer, at the level the shader reads. The snapshot below
            // (level 0 of layer 0, as a 2D image) left BotW's terrain mipmaps all zero: its heights and materials are
            // 2D arrays, each layer's mipmaps drawn from the layer's level above - the far terrain at height 0, holes in
            // the ground down to the valley under the plateau.
            uint32_t tlv = 0;
            for (int c = 0; c < st.rt.ncolor; c++)
                if (st.rt.color[c] == t && st.rt.has_cview[c] && (st.rt.cview[c].setmask & 1)) tlv = st.rt.cview[c].base_level;
            if (tlv && t != st.rt.depth) {
                feedback_tex[nfeedback] = t;
                feedback_skip[nfeedback] = tlv + 1;
                feedback_view[nfeedback++] = VK_NULL_HANDLE;
                continue;
            }
            feedback_skip[nfeedback] = 0;
            if (fb_direct_on() && !(t == st.rt.depth && st.ds[0] && st.ds[1])) { fb_sample_direct(t, sg == 0); continue; }
            static int nosnap = -1;
            if (nosnap < 0) nosnap = getenv("NX_NO_SNAPSHOT_REUSE") != NULL;
            int si = -1;
            for (int k = 0; k < 8; k++) if (snap_tex[k] == t) si = k;
            bool self_write = t == st.rt.depth && st.ds[0] && st.ds[1];
            TexBackend *src = vk_tex(t, true);
            Snap *existing = NULL;
            for (int k = 0; k < nsnaps; k++) if (snaps[k].key == t && snaps[k].copy.image) existing = &snaps[k];
            VkImageAspectFlags sa = src->aspect & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : src->aspect;
            static const VkComponentMapping id = {0};
            if (!nosnap && si >= 0 && (snap_ok[si] || self_write) && existing) {
                feedback_tex[nfeedback] = t;
                feedback_aview[nfeedback] = existing->copy.layers > 1 ? vk_image_view(&existing->copy, VK_IMAGE_VIEW_TYPE_2D_ARRAY,
                                                                                      src->format, 0, 1, 0, existing->copy.layers, id, sa)
                                                                       : VK_NULL_HANDLE;
                feedback_view[nfeedback++] = vk_image_view(&existing->copy, VK_IMAGE_VIEW_TYPE_2D, src->format, 0, 1, 0, 1, id, sa);
                continue;
            }
            stat_feedback_copies++;
            if (ct_on()) LOG("[ct] snapshot %p %ux%u (was %s, si %d)\n", (void *)t, src->width, src->height, si >= 0 ? snap_why[si] : "new", si);
            vk_end_pass();
            TexBackend *dst = snapshot_image(t, src);
            VkCommandBuffer cb = vk_cmd();
            vk_full_barrier(cb);
            gp_mark(cb, "feedback snapshot %ux%u fmt %d", src->width, src->height, src->format);
            VkImageCopy rg = {.srcSubresource = {src->aspect, 0, 0, dst->layers}, .dstSubresource = {src->aspect, 0, 0, dst->layers},
                              .extent = {src->width, src->height, 1}};
            vkCmdCopyImage(cb, src->image, VK_IMAGE_LAYOUT_GENERAL, dst->image, VK_IMAGE_LAYOUT_GENERAL, 1, &rg);
            if (g_debug_frame && (src->aspect & VK_IMAGE_ASPECT_DEPTH_BIT)) {
                static int nd;
                char path[128];
                snprintf(path, sizeof path, "build/fbdepth_%03d_src.pgm", nd);
                debug_save_depth(src, path);
                snprintf(path, sizeof path, "build/fbdepth_%03d_snap.pgm", nd++);
                debug_save_depth(dst, path);
                cb = vk_cmd();
            }
            feedback_tex[nfeedback] = t;
            feedback_aview[nfeedback] = dst->layers > 1 ? vk_image_view(dst, VK_IMAGE_VIEW_TYPE_2D_ARRAY, src->format, 0, 1, 0, dst->layers, id, sa)
                                                        : VK_NULL_HANDLE;
            feedback_view[nfeedback++] = vk_image_view(dst, VK_IMAGE_VIEW_TYPE_2D, src->format, 0, 1, 0, 1, id, sa);
            if (si < 0) { si = snap_tex_rr++ & 7; snap_tex[si] = t; }
            snap_ok[si] = true;
            st.rt_dirty = true;
        }
}

// ================================================================== resource binding
static VkDescriptorBufferInfo ubo_span(VkSpan s, uint64_t size) {
    uint64_t max = g_vk.props.limits.maxUniformBufferRange;
    return (VkDescriptorBufferInfo){s.buf, s.off, size > max ? max : size};
}

// ---- constant buffers. The translated code declares each at its full 64 KB; robust buffer access gives reads past
// the binding zero or data from inside it, so short bindings are padded with zeros (Smash's final composite reads
// cb4[4].x of a 64-byte binding to pick its dynamic-resolution path: it flickered with whatever came next).
#define DRV_SIZE 0x800      // cbuf 0: driver constants
#define TEXBANK_SIZE 0x670  // cbuf 2: texture handles (up to the last separate sampler's)
typedef struct {  // a stage's constant buffers as one draw / dispatch sees them (the synthesized ones built on first use)
    int stage;
    uint32_t gx, gy, gz;  // (compute) group counts
    bool have_drv, have_tex;
    uint32_t drv[DRV_SIZE / 4], tex[TEXBANK_SIZE / 4];
} Cbufs;

// cbuf 0: the storage buffer table (graphics 0x110, fragment 0x510; compute 0x310, after the group counts at 0x200
// and the uniform buffer table at 0x210) - where the translated code finds each storage buffer's address and size
static const uint32_t *cbuf_drv(Cbufs *c) {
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
            // each the slots from 0 (Fire Emblem Fortune's Weave's luminance histogram: its image at 0xa0, read at 0).
            // Before it, from 0x10, the push constants (nvnCommandBufferPushComputeConstants, the root table; graphics
            // read theirs as bank 24): the histogram's luminance weights at 0x40 are the root table's +0x30 - zero, every
            // pixel had log2(0) and the auto exposure made the game far too dark.
            // Where the table starts is the program's: control +0xa9 is its push constant words, the table follows them,
            // 16-aligned (Fire Emblem Fortune's Weave: 0x1c, 0x80; Ocarina of Time's movie network: 0, 0x10 - taken as 0x80
            // it read the YUV matrix as buffer addresses; a program's table end, control +0xb8, agrees). NX_NVN2_CS_TABLE overrides.
            const uint8_t *ct = ss->control;
            static uint32_t table_env = ~0u;
            if (table_env == ~0u) table_env = getenv("NX_NVN2_CS_TABLE") ? (uint32_t)strtoul(getenv("NX_NVN2_CS_TABLE"), NULL, 0) : 0;
            uint32_t push_bytes = ct[0xa9] * 4u;
            uint32_t table = table_env ? table_env : (0x10 + push_bytes + 15) & ~15u;
            if (push_bytes) memcpy(&drv[0x10 / 4], st.push[1], push_bytes < sizeof st.push[1] ? push_bytes : sizeof st.push[1]);
            uint32_t o = table;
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
            static int log_table = -1;  // NX_LOG_CS_TABLE=1 (debug): each program's table once - what its handles name
            if (log_table < 0) log_table = getenv("NX_LOG_CS_TABLE") != NULL;
            static uint64_t seen[256];
            static int nseen;
            {   // NX_CS_TABLE_FRAME=<frame>: (with NX_LOG_CS_TABLE) logged again in that frame - what the live frame reads
                static long at = -2, reset_done;
                if (at == -2) at = getenv("NX_CS_TABLE_FRAME") ? atol(getenv("NX_CS_TABLE_FRAME")) : -1;
                if (at >= 0 && (long)renderer_present_count() == at && !reset_done) reset_done = 1, nseen = 0;
            }
            int k = 0;
            while (log_table && k < nseen && seen[k] != ss->code_addr) k++;
            if (log_table && k == nseen && nseen < 256) {
                seen[nseen++] = ss->code_addr;
                LOG("[cstable] %llx (cs %016llx): %u ubuf, %u sbuf, %u tex, %u img\n", (unsigned long long)ss->code_addr,
                    (unsigned long long)nx_code(ss, STAGE_COMPUTE)->hash, ct[0xb1], ct[0xb2], ct[0xb3], ct[0xb6]);
                LOG("[cstable]   groups %u x %u x %u, local %u x %u x %u\n", c->gx, c->gy, c->gz, ss->local[0], ss->local[1],
                    ss->local[2]);
                if (st.ubuf[5][0].addr) {
                    const uint32_t *u = (const uint32_t *)G2H(st.ubuf[5][0].addr);
                    LOG("[cstable]   ubuf 0 (%llu bytes): %08x %08x %08x %08x %08x %08x %08x %08x\n",
                        (unsigned long long)st.ubuf[5][0].size, u[0], u[1], u[2], u[3], u[4], u[5], u[6], u[7]);
                    for (uint64_t w = 0; w + 4 <= st.ubuf[5][0].size / 4 && w < 64; w += 4)
                        LOG("[cstable]     +%#llx: %g %g %g %g\n", (unsigned long long)w * 4, *(const float *)&u[w], *(const float *)&u[w + 1],
                            *(const float *)&u[w + 2], *(const float *)&u[w + 3]);
                }
                const float *pf = (const float *)st.push[1];
                LOG("[cstable]   push: %g %g %g %g | %g %g %g %g | %g %g %g %g | %g %g %g %g | %g %g %g %g\n", pf[0], pf[1], pf[2],
                    pf[3], pf[4], pf[5], pf[6], pf[7], pf[8], pf[9], pf[10], pf[11], pf[12], pf[13], pf[14], pf[15], pf[16], pf[17],
                    pf[18], pf[19]);
                for (int i = 0; i < 32 + 8; i++) {
                    uint64_t h = i < 32 ? st.tex[5][i] : st.img[5][i - 32];
                    uint32_t tic = h & 0xFFFFF;
                    if (i < (int)ct[0xb3] && (!h || !st.tpool || tic >= (uint32_t)st.tpool->count))
                        LOG("[cstable]   tex %d: handle %llx (no texture)\n", i, (unsigned long long)h);
                    if (!h || !st.tpool || tic >= (uint32_t)st.tpool->count) continue;
                    NvnTexture *t = ((NvnTexEntry *)st.tpool->entries)[tic].tex;
                    if (!t && i < (int)ct[0xb3]) LOG("[cstable]   tex %d: handle %llx, tic %u empty\n", i, (unsigned long long)h, tic);
                    // (and their texels, as cstable_<program>_<slot>.raw; =<pak key>: that program's only)
                    const char *save = getenv("NX_LOG_CS_TABLE_SAVE");
                    if (t && save && (strlen(save) < 8 || strtoull(save, NULL, 16) == nx_code(ss, STAGE_COMPUTE)->hash)) {
                        LOG("[cstable]   saving %s %d: addr %llx flags %#x gpu_owned %d\n", i < 32 ? "tex" : "img", i < 32 ? i : i - 32,
                            (unsigned long long)t->addr, t->flags, t->backend ? ((TexBackend *)t->backend)->gpu_owned : -1);
                        void vk_save_texture_bytes(TexBackend *, const char *);
                        TexBackend *vk_tex(NvnTexture *, bool);
                        char path[128];
                        snprintf(path, sizeof path, "cstable_%llx_%s%d.raw", (unsigned long long)ss->code_addr, i < 32 ? "tex" : "img",
                                 i < 32 ? i : i - 32);
                        vk_save_texture_bytes(vk_tex(t, false), path);
                    }
                    if (t) LOG("[cstable]   %s %d: %ux%u format %#x\n", i < 32 ? "tex" : "img", i < 32 ? i : i - 32, t->width,
                               t->height, t->format);
                }
                for (int i = 0; i < 16; i++)
                    if (st.sbuf[5][i].addr) LOG("[cstable]   sbuf %d: %llx + %llu\n", i, (unsigned long long)st.sbuf[5][i].addr,
                                                (unsigned long long)st.sbuf[5][i].size);
            }
        }
    } else {
        uint32_t base = stage == 6 ? 0x670 : stage == 7 ? 0x770 : 0x110 + 0x100 * (stage == 1 ? 4 : 0);  // (task 0x670, mesh 0x770: slot 0 up, as their code reads them - Ocarina of Time's 66 mesh programs)
        for (int i = 0; i < 16 && base + 16 * i < 0x7f0; i++) {
            uint32_t *e = &drv[(base + 16 * i) / 4];
            e[0] = (uint32_t)st.sbuf[stage][i].addr;
            e[1] = (uint32_t)(st.sbuf[stage][i].addr >> 32);
            e[2] = (uint32_t)st.sbuf[stage][i].size;
        }
    }
    {   // the window untracked global accesses go through (shader_info.h NX_GLOBAL_WINDOW_OFFSET): game.toml's NX_GLOBAL_WINDOW=<address>:<size>
        static uint64_t wa = ~0ull, ws;
        if (wa == ~0ull) {
            const char *e = getenv("NX_GLOBAL_WINDOW");
            wa = e ? strtoull(e, NULL, 16) : 0;
            ws = e && strchr(e, ':') ? strtoull(strchr(e, ':') + 1, NULL, 16) : 0;
            if (wa && ws) kernel_commit(wa, ws);  // (an import wants its pages backed: a frame replay has only the captured ones)
        }
        drv[0x7f0 / 4] = (uint32_t)wa; drv[0x7f4 / 4] = (uint32_t)(wa >> 32); drv[0x7f8 / 4] = (uint32_t)ws;
        // NX_GLOBAL_WINDOW_DRAW=<address>:<size>, NX_GLOBAL_WINDOW_STAGES=<digits>: another window for these stages (0 vertex, 1 fragment,
        // 6 task, 7 mesh). Ocarina of Time's mesh programs need memory its compute programs turn into NaNs when they reach it
        static uint64_t da = ~0ull, ds;
        static const char *dst;
        if (da == ~0ull) {
            const char *e = getenv("NX_GLOBAL_WINDOW_DRAW");
            da = e ? strtoull(e, NULL, 16) : 0;
            ds = e && strchr(e, ':') ? strtoull(strchr(e, ':') + 1, NULL, 16) : 0;
            dst = getenv("NX_GLOBAL_WINDOW_STAGES");
            if (da && ds) kernel_commit(da, ds);
        }
        if (da && ds && dst && strchr(dst, '0' + c->stage)) {
            drv[0x7f0 / 4] = (uint32_t)da; drv[0x7f4 / 4] = (uint32_t)(da >> 32); drv[0x7f8 / 4] = (uint32_t)ds;
        }
    }
    return drv;
}

// cbuf 2: the bound textures' 64-bit handles at TEX_HANDLE_BASE + 8 * slot (texture id | sampler id << 20)
static const uint32_t *cbuf_tex(Cbufs *c) {
    if (c->have_tex) return c->tex;
    c->have_tex = true;
    memset(c->tex, 0, TEXBANK_SIZE);
    for (int s = 0; s < 32; s++) {
        uint64_t h = st.tex[c->stage][s];
        c->tex[(TEX_HANDLE_BASE + 8 * s) / 4] = (uint32_t)h;
        c->tex[(TEX_HANDLE_BASE + 8 * s) / 4 + 1] = (uint32_t)(h >> 32);
    }
    for (int s = 0; s < 8; s++) {  // then the bound images' handles (nvnCommandBufferBindImage(s)): SMP's at 0x120..
        uint64_t h = st.img[c->stage][s];
        c->tex[(IMG_HANDLE_BASE + 8 * s) / 4] = (uint32_t)h;
        c->tex[(IMG_HANDLE_BASE + 8 * s) / 4 + 1] = (uint32_t)(h >> 32);
    }
    memcpy(&c->tex[SEPTEX_HANDLE_BASE / 4], st.septex[c->stage], sizeof st.septex[0]);
    memcpy(&c->tex[SEPSMP_HANDLE_BASE / 4], st.sepsmp[c->stage], sizeof st.sepsmp[0]);
    return c->tex;
}

static uint32_t cbuf_word(Cbufs *c, int k, uint32_t off) {  // the 32-bit word at byte off of cbuf k (0 past its end)
    if (k == 0) return off + 4 <= DRV_SIZE ? cbuf_drv(c)[off / 4] : 0;
    if (k == 2) return off + 4 <= TEXBANK_SIZE ? cbuf_tex(c)[off / 4] : 0;
    if (k == 1) {
        NvnShaderStage *ss = &st.program->stages[c->stage];
        if (off + 4 > ss->const_size) return 0;
        FC_MEM(ss->code_addr + ss->const_offset + off, 4);
        return *(const uint32_t *)GP(ss->code_addr + ss->const_offset + off);
    }
    Range r = k >= 3 && k < 21 ? st.ubuf[c->stage][k - 3] : (Range){0, 0};
    if (k == 17 && !r.addr && st.program->stages[c->stage].native)  // (NVN2's push constants, cbuf_info)
        return off + 4 <= PUSH_SIZE ? *(const uint32_t *)(st.push[c->stage == 5] + off) : 0;
    if (!r.addr || off + 4 > r.size) return 0;
    FC_MEM(r.addr + off, 4);
    return *(const uint32_t *)GP(r.addr + off);
}

static VkDescriptorBufferInfo cbuf_info(Cbufs *c, int k, uint32_t read) {  // (read: the stage reads nothing past it)
    static const uint8_t zeros[256];
    int stage = c->stage;
    if (k == 0)
        return ubo_span(UPK(UPK_DRV, copy_dedupe(stage == 5 ? DEDUPE_DRV_C : stage == 1 ? DEDUPE_DRV_F : DEDUPE_DRV_V, cbuf_drv(c), DRV_SIZE, 256)), DRV_SIZE);
    if (k == 2)
        return ubo_span(UPK(UPK_TEX, copy_dedupe(stage == 5 ? DEDUPE_TEX_C : stage == 1 ? DEDUPE_TEX_F : DEDUPE_TEX_V, cbuf_tex(c), TEXBANK_SIZE, 256)), TEXBANK_SIZE);
    if (k == 1) {  // compiler constants stored after the shader code
        NvnShaderStage *ss = &st.program->stages[stage];
        uint64_t size = ss->const_size < 256 ? 256 : (ss->const_size + 15) & ~15ull;
        if (ss->const_size < 256)  // (padded: shared per submission too - BotW bound ~4500 of these a frame, a copy each)
            return ubo_span(UPK(UPK_C1, guest_copy_pad(ss->code_addr + ss->const_offset, ss->const_size, size)), size);
        return ubo_span(UPK(UPK_C1, guest_copy(ss->code_addr + ss->const_offset, size)), size);  // (constant: shared per submission)
    }
    Range r = k >= 3 && k < 21 ? st.ubuf[stage][k - 3] : (Range){0, 0};
    // NVN2: bank 17 (the code's bank 24) holds the push constants - the root table nvnCommandBufferPush*Constants set
    if (k == 17 && !r.addr && st.program && st.program->stages[stage].native)
        return ubo_span(vk_transient_copy(st.push[stage == 5], PUSH_SIZE, 256), PUSH_SIZE);
    if (!r.addr) return ubo_span(vk_transient_copy(zeros, 256, 256), 256);
    uint64_t size = r.size > read ? read : r.size;
    if (size < 256) return ubo_span(UPK(UPK_UBO, guest_copy_pad(r.addr, size, 256)), 256);
    // snapshot: later CPU writes must not leak in. Shared by the draws of one submission binding the same range:
    // within a command list nothing writes guest memory (no inline UpdateUniformBuffer: that writes through below
    // and drops the shared copies).
    size = (size + 15) & ~15ull;
    VkSpan s = UPK(UPK_UBO, size >= 4096 ? guest_copy_used(r.addr, &size) : guest_copy(r.addr, size));
    return ubo_span(s, size);
}

// ---- storage buffers (the shaders' global memory: the translator turns accesses through the addresses in the
// driver constants into storage buffers). They live in the guest heap, imported as GPU buffers
// (VK_EXT_external_memory_host), zero-copy like metal.m's g_guest_buffer, so what shaders store lands in guest memory.
// An import pins its pages - all resident - and games ask for far more heap than the GPU ever reads: Captain Toad's
// SetHeapSize(3 GB) imported whole kept ~3.3 GB resident, most of it zero pages it never touched. So the heap is
// imported in GCHUNK pieces, each the first time something the GPU reads needs it: a storage buffer bound for a draw
// or a dispatch (sbuf_span) and vertex / index ranges read in place (guest_direct). A storage buffer crossing a chunk
// edge gets an import of its own (span_import). Copies to and from the heap split at chunk edges (gmem_copy). Imports
// stay until the reset. NX_VK_GMEM_POOLS=1 also imports every GPU-visible memory pool when the game creates it
// (backend_pool_created). NX_VK_GMEM_WHOLE=1: the whole heap as one import. NX_VK_NO_GMEM=1: no import (storage
// buffers read zero).
static VkBuffer gmem_buf;        // (whole heap)
static VkDeviceMemory gmem_mem;
static uint64_t gmem_size;       // heap bytes reachable: the whole-heap import, or HEAP_MAX in chunks (0: none)
#define GCHUNK_SHIFT 22          // 4 MB: the most a game uses stays within ~HEAP_MAX / 4 MB = 832 allocations
#define GCHUNK (1ull << GCHUNK_SHIFT)
#define GCHUNKS (HEAP_MAX / GCHUNK)
static struct { VkBuffer buf; VkDeviceMemory mem; } gch[GCHUNKS];  // imported chunks (buf null: not)
static uint32_t gch_n;
static bool gmem_chunked;

// host memory [p, p + size) as a storage (and vertex / index / copy) buffer
static uint64_t import_bytes, import_count, import_fails;
static bool vk_import_host(void *p, uint64_t size, VkBuffer *out_buf, VkDeviceMemory *out_mem) {
    PFN_vkGetMemoryHostPointerPropertiesEXT props =
        (PFN_vkGetMemoryHostPointerPropertiesEXT)vkGetDeviceProcAddr(g_vk.dev, "vkGetMemoryHostPointerPropertiesEXT");
    VkMemoryHostPointerPropertiesEXT mp = {.sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
    VkResult pr = props ? props(g_vk.dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, p, &mp) : VK_ERROR_UNKNOWN;
    if (pr != VK_SUCCESS || !mp.memoryTypeBits) {
        static int nlog;
        if (nlog++ < 6) LOG("[vk] host import of %p + %llx: properties %d, memory types %#x\n", p, (unsigned long long)size, pr, mp.memoryTypeBits);
        return false;
    }
    VkImportMemoryHostPointerInfoEXT imp = {.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT,
                                            .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, .pHostPointer = p};
    VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &imp, .allocationSize = size,
                               .memoryTypeIndex = (uint32_t)__builtin_ctz(mp.memoryTypeBits)};
    VkDeviceMemory mem;
    VkResult ar = vkAllocateMemory(g_vk.dev, &ai, NULL, &mem);
    if (ar != VK_SUCCESS) {
        static int nlog;
        import_fails++;
        if (nlog++ < 6 || !(import_fails & (import_fails - 1)))
            LOG("[vk] host import of %p + %llx: allocation %d (%llu imports, %llu MB so far; %llu failures)\n", p, (unsigned long long)size, ar,
                (unsigned long long)import_count, (unsigned long long)(import_bytes >> 20), (unsigned long long)import_fails);
        return false;
    }
    VkExternalMemoryBufferCreateInfo eb = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
                                           .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT};
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .pNext = &eb, .size = size,
                             .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                                      VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                                      VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT |
                                      // (a conditional on a flag the GPU wrote there: occ_conditional)
                                      (g_vk.begin_cond ? VK_BUFFER_USAGE_CONDITIONAL_RENDERING_BIT_EXT : 0)};
    VkBuffer buf;
    if (vkCreateBuffer(g_vk.dev, &bi, NULL, &buf) != VK_SUCCESS) { vkFreeMemory(g_vk.dev, mem, NULL); return false; }
    vkBindBufferMemory(g_vk.dev, buf, mem, 0);
    *out_buf = buf;
    *out_mem = mem;
    import_bytes += size, import_count++;
    return true;
}

static void gmem_mode_init(void) {
    static bool done;
    if (done) return;
    done = true;
    gmem_chunked = g_vk.host_import && !getenv("NX_VK_GMEM_WHOLE") && !getenv("NX_VK_NO_GMEM");
    LOG("[vk] guest heap for storage buffers: %s\n", gmem_chunked ? "imported in 4 MB chunks as used" : "imported whole");
}

static bool gmem_import(uint64_t size) {
    VkBuffer buf;
    VkDeviceMemory mem;
    if (!vk_import_host((void *)GP(HEAP_BASE), size, &buf, &mem)) return false;
    if (gmem_buf) {  // the heap grew: the old import may still be in use by submitted work
        vk_wait_seq(submit_seq);
        vkDestroyBuffer(g_vk.dev, gmem_buf, NULL);
        vkFreeMemory(g_vk.dev, gmem_mem, NULL);
    }
    gmem_buf = buf;
    gmem_mem = mem;
    gmem_size = size;
    LOG("[vk] guest heap imported for storage buffers: %llu MB\n", (unsigned long long)(size >> 20));
    return true;
}

static void gmem_setup(void) {  // (made on first use; the whole-heap import grows with the heap)
    static int off = -1;
    if (off < 0) off = getenv("NX_VK_NO_GMEM") != NULL || !g_vk.host_import;
    if (off) return;
    gmem_mode_init();
    if (gmem_chunked) { gmem_size = HEAP_MAX; return; }
    uint64_t want = (kernel_heap_size() + 0xFFFF) & ~0xFFFFull;
    if (want > HEAP_MAX) want = HEAP_MAX;
    if (want > gmem_size && !gmem_import(want)) {
        LOG("[vk] guest heap import failed (%llu MB): storage buffers read zero\n", (unsigned long long)(want >> 20));
        off = 1;
    }
}

// Heap offsets [lo, hi) readable by the GPU: imports the chunks not imported yet, as far as the heap goes. false:
// some of it isn't (past the heap or the whole-heap import, or an import failed).
static bool gmem_ensure(uint64_t lo, uint64_t hi) {
    gmem_setup();
    if (!gmem_chunked) return gmem_buf && hi <= gmem_size;
    uint64_t heap = kernel_heap_size();
    bool ok = hi <= heap;
    if (hi > heap) hi = heap;
    for (uint64_t c = lo >> GCHUNK_SHIFT; c << GCHUNK_SHIFT < hi; c++) {
        if (gch[c].buf) continue;
        uint64_t o = c << GCHUNK_SHIFT, sz = heap - o < GCHUNK ? heap - o : GCHUNK;
        if (!vk_import_host((void *)GP(HEAP_BASE + o), sz, &gch[c].buf, &gch[c].mem)) {
            static int nlog;
            if (nlog++ < 64) LOG("[vk] guest heap chunk import failed at +%llx: its storage buffers read zero\n", (unsigned long long)o);
            gch[c].buf = VK_NULL_HANDLE;
            ok = false;
            continue;
        }
        if (++gch_n % 32 == 0) LOG("[vk] guest heap: %llu MB imported\n", (unsigned long long)gch_n << GCHUNK_SHIFT >> 20);
    }
    return ok;
}

// A heap range crossing a chunk edge: an import of its own (64 KB aligned; kept until the reset).
#define SPAN_TAB 64
static struct { uint64_t lo, hi; VkBuffer buf; VkDeviceMemory mem; } span_tab[SPAN_TAB];
static int span_n;
static bool span_import(uint64_t lo, uint64_t hi, VkBuffer *buf, uint64_t *at) {  // heap offsets; *at: the import's start
    for (int i = 0; i < span_n; i++)
        if (span_tab[i].lo <= lo && hi <= span_tab[i].hi) { *buf = span_tab[i].buf; *at = span_tab[i].lo; return true; }
    uint64_t a = lo & ~0xFFFFull, b = (hi + 0xFFFF) & ~0xFFFFull, heap = kernel_heap_size() & ~0xFFFFull;
    if (b > heap) b = heap;
    if (b < hi || span_n == SPAN_TAB) return false;
    if (!vk_import_host((void *)GP(HEAP_BASE + a), b - a, &span_tab[span_n].buf, &span_tab[span_n].mem)) return false;
    span_tab[span_n].lo = a;
    span_tab[span_n].hi = b;
    *buf = span_tab[span_n].buf;
    *at = a;
    span_n++;
    return true;
}

// vkCmdCopyBuffer between the heap and another buffer: regions' heap side (src, or dst with to_heap) as heap offsets,
// split at chunk edges. Parts in chunks not imported are skipped (callers ensured them first).
static void gmem_copy(VkCommandBuffer cb, VkBuffer other, const VkBufferCopy *r, uint32_t n, bool to_heap) {
    if (!gmem_chunked) {
        if (to_heap) vkCmdCopyBuffer(cb, other, gmem_buf, n, r);
        else vkCmdCopyBuffer(cb, gmem_buf, other, n, r);
        return;
    }
    for (uint32_t i = 0; i < n; i++) {
        uint64_t h = to_heap ? r[i].dstOffset : r[i].srcOffset, x = to_heap ? r[i].srcOffset : r[i].dstOffset, left = r[i].size;
        while (left) {
            uint64_t c = h >> GCHUNK_SHIFT, in = h & (GCHUNK - 1), len = GCHUNK - in < left ? GCHUNK - in : left;
            if (c < GCHUNKS && gch[c].buf) {
                VkBufferCopy p = to_heap ? (VkBufferCopy){x, in, len} : (VkBufferCopy){in, x, len};
                if (to_heap) vkCmdCopyBuffer(cb, other, gch[c].buf, 1, &p);
                else vkCmdCopyBuffer(cb, gch[c].buf, other, 1, &p);
            }
            h += len, x += len, left -= len;
        }
    }
}

// ---- pitch-linear render targets the CPU reads (NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET, 0x40, in a pool the CPU can
// access): on the Switch the GPU draws into the game's memory and the CPU reads the texels once its fence passes. Here
// a target is a Vulkan image, so each pass drawing into one ends with a copy of what it drew back to the texture's
// storage in the imported heap - in the same submission, so done by the time the game's fence is. Without it the CPU
// read what it last wrote there itself: zeros. BotW draws terrain heights and materials around the player into ~50
// such targets (256x256 R16, 192x192, 128x128 / 64x64 RGBA8, CPU-cached pools) and its CPU samples them for the
// ground under Link's feet and for water (NX_RT_TRAP=1 shows the reads): reading 0 there, Link stood sunk into the
// grass to the knees and sank to the bottom of water - Cemu's "Link sinks into the ground" was the same CPU <-> GPU
// sharing. A re-created image of such a target starts from this storage (textures.c vk_tex).
// NX_VK_NO_LINEAR_WB=1: no copy; NX_LOG_LINEAR_WB=1: each target copied (or why not), once.
static void linear_rt_writeback(VkCommandBuffer cb, NvnTexture *t, uint32_t lv, uint32_t layer) {
    static int off = -1, logwb = -1;
    if (off < 0) off = getenv("NX_VK_NO_LINEAR_WB") != NULL, logwb = getenv("NX_LOG_LINEAR_WB") != NULL;
    if (off || !(t->flags & 0x40) || !t->pool || (t->pool->flags & 1) || !(t->pool->flags & 6)) return;
    TexBackend *b = t->backend;
    const FormatInfo *fi = t->layout.fmt;
    const char *skip = NULL;
#define WB_SKIP(why) do { skip = why; goto skipped; } while (0)
    if (!b || !b->image || !fi) WB_SKIP("no image / format");
    if (fi->bw != 1 || fi->bh != 1 || !fi->bpb) WB_SKIP("compressed");
    if (vk_format(t->format) != b->format) WB_SKIP("emulated format");
    if (renderer_format_is_depth(t->format)) WB_SKIP("depth");
    if (t->addr < HEAP_BASE) WB_SKIP("outside the heap");
    if (lv || t->depth > 1) WB_SKIP("mip level / 3D");
    float sx, sy;
    renderer_texture_scale(t, &sx, &sy);
    if (sx != 1 || sy != 1 || b->width != t->width || b->height != t->height) WB_SKIP("scaled");  // (not texels)
    uint64_t row = t->stride ? t->stride : (uint64_t)t->width * fi->bpb;
    if (row % fi->bpb || row < (uint64_t)t->width * fi->bpb) WB_SKIP("stride");
    uint64_t addr = t->addr + (uint64_t)layer * tegra_layer_size(&t->layout);
    uint64_t size = row * (t->height - 1) + (uint64_t)t->width * fi->bpb, o = addr - HEAP_BASE;
    if (!gmem_ensure(o, o + size)) WB_SKIP("heap import");
    VkBuffer buf;
    uint64_t at = 0;
    if (!gmem_chunked) buf = gmem_buf;
    else if (o >> GCHUNK_SHIFT == (o + size - 1) >> GCHUNK_SHIFT && gch[o >> GCHUNK_SHIFT].buf)
        buf = gch[o >> GCHUNK_SHIFT].buf, at = o & ~(GCHUNK - 1);
    else if (!span_import(o, o + size, &buf, &at))
        WB_SKIP("span import");
    if ((o - at) % 4) WB_SKIP("alignment");  // (vkCmdCopyImageToBuffer: a multiple of 4 and of the texel size)
#undef WB_SKIP
    if (logwb) {
        static NvnTexture *seen[256];
        static int nseen;
        int k = 0;
        while (k < nseen && seen[k] != t) k++;
        if (k == nseen && nseen < 256) {
            seen[nseen++] = t;
            LOG("[linear-wb] %ux%u fmt %#x layer %u stride %llu -> %llx (pool flags %#x)\n", t->width, t->height, t->format,
                layer, (unsigned long long)row, (unsigned long long)addr, t->pool->flags);
        }
    }
    vk_full_barrier(cb);
    VkBufferImageCopy c = {.bufferOffset = o - at, .bufferRowLength = (uint32_t)(row / fi->bpb), .bufferImageHeight = 0,
                           .imageSubresource = {b->aspect, 0, b->layers > 1 ? layer : 0, 1},
                           .imageExtent = {t->width, t->height, 1}};
    vkCmdCopyImageToBuffer(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, buf, 1, &c);
    vk_full_barrier(cb);
    return;
skipped:
    if (logwb) {
        static NvnTexture *seen[256];
        static int nseen;
        int k = 0;
        while (k < nseen && seen[k] != t) k++;
        if (k == nseen && nseen < 256) {
            seen[nseen++] = t;
            LOG("[linear-wb] %ux%u fmt %#x at %llx: not copied (%s)\n", t->width, t->height, t->format,
                (unsigned long long)t->addr, skip);
        }
    }
}

// nvnMemoryPoolInitialize (objects.c), with NX_VK_GMEM_POOLS=1: the pool's range, unless the GPU can't reach
// it through global memory (GPU_NO_ACCESS, shader code, virtual).
void backend_pool_created(uint64_t addr, uint64_t size, uint32_t flags) {
    static int on = -1;
    if (on < 0) on = getenv("NX_VK_GMEM_POOLS") != NULL;
    if (!on || (flags & (0x8 | 0x40 | 0x200)) || addr < HEAP_BASE || !size || addr - HEAP_BASE >= HEAP_MAX) return;
    gmem_ensure(addr - HEAP_BASE, addr - HEAP_BASE + size);
}

// The alias region's memory (as far as the game has mapped physical memory there): imported the same way, so shaders
// reach data the game keeps there (Smash: the glyphs of its text, read per instance). Grows as the shaders reach
// further, doubling; an outgrown import stays alive (command buffers being recorded may use it). Importing pins the
// pages: Smash maps up to 63 GB of the region apart and its shaders read in the first 1.3 GB - the 4 GB import of
// all it had mapped took a second of its start (on the game's main thread) and backed 4 GB of untouched memory.
static VkBuffer amem_buf;
static uint64_t amem_base, amem_limit, amem_size;

static bool amem_reach(uint64_t addr, uint64_t len, VkDescriptorBufferInfo *out) {
    static int off;
    uint64_t lo, hi;
    if (!amem_base && !off) {
        bool ext = kernel_alias_extent(&lo, &hi);
        off = getenv("NX_VK_NO_AMEM") || !g_vk.host_import || !ext;
        if (!off) { amem_limit = g_vk.props.limits.maxStorageBufferRange & ~0xFFFFull; amem_base = lo & ~0xFFFFull; }
        LOG("[vk] alias region: host import %d, mapped %s %llx..%llx, reach %llu MB (first wanted %llx)\n", g_vk.host_import,
            ext ? "yes" : "no", (unsigned long long)lo, (unsigned long long)hi, (unsigned long long)(amem_limit >> 20),
            (unsigned long long)addr);
    }
    if (off || addr < amem_base || addr + len > amem_base + amem_limit) return false;
    if (addr + len > amem_base + amem_size && kernel_alias_extent(&lo, &hi)) {
        // as far as this range needs (256 MB steps), at least twice the last import, never past the mappings
        uint64_t need = (addr + len - amem_base + (256ull << 20) - 1) & ~((256ull << 20) - 1);
        uint64_t hull = (hi - amem_base + (64ull << 20) - 1) & ~((64ull << 20) - 1);
        uint64_t want = need > 2 * amem_size ? need : 2 * amem_size;
        if (want > hull) want = hull;
        if (want > amem_limit) want = amem_limit;
        // (past 256 MB, the 64 MB chunks instead (amem_chunk_reach): an import pins and backs all of its pages, and
        // Smash's first reach, 1.3 GB in, took a 1.5 GB import - 0.37 s of the translation thread at its start, the
        // game waiting on its fence - and each doubling after it would have been a bigger one mid-game)
        if (want > (256ull << 20)) return false;
        if (want > amem_size) {
            kernel_commit(amem_base, want);  // (the holes between mappings, and the rest of the step)
            VkBuffer buf;
            VkDeviceMemory mem;
            if (vk_import_host(GP(amem_base), want, &buf, &mem)) {
                amem_buf = buf;
                amem_size = want;
                LOG("[vk] alias region imported for storage buffers: %llx + %llu MB\n", (unsigned long long)amem_base,
                    (unsigned long long)(want >> 20));
            } else {
                LOG("[vk] alias region import failed (%llu MB): its storage buffers read zero\n", (unsigned long long)(want >> 20));
                off = 1;
                return false;
            }
        }
    }
    if (!amem_buf || addr + len > amem_base + amem_size) return false;
    *out = (VkDescriptorBufferInfo){amem_buf, addr - amem_base, len};
    return true;
}

// Past that one import's reach (nn::os's virtual memory manager spreads its mappings over the region: Pikmin 4's span
// some 37 GB, more than a buffer can): the 64 MB chunk the range lies in, imported on its own (committed first - the
// import wants the whole chunk backed), kept until the reset.
#define ACH_SHIFT 26
#define ACH_TAB 1024
static struct { uint64_t c, e; VkBuffer buf; VkDeviceMemory mem; } ach_tab[ACH_TAB];  // (c: chunk, or ~start of a span)
static int ach_n;
static bool amem_chunk_reach(uint64_t addr, uint64_t len, VkDescriptorBufferInfo *out) {
    if (!g_vk.host_import || !len || addr < ALIAS_BASE || addr + len > ALIAS_BASE + ALIAS_SIZE) return false;
    // (past every mapping the game made: not memory. The translator's tracking takes constants for storage buffers now and
    // then - Ocarina of Time: "6e00000000 + 1 GB", the size a float's bits - and each such span pinned and committed 1 GB,
    // until the imports hit the driver's limit, half the RAM, and the heap's real storage buffers read zero)
    uint64_t mapped_lo, mapped_hi;
    if (!kernel_alias_extent(&mapped_lo, &mapped_hi) || addr < mapped_lo || addr >= mapped_hi) return false;
    // a chunk [c, c + 64 MB), or (a range crossing a chunk edge) a span of its own: [lo, hi) 64 KB aligned, c = ~lo
    uint64_t c = addr >> ACH_SHIFT, lo = c << ACH_SHIFT, hi = lo + (1ull << ACH_SHIFT);
    bool span = (addr + len - 1) >> ACH_SHIFT != c;
    if (span) lo = addr & ~0xFFFFull, hi = (addr + len + 0xFFFF) & ~0xFFFFull;
    for (int i = 0; i < ach_n; i++) {
        uint64_t b = ach_tab[i].c >> 63 ? ~ach_tab[i].c : ach_tab[i].c << ACH_SHIFT;
        uint64_t e = ach_tab[i].c >> 63 ? ach_tab[i].e : b + (1ull << ACH_SHIFT);
        if (b <= addr && addr + len <= e) {
            *out = (VkDescriptorBufferInfo){ach_tab[i].buf, addr - b, len};
            return true;
        }
    }
    if (ach_n == ACH_TAB) return false;
    kernel_commit(lo, hi - lo);
    if (!vk_import_host(GP(lo), hi - lo, &ach_tab[ach_n].buf, &ach_tab[ach_n].mem)) {
        static int nlog;
        if (nlog++ < 4) LOG("[vk] alias region import failed at %llx + %llu\n", (unsigned long long)lo,
                            (unsigned long long)(hi - lo));
        return false;
    }
    ach_tab[ach_n].c = span ? ~lo : c;
    ach_tab[ach_n].e = hi;
    if (++ach_n % 16 == 0) LOG("[vk] alias region: %d imports (64 MB chunks, spans)\n", ach_n);
    *out = (VkDescriptorBufferInfo){ach_tab[ach_n - 1].buf, addr - lo, len};
    return true;
}

// A storage buffer at guest address addr (size bytes) as a descriptor. The translated code addresses it from the
// 256-aligned base below addr (tools/ryuxlate: unaligned storage buffers, alignment 256), so the descriptor starts
// there. Memory the GPU can't reach: a zeroed scratch buffer (logged).
// game.toml's NX_GPU_ONLY=<address>:<size>: a range only the GPU's programs use, kept in device-local memory for good: no copy
// to and from the heap, whose stores cross PCIe (Ocarina of Time's 10 MB light lists: 16 ms in place, 7 ms copied, every frame)
static VkBuffer gonly_buf;
static VmaAllocation gonly_mem;
static bool gonly_has(uint64_t addr, uint64_t size) {
    static uint64_t lo = ~0ull, hi;
    if (lo == ~0ull) {
        const char *e = getenv("NX_GPU_ONLY");
        lo = e ? strtoull(e, NULL, 16) : 0;
        hi = e && strchr(e, ':') ? lo + strtoull(strchr(e, ':') + 1, NULL, 16) : 0;
        if (lo && hi > lo) {
            VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = hi - lo, .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT};
            VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
            VK_CHECK(vmaCreateBuffer(g_vk.vma, &bi, &ai, &gonly_buf, &gonly_mem, NULL));
        }
    }
    return gonly_buf && addr >= lo && addr + size <= hi;
}
static uint64_t gonly_off(uint64_t addr) {
    const char *e = getenv("NX_GPU_ONLY");
    return addr - strtoull(e, NULL, 16);
}
static VkDescriptorBufferInfo sbuf_span(uint64_t addr, uint64_t size) {
    if (addr && size && gonly_has(addr, size)) {
        uint64_t o = gonly_off(addr);
        return (VkDescriptorBufferInfo){gonly_buf, o & ~255ull, size + (o & 255)};
    }
    if (addr && size) FC_MEM(addr, size > (64ull << 20) ? 64ull << 20 : size);
    uint64_t base = addr & ~255ull, len = addr + size - base, max = g_vk.props.limits.maxStorageBufferRange;
    if (len < 256) len = 256;
    if (len > max) len = max;
    VkDescriptorBufferInfo r;
    if (addr && addr >= HEAP_BASE && addr - HEAP_BASE < HEAP_MAX) {
        uint64_t o = base - HEAP_BASE;
        if (gmem_ensure(o, o + len) || gmem_chunked) {
            if (!gmem_chunked && gmem_buf && o + len <= gmem_size) return (VkDescriptorBufferInfo){gmem_buf, o, len};
            uint64_t c = o >> GCHUNK_SHIFT;
            if (gmem_chunked && (o + len - 1) >> GCHUNK_SHIFT == c && gch[c].buf)
                return (VkDescriptorBufferInfo){gch[c].buf, o & (GCHUNK - 1), len};
            VkBuffer b;
            uint64_t at;
            if (gmem_chunked && span_import(o, o + len, &b, &at)) return (VkDescriptorBufferInfo){b, o - at, len};
        }
    } else if (addr && (amem_reach(base, len, &r) || amem_chunk_reach(base, len, &r))) {
        return r;
    }
    if (addr && size) {
        static int nlog;
        if (nlog++ < 16) LOG("[vk] storage buffer %llx + %llu out of the GPU's reach: reads zero, stores dropped\n",
                             (unsigned long long)addr, (unsigned long long)size);
    }
    static VkBuffer zbuf;
    static VmaAllocation zmem;
    if (!zbuf) {
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 65536,
                                 .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VK_CHECK(vmaCreateBuffer(g_vk.vma, &bi, &ai, &zbuf, &zmem, NULL));
    }
    return (VkDescriptorBufferInfo){zbuf, 0, 65536};
}

// The storage buffer descriptor s reads from its constant buffer: {address u64, size u32} at cb_offset words.
static VkDescriptorBufferInfo sbuf_info(Cbufs *c, const NxSbuf *s, uint64_t *addr_out, uint64_t *size_out) {
    uint32_t o = s->cb_offset * 4u;
    uint64_t addr = cbuf_word(c, s->cb_slot, o) | (uint64_t)cbuf_word(c, s->cb_slot, o + 4) << 32;
    uint64_t size = cbuf_word(c, s->cb_slot, o + 8);
    if (addr_out) *addr_out = addr;
    if (size_out) *size_out = size;
    return sbuf_span(addr, size);
}

// Compute dispatches: the imported heap is host memory across PCIe on a discrete GPU, and a shader storing to it in a
// loop crawls (the little chain chomps in Madam MeowMeow's house: ~8 ms a frame on a GTX 1660 Super and on an RTX 3080
// Ti alike, which the game then waits for on its fence - 49-53 fps there on the 1660). So a dispatch's heap storage
// buffers (sorted, merged where they overlap or nearly touch) are copied into a device-local buffer first and bound
// there, and the ranges holding ones it writes are copied back right after it (the game alternates its buffer sets
// per frame: the CPU isn't writing them meanwhile). NX_VK_GMEM_FAST=0: bound in the heap.
#define GFAST_SIZE (32ull << 20)
static VkBuffer gfast_buf;
static VmaAllocation gfast_mem;
static VkBufferCopy gfast_cp[16];  // this dispatch's copies heap -> gfast_buf (reversed after it for the written ones)
static bool gfast_wr[16];
static int gfast_n;

static bool gfast_always;  // (NX_VK_GMEM_FAST_CS=<program key>,...: these copy whatever the size: they read all of it)
static uint32_t gfast_skip;  // (a mask of storage buffers left in place: the global window a program only reads)
static bool gfast_map(VkCommandBuffer cb, const uint64_t *addr, const uint64_t *size, const bool *write, int n,
                      VkDescriptorBufferInfo *info) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("NX_VK_GMEM_FAST"); on = !e || atoi(e) != 0; }
    gfast_n = 0;
    if (!on || !n) return false;
    gmem_setup();
    if (!gmem_size) return false;
    struct { uint64_t lo, hi; bool wr; } r[16];
    int m = 0;
    for (int i = 0; i < n; i++) {  // heap offsets, 256-aligned (the descriptors start at the aligned base)
        if (gfast_skip >> i & 1) continue;
        if (!addr[i] || !size[i] || addr[i] < HEAP_BASE || addr[i] - HEAP_BASE + size[i] > gmem_size) return false;
        uint64_t lo = (addr[i] - HEAP_BASE) & ~255ull, hi = (addr[i] - HEAP_BASE + size[i] + 255) & ~255ull;
        int k = m++;
        while (k > 0 && r[k - 1].lo > lo) { r[k] = r[k - 1]; k--; }  // (insertion sort by start)
        r[k].lo = lo; r[k].hi = hi; r[k].wr = write[i];
    }
    int mm = 0;
    for (int i = 0; i < m; i++) {  // merge (a small gap costs less than another copy)
        if (mm && r[i].lo <= r[mm - 1].hi + 4096) { if (r[i].hi > r[mm - 1].hi) r[mm - 1].hi = r[i].hi; r[mm - 1].wr |= r[i].wr; }
        else r[mm++] = r[i];
    }
    uint64_t off = 0;
    for (int i = 0; i < mm; i++) {
        uint64_t len = r[i].hi - r[i].lo;
        // (NX_VK_GMEM_FAST_MAX: past this many bytes the copy costs more than reading across PCIe: Mario Kart World's culling
        // reads a few entries of 16 MB buffers, 9 ms a dispatch copied, 0.6 ms in place)
        static uint64_t maxb = 0;
        if (!maxb) maxb = getenv("NX_VK_GMEM_FAST_MAX") ? strtoull(getenv("NX_VK_GMEM_FAST_MAX"), NULL, 0) : GFAST_SIZE;
        if (off + len > GFAST_SIZE || (off + len > maxb && !gfast_always) || !gmem_ensure(r[i].lo, r[i].hi)) return false;  // (too much, or unreachable: the heap)
        gfast_cp[i] = (VkBufferCopy){r[i].lo, off, len};
        gfast_wr[i] = r[i].wr;
        off += (len + 255) & ~255ull;
    }
    if (!gfast_buf) {
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = GFAST_SIZE,
                                 .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VK_CHECK(vmaCreateBuffer(g_vk.vma, &bi, &ai, &gfast_buf, &gfast_mem, NULL));
    }
    for (int i = 0; i < n; i++) {
        if (gfast_skip >> i & 1) continue;
        uint64_t lo = (addr[i] - HEAP_BASE) & ~255ull, len = addr[i] - HEAP_BASE + size[i] - lo;
        for (int k = 0; k < mm; k++)
            if (lo >= gfast_cp[k].srcOffset && lo + len <= gfast_cp[k].srcOffset + gfast_cp[k].size)
                info[i] = (VkDescriptorBufferInfo){gfast_buf, gfast_cp[k].dstOffset + (lo - gfast_cp[k].srcOffset), len < 256 ? 256 : len};
    }
    gmem_copy(cb, gfast_buf, gfast_cp, (uint32_t)mm, false);
    vk_full_barrier(cb);
    gfast_n = mm;
    return true;
}

// After a dispatch through gfast_map: the ranges it may have written back to the heap (before anything else reads
// them: draws, the CPU after the fence).
static void gfast_finish(VkCommandBuffer cb) {
    VkBufferCopy back[16];
    uint32_t n = 0;
    for (int i = 0; i < gfast_n; i++)
        if (gfast_wr[i]) back[n++] = (VkBufferCopy){gfast_cp[i].dstOffset, gfast_cp[i].srcOffset, gfast_cp[i].size};
    gfast_n = 0;
    if (!n) return;
    vk_full_barrier(cb);
    gmem_copy(cb, gfast_buf, back, n, true);
    vk_full_barrier(cb);
}

// Draws: the same for the storage buffers a draw's shaders write. Fragment shaders that count with atomics into the
// heap serialize on host memory across PCIe: totk's screen-space shadow pass (one 320x180 draw, fs 6a592b2af2c976ff,
// several atomic adds per pixel into a few counters) took 82 ms of a 95 ms GPU frame - 8 fps at the title. The
// written ranges go to a device-local buffer for the pass (the first draw needing one ends the pass to copy it in;
// later draws of the pass reuse it) and are copied back when the pass ends (gdraw_flush, from vk_end_pass), before
// anything else - a dispatch, a copy, the CPU after the fence - can read them. NX_VK_GMEM_DRAW=0: bound in the heap.
#define GDRAW_SIZE (32ull << 20)
static VkBuffer gdraw_buf;
static VmaAllocation gdraw_mem;
static struct { uint64_t lo, hi, off; } gdraw_tab[16];
static int gdraw_n;
static uint64_t gdraw_top;

static int gdraw_mapped_line;  // (debug) set between a draw's gdraw_map and its draw command
static void gdraw_flush(void) {  // (vk_end_pass: the pass's written ranges back to the heap)
    if (!gdraw_n) return;
    if (gdraw_mapped_line) {  // (a draw's own ranges sent back before it ran: its stores would be lost)
        static int nlog;
        if (nlog++ < 4) LOG("[gdraw] the pass ended between a draw's placing and its draw (line %d): its stores are lost\n", gdraw_mapped_line);
    }
    VkBufferCopy back[16];
    for (int i = 0; i < gdraw_n; i++) back[i] = (VkBufferCopy){gdraw_tab[i].off, gdraw_tab[i].lo, gdraw_tab[i].hi - gdraw_tab[i].lo};
    uint32_t n = (uint32_t)gdraw_n;
    gdraw_n = 0;
    gdraw_top = 0;
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    gmem_copy(cb, gdraw_buf, back, n, true);
    vk_full_barrier(cb);
}

// Before a draw's pass begins: stage si's storage buffers, the written ones in the heap placed in gdraw_buf - and the
// ones it only reads that an earlier draw of the pass placed there: the heap has the pass's writes only once the pass
// ends. (Read from the heap, totk's material tiles - one draw writes the tile list, the next one's vertex shader reads
// it - were the old list: every quad of the material-ID pass went off screen, every pixel was shaded as the first
// material, and Link and Zelda were black.) false: nothing placed (or the feature off): the draw binds them as usual.
static bool gdraw_map(const NxStage *si, Cbufs *c, VkDescriptorBufferInfo *sb) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("NX_VK_GMEM_DRAW"); on = !e || atoi(e) != 0; }
    if (!on || !si || !si->nsbuf) return false;
    static long off_lo = -2, off_hi;  // (debug) NX_GDRAW_OFF=<from>-<to>: these draws (a frame replay's numbers) unplaced
    if (off_lo == -2) {
        off_lo = -1;
        if (getenv("NX_GDRAW_OFF")) sscanf(getenv("NX_GDRAW_OFF"), "%ld-%ld", &off_lo, &off_hi);
    }
    if (off_lo >= 0 && fc_draw_no >= (uint32_t)off_lo && fc_draw_no <= (uint32_t)off_hi) { vk_end_pass(); return false; }
    bool any = false;
    for (int i = 0; i < si->nsbuf; i++) any |= si->sbuf[i].write;
    if (!any && !gdraw_n) return false;
    gmem_setup();
    if (!gmem_size) return false;
    uint64_t a[16], s[16];
    bool place[16], missing = false, overlap = false;
    int n = si->nsbuf < 16 ? si->nsbuf : 16;
    for (int i = 0; i < n; i++) {
        sb[i] = sbuf_info(c, &si->sbuf[i], &a[i], &s[i]);
        bool heap = a[i] && s[i] && a[i] >= HEAP_BASE && a[i] - HEAP_BASE + s[i] <= gmem_size;
        uint64_t lo = heap ? (a[i] - HEAP_BASE) & ~255ull : 0, hi = heap ? (a[i] - HEAP_BASE + s[i] + 255) & ~255ull : 0;
        int k = 0;
        while (k < gdraw_n && !(gdraw_tab[k].lo <= lo && hi <= gdraw_tab[k].hi)) k++;
        if (si->sbuf[i].write) {
            place[i] = heap && s[i] <= GDRAW_SIZE / 2;  // (else it stays in the heap)
            missing |= place[i] && k == gdraw_n;
        } else {
            place[i] = heap && k < gdraw_n;  // (read where the pass wrote it)
            for (int j = 0; heap && !place[i] && j < gdraw_n; j++)  // (partly: the pass ends, the heap has it all)
                overlap |= lo < gdraw_tab[j].hi && gdraw_tab[j].lo < hi;
        }
    }
    // (a range not placed yet: the pass ends - copies are made outside one - which also sends back what it wrote and
    // empties the table, so every range of this draw is placed after it, none left pointing at a reused slot)
    static int glog = -1;  // NX_LOG_GDRAW=1: each draw's storage buffers - placed, read where placed, or in the heap
    if (glog < 0) glog = getenv("NX_LOG_GDRAW") != NULL;
    if (glog)
        for (int i = 0; i < n; i++)
            LOG("[gdraw] draw %u sbuf %d %s %llx+%llu: %s%s\n", fc_draw_no, i, si->sbuf[i].write ? "W" : "r", (unsigned long long)a[i],
                (unsigned long long)s[i], place[i] ? "device" : "heap", missing || overlap ? " (pass ends)" : "");
    if (missing || overlap) vk_end_pass();
    bool placed = false;
    for (int i = 0; i < n; i++) {
        if (!place[i]) continue;
        uint64_t lo = (a[i] - HEAP_BASE) & ~255ull, hi = (a[i] - HEAP_BASE + s[i] + 255) & ~255ull;
        int k = 0;
        while (k < gdraw_n && !(gdraw_tab[k].lo <= lo && hi <= gdraw_tab[k].hi)) k++;
        if (k == gdraw_n && !si->sbuf[i].write) continue;  // (the pass ended: the heap has it)
        if (k == gdraw_n) {
            if (gdraw_n == 16 || gdraw_top + (hi - lo) > GDRAW_SIZE || !gmem_ensure(lo, hi)) continue;
            if (!gdraw_buf) {
                VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = GDRAW_SIZE,
                                         .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT};
                VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
                VK_CHECK(vmaCreateBuffer(g_vk.vma, &bi, &ai, &gdraw_buf, &gdraw_mem, NULL));
            }
            VkCommandBuffer cb = vk_cmd();
            vk_full_barrier(cb);
            VkBufferCopy cp = {lo, gdraw_top, hi - lo};
            gmem_copy(cb, gdraw_buf, &cp, 1, false);
            vk_full_barrier(cb);
            k = gdraw_n++;
            gdraw_tab[k].lo = lo, gdraw_tab[k].hi = hi, gdraw_tab[k].off = gdraw_top;
            gdraw_top += (hi - lo + 255) & ~255ull;
        }
        uint64_t len = a[i] - HEAP_BASE + s[i] - lo;
        sb[i] = (VkDescriptorBufferInfo){gdraw_buf, gdraw_tab[k].off + (lo - gdraw_tab[k].lo), len < 256 ? 256 : len};
        placed = true;
    }
    return placed || any;
}

// ---- vertex / index cache
// Reading vertex / index data in place from the imported heap crosses PCIe for every vertex fetched on a discrete GPU
// (outdoors at 3x internal resolution on an RTX 3080 Ti: ~0.7-1.9 ms of GPU a frame; more on PCIe 3.0), and copying it
// per draw instead moves about as much onto the CPU. So each range bound for drawing gets a device-local copy, refreshed
// only where the CPU wrote since (the OS's page write tracking, plat_written_pages, asked at submission: vc_flush): one
// sequential GPU copy of the written pages in the submission's upload buffer (which completes before its draws) instead
// of fetches across the bus. Overlapping ranges are separate entries; the per-page generation keeps them all current.
// Pages the GPU writes itself (a compute dispatch's copy-back, gfast_finish) are never cached: draws over them read the
// heap in place as before, and so does everything when the OS gives no write tracking. NX_VK_VCACHE=0: off.
#define VC_PAGE 4096ull
#define VC_TAB 8192                   // entries (open addressing)
#define VC_MAX_RANGE (64ull << 20)    // larger bound ranges: read in place
#define VC_BUDGET (768ull << 20)      // device-local bytes kept; the least recently used go first
typedef struct { uint64_t lo, hi, used_seq; uint32_t gen, epoch; VkBuffer buf; VmaAllocation mem; bool gpu; } VcEnt;
static VcEnt vc_tab[VC_TAB];
static uint32_t vc_pend[VC_TAB];  // entries the pending submission draws from (vc_flush brings them up to date)
static int vc_npend;
static uint32_t *vc_page_gen;  // per heap page: the generation of its last CPU write seen (vc_gen when observed)
static uint8_t *vc_page_gpu;   // per heap page: written by the GPU
static uint32_t vc_gen = 1, vc_epoch = 1;  // (epoch: bumped when pages turn GPU-written: entries check again)
static uint64_t vc_bytes;
#define VC_DEAD 1024
static struct { VkBuffer b; VmaAllocation m; uint64_t seq; } vc_dead[VC_DEAD];
static int vc_ndead;
static int vc_on = -1;
// (profiler: draws served / read in place, bytes refreshed, write tracking queries, written pages seen, query time)
uint64_t prof_vc_hits, prof_vc_bypass, prof_vc_copied, prof_vc_queries, prof_vc_scan_pages, prof_vc_scan_ns;

static void vc_free_dead(bool all) {
    uint64_t done = vk_completed_seq();
    int k = 0;
    for (int i = 0; i < vc_ndead; i++) {
        if (!all && vc_dead[i].seq > done) { vc_dead[k++] = vc_dead[i]; continue; }
        vmaDestroyBuffer(g_vk.vma, vc_dead[i].b, vc_dead[i].m);
    }
    vc_ndead = k;
}

static bool vc_drop(VcEnt *e) {  // (freed once the submissions that may read it are done)
    if (vc_ndead == VC_DEAD) { vk_wait_seq(vk_pending_seq() - 1); vc_free_dead(false); }
    if (vc_ndead == VC_DEAD) return false;  // (all read by the pending submission: keep it)
    vc_dead[vc_ndead].b = e->buf; vc_dead[vc_ndead].m = e->mem; vc_dead[vc_ndead++].seq = e->used_seq;
    vc_bytes -= e->hi - e->lo;
    memset(e, 0, sizeof *e);
    return true;
}

// The tracked space: heap offsets [0, HEAP_MAX), then the first VC_ALIAS bytes of the alias region - where newer SDKs'
// nn::os virtual memory manager maps a game's big pools (totk's vertex and index data, ~1.7 GB of it). Read in place
// across PCIe, those vertices took the GPU from ~14 to ~26 ms a frame; copied per draw, ~10 ms of the backend's CPU.
#define VC_ALIAS (8ull << 30)
#define VC_SPACE (HEAP_MAX + VC_ALIAS)
static bool vc_off(uint64_t addr, uint64_t size, uint64_t *o) {  // guest [addr, addr + size) -> tracked offset
    if (addr >= HEAP_BASE && addr - HEAP_BASE < HEAP_MAX && addr - HEAP_BASE + size <= HEAP_MAX) { *o = addr - HEAP_BASE; return true; }
    if (addr >= ALIAS_BASE && addr - ALIAS_BASE < VC_ALIAS && addr - ALIAS_BASE + size <= VC_ALIAS) {
        *o = HEAP_MAX + (addr - ALIAS_BASE);
        return true;
    }
    return false;
}
static uint64_t vc_addr(uint64_t o) { return o < HEAP_MAX ? HEAP_BASE + o : ALIAS_BASE + (o - HEAP_MAX); }

// The page tables (vc_page_gen / vc_page_gpu) exist whenever the OS gives write tracking: the vertex cache and the
// texture upload checks (vk_pages_changed) share them. Each write tracking query resets the OS bits, so every query
// stamps the pages it saw written with a new generation, and each user compares against the generation it last saw.
static int pt_state = -1;  // 1: tracking, 0: none
static bool pt_init(void) {
    if (pt_state >= 0) return pt_state;
    uint64_t pg = VC_PAGE, one;
    int n = plat_written_pages(HEAP_BASE, VC_PAGE, &one, 1, &pg);  // (is there write tracking?)
    pt_state = n >= 0 && pg == VC_PAGE;
    if (!pt_state) { LOG("[vk] no page write tracking (%d, page %llu)\n", n, (unsigned long long)pg); return false; }
    vc_page_gen = calloc(VC_SPACE / VC_PAGE, sizeof *vc_page_gen);
    vc_page_gpu = calloc(VC_SPACE / VC_PAGE, 1);
    vc_page_gen[0] = ++vc_gen;  // (the probe took page 0's tracking)
    return true;
}

// Texture upload checks (textures.c): may guest memory [addr, addr + size) have changed since generation `since`?
// 0: no CPU write since, 1: written, -1: unknown (no tracking, outside the heap, or pages the GPU writes).
// *now: the generation to pass next time.
int vk_pages_changed(uint64_t addr, uint64_t size, uint32_t since, uint32_t *now) {
    if (!size || addr < HEAP_BASE || addr - HEAP_BASE + size > HEAP_MAX || !pt_init()) return -1;
    uint64_t lo = (addr - HEAP_BASE) & ~(VC_PAGE - 1), hi = (addr - HEAP_BASE + size + VC_PAGE - 1) & ~(VC_PAGE - 1);
    static uint64_t pages[4096];
    uint64_t pg = VC_PAGE;
    int n = plat_written_pages(HEAP_BASE + lo, hi - lo, pages, 4096, &pg);
    if (n < 0) return -1;
    uint32_t g = ++vc_gen;
    if (n >= 4096) for (uint64_t p = lo / VC_PAGE; p < hi / VC_PAGE; p++) vc_page_gen[p] = g;
    else for (int k = 0; k < n; k++) vc_page_gen[(pages[k] - HEAP_BASE) / VC_PAGE] = g;
    *now = g;
    int changed = 0;
    for (uint64_t p = lo / VC_PAGE; p < hi / VC_PAGE; p++) {
        if (vc_page_gpu[p]) return -1;
        if (vc_page_gen[p] > since) changed = 1;
    }
    return changed;
}

// Tracked pages [lo, hi) (offsets: vc_off) written by the GPU: never cached from now on.
static void vc_mark_gpu(uint64_t lo, uint64_t hi) {
    if (!pt_init()) return;
    for (uint64_t p = lo / VC_PAGE; p < (hi + VC_PAGE - 1) / VC_PAGE && p < VC_SPACE / VC_PAGE; p++) vc_page_gpu[p] = 1;
    vc_epoch++;
}

// A storing shader (stage 0 / 1 / 5) may write any of its bound storage buffers.
static void vc_mark_sbufs(int stage) {
    for (int i = 0; i < 16; i++) {
        uint64_t a = st.sbuf[stage][i].addr, sz = st.sbuf[stage][i].size, o;
        if (a && sz && vc_off(a, sz, &o)) vc_mark_gpu(o, o + sz);
    }
}

static bool vcache_lookup(uint64_t addr, uint64_t size, VkBuffer *buf, VkDeviceSize *off) {
    if (vc_on < 0) {
        const char *e = getenv("NX_VK_VCACHE");
        vc_on = !e || atoi(e) != 0;
        if (vc_on && !pt_init()) {
            LOG("[vk] vertex cache off: no page write tracking\n");
            vc_on = 0;
        }
    }
    uint64_t ao;
    if (!vc_on || size > VC_MAX_RANGE || !vc_off(addr, size, &ao)) return false;
    uint64_t lo = ao & ~(VC_PAGE - 1), hi = (ao + size + VC_PAGE - 1) & ~(VC_PAGE - 1);
    if (lo < HEAP_MAX && (!gmem_size || hi > gmem_size)) return false;
    if (lo < HEAP_MAX && hi > HEAP_MAX) return false;
    uint64_t pend = vk_pending_seq();
    uint64_t h = (lo * 0x9E3779B97F4A7C15ull) ^ (hi * 0xC2B2AE3D27D4EB4Full);
    uint32_t slot = (uint32_t)(h ^ (h >> 32)) & (VC_TAB - 1), free_slot = ~0u, old_slot = ~0u;
    VcEnt *e = NULL;
    for (int probe = 0; probe < 16; probe++, slot = (slot + 1) & (VC_TAB - 1)) {
        VcEnt *c = &vc_tab[slot];
        if (c->buf && c->lo == lo && c->hi == hi) { e = c; break; }
        if (!c->buf && free_slot == ~0u) free_slot = slot;
        if (c->buf && c->used_seq < pend && (old_slot == ~0u || c->used_seq < vc_tab[old_slot].used_seq)) old_slot = slot;
    }
    if (!e) {  // a new range: its own device-local buffer (gen 0: copied whole at the submission)
        if (vc_npend == VC_TAB) return false;
        if (vc_ndead) vc_free_dead(false);
        if (free_slot == ~0u) {
            if (old_slot == ~0u || !vc_drop(&vc_tab[old_slot])) return false;
            free_slot = old_slot;
        }
        while (vc_bytes + (hi - lo) > VC_BUDGET) {  // over budget: the least recently used entry goes
            int lru = -1;
            for (int i = 0; i < VC_TAB; i++)
                if (vc_tab[i].buf && vc_tab[i].used_seq < pend && (lru < 0 || vc_tab[i].used_seq < vc_tab[lru].used_seq)) lru = i;
            if (lru < 0 || !vc_drop(&vc_tab[lru])) return false;
        }
        e = &vc_tab[free_slot];
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = hi - lo,
                                 .usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        if (vmaCreateBuffer(g_vk.vma, &bi, &ai, &e->buf, &e->mem, NULL) != VK_SUCCESS) { memset(e, 0, sizeof *e); return false; }
        e->lo = lo; e->hi = hi;
        vc_bytes += hi - lo;
    }
    if (e->epoch != vc_epoch) {  // (pages turned GPU-written since: is this range one of them?)
        e->gpu = false;
        for (uint64_t p = lo / VC_PAGE; p < hi / VC_PAGE && !e->gpu; p++) e->gpu = vc_page_gpu[p];
        e->epoch = vc_epoch;
    }
    if (e->gpu) { prof_vc_bypass++; return false; }
    if (e->used_seq != pend) {  // first use in this submission: brought up to date by vc_flush before it runs
        e->used_seq = pend;
        vc_pend[vc_npend++] = (uint32_t)(e - vc_tab);
    }
    prof_vc_hits++;
    *buf = e->buf;
    *off = ao - lo;
    return true;
}

static int vc_pend_cmp(const void *a, const void *b) {
    uint64_t x = vc_tab[*(const uint32_t *)a].lo, y = vc_tab[*(const uint32_t *)b].lo;
    return x < y ? -1 : x > y;
}

// At submission (vk_submit_extra, before the upload buffer closes): the pages the CPU wrote in the ranges this
// submission draws from - one write tracking query per run of nearby ranges (a query costs about as much as scanning
// ~64 pages: ranges closer than that share one) - and their copies into the cache, ahead of the draws.
void vc_flush(void) {
    if (!vc_npend) return;
    qsort(vc_pend, (size_t)vc_npend, sizeof vc_pend[0], vc_pend_cmp);
    uint32_t g = ++vc_gen;
    static uint64_t pages[4096];
    uint64_t t0 = SDL_GetTicksNS();
    for (int i = 0; i < vc_npend;) {
        uint64_t lo = vc_tab[vc_pend[i]].lo, hi = vc_tab[vc_pend[i]].hi;
        int j = i + 1;
        for (; j < vc_npend && vc_tab[vc_pend[j]].lo <= hi + 64 * VC_PAGE && (lo < HEAP_MAX) == (vc_tab[vc_pend[j]].lo < HEAP_MAX); j++)
            if (vc_tab[vc_pend[j]].hi > hi) hi = vc_tab[vc_pend[j]].hi;  // (a run stays in the heap or in the alias region)
        uint64_t pg = VC_PAGE, base = vc_addr(lo) - lo;  // (guest address = base + offset, within the run)
        int n = plat_written_pages(vc_addr(lo), hi - lo, pages, 4096, &pg);
        prof_vc_queries++;
        if (n < 0 || n >= 4096) for (uint64_t p = lo / VC_PAGE; p < hi / VC_PAGE; p++) vc_page_gen[p] = g;  // (all)
        else for (int k = 0; k < n; k++) vc_page_gen[(pages[k] - base) / VC_PAGE] = g;
        if (n > 0) prof_vc_scan_pages += (uint64_t)n;
        i = j;
    }
    prof_vc_scan_ns += SDL_GetTicksNS() - t0;
    VkCommandBuffer cb = vk_upload_cmd();
    for (int i = 0; i < vc_npend; i++) {
        VcEnt *e = &vc_tab[vc_pend[i]];
        VkBufferCopy cp[64];
        int nc = 0;
        for (uint64_t p = e->lo / VC_PAGE; p < e->hi / VC_PAGE; p++) {
            if (e->gen && vc_page_gen[p] <= e->gen) continue;
            uint64_t o = p * VC_PAGE;
            if (nc && cp[nc - 1].srcOffset + cp[nc - 1].size == o) { cp[nc - 1].size += VC_PAGE; continue; }
            if (nc == 64) { nc = 1; cp[0] = (VkBufferCopy){e->lo, 0, e->hi - e->lo}; break; }  // (scattered: the whole range)
            cp[nc++] = (VkBufferCopy){o, o - e->lo, VC_PAGE};
        }
        if (nc) {
            // The changed pages read now, on the CPU, into the upload ring - not by the GPU when it gets to this
            // submission: what the game writes after this (its next frame, once NX_ASYNC_FENCE=early lets it go on before
            // the GPU is done) can't reach this frame's vertices.
            uint64_t total = 0;
            for (int k = 0; k < nc; k++) total += cp[k].size;
            VkSpan sp = vk_transient(total, 16);
            uint64_t at = 0;
            for (int k = 0; k < nc; k++) {
                memcpy((uint8_t *)sp.ptr + at, (const void *)GP(vc_addr(cp[k].srcOffset)), cp[k].size);
                cp[k].srcOffset = sp.off + at;
                at += cp[k].size;
            }
            vkCmdCopyBuffer(cb, sp.buf, e->buf, (uint32_t)nc, cp);
            prof_vc_copied += total;
        }
        e->gen = g;
    }
    vc_npend = 0;
}

// Vertex / index data from the imported guest heap (renderer.m bind_guest reads g_guest_buffer the same way): the
// device-local cache above, else read in place - no per-draw copy, no index scan for the copy size. The game fences its
// CPU writes as on the Switch. Falls back to copies outside the heap or without the import; NX_VK_COPY_VERTICES=1
// forces copies.
static bool guest_mem(uint64_t addr, uint64_t size, VkBuffer *buf, VkDeviceSize *off, bool vcache);
static bool guest_direct(uint64_t addr, uint64_t size, VkBuffer *buf, VkDeviceSize *off) {
    FC_MEM(addr, size > (64ull << 20) ? 64ull << 20 : size);
    static int copy = -1;
    if (copy < 0) copy = getenv("NX_VK_COPY_VERTICES") != NULL;
    if (copy) return false;
    return guest_mem(addr, size, buf, off, true);
}
// (vcache: the vertex cache's device-local copy where it has one - vertex and index data only; else the imported
// memory itself, as the GPU deswizzle reads its texels)
static bool guest_mem(uint64_t addr, uint64_t size, VkBuffer *buf, VkDeviceSize *off, bool vcache) {
    // Outside the heap - the alias region, where newer SDKs' nn::os virtual memory manager maps the game's big pools
    // (totk's vertex and index data) - and heap ranges across an import chunk's edge: in place as well, through the
    // imports storage buffers use. Both used to be copied into the transient ring at every draw: totk's ~34 MB of
    // vertices and ~9 MB of indices a frame, ~10 ms of the backend's 21.
    VkDescriptorBufferInfo r;
    if (addr < HEAP_BASE || addr - HEAP_BASE >= HEAP_MAX) {
        if (!size) return false;
        if (vcache && vcache_lookup(addr, size, buf, off)) return true;  // (the first VC_ALIAS bytes of the alias region)
        if (!(amem_reach(addr, size, &r) || amem_chunk_reach(addr, size, &r))) return false;
        *buf = r.buffer;
        *off = r.offset;
        return true;
    }
    if (!gmem_ensure(addr - HEAP_BASE, addr - HEAP_BASE + size)) return false;
    if (vcache && vcache_lookup(addr, size, buf, off)) return true;
    uint64_t o = addr - HEAP_BASE;
    if (gmem_chunked) {  // (in place: within one chunk, else an import of the span of its own)
        if (o >> GCHUNK_SHIFT != (o + (size ? size - 1 : 0)) >> GCHUNK_SHIFT || !gch[o >> GCHUNK_SHIFT].buf) {
            uint64_t at;
            if (!size || !span_import(o, o + size, buf, &at)) return false;
            *off = o - at;
            return true;
        }
        *buf = gch[o >> GCHUNK_SHIFT].buf;
        *off = o & (GCHUNK - 1);
        return true;
    }
    *buf = gmem_buf;
    *off = o;
    return true;
}

// ---- block-linear texels to linear rows on the GPU (textures.c upload_texture): builtin/deswz.comp reads the level
// where the game left it (the imported heap / alias region: guest_direct) into upload memory, in the upload commands,
// and the copy into the image follows as for a CPU upload. Whole 16-byte sectors only (row bytes a multiple of 16, both
// ends 16-aligned), levels of NX_GPU_DESWIZZLE_MIN_KB (1024) and up; else false and the CPU does it.
// Off unless NX_GPU_DESWIZZLE=1: the same texels as the CPU (a frame replayed both ways: 246 textures, 0 differ), but
// Mario Kart 8 Deluxe's race start came out slower with it (the load's longest frame 388-580 ms against 250-317 with
// the CPU's threads, textures.c deswizzle_level, on an RTX desktop) - the GPU reading the game's memory across PCIe,
// and the imports of the ranges it reads.
static VkPipeline dz_pipe;
static VkPipelineLayout dz_layout;
static VkDescriptorSetLayout dz_set_layout;
static int dz_state;  // 0 untried, 1 ready, -1 off
uint64_t g_deswz_gpu_bytes, g_deswz_cpu_bytes, g_deswz_why[4];  // (why[]: row bytes, alignment, memory not imported, CPU wanted)

static bool dz_ready(void) {
    if (dz_state) return dz_state > 0;
    dz_state = -1;
    const char *e = getenv("NX_GPU_DESWIZZLE");
    if (!e || !atoi(e)) return false;
    VkShaderModule m = vk_builtin_shader("deswz.comp");
    if (!m) { LOG("[tex] GPU deswizzle unavailable (no shader): on the CPU\n"); return false; }
    VkDescriptorSetLayoutBinding b[2] = {
        {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL}};
    VkDescriptorSetLayoutCreateInfo sl = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 2, .pBindings = b};
    VkPushConstantRange pc = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 7 * 4};
    if (vkCreateDescriptorSetLayout(g_vk.dev, &sl, NULL, &dz_set_layout) != VK_SUCCESS) return false;
    VkPipelineLayoutCreateInfo pl = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                     .pSetLayouts = &dz_set_layout, .pushConstantRangeCount = 1, .pPushConstantRanges = &pc};
    if (vkCreatePipelineLayout(g_vk.dev, &pl, NULL, &dz_layout) != VK_SUCCESS) return false;
    VkComputePipelineCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, .layout = dz_layout,
                                      .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = m, .pName = "main"}};
    if (vkCreateComputePipelines(g_vk.dev, VK_NULL_HANDLE, 1, &ci, NULL, &dz_pipe) != VK_SUCCESS) {
        LOG("[tex] GPU deswizzle unavailable (pipeline): on the CPU\n");
        return false;
    }
    dz_state = 1;
    return true;
}

// One level / layer (rows of blocks of row_bytes, slices deep) from guest memory at src into dst. false: not here.
bool vk_deswizzle_gpu(uint64_t src, uint64_t src_size, VkSpan dst, uint32_t row_bytes, uint32_t rows, uint32_t slices,
                      uint32_t th, uint32_t td) {
    extern bool g_tegra_gob2;  // (deswz.comp knows the Switch's GOB, not the Switch 2's)
    if (!rows || !slices || g_tegra_gob2 || !dz_ready()) return false;
    static uint64_t min_bytes = ~0ull;  // (smaller levels: the CPU - a dispatch, a set and a barrier each cost more)
    if (min_bytes == ~0ull) { const char *e = getenv("NX_GPU_DESWIZZLE_MIN_KB"); min_bytes = (uint64_t)(e ? atoi(e) : 1024) << 10; }
    if ((uint64_t)row_bytes * rows * slices < min_bytes) return false;
    if (row_bytes & 15) { g_deswz_why[0]++; return false; }
    if ((dst.off & 15) || (src & 15)) { g_deswz_why[1]++; return false; }
    uint64_t dst_end = dst.off + (uint64_t)row_bytes * rows * slices;
    VkBuffer sb;
    VkDeviceSize soff;
    if (!guest_mem(src, src_size, &sb, &soff, false) || (soff & 15)) { g_deswz_why[2]++; return false; }
    if ((soff + src_size) >> 4 > 0xFFFFFFFFull || dst_end >> 4 > 0xFFFFFFFFull) return false;
    VkDescriptorSet ds = vk_alloc_set(dz_set_layout);
    VkDescriptorBufferInfo bi[2] = {{sb, 0, VK_WHOLE_SIZE}, {dst.buf, 0, VK_WHOLE_SIZE}};
    VkWriteDescriptorSet w[2] = {
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = 0, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &bi[0]},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = 1, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &bi[1]}};
    vkUpdateDescriptorSets(g_vk.dev, 2, w, 0, NULL);
    uint32_t pcv[7] = {(uint32_t)(soff >> 4), (uint32_t)(dst.off >> 4), row_bytes, rows, slices, th, td};
    VkCommandBuffer cb = vk_upload_cmd();
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, dz_pipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, dz_layout, 0, 1, &ds, 0, NULL);
    vkCmdPushConstants(cb, dz_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pcv, pcv);
    vkCmdDispatch(cb, ((row_bytes + 63) >> 6), (rows + 7) >> 3, slices);
    VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                           .srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
                           .dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    vkCmdPipelineBarrier2(cb, &di);
    g_deswz_gpu_bytes += (uint64_t)row_bytes * rows * slices;
    return true;
}

// ================================================================== occlusion counters and conditional rendering
// NVN's SAMPLES_PASSED counter (ResetCounter / ReportCounter type 1) and SetRenderEnableConditional, as Super Mario
// Odyssey culls with them: per object ResetCounter, a bounding box, ReportCounter(slot) in the frame's main list; then,
// in the lists that draw the object, SetRenderEnableConditional(RENDER_IF_NOT_EQUAL, slot) ... SetRenderEnable(true).
// The condition compares the 64-bit counter at slot with the one at slot + 16 (two counter reports: SMO never writes
// the second, 0 - "any samples passed"). Here:
//   - a counter is a Vulkan occlusion query, begun at the first draw after the reset (inside that draw's pass: no
//     pass ends for it) and ended at the report - or where that pass ends (a counter spanning passes reads "visible");
//   - its value goes, after the pass (where Vulkan allows the copies), to the game's memory at slot (heap import) and,
//     as 32 bits, to a predicate buffer of the submission;
//   - a conditional on a report made here, compared with a 0 at slot + 16: VK_EXT_conditional_rendering on that
//     predicate (inverted for RENDER_IF_EQUAL), begun before the draws that follow and ended with their pass. Anything
//     else - a report this backend didn't make or that isn't there any more, a second report to compare with, no
//     extension - draws, as before, with a red line.
#define OQ_MAX 256  // counters per submission
typedef struct { VkQueryPool pool; VkBuffer pred; VmaAllocation pred_mem; uint32_t n; } OccQ;
static OccQ oq[SUBS];
static struct { bool pending, active, spanned; uint32_t idx; } occ;  // the counter since the last reset
typedef struct { uint64_t addr; uint32_t idx; int fill; } OccCopy;  // fill: -1 the query's value, else that value
static OccCopy occ_copies[OQ_MAX];  // this submission's reports still to be copied (after the pass)
static uint32_t occ_ncopies;
#define OREP 1024  // reports by slot address (open addressing, overwritten in place; stale once their submission's slot
                   // is reused: seq)
static struct { uint64_t addr, seq; uint32_t idx; int sub; } orep[OREP];
typedef struct { bool on, inv; VkBuffer buf; uint32_t off; } CondState;
static CondState cond_want, cond_have;  // conditional rendering wanted for the next draws, and begun in this pass
// render_disabled: SetRenderEnable(false); cond_cpu_off: a conditional on a counter not reported here, compared false
// (occ_conditional) - declared with clear() above

static void occ_cmd_begin(VkCommandBuffer cb) {  // (a submission's main command buffer begins: outside any pass)
    OccQ *q = &oq[cur_sub];
    if (!q->pool) {
        VkQueryPoolCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_OCCLUSION,
                                    .queryCount = OQ_MAX};
        if (vkCreateQueryPool(g_vk.dev, &qi, NULL, &q->pool) != VK_SUCCESS) q->pool = VK_NULL_HANDLE;
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = OQ_MAX * 4,
                                 .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                                          (g_vk.begin_cond ? VK_BUFFER_USAGE_CONDITIONAL_RENDERING_BIT_EXT : 0)};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        if (q->pool && vmaCreateBuffer(g_vk.vma, &bi, &ai, &q->pred, &q->pred_mem, NULL) != VK_SUCCESS) {
            vkDestroyQueryPool(g_vk.dev, q->pool, NULL);
            q->pool = VK_NULL_HANDLE;
        }
    }
    if (q->pool) vkCmdResetQueryPool(cb, q->pool, 0, OQ_MAX);
    q->n = 0;
    occ_ncopies = 0;
    occ.active = false;
    cond_have.on = false;
}

// The game's memory at addr as a GPU buffer (the heap import, in place - not a vertex cache copy): false if it isn't.
static bool heap_buf(uint64_t addr, uint64_t size, VkBuffer *buf, VkDeviceSize *off) {
    if (addr < HEAP_BASE || !gmem_ensure(addr - HEAP_BASE, addr - HEAP_BASE + size)) return false;
    uint64_t o = addr - HEAP_BASE;
    if (!gmem_chunked) { *buf = gmem_buf; *off = o; return *buf != VK_NULL_HANDLE; }
    if (o >> GCHUNK_SHIFT != (o + size - 1) >> GCHUNK_SHIFT || !gch[o >> GCHUNK_SHIFT].buf) return false;
    *buf = gch[o >> GCHUNK_SHIFT].buf;
    *off = o & (GCHUNK - 1);
    return true;
}

static void occ_flush(VkCommandBuffer cb) {  // (outside a pass) the reports' values to where they are read
    if (!occ_ncopies) return;
    OccQ *q = &oq[cur_sub];
    for (uint32_t i = 0; i < occ_ncopies; i++) {
        const OccCopy *k = &occ_copies[i];
        if (k->fill >= 0) { vkCmdFillBuffer(cb, q->pred, k->idx * 4, 4, (uint32_t)k->fill); continue; }
        vkCmdCopyQueryPoolResults(cb, q->pool, k->idx, 1, q->pred, k->idx * 4, 4, VK_QUERY_RESULT_WAIT_BIT);
        VkBuffer gb;
        VkDeviceSize goff;
        VkDescriptorBufferInfo am;
        // (the counter field of the game's report; the CPU wrote the timestamp) - in the heap, or in the alias region:
        // Unreal's GPU memory pools hold Pikmin 4's occlusion query results, and the CPU reading 0 there culled what
        // they test for good (the title screen's background stayed black)
        bool got = heap_buf(k->addr, 8, &gb, &goff);
        if (!got && k->addr < HEAP_BASE && (amem_reach(k->addr, 8, &am) || amem_chunk_reach(k->addr, 8, &am)) && !(am.offset % 4))
            gb = am.buffer, goff = am.offset, got = true;
        static int all_visible = -1;  // (debug) NX_VK_OCC_VISIBLE=1: every query reports samples - occlusion culling off
        if (all_visible < 0) all_visible = getenv("NX_VK_OCC_VISIBLE") != NULL;
        if (got && all_visible) {
            const uint64_t many = 1u << 20;
            vkCmdUpdateBuffer(cb, gb, goff, 8, &many);
        } else if (got) {
            vkCmdCopyQueryPoolResults(cb, q->pool, k->idx, 1, gb, goff, 8, VK_QUERY_RESULT_WAIT_BIT | VK_QUERY_RESULT_64_BIT);
        } else {
            static int nlog;
            if (nlog++ < 4) LOG("[vk] occlusion report at %llx: out of the GPU's reach, its samples not written\n",
                                (unsigned long long)k->addr);
        }
    }
    occ_ncopies = 0;
    vk_full_barrier(cb);  // (before conditional draws and anything reading the reports)
}

static void occ_pass_end(void) {  // (inside the pass, just before it ends)
    if (cond_have.on) { g_vk.end_cond(vk_cmd()); cond_have.on = false; }
    if (occ.active) {  // (the counter goes on past this pass: its value won't be whole)
        rc_qend(oq[cur_sub].pool, occ.idx);
        occ.active = false;
        occ.spanned = true;
    }
}

static bool occ_pass_records(void) { return cond_have.on || occ.active; }
static bool occ_flush_records(void) { return occ_ncopies != 0; }
static bool occ_draw_records(void) {  // (occ_before_draw would record something)
    OccQ *q = &oq[cur_sub];
    if (occ.pending && !occ.active && !occ.spanned && q->pool && q->n < OQ_MAX) return true;
    return !(cond_have.on == cond_want.on && (!cond_want.on || (cond_have.buf == cond_want.buf && cond_have.off == cond_want.off &&
                                                                 cond_have.inv == cond_want.inv)));
}
static void occ_before_draw(void) {  // (inside the draw's pass)
    OccQ *q = &oq[cur_sub];
    if (occ.pending && !occ.active && !occ.spanned && q->pool && q->n < OQ_MAX) {
        occ.idx = q->n++;
        rc_qbegin(q->pool, occ.idx);
        occ.active = true;
    }
    occ_cond_apply();
}
static void occ_cond_apply(void) {  // (inside the pass) the conditional wanted, begun - for draws and clears
    bool same = cond_have.on == cond_want.on && (!cond_want.on || (cond_have.buf == cond_want.buf &&
                                                                    cond_have.off == cond_want.off && cond_have.inv == cond_want.inv));
    if (same) return;
    VkCommandBuffer cb = vk_cmd();
    if (cond_have.on) { g_vk.end_cond(cb); cond_have.on = false; }
    if (cond_want.on) {
        VkConditionalRenderingBeginInfoEXT bi = {.sType = VK_STRUCTURE_TYPE_CONDITIONAL_RENDERING_BEGIN_INFO_EXT,
                                                 .buffer = cond_want.buf, .offset = cond_want.off,
                                                 .flags = cond_want.inv ? VK_CONDITIONAL_RENDERING_INVERTED_BIT_EXT : 0};
        g_vk.begin_cond(cb, &bi);
        cond_have = cond_want;
    }
}

static void occ_reset(uint32_t type) {
    if (type != 1) return;  // (SAMPLES_PASSED; the others report what they did before)
    if (occ.active) { rc_qend(oq[cur_sub].pool, occ.idx); occ.active = false; }  // (its value unused)
    occ.pending = true;
    occ.spanned = false;
}

static uint32_t orep_slot(uint64_t addr) { return (uint32_t)((addr >> 4) * 0x9E3779B97F4A7C15ull >> 54) & (OREP - 1); }

static void occ_report(uint64_t addr, uint64_t *out) {  // ReportCounter(SAMPLES_PASSED, addr)
    (void)rq_cb();  // (first: may begin the buffer, which resets the pool)
    OccQ *q = &oq[cur_sub];
    if (!q->pool || q->n >= OQ_MAX || occ_ncopies >= OQ_MAX) return;
    OccCopy k = {.addr = addr, .fill = -1};
    if (occ.active) {
        rc_qend(q->pool, occ.idx);
        occ.active = false;
        k.idx = occ.idx;
    } else {  // no draws since the reset: 0; spanning passes, or no reset seen: "visible"
        k.idx = q->n++;
        static int fill1 = -1;  // (debug) NX_VK_OCC_FILL1=1: "no draws since the reset" reports 1 too
        if (fill1 < 0) fill1 = getenv("NX_VK_OCC_FILL1") != NULL;
        k.fill = occ.pending && !occ.spanned && !fill1 ? 0 : 1;
        if (out) out[0] = (uint64_t)k.fill;
    }
    if (ct_on()) LOG("[ct] report samples to %llx: query %u%s\n", (unsigned long long)addr, k.idx,
                     k.fill < 0 ? "" : k.fill ? " = 1 (spanned passes / no reset)" : " = 0 (no draws since the reset)");
    occ.pending = occ.spanned = false;
    occ_copies[occ_ncopies++] = k;
    uint32_t h = orep_slot(addr);
    orep[h].addr = addr;
    orep[h].seq = subs[cur_sub].seq;
    orep[h].idx = k.idx;
    orep[h].sub = cur_sub;
    if (!in_pass) occ_flush(vk_cmd());
}

static bool orep_live(uint64_t addr, uint32_t *idx, int *sb) {  // a report made here to addr, its predicate still there
    uint32_t h = orep_slot(addr);
    if (orep[h].addr != addr || !orep[h].seq || subs[orep[h].sub].seq != orep[h].seq) return false;
    *idx = orep[h].idx;
    *sb = orep[h].sub;
    return true;
}

static void occ_conditional(uint32_t mode, uint64_t addr) {  // SetRenderEnableConditional(mode, addr)
    cond_want.on = false;
    cond_cpu_off = false;
    static int off = -1;  // NX_VK_NO_CONDITIONAL=1: conditional draws always render (as before; A/B tests)
    if (off < 0) off = getenv("NX_VK_NO_CONDITIONAL") != NULL;
    if (off) return;
    if (!g_vk.begin_cond) { redline("SetRenderEnableConditional: no VK_EXT_conditional_rendering (draws render)", "-"); return; }
    uint32_t idx, idx2;
    int sb, sb2;
    if (!orep_live(addr, &idx, &sb)) {
        // (the slot read only where it is mapped: a frame replay has only the memory its capture kept - Darksiders II's
        // frame replays crashed here)
        bool rd = os_readable(addr, 24);
        uint64_t v0 = rd ? *(const uint64_t *)GP(addr) : 0, v1 = rd ? *(const uint64_t *)GP(addr + 16) : 0;
        if (ct_on()) LOG("[ct] conditional mode %u on %llx: not reported here, %llx vs %llx\n", mode, (unsigned long long)addr,
                         (unsigned long long)v0, (unsigned long long)v1);
        // In the heap, compared with a 0: the GPU reads the slot where the draws are, as the console's does - its low 32
        // bits are the predicate. Luigi's Mansion 3's lights: a compute pass at the frame's start (cs 72ecca8000) writes
        // a flag per shadow map - its static-geometry cache still good - and the frame's lists copy the cache in when it
        // is (RENDER_IF_NOT_EQUAL) or draw the static geometry again when not (RENDER_IF_EQUAL). Compared on the CPU
        // when the lists were translated, the flags were an earlier frame's: the frame a cache went stale copied it
        // anyway, the shadows across the lobby's carpet gone for a frame or two - the lights flickered. NX_VK_COND_GPU=0:
        // on the CPU, as before.
        static int gpu = -1;
        if (gpu < 0) { const char *e = getenv("NX_VK_COND_GPU"); gpu = !e || atoi(e) != 0; }
        VkBuffer gb;
        VkDeviceSize goff;
        if (gpu && rd && !v1 && !(addr & 3) && heap_buf(addr, 4, &gb, &goff)) {
            cond_want = (CondState){.on = true, .inv = mode == 0, .buf = gb, .off = (uint32_t)goff};
            return;
        }
        // The two values as memory holds them now (what the GPU compares when it gets here): the draws the comparison
        // turns off are skipped. (Rendered regardless, totk's cave flickered: now and then both were 0 under "render if
        // not equal", and the draws they gate - fog over the whole view - darkened the frame.) NX_VK_COND_CPU=0: render.
        static int cpu = -1;
        if (cpu < 0) { const char *e = getenv("NX_VK_COND_CPU"); cpu = !e || atoi(e) != 0; }
        if (rd && cpu) cond_cpu_off = mode == 0 ? v0 != v1 : v0 == v1;  // (mode 0: RENDER_IF_EQUAL, 1: RENDER_IF_NOT_EQUAL)
        redline(rd && cpu ? "SetRenderEnableConditional on a counter not reported here (compared on the CPU)"
                          : "SetRenderEnableConditional on a counter not reported here (draws render)",
                "mode %u at %llx: %llx vs %llx", mode, (unsigned long long)addr, (unsigned long long)v0, (unsigned long long)v1);
        return;
    }
    if (orep_live(addr + 16, &idx2, &sb2) || (os_readable(addr + 16, 8) && *(const uint64_t *)GP(addr + 16) != 0)) {
        redline("SetRenderEnableConditional comparing two reports (draws render)", "-");
        return;
    }
    {  // NX_LOG_OCCLUSION=1: now and then, what the game's memory holds at the slot (a frame-old report, the GPU's copy)
        static int log = -1, n;
        if (log < 0) log = getenv("NX_LOG_OCCLUSION") != NULL;
        if (log && n++ % 50 == 0 && n < 50 * 40)
            LOG("[occl] conditional on %llx (mode %u): the slot holds %llu samples\n", (unsigned long long)addr, mode,
                (unsigned long long)*(const uint64_t *)GP(addr));
    }
    if (sb == cur_sub)  // (its value not copied yet: the pass it was reported in ends now)
        for (uint32_t i = 0; i < occ_ncopies; i++)
            if (occ_copies[i].idx == idx) { vk_end_pass(); break; }
    cond_want = (CondState){.on = true, .inv = mode == 0, .buf = oq[sb].pred, .off = idx * 4};  // (0: RENDER_IF_EQUAL)
    if (ct_on()) LOG("[ct] conditional mode %u on %llx: query %u of submission %d%s\n", mode, (unsigned long long)addr, idx, sb,
                     sb == cur_sub ? "" : " (an earlier one)");
}

static void occ_render_enable(bool on) {  // SetRenderEnable: also ends a conditional
    if (ct_on() && (cond_want.on || !on || render_disabled)) LOG("[ct] render enable %d\n", on);
    cond_want.on = false;
    cond_cpu_off = false;
    render_disabled = !on;
}

static int g_cs_n;  // (compute program table below)

// In-place reboot (device.c backend_reset; GPU idle): drop what is keyed by guest addresses - programs by code
// address (the old Prog / Pipe objects are leaked, so pipeline keys holding their pointers can't collide), compute
// programs, shared copies - and the heap import: its pages are replaced (re-imported on first use).
static void txv_reset(void);
void vk_exec_reset(void) {
    txv_reset();  // (texel buffer views: before the heap import's buffers)
    for (int i = 0; i < ach_n; i++) {  // (the alias region's chunk imports)
        vkDestroyBuffer(g_vk.dev, ach_tab[i].buf, NULL);
        vkFreeMemory(g_vk.dev, ach_tab[i].mem, NULL);
    }
    ach_n = 0;
    memset(prog_tab, 0, sizeof prog_tab);
    memset(pipe_tab, 0, sizeof pipe_tab);
    g_cs_n = 0;
    gcopy_gen++;
    if (gmem_buf) {
        vkDestroyBuffer(g_vk.dev, gmem_buf, NULL);
        vkFreeMemory(g_vk.dev, gmem_mem, NULL);
        gmem_buf = VK_NULL_HANDLE;
        gmem_mem = VK_NULL_HANDLE;
    }
    for (uint64_t c = 0; c < GCHUNKS; c++)
        if (gch[c].buf) {
            vkDestroyBuffer(g_vk.dev, gch[c].buf, NULL);
            vkFreeMemory(g_vk.dev, gch[c].mem, NULL);
            gch[c].buf = VK_NULL_HANDLE;
        }
    for (int i = 0; i < span_n; i++) {
        vkDestroyBuffer(g_vk.dev, span_tab[i].buf, NULL);
        vkFreeMemory(g_vk.dev, span_tab[i].mem, NULL);
    }
    span_n = 0;
    gch_n = 0;
    gmem_size = 0;
    for (int i = 0; i < VC_TAB; i++)  // (the vertex cache: copies of the old pages)
        if (vc_tab[i].buf) vmaDestroyBuffer(g_vk.vma, vc_tab[i].buf, vc_tab[i].mem);
    memset(vc_tab, 0, sizeof vc_tab);
    vc_npend = 0;
    vc_free_dead(true);
    vc_bytes = 0;
    if (vc_page_gpu) memset(vc_page_gpu, 0, HEAP_MAX / VC_PAGE);
    vc_epoch++;
    st_defaults();
}

// ---- textures
// The packed id of texture t (element e of an array): texture id in bits 0-19, sampler id in 20-31 - the handle word,
// shifted, or two words OR'ed (a texture handle and a sampler handle: tools/nxshader, eden's ConstBufferAddr). Array
// element e's handle sits 1 << size_shift bytes after the previous one.
static uint32_t tex_packed_id(Cbufs *c, const NxTexture *t, int e) {
    // Handle type 4: a handle no constant buffer holds (Super Mario Party reads one from a varying), as an array over
    // the pool - the shader indexes it by the handle's texture id, clamped to the array's length: element k is
    // texture pool entry k and sampler pool entry k (the translator's NX_BINDLESS_POOL_CBUF, Ryujinx's BindlessToArray)
    if (t->handle_type == 4) return (uint32_t)e | (uint32_t)e << 20;
    // Handle type 5: in a storage buffer, at a fixed offset from its pointer - cbuf / offset name the pointer, samp_offset the
    // word (Ocarina of Time's material structs): read here, it is a bound texture with its own sampler
    if (t->handle_type == 5) {
        uint64_t p = cbuf_word(c, t->cbuf, t->offset * 4u) | (uint64_t)cbuf_word(c, t->cbuf, t->offset * 4u + 4) << 32;
        if (!p) return 0;
        p += t->samp_offset * 4u;
        if (!(p >= HEAP_BASE && p - HEAP_BASE < HEAP_MAX) && !(p >= ALIAS_BASE && p < ALIAS_BASE + ALIAS_SIZE)) return 0;
        FC_MEM(p, 4);
        return *(const uint32_t *)GP(p) << t->shift;
    }
    uint32_t h = cbuf_word(c, t->cbuf, t->offset * 4u + ((uint32_t)e << t->size_shift)) << t->shift;
    if (t->handle_type == 0) return h;
    uint32_t smp = cbuf_word(c, t->samp_cbuf, t->samp_offset * 4u) << t->samp_shift;
    static int log_sep = -1;  // NX_LOG_SEPTEX=1: each separate texture / sampler reference once - where its handles are
    if (log_sep < 0) log_sep = getenv("NX_LOG_SEPTEX") != NULL;
    if (log_sep) {
        static uint32_t seen[256];
        static int nseen;
        uint32_t key = (uint32_t)t->cbuf << 28 ^ (uint32_t)t->offset << 14 ^ (uint32_t)t->samp_offset << 2 ^ t->handle_type;
        bool found = false;
        for (int i = 0; i < nseen; i++) found |= seen[i] == key;
        if (!found && nseen < 256) {
            seen[nseen++] = key;
            LOG("[septex] type %u cbuf %u off %#x (h %#x) samp cbuf %u off %#x (s %#x) separate %d\n", t->handle_type,
                t->cbuf, t->offset * 4u, h, t->samp_cbuf, t->samp_offset * 4u, smp, t->separate);
        }
    }
    return h | smp;
}

static void texture_info(Cbufs *c, const NxTexture *t, int e, VkDescriptorImageInfo *out, float sc[2], uint32_t wh[2]) {
    uint32_t id = tex_packed_id(c, t, e);
    {   // NX_LOG_TEX_REF=1 (debug): each native compute program's texture references once - cbuf, byte offset, handle
        static int on = -1;
        if (on < 0) on = getenv("NX_LOG_TEX_REF") != NULL;
        static uint64_t seen[512];
        static int nseen;
        uint64_t k = c->stage == 5 && st.program ? st.program->stages[5].code_addr ^ (uint64_t)t->binding << 48 : 0;
        int i = 0;
        while (on && k && i < nseen && seen[i] != k) i++;
        if (on && k && i == nseen && nseen < 512) {
            seen[nseen++] = k;
            NvnTexture *tt = id && st.tpool && (id & 0xFFFFF) < (uint32_t)st.tpool->count
                                 ? ((NvnTexEntry *)st.tpool->entries)[id & 0xFFFFF].tex : NULL;
            LOG("[texref] cs %llx (%016llx) binding %u: cbuf %u + %#x -> handle %#x: %ux%u fmt %#x\n",
                (unsigned long long)st.program->stages[5].code_addr,
                (unsigned long long)nx_code(&st.program->stages[5], STAGE_COMPUTE)->hash, t->binding, t->cbuf, t->offset * 4u, id,
                tt ? tt->width : 0, tt ? tt->height : 0, tt ? tt->format : 0);
        }
    }
    VkImageView view = VK_NULL_HANDLE;
    VkSampler smp = VK_NULL_HANDLE;
    uint32_t tic = id & 0xFFFFF, tsc = id >> 20;
    sc[0] = sc[1] = 1;
    wh[0] = wh[1] = 0;
    if (id && st.tpool && tic < (uint32_t)st.tpool->count) {
        NvnTexEntry *te = &((NvnTexEntry *)st.tpool->entries)[tic];
        if (te->tex) {
            // Per-frame memo: ~2400 lookups per overworld frame recomputed the view (format / range math, cache
            // probe). The first lookup of a frame still runs vk_view (upload check); a view that may have been
            // destroyed (eviction, image re-created) bumps vk_view_gen. NX_VK_NO_TEX_MEMO=1 disables.
            extern uint32_t vk_view_gen;
            extern uint64_t vk_frame_counter(void);
            static int nomemo = -1;
            if (nomemo < 0) nomemo = getenv("NX_VK_NO_TEX_MEMO") != NULL;
            static struct { NvnTexture *tex; uint64_t vh, frame; uint32_t gen; uint8_t type, has_view; VkImageView view; } memo[1024];
            uint64_t vh = te->has_view ? hash_words(0, &te->view, sizeof te->view) : 0, frame = vk_frame_counter();
            uint32_t ms = (uint32_t)((((uintptr_t)te->tex >> 4) ^ vh ^ (uint64_t)t->textype * 0x9E3779B97F4A7C15ull) & 1023);
            if (!nomemo && memo[ms].tex == te->tex && memo[ms].vh == vh && memo[ms].frame == frame && memo[ms].gen == vk_view_gen &&
                memo[ms].type == t->textype && memo[ms].has_view == te->has_view) {
                view = memo[ms].view;
            } else {
                view = vk_view(naliases ? alias_read(te->tex) : te->tex, &te->view, te->has_view, false, t->textype);
                memo[ms].tex = te->tex; memo[ms].vh = vh; memo[ms].frame = frame; memo[ms].gen = vk_view_gen;
                memo[ms].type = t->textype; memo[ms].has_view = te->has_view; memo[ms].view = view;
            }
            renderer_texture_scale(te->tex, &sc[0], &sc[1]);
            wh[0] = te->tex->width; wh[1] = te->tex->height;
            for (int k = 0; k < nfeedback; k++)
                if (te->tex == feedback_tex[k] && feedback_skip[k]) {
                    g_vk_view_skip_level = feedback_skip[k];
                    view = vk_view(te->tex, &te->view, te->has_view, false, t->textype);
                    g_vk_view_skip_level = 0;
                } else if (te->tex == feedback_tex[k] && (t->textype == TEXTYPE_2D || t->textype == TEXTYPE_2D_ARRAY)) {
                    view = feedback_view[k];
                    // (an array read as one: the snapshot holds every layer - BotW's terrain seams, drawn from the
                    // neighbouring tiles' texels in the same level; a 2D source read as an array stays a dummy)
                    if (t->textype == TEXTYPE_2D_ARRAY) view = feedback_aview[k] ? feedback_aview[k] : vk_dummy_view(TEXTYPE_2D_ARRAY);
                }
        }
    }
    if (id && st.spool && tsc < (uint32_t)st.spool->count) smp = vk_sampler(&((NvnSamplerDesc *)st.spool->entries)[tsc]);
    {   // (debug) NX_ZERO_TEX=<w>x<h>[:<fmt hex>][,...]: textures that size (and format) read as the dummy - what a draw's
        // colour owes to them (a frame replay, a pixel's value with and without)
        static struct { uint32_t w, h, f; } zt[8];
        static int nzt = -1;
        if (nzt < 0) {
            nzt = 0;
            for (const char *p = getenv("NX_ZERO_TEX"); p && *p && nzt < 8; p = strchr(p, ',') ? strchr(p, ',') + 1 : NULL) {
                char *e;
                if (*p == 't') { zt[nzt].w = ~0u; zt[nzt].h = (uint32_t)strtoul(p + 1, NULL, 10); nzt++; continue; }  // (t<tic>)
                zt[nzt].w = (uint32_t)strtoul(p, &e, 10);
                zt[nzt].h = *e == 'x' ? (uint32_t)strtoul(e + 1, &e, 10) : 0;
                zt[nzt].f = *e == ':' ? (uint32_t)strtoul(e + 1, NULL, 16) : 0;
                nzt++;
            }
        }
        const NvnTexture *tx = view && id && st.tpool && tic < (uint32_t)st.tpool->count ? ((NvnTexEntry *)st.tpool->entries)[tic].tex : NULL;
        for (int i = 0; tx && i < nzt; i++)
            if (zt[i].w == ~0u ? tic == zt[i].h : tx->width == zt[i].w && tx->height == zt[i].h && (!zt[i].f || tx->format == zt[i].f))
                view = VK_NULL_HANDLE;
    }
    if (!view) view = vk_dummy_view(t->textype);
    if (t->type & RYU_TEX_SHADOW) {
        // A shadow sampler compares against depth: bound to a colour view (a missing texture's dummy, a colour render
        // target read as a shadow map) it is undefined, and it lost the device on NVIDIA (Super Mario Party's characters,
        // VUID-vkCmdDraw-None-06479). Those get a depth image holding 1.0 (lit).
        const NvnTexture *tx = id && st.tpool && tic < (uint32_t)st.tpool->count ? ((NvnTexEntry *)st.tpool->entries)[tic].tex : NULL;
        const TexBackend *tb = tx ? (const TexBackend *)tx->backend : NULL;
        if (!tb || !(tb->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) || view == vk_dummy_view(t->textype)) view = vk_dummy_depth_view(t->textype);
    }
    if (!smp) smp = vk_default_sampler(true);
    *out = (VkDescriptorImageInfo){smp, view, VK_IMAGE_LAYOUT_GENERAL};
}

// An image binding (a stage stores to / loads from it): the bound image's storage view (vk_storage_view), else a
// storage dummy of the shader's numeric type (Ryujinx TextureFormat: the *Uint / *Sint ones)
static VkImageView storage_view(Cbufs *c, const NxTexture *t, int e) {
    extern VkImageView vk_dummy_storage_view(int kind, bool array);
    uint32_t id = tex_packed_id(c, t, e), tic = id & 0xFFFFF;
    VkImageView view = VK_NULL_HANDLE;
    if (id && st.tpool && tic < (uint32_t)st.tpool->count) {
        NvnTexEntry *te = &((NvnTexEntry *)st.tpool->entries)[tic];
        if (te->tex) view = vk_storage_view(naliases ? alias_read(te->tex) : te->tex, &te->view, te->has_view, t->textype, !t->format, t->image_store);
        if (te->tex && t->image_store) vk_texwrite_note("image store (shader) stage", te->tex->width, te->tex->height, c->stage);
        if (te->tex && ENV("NX_LOG_IMAGES")) {  // (each texture bound as an image, once)
            static const NvnTexture *seen[64];
            static int nseen;
            int k = 0;
            while (k < nseen && seen[k] != te->tex) k++;
            if (k == nseen && nseen < 64) {
                seen[nseen++] = te->tex;
                LOG("[vk] image %d: tic %u %ux%ux%u fmt %#x flags %#x target %u, stage %d word %u shader fmt %u textype %u %s, view %s\n",
                    nseen, tic, te->tex->width, te->tex->height, te->tex->depth, te->tex->format, te->tex->flags, te->tex->target,
                    c->stage, t->offset, t->format, t->textype, t->image_store ? "stored to" : "loaded", view ? "made" : "none");
            }
        }
        if (!view) {
            static int nlog;
            if (nlog++ < 8 && te->tex)
                LOG("[vk] image binding: texture %ux%u fmt %#x (flags %#x) can't be a storage image: a dummy stands in\n",
                    te->tex->width, te->tex->height, te->tex->format, te->tex->flags);
        }
    }
    if (view) return view;
    {
        static int nlog;
        const NvnTexture *tx = id && st.tpool && tic < (uint32_t)st.tpool->count ? ((NvnTexEntry *)st.tpool->entries)[tic].tex : NULL;
        if (nlog++ < 6)
            LOG("[vk] image binding: handle %#x (pool %d entries) -> %s (stage %d cbuf %u word %u; images bound %llx %llx %llx)\n",
                id, st.tpool ? (int)st.tpool->count : -1, tx ? "a texture with no storage view" : "no texture", c->stage, t->cbuf,
                t->offset, (unsigned long long)st.img[c->stage][0], (unsigned long long)st.img[c->stage][1],
                (unsigned long long)st.img[c->stage][2]);
    }
    return vk_dummy_storage_view(1, t->textype == TEXTYPE_2D_ARRAY);  // (uint: images move raw bits, tools/nxshader)
}

int g_tex_set = -1, g_tex_binding = -1;  // (the descriptor set and binding being resolved: textures.c red lines)
// A stage's textures (element 0 of each): descriptors, and their scales / sizes (tex_sc / tex_wh: the support buffer's
// render scales, the widescreen decision)
static void stage_textures(Cbufs *c, const NxStage *si, VkDescriptorImageInfo *ii) {
    int sg = c->stage == 1 || c->stage == 2 ? c->stage : 0;
    for (int i = 0; si && i < si->ntex && i < 64; i++) {
        float sc[2];
        uint32_t wh[2];
        g_tex_set = 100 + c->stage, g_tex_binding = (int)si->tex[i].binding;  // (100 + the stage: red lines)
        texture_info(c, &si->tex[i], 0, &ii[i], sc, wh);
        tex_sc[sg][i][0] = sc[0]; tex_sc[sg][i][1] = sc[1];
        tex_wh[sg][i][0] = wh[0]; tex_wh[sg][i][1] = wh[1];
    }
}

// Texel buffers and storage images aren't wired yet: zeroed stand-ins (logged once per kind)
static VkBufferView dummy_texel_view(bool storage) {
    static VkBufferView v[2];
    static VkBuffer b;
    static VmaAllocation m;
    if (!v[storage]) {
        if (!b) {
            VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 4096,
                                     .usage = VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT};
            VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
            VK_CHECK(vmaCreateBuffer(g_vk.vma, &bi, &ai, &b, &m, NULL));
        }
        VkBufferViewCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO, .buffer = b, .format = VK_FORMAT_R32_UINT,
                                     .range = VK_WHOLE_SIZE};
        VK_CHECK(vkCreateBufferView(g_vk.dev, &ci, NULL, &v[storage]));
        LOG("[vk] a shader uses %s that is not a buffer texture in the guest heap: reads zero\n",
            storage ? "an image buffer" : "a texture buffer");
    }
    return v[storage];
}

// A texel buffer descriptor: the buffer texture (NVN_TEXTURE_TARGET_BUFFER) its handle names, viewed in place in the
// guest heap's import (gmem). Unreal keeps its per-object and per-view data in them (Pikmin 4: every 3D draw), so the
// zeroed stand-in left the scenes dark. Views by (buffer, offset, size, format), made once; a full neighbourhood gives
// up its least recently used view (destroyed once the submissions that may use it are done). Unreal allocates these
// from rings - a new address every frame (bone matrices, per-view data) - and the table never let any go: once it had
// filled (a minute into Pikmin 4), every new range got the zeroed stand-in - Oatchi's bones zero (gone), the view's
// data zero (the camera at the world's origin, inside the furniture), frame after frame as the ring went round.
#define TXV_TAB 16384
static struct { VkBuffer buf; VkDeviceSize off, size; VkFormat fmt; VkBufferView view; uint64_t used; } txv_tab[TXV_TAB];
static void txv_reset(void) {  // (vk_exec_reset: the heap import's buffers go)
    for (int i = 0; i < TXV_TAB; i++)
        if (txv_tab[i].view) vkDestroyBufferView(g_vk.dev, txv_tab[i].view, NULL);
    memset(txv_tab, 0, sizeof txv_tab);
}
// (debug) NX_TEXEL_CHECK=1: the vertex stages' texel buffers (Unreal's bone matrices, per-object data) hashed when a
// draw reads them, and again at the next present - a change means the CPU wrote them after the frame was translated
// (logged, the first 40): what the GPU read in place then was another frame's data
static bool writes_to_hit(uint64_t addr, uint64_t size, const char *what, uint64_t code);
static uint64_t g_wt_addr, g_wt_size;  // (NX_TEXEL_WATCH: the range writes_to_hit watches, once found)
static bool g_texel_cs_active;          // (NX_TEXEL_CS's program is being dispatched: its inputs are the ones watched)
static struct { uint64_t addr, size, frame; uint8_t *copy; } tchk[512];
static int ntchk;
static void texel_check_note(uint64_t addr, uint64_t size) {
    static int on = -1;
    if (on < 0) on = getenv("NX_TEXEL_CHECK") != NULL;
    static long from = -1;  // (NX_TEXEL_CHECK_FROM: nothing copied before that frame - the game runs at its speed till then)
    if (from < 0) from = getenv("NX_TEXEL_CHECK_FROM") ? atol(getenv("NX_TEXEL_CHECK_FROM")) : 0;
    if (!on || (long)renderer_present_count() + 1 < from || ntchk >= 512 || !os_readable(addr, size)) return;
    for (int i = 0; i < ntchk; i++) if (tchk[i].addr == addr && tchk[i].size == size) return;
    {   // (NX_TEXEL_WTRAP=<bytes>[,<bytes>...]: buffers of those sizes made read-only until their next CPU write, each frame
        // they are read - os_wtrap_arm logs who writes them after the frame was translated)
        static uint64_t wsz[8];
        static int nwsz = -1;
        if (nwsz < 0) {
            nwsz = 0;
            for (const char *p = getenv("NX_TEXEL_WTRAP"); p && *p && nwsz < 8; p = strchr(p, ',') ? strchr(p, ',') + 1 : NULL)
                wsz[nwsz++] = strtoull(p, NULL, 10);
        }
        for (int i = 0; i < nwsz; i++)
            if (size == wsz[i]) {
                char what[48];
                snprintf(what, sizeof what, "buffer texture of %llu B", (unsigned long long)size);
                static int nread;  // (the read, then the next write: a read with no write since the last one is stale)
                extern Cpu *kernel_current_cpu(void);
                Cpu *gc = kernel_current_cpu();
                const float *fl = (const float *)GP(addr);
                if (nread++ < (getenv("NX_WTRAP_MAX") ? atol(getenv("NX_WTRAP_MAX")) : 80))
                    LOG("[wtrap] frame %llu: read %llx (%s) translating on guest TLR %llx: hash %016llx, %g %g %g %g | %g %g %g %g\n",
                        (unsigned long long)renderer_present_count(), (unsigned long long)addr, what,
                        (unsigned long long)(gc ? gc->tpidrro : 0), (unsigned long long)nx_hash(0, fl, size), fl[0], fl[1], fl[2],
                        fl[3], fl[12], fl[13], fl[14], fl[15]);
                os_wtrap_arm(addr, size, what);
            }
    }
    static long watch = -2;  // (NX_TEXEL_WATCH=<bytes>: the first such buffer of that size gets a write watchpoint, +0x100)
    if (watch == -2) watch = getenv("NX_TEXEL_WATCH") ? atol(getenv("NX_TEXEL_WATCH")) : -1;
    if (watch > 0 && (long)size == watch && (!getenv("NX_TEXEL_CS") || g_texel_cs_active)) {
        extern void os_watch_arm(uint64_t addr);
        watch = -1;
        LOG("[texel] frame %llu: watching buffer texture %llx + %llu at +0x100\n", (unsigned long long)renderer_present_count(),
            (unsigned long long)addr, (unsigned long long)size);
        g_wt_addr = addr, g_wt_size = size;
        os_watch_arm(addr + 0x100);
    }
    uint8_t *cp = malloc(size);
    if (!cp) return;
    memcpy(cp, (const void *)GP(addr), size);
    tchk[ntchk++] = (typeof(tchk[0])){addr, size, renderer_present_count(), cp};
}
void vk_texel_check_present(void) {  // (device.c: at each present) which bytes changed since the draw read them
    static int n;
    static long from = -1, max = 40;  // (NX_TEXEL_CHECK_FROM=<frame>[:<count>]: the logged changes start there)
    if (from < 0) {
        const char *e = getenv("NX_TEXEL_CHECK_FROM");
        from = e ? atol(e) : 0;
        if (e && strchr(e, ':')) max = atol(strchr(e, ':') + 1);
    }
    if ((long)renderer_present_count() < from) n = 0;
    for (int i = 0; i < ntchk; i++) {
        const uint8_t *now = (const uint8_t *)GP(tchk[i].addr), *was = tchk[i].copy;
        uint64_t lo = 0, hi = tchk[i].size, nb = 0;
        while (lo < hi && now[lo] == was[lo]) lo++;
        while (hi > lo && now[hi - 1] == was[hi - 1]) hi--;
        for (uint64_t k = lo; k < hi; k++) nb += now[k] != was[k];
        if (nb && (long)renderer_present_count() >= from && n++ < max)
            LOG("[texel] frame %llu: buffer texture %llx + %llu read by frame %llu changed after its translation: bytes %llu..%llu "
                "(%llu differ)\n", (unsigned long long)renderer_present_count(), (unsigned long long)tchk[i].addr,
                (unsigned long long)tchk[i].size, (unsigned long long)tchk[i].frame, (unsigned long long)lo, (unsigned long long)hi,
                (unsigned long long)nb);
        free(tchk[i].copy);
    }
    ntchk = 0;
}
static VkBufferView texel_view(Cbufs *c, const NxTexture *t) {
    bool storage = t->is_image;
    uint32_t id = tex_packed_id(c, t, 0), tic = id & 0xFFFFF;
    NvnTexture *x = id && st.tpool && tic < (uint32_t)st.tpool->count ? ((NvnTexEntry *)st.tpool->entries)[tic].tex : NULL;
    const FormatInfo *fi = x ? nvn_format_info(x->format) : NULL;
    VkFormat vf = x ? vk_format(x->format) : VK_FORMAT_UNDEFINED;
    if (!x || x->target != 10 || !fi || !fi->bpb || vf == VK_FORMAT_UNDEFINED) {
        static int nlog;  // (why a texel buffer reads zero: its handle, what it names)
        if (nlog++ < 12)
            LOG("[vk] texel buffer: handle %08x (cbuf %u +%#x, type %u) -> %s target %u fmt %#x addr %llx\n", id, t->cbuf,
                t->offset * 4u, t->handle_type, x ? "texture" : "nothing", x ? x->target : 0, x ? x->format : 0,
                x ? (unsigned long long)x->addr : 0ull);
        return dummy_texel_view(storage);
    }
    {   // (debug) NX_CHECK_TEXREG=1: the buffer texture's address now is not the one it had when its slot was registered
        static int chk = -1, nlog;
        if (chk < 0) chk = getenv("NX_CHECK_TEXREG") != NULL;
        extern uint64_t g_texreg_addr[1 << 20];
        if (chk && tic < (1u << 20) && g_texreg_addr[tic] != x->addr && nlog++ < 200)
            LOG("[texreg] frame %llu: buffer texture slot %u (%ux1 fmt %#x) at %llx, registered at %llx\n",
                (unsigned long long)renderer_present_count(), tic, x->width, x->format, (unsigned long long)x->addr,
                (unsigned long long)g_texreg_addr[tic]);
    }
    uint64_t n = x->width < g_vk.props.limits.maxTexelBufferElements ? x->width : g_vk.props.limits.maxTexelBufferElements;
    uint64_t size = n * fi->bpb, o = x->addr - HEAP_BASE;
    VkBuffer buf;
    VkDeviceSize off;
    VkDescriptorBufferInfo am;
    if (!size) return dummy_texel_view(storage);
    {   // (debug) NX_ZERO_TEXEL=<texels>[,<texels>...]: buffer textures that wide read zero (what a draw gets from them)
        static uint32_t zw[8];
        static int nzw = -1;
        if (nzw < 0) {
            nzw = 0;
            for (const char *p = getenv("NX_ZERO_TEXEL"); p && *p && nzw < 8; p = strchr(p, ',') ? strchr(p, ',') + 1 : NULL)
                zw[nzw++] = (uint32_t)strtoul(p, NULL, 10);
        }
        for (int i = 0; i < nzw; i++)
            if (x->width == zw[i] && !storage) return dummy_texel_view(false);
    }
    FC_MEM(x->addr, size > (64ull << 20) ? 64ull << 20 : size);  // (the frame capture: read in place, so not copied anywhere)
    if (c && (c->stage == 0 || c->stage == 5) && !storage) texel_check_note(x->addr, size);
    if (storage) writes_to_hit(x->addr, size, c && c->stage == 5 ? "compute image buffer" : "image buffer",
                               c && c->stage == 5 && st.program ? st.program->stages[5].code_addr : 0);
    if (x->addr < HEAP_BASE || o >= HEAP_MAX) {  // (the alias region: Unreal's GPU memory pools - Pikmin 4's every one)
        if (!amem_reach(x->addr, size, &am) && !amem_chunk_reach(x->addr, size, &am)) {
            static int nlog;
            if (nlog++ < 8) LOG("[vk] buffer texture at %llx + %llu: out of the GPU's reach, reads zero\n",
                                (unsigned long long)x->addr, (unsigned long long)size);
            return dummy_texel_view(storage);
        }
        buf = am.buffer;
        off = am.offset;
    } else if (!gmem_ensure(o, o + size)) {
        return dummy_texel_view(storage);
    } else if (gmem_chunked) {
        if (o >> GCHUNK_SHIFT != (o + size - 1) >> GCHUNK_SHIFT || !gch[o >> GCHUNK_SHIFT].buf) return dummy_texel_view(storage);
        buf = gch[o >> GCHUNK_SHIFT].buf;
        off = o & (GCHUNK - 1);
    } else {
        buf = gmem_buf;
        off = o;
    }
    if (off % g_vk.props.limits.minTexelBufferOffsetAlignment) {
        static int nlog;
        if (nlog++ < 8) LOG("[vk] buffer texture at %llx: offset not aligned for a texel buffer view, reads zero\n",
                            (unsigned long long)x->addr);
        return dummy_texel_view(storage);
    }
    uint64_t h = ((uint64_t)(uintptr_t)buf * 0x9E3779B97F4A7C15ull) ^ off * 31 ^ size * 131 ^ (uint64_t)vf;
    uint64_t seq = vk_pending_seq();
    int victim = -1;
    for (int p = 0; p < 16; p++) {
        int s = (int)((h + (uint64_t)p) & (TXV_TAB - 1));
        if (txv_tab[s].view && txv_tab[s].buf == buf && txv_tab[s].off == off && txv_tab[s].size == size && txv_tab[s].fmt == vf) {
            txv_tab[s].used = seq;
            return txv_tab[s].view;
        }
        if (!txv_tab[s].view) { victim = s; break; }
        if (victim < 0 || txv_tab[s].used < txv_tab[victim].used) victim = s;
    }
    if (txv_tab[victim].view) {  // (the neighbourhood full: its least recently used view goes)
        vk_defer_buffer_view(txv_tab[victim].view);
        txv_tab[victim].view = VK_NULL_HANDLE;
        static uint64_t nevict;
        nevict++;
        if (!(nevict & (nevict - 1)))  // (1, 2, 4, 8 ...)
            LOG("[vk] texel buffer views: %llu given up for newer ones\n", (unsigned long long)nevict);
    }
    VkBufferViewCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO, .buffer = buf, .format = vf,
                                 .offset = off, .range = size};
    if (vkCreateBufferView(g_vk.dev, &ci, NULL, &txv_tab[victim].view) != VK_SUCCESS) {
        txv_tab[victim].view = VK_NULL_HANDLE;
        return dummy_texel_view(storage);
    }
    txv_tab[victim].buf = buf, txv_tab[victim].off = off, txv_tab[victim].size = size, txv_tab[victim].fmt = vf;
    txv_tab[victim].used = seq;
    return txv_tab[victim].view;
}

// ---- Ryujinx's support buffer (set 0, binding 0, std140: Ryujinx.Graphics.Shader SupportBuffer), then nxnative's
// fields (third_party/ryujinx patches, see its README). render_scale: [0] FragCoord's (render target scale), then the
// fragment stage's textures from [1] and the vertex stage's after frag_scale_count of them (texelFetch / textureSize
// of scaled textures). nx_frag: FragCoord.xy = (gl_FragCoord.xy - zw) / xy (render scale plus the widescreen box);
// nx_mirror: x = mirror mode's composite width (FragCoord.x mirrored, 0 off), y = clip x factor (-1 mirrored);
// nx_tint: the per-draw tint of colour target 0 (two vec4, as the old translator's ltint).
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

static float g_mirror_w;  // mirror mode's composite: its render target width (0 otherwise)

static VkDescriptorBufferInfo support_info(const NxStage *vi, const NxStage *fi, const float frag[4], const float tint[8]) {
    SupportBuf b;
    memset(&b, 0, sizeof b);
    int nf = fi ? (fi->ntex < 64 ? fi->ntex : 64) : 0, nv = vi ? (vi->ntex < 64 ? vi->ntex : 64) : 0;
    for (int i = 0; i < 73; i++) b.render_scale[i][0] = 1;
    float sx = frag ? frag[0] : 1;
    b.render_scale[0][0] = 1;  // (FragCoord: nx_frag, below)
    for (int i = 0; i < nf && 1 + i < 73; i++) b.render_scale[1 + i][0] = tex_sc[1][i][0];
    for (int i = 0; i < nv && 1 + nf + i < 73; i++) b.render_scale[1 + nf + i][0] = tex_sc[0][i][0];
    b.frag_scale_count[0] = nf;
    b.viewport_size[0] = (float)pass_w; b.viewport_size[1] = (float)pass_h; b.viewport_size[2] = 1;
    b.viewport_inverse[0] = pass_w ? 2.0f / pass_w : 0; b.viewport_inverse[1] = pass_h ? 2.0f / pass_h : 0;
    b.nx_frag[0] = sx; b.nx_frag[1] = frag ? frag[1] : 1; b.nx_frag[2] = frag ? frag[2] : 0; b.nx_frag[3] = frag ? frag[3] : 0;
    b.nx_mirror[0] = g_mirror_w;
    b.nx_mirror[1] = g_mirror_w ? -1.0f : 1.0f;  // (clip x factor: the translated vertex stage multiplies by it)
    if (tint) memcpy(b.nx_tint, tint, sizeof b.nx_tint);
    return ubo_span(UPK(UPK_SUP, copy_dedupe(DEDUPE_SUPPORT, &b, sizeof b, 256)), sizeof b);
}

// The descriptor set `set` of a program: the support buffer (set 0), then stage si's constant buffers, storage
// buffers and textures. pre_ii: si's textures already resolved (stage_textures), or NULL; pre_sb: its storage
// buffers already placed (compute), or NULL. out: the writes are not made but put there with their infos, for the
// recorder (stage_sets; their number in out_n).
// (a null handle in a write crashes NVIDIA's driver: Mario Kart World, once in 25000 frames, in a dispatch's set)
static void writes_check(VkWriteDescriptorSet *w, int n, VkDescriptorBufferInfo *bi, VkDescriptorImageInfo *ii, int nii, VkBufferView *bv, int stage) {
    for (int i = 0; i < n; i++) {
        const char *bad = NULL;
        if (w[i].pBufferInfo && !w[i].pBufferInfo->buffer) {
            bad = "buffer";
            if (w[i].pBufferInfo >= bi && w[i].pBufferInfo < bi + MAX_BIND)
                bi[w[i].pBufferInfo - bi] = sbuf_span(0, 0);
        } else if (w[i].pTexelBufferView && !*w[i].pTexelBufferView) {
            bad = "texel view";
            bv[w[i].pTexelBufferView - bv] = dummy_texel_view(w[i].descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER);
        } else if (w[i].pImageInfo) {
            VkDescriptorImageInfo *q = &ii[w[i].pImageInfo - ii];
            for (uint32_t e = 0; e < w[i].descriptorCount; e++) {
                bool sampler = w[i].descriptorType == VK_DESCRIPTOR_TYPE_SAMPLER || w[i].descriptorType == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                bool view = w[i].descriptorType != VK_DESCRIPTOR_TYPE_SAMPLER;
                if (view && !q[e].imageView) { bad = "image view"; q[e].imageView = vk_dummy_view(TEXTYPE_2D); }
                if (sampler && !q[e].sampler) { bad = "sampler"; q[e].sampler = vk_default_sampler(true); }
            }
        }
        if (bad) {
            static int nlog;
            if (nlog++ < 16) LOG("[vk] descriptor write without a %s: stage %d binding %u type %d\n", bad, stage, w[i].dstBinding, w[i].descriptorType);
            redline("descriptor write without a handle", "%s stage %d binding %u", bad, stage, w[i].dstBinding);
        }
    }
    (void)nii;
}
static VkDescriptorSet stage_set(Prog *p, uint32_t set, const NxStage *si, Cbufs *c, const VkDescriptorBufferInfo *support,
                                 const VkDescriptorImageInfo *pre_ii, const VkDescriptorBufferInfo *pre_sb, uint8_t **out,
                                 uint32_t *out_n) {
    VkDescriptorSet ds = VK_NULL_HANDLE;  // (allocated once the writes are known)
    VkWriteDescriptorSet w[MAX_BIND];
    VkDescriptorBufferInfo bi[MAX_BIND];
    static _Thread_local VkDescriptorImageInfo ii[512];
    VkBufferView bv[MAX_BIND];
    int n = 0, nii = 0;
    if (support) {
        w[n] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = 0, .descriptorCount = 1,
                                      .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .pBufferInfo = support};
        n++;
    }
    for (int i = 0; si && i < si->ncbuf && n < MAX_BIND; i++, n++) {
        bi[n] = cbuf_info(c, si->cbuf[i].slot, si->cbuf[i].size);
        w[n] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = si->cbuf[i].binding,
                                      .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .pBufferInfo = &bi[n]};
    }
    for (int i = 0; si && i < si->nsbuf && n < MAX_BIND; i++, n++) {
        bi[n] = pre_sb ? pre_sb[i] : sbuf_info(c, &si->sbuf[i], NULL, NULL);
        w[n] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = si->sbuf[i].binding,
                                      .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &bi[n]};
    }
    for (int i = 0; si && i < si->ntex && n < MAX_BIND; i++) {
        const NxTexture *t = &si->tex[i];
        bool buffer = (t->type & 0xFF) == RYU_TEX_BUFFER;
        VkDescriptorType dt = t->is_image ? (buffer ? VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE)
                              : buffer ? VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER
                              : (t->type & 0xFF) == 0 ? VK_DESCRIPTOR_TYPE_SAMPLER
                              : t->separate ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        w[n] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = t->binding,
                                      .descriptorCount = t->array, .descriptorType = dt};
        if (buffer) {
            bv[n] = c ? texel_view(c, t) : dummy_texel_view(t->is_image);
            w[n].descriptorCount = 1;  // (arrays of texel buffers: the rest stay unwritten - not read without them wired)
            w[n].pTexelBufferView = &bv[n];
        } else {
            if (nii + t->array > 512) continue;
            for (int e = 0; e < t->array; e++) {
                float sc[2];
                uint32_t wh[2];
                g_tex_set = (int)set, g_tex_binding = (int)t->binding;  // (textures.c: a red line names them)
                if (!e && pre_ii && i < 64) ii[nii] = pre_ii[i];
                else texture_info(c, t, e, &ii[nii + e], sc, wh);
                if (t->is_image) ii[nii + e].imageView = storage_view(c, t, e);
            }
            w[n].pImageInfo = &ii[nii];
            nii += t->array;
        }
        n++;
    }
    writes_check(w, n, bi, ii, nii, bv, c ? c->stage : -1);
    if (out) {  // (stage_sets)
        *out_n = (uint32_t)n;
        *out = rq_writes_put(*out, w, n);
        return VK_NULL_HANDLE;
    }
    ds = vk_alloc_set(p->set_layout[set]);
    for (int i = 0; i < n; i++) w[i].dstSet = ds;
    if (n) vkUpdateDescriptorSets(g_vk.dev, (uint32_t)n, w, 0, NULL);
    return ds;
}

// A draw's sets first..first+n-1 (stage si[k], set first+k): written and bound - or queued for the recorder, the writes
// and their infos copied into the queue.
// pre_sb: per stage, its storage buffers already placed (gdraw_map), or NULL (the array itself may be NULL)
static void stage_sets(Prog *p, uint32_t first, uint32_t n, const NxStage *const *si, Cbufs *const *c, const VkDescriptorBufferInfo *support,
                       const VkDescriptorImageInfo *const *pre_ii, const VkDescriptorBufferInfo *const *pre_sb) {
    if (!rq_on()) {
        VkDescriptorSet ds[3];
        for (uint32_t k = 0; k < n; k++)
            ds[k] = stage_set(p, first + k, si[k], c[k], first + k == 0 ? support : NULL, pre_ii[k], pre_sb ? pre_sb[k] : NULL,
                              NULL, NULL);
        vkCmdBindDescriptorSets(vk_cmd(), VK_PIPELINE_BIND_POINT_GRAPHICS, p->layout, first, n, ds, 0, NULL);  // (always new sets)
        return;
    }
    // (put together here, not in the queue: placing a buffer may queue calls of its own)
    static _Alignas(8) uint8_t buf[3 * (MAX_BIND * (sizeof(RqWrite) + sizeof(VkDescriptorBufferInfo)) + 512 * sizeof(VkDescriptorImageInfo))];
    RqSets h = {.layout = p->layout, .first = first, .n = n};
    uint8_t *q = buf;
    for (uint32_t k = 0; k < n; k++) {
        h.sl[k] = p->set_layout[first + k];
        stage_set(p, first + k, si[k], c[k], first + k == 0 ? support : NULL, pre_ii[k], pre_sb ? pre_sb[k] : NULL, &q, &h.nw[k]);
    }
    h.bytes = (uint32_t)(q - buf);
    RqSets *e = rq_push(RQ_SETS, sizeof h + h.bytes);
    *e = h;
    memcpy(e + 1, buf, h.bytes);
    rq_commit();
}

// ================================================================== compute
typedef struct { Prog p; VkPipeline pipe; } CsProg;

static void build_compute(void *arg) {
    CsProg *cp = arg;
    VkShaderModule m = vk_module(cp->p.vi->spv, cp->p.vi->nwords);
    if (!m) { atomic_store(&cp->p.state, 2); return; }
    cp->p.layout = make_layout(&cp->p, cp->p.vi, VK_SHADER_STAGE_COMPUTE_BIT, NULL, NULL, 1);
    VkPipelineShaderStageRequiredSubgroupSizeCreateInfo sg = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO,
                                                              .requiredSubgroupSize = 32};
    VkComputePipelineCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                                      .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                .pNext = (g_vk.subgroup32 & VK_SHADER_STAGE_COMPUTE_BIT) ? &sg : NULL,
                                                .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = m, .pName = "main"},
                                      .layout = cp->p.layout};
    snprintf(os_thread_doing, sizeof os_thread_doing, "building a compute pipeline in the driver: cs %016llx",
             (unsigned long long)cp->p.np->key);
    VkResult r = vkCreateComputePipelines(g_vk.dev, vk_pcache(), 1, &ci, NULL, &cp->pipe);
    os_thread_doing[0] = 0;
    atomic_fetch_add(&stat_compiles, 1);
    atomic_store(&cp->p.state, r == VK_SUCCESS ? 1 : 2);
    if (r != VK_SUCCESS) LOG("[compute] pipeline failed: %d\n", r);
}

static struct CsEnt { uint64_t key; CsProg *cp; } g_cs_tab[1024];  // compute programs by key
static CsProg cs_missing = {.p.state = 2};

static CsProg *compute_program(NvnProgram *np) {
    NvnShaderStage *ss = &np->stages[5];
    if (!ss->code_addr) return NULL;
    const NxCode *code = nx_code(ss, STAGE_COMPUTE);
    uint64_t key = code->hash ? code->hash : 1;
    for (int i = 0; i < g_cs_n; i++) if (g_cs_tab[i].key == key) return g_cs_tab[i].cp;
    const NxProgram *pp = nx_program_find(key);
    CsProg *cp = &cs_missing;
    if (!pp) {
        uint32_t local[3], shared = nvn_cs_layout(ss, local);
        static char tex[2048];
        static NxsTex xt[64];
        int nxt = bound_textures_json(5, tex, sizeof tex, xt);
        NxMissStage cs = {code, tex, "", cbuf_use(5)};
        nx_shader_miss_cs(key, &cs, local, shared);
        // (the fallback, waited for: a skipped dispatch leaves what it computes unwritten for good)
        NxXlateReq rq = {.code = code, .stage = STAGE_COMPUTE, .tex = xt, .ntex = nxt, .local = {local[0], local[1], local[2]},
                         .shared = shared};
        pp = nx_shader_fallback(key, &rq, true);
    } else {
        // An image the pak's translation moves as raw bits (uint) whose texture has a float or normalized format: a
        // formatted store there converts on the console (Pikmin 4's volumetric lightmap bricks, copied into their
        // atlas: float bit patterns cut to a byte, every room lit by the sky). The pak was made without that fact
        // (shader_manifest.tsv has no image kinds): translated again with what is bound, and the fact logged for
        // the next pak (a miss's job)
        static char tex[2048];
        static NxsTex xt[64];
        int nxt = bound_textures_json(5, tex, sizeof tex, xt);
        bool wrong = false;
        for (int i = 0; i < pp->st[0].ntex && !wrong; i++) {
            const NxTexture *t = &pp->st[0].tex[i];
            if (!t->is_image || t->format || t->image_float || t->cbuf != 2) continue;
            for (int k = 0; k < nxt; k++)
                if (xt[k].offset == t->offset * 4u && xt[k].kind == 0 && xt[k].type != 10) wrong = true;
        }
        if (wrong) {
            uint32_t local[3], shared = nvn_cs_layout(ss, local);
            NxMissStage cs = {code, tex, "", cbuf_use(5)};
            nx_shader_miss_cs(key, &cs, local, shared);
            NxXlateReq rq = {.code = code, .stage = STAGE_COMPUTE, .tex = xt, .ntex = nxt, .local = {local[0], local[1], local[2]},
                             .shared = shared};
            const NxProgram *re = nx_shader_retranslate(key, &rq);
            LOG("[shader] cs %016llx: an image moved as raw bits has a float format bound: translated again (%s)\n",
                (unsigned long long)key, re ? "done" : "failed: the pak's kept");
            if (re) pp = re;
        }
    }
    if (pp) {
        cp = calloc(1, sizeof *cp);
        cp->p.np = pp;
        cp->p.vi = &pp->st[0];
        run_job(build_compute, cp);
    }
    if (g_cs_n < 1024) { g_cs_tab[g_cs_n].key = key; g_cs_tab[g_cs_n].cp = cp; g_cs_n++; }
    return cp;
}

// (debug) NX_LOG_WRITES_TO=<addr hex>:<bytes>: each command that may write that range - buffer copies, compute
// storage buffers and image buffers - logged with the frame (the first 60): who writes memory the CPU doesn't
static bool writes_to_hit(uint64_t addr, uint64_t size, const char *what, uint64_t code) {
    static uint64_t wa = ~0ull, ws;
    static int n;
    if (wa == ~0ull) {
        const char *e = getenv("NX_LOG_WRITES_TO");
        wa = e ? strtoull(e, NULL, 16) : 0;
        ws = e && strchr(e, ':') ? strtoull(strchr(e, ':') + 1, NULL, 10) : 0;
    }
    if (!wa && g_wt_addr) wa = g_wt_addr, ws = g_wt_size;
    if (!wa || addr >= wa + ws || addr + size <= wa) return false;
    if (n++ < 60)
        LOG("[writes] frame %llu: %s %llx + %llu (code %llx)\n", (unsigned long long)renderer_present_count(), what,
            (unsigned long long)addr, (unsigned long long)size, (unsigned long long)code);
    return true;
}
static uint64_t dispatch_ind;  // (CMD_DISPATCH_INDIRECT: the guest address of its three group counts)
static void dispatch_compute(uint32_t gx, uint32_t gy, uint32_t gz) {
    snap_reason = "compute"; snapshots_invalidate(NULL);
    if (!st.program || !gx || !gy || !gz) return;
    if (ENV("NX_LOG_CS_BINDS")) {  // (debug) each compute program's code and what is bound to compute, once a program
        static uint64_t seen[512];
        static int nseen;
        uint64_t a = st.program->stages[5].code_addr;
        int k = 0;
        while (k < nseen && seen[k] != a) k++;
        if (k == nseen && nseen < 512) {
            seen[nseen++] = a;
            char b[1024];
            int n = snprintf(b, sizeof b, "[csbind] %llx tex", (unsigned long long)a);
            for (int i = 0; i < 32; i++) if (st.tex[5][i]) n += snprintf(b + n, sizeof b - n, " %d", i);
            n += snprintf(b + n, sizeof b - n, " img");
            for (int i = 0; i < 8; i++) if (st.img[5][i]) n += snprintf(b + n, sizeof b - n, " %d", i);
            n += snprintf(b + n, sizeof b - n, " sbuf");
            for (int i = 0; i < 16; i++) if (st.sbuf[5][i].addr) n += snprintf(b + n, sizeof b - n, " %d", i);
            n += snprintf(b + n, sizeof b - n, " ubuf");
            for (int i = 0; i < 18; i++) if (st.ubuf[5][i].addr) n += snprintf(b + n, sizeof b - n, " %d", i);
            LOG("%s\n", b);
        }
    }
    {   // NX_SKIP_CS_HASHES=<hash>,<hash>...: dispatches of these programs never run, nor are they translated (Ocarina of Time's
        // movie network, emulated HMMA: 80 ms a frame, and only sharpens what its last pass can upscale alone)
        static uint64_t hs[32];
        static int nh = -1;
        if (nh < 0) {
            nh = 0;
            for (const char *e = getenv("NX_SKIP_CS_HASHES"); e && *e && nh < 32; e = strchr(e, ',') ? strchr(e, ',') + 1 : NULL)
                hs[nh++] = strtoull(e, NULL, 16);
        }
        if (nh) {
            const NvnShaderStage *ss = &st.program->stages[5];
            uint64_t h = ss->native ? nx_code(ss, STAGE_COMPUTE)->hash : 0;
            for (int i = 0; i < nh; i++) if (hs[i] == h) {
                // NX_SKIP_CS_BLIT=<hash>:<tex slot>:<image slot>: instead of that program, the texture blitted to the image -
                // what the network's last layer would have written for the pass after it to read
                static uint64_t bh[8];
                static uint32_t bt[8], bi[8];
                static int nb = -1;
                if (nb < 0) {
                    nb = 0;
                    for (const char *e = getenv("NX_SKIP_CS_BLIT"); e && *e && nb < 8; e = strchr(e, ',') ? strchr(e, ',') + 1 : NULL) {
                        unsigned long long hh = 0;
                        if (sscanf(e, "%llx:%u:%u", &hh, &bt[nb], &bi[nb]) == 3) bh[nb++] = hh;
                    }
                }
                int bk = 0;
                while (bk < nb && bh[bk] != h) bk++;
                if (bk < nb && st.tpool) {
                    uint32_t ts = (uint32_t)st.tex[5][bt[bk]] & 0xFFFFF, is = (uint32_t)st.img[5][bi[bk]] & 0xFFFFF;
                    NvnTexture *src = ts && ts < (uint32_t)st.tpool->count ? ((NvnTexEntry *)st.tpool->entries)[ts].tex : NULL;
                    NvnTexture *dst = is && is < (uint32_t)st.tpool->count ? ((NvnTexEntry *)st.tpool->entries)[is].tex : NULL;
                    if (src && dst) {
                        TexBackend *sb = vk_tex(src, false), *db = vk_tex(dst, true);
                        if (sb->image && db->image) {
                            vk_end_pass();
                            st.rt_dirty = true;
                            VkCommandBuffer cb = vk_cmd();
                            vk_full_barrier(cb);
                            VkImageBlit bl = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                                              .srcOffsets = {{0, 0, 0}, {(int32_t)sb->width, (int32_t)sb->height, 1}},
                                              .dstOffsets = {{0, 0, 0}, {(int32_t)db->width, (int32_t)db->height, 1}}};
                            vkCmdBlitImage(cb, sb->image, VK_IMAGE_LAYOUT_GENERAL, db->image, VK_IMAGE_LAYOUT_GENERAL, 1, &bl, VK_FILTER_LINEAR);
                            vk_full_barrier(cb);
                        }
                    }
                }
                return;
            }
        }
    }
    CsProg *cp = compute_program(st.program);
    // A dispatch isn't skipped for a program still building, it waits: a compute pass may run once and never again. Fire
    // Emblem Fortune's Weave generates its sky and fog cubes only when the environment changes, with programs first used
    // on that very frame: skipped, the Hades zone's red sky stayed last scene's blue (or black), depending on the build's timing
    if (cp && cp != &cs_missing) await_job(&cp->p.state, build_compute, cp);
    if (!cp || atomic_load(&cp->p.state) != 1) { SKIP_DRAW(); return; }
    {   // NX_SKIP_CS=<code address hex> (debug): skip that compute shader's dispatches, to see what it does
        static uint64_t skip = ~0ull;
        if (skip == ~0ull) { const char *e = getenv("NX_SKIP_CS"); skip = e ? strtoull(e, NULL, 16) : 0; }
        if (skip && st.program->stages[5].code_addr == skip) { SKIP_DRAW(); return; }
    }
    const NxStage *si = cp->p.vi;
    Cbufs cbs = {.stage = 5, .gx = gx, .gy = gy, .gz = gz};
    for (int i = 0; i < 16; i++)
        if (st.sbuf[5][i].addr && st.sbuf[5][i].size)
            writes_to_hit(st.sbuf[5][i].addr, st.sbuf[5][i].size, "compute storage buffer", st.program->stages[5].code_addr);
    {   // (NX_TEXEL_CS=<code address>: that compute program's constant buffers checked too, as texel_check_note's)
        static uint64_t cs = ~0ull;
        if (cs == ~0ull) cs = getenv("NX_TEXEL_CS") ? strtoull(getenv("NX_TEXEL_CS"), NULL, 16) : 0;
        g_texel_cs_active = cs && st.program->stages[5].code_addr == cs;
        if (cs && st.program->stages[5].code_addr == cs) {
            for (int i = 0; i < 18; i++)
                if (st.ubuf[5][i].addr && st.ubuf[5][i].size) texel_check_note(st.ubuf[5][i].addr, st.ubuf[5][i].size);
            for (int i = 0; i < 16; i++)
                if (st.sbuf[5][i].addr && st.sbuf[5][i].size && st.sbuf[5][i].size <= (16u << 20))
                    texel_check_note(st.sbuf[5][i].addr, st.sbuf[5][i].size);
            static int nl;
            if (nl++ < 3) {
                LOG("[texel] cs %llx: groups %u %u %u\n", (unsigned long long)cs, gx, gy, gz);
                for (int i = 0; i < 18; i++)
                    if (st.ubuf[5][i].addr) LOG("[texel]   ubuf %d: %llx + %llu\n", i, (unsigned long long)st.ubuf[5][i].addr,
                                                (unsigned long long)st.ubuf[5][i].size);
                for (int i = 0; i < 16; i++)
                    if (st.sbuf[5][i].addr) LOG("[texel]   sbuf %d: %llx + %llu\n", i, (unsigned long long)st.sbuf[5][i].addr,
                                                (unsigned long long)st.sbuf[5][i].size);
            }
        }
    }
    uint64_t sa[16], sz[16];
    bool wr[16];
    VkDescriptorBufferInfo sb[16];
    for (int i = 0; i < si->nsbuf; i++) {
        sb[i] = sbuf_info(&cbs, &si->sbuf[i], &sa[i], &sz[i]);
        wr[i] = si->sbuf[i].write;
        writes_to_hit(sa[i], sz[i], wr[i] ? "compute sbuf (writes)" : "compute sbuf (reads)", nx_code(&st.program->stages[5], STAGE_COMPUTE)->hash);
    }
    if (si->nsbuf && ENV("NX_LOG_CS_SBUF")) {  // (debug) the storage buffers of dispatches
        static uint64_t seen_cs[16];
        static int seen_n[16];
        int k = 0;
        while (k < 15 && seen_cs[k] && seen_cs[k] != st.program->stages[5].code_addr) k++;
        seen_cs[k] = st.program->stages[5].code_addr;
        if (seen_n[k]++ < 24) {
            LOG("[cs] %llx %ux%ux%u:", (unsigned long long)st.program->stages[5].code_addr, gx, gy, gz);
            for (int i = 0; i < si->nsbuf; i++) LOG(" sb%d %llx+%llx%s", i, (unsigned long long)sa[i], (unsigned long long)sz[i], wr[i] ? " w" : "");
            LOG("\n");
        }
    }
    extern int g_nvn_shared_storage;
    if (g_nvn_shared_storage) {
        bool stores = false;
        storage_sync_stage_textures(5, si, &stores);
    }
    vk_end_pass();
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    gp_mark(cb, "dispatch %ux%ux%u (local %ux%ux%u) cs %llx sbufs %d", gx, gy, gz, cp->p.np->local[0], cp->p.np->local[1],
            cp->p.np->local[2], (unsigned long long)st.program->stages[5].code_addr, si->nsbuf);
    dl_note("dispatch %ux%ux%u cs %llx sbufs %d", gx, gy, gz, (unsigned long long)st.program->stages[5].code_addr, si->nsbuf);
    dl_cp(cb);
    nfeedback = 0;
    if (ct_on()) {
        LOG("[ct] dispatch cs %llx %ux%ux%u | tex", (unsigned long long)st.program->stages[5].code_addr, gx, gy, gz);
        for (int i = 0; i < si->ntex; i++) {
            NvnTexture *t = shader_texture_object(5, &si->tex[i]);
            if (t) LOG(" %s%p/%#x", si->tex[i].is_image ? "I:" : "", (void *)t, t->format);
        }
        LOG("\n");
    }
    {
        const char *e = ENV("NX_VK_GMEM_FAST_CS");
        char key[17];
        snprintf(key, sizeof key, "%016llx", (unsigned long long)nx_code(&st.program->stages[5], STAGE_COMPUTE)->hash);
        gfast_always = e && strstr(e, key);
    }
    gfast_skip = 0;
    for (int i = 0; i < si->nsbuf; i++)
        if ((!si->sbuf[i].cb_slot && si->sbuf[i].cb_offset == 0x7f0 / 4 && !wr[i]) || gonly_has(sa[i], sz[i])) gfast_skip |= 1u << i;
    bool fast = gfast_map(cb, sa, sz, wr, si->nsbuf, sb);
    VkDescriptorImageInfo ii[64];
    stage_textures(&cbs, si, ii);
    VkDescriptorBufferInfo sup = support_info(si, NULL, NULL, NULL);
    VkDescriptorSet ds = stage_set(&cp->p, 0, si, &cbs, &sup, ii, sb, NULL, NULL);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, cp->pipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, cp->p.layout, 0, 1, &ds, 0, NULL);
    VkBuffer ibuf;
    VkDeviceSize ioff;
    if (dispatch_ind && guest_mem(dispatch_ind, 12, &ibuf, &ioff, false)) vkCmdDispatchIndirect(cb, ibuf, ioff);
    else vkCmdDispatch(cb, gx, gy, gz);
    g_texel_cs_active = false;
    if (fast) gfast_finish(cb);
    if (si->uses_gmem_store) vc_mark_sbufs(5);
    stat_dispatches++;
    {   // NX_CS_SAVE_AFTER=<code address hex> (debug): that program's bound image 0 once its dispatch has run, as
        // cs_after_<address>_<n>.raw (the first 4 dispatches)
        {   // NX_LOG_CS_IMG=<first frame>: from then, 600 frames of each dispatch's image 0 (texture id) - who writes what
            static long from = -2;
            if (from == -2) from = getenv("NX_LOG_CS_IMG") ? atol(getenv("NX_LOG_CS_IMG")) : -1;
            long f = (long)renderer_present_count();
            if (from >= 0 && f >= from && f < from + 600)
                LOG("[csimg] frame %ld cs %llx img0 tic %u img1 tic %u\n", f, (unsigned long long)st.program->stages[5].code_addr,
                    (unsigned)(st.img[5][0] & 0xFFFFF), (unsigned)(st.img[5][1] & 0xFFFFF));
        }
        // NX_CS_SAVE_FRAME=<frame>: in that frame, every program's image 0 after its dispatch (cs_frame_<address>.raw)
        static uint64_t want = ~0ull;
        static long at_frame = -2;
        static int n;
        if (want == ~0ull) want = getenv("NX_CS_SAVE_AFTER") ? strtoull(getenv("NX_CS_SAVE_AFTER"), NULL, 16) : 0;
        if (at_frame == -2) at_frame = getenv("NX_CS_SAVE_FRAME") ? atol(getenv("NX_CS_SAVE_FRAME")) : -1;
        bool in_frame = at_frame >= 0 && (long)renderer_present_count() == at_frame;
        uint64_t h = st.img[5][0];
        uint32_t tic = h & 0xFFFFF;
        static long after_from = -2;  // NX_CS_SAVE_AFTER_FROM=<frame>: NX_CS_SAVE_AFTER's 4 dispatches from that frame on
        if (after_from == -2) after_from = getenv("NX_CS_SAVE_AFTER_FROM") ? atol(getenv("NX_CS_SAVE_AFTER_FROM")) : 0;
        // (want: the program's address, or its key in the pak - addresses change from run to run)
        bool is_want = want && (st.program->stages[5].code_addr == want || nx_code(&st.program->stages[5], STAGE_COMPUTE)->hash == want);
        if (((is_want && n < 4 && (long)renderer_present_count() >= after_from) || in_frame) &&
            h && st.tpool &&
            tic < (uint32_t)st.tpool->count && ((NvnTexEntry *)st.tpool->entries)[tic].tex) {
            void vk_save_texture_bytes(TexBackend *, const char *);
            char path[96];
            if (in_frame) snprintf(path, sizeof path, "cs_frame_%llx.raw", (unsigned long long)st.program->stages[5].code_addr);
            else snprintf(path, sizeof path, "cs_after_%llx_%d.raw", (unsigned long long)want, n++);
            vk_save_texture_bytes(vk_tex(((NvnTexEntry *)st.tpool->entries)[tic].tex, false), path);
        }
    }
}

// ================================================================== draws
static void debug_draw(Prog *pr, CmdRec *r, bool indexed);
static void vk_log_image_contents(NvnTexture *t, const char *what);

// Quads / fans / polygons as a 32-bit triangle index list.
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

static bool topology(uint32_t mode, VkPrimitiveTopology *t, uint8_t *cls) {
    switch (mode) {
    case 0: *t = VK_PRIMITIVE_TOPOLOGY_POINT_LIST; *cls = 0; return true;
    case 1: *t = VK_PRIMITIVE_TOPOLOGY_LINE_LIST; *cls = 1; return true;
    case 3: *t = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP; *cls = 1; return true;
    case 4: *t = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; *cls = 2; return true;
    case 5: *t = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP; *cls = 2; return true;
    default: *t = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; *cls = 2; return false;
    }
}

// (debug frame, NX_DEBUG_POS=1) an indexed draw's attribute 0 over the vertices it uses: the extent, and the
// vertices farthest from the median (stray vertices drawn as spikes)
static float half_to_float(uint16_t h) {
    uint32_t s = (h & 0x8000u) << 16, e = (h >> 10) & 0x1F, m = h & 0x3FF, b;
    if (!e) { float f = m * 5.9604644775390625e-8f; return s ? -f : f; }
    b = e == 31 ? s | 0x7F800000u | m << 13 : s | (e + 112) << 23 | m << 13;
    float f;
    memcpy(&f, &b, 4);
    return f;
}
static int cmp_float(const void *a, const void *b) { float x = *(const float *)a, y = *(const float *)b; return x < y ? -1 : x > y; }
static void debug_positions(CmdRec *r) {
    uint32_t a = st.nattrib ? st.attrib[0] : 0, fmt = a & 0xFF, stream = (a >> 8) & 0x1F, off = a >> 13;
    VkFormat vf = vertex_format(fmt);
    int comps = vf == VK_FORMAT_R32G32B32_SFLOAT || vf == VK_FORMAT_R32G32B32A32_SFLOAT ? 32
              : vf == VK_FORMAT_R16G16B16A16_SFLOAT ? 16 : 0;
    if (stream >= 16 || !st.vbuf[stream].addr || !comps) { LOG("[pos]   attr0 fmt %#x (vk %d): not decoded\n", fmt, vf); return; }
    uint32_t stride = st.stream[stream][0], type = (uint32_t)r->x[1], count = (uint32_t)r->x[2];
    uint64_t ib = r->x[3], base = st.vbuf[stream].addr + off, vsize = st.vbuf[stream].size;
    int64_t bv = (int64_t)r->x[4];
    float *p = malloc(count * 3 * sizeof(float)), *sorted = malloc(count * sizeof(float));
    uint32_t *ids = malloc(count * sizeof(uint32_t));
    uint32_t n = 0;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t id = type == 0 ? LD8(ib + i) : type == 1 ? LD16(ib + 2 * i) : LD32(ib + 4 * i);
        uint64_t at = (uint64_t)((int64_t)id + bv) * stride;
        if (at + 12 > vsize) continue;
        for (int k = 0; k < 3; k++)
            p[n * 3 + k] = comps == 32 ? *(const float *)GP(base + at + 4 * k) : half_to_float(LD16(base + at + 2 * k));
        ids[n++] = id;
    }
    float med[3];
    for (int k = 0; k < 3; k++) {
        for (uint32_t i = 0; i < n; i++) sorted[i] = p[i * 3 + k];
        qsort(sorted, n, sizeof(float), cmp_float);
        med[k] = n ? sorted[n / 2] : 0;
    }
    float dist[5] = {0};
    uint32_t dist_i[5] = {0};
    for (uint32_t i = 0; i < n; i++) {
        float dx = p[i * 3] - med[0], dy = p[i * 3 + 1] - med[1], dz = p[i * 3 + 2] - med[2];
        float d = dx * dx + dy * dy + dz * dz;
        if (d != d) d = 1e30f;  // (NaN: farthest)
        for (int j = 0; j < 5; j++)
            if (d > dist[j]) {
                memmove(dist + j + 1, dist + j, (4 - j) * sizeof *dist);
                memmove(dist_i + j + 1, dist_i + j, (4 - j) * sizeof *dist_i);
                dist[j] = d; dist_i[j] = i;
                break;
            }
    }
    LOG("[pos]   attributes:");
    for (int i = 0; i < st.nattrib; i++) {
        uint32_t ai = st.attrib[i];
        if (ai & 0xFF) LOG(" a%d fmt %#x (vk %d) stream %u off %u;", i, ai & 0xFF, vertex_format(ai & 0xFF), (ai >> 8) & 0x1F, ai >> 13);
    }
    LOG(" streams:");
    for (int s = 0; s < st.nstream; s++) if (st.vbuf[s].addr) LOG(" %d stride %u size %llu;", s, st.stream[s][0], (unsigned long long)st.vbuf[s].size);
    LOG("\n");
    LOG("[pos]   attr0 fmt %#x stride %u, %u indices (type %u, base vertex %lld), median %.3f %.3f %.3f; farthest:", fmt, stride,
        n, type, (long long)bv, med[0], med[1], med[2]);
    for (int j = 0; j < 5 && j < (int)n; j++)
        LOG(" #%u (%.3f %.3f %.3f) d %.3g", ids[dist_i[j]], p[dist_i[j] * 3], p[dist_i[j] * 3 + 1], p[dist_i[j] * 3 + 2], sqrtf(dist[j]));
    LOG("\n");
    // NX_DEBUG_SKIN=1: 3-bone skinning (indices: attribute 3, RGBA8 uint; weights: attribute 2, RGBA8 unorm; 3x4
    // matrices at hardware c[6] = uniform buffer 3, 48 bytes each), done here for every vertex: the farthest results
    if (ENV("NX_DEBUG_SKIN") && st.nattrib > 3 && st.ubuf[0][3].addr) {
        uint32_t ia = st.attrib[3], wa = st.attrib[2];
        uint64_t cb = st.ubuf[0][3].addr, cbsz = st.ubuf[0][3].size;
        uint64_t vb = st.vbuf[stream].addr;
        float best[4] = {0};
        uint32_t best_id[4] = {0};
        for (uint32_t i = 0; i < count; i++) {
            uint32_t id = type == 0 ? LD8(ib + i) : type == 1 ? LD16(ib + 2 * i) : LD32(ib + 4 * i);
            uint64_t v = vb + (uint64_t)((int64_t)id + bv) * stride;
            float x = *(const float *)GP(v + off), y = *(const float *)GP(v + off + 4), z = *(const float *)GP(v + off + 8);
            float o[3] = {0};
            for (int k = 0; k < 3; k++) {
                uint32_t bone = LD8(v + (ia >> 13) + k);
                float w = LD8(v + (wa >> 13) + k) / 255.0f;
                const float *m = (const float *)GP(cb + bone * 48ull);
                for (int r = 0; r < 3; r++) o[r] += w * (m[r * 4] * x + m[r * 4 + 1] * y + m[r * 4 + 2] * z + m[r * 4 + 3]);
            }
            static float ref[3];  // (distances are to the first vertex's result)
            if (i == 0) memcpy(ref, o, sizeof ref);
            float d = (o[0] - ref[0]) * (o[0] - ref[0]) + (o[1] - ref[1]) * (o[1] - ref[1]) + (o[2] - ref[2]) * (o[2] - ref[2]);
            for (int j = 0; j < 4; j++)
                if (d > best[j]) {
                    memmove(best + j + 1, best + j, (3 - j) * sizeof *best);
                    memmove(best_id + j + 1, best_id + j, (3 - j) * sizeof *best_id);
                    best[j] = d; best_id[j] = id;
                    break;
                }
        }
        LOG("[skin]  cb6 size %llu (%llu bones); farthest from vertex 0 after skinning:\n", (unsigned long long)cbsz,
            (unsigned long long)(cbsz / 48));
        for (int j = 0; j < 4; j++) {
            uint64_t v = vb + (uint64_t)((int64_t)best_id[j] + bv) * stride;
            LOG("[skin]    #%u d %.1f: bones %u %u %u %u weights %u %u %u %u\n", best_id[j], sqrtf(best[j]),
                LD8(v + (ia >> 13)), LD8(v + (ia >> 13) + 1), LD8(v + (ia >> 13) + 2), LD8(v + (ia >> 13) + 3),
                LD8(v + (wa >> 13)), LD8(v + (wa >> 13) + 1), LD8(v + (wa >> 13) + 2), LD8(v + (wa >> 13) + 3));
        }
    }
    // NX_DEBUG_BONES=<attr>: single-bone skinning as the cap shader does it (bone index in that attribute, a 3x4
    // row-major matrix at cb6 + index * 48): the bones the draw uses, and where each moves the vertices
    const char *ba = ENV("NX_DEBUG_BONES");
    if (ba && st.ubuf[0][3].addr) {  // (hardware c[6] = uniform buffer 3)
        int bi = atoi(ba);
        uint32_t b = bi < st.nattrib ? st.attrib[bi] : 0, bfmt = b & 0xFF, bstream = (b >> 8) & 0x1F, boff = b >> 13;
        uint64_t cb = st.ubuf[0][3].addr, cbsz = st.ubuf[0][3].size;
        LOG("[pos]   bones: attr%d fmt %#x (vk %d) stream %u off %u; cb6 %llx size %llu\n", bi, bfmt, vertex_format(bfmt), bstream,
            boff, (unsigned long long)cb, (unsigned long long)cbsz);
        uint8_t seen[256] = {0};
        for (uint32_t i = 0; i < count; i++) {
            uint32_t id = type == 0 ? LD8(ib + i) : type == 1 ? LD16(ib + 2 * i) : LD32(ib + 4 * i);
            uint32_t bone = LD8(st.vbuf[bstream].addr + (uint64_t)id * st.stream[bstream][0] + boff);
            if (seen[bone]) continue;
            seen[bone] = 1;
            const float *m = (const float *)GP(cb + bone * 48ull);
            bool inside = bone * 48ull + 48 <= cbsz;
            uint64_t at = (uint64_t)((int64_t)id + bv) * stride;
            float x = *(const float *)GP(base + at), y = *(const float *)GP(base + at + 4), z = *(const float *)GP(base + at + 8);
            LOG("[pos]     bone %3u%s: vertex #%u -> (%.2f %.2f %.2f) | m %.3f %.3f %.3f %.2f / %.3f %.3f %.3f %.2f / %.3f %.3f %.3f %.2f\n",
                bone, inside ? "" : " (beyond the bound size)", id, m[0] * x + m[1] * y + m[2] * z + m[3],
                m[4] * x + m[5] * y + m[6] * z + m[7], m[8] * x + m[9] * y + m[10] * z + m[11], m[0], m[1], m[2], m[3], m[4], m[5],
                m[6], m[7], m[8], m[9], m[10], m[11]);
        }
    }
    free(p); free(sorted); free(ids);
}

// ================================================================== the frame's tables (../capture.h)
// For F10's capture and `nx.py frame`: draws.tsv, a row per draw (drawn or skipped and why, program, state, textures);
// passes.tsv, a row per pass; passes/pass_<n>_c<i>.bmp, each colour target as its pass left it; --dump <draw>:
// draw_<n>/ with that draw's inputs (buffers, textures, the targets before and after). The same columns as Metal's.
static Prog *fc_cur_prog;
static PipeKey fc_cur_key;
static bool fc_have_key;
void vk_save_texture_raw(TexBackend *b, const char *path);
static uint32_t raw_view_layer;
// (a 3D image made a render target is 2D-array compatible: its slices are its layers here)
static uint32_t raw_layers(const TexBackend *b) {
    return b->base_type == VK_IMAGE_VIEW_TYPE_3D && (b->usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) ? b->depth : b->layers;
}

static void tex_name(char *o, size_t n, NvnTexture *t) {
    if (!t) { snprintf(o, n, "-"); return; }
    snprintf(o, n, "%08x:%ux%u:%#x", fc_tex_name(t), t->width, t->height, t->format);
}
static void stage_keys(uint64_t *vk, uint64_t *fk) {
    *vk = *fk = 0;
    NvnProgram *np = st.program;
    if (!np || !(np->stage_mask & 1) || (np->stage_mask & 0x18u)) return;  // (the vs / fs keys of draws.tsv; a geometry stage is not shown)
    uint8_t attr[32], fout[8];
    gfx_kinds(attr, fout);
    *vk = nx_stage_key(nx_code(&np->stages[0], STAGE_VERTEX), STAGE_VERTEX, attr);
    if (np->stage_mask & 2) *fk = nx_stage_key(nx_code(&np->stages[1], STAGE_FRAGMENT), STAGE_FRAGMENT, fout);
}
// a stage's textures as the draw binds them: b<binding>=<texture>/s<sampler>, or the bound handles without a program
static void stage_tex_list(int sg, char *o, size_t cap) {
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
}
uint64_t vk_cur_fs_key(void) {  // (textures.c: which shader a red line comes from - its key in the pak, as draws.tsv)
    uint64_t v, f;
    stage_keys(&v, &f);
    return f;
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
    static const char *cbw = (const char *)1;  // NX_LOG_VS_CB=<vertex key>:<cbuf>:<vec4>: that constant of each such draw
    if (cbw == (const char *)1) cbw = getenv("NX_LOG_VS_CB");
    if (cbw) {
        unsigned long long key = 0;
        int cb = 0, vec = 0;
        if (sscanf(cbw, "%llx:%d:%d", &key, &cb, &vec) == 3 && key == vk && cb >= 3 && cb < 21 && st.ubuf[0][cb - 3].addr &&
            (uint64_t)(vec + 1) * 16 <= st.ubuf[0][cb - 3].size) {
            const float *v = (const float *)GP(st.ubuf[0][cb - 3].addr + (uint64_t)vec * 16);
            LOG("[cb] draw %u: c%d[%d] = %g %g %g %g\n", fc_draw_no - 1, cb, vec, v[0], v[1], v[2], v[3]);
        }
    }
    fprintf(fc_draws,
            "%u\t%u\t%s\t%s\t%016llx\t%016llx\t%u\t%u\t%u\t%s\t%s\t%s\t%s\t%u/%u/%u/%u\t%u/%x/%02x\t%u/%u/%u/%u\t%x\t"
            "%g,%g,%g,%g\t%d,%d,%d,%d\t%s\t%s\n",
            fc_draw_no - 1, fc_pass_no, fc_skip_why ? "skipped" : "drawn", fc_skip_why ? fc_skip_why : "-", (unsigned long long)vk,
            (unsigned long long)fk, (uint32_t)r->x[0], count, inst ? inst : 1, rt, ds, blend, wm, st.ds[0], st.ds[1], st.ds[2], st.ds[3],
            st.stencil_ref[0], st.ds[4], st.stencil_mask[0] & 0xFF, st.poly[0], st.poly[1], st.poly[2], st.poly[3], st.color_state[0],
            st.viewport[0][0], st.viewport[0][1], st.viewport[0][2], st.viewport[0][3], st.scissor[0][0], st.scissor[0][1], st.scissor[0][2],
            st.scissor[0][3], vt, ft);
}
// (vk_end_pass) the pass's row, and its colour targets' images (--pass: that pass only). ended_by: the exec.c line that
// ended it ("submit": a submission, a present)
static void pass_end_tables(int line) {
    char att[700], why[32];
    size_t n = 0;
    att[0] = 0;
    for (uint32_t i = 0; i < pass_ncolor && i < 8 && n + 90 < sizeof att; i++) {
        if (!pass_tex[i]) continue;
        char nm[64];
        tex_name(nm, sizeof nm, pass_tex[i]);
        n += (size_t)snprintf(att + n, sizeof att - n, "%sc%u=%s:vk%d:%s/store", n ? " " : "", i, nm, (int)pass_color[i],
                              pass_load[i] ? "load" : "clear");
    }
    if (pass_tex[8]) {
        char nm[64];
        tex_name(nm, sizeof nm, pass_tex[8]);
        n += (size_t)snprintf(att + n, sizeof att - n, "%sds=%s:vk%d:load/store", n ? " " : "", nm,
                              (int)(pass_depth ? pass_depth : pass_stencil));
    }
    if (line) snprintf(why, sizeof why, "exec.c:%d", line);
    else snprintf(why, sizeof why, "submit");
    fprintf(fc_passes, "%u\t%ux%u\t%u\t%u\tran\t%s\t%s\n", fc_pass_no, pass_w, pass_h, pass_samples, fc_pass_draws, why, n ? att : "-");
    if (!fc_pass_images() || (fc_dump_pass() >= 0 && fc_dump_pass() != (int)fc_pass_no)) return;
    for (uint32_t i = 0; i < pass_ncolor && i < 8; i++) {  // (each image: a submission of its own, waited on)
        NvnTexture *t = pass_tex[i];
        if (!t || !t->backend || ((TexBackend *)t->backend)->samples > 1) continue;
        char path[1200];
        snprintf(path, sizeof path, "%s/passes/pass_%03u_c%u.bmp", fc_out_dir(), fc_pass_no, i);
        vk_save_texture_raw(pass_twin[i] ? pass_twin[i] : t->backend, path);
        if (getenv("NX_FRAME_PASS_RAW")) {  // (debug) the bytes too: an HDR target's real values, the images clip them at 1
            void vk_save_texture_bytes(TexBackend *, const char *);
            snprintf(path, sizeof path, "%s/passes/pass_%03u_c%u.raw", fc_out_dir(), fc_pass_no, i);
            vk_save_texture_bytes(pass_twin[i] ? pass_twin[i] : t->backend, path);
        }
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
    void vk_save_texture_bytes(TexBackend *, const char *);
    bool raw = getenv("NX_DUMP_RAW") != NULL;
    for (int i = 0; i < st.rt.ncolor; i++)
        if (st.rt.color[i] && st.rt.color[i]->backend && ((TexBackend *)st.rt.color[i]->backend)->samples == 1) {
            snprintf(path, sizeof path, "%s/rt_%s_c%d.bmp", dir, when, i);
            vk_save_texture_raw(st.rt.color[i]->backend, path);
            if (raw) {
                snprintf(path, sizeof path, "%s/rt_%s_c%d.raw", dir, when, i);
                vk_save_texture_bytes(st.rt.color[i]->backend, path);
            }
        }
    if (raw && st.rt.depth && st.rt.depth->backend) {
        snprintf(path, sizeof path, "%s/rt_%s_ds.raw", dir, when);
        vk_save_texture_bytes(st.rt.depth->backend, path);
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
            fc_draw_no - 1, fc_pass_no, (unsigned long long)pr->np->key, (unsigned long long)vk, (unsigned long long)fk);
    fprintf(f, "%s mode %llu count %llu args %llx %llx %llx %llx %llx\n", indexed ? "elements" : "arrays", (unsigned long long)r->x[0],
            (unsigned long long)r->x[2], (unsigned long long)r->x[1], (unsigned long long)r->x[3], (unsigned long long)r->x[4],
            (unsigned long long)r->x[5], (unsigned long long)r->x[6]);
    for (int i = 0; i < st.rt.ncolor; i++) {  // (the targets: which storage, which level / layer of it)
        NvnTexture *t = st.rt.color[i];
        if (!t) continue;
        char nm[64];
        tex_name(nm, sizeof nm, t);
        const NvnTextureView *v = st.rt.has_cview[i] ? &st.rt.cview[i] : NULL;
        fprintf(f, "color target %d: %s levels %u layers/depth %u target %u addr %llx pool %llx+%llx view %s level %u layer %u+%u\n", i, nm,
                t->levels, t->depth, t->target, (unsigned long long)t->addr, (unsigned long long)(uintptr_t)t->pool,
                (unsigned long long)t->pool_offset, v ? "yes" : "no", v && (v->setmask & 1) ? v->base_level : 0,
                v && (v->setmask & 2) ? v->min_layer : 0, v && (v->setmask & 2) ? v->num_layers : 0);
    }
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
    {   // (NVN2) the graphics push constants as recorded so far
        char pp[1024];
        snprintf(pp, sizeof pp, "%s/push.bin", dir);
        FILE *pf = fopen(pp, "wb");
        if (pf) { fwrite(st.push[0], 1, PUSH_SIZE, pf); fclose(pf); }
        fprintf(f, "push constants (graphics) -> push.bin\n");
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
            if (st.sbuf[sg][i].addr) {
                fprintf(f, "%s storage buffer %d: %llx + %llu -> sb_%d_%d.bin\n", sg ? "fragment" : "vertex", i,
                        (unsigned long long)st.sbuf[sg][i].addr, (unsigned long long)st.sbuf[sg][i].size, sg, i);
                vk_end_pass();  // (what the GPU wrote there so far: the heap is host memory - after the work so far is done)
                renderer_flush();
                snprintf(name, sizeof name, "sb_%d_%d.bin", sg, i);
                save_raw(dir, name, st.sbuf[sg][i].addr, st.sbuf[sg][i].size > (16u << 20) ? 16u << 20 : st.sbuf[sg][i].size);
            }
        const NxStage *si = sg ? pr->fi : pr->vi;
        Cbufs c = {.stage = sg};
        for (int i = 0; si && i < si->ntex; i++) {
            const NxTexture *t = &si->tex[i];
            uint32_t id_ = tex_packed_id(&c, t, 0), tic = id_ & 0xFFFFF, tsc = id_ >> 20;
            NvnTexEntry *te = id_ && st.tpool && tic < (uint32_t)st.tpool->count ? &((NvnTexEntry *)st.tpool->entries)[tic] : NULL;
            NvnTexture *tx = te ? te->tex : NULL;
            char nm[64];
            tex_name(nm, sizeof nm, tx);
            fprintf(f, "%s texture binding %u: handle %08x tic %u tsc %u -> %s levels %u target %u%s addr %llx pool %llx+%llx", sg ? "fragment" : "vertex",
                    t->binding, id_, tic, tsc, nm, tx ? tx->levels : 0, tx ? tx->target : 0, te && te->has_view ? " (view)" : "",
                    tx ? (unsigned long long)tx->addr : 0ull, tx ? (unsigned long long)(uintptr_t)tx->pool : 0ull,
                    tx ? (unsigned long long)tx->pool_offset : 0ull);
            if (tx)  // (how the texels are laid out: flags 0x10 linear, the row stride, layers, GOBs per block; the channel
                     // selectors: the texture's, and the view's when it sets its own)
                fprintf(f, " flags %#x stride %llu layers %u bh %u swizzle %u%u%u%u%s", tx->flags, (unsigned long long)tx->stride,
                        tx->layout.layers, tx->layout.block_height_log2, tx->swizzle[0], tx->swizzle[1], tx->swizzle[2], tx->swizzle[3],
                        te->has_view && (te->view.setmask & 8) ? " (view's own)" : "");
            if (tx && te->has_view && (te->view.setmask & 8))
                fprintf(f, " view swizzle %u%u%u%u", te->view.swizzle[0], te->view.swizzle[1], te->view.swizzle[2], te->view.swizzle[3]);
            if (id_ && st.spool && tsc < (uint32_t)st.spool->count) {
                NvnSamplerDesc *sd = &((NvnSamplerDesc *)st.spool->entries)[tsc];
                fprintf(f, " sampler min %u mag %u wrap %u/%u/%u lod %g..%g bias %g aniso %g", sd->min_filter, sd->mag_filter, sd->wrap[0],
                        sd->wrap[1], sd->wrap[2], sd->lod_min, sd->lod_max, sd->lod_bias, sd->max_aniso);
            }
            fprintf(f, "\n");
            // (a buffer texture has no image: making one for it - 30720 texels wide - lost the device)
            TexBackend *b = tx && tx->target != 10 ? vk_tex(tx, false) : NULL;
            if (b && b->samples == 1 && b->aspect == VK_IMAGE_ASPECT_COLOR_BIT) {
                snprintf(path, sizeof path, "%s/tex_%s_b%u.bmp", dir, sg ? "fs" : "vs", t->binding);
                vk_save_texture_raw(b, path);
                if (getenv("NX_DUMP_LAYERS"))  // (debug) each layer of an array as tex_<stage>_b<n>_s<layer>.bmp
                    for (raw_view_layer = 1; raw_view_layer < raw_layers(b) && raw_view_layer < 128; raw_view_layer++) {
                        snprintf(path, sizeof path, "%s/tex_%s_b%u_s%u.bmp", dir, sg ? "fs" : "vs", t->binding, raw_view_layer);
                        vk_save_texture_raw(b, path);
                    }
                raw_view_layer = 0;
            }
            if (b && getenv("NX_DUMP_RAW")) {  // (depth textures too: the BMP cannot show them)
                void vk_save_texture_bytes(TexBackend *, const char *);
                snprintf(path, sizeof path, "%s/tex_%s_b%u.raw", dir, sg ? "fs" : "vs", t->binding);
                vk_save_texture_bytes(b, path);
            }
        }
    }
    fclose(f);
    dump_targets("before");
}
static void dump_draw_after(void) { dump_targets("after"); }

// (capture.c fc_begin, the replay) the frame starts from here: copy aliases made real, feedback snapshots and their
// slots forgotten (a draw sampling the depth it writes may reuse an earlier frame's snapshot: the replay has none) -
// the captured frame starts from plain images, as the replay does; its tables open. (fc_end) its tables are done
void fcb_frame_begin(void) {
    for (int i = naliases - 1; i >= 0; i--) {
        if (alias_valid(&aliases[i])) alias_copy(&aliases[i], ((TexBackend *)aliases[i].dst->backend)->aspect, "frame capture");
        alias_drop(i);
    }
    for (int i = 0; i < 8; i++) { snap_tex[i] = NULL; snap_ok[i] = false; }
    for (int i = 0; i < nsnaps; i++) snaps[i].key = NULL;  // (their images stay, reused)
    snaps_rr = snap_tex_rr = 0;
    fc_pass_no = fc_draw_no = fc_pass_draws = 0;
    fc_draws = fc_table_open("draws.tsv");  // (NULL: nothing captured / replayed)
    fc_passes = fc_table_open("passes.tsv");
}
void fcb_frame_end(void) {
    if (fc_draws) fclose(fc_draws);
    if (fc_passes) fclose(fc_passes);
    fc_draws = fc_passes = NULL;
}
void fcb_gpuprof(bool on) {
    if (on) g_gpuprof_frame = true;
    else { g_gpuprof_frame = false; vk_gpuprof_report(); }
}
// the executor's state, saved at the frame's start (registering what it refers to), loaded in the replay
size_t fcb_state_save(void *out, size_t cap) {
    if (cap < sizeof st) return 0;
    memcpy(out, &st, sizeof st);
    for (int i = 0; i < 8; i++) fc_tex_ref(st.rt.color[i]);
    fc_tex_ref(st.rt.depth);
    fc_pool_ref(st.tpool, true);
    fc_pool_ref(st.spool, false);
    fc_prog_code(&st.bound);
    return sizeof st;
}
void fcb_state_load(const void *in, size_t n, void *(*reloc)(uint64_t orig)) {
    if (n != sizeof st) { LOG("[frame] exec state of %zu bytes, %zu here: another build made it\n", n, sizeof st); return; }
    memcpy(&st, in, n);
    for (int i = 0; i < 8; i++) st.rt.color[i] = reloc((uint64_t)(uintptr_t)st.rt.color[i]);
    st.rt.depth = reloc((uint64_t)(uintptr_t)st.rt.depth);
    st.tpool = reloc((uint64_t)(uintptr_t)st.tpool);
    st.spool = reloc((uint64_t)(uintptr_t)st.spool);
    st.program = st.program ? &st.bound : NULL;
    for (int i = 0; i < 8; i++) st.bound.stages[i].backend = NULL;
    st.bound.backend = NULL;
    st.rt_dirty = true;
}

static void draw_(CmdRec *r, bool indexed);
// (see rt_every_frame) this draw's targets aren't all redrawn every frame: a skip would last
static bool draw_must_wait(void) {
    uint64_t now = renderer_present_count() + 1;
    for (int i = 0; i < st.rt.ncolor; i++)
        if (st.rt.color[i] && !rt_every_frame(st.rt.color[i], now)) return true;
    return st.rt.depth && !rt_every_frame(st.rt.depth, now);
}

// Indirect draws: draw_ prepares everything as for a direct one (from a made-up record), and issues the Vulkan indirect
// call on the guest's arguments in place - the game's culling shaders write them (Mario Kart World, ~500 a frame).
static struct { bool on; uint64_t addr, count_addr; uint32_t n, stride; } ind;
static void draw(CmdRec *r, bool indexed);
// nvnCommandBufferDrawMeshTasks(first, count): as a draw of nothing, draw() setting everything up, its last step the mesh draw
static uint32_t mesh_groups;
static void draw_mesh(const CmdRec *r) {
    // (the frame capture: a replay reads task and mesh code from guest memory to find them)
    for (int i = 0; st.program && i < 8; i++)
        if (st.program->stage_mask & (1u << i) && st.program->stages[i].code_addr)
            FC_MEM(st.program->stages[i].code_addr, st.program->stages[i].code_size + 0x100);
    if (r->x[2] == 0x4d455348) {
        // DrawMeshTasksIndirect: { count, first } at an address the frame's own culling compute writes (Ocarina of Time's terrain):
        // read on the GPU. Vulkan's command is { x, y, z }: the count copied over a ring whose words are all 1.
        VkBuffer b;
        VkDeviceSize o;
        if (!g_vk.draw_mesh || !guest_mem(r->x[0], 8, &b, &o, false)) return;
        if (!st.program || !(st.program->stage_mask & 0x80)) return;
        static VkBuffer ring;
        static VmaAllocation ring_mem;
        static uint32_t slot;
        vk_end_pass();
        st.rt_dirty = true;
        VkCommandBuffer cb = vk_cmd();
        if (!ring) {
            VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 4096 * 16,
                                     .usage = VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
            VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
            VK_CHECK(vmaCreateBuffer(g_vk.vma, &bi, &ai, &ring, &ring_mem, NULL));
            vkCmdFillBuffer(cb, ring, 0, VK_WHOLE_SIZE, 1);
            mesh_draw_indirect = (PFN_vkCmdDrawMeshTasksIndirectEXT)vkGetDeviceProcAddr(g_vk.dev, "vkCmdDrawMeshTasksIndirectEXT");
        }
        VkDeviceSize at = (VkDeviceSize)(slot++ & 4095) * 16;
        vk_full_barrier(cb);
        VkBufferCopy copy = {o, at, 4};
        vkCmdCopyBuffer(cb, b, ring, 1, &copy);
        vk_full_barrier(cb);
        CmdRec f = *r;
        f.x[0] = 4; f.x[1] = 0; f.x[2] = 3; f.x[3] = 0; f.x[4] = 1;
        mesh_groups = 1;
        mesh_ring = ring, mesh_ring_at = at;
        draw(&f, false);
        mesh_groups = 0;
        mesh_ring = VK_NULL_HANDLE;
        return;
    }
    CmdRec f = *r;
    f.x[0] = 4; f.x[1] = 0; f.x[2] = 3; f.x[3] = 0; f.x[4] = 1;
    if (r->x[0]) {
        static int n;
        if (!n++) LOG("[vk] DrawMeshTasks from group %llu: not supported, drawn from 0\n", (unsigned long long)r->x[0]);
    }
    if (!st.program || !(st.program->stage_mask & 0x80) || !r->x[1]) return;
    mesh_groups = (uint32_t)r->x[1];
    draw(&f, false);
    mesh_groups = 0;
}
static void draw_indirect(const CmdRec *r, bool indexed, uint64_t addr, uint64_t count_addr, uint32_t n, uint32_t stride) {
    CmdRec f = *r;
    f.x[0] = r->x[0];
    if (indexed) { f.x[1] = r->x[1]; f.x[2] = 3; f.x[3] = r->x[2]; f.x[4] = 0; f.x[5] = 0; f.x[6] = 1; }
    else { f.x[1] = 0; f.x[2] = 3; f.x[3] = 0; f.x[4] = 1; }
    ind.on = true, ind.addr = addr, ind.count_addr = count_addr, ind.n = n ? n : 1;
    ind.stride = stride ? stride : indexed ? 20 : 16;
    draw(&f, indexed);
    ind.on = false;
}
static void draw(CmdRec *r, bool indexed) {
    {   // (debug) NX_LOG_RT_ADDR: each draw into that storage - its size, viewport, scissor, and whether it ran
        static int64_t w = -1;
        static uint64_t wsize;
        if (w < 0) {
            w = getenv("NX_LOG_RT_ADDR") ? (int64_t)strtoull(getenv("NX_LOG_RT_ADDR"), NULL, 16) : 0;
            wsize = getenv("NX_LOG_RT_SIZE") ? strtoull(getenv("NX_LOG_RT_SIZE"), NULL, 16) : 0x800000;
        }
        NvnTexture *t0 = st.rt.ncolor ? st.rt.color[0] : NULL;
        if (w && t0 && t0->addr >= (uint64_t)w && t0->addr < (uint64_t)w + wsize) {
            static int n;
            if (n++ < 400)
                LOG("[rt]   frame %llu draw%s count %llu first %llu inst %llu mode %llu vp %.0f %.0f %.0f %.0f sc %d %d %d %d%s into %llx\n",
                    (unsigned long long)renderer_present_count(), indexed ? " indexed" : "", (unsigned long long)r->x[2],
                    (unsigned long long)r->x[1], (unsigned long long)r->x[3], (unsigned long long)r->x[0], st.viewport[0][0],
                    st.viewport[0][1], st.viewport[0][2], st.viewport[0][3], st.scissor[0][0], st.scissor[0][1], st.scissor[0][2],
                    st.scissor[0][3], render_disabled ? " RENDER DISABLED" : "", (unsigned long long)t0->addr);
        }
    }
    if (render_disabled || cond_cpu_off) return;  // (SetRenderEnable(false), or a conditional that turned it off)
    fc_draw_no++;
    fc_skip_why = NULL;
    fc_cur_prog = NULL;
    fc_have_key = false;
    if (g_fc_replay && fc_draw_disabled(fc_draw_no - 1)) {
        SKIP_DRAW("disabled (replay)");
    } else {
        PROF_T0();
        draw_(r, indexed);
        PROF_ADD(prof_draw);
    }
    static int64_t rt_watch_post = -1;
    if (rt_watch_post < 0) rt_watch_post = getenv("NX_LOG_RT_ADDR") ? (int64_t)strtoull(getenv("NX_LOG_RT_ADDR"), NULL, 16) : 0;
    if (rt_watch_post) {  // (debug) a draw into the watched storage: did it run, and (NX_LOG_RT_SRC) what its sources and
        uint64_t w = (uint64_t)rt_watch_post;  // its target hold on the GPU after it
        NvnTexture *t0 = st.rt.ncolor ? st.rt.color[0] : NULL;
        if (t0 && t0->addr == w && fc_skip_why) LOG("[rt]   frame %llu draw SKIPPED: %s\n", (unsigned long long)renderer_present_count(), fc_skip_why);
        if (t0 && t0->addr == w && !fc_skip_why && ENV("NX_LOG_RT_SRC")) {
            for (int slot = 0; slot < 32; slot++) {
                uint64_t h = st.tex[1][slot];
                uint32_t tic = h & 0xFFFFF;
                NvnTexEntry *te = h && st.tpool && tic < (uint32_t)st.tpool->count ? &((NvnTexEntry *)st.tpool->entries)[tic] : NULL;
                NvnTexture *t = te ? te->tex : NULL;
                if (!t || !t->backend || t == t0) continue;
                TexBackend *tb = t->backend;
                LOG("[rt]     after the draw: source slot %d %ux%u at %llx fmt %#x (vk %d) uploaded %d: GPU %.1f%% non-zero\n", slot,
                    t->width, t->height, (unsigned long long)t->addr, t->format, (int)tb->format, tb->uploaded,
                    100 * vk_level_nonzero_bpb(tb, 0, 0, t->layout.fmt ? t->layout.fmt->bpb : 0));
            }
            LOG("[rt]     after the draw: target %.1f%% non-zero\n",
                100 * vk_level_nonzero_bpb(t0->backend, 0, 0, t0->layout.fmt ? t0->layout.fmt->bpb : 0));
        }
    }
    dl_note("    draw%s %llu vs %llx fs %llx%s", indexed ? " indexed" : "", (unsigned long long)r->x[2],
            (unsigned long long)(st.program ? st.program->stages[0].code_addr : 0),
            (unsigned long long)(st.program ? st.program->stages[1].code_addr : 0), fc_skip_why ? " (skipped)" : "");
    if (dl_on > 0) dl_cp(vk_cmd());
    if (fc_dump_draw() == (long)fc_draw_no - 1 && fc_cur_prog) dump_draw_after();
    if (!fc_skip_why) fc_pass_draws++;
    if (fc_draws) draw_row(r, indexed);
    if (ENV("NX_LOG_DRAWIB")) LOG("[drawib] %ld %s ind %d mode %llu count %llu i %llx base %lld vb %llx\n", (long)fc_draw_no - 1, fc_skip_why ? fc_skip_why : "ok", ind.on, (unsigned long long)r->x[0],
                                  (unsigned long long)r->x[2], (unsigned long long)r->x[3], (long long)(int32_t)r->x[4], (unsigned long long)st.vbuf[0].addr);
    // (debug frame, NX_DUMP_DRAWS=<first>-<last>: those draws of the frame each end their pass, so the pass dump
    // saves the render target after every one of them; draws are numbered from 0 per debug frame)
    if (g_debug_frame && ENV("NX_DUMP_DRAWS")) {
        static uint64_t frame = ~0ull;
        static long n;
        if (renderer_present_count() != frame) { frame = renderer_present_count(); n = 0; }
        long lo = 0, hi = -1;
        sscanf(ENV("NX_DUMP_DRAWS"), "%ld-%ld", &lo, &hi);
        if (n >= lo && n <= hi) {
            LOG("[drawdump] draw %ld (count %llu, vs %llx)\n", n, (unsigned long long)r->x[2],
                (unsigned long long)(st.program ? st.program->stages[0].code_addr : 0));
            vk_end_pass();
            st.rt_dirty = true;
        }
        n++;
    }
}
static void stage_keys(uint64_t *vk, uint64_t *fk);
static uint64_t prof_tp_;
static void draw_(CmdRec *r, bool indexed) {
    if (prof) prof_tp_ = SDL_GetTicksNS();
    if (!st.program) { SKIP_DRAW("no program bound"); return; }
    bool flip_y = nvn_window_origin() == 0;  // (lower-left origin: the viewport flips y; see set_viewport_y)
    gs_topo = r->x[0] == 0 ? 0 : r->x[0] <= 3 ? 1 : 3;  // (points, lines, triangles: topology() below)
    {   // (debug) NX_LOG_CUBE_DRAW=<width>: each draw into a cube target that wide - face, level, the fragment stage's code
        // and the start of each of its constant buffers (which per-face constant the game passes, and whether it arrives)
        static long cw = -2;
        static int nlog;
        if (cw == -2) cw = getenv("NX_LOG_CUBE_DRAW") ? atol(getenv("NX_LOG_CUBE_DRAW")) : -1;
        const NvnTexture *ct = st.rt.ncolor ? st.rt.color[0] : NULL;
        if (cw > 0 && ct && (ct->target == 8 || ct->target == 9) && (cw == 1 || (long)ct->width == cw) && nlog++ < 200) {
            const NvnTextureView *v = st.rt.has_cview[0] ? &st.rt.cview[0] : NULL;
            char line[1024];
            uint64_t vk_, fk_ = 0;
            stage_keys(&vk_, &fk_);
            int n = snprintf(line, sizeof line, "[cube] frame %llu: %p level %u face %u fs %016llx vs %016llx count %llu |",
                             (unsigned long long)renderer_present_count(), (void *)ct, v && (v->setmask & 1) ? v->base_level : 0,
                             v && (v->setmask & 2) ? v->min_layer : 0, (unsigned long long)fk_, (unsigned long long)vk_,
                             (unsigned long long)r->x[2]);
            for (int s = 0; s < 2; s++)
                for (int i = 0; i < 18 && n < (int)sizeof line - 80; i++) {
                    Range u = st.ubuf[s][i];
                    if (!u.addr || !u.size || !os_readable(u.addr, 16)) continue;
                    const float *f = (const float *)GP(u.addr);
                    n += snprintf(line + n, sizeof line - n, " %c%d %llx+%llu: %g %g %g %g", s ? 'f' : 'v', i + 3,
                                  (unsigned long long)u.addr, (unsigned long long)u.size, f[0], f[1], f[2], f[3]);
                }
            LOG("%s\n", line);
        }
    }
    {   // (debug) NX_LOG_BOUND_TEX=<fragment key hex>[,...]: the textures bound to that stage's draws (once per key), as a
        // miss's job lists them - the facts to translate it with
        static uint64_t want[16];
        static int nwant = -1, done[16];
        if (nwant < 0) {
            nwant = 0;
            for (const char *p = getenv("NX_LOG_BOUND_TEX"); p && *p && nwant < 16; p = strchr(p, ',') ? strchr(p, ',') + 1 : NULL)
                want[nwant++] = strtoull(p, NULL, 16);
        }
        if (nwant) {
            uint64_t vk_, fk_ = 0;
            stage_keys(&vk_, &fk_);
            for (int i = 0; i < nwant; i++)
                if ((want[i] == fk_ || want[i] == vk_) && !done[i]++) {
                    static char js[8192];
                    static NxsTex xt[64];
                    bound_textures_json(want[i] == fk_ ? 1 : 0, js, sizeof js, xt);
                    LOG("[boundtex] %016llx: {%s}\n", (unsigned long long)want[i], js);
                }
        }
    }
    Prog *pr = get_program(st.program);
    bool must_wait = draw_must_wait();
    if (pr && must_wait) await_job(&pr->state, compile_program, pr);
    {   // (debug) NX_WATCH_UBO=<bytes>:<offset, hex>[:<from frame>]: the first fragment constant buffer of that size bound
        // from that frame on gets a write watchpoint at that offset (os_watch_arm) - who writes a field of a buffer that
        // sits in a ring (Pikmin 4's View uniform buffer, 4704 bytes: PreExposure at +0x884)
        static long sz = -2, off, from;
        static int armed;
        if (sz == -2) {
            const char *e = getenv("NX_WATCH_UBO");
            sz = e ? atol(e) : -1;
            const char *p = e ? strchr(e, ':') : NULL;
            off = p ? strtol(p + 1, NULL, 16) : 0;
            p = p ? strchr(p + 1, ':') : NULL;
            from = p ? atol(p + 1) : 0;
        }
        if (sz > 0 && !armed && (long)renderer_present_count() >= from)
            for (int i = 0; i < 18 && !armed; i++)
                if ((long)st.ubuf[1][i].size == sz && st.ubuf[1][i].addr) {
                    extern void os_watch_arm(uint64_t addr);
                    armed = 1;
                    LOG("[watch] frame %llu: fragment cbuf %d at %llx (%ld bytes): +%lx watched\n",
                        (unsigned long long)renderer_present_count(), i + 3, (unsigned long long)st.ubuf[1][i].addr, sz, off);
                    os_watch_arm(st.ubuf[1][i].addr + (uint64_t)off);
                }
    }
    if (!pr && !g_vk.geometry && (st.program->stage_mask & 4)) { SKIP_DRAW("geometry stage (no device support)"); return; }
    if (!pr) { SKIP_DRAW("tessellation stages"); return; }
    if (pr == &prog_missing) { SKIP_DRAW("shader missing (not translated)"); return; }
    if (pr && pr->mesh != (mesh_groups != 0)) { SKIP_DRAW("draw and program disagree on mesh"); return; }
    if (atomic_load(&pr->state) == 0) { SKIP_DRAW("shader still compiling"); return; }
    if (atomic_load(&pr->state) != 1) { SKIP_DRAW("shader failed to compile"); return; }
    {   // Storage images (a stage that stores to / loads from an image: Super Mario Party's characters). Before they
        // were wired (storage_view, vk_storage_view, IMG_HANDLE_BASE, shaders_spv.py's capability) the binding got a
        // sampled-only dummy and the write lost the device on NVIDIA. NX_VK_NO_STORAGE_IMAGES=1 skips those draws.
        // (=w: only the draws that store to an image; =r: only those that just load; else all of them)
        bool image = false, store = false;
        for (const NxStage *s = pr->vi; s; s = s == pr->vi ? pr->fi : NULL)
            for (int i = 0; i < s->ntex; i++) image |= s->tex[i].is_image, store |= s->tex[i].is_image && s->tex[i].image_store;
        const char *no = image ? ENV("NX_VK_NO_STORAGE_IMAGES") : NULL;
        if (no && (no[0] == 'w' ? store : no[0] == 'r' ? !store : true)) {
            SKIP_DRAW("storage image (NX_VK_NO_STORAGE_IMAGES)");
            return;
        }
    }
    fc_cur_prog = pr;
    for (int i = 0; i < st.rt.ncolor; i++)
        if (g_fstex_src && st.rt.color[i] == g_fstex_src) g_fstex_draws++;
    {   // (debug) NX_LOG_FS_TEX=<fragment key hex>[:<from frame>]: each draw with that fragment stage, the textures it
        // samples (as draws.tsv names them) and the frame - which render target a composite reads, frame by frame (400)
        static uint64_t want = ~0ull, from;
        static int n;
        if (want == ~0ull) {
            const char *e = getenv("NX_LOG_FS_TEX");
            want = e ? strtoull(e, NULL, 16) : 0;
            from = e && strchr(e, ':') ? strtoull(strchr(e, ':') + 1, NULL, 10) : 0;
        }
        if (want && pr->fi && n < 400 && renderer_present_count() >= from && vk_cur_fs_key() == want) {
            n++;
            char line[768];
            stage_tex_list(1, line, sizeof line);
            // (and how often its largest input was drawn into since the last such draw: g_fstex_src, begin_pass)
            Cbufs cc = {.stage = 1};
            NvnTexture *big = NULL;
            for (int i = 0; i < pr->fi->ntex; i++) {
                uint32_t id_ = tex_packed_id(&cc, &pr->fi->tex[i], 0), tic = id_ & 0xFFFFF;
                NvnTexture *tx = id_ && st.tpool && tic < (uint32_t)st.tpool->count ? ((NvnTexEntry *)st.tpool->entries)[tic].tex : NULL;
                if (tx && (!big || (uint64_t)tx->width * tx->height > (uint64_t)big->width * big->height)) big = tx;
            }
            LOG("[fstex] frame %llu: %s | %08x drawn into by %d passes, %d draws since\n", (unsigned long long)renderer_present_count(),
                line, big ? fc_tex_name(big) : 0, g_fstex_passes, g_fstex_draws);
            g_fstex_src = big;
            g_fstex_passes = g_fstex_draws = 0;
        }
    }
    if (fc_dump_draw() == (long)fc_draw_no - 1) dump_draw_inputs(pr, r, indexed);
    g_mirror_w = 0;
    {   // mirror mode (runtime/hle/mirror.c; as renderer.m): the scene's composite into the window image is mirrored
        extern bool mirror_draw(bool composite);
        bool composite = false;
        if (st.rt.ncolor && st.rt.color[0] && renderer_texture_presented(st.rt.color[0]) && !(st.color_state[0] & 1) &&
            r->x[2] <= 6 && st.viewport[0][0] == 0 && st.viewport[0][1] == 0 &&
            st.viewport[0][2] >= st.rt.color[0]->width && st.viewport[0][3] >= st.rt.color[0]->height && pr->fi && pr->fi->ntex) {
            NvnTexture *t0 = shader_texture_object(1, &pr->fi->tex[0]);
            composite = t0 && t0->width == st.rt.color[0]->width && t0->height == st.rt.color[0]->height;
        }
        if (mirror_draw(composite)) g_mirror_w = (float)st.rt.color[0]->width;  // (x mirrored in the shader: support buffer)
    }
    {   // fragment-shader hash: interior backdrop detection (widescreen), skip lists, item twinkle (renderer.m)
        static uint64_t last_fs, last_hash;
        uint64_t fs = st.program->stages[1].code_addr;
        if (fs != last_fs) {
            last_fs = fs;
            if (fs) FC_MEM(fs + 0x30, 0x200);
            // (by address: hashing 512 bytes a byte at a time whenever the shader changed was ~1% of BotW's translation;
            // three words of the range checked, for other code loaded at the same address later)
            static struct { uint64_t fs, w[3], h; } fsc[512];
            const uint64_t *code = fs ? (const uint64_t *)GP(fs + 0x30) : NULL;
            uint32_t k = ((uint32_t)(fs >> 4) * 0x9E3779B1u) >> 23;
            if (code && fsc[k].fs == fs && fsc[k].w[0] == code[0] && fsc[k].w[1] == code[31] && fsc[k].w[2] == code[63]) {
                last_hash = fsc[k].h;
            } else {
                last_hash = fs ? hmix(1469598103934665603ull, (const void *)GP(fs + 0x30), 0x200) : 0;
                if (code) fsc[k].fs = fs, fsc[k].w[0] = code[0], fsc[k].w[1] = code[31], fsc[k].w[2] = code[63], fsc[k].h = last_hash;
            }
        }
        static uint64_t skip[64];
        static int nskip = -1;
        if (nskip < 0) {
            nskip = 0;
            for (const char *p = ENV("NX_SKIP_FSHASH"); p && *p && nskip < 64;) {
                skip[nskip++] = strtoull(p, (char **)&p, 16);
                while (*p == ',') p++;
            }
        }
        for (int i = 0; i < nskip; i++) if (last_hash == skip[i]) { SKIP_DRAW("NX_SKIP_FSHASH"); return; }
        extern bool pot_level_active(void);
        if (last_hash == 0xa2177dbb72197bd9ull && pot_level_active()) { SKIP_DRAW("pot level (hle)"); return; }
        if (g_debug_frame && getenv("NX_LOG_FSHASH")) LOG("[fshash] fs=%llx hash %016llx\n", (unsigned long long)fs, (unsigned long long)last_hash);
        {   // NX_LOG_FSHASH=new: each fragment shader's first draw, with its frame - the suspects of a device loss are the
            // last ones before it (then NX_SKIP_FSHASH=<hash> to see whether the loss goes away)
            static int on = -1;
            if (on < 0) on = getenv("NX_LOG_FSHASH") && !strcmp(getenv("NX_LOG_FSHASH"), "new");
            static uint64_t seen[8192];
            if (on && last_hash) {
                unsigned h = (unsigned)(last_hash ^ last_hash >> 29) & 8191;
                while (seen[h] && seen[h] != last_hash) h = (h + 1) & 8191;
                if (!seen[h]) {
                    seen[h] = last_hash;
                    LOG("[fshash] new %016llx (fs %llx) at frame %llu\n", (unsigned long long)last_hash, (unsigned long long)fs,
                        (unsigned long long)renderer_present_count());
                }
            }
        }
        g_cur_fs_hash = last_hash;
        extern void widescreen_backdrop_seen(uint64_t hash);
        if (last_hash) widescreen_backdrop_seen(last_hash);
        extern void widescreen_scene_ubo(const float *u, uint64_t size);  // (the camera's view-projection)
        if (st.ubuf[0][5].addr) FC_MEM(st.ubuf[0][5].addr, st.ubuf[0][5].size > 0x10000 ? 0x10000 : st.ubuf[0][5].size);
        if (st.ubuf[0][5].addr) widescreen_scene_ubo((const float *)GP(st.ubuf[0][5].addr), st.ubuf[0][5].size);
    }
    {   // (debug) NX_LOG_RT_ADDR + NX_LOG_RT_SRC: the full state of each draw into the watched storage (+ NX_DEBUG_DATA,
        // NX_DEBUG_POS: its vertex / constant data and positions)
        static int64_t w = -1;
        if (w < 0) w = getenv("NX_LOG_RT_ADDR") && getenv("NX_LOG_RT_SRC") ? (int64_t)strtoull(getenv("NX_LOG_RT_ADDR"), NULL, 16) : 0;
        if (!g_debug_frame && w && st.rt.ncolor && st.rt.color[0] && st.rt.color[0]->addr == (uint64_t)w) debug_draw(pr, r, indexed);
    }
    if (g_debug_frame) debug_draw(pr, r, indexed);
    if (ct_on()) ct_draw(pr, "draw");
    extern int g_nvn_shared_storage;
    if (g_nvn_shared_storage) {  // (storage seen through two formats: above)
        bool stores = false;
        for (int i = 0; i < st.rt.ncolor; i++)
            if (st.rt.color[i] && ((st.channel_mask >> (i * 4)) & 0xF)) storage_sync(st.rt.color[i]);
        storage_sync_stage_textures(0, pr->vi, &stores);
        storage_sync_stage_textures(1, pr->fi, &stores);
        storage_sync_stage_textures(2, pr->gi, &stores);
        for (int i = 0; i < st.rt.ncolor; i++)
            if (st.rt.color[i] && ((st.channel_mask >> (i * 4)) & 0xF)) storage_written(st.rt.color[i]);
        if (st.rt.depth && st.ds[0] && st.ds[1]) storage_written(st.rt.depth);
    }
    alias_draw_check();
    resolve_feedback(pr);
    snap_reason = "draw-depthwrite";
    if (st.rt.depth && st.ds[0] && st.ds[1]) snapshots_invalidate(st.rt.depth);
    snap_reason = "draw-colorwrite";
    for (int i = 0; i < st.rt.ncolor; i++)
        if (st.rt.color[i] && ((st.channel_mask >> (i * 4)) & 0xF)) snapshots_invalidate(st.rt.color[i]);
    fb_before_writes();
    // (a geometry stage picks the layer it draws to: its pass has every layer of the targets - begin_pass)
    if (pr->gi && in_pass && !pass_layered) st.rt_dirty = true;
    // (storage buffers the shaders write: placed in device memory for the pass - gdraw_map; before the pass begins, as
    // placing one may end the current pass)
    VkDescriptorBufferInfo gd_sb[3][16];
    bool gd_on[3] = {false, false, false};
    // (the targets change: the old pass ends here, not in begin_pass below - its end sends the placed ranges back and
    // empties the table, and this draw's ranges, placed in between, would go with them)
    if (in_pass && st.rt_dirty) vk_end_pass();
    {
        const NxStage *gs[3] = {pr->vi, pr->fi, pr->gi};
        for (int k = 0; k < 3; k++) {
            if (!gs[k] || !gs[k]->nsbuf) continue;
            Cbufs t;
            t.stage = pr->mesh && k != 1 ? (k ? 6 : 7) : k;
            t.gx = t.gy = t.gz = 0;
            t.have_drv = t.have_tex = false;
            gd_on[k] = gdraw_map(gs[k], &t, gd_sb[k]);
        }
        if (gd_on[0] || gd_on[1] || gd_on[2]) gdraw_mapped_line = 1;
    }
    pass_want_layered = pr->gi != NULL && !pr->mesh;
    begin_pass();
    pass_want_layered = false;
    fb_after_begin();
    (void)rq_cb();

    uint32_t mode = (uint32_t)r->x[0];
    VkPrimitiveTopology topo;
    uint8_t cls;
    bool native = topology(mode, &topo, &cls);
    if (!native && mode != 6 && mode != 7 && mode != 9) { SKIP_DRAW("primitive mode not supported"); return; }

    uint64_t prof_tk_ = prof ? SDL_GetTicksNS() : 0;
    if (prof) prof_pre += prof_tk_ - prof_tp_;
    // ---- pipeline
    PipeKey k;
    memset(&k, 0, sizeof k);
    k.prog = pr;
    k.ncolor = pass_ncolor;
    memcpy(k.color, pass_color, k.ncolor * sizeof *k.color);  // (those past it: an earlier pass's)
    k.depth = pass_depth;
    k.stencil = pass_stencil;
    k.samples = pass_samples;
    for (int i = 0; i < 32; i++) {
        if (!(pr->vi->attr_mask & (1u << i))) continue;
        k.attr_mask |= 1u << i;
        uint32_t a = i < st.nattrib ? st.attrib[i] : 0x2E;
        uint32_t fmt = a & 0xFF, stream = (a >> 8) & 0x1F, off = a >> 13;
        if (i >= st.nattrib || fmt == 0 || stream >= 16) {  // unbound attribute: (0, 0, 0, 1) from a constant stream
            k.attr_fmt[i] = VK_FORMAT_R32G32B32A32_SFLOAT;
            k.attr_bind[i] = ZERO_BINDING;
            k.used_streams |= 1u << ZERO_BINDING;
            continue;
        }
        k.attr_fmt[i] = vertex_format_supported(vertex_format(fmt));
        k.attr_off[i] = off;
        k.attr_bind[i] = stream;
        k.used_streams |= 1u << stream;
    }
    for (int s = 0; s < 16; s++) {
        if (!(k.used_streams & (1u << s))) continue;
        k.stride[s] = s < st.nstream ? st.stream[s][0] : 0;
        k.divisor[s] = s < st.nstream && k.stride[s] ? st.stream[s][1] : 0;
        if (k.divisor[s] > 1 && !g_vk.divisor) k.divisor[s] = 1;
    }
    for (uint32_t i = 0; i < k.ncolor && i < 8; i++) {
        if (!st.rt.color[i] || k.color[i] == VK_FORMAT_UNDEFINED) continue;
        // Targets the fragment shader doesn't output keep their contents on Metal, but are undefined in Vulkan
        // (NVIDIA writes black): mask them. Foliage depth pre-passes left black silhouettes (user 2026-10-08).
        k.write_mask[i] = pr->fi && ((pr->fi->out_mask >> (i * 4)) & 0xF) ? (st.channel_mask >> (i * 4)) & 0xF : 0;
        if (((st.color_state[0] >> i) & 1) && !rt_kind(st.rt.color[i]->format)) {
            k.blend_on |= (uint8_t)(1u << i);
            memcpy(k.blend[i], st.blend[i], 8);
        }
    }
    k.a2c = st.ms[0xC] != 0;
    k.depth_m1 = nvn_depth_mode() == 0;
    k.topo_class = cls;
    k.point_size = cls == 0 ? st.point_size : 1.0f;
    k.alpha_op = pr->fi ? alpha_op() : 8;
    k.poly_fill = st.poly[2] != 1;
    k.depth_clamp = st.depth_clamp && g_vk.depth_clamp;
    if (g_debug_frame && getenv("NX_DEBUG_DATA"))
        LOG("[draw]   pipeline: samples %u a2c %d write mask %x out mask %x poly %02x %02x %02x %02x ms %02x %02x %02x %02x\n",
            k.samples, k.a2c, k.write_mask[0], pr->fi ? pr->fi->out_mask : 0, st.poly[0], st.poly[1], st.poly[2], st.poly[3],
            st.ms[0], st.ms[4], st.ms[8], st.ms[0xC]);
    static uint64_t ph;
    if (!ph || memcmp(&k, &fc_cur_key, sizeof k)) ph = pipe_hash(&k), fc_cur_key = k;
    fc_have_key = true;
    uint32_t pslot = (uint32_t)(ph ^ (ph >> 29)) & (PIPE_TAB - 1);
    while (pipe_tab[pslot].key && pipe_tab[pslot].key != ph) pslot = (pslot + 1) & (PIPE_TAB - 1);
    Pipe *pp = pipe_tab[pslot].pipe;
    if (!pp) {
        pp = known_take(ph);
        bool mine = !pp || !atomic_exchange(&pp->taken, true);  // (else built, or being built)
        if (!pp) pp = calloc(1, sizeof *pp), pp->k = k;
        pipe_tab[pslot].key = ph;
        pipe_tab[pslot].pipe = pp;
        // From the pipeline cache at once where it is there (the driver answers in a fraction of a millisecond, or says
        // it would have to compile): such a pipeline went to the background builders like any other, and its draws were
        // skipped (or waited) meanwhile - totk entering the game: 741 draws skipped, 100 waited, a 243 ms frame, every
        // run, for pipelines the cache already held. Only what really compiles goes to the background now.
        if (mine && g_vk.cache_control && !sync_shaders() && atomic_load(&pr->state) == 1) {
            pp->cache_only = true;
            build_pipeline(pp);
            pp->cache_only = false;
        }
        if (mine && atomic_load(&pp->state) == 0) run_job(build_pipeline, pp);
    }
    if (must_wait) await_job(&pp->state, build_pipeline, pp);
    if (atomic_load(&pp->state) == 0) { SKIP_DRAW("pipeline still building"); return; }
    if (atomic_load(&pp->state) != 1) { SKIP_DRAW("pipeline failed"); return; }
    {
        uint64_t now = renderer_present_count() + 1;
        for (int i = 0; i < st.rt.ncolor; i++) rt_mark_drawn(st.rt.color[i], now);
        rt_mark_drawn(st.rt.depth, now);
    }
    ss_enabled();
    if (ss_need(SS_PIPE, ss.pipe == pp->pipe)) { ss.pipe = pp->pipe; rc_pipe(pp->pipe); }
    uint64_t prof_td_ = prof ? SDL_GetTicksNS() : 0;
    if (prof) prof_key += prof_td_ - prof_tk_;

    // ---- depth / stencil (dynamic)
    static int nodt = -1;
    if (nodt < 0) nodt = getenv("NX_NO_DEPTH_TEST") != NULL;
    bool dt = st.ds[0] && !nodt && pass_depth;
    if (ss_need(SS_DT, ss.dt == (VkBool32)dt)) { ss.dt = dt; rc_bool(RQ_DT, dt); }
    VkBool32 dw = dt && st.ds[1];
    // NX_DEPTH_PROBE=<NVN depth func> (frame replay --dump): draws testing with that function pass every fragment and
    // write their own depth - what they rasterize to, and what they output where nothing hides them
    static int probe = -1;
    if (probe < 0) probe = getenv("NX_DEPTH_PROBE") ? atoi(getenv("NX_DEPTH_PROBE")) : 0;
    bool probed = probe && dt && st.ds[2] == probe;
    if (probed) dw = VK_TRUE;
    if (ss_need(SS_DW, ss.dw == dw)) { ss.dw = dw; rc_bool(RQ_DW, dw); }
    VkCompareOp dop = dt ? compare_fn(st.ds[2]) : VK_COMPARE_OP_ALWAYS;
    // (NX_DEPTH_EQUAL_AS fills holes with plain draws: a mesh draw - leaves, grass - stays EQUAL, or all of it shows through walls)
    if (dt && mesh_groups && st.ds[2] == 3) dop = VK_COMPARE_OP_EQUAL;
    if (probed) dop = VK_COMPARE_OP_ALWAYS;
    // EQUAL against a depth pre-pass written by a different vertex shader (foliage, trees) needs both shaders to land
    // on identical depths. They do since the translator stopped using unpackHalf2x16 (NVIDIA ran the half math after
    // it in fp16, differently per shader: black slashes in foliage). NX_VK_EQUAL_TOL=1 brings back the old
    // workaround: LESS_OR_EQUAL with a few ulps of bias towards the camera, which also let walls paint over the
    // plants stuck flat on them (beach) - so it is off.
    static int tol = -1;
    if (tol < 0) tol = getenv("NX_VK_EQUAL_TOL") != NULL;
    bool equal_tol = dop == VK_COMPARE_OP_EQUAL && tol;
    if (equal_tol) dop = VK_COMPARE_OP_LESS_OR_EQUAL;
    if (ss_need(SS_DOP, ss.dop == dop)) { ss.dop = dop; rc_u32(RQ_DOP, dop); }
    bool sten = st.ds[3] && pass_stencil;
    if (ss_need(SS_STEN, ss.sten == (VkBool32)sten)) { ss.sten = sten; rc_bool(RQ_STEN, sten); }
    if (sten) {
        uint32_t ops = st.ds[5] | st.ds[6] << 8 | st.ds[7] << 16;
        for (int f = 0; f < 2; f++) {
            uint32_t o = f ? ops >> 12 : ops;
            VkStencilFaceFlags face = f ? VK_STENCIL_FACE_BACK_BIT : VK_STENCIL_FACE_FRONT_BIT;
            uint32_t v[7] = {stencil_op(o & 0xF), stencil_op((o >> 8) & 0xF), stencil_op((o >> 4) & 0xF),
                             compare_fn(f ? st.ds[4] >> 4 : st.ds[4] & 0xF), st.stencil_vmask[f] & 0xFF, st.stencil_mask[f] & 0xFF,
                             st.stencil_ref[f]};
            if (!ss_need(f ? SS_SFACE1 : SS_SFACE0, !memcmp(v, ss.sface[f], sizeof v))) continue;
            memcpy(ss.sface[f], v, sizeof v);
            rc_face(face, v);
        }
    }
    if (ss_need(SS_BC, !memcmp(ss.bc, st.blend_color, sizeof ss.bc))) { memcpy(ss.bc, st.blend_color, sizeof ss.bc); rc_bc(st.blend_color); }

    // ---- rasterizer
    uint8_t cull = st.poly[0];
    if (g_mirror_w) cull = 0;  // (mirror mode's composite: one full-screen quad, either winding)
    if (ENV("NX_VK_NO_CULL")) cull = 0;  // (debug)
    // (NVNface: 3 is FRONT_AND_BACK - every triangle culled: Mario Kart 8 Deluxe hides its menu course's floor on the
    // title screen that way, and drawn unculled it covered the bottom half of the title art)
    VkCullModeFlags cm = cull == 1 ? VK_CULL_MODE_FRONT_BIT : cull == 2 ? VK_CULL_MODE_BACK_BIT
                       : cull == 3 ? VK_CULL_MODE_FRONT_AND_BACK : VK_CULL_MODE_NONE;
    if (ss_need(SS_CULL, ss.cull == cm)) { ss.cull = cm; rc_u32(RQ_CULL, cm); }
    bool ccw = st.poly[1] == 1;
    static int flipw = -1;  // NX_VK_FLIP_WINDING: invert the front-face mapping (A/B against Metal)
    if (flipw < 0) flipw = getenv("NX_VK_FLIP_WINDING") != NULL;
    bool front_ccw = (ccw != flip_y) != (flipw != 0);
    VkFrontFace ff = front_ccw ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE;
    if (ss_need(SS_FF, ss.ff == ff)) { ss.ff = ff; rc_u32(RQ_FF, ff); }
    VkPrimitiveTopology tp = native ? topo : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    if (ss_need(SS_TOPO, ss.topo == tp)) { ss.topo = tp; rc_u32(RQ_TOPO, tp); }
    VkBool32 pre = st.prim_restart && native && (mode == 3 || mode == 5);
    if (ss_need(SS_PRE, ss.pre == pre)) { ss.pre = pre; rc_bool(RQ_PRE, pre); }
    {
        float f[3] = {0, 0, 0};
        static int off = -1;
        if (off < 0) off = getenv("NX_NO_DEPTH_BIAS") != NULL;
        bool on = (st.poly[3] & 4) && !off;
        if (on) memcpy(f, st.poly_offset, sizeof f);
        if (equal_tol) {  // (see the EQUAL comment above: a few depth ulps nearer; NX_VK_EQUAL_TOL=<units>, 1: 8 of them)
            static float units;
            if (units == 0) { units = (float)atof(getenv("NX_VK_EQUAL_TOL")); if (units <= 1) units = 8; }
            f[1] -= units;
            on = true;
        }
        if (ss_need(SS_DBE, ss.dbe == (VkBool32)on)) { ss.dbe = on; rc_bool(RQ_DBE, on); }
        if (ss_need(SS_DB, !memcmp(ss.db, f, sizeof f))) { memcpy(ss.db, f, sizeof f); rc_db(f); }
    }

    // ---- textures first (their scales feed the widescreen decision and the support buffer), then the viewport
    float *vp = st.viewport[0];
    float zn = st.depth_range[0][0], zf = st.depth_range[0][1];
    vp_sx = pass_sx; vp_sy = pass_sy; vp_ox = 0; vp_oy = 0;
    {   // the Items page's cursor brackets while the cursor is on the companion card (runtime/hle/pets.c)
        extern bool pets_hide_item_cursor(void);
        extern bool texpatch_is_item_cursor(int id);
        if (pets_hide_item_cursor())
            for (int i = 0; pr->fi && i < pr->fi->ntex; i++) {
                NvnTexture *t = shader_texture_object(1, &pr->fi->tex[i]);
                const TexBackend *b = t ? (const TexBackend *)t->backend : NULL;
                if (b && b->tp > 0 && texpatch_is_item_cursor(b->tp - 1)) { SKIP_DRAW("item cursor (hle)"); return; }
            }
    }
    float tint[8] = {0};
    if (pr->uses_tint) {
        extern bool pot_tint(const float *m, float tint[8], uint64_t mesh);
        extern bool pot_glow_active(void);
        if (st.ubuf[0][2].addr && st.ubuf[0][2].size >= 48 && pot_glow_active())
            pot_tint((const float *)GP(st.ubuf[0][2].addr), tint, st.vbuf[0].addr);
        // the gold Escape Bottle (runtime/hle/escape.c): draws sampling the bottle's item icon / model map
        // and the HUD hearts (heart colour, Cosmetics tab)
        extern int texpatch_bottle_kind(int id);
        extern int texpatch_heart_kind(int id);
        extern void texpatch_heart_tint(int kind, float tint[8]);
        int bottle = 0, heart = 0;
        for (int i = 0; i < pr->fi->ntex; i++) {
            NvnTexture *t = shader_texture_object(1, &pr->fi->tex[i]);
            const TexBackend *b = t ? (const TexBackend *)t->backend : NULL;
            if (b && b->tp > 0 && !bottle) bottle = texpatch_bottle_kind(b->tp - 1);
            if (b && b->tp > 0 && !heart) heart = texpatch_heart_kind(b->tp - 1);
        }
        if (heart) texpatch_heart_tint(heart, tint);
        if (bottle) {
            extern void escape_bottle_tint(int kind, const float *ui, uint32_t ui_size, float tint[8]);
            int u = bottle == 3 ? 3 : 0;  // (the fairy model: its bone matrices, for where it stands - souls.c)
            escape_bottle_tint(bottle, (const float *)GP(st.ubuf[0][u].addr), (uint32_t)st.ubuf[0][u].size, tint);
        }
    }
    // textures are resolved before deciding the viewport (tex_sc / tex_wh); the support buffer (set 0) depends on the
    // decision: both sets are written after it.
    if (prof) prof_dyn += SDL_GetTicksNS() - prof_td_;
    // (the small fields only: cbuf_drv / cbuf_tex fill the arrays at their first use - zeroing both structs, 3.7 KB
    // each, at every draw cost BotW ~28 MB of memset a frame)
    Cbufs vcb, fcb, gcb;
    vcb.stage = pr->mesh ? 7 : 0, fcb.stage = 1, gcb.stage = pr->mesh ? 6 : 2;
    vcb.gx = vcb.gy = vcb.gz = fcb.gx = fcb.gy = fcb.gz = gcb.gx = gcb.gy = gcb.gz = 0;
    vcb.have_drv = vcb.have_tex = fcb.have_drv = fcb.have_tex = gcb.have_drv = gcb.have_tex = false;
    VkDescriptorImageInfo vii[64], fii[64], gii[64];
    uint64_t prof_tx_ = prof ? SDL_GetTicksNS() : 0;
    stage_textures(&vcb, pr->vi, vii);
    stage_textures(&fcb, pr->fi, fii);
    if (pr->gi) stage_textures(&gcb, pr->gi, gii);
    int fntex = pr->fi ? pr->fi->ntex : 0;
    if (prof) prof_tex += SDL_GetTicksNS() - prof_tx_;
    if (fabsf(pass_sx - pass_sy) > 0.01f * pass_sy && st.rt.ncolor && renderer_texture_presented(st.rt.color[0])) {
        // Draws into the swapchain image (see renderer.m): composites fill the window, UI goes in a centred 16:9 box.
        bool reads_scene = false;
        for (int i = 0; i < fntex && i < 64; i++)
            if ((tex_sc[1][i][0] != 1 || tex_sc[1][i][1] != 1) && tex_wh[1][i][0] == st.rt.color[0]->width &&
                tex_wh[1][i][1] == st.rt.color[0]->height)
                reads_scene = true;
        bool fullscreen_quad = r->x[2] <= 6 && st.viewport[0][0] == 0 && st.viewport[0][1] == 0 &&
                               st.viewport[0][2] >= st.rt.color[0]->width && st.viewport[0][3] >= st.rt.color[0]->height;
        bool fullscreen_fill = fntex == 0 && fullscreen_quad;
        if (fullscreen_quad && !reads_scene && fntex == 1 && (tex_sc[1][0][0] != 1 || tex_sc[1][0][1] != 1)) reads_scene = true;
        static uint64_t wide_frame = ~0ull;
        if (reads_scene) wide_frame = renderer_present_count();
        bool fade_fill = false;
        if (fullscreen_fill && st.ubuf[1][0].addr && st.ubuf[1][0].size >= 12) {
            FC_MEM(st.ubuf[1][0].addr, 12);
            const float *c = (const float *)GP(st.ubuf[1][0].addr);
            bool black = c[0] < 0.01f && c[1] < 0.01f && c[2] < 0.01f, white = c[0] > 0.99f && c[1] > 0.99f && c[2] > 0.99f;
            fade_fill = black || white;
        }
        bool composite = reads_scene || fade_fill || (fullscreen_fill && wide_frame == renderer_present_count());
        if (!composite) wide_frame = ~0ull;
        if (!composite) {
            int pw, ph;
            pass_size(&pw, &ph);
            float u = fminf(pass_sx, pass_sy);
            vp_sx = vp_sy = u;
            vp_ox = (pw - st.rt.color[0]->width * u) * 0.5f;
            vp_oy = (ph - st.rt.color[0]->height * u) * 0.5f;
        }
    }
    {   // camera-attached effects sized for 16:9 are widened with the view (runtime/hle/widescreen.c)
        extern float widescreen_effect_stretch(uint64_t fs_hash);
        float k = widescreen_effect_stretch(g_cur_fs_hash);
        float vx = vp[0] * vp_sx + vp_ox, vw = vp[2] * vp_sx;
        if (k > 1.0f) { vx -= vw * (k - 1) / 2; vw *= k; }
        set_viewport_y(vx, vp[1] * vp_sy + vp_oy, vw, vp[3] * vp_sy, zn, zf, flip_y);
        if (g_debug_frame) {
            VkRect2D sr = scissor_rect();
            LOG("[draw]   vp %.2f %.2f %.2f %.2f (stretch %.3f, fs hash %016llx) scissor %d %d %u %u | guest sc %d %d %d %d | pass %ux%u s %.4f %.4f\n",
                vx, vp[1] * vp_sy + vp_oy, vw, vp[3] * vp_sy, k, (unsigned long long)g_cur_fs_hash, sr.offset.x, sr.offset.y,
                sr.extent.width, sr.extent.height, st.scissor[0][0], st.scissor[0][1], st.scissor[0][2], st.scissor[0][3], pass_w, pass_h,
                vp_sx, vp_sy);
        }
    }
    apply_scissor();
    float rs0[4] = {vp_sx, vp_sy, vp_ox, vp_oy};
    uint64_t prof_t1_ = prof ? SDL_GetTicksNS() : 0;
    VkDescriptorBufferInfo sup = support_info(pr->vi, pr->fi, rs0, pr->uses_tint ? tint : NULL);
    stage_sets(pr, 0, pr->gi ? 3 : 2, (const NxStage *[]){pr->vi, pr->fi, pr->gi}, (Cbufs *[]){&vcb, &fcb, &gcb}, &sup,
               (const VkDescriptorImageInfo *[]){vii, fii, gii},
               (const VkDescriptorBufferInfo *[]){gd_on[0] ? gd_sb[0] : NULL, gd_on[1] ? gd_sb[1] : NULL, gd_on[2] ? gd_sb[2] : NULL});
    if (prof) prof_sets += SDL_GetTicksNS() - prof_t1_;
    if (pr->fi) rc_push(pr->layout, k.alpha_op != 8 ? st.alpha_ref : 0);  // (the alpha test's reference; its comparison: SPEC_ALPHA_OP)
    if (pr->vi->uses_gmem_store) vc_mark_sbufs(vcb.stage);
    if (pr->fi && pr->fi->uses_gmem_store) vc_mark_sbufs(1);
    if (pr->gi && pr->gi->uses_gmem_store) vc_mark_sbufs(gcb.stage);

    uint64_t prof_t2_ = prof ? SDL_GetTicksNS() : 0;
    // ---- indices (copied; the largest index bounds the vertex data copied below)
    uint32_t first = 0, count = (uint32_t)r->x[2], inst, base_inst, max_index = 0;
    int32_t base_vertex = 0;
    VkSpan ib = {0};
    VkIndexType itype_vk = VK_INDEX_TYPE_UINT32;
    uint32_t icount = 0;
    bool use_index = indexed || !native;
    const void *scan_src = NULL;  // deferred index scan (direct index buffer)
    uint32_t scan_isz = 0, scan_restart = 0;
    if (!indexed) {
        first = (uint32_t)r->x[1]; base_inst = (uint32_t)r->x[3]; inst = (uint32_t)r->x[4] ? (uint32_t)r->x[4] : 1;
        max_index = first + count;
        if (!native) {
            uint32_t *e = expand_indices(mode, count, NULL, 0, first, &icount);
            ib = vk_transient_copy(e, (uint64_t)icount * 4 + 4, 4);
            free(e);
        }
    } else {
        uint32_t itype = (uint32_t)r->x[1];
        uint64_t iaddr = r->x[3];
        base_vertex = (int32_t)r->x[4];
        base_inst = (uint32_t)r->x[5];
        inst = (uint32_t)r->x[6] ? (uint32_t)r->x[6] : 1;
        const void *src = (const void *)GP(iaddr);
        FC_MEM(iaddr, (uint64_t)count * (itype == 0 ? 1 : itype == 1 ? 2 : 4));
        uint32_t restart = st.prim_restart ? st.restart_index : 0xFFFFFFFFu;
        if (native && itype != 0) {
            uint32_t isz = itype == 1 ? 2 : 4;
            itype_vk = itype == 1 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32;
            icount = count;
            if (ind.on) {  // (GPU-written arguments: the window the arguments in memory now ask for, at least 1 MB)
                uint64_t need = 1ull << 20;
                for (uint32_t i = 0; i < ind.n && i < 4096; i++) {
                    const uint32_t *a = (const uint32_t *)GP(ind.addr + (uint64_t)i * ind.stride);
                    uint64_t e = ((uint64_t)a[0] + a[2]) * isz;
                    if (e > need && e < (1ull << 30)) need = e;
                }
                while (need & (need - 1)) need += need & -need;
                bool ok = false;
                for (; need >= (1ull << 16) && !ok; need >>= 1) ok = guest_mem(iaddr, need, &ib.buf, &ib.off, false);
                if (!ok) { SKIP_DRAW("indirect: index buffer out of reach"); return; }
                max_index = 0x7FFFFFF;
            } else if (iaddr % isz == 0 && guest_direct(iaddr, (uint64_t)count * isz, &ib.buf, &ib.off)) {
                scan_src = src; scan_isz = isz; scan_restart = restart;  // max_index only if a stream gets copied
            } else {
                ib = UPK(UPK_IDX, vk_transient_copy(src, (uint64_t)count * isz + 4, 4));
                if (isz == 2) { const uint16_t *s = src; for (uint32_t i = 0; i < count; i++) if (s[i] > max_index && s[i] != (uint16_t)restart) max_index = s[i]; }
                else { const uint32_t *s = src; for (uint32_t i = 0; i < count; i++) if (s[i] > max_index && s[i] != restart) max_index = s[i]; }
            }
        } else if (native) {  // 8-bit indices: widen to 16
            ib = vk_transient((uint64_t)count * 2 + 4, 4);
            uint16_t *w = ib.ptr;
            const uint8_t *s = src;
            for (uint32_t i = 0; i < count; i++) { w[i] = s[i] == 0xFF && st.prim_restart ? 0xFFFF : s[i]; if (s[i] > max_index && w[i] != 0xFFFF) max_index = s[i]; }
            itype_vk = VK_INDEX_TYPE_UINT16;
            icount = count;
        } else {
            uint32_t *e = expand_indices(mode, count, src, (int)itype, 0, &icount);
            for (uint32_t i = 0; i < icount; i++) if (e[i] > max_index) max_index = e[i];
            ib = vk_transient_copy(e, (uint64_t)icount * 4 + 4, 4);
            free(e);
        }
        if (!scan_src) {
            max_index += 1;
            if (base_vertex > 0) max_index += (uint32_t)base_vertex;
        }
    }
    if (use_index && ss_need(SS_IB, ss.ib == ib.buf && ss.io == ib.off && ss.it == itype_vk)) {
        ss.ib = ib.buf; ss.io = ib.off; ss.it = itype_vk;
        rc_ib(ib.buf, ib.off, itype_vk);
    }

    // ---- vertex streams: the range this draw can read, copied once per submission
    for (int s = 0; s < 17; s++) {
        if (!(k.used_streams & (1u << s))) continue;
        VkSpan sp;
        if (s == ZERO_BINDING) {
            static const float zero[4] = {0, 0, 0, 1};
            sp = vk_transient_copy(zero, 16, 16);
        } else {
            Range v = st.vbuf[s];
            VkBuffer dbuf;
            VkDeviceSize doff;
            // A stream read in place is bound with the size the game gave it: reads past it (indices reaching further, as
            // the console's vertex limit allows) stay inside it (robust buffer access), never past the heap's import. It
            // used to scan every index on the CPU to choose between reading in place and copying: ~1.8 ms of BotW's frame.
            if (v.addr && v.size && guest_direct(v.addr, v.size, &dbuf, &doff)) {
                VkDeviceSize vsz = v.size;
                if (ss_on && (ss.vb_known >> s & 1) && ss.vb[s] == dbuf && ss.vo[s] == doff && ss.vsz[s] == vsz) continue;
                ss.vb[s] = dbuf; ss.vo[s] = doff; ss.vsz[s] = vsz; ss.vb_known |= 1u << s;
                rc_vb2((uint32_t)s, dbuf, doff, vsz);
                continue;
            }
            if (scan_src) {  // copying after all: the index scan bounds the copy
                if (scan_isz == 2) { const uint16_t *q = scan_src; for (uint32_t i = 0; i < icount; i++) if (q[i] > max_index && q[i] != (uint16_t)scan_restart) max_index = q[i]; }
                else { const uint32_t *q = scan_src; for (uint32_t i = 0; i < icount; i++) if (q[i] > max_index && q[i] != scan_restart) max_index = q[i]; }
                max_index += 1;
                if (base_vertex > 0) max_index += (uint32_t)base_vertex;
                scan_src = NULL;
            }
            uint64_t stride = k.stride[s], need;
            if (!stride) need = 256;
            else if (k.divisor[s]) need = ((uint64_t)base_inst + inst + k.divisor[s] - 1) / k.divisor[s] * stride + 256;
            else need = (uint64_t)max_index * stride + 256;
            if (v.size && need > v.size) need = v.size;
            if (!v.addr) { static const uint8_t zero[256]; sp = vk_transient_copy(zero, 256, 16); }
            else sp = UPK(UPK_VTX, guest_copy(v.addr, need ? need : 16));
        }
        VkDeviceSize off = sp.off;
        if (ss_on && (ss.vb_known >> s & 1) && ss.vb[s] == sp.buf && ss.vo[s] == off && ss.vsz[s] == VK_WHOLE_SIZE) continue;
        ss.vb[s] = sp.buf; ss.vo[s] = off; ss.vsz[s] = VK_WHOLE_SIZE; ss.vb_known |= 1u << s;
        rc_vb((uint32_t)s, sp.buf, off);
    }

    if (prof) prof_vtx += SDL_GetTicksNS() - prof_t2_;
    if (occ_draw_records()) occ_before_draw();  // (a counter's query begins, a conditional applies)
    // ---- draw
    // Instanced draws with item spots among their instances (bushsanity: bushes are drawn in batches, each instance's
    // model matrix in vertex storage buffer 0, indexed by instance id): drawn as runs of instances, gold runs tinted
    // (as renderer.m; gl_InstanceIndex includes the base instance, so a run [b + k, b + k + n) draws exactly those).
    enum { MAX_RUNS = 64 };
    uint32_t run_at[MAX_RUNS], run_n[MAX_RUNS];
    bool run_gold[MAX_RUNS];
    int nruns = 0;
    if (pr->uses_tint && inst > 1 && st.sbuf[0][0].addr) {
        extern bool pot_glow_active(void);
        extern bool pot_instance_gold(const float *m);
        uint64_t recs = st.sbuf[0][0].size / 64;
        if (pot_glow_active() && (uint64_t)base_inst + inst <= recs) {
            const float *m = (const float *)GP(st.sbuf[0][0].addr);
            for (uint32_t i = 0; i < inst; i++) {
                bool g = pot_instance_gold(m + (size_t)(base_inst + i) * 16);
                if (nruns && run_gold[nruns - 1] == g) { run_n[nruns - 1]++; continue; }
                if (nruns == MAX_RUNS) { nruns = 0; break; }  // (too fragmented: draw as is)
                run_at[nruns] = i; run_n[nruns] = 1; run_gold[nruns] = g; nruns++;
            }
            if (nruns == 1 && !run_gold[0]) nruns = 0;
        }
    }
    if (!nruns) { run_at[0] = 0; run_n[0] = inst; nruns = 1; run_gold[0] = false; }
    for (int ri = 0; ri < nruns; ri++) {
        if (nruns > 1 || run_gold[0]) {  // this run's tint: a fragment set of its own
            float rtint[8] = {0};
            extern void pot_gold_tint(float tint[8]);
            if (run_gold[ri]) pot_gold_tint(rtint);
            VkDescriptorBufferInfo rsup = support_info(pr->vi, pr->fi, rs0, rtint);  // (the support buffer: set 0)
            stage_sets(pr, 0, 1, (const NxStage *[]){pr->vi}, (Cbufs *[]){&vcb}, &rsup, (const VkDescriptorImageInfo *[]){vii}, NULL);
        }
        if (g_debug_frame && getenv("NX_DEBUG_DATA"))
            LOG("[draw]   issue %s count %u inst %u first %u base vertex %d base inst %u\n", use_index ? "indexed" : "arrays",
                use_index ? icount : count, run_n[ri], use_index ? 0 : first, (int)(use_index ? base_vertex : 0),
                base_inst + run_at[ri]);
        if (ind.on) {
            RqInd q = {.n = ind.n, .stride = ind.stride, .indexed = use_index};
            if (!guest_mem(ind.addr, (uint64_t)ind.stride * (ind.n - 1) + (use_index ? 20 : 16), &q.b, &q.o, false) ||
                (ind.count_addr && !guest_mem(ind.count_addr, 4, &q.cb, &q.co, false))) {
                SKIP_DRAW("indirect: arguments out of reach");
                return;
            }
            rc_drawind(&q);
        } else if (mesh_groups) rc_drawmesh(mesh_groups);
        else if (!use_index) rc_draw(count, run_n[ri], first, base_inst + run_at[ri]);
        else rc_drawi(icount, run_n[ri], base_vertex, base_inst + run_at[ri]);
    }
    gdraw_mapped_line = 0;
    {   // NX_VK_CLEAR_AFTER=<fs code address>: red over that program's pass right after its draws (debug)
        static uint64_t at = ~0ull;
        if (at == ~0ull) { const char *e = getenv("NX_VK_CLEAR_AFTER"); at = e ? strtoull(e, NULL, 16) : 0; }
        if (at && st.program->stages[1].code_addr == at) {
            VkClearAttachment ca = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .colorAttachment = 0,
                                    .clearValue.color.float32 = {1, 0, 0, 1}};
            VkClearRect cr = {.rect = {{0, 0}, {pass_w, pass_h}}, .layerCount = 1};
            vkCmdClearAttachments(vk_cmd(), 1, &ca, 1, &cr);
            LOG("[clear-after] %ux%u ncolor %u fmt %d\n", pass_w, pass_h, pass_ncolor, (int)pass_color[0]);
        }
    }
    stat_draws++;
    cum_draws++;
    if (g_gpuprof_frame && gp_n) {
        if (!gp_draws[gp_n - 1]) {  // first draw of the row: its fragment shader hash
            size_t l = strlen(gp_label[gp_n - 1]);
            snprintf(gp_label[gp_n - 1] + l, sizeof gp_label[0] - l, ", first fs %016llx", (unsigned long long)g_cur_fs_hash);
        }
        gp_draws[gp_n - 1]++;
        static int per_draw = -1;  // NX_FRAME_GPUPROF=2: a mark after every draw too (what each draw costs on the GPU)
        if (per_draw < 0) per_draw = getenv("NX_FRAME_GPUPROF") && atoi(getenv("NX_FRAME_GPUPROF")) == 2;
        if (per_draw) gp_mark(vk_cmd(), "  after draw %llu: %s count %llu inst %llu", (unsigned long long)cum_draws, indexed ? "indexed" : "arrays",
                              (unsigned long long)r->x[2], (unsigned long long)(indexed ? r->x[6] : r->x[4]));
    }
}

static void debug_draw(Prog *pr, CmdRec *r, bool indexed) {
    LOG("[draw] %s inst %llu mode %llu count %llu prog %016llx vs=%llx fs=%llx | vs cb %#x fs cb %#x | rt %d", indexed ? "e" : "a",
        (unsigned long long)(indexed ? r->x[6] : r->x[4]), (unsigned long long)r->x[0], (unsigned long long)r->x[2],
        (unsigned long long)pr->key, (unsigned long long)st.program->stages[0].code_addr, (unsigned long long)st.program->stages[1].code_addr,
        pr->vi->cbuf_mask, pr->fi ? pr->fi->cbuf_mask : 0, st.rt.ncolor);
    for (int i = 0; i < st.rt.ncolor; i++)
        if (st.rt.color[i]) {
            LOG(" %ux%u/f%#x %p", st.rt.color[i]->width, st.rt.color[i]->height, st.rt.color[i]->format, (void *)st.rt.color[i]);
            if (st.rt.has_cview[i]) {
                const NvnTextureView *v = &st.rt.cview[i];
                LOG(" view(mask %#x fmt %#x lv %u+%u ly %u+%u)", v->setmask, v->format, v->base_level, v->num_levels,
                    v->min_layer, v->num_layers);
            }
        }
    if (st.rt.depth) LOG(" d%#x %p", st.rt.depth->format, (void *)st.rt.depth);
    LOG(" | vp %.0f %.0f %.0f %.0f | attrs %#x blend %#x ds %02x%02x%02x poly %02x%02x chmask %08x\n", st.viewport[0][0], st.viewport[0][1],
        st.viewport[0][2], st.viewport[0][3], pr->vi->attr_mask, st.color_state[0], st.ds[0], st.ds[1], st.ds[2], st.poly[0], st.poly[1],
        st.channel_mask);
    if (indexed && getenv("NX_DEBUG_DATA") && r->x[3]) {  // index type (0 u8, 1 u16, 2 u32), address, the first indices
        const uint8_t *ib = (const uint8_t *)GP(r->x[3]);
        uint32_t t = (uint32_t)r->x[1], ix[3];
        for (int i = 0; i < 3; i++) ix[i] = t == 0 ? ib[i] : t == 1 ? ((const uint16_t *)ib)[i] : ((const uint32_t *)ib)[i];
        LOG("[draw]   index type %u at %llx: %u %u %u\n", t, (unsigned long long)r->x[3], ix[0], ix[1], ix[2]);
    }
    if (indexed && ENV("NX_DEBUG_POS")) debug_positions(r);
    if (getenv("NX_DEBUG_DATA")) {  // vertex streams 0-1 and fragment cbufs: the first floats
        for (int s = 0; s < 2; s++) {
            if (!st.vbuf[s].addr) continue;
            const float *v = (const float *)GP(st.vbuf[s].addr);
            LOG("[draw]   vbuf%d %llx size %llu:", s, (unsigned long long)st.vbuf[s].addr, (unsigned long long)st.vbuf[s].size);
            for (int k = 0; k < 16; k++) LOG(" %.4g", v[k]);
            LOG("\n");
        }
        for (int c = 3; c < 21; c++) {  // (hardware cbuf c = the game's uniform buffer slot c - 3)
            Range ub = st.ubuf[1][c - 3];
            if (!pr->fi || !((pr->fi->cbuf_mask >> c) & 1)) continue;
            if (!ub.addr) { LOG("[draw]   fcb%d (slot %d): not bound\n", c, c - 3); continue; }
            const float *u = (const float *)GP(ub.addr);
            LOG("[draw]   fcb%d (slot %d) %llx size %u:", c, c - 3, (unsigned long long)ub.addr, (unsigned)ub.size);
            for (int k = 0; k < 96 && k * 4 < (int)ub.size; k++) LOG(" %.6g", u[k]);
            LOG("\n");
        }
        for (int i = 0; i < 16; i++)  // vertex storage buffers
            if (st.sbuf[0][i].addr) {
                const float *u = (const float *)GP(st.sbuf[0][i].addr);
                LOG("[draw]   vsbuf%d %llx size %llu:", i, (unsigned long long)st.sbuf[0][i].addr, (unsigned long long)st.sbuf[0][i].size);
                for (int k = 0; k < 32 && k * 4 < (int)st.sbuf[0][i].size; k++) LOG(" %.6g", u[k]);
                LOG("\n");
            }
        for (int sg = 0; sg < 2; sg++) {  // each stage's storage buffers as the shader binds them: descriptor slot, address, size, first words
            const NxStage *si = sg ? pr->fi : pr->vi;
            Cbufs cb = {.stage = sg};
            for (int i = 0; si && i < si->nsbuf; i++) {
                uint64_t addr, size;
                sbuf_info(&cb, &si->sbuf[i], &addr, &size);
                LOG("[draw]   %ssb binding %u (cbuf %u word %u) -> %llx size %llu%s:", sg ? "f" : "v", si->sbuf[i].binding, si->sbuf[i].cb_slot,
                    si->sbuf[i].cb_offset, (unsigned long long)addr, (unsigned long long)size, si->sbuf[i].write ? " (written)" : "");
                if (addr >= HEAP_BASE && size) {
                    const uint32_t *wd = (const uint32_t *)GP(addr);
                    uint64_t nz = 0, nw = size / 4;
                    for (uint64_t k = 0; k < nw; k++) nz += wd[k] != 0;
                    LOG(" [%llu of %llu words nonzero]", (unsigned long long)nz, (unsigned long long)nw);
                    for (int k = 0; k < 16 && k * 4 < (int)size; k++) LOG(" %x", wd[k]);
                }
                LOG("\n");
            }
        }
        for (int c = 3; c < 21; c++) {  // vertex cbufs, the same way
            Range ub = st.ubuf[0][c - 3];
            if (!((pr->vi->cbuf_mask >> c) & 1) || !ub.addr) continue;
            const float *u = (const float *)GP(ub.addr);
            LOG("[draw]   vcb%d (slot %d) %llx size %u:", c, c - 3, (unsigned long long)ub.addr, (unsigned)ub.size);
            for (int k = 0; k < 48 && k * 4 < (int)ub.size; k++) LOG(" %.6g", u[k]);
            LOG("\n");
        }
    }
    for (int s = 0; s < 2; s++) {  // vertex ("vtex") and fragment ("tex") textures: guest size / format, allocation, scale
        const NxStage *si = s ? pr->fi : pr->vi;
        for (int i = 0; si && i < si->ntex && i < 64; i++) {
            NvnTexture *t = shader_texture_object(s, &si->tex[i]);
            const TexBackend *b = t ? (const TexBackend *)t->backend : NULL;
            if (!t) {
                if (si->tex[i].is_image) {  // an image binding: its texture's contents, read back
                    Cbufs ic = {.stage = s};
                    uint32_t iid = tex_packed_id(&ic, &si->tex[i], 0), itic = iid & 0xFFFFF;
                    if (iid && st.tpool && itic < (uint32_t)st.tpool->count && ((NvnTexEntry *)st.tpool->entries)[itic].tex)
                        vk_log_image_contents(((NvnTexEntry *)st.tpool->entries)[itic].tex, si->tex[i].image_store ? "store" : "load");
                }
                LOG("[draw]   %stex%d: none (type %u) binding %u array %u cbuf %u word %#x handle_type %u separate %d type %#x\n", s ? "" : "v", i,
                    si->tex[i].textype, si->tex[i].binding, si->tex[i].array, si->tex[i].cbuf, si->tex[i].offset, si->tex[i].handle_type,
                    si->tex[i].separate, si->tex[i].type);
                continue;
            }
            LOG("[draw]   %stex%d: %p %ux%u f%#x lv %u -> %ux%u scale %.4f %.4f%s type %u\n", s ? "" : "v", i, (void *)t, t->width,
                t->height, t->format, b ? b->levels : 0, b ? b->width : 0, b ? b->height : 0, b ? b->sx : 0, b ? b->sy : 0,
                b && b->scalable ? " scalable" : "", si->tex[i].textype);
            if (b) LOG("[draw]   %stex%d backend: vkfmt %d vklevels %u layers %u usage %#x gpu_owned %d uploaded %d dynamic %d replaced %llx tp %d scalable %d\n",
                       s ? "" : "v", i, (int)b->format, b->levels, b->layers, b->usage, b->gpu_owned, b->uploaded, b->dynamic,
                       (unsigned long long)b->replaced, b->tp, b->scalable);
            if (si->tex[i].array > 1) LOG("[draw]   %stex%d is an array of %u: binding %u cbuf %u word %u handle_type %u separate %d type %#x\n", s ? "" : "v", i,
                                          si->tex[i].array, si->tex[i].binding, si->tex[i].cbuf, si->tex[i].offset, si->tex[i].handle_type,
                                          si->tex[i].separate, si->tex[i].type);
            void vk_log_tex_contents(NvnTexture *t);
            if (t->depth > 1) vk_log_tex_contents(t);
        }
    }
}

// ================================================================== texture copies
typedef struct { uint64_t tex; NvnTextureView view; uint8_t has_view; int32_t region[6]; } TexRefRec;

static void copy_region_dims(NvnTexture *t, const TexRefRec *ref, const FormatInfo **fi, int32_t rg[6], int *level,
                             uint64_t *row, uint64_t *img) {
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
    snap_reason = "buf2tex"; snapshots_invalidate(NULL);
    NvnTexture *t = (NvnTexture *)(uintptr_t)dst->tex;
    if (!t || !src) return;
    static int nlog3d;
    if ((t->depth > 1 || t->target == 2) && nlog3d++ < 32)
        LOG("[copy] buffer %llx -> tex %ux%ux%u target %u f%#x at %llx\n", (unsigned long long)src, t->width, t->height, t->depth,
            t->target, t->format, (unsigned long long)t->addr);
    alias_before_write(t, 0, "upload");
    storage_sync(t);
    storage_written(t);
    vk_end_pass();
    extern void vk_texpack_drop(NvnTexture *t);
    vk_texpack_drop(t);  // (a texture pack image takes no copies: the guest's image)
    const FormatInfo *fi;
    int32_t rg[6];
    int level;
    uint64_t row, img;
    copy_region_dims(t, dst, &fi, rg, &level, &row, &img);
    if (!fi || !fi->bpb) return;
    if (ENV("NX_LOG_BUF2TEX") && (strcmp(ENV("NX_LOG_BUF2TEX"), "3d") || t->target == 2)) {  // (debug) where each buffer ->
        static int nlog;                                          // texture copy reads from (=3d: the 3D textures' only)
        const uint8_t *p = (const uint8_t *)GP(src);
        if (nlog++ < 400)
            LOG("[buf2tex] src %llx -> %ux%ux%u fmt %#x region %d %d %d %dx%dx%d view layer %d row %llu image %llu (set %llu/%llu): "
                "%02x %02x %02x %02x\n",
                (unsigned long long)src, t->width, t->height, t->depth, t->format, rg[0], rg[1], rg[2], rg[3], rg[4], rg[5],
                dst->has_view && (dst->view.setmask & 2) ? dst->view.min_layer : -1, (unsigned long long)row, (unsigned long long)img,
                (unsigned long long)st.copy_row_stride, (unsigned long long)st.copy_image_stride, p[0], p[1], p[2], p[3]);
    }
    // Prior CPU contents uploaded first - except ASTC, which the CPU would decode (every level) from storage Unreal never
    // fills (it streams each level with these copies): chickenrun's boot spent 10-50 s at a time there with no frame
    if (vk_format(t->format) >= VK_FORMAT_ASTC_4x4_UNORM_BLOCK && vk_format(t->format) <= VK_FORMAT_ASTC_12x12_SRGB_BLOCK)
        renderer_mark_gpu_owned(t);
    TexBackend *b = vk_tex(t, false);
    renderer_mark_gpu_owned(t);
    if (b->aspect == (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) return;
    if (b->astc_bw) {  // blocks (linear rows in the buffer) -> RGBA8 texels on the CPU, as upload_texture does: Chicken
        // Run streams its UI icons this way (256x256 ASTC), magenta while skipped
        if (rg[0] < 0 || rg[1] < 0 || rg[2] < 0 || rg[3] <= 0 || rg[4] <= 0 || rg[5] <= 0 || (uint32_t)level >= b->levels) return;
        uint32_t lw = b->width >> level ? b->width >> level : 1, lh = b->height >> level ? b->height >> level : 1;
        if ((uint32_t)rg[0] >= lw || (uint32_t)rg[1] >= lh) return;
        uint32_t w = (uint32_t)rg[3], h = (uint32_t)rg[4];
        if (rg[0] + w > lw) w = lw - (uint32_t)rg[0];
        if (rg[1] + h > lh) h = lh - (uint32_t)rg[1];
        uint32_t wb = (w + fi->bw - 1) / fi->bw, hb = (h + fi->bh - 1) / fi->bh;
        uint32_t dw = wb * fi->bw, dh = hb * fi->bh;  // the decode covers whole blocks
        bool arr = b->layers > 1 && b->depth == 1;
        uint32_t layer0 = (uint32_t)rg[2] + (dst->has_view && (dst->view.setmask & 2) ? dst->view.min_layer : 0);
        uint32_t zmax = arr ? b->layers : b->depth, z0 = arr ? layer0 : (uint32_t)rg[2];  // (no layers / slices past the image)
        if (z0 >= zmax) return;
        uint32_t nz = (uint32_t)rg[5] < zmax - z0 ? (uint32_t)rg[5] : zmax - z0;
        FC_MEM(src, (uint64_t)(nz - 1) * img + (uint64_t)(hb - 1) * row + (uint64_t)wb * 16);
        VkCommandBuffer cb = vk_cmd();
        vk_full_barrier(cb);
        uint8_t *blocks = malloc((uint64_t)wb * hb * 16);
        for (uint32_t z = 0; z < nz; z++) {
            for (uint32_t y = 0; y < hb; y++)
                memcpy(blocks + (uint64_t)y * wb * 16, (const uint8_t *)GP(src + (uint64_t)z * img + (uint64_t)y * row), wb * 16);
            VkSpan s;
            if (b->astc_bc) {   // (block rows spread over the decode pool, BC3 out)
                s = vk_transient((uint64_t)dw * dh, 16);
                { uint64_t dt0 = SDL_GetTicksNS(); astc_bc_fetch(blocks, (size_t)wb * hb * 16, dw, dh, fi->bw, fi->bh, b->astc_srgb, s.ptr); uint64_t dms = (SDL_GetTicksNS() - dt0) / 1000000; static uint64_t dsum, dn; dsum += dms; dn++; if (dms >= 50) LOG("[astc] copy took %llu ms: %ux%u (sum %llu ms, %llu copies)\n", (unsigned long long)dms, dw, dh, (unsigned long long)dsum, (unsigned long long)dn); }
            } else {
                s = vk_transient((uint64_t)dw * dh * 4, 16);
                astc_decode_ldr(blocks, dw, dh, fi->bw, fi->bh, b->astc_srgb, s.ptr);
            }
            VkBufferImageCopy c = {.bufferOffset = s.off, .bufferRowLength = dw, .bufferImageHeight = dh,
                                   .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, (uint32_t)level, arr ? layer0 + z : 0, 1},
                                   .imageOffset = {rg[0], rg[1], arr ? 0 : rg[2] + (int32_t)z},
                                   .imageExtent = {w, h, 1}};
            vkCmdCopyBufferToImage(cb, s.buf, b->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
        }
        free(blocks);
        return;
    }
    bool array = b->layers > 1 && b->depth == 1;
    // (an array's layer: the view's first layer + the region's z)
    uint32_t layer = array ? (uint32_t)rg[2] + (dst->has_view && (dst->view.setmask & 2) ? dst->view.min_layer : 0) : 0;
    uint32_t hb = ((uint32_t)rg[4] + fi->bh - 1) / fi->bh, wb = ((uint32_t)rg[3] + fi->bw - 1) / fi->bw;
    uint32_t out_bpb = fi->bpb == 3 ? 4 : fi->bpb;
    uint32_t nz = (uint32_t)rg[5];
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    uint64_t out_row = (uint64_t)wb * out_bpb;
    FC_MEM(src, (uint64_t)(nz - 1) * img + (uint64_t)(hb - 1) * row + (uint64_t)wb * fi->bpb);
    VkSpan s = vk_transient(out_row * hb * nz, 16);
    for (uint32_t z = 0; z < nz; z++)
        for (uint32_t y = 0; y < hb; y++) {
            const uint8_t *sr = (const uint8_t *)GP(src + (uint64_t)z * img + (uint64_t)y * row);
            uint8_t *dr = (uint8_t *)s.ptr + ((uint64_t)z * hb + y) * out_row;
            if (out_bpb == fi->bpb) memcpy(dr, sr, out_row);
            else for (uint32_t x = 0; x < wb; x++) { memcpy(dr + x * 4, sr + x * 3, 3); dr[x * 4 + 3] = 255; }
        }
    VkBufferImageCopy c = {.bufferOffset = s.off, .bufferRowLength = wb * fi->bw, .bufferImageHeight = hb * fi->bh,
                           .imageSubresource = {b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : b->aspect,
                                                (uint32_t)level, layer, array ? nz : 1},
                           .imageOffset = {rg[0], rg[1], array ? 0 : rg[2]},
                           .imageExtent = {(uint32_t)rg[3], (uint32_t)rg[4], array ? 1 : nz}};
    vkCmdCopyBufferToImage(cb, s.buf, b->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
}

// Into any guest memory the CPU can reach - the heap, or the alias region (Unreal's GPU memory pools): Pikmin 4 reads
// its eye adaptation back into a buffer there (FRHIGPUTextureReadback, mapped a few frames later) for the pre-exposure
// of the frames after. Skipped (once "dst < HEAP_BASE"), PreExposure was whatever that memory held (8.7e6, 2.9e10,
// 7.5e-17): scenes saturated and tone-mapped to black, or went dark, in flashes.
static void copy_texture_to_buffer(const TexRefRec *src, uint64_t dst) {
    NvnTexture *t = (NvnTexture *)(uintptr_t)src->tex;
    if (!t || !dst) return;
    {   // NX_LOG_READBACK=1: every GPU -> CPU texture readback (the CPU reading what the GPU drew): the first 400, with the
        // present count - what the game reads back, and when (idle vs moving)
        static int on = -1, n;
        if (on < 0) on = getenv("NX_LOG_READBACK") != NULL;
        extern uint64_t renderer_present_count(void);
        if (on && n++ < 400)
            LOG("[readback] frame %llu: %ux%ux%u f%#x levels %u (view level %d layer %d) region %d,%d,%d %dx%dx%d -> %llx\n",
                (unsigned long long)renderer_present_count(), t->width, t->height, t->layout.layers, t->format, t->levels,
                src->has_view && (src->view.setmask & 1) ? (int)src->view.base_level : -1,
                src->has_view && (src->view.setmask & 2) ? (int)src->view.min_layer : -1, src->region[0], src->region[1],
                src->region[2], src->region[3], src->region[4], src->region[5], (unsigned long long)dst);
    }
    if (ENV("NX_LOG_RT_ADDR")) {  // (debug) readbacks of the watched storage (the CPU reading what the GPU drew)
        uint64_t w = strtoull(ENV("NX_LOG_RT_ADDR"), NULL, 16);
        if (t->addr && t->addr < w + 0x800000 && t->addr + tegra_total_size(&t->layout) > w)
            LOG("[rt] readback: %ux%ux%u f%#x (view level %d layer %d) region %d,%d,%d %dx%dx%d -> %llx\n", t->width, t->height,
                t->layout.layers, t->format, src->has_view && (src->view.setmask & 1) ? src->view.base_level : -1,
                src->has_view && (src->view.setmask & 2) ? src->view.min_layer : -1, src->region[0], src->region[1],
                src->region[2], src->region[3], src->region[4], src->region[5], (unsigned long long)dst);
    }
    storage_sync(t);
    t = alias_read(t);
    vk_end_pass();
    const FormatInfo *fi;
    int32_t rg[6];
    int level;
    uint64_t row, img;
    copy_region_dims(t, src, &fi, rg, &level, &row, &img);
    if (!fi || !fi->bpb || fi->bpb == 3 || row % fi->bpb) return;
    TexBackend *b = vk_tex(t, false);
    float tsx, tsy;
    renderer_texture_scale(t, &tsx, &tsy);
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    VkImage srcimg = b->image;
    VmaAllocation small_mem = NULL;
    if ((tsx != 1 || tsy != 1) && level == 0 && !renderer_format_is_depth(t->format)) {
        // the CPU expects guest-sized texels: filter the scaled allocation down first
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = b->format,
                                .extent = {t->width, t->height, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                                .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &srcimg, &small_mem, NULL));
        vk_image_init_layout(cb, srcimg, VK_IMAGE_ASPECT_COLOR_BIT);
        VkImageBlit bl = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .srcOffsets = {{0, 0, 0}, {(int32_t)b->width, (int32_t)b->height, 1}},
                          .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstOffsets = {{0, 0, 0}, {(int32_t)t->width, (int32_t)t->height, 1}}};
        vkCmdBlitImage(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, srcimg, VK_IMAGE_LAYOUT_GENERAL, 1, &bl, VK_FILTER_LINEAR);
        vk_full_barrier(cb);
    }
    bool array = b->layers > 1 && b->depth == 1;
    uint32_t nz = (uint32_t)rg[5];
    uint64_t total = img * nz;
    if (!os_readable(dst, total)) {
        static int nlog;
        if (nlog++ < 8) LOG("[vk] texture -> buffer readback into %llx + %llu: not guest memory, dropped\n", (unsigned long long)dst,
                            (unsigned long long)total);
        if (small_mem) vmaDestroyImage(g_vk.vma, srcimg, small_mem);
        return;
    }
    VkSpan out = vk_readback(total);
    VkBufferImageCopy c = {.bufferOffset = out.off, .bufferRowLength = (uint32_t)(row / fi->bpb) * fi->bw,
                           .bufferImageHeight = (uint32_t)(img / row) * fi->bh,
                           .imageSubresource = {b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : b->aspect,
                                                (uint32_t)level, array ? (uint32_t)rg[2] + (src->has_view && (src->view.setmask & 2) ? src->view.min_layer : 0) : 0, array ? nz : 1},
                           .imageOffset = {rg[0], rg[1], array ? 0 : rg[2]},
                           .imageExtent = {(uint32_t)rg[3], (uint32_t)rg[4], array ? 1 : nz}};
    vkCmdCopyImageToBuffer(cb, srcimg, VK_IMAGE_LAYOUT_GENERAL, out.buf, 1, &c);
    wait_why = "texture -> buffer readback";
    renderer_flush();  // the CPU may read the result right after the fence
    FC_MEM(dst, total);
    memcpy((void *)GP(dst), out.ptr, total);
    if (small_mem) vmaDestroyImage(g_vk.vma, srcimg, small_mem);
}

static bool dlss_resolve(const TexRefRec *src, const TexRefRec *dst, uint64_t flags);
static const TexRefRec *dlss_mv, *dlss_depth;  // (set by the command for dlss_resolve)
static float dlss_mv_scale[2];
static void copy_texture(const TexRefRec *src, const TexRefRec *dst, uint64_t flags) {
    snap_reason = "tex2tex"; snapshots_invalidate(NULL);
    NvnTexture *st_ = (NvnTexture *)(uintptr_t)src->tex, *dt = (NvnTexture *)(uintptr_t)dst->tex;
    if (!st_ || !dt) return;
    if (flags & 0x10) {  // (cmdbuf.c nvnCommandBufferEvaluateDlss: the DLSS stand-in - a temporal resolve, else a stretch)
        if (dlss_resolve(src, dst, flags)) return;
        flags &= 0xFFFFFFFFull & ~0x10ull;
    }
    if (dt->backend && ((TexBackend *)dt->backend)->sparse_id && getenv("NX_LOG_SPCOPY")) {
        LOG("[spcopy] f%llu src %ux%u fmt %x dst pool %llx fmt %x lv %d ly %d region %d,%d,%d %dx%dx%d\n", (unsigned long long)renderer_present_count(),
            st_->width, st_->height, st_->format, (unsigned long long)(dt->pool ? dt->pool->obj : 0), dt->format,
            dst->has_view && (dst->view.setmask & 1) ? dst->view.base_level : 0, dst->has_view && (dst->view.setmask & 2) ? dst->view.min_layer : 0,
            dst->region[0], dst->region[1], dst->region[2], dst->region[3], dst->region[4], dst->region[5]);
    }
    if (dt->backend && ((TexBackend *)dt->backend)->sparse_shift) {  // (the level this image doesn't keep)
        uint32_t lv = dst->has_view && (dst->view.setmask & 1) ? dst->view.base_level : 0;
        if (lv < ((TexBackend *)dt->backend)->sparse_shift) return;
    }
    static int nlog3d;
    if (dt->target == 2 && nlog3d++ < 32)  // (volumes: a line each, the first 32)
        LOG("[copy] tex %ux%ux%u f%#x at %llx -> %ux%ux%u target %u f%#x at %llx region %d,%d,%d %dx%dx%d\n", st_->width, st_->height,
            st_->depth, st_->format, (unsigned long long)st_->addr, dt->width, dt->height, dt->depth, dt->target, dt->format,
            (unsigned long long)dt->addr, dst->region[0], dst->region[1], dst->region[2], dst->region[3], dst->region[4], dst->region[5]);
    if (ENV("NX_LOG_RT_ADDR")) {  // (debug) copies into the watched storage (begin_pass's NX_LOG_RT_ADDR)
        uint64_t w = strtoull(ENV("NX_LOG_RT_ADDR"), NULL, 16);
        if (dt->addr && dt->addr < w + 0x800000 && dt->addr + tegra_total_size(&dt->layout) > w)
            LOG("[rt] copy: %ux%ux%u f%#x target %u flags %#x at %llx (view layer %d) -> %ux%u f%#x target %u at %llx (view layer %d) "
                "region %d,%d,%d %dx%dx%d\n", st_->width, st_->height, st_->layout.layers, st_->format, st_->target, st_->flags,
                (unsigned long long)st_->addr, src->has_view && (src->view.setmask & 2) ? src->view.min_layer : -1, dt->width,
                dt->height, dt->format, dt->target, (unsigned long long)dt->addr,
                dst->has_view && (dst->view.setmask & 2) ? dst->view.min_layer : -1, dst->region[0], dst->region[1], dst->region[2],
                dst->region[3], dst->region[4], dst->region[5]);
    }
    vk_end_pass();
    if (dl_on == 2) renderer_flush();  // (NX_VK_DEVLOST_TRACE=2: each copy its own submission, waited on)
    gp_mark(vk_cmd(), "copy texture %ux%u -> %ux%u", st_->width, st_->height, dt->width, dt->height);
    dl_note("copy texture %ux%u f%#x -> %ux%u f%#x (%p -> %p)", st_->width, st_->height, st_->format, dt->width, dt->height,
            dt->format, (void *)st_, (void *)dt);
    dl_cp(vk_cmd());
    vk_texwrite_note("copy to", dt->width, dt->height, 0);
    if (ENV("NX_LOG_RT_LIST")) {  // (debug) each texture copied into, once (cmdbuf.c lists the render targets)
        static NvnTexture *seen[512];
        static int nseen;
        int k = 0;
        while (k < nseen && seen[k] != dt) k++;
        if (k == nseen && nseen < 512) {
            seen[nseen++] = dt;
            LOG("[rtlist] copydst %ux%ux%u fmt %#x flags %#x levels %u addr %llx pool flags %#x stride %llu (from %ux%u fmt %#x flags %#x)\n",
                dt->width, dt->height, dt->depth, dt->format, dt->flags, dt->levels, (unsigned long long)dt->addr,
                dt->pool ? dt->pool->flags : 0, (unsigned long long)dt->stride, st_->width, st_->height, st_->format, st_->flags);
        }
    }
    TexBackend *s = vk_tex(st_, false), *d = vk_tex(dt, true);
    renderer_mark_gpu_owned(dt);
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
    dlv -= d->sparse_shift;  // (sparse.c: an ASTC terrain texture keeps the levels from 1; level 0 returned above)
    uint32_t sly = src->has_view && (src->view.setmask & 2) ? src->view.min_layer : 0;
    uint32_t dly = dst->has_view && (dst->view.setmask & 2) ? dst->view.min_layer : 0;
    if (slv >= s->levels || dlv >= d->levels || sly >= s->layers || dly >= d->layers) return;
    {   // whole-image regions are the level's extent, and every region stays inside its level: scaled allocations
        // (internal resolution below 1x) round guest regions past the edge, and out-of-bounds copies / blits are
        // undefined in Vulkan (garbage that changed every frame on NVIDIA: flicker in the depth pyramid's users)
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
    // The region's z: a 3D image's slices (its depth: the region's, else the whole level), an array's layers after the
    // view's first (the region's count, else one). It used to be dropped - only slice 0 of a 3D copy landed: Pikmin 4
    // merges its sublevels' volumetric lightmap bricks (5x5x5) into one atlas this way, and slices 1-4 of every brick
    // kept whatever was there - the indirect light and sky visibility of the rooms wrong, the sky lighting them all.
    bool s3 = s->depth > 1, d3 = d->depth > 1;
    int sz0 = sr[2] > 0 ? sr[2] : 0, dz0 = dr[2] > 0 ? dr[2] : 0;
    int sdep = s3 ? (int)level_extent(s->depth, slv) : (int)(s->layers - sly), ddep = d3 ? (int)level_extent(d->depth, dlv) : (int)(d->layers - dly);
    int nz = sr[5] > 0 ? sr[5] : dr[5] > 0 ? dr[5] : (s3 || d3) ? sdep - sz0 : 1;
    if (nz > sdep - sz0) nz = sdep - sz0;
    if (nz > ddep - dz0) nz = ddep - dz0;
    if (nz <= 0) return;
    if (!s3 && !d3 && nz > 1 && (sw != dw || sh != dh)) nz = 1;  // (a scaled copy of many layers: as before, one)
    uint32_t sbase = s3 ? 0 : sly + (uint32_t)sz0, dbase = d3 ? 0 : dly + (uint32_t)dz0;
    uint32_t scount = s3 ? 1 : (uint32_t)nz, dcount = d3 ? 1 : (uint32_t)nz;
    if (g_debug_frame || ct_on())
        LOG("[copytex] %p %ux%u f%#x lv%u (%d,%d %dx%d) [%ux%u] -> %p %ux%u f%#x lv%u (%d,%d %dx%d) [%ux%u] phys (%d,%d %dx%d) -> (%d,%d %dx%d) flags %llx\n",
            (void *)st_, st_->width, st_->height, st_->format, slv, sr[0], sr[1], sr[3], sr[4], s->width, s->height, (void *)dt, dt->width,
            dt->height, dt->format, dlv, dr[0], dr[1], dr[3], dr[4], d->width, d->height, sx0, sy0, sw, sh, dx0, dy0, dw, dh,
            (unsigned long long)flags);
    storage_sync(st_);  // (storage seen through two formats: what each holds now)
    storage_sync(dt);
    storage_written(dt);
    // NVN_COPY_FLAGS_MIRROR_X / Y (4, 8): only a blit can. Fortune's Weave turns a character's 608x608 portrait into the
    // 500x500 its UI draws with one (flags 9): without it the portrait stood on its head
    bool mirror = (flags & 0xC) != 0;
    if (!mirror && copy_opt() && sx0 == 0 && sy0 == 0 && dx0 == 0 && dy0 == 0 && sw == (int)s->width && sh == (int)s->height && dw == (int)d->width &&
        dh == (int)d->height && slv == 0 && dlv == 0 && sly == 0 && dly == 0 && sz0 == 0 && dz0 == 0 &&
        (!s3 || nz == (int)s->depth) && (!d3 || nz == (int)d->depth) && alias_make(st_, dt, s, d)) {
        if (ct_on()) LOG("[ct] alias made %p -> %p\n", (void *)st_, (void *)dt);
        return;
    }
    alias_before_write(dt, 0, "copy dst");
    if (naliases) s = alias_read(st_)->backend;
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    VkImageAspectFlags sa = s->aspect, da = d->aspect;
    if (s->samples > 1 && d->samples == 1 && sw == dw && sh == dh && s->format == d->format && !(sa & VK_IMAGE_ASPECT_DEPTH_BIT)) {
        VkImageResolve rv = {.srcSubresource = {sa, slv, sly, 1}, .srcOffset = {sx0, sy0, 0}, .dstSubresource = {da, dlv, dly, 1},
                             .dstOffset = {dx0, dy0, 0}, .extent = {(uint32_t)sw, (uint32_t)sh, 1}};
        vkCmdResolveImage(cb, s->image, VK_IMAGE_LAYOUT_GENERAL, d->image, VK_IMAGE_LAYOUT_GENERAL, 1, &rv);
        return;
    }
    if (s->samples != d->samples) return;
    if (!mirror && sw == dw && sh == dh && s->format == d->format) {
        VkImageCopy c = {.srcSubresource = {sa, slv, sbase, scount}, .srcOffset = {sx0, sy0, s3 ? sz0 : 0},
                         .dstSubresource = {da, dlv, dbase, dcount}, .dstOffset = {dx0, dy0, d3 ? dz0 : 0},
                         .extent = {(uint32_t)sw, (uint32_t)sh, (s3 || d3) ? (uint32_t)nz : 1}};
        vkCmdCopyImage(cb, s->image, VK_IMAGE_LAYOUT_GENERAL, d->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
        return;
    }
    // scaled / converting copy: the game builds its depth pyramid this way (nearest), colour copies filter if asked
    bool depth = (sa | da) & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT);
    if (depth && s->format != d->format) return;
    VkImageBlit bl = {.srcSubresource = {depth ? (sa & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : sa) : sa, slv, sbase, scount},
                      .srcOffsets = {{sx0, sy0, s3 ? sz0 : 0}, {sx0 + sw, sy0 + sh, s3 ? sz0 + nz : 1}},
                      .dstSubresource = {depth ? (da & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : da) : da, dlv, dbase, dcount},
                      .dstOffsets = {{dx0, dy0, d3 ? dz0 : 0}, {dx0 + dw, dy0 + dh, d3 ? dz0 + nz : 1}}};
    if (flags & 4) { int32_t x = bl.dstOffsets[0].x; bl.dstOffsets[0].x = bl.dstOffsets[1].x; bl.dstOffsets[1].x = x; }  // (a reversed
    if (flags & 8) { int32_t y = bl.dstOffsets[0].y; bl.dstOffsets[0].y = bl.dstOffsets[1].y; bl.dstOffsets[1].y = y; }  // region mirrors)
    bool linear = (flags & 1) && !depth && !rt_kind(st_->format);
    dl_note("  blit %p lv%u/%u %ux%u (%d,%d %dx%d) -> %p lv%u/%u %ux%u (%d,%d %dx%d) %s", (void *)s->image, slv, s->levels, s->width,
            s->height, sx0, sy0, sw, sh, (void *)d->image, dlv, d->levels, d->width, d->height, dx0, dy0, dw, dh, linear ? "linear" : "nearest");
    vk_texwrite_note("blit to", d->width, d->height, dlv);
    vkCmdBlitImage(cb, s->image, VK_IMAGE_LAYOUT_GENERAL, d->image, VK_IMAGE_LAYOUT_GENERAL, 1, &bl, linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST);
}

// ================================================================== present helpers (device.c)
static VkPipelineLayout present_layout;
static VkDescriptorSetLayout present_set_layout;

static VkPipeline present_pipeline(VkFormat fmt) {
    static struct { VkFormat f; VkPipeline p; } cache[4];
    for (int i = 0; i < 4; i++) if (cache[i].p && cache[i].f == fmt) return cache[i].p;
    if (!present_layout) {
        VkDescriptorSetLayoutBinding b = {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL};
        VkDescriptorSetLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 1, .pBindings = &b};
        VK_CHECK(vkCreateDescriptorSetLayout(g_vk.dev, &li, NULL, &present_set_layout));
        VkPushConstantRange r = {VK_SHADER_STAGE_VERTEX_BIT, 0, 32};
        VkPipelineLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                         .pSetLayouts = &present_set_layout, .pushConstantRangeCount = 1, .pPushConstantRanges = &r};
        VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &ci, NULL, &present_layout));
    }
    VkPipelineShaderStageCreateInfo stages[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
         .module = vk_builtin_shader("present.vert"), .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
         .module = vk_builtin_shader("present.frag"), .pName = "main"}};
    VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                 .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineViewportStateCreateInfo vs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                 .polygonMode = VK_POLYGON_MODE_FILL, .lineWidth = 1};
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                               .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    VkPipelineColorBlendAttachmentState cba = {.colorWriteMask = 0xF};
    VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1,
                                              .pAttachments = &cba};
    VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = 2, .pDynamicStates = dyn};
    VkPipelineRenderingCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1,
                                        .pColorAttachmentFormats = &fmt};
    VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri, .stageCount = 2,
                                       .pStages = stages, .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vs,
                                       .pRasterizationState = &rs, .pMultisampleState = &ms, .pDepthStencilState = &ds,
                                       .pColorBlendState = &cb, .pDynamicState = &dy, .layout = present_layout};
    VkPipeline p;
    VK_CHECK(vkCreateGraphicsPipelines(g_vk.dev, vk_pcache(), 1, &pi, NULL, &p));
    for (int i = 0; i < 4; i++) if (!cache[i].p) { cache[i].f = fmt; cache[i].p = p; break; }
    return p;
}

// Scanout shows the bytes the game wrote: sRGB images are read through a UNORM view (no decode), like metal.m.
// (raw_view_layer, declared above: the layer save_texture shows - NX_DUMP_LAYERS)
static VkImageView raw_view(TexBackend *b) {
    VkFormat f = b->format == VK_FORMAT_R8G8B8A8_SRGB ? VK_FORMAT_R8G8B8A8_UNORM
               : b->format == VK_FORMAT_B8G8R8A8_SRGB ? VK_FORMAT_B8G8R8A8_UNORM : b->format;
    static const VkComponentMapping id = {0};
    return vk_image_view(b, VK_IMAGE_VIEW_TYPE_2D, f, 0, 1, raw_view_layer < raw_layers(b) ? raw_view_layer : 0, 1, id,
                         VK_IMAGE_ASPECT_COLOR_BIT);
}

// ---- post passes (Video tab "Anti-aliasing" / "Upscaler"): SMAA 1x at the game image's size, then AMD FSR 1 (EASU
// upscale to the image's size in the window, RCAS sharpen) when it is smaller than its place in the window, as
// metal.m does with MetalFX. Each pass: a fullscreen triangle into an RGBA8 image (gamma-encoded, like the input);
// up to three inputs (bindings 0-2), sampled linear / clamp.
static VkPipelineLayout post_layout;
static VkDescriptorSetLayout post_set_layout;

static VkPipeline post_pipeline(const char *fs) {
    static struct { const char *fs; VkPipeline p; } cache[8];
    for (int i = 0; i < 8; i++) if (cache[i].p && cache[i].fs == fs) return cache[i].p;
    if (!post_layout) {
        VkDescriptorSetLayoutBinding b[3];
        for (uint32_t i = 0; i < 3; i++)
            b[i] = (VkDescriptorSetLayoutBinding){i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL};
        VkDescriptorSetLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 3, .pBindings = b};
        VK_CHECK(vkCreateDescriptorSetLayout(g_vk.dev, &li, NULL, &post_set_layout));
        VkPushConstantRange r = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, 64};  // (post_pass: 8 floats; post_pass2: 16)
        VkPipelineLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                         .pSetLayouts = &post_set_layout, .pushConstantRangeCount = 1, .pPushConstantRanges = &r};
        VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &ci, NULL, &post_layout));
    }
    VkPipelineShaderStageCreateInfo stages[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
         .module = vk_builtin_shader("post.vert"), .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
         .module = vk_builtin_shader(fs), .pName = "main"}};
    VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                 .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineViewportStateCreateInfo vs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                 .polygonMode = VK_POLYGON_MODE_FILL, .lineWidth = 1};
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                               .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    VkPipelineColorBlendAttachmentState cba = {.colorWriteMask = 0xF};
    VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1,
                                              .pAttachments = &cba};
    VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = 2, .pDynamicStates = dyn};
    VkFormat fmt = VK_FORMAT_R8G8B8A8_UNORM;
    VkPipelineRenderingCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1,
                                        .pColorAttachmentFormats = &fmt};
    VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri, .stageCount = 2,
                                       .pStages = stages, .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vs,
                                       .pRasterizationState = &rs, .pMultisampleState = &ms, .pDepthStencilState = &ds,
                                       .pColorBlendState = &cb, .pDynamicState = &dy, .layout = post_layout};
    VkPipeline p;
    VK_CHECK(vkCreateGraphicsPipelines(g_vk.dev, vk_pcache(), 1, &pi, NULL, &p));
    for (int i = 0; i < 8; i++) if (!cache[i].p) { cache[i].fs = fs; cache[i].p = p; break; }
    return p;
}

// Post image `i` at w x h (RGBA8, kept until the size changes). 0, 1: SMAA edges / weights, 2: SMAA output,
// 3, 4: FSR EASU / RCAS.
static TexBackend *post_image_f(int i, uint32_t w, uint32_t h, VkFormat fmt) {
    static TexBackend img[8];  // (0-4 the present's post passes, 5-6 the DLSS stand-in, 7 real DLSS's output: dlss_resolve)
    TexBackend *d = &img[i];
    if (d->image && (d->width != w || d->height != h || d->format != fmt)) {
        vk_views_forget(d);
        vk_defer_image(d->image, d->mem);
        d->image = VK_NULL_HANDLE;
        d->mem = VK_NULL_HANDLE;
    }
    if (!d->image) {
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
                                .format = fmt, .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1,
                                .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                                .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                         (i == 7 ? VK_IMAGE_USAGE_STORAGE_BIT : 0)};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &d->image, &d->mem, NULL));
        d->format = fmt; d->width = w; d->height = h; d->depth = 1; d->layers = 1; d->levels = 1;
        d->samples = 1; d->aspect = VK_IMAGE_ASPECT_COLOR_BIT; d->base_type = VK_IMAGE_VIEW_TYPE_2D;
        vk_image_init_layout(vk_cmd(), d->image, d->aspect);
    }
    return d;
}
static TexBackend *post_image(int i, uint32_t w, uint32_t h) { return post_image_f(i, w, h, VK_FORMAT_R8G8B8A8_UNORM); }

static VkImageView post_view(TexBackend *d) {
    static const VkComponentMapping id = {0};
    return vk_image_view(d, VK_IMAGE_VIEW_TYPE_2D, d->format, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_COLOR_BIT);
}

// SMAA's lookup textures (runtime/nvn/smaa_data.c): 0 = area (160 x 560 R8G8), 1 = search (64 x 16 R8), uploaded once.
static VkImageView smaa_lut(int i) {
    static TexBackend t[2];
    TexBackend *d = &t[i];
    if (!d->image) {
        extern const unsigned char *smaa_area_tex(void);
        extern const unsigned char *smaa_search_tex(void);
        uint32_t w = i ? 64 : 160, h = i ? 16 : 560, bpp = i ? 1 : 2;
        VkFormat f = i ? VK_FORMAT_R8_UNORM : VK_FORMAT_R8G8_UNORM;
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = f,
                                .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                                .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &d->image, &d->mem, NULL));
        d->format = f; d->width = w; d->height = h; d->depth = 1; d->layers = 1; d->levels = 1;
        d->samples = 1; d->aspect = VK_IMAGE_ASPECT_COLOR_BIT; d->base_type = VK_IMAGE_VIEW_TYPE_2D;
        VkCommandBuffer cb = vk_cmd();
        vk_image_init_layout(cb, d->image, d->aspect);
        VkSpan s = vk_transient_copy(i ? smaa_search_tex() : smaa_area_tex(), (uint64_t)w * h * bpp, 16);
        VkBufferImageCopy c = {.bufferOffset = s.off, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {w, h, 1}};
        vkCmdCopyBufferToImage(cb, s.buf, d->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
    }
    return post_view(d);
}

// One post pass (outside the window image's rendering): srcs (bindings 0..n-1) -> dst, fragment shader `fs`.
// clear: start from zero (SMAA's edge pass only writes edge pixels; its weights / output read them).
static void post_pass_n(VkCommandBuffer cb, const char *fs, const VkImageView *srcs, int n, TexBackend *dst, const float *pc,
                        uint32_t pc_bytes, bool clear) {
    VkPipeline pipe = post_pipeline(fs);  // (before the rendering begins: created inside it, the NVIDIA driver crashed)
    vk_full_barrier(cb);
    VkRenderingAttachmentInfo ca = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = post_view(dst),
                                    .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
                                    .loadOp = clear ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                                    .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {dst->width, dst->height}},
                          .layerCount = 1, .colorAttachmentCount = 1, .pColorAttachments = &ca};
    vkCmdBeginRendering(cb, &ri);
    VkDescriptorSet ds = vk_alloc_set(post_set_layout);
    VkDescriptorImageInfo ii[3];
    VkWriteDescriptorSet w[3];
    for (int i = 0; i < n; i++) {
        ii[i] = (VkDescriptorImageInfo){vk_default_sampler(true), srcs[i], VK_IMAGE_LAYOUT_GENERAL};
        w[i] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = (uint32_t)i,
                                      .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                      .pImageInfo = &ii[i]};
    }
    vkUpdateDescriptorSets(g_vk.dev, (uint32_t)n, w, 0, NULL);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, post_layout, 0, 1, &ds, 0, NULL);
    VkViewport vp = {0, 0, (float)dst->width, (float)dst->height, 0, 1};
    VkRect2D sc = {{0, 0}, {dst->width, dst->height}};
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdSetScissor(cb, 0, 1, &sc);
    vkCmdPushConstants(cb, post_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, pc_bytes, pc);
    vkCmdDraw(cb, 3, 1, 0, 0);
    vkCmdEndRendering(cb);
}
static void post_pass(VkCommandBuffer cb, const char *fs, const VkImageView *srcs, int n, TexBackend *dst, const float pc[8],
                      bool clear) {
    post_pass_n(cb, fs, srcs, n, dst, pc, 32, clear);
}
static void post_pass2(VkCommandBuffer cb, const char *fs, const VkImageView *srcs, int n, TexBackend *dst, const float pc[8],
                       const float pc2[8]) {  // (16 floats)
    float all[16];
    memcpy(all, pc, 32);
    memcpy(all + 8, pc2, 32);
    post_pass_n(cb, fs, srcs, n, dst, all, 64, false);
}

// The DLSS stand-in (nvnCommandBufferEvaluateDlss): this frame blended with the last result at the input's size
// (builtin/taa.frag: what the game leaves to DLSS - effects drawn in a checkerboard alternating every frame, Fire Emblem
// Fortune's Weave's dot grid that flickered), then FSR 1 EASU + RCAS to the output's size, copied into the output.
// Colour targets (not sRGB views); else (false) the plain stretch.
// NX_DLSS_TAA=0: the plain stretch.
// Real DLSS (ngx_vk.cpp) where it exists: needs the game's motion vectors and depth. Its output must be a storage image,
// which the game's R11G11B10 target isn't always: an image of ours, then a blit.
static bool dlss_ngx(VkCommandBuffer cb, TexBackend *sb, TexBackend *db, uint32_t ix, uint32_t iy, uint32_t iw, uint32_t ih, float ssx,
                     float ssy, uint64_t flags) {
    if (!dlss_mv || !dlss_depth) return false;
    TexBackend *mb = vk_tex((NvnTexture *)(uintptr_t)dlss_mv->tex, false), *zb = vk_tex((NvnTexture *)(uintptr_t)dlss_depth->tex, false);
    if (!mb || !zb || mb->aspect != VK_IMAGE_ASPECT_COLOR_BIT || !(zb->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) || zb->samples != 1) return false;
    TexBackend *out = post_image_f(7, db->width, db->height, VK_FORMAT_R16G16B16A16_SFLOAT);
    static const VkComponentMapping id = {0};
    NgxEval e = {.color = {sb->image, raw_view(sb), sb->format, sb->width, sb->height, VK_IMAGE_ASPECT_COLOR_BIT},
                 .output = {out->image, post_view(out), out->format, out->width, out->height, VK_IMAGE_ASPECT_COLOR_BIT},
                 .mv = {mb->image, raw_view(mb), mb->format, mb->width, mb->height, VK_IMAGE_ASPECT_COLOR_BIT},
                 .depth = {zb->image, vk_image_view(zb, VK_IMAGE_VIEW_TYPE_2D, zb->format, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_DEPTH_BIT), zb->format,
                           zb->width, zb->height, VK_IMAGE_ASPECT_DEPTH_BIT},
                 .in_x = ix, .in_y = iy, .in_w = iw, .in_h = ih,
                 .jitter = {(int16_t)(flags >> 32) / 4096.0f * ssx, (int16_t)(flags >> 48) / 4096.0f * ssy},
                 .mv_scale = {dlss_mv_scale[0] * ssx, dlss_mv_scale[1] * ssy}, .reset = (flags & 0x80) != 0};
    vk_full_barrier(cb);
    gp_mark(cb, "dlss network");
    if (!ngx_evaluate(g_vk.inst, g_vk.phys, g_vk.dev, cb, &e)) return false;
    gp_mark(cb, "dlss output blit");
    vk_full_barrier(cb);
    VkImageBlit b = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                     .srcOffsets = {{0, 0, 0}, {(int32_t)out->width, (int32_t)out->height, 1}},
                     .dstOffsets = {{0, 0, 0}, {(int32_t)db->width, (int32_t)db->height, 1}}};
    vkCmdBlitImage(cb, out->image, VK_IMAGE_LAYOUT_GENERAL, db->image, VK_IMAGE_LAYOUT_GENERAL, 1, &b, VK_FILTER_NEAREST);
    vk_full_barrier(cb);
    return true;
}

static bool dlss_resolve(const TexRefRec *src, const TexRefRec *dst, uint64_t flags) {
    static int on = -1;
    if (on < 0) on = !getenv("NX_DLSS_TAA") || atoi(getenv("NX_DLSS_TAA")) != 0;
    NvnTexture *st_ = (NvnTexture *)(uintptr_t)src->tex, *dt = (NvnTexture *)(uintptr_t)dst->tex;
    TexBackend *sb = vk_tex(st_, false), *db = vk_tex(dt, true);
    // (colour targets of a float or 8-bit UNORM format; sRGB ones would need their own views here)
    bool ok_fmt = sb && db && sb->aspect == VK_IMAGE_ASPECT_COLOR_BIT && db->aspect == VK_IMAGE_ASPECT_COLOR_BIT &&
                  sb->format != VK_FORMAT_R8G8B8A8_SRGB && db->format != VK_FORMAT_R8G8B8A8_SRGB && db->samples == 1;
    {
        static int logged;
        if (!logged++)
            LOG("[dlss] input %ux%u vk%d -> output %ux%u vk%d: %s\n", sb ? sb->width : 0, sb ? sb->height : 0, sb ? (int)sb->format : 0,
                db ? db->width : 0, db ? db->height : 0, db ? (int)db->format : 0,
                !on ? "plain stretch (NX_DLSS_TAA=0)" : ok_fmt ? "temporal resolve + FSR 1" : "plain stretch (format)");
    }
    if (!on || !ok_fmt || dst->region[0] || dst->region[1]) return false;
    float ssx, ssy;
    renderer_texture_scale(st_, &ssx, &ssy);
    uint32_t ix = (uint32_t)lroundf(src->region[0] * ssx), iy = (uint32_t)lroundf(src->region[1] * ssy);
    uint32_t iw = (uint32_t)lroundf(src->region[3] * ssx), ih = (uint32_t)lroundf(src->region[4] * ssy);
    if (!iw || !ih || ix + iw > sb->width || iy + ih > sb->height) return false;
    uint32_t ow = db->width, oh = db->height;
    vk_end_pass();
    VkCommandBuffer cb = vk_cmd();
    if (dlss_ngx(cb, sb, db, ix, iy, iw, ih, ssx, ssy, flags)) {
        renderer_mark_gpu_owned(dt);
        return true;
    }
    static uint32_t hw, hh;
    TexBackend *hist = post_image_f(5, iw, ih, VK_FORMAT_R16G16B16A16_SFLOAT), *blend = post_image_f(6, iw, ih, VK_FORMAT_R16G16B16A16_SFLOAT);
    float weight = hw == iw && hh == ih ? 0.5f : 0.0f;  // (no history yet, or a new size: this frame alone)
    hw = iw, hh = ih;
    // the current frame sampled where its jitter moved it (NX_DLSS_UNJITTER: the sign, 0 off): consecutive frames line up
    static float uj = 9;
    if (uj == 9) uj = getenv("NX_DLSS_UNJITTER") ? (float)atof(getenv("NX_DLSS_UNJITTER")) : 1;
    float jx = (int16_t)(flags >> 32) / 4096.0f * ssx * uj, jy = (int16_t)(flags >> 48) / 4096.0f * ssy * uj;
    float pa[8] = {(float)ix, (float)iy, (float)iw, (float)ih, weight, jx, jy};
    // the game's motion vectors (input pixels after their scale): where a pixel was last frame, and still ones blend
    // over many frames - a thin line the jittered samples hit only now and then settles instead of jumping
    NvnTexture *mt = dlss_mv ? (NvnTexture *)(uintptr_t)dlss_mv->tex : NULL;
    TexBackend *mb = mt ? vk_tex(mt, false) : NULL;
    static int use_mv = -1;
    if (use_mv < 0) use_mv = !getenv("NX_DLSS_MV") || atoi(getenv("NX_DLSS_MV")) != 0;
    if (!use_mv || (mb && mb->aspect != VK_IMAGE_ASPECT_COLOR_BIT)) mb = NULL;
    float msx = 1, msy = 1;
    if (mt) renderer_texture_scale(mt, &msx, &msy);
    pa[7] = mb ? 1.0f : 0.0f;
    float pm[8] = {dlss_mv_scale[0] * ssx, dlss_mv_scale[1] * ssy, msx / ssx, msy / ssy};
    VkImageView in[3] = {raw_view(sb), post_view(hist), mb ? raw_view(mb) : raw_view(sb)};
    post_pass2(cb, "taa.frag", in, 3, blend, pa, pm);
    float pe[8] = {(float)iw / ow, (float)ih / oh, 0.5f * iw / ow - 0.5f, 0.5f * ih / oh - 0.5f, (float)iw, (float)ih};
    VkImageView ei[3] = {post_view(blend)};
    post_pass(cb, "easu.frag", ei, 1, db, pe, false);  // (straight into the output: a render target of the game's)
    vk_full_barrier(cb);
    VkImageCopy hc = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                      .extent = {iw, ih, 1}};
    vkCmdCopyImage(cb, blend->image, VK_IMAGE_LAYOUT_GENERAL, hist->image, VK_IMAGE_LAYOUT_GENERAL, 1, &hc);
    vk_full_barrier(cb);
    renderer_mark_gpu_owned(dt);
    return true;
}

// The view the present samples: the game image, or its anti-aliased / upscaled version. ow x oh: the whole image's
// size in the window (its crop is drawn into the viewport).
static VkImageView post_process(VkCommandBuffer cb, TexBackend *b, double ow_d, double oh_d) {
    VkImageView v = raw_view(b);
    bool smaa = g_settings.antialias == AA_SMAA;
    uint32_t ow = (uint32_t)lround(ow_d), oh = (uint32_t)lround(oh_d);
    if (ow > 16384) ow = 16384;
    if (oh > 16384) oh = 16384;
    bool fsr = g_settings.upscaler == UPSCALE_FSR1 && (ow > b->width + 1 || oh > b->height + 1);  // (an upscale only)
    if (!smaa && !fsr) return v;
    extern void vk_frame_suspend(void);
    extern void vk_frame_resume(void);
    vk_frame_suspend();
    if (smaa) {  // SMAA 1x: luma edges -> blending weights -> neighbourhood blending
        float w = (float)b->width, h = (float)b->height;
        float m[8] = {1.0f / w, 1.0f / h, w, h};
        TexBackend *edges = post_image(0, b->width, b->height), *weights = post_image(1, b->width, b->height);
        TexBackend *out = post_image(2, b->width, b->height);
        VkImageView in[3] = {v};
        post_pass(cb, "smaa_edge.frag", in, 1, edges, m, true);
        VkImageView wi[3] = {post_view(edges), smaa_lut(0), smaa_lut(1)};
        post_pass(cb, "smaa_weight.frag", wi, 3, weights, m, true);
        VkImageView bi[3] = {v, post_view(weights)};
        post_pass(cb, "smaa_blend.frag", bi, 2, out, m, false);
        v = post_view(out);
    }
    if (fsr) {
        float iw = (float)b->width, ih = (float)b->height;
        TexBackend *e = post_image(3, ow, oh), *r = post_image(4, ow, oh);
        float pe[8] = {iw / ow, ih / oh, 0.5f * iw / ow - 0.5f, 0.5f * ih / oh - 0.5f, iw, ih};
        VkImageView ei[3] = {v};
        post_pass(cb, "easu.frag", ei, 1, e, pe, false);
        float pr[8] = {exp2f(-0.2f), 0, 0, 0, (float)ow, (float)oh};  // (sharpness 0.2 stops: AMD's default)
        VkImageView ri_[3] = {post_view(e)};
        post_pass(cb, "rcas.frag", ri_, 1, r, pr, false);
        v = post_view(r);
    }
    vk_full_barrier(cb);
    vk_frame_resume();
    {
        static uint32_t piw, pih, pow_, poh;
        static int psm = -1, pfs = -1;
        if (b->width != piw || b->height != pih || ow != pow_ || oh != poh || smaa != psm || fsr != pfs)
            LOG("[post] %ux%u%s%s -> %ux%u\n", b->width, b->height, smaa ? " smaa" : "", fsr ? " fsr1" : "", ow, oh);
        piw = b->width; pih = b->height; pow_ = ow; poh = oh; psm = smaa; pfs = fsr;
    }
    return v;
}

// Inside the window image's rendering (device.c vk_frame_begin): the game image into (vx, vy, vw, vh).
void vk_present_draw(VkCommandBuffer cb, TexBackend *b, float vx, float vy, float vw, float vh, const float pv[8]) {
    if (!b || !b->image || (b->aspect & ~VK_IMAGE_ASPECT_COLOR_BIT)) return;
    vk_dl_mark(cb, "present: post_process %ux%u -> %.0fx%.0f (aa %d, upscaler %d)", b->width, b->height, vw, vh, g_settings.antialias,
               g_settings.upscaler);
    VkImageView src = post_process(cb, b, pv[6] > 0 ? vw / pv[6] : vw, pv[7] > 0 ? vh / pv[7] : vh);
    vk_dl_mark(cb, "present: post_process done");
    VkPipeline p = present_pipeline(g_vk.sc_format);
    VkDescriptorSet ds = vk_alloc_set(present_set_layout);
    VkDescriptorImageInfo ii = {vk_default_sampler(true), src, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet w = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = 0, .descriptorCount = 1,
                              .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii};
    vkUpdateDescriptorSets(g_vk.dev, 1, &w, 0, NULL);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, present_layout, 0, 1, &ds, 0, NULL);
    VkViewport vp = {vx, vy, vw, vh, 0, 1};
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdPushConstants(cb, present_layout, VK_SHADER_STAGE_VERTEX_BIT, 0, 32, pv);
    vkCmdDraw(cb, 3, 1, 0, 0);
    vk_dl_mark(cb, "present: window draw done");
    VkViewport full = {0, 0, (float)g_vk.sc_extent.width, (float)g_vk.sc_extent.height, 0, 1};
    vkCmdSetViewport(cb, 0, 1, &full);
}

// F11's overlay (device.c draw_fps_overlay), inside the window image's rendering: n rectangles in window pixels
// (x, y, w, h), each in its colour (RGBA, straight alpha) blended over what is there, in order.
static VkPipeline overlay_pipeline(VkFormat fmt, VkPipelineLayout *layout) {
    static struct { VkFormat f; VkPipeline p; } cache[4];
    static VkPipelineLayout lay;
    if (!lay) {
        VkPushConstantRange r = {VK_SHADER_STAGE_VERTEX_BIT, 0, 32};
        VkPipelineLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .pushConstantRangeCount = 1,
                                         .pPushConstantRanges = &r};
        VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &ci, NULL, &lay));
    }
    *layout = lay;
    for (int i = 0; i < 4; i++) if (cache[i].p && cache[i].f == fmt) return cache[i].p;
    VkPipelineShaderStageCreateInfo stages[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
         .module = vk_builtin_shader("overlay.vert"), .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
         .module = vk_builtin_shader("overlay.frag"), .pName = "main"}};
    VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                 .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP};
    VkPipelineViewportStateCreateInfo vs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                 .polygonMode = VK_POLYGON_MODE_FILL, .lineWidth = 1};
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                               .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    VkPipelineColorBlendAttachmentState cba = {.blendEnable = VK_TRUE, .srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA,
                                               .dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, .colorBlendOp = VK_BLEND_OP_ADD,
                                               .srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO, .dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE,
                                               .alphaBlendOp = VK_BLEND_OP_ADD, .colorWriteMask = 0xF};
    VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1,
                                              .pAttachments = &cba};
    VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = 2, .pDynamicStates = dyn};
    VkPipelineRenderingCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1,
                                        .pColorAttachmentFormats = &fmt};
    VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri, .stageCount = 2,
                                       .pStages = stages, .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vs,
                                       .pRasterizationState = &rs, .pMultisampleState = &ms, .pDepthStencilState = &ds,
                                       .pColorBlendState = &cb, .pDynamicState = &dy, .layout = lay};
    VkPipeline p;
    VK_CHECK(vkCreateGraphicsPipelines(g_vk.dev, vk_pcache(), 1, &pi, NULL, &p));
    for (int i = 0; i < 4; i++) if (!cache[i].p) { cache[i].f = fmt; cache[i].p = p; break; }
    return p;
}

void vk_overlay_draw(VkCommandBuffer cb, const int32_t (*rects)[4], const float (*colors)[4], int n) {
    if (n <= 0) return;
    VkPipelineLayout lay;
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, overlay_pipeline(g_vk.sc_format, &lay));
    float W = (float)g_vk.sc_extent.width, H = (float)g_vk.sc_extent.height;
    VkViewport vp = {0, 0, W, H, 0, 1};
    VkRect2D sc = {{0, 0}, g_vk.sc_extent};
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdSetScissor(cb, 0, 1, &sc);
    for (int i = 0; i < n; i++) {
        const int32_t *r = rects[i];
        float pc[8] = {r[0] / W * 2 - 1, r[1] / H * 2 - 1, (r[0] + r[2]) / W * 2 - 1, (r[1] + r[3]) / H * 2 - 1,
                       colors[i][0], colors[i][1], colors[i][2], colors[i][3]};
        vkCmdPushConstants(cb, lay, VK_SHADER_STAGE_VERTEX_BIT, 0, 32, pc);
        vkCmdDraw(cb, 4, 1, 0, 0);
    }
}

// Screenshot of a game texture (presented crop applied to build/frame_* shots), via the present shader into RGBA8.
static void save_texture(TexBackend *b, const char *path, const float crop[4], bool flip);
void renderer_save_texture_tex(TexBackend *b, const char *path) {
    extern const float *vk_shot_crop(void);
    float crop[4] = {0, 0, 1, 1};
    if (strstr(path, "frame_") || b->presented) memcpy(crop, vk_shot_crop(), sizeof crop);  // (F10, ctl shots too)
    save_texture(b, path, crop, renderer_origin_lower_left() && !strstr(path, "window"));
}
// (the frame capture's images: capture.c, the tables above) the whole texture, upright, its raw bytes (sRGB not decoded)
void vk_save_texture_raw(TexBackend *b, const char *path) {
    static const float whole[4] = {0, 0, 1, 1};
    save_texture(b, path, whole, renderer_origin_lower_left());
}
// (--dump with NX_DUMP_RAW=1) level 0 of the image as its native bytes, for values a BMP cannot show (depth, half
// floats, negatives): a 16-byte header {'NXRW', width, height, VkFormat} then width*height*bpp bytes, top row first
// (a depth image: the depth aspect alone, D32 as floats).
static void save_texture_bytes_sub(TexBackend *b, uint32_t level, uint32_t layer, const char *path);
// (NX_LOG_RT_CUBES) how much of one level / layer of an image is non-zero: 32-bit words, as stored - a readback, slow
static double vk_level_nonzero(TexBackend *b, uint32_t level, uint32_t layer) {
    if (!b || !b->image || b->samples != 1 || level >= b->levels || layer >= b->layers) return -1;
    if (b->aspect != VK_IMAGE_ASPECT_COLOR_BIT || b->format != VK_FORMAT_B10G11R11_UFLOAT_PACK32) return -1;
    uint32_t w = b->width >> level ? b->width >> level : 1, h = b->height >> level ? b->height >> level : 1;
    vk_end_pass();
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    VkSpan out = vk_readback((uint64_t)w * h * 4);
    VkBufferImageCopy c = {.bufferOffset = out.off, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, layer, 1}, .imageExtent = {w, h, 1}};
    vkCmdCopyImageToBuffer(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, out.buf, 1, &c);
    renderer_flush();
    const uint32_t *p = out.ptr;
    uint64_t nz = 0;
    for (uint64_t i = 0; i < (uint64_t)w * h; i++) nz += p[i] != 0;
    return (double)nz / ((double)w * h);
}
// (debug) the share of non-zero texels in one level / layer of any uncompressed color image (bpb bytes a texel) - a
// readback, slow
static double vk_level_nonzero_bpb(TexBackend *b, uint32_t level, uint32_t layer, uint32_t bpb) {
    if (!b || !b->image || b->samples != 1 || level >= b->levels || layer >= b->layers || !bpb || bpb > 16) return -1;
    if (b->aspect != VK_IMAGE_ASPECT_COLOR_BIT) return -1;
    uint32_t w = b->width >> level ? b->width >> level : 1, h = b->height >> level ? b->height >> level : 1;
    vk_end_pass();
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    VkSpan out = vk_readback((uint64_t)w * h * bpb);
    VkBufferImageCopy c = {.bufferOffset = out.off, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, layer, 1}, .imageExtent = {w, h, 1}};
    vkCmdCopyImageToBuffer(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, out.buf, 1, &c);
    renderer_flush();
    const uint8_t *p = out.ptr;
    uint64_t nz = 0;
    for (uint64_t i = 0; i < (uint64_t)w * h; i++) {
        uint8_t o = 0;
        for (uint32_t k = 0; k < bpb; k++) o |= p[i * bpb + k];
        nz += o != 0;
    }
    return (double)nz / ((double)w * h);
}
void vk_save_texture_bytes(TexBackend *b, const char *path) {
    if (!b || !b->image || b->samples != 1) return;
    save_texture_bytes_sub(b, 0, 0, path);
    // NX_DUMP_RAW=all: every level and layer too, as <name>_l<level>_s<layer>.raw (cube faces are layers)
    const char *e = getenv("NX_DUMP_RAW");
    bool is3d = b->base_type == VK_IMAGE_VIEW_TYPE_3D;  // (a 3D image: its depth slices of level 0 as the "layers")
    if (!e || strcmp(e, "all") || (b->levels <= 1 && b->layers <= 1 && !(is3d && b->depth > 1))) return;
    char sub[1300];
    size_t n = strlen(path);
    for (uint32_t lv = 0; lv < b->levels; lv++)
        for (uint32_t ly = 0; ly < (is3d ? (lv ? 0 : b->depth) : b->layers); ly++) {
            snprintf(sub, sizeof sub, "%.*s_l%u_s%u.raw", (int)(n > 4 ? n - 4 : n), path, lv, ly);
            save_texture_bytes_sub(b, lv, ly, sub);
        }
}
static void save_texture_bytes_sub(TexBackend *b, uint32_t level, uint32_t layer, const char *path) {
    uint32_t bpp;
    switch (b->format) {
    case VK_FORMAT_R8_UNORM: case VK_FORMAT_R8_UINT: case VK_FORMAT_S8_UINT: bpp = 1; break;
    case VK_FORMAT_R16_SFLOAT: case VK_FORMAT_R16_UNORM: case VK_FORMAT_R8G8_UNORM: case VK_FORMAT_D16_UNORM: bpp = 2; break;
    case VK_FORMAT_R16G16B16A16_SFLOAT: case VK_FORMAT_R16G16B16A16_UNORM: case VK_FORMAT_R32G32_SFLOAT: bpp = 8; break;
    case VK_FORMAT_R32G32B32A32_SFLOAT: case VK_FORMAT_R32G32B32A32_UINT: bpp = 16; break;
    default: bpp = 4; break;  // RGBA8, R32F, R16G16, RG11B10, RGB10A2, D32, D24S8 (depth aspect of a packed one: 4)
    }
    VkImageAspectFlags aspect = b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : b->aspect;
    uint32_t w = b->width >> level ? b->width >> level : 1, h = b->height >> level ? b->height >> level : 1;
    vk_end_pass();
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    uint64_t n = (uint64_t)w * h * bpp;
    VkSpan out = vk_readback(n);
    bool is3d = b->base_type == VK_IMAGE_VIEW_TYPE_3D;
    VkBufferImageCopy c = {.bufferOffset = out.off, .imageSubresource = {aspect, level, is3d ? 0 : layer, 1},
                           .imageOffset = {0, 0, is3d ? (int32_t)layer : 0}, .imageExtent = {w, h, 1}};
    vkCmdCopyImageToBuffer(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, out.buf, 1, &c);
    renderer_flush();
    FILE *f = fopen(path, "wb");
    if (!f) return;
    uint32_t hdr[4] = {0x5752584e, w, h, (uint32_t)b->format};
    fwrite(hdr, sizeof hdr, 1, f);
    fwrite(out.ptr, 1, n, f);
    fclose(f);
}
static void save_texture(TexBackend *b, const char *path, const float crop[4], bool flip) {
    if (!b || !b->image || (b->aspect & ~VK_IMAGE_ASPECT_COLOR_BIT)) return;
    uint32_t w = (uint32_t)(b->width * crop[2]), h = (uint32_t)(b->height * crop[3]);
    if (!w || !h) return;
    vk_end_pass();
    VkImage img;
    VmaAllocation mem;
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_R8G8B8A8_UNORM,
                            .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                            .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &img, &mem, NULL));
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    vk_image_init_layout(cb, img, VK_IMAGE_ASPECT_COLOR_BIT);
    VkImageViewCreateInfo vci = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = img, .viewType = VK_IMAGE_VIEW_TYPE_2D,
                                 .format = VK_FORMAT_R8G8B8A8_UNORM, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VkImageView tv;
    VK_CHECK(vkCreateImageView(g_vk.dev, &vci, NULL, &tv));
    VkRenderingAttachmentInfo ca = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = tv, .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
                                    .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {w, h}}, .layerCount = 1,
                          .colorAttachmentCount = 1, .pColorAttachments = &ca};
    vkCmdBeginRendering(cb, &ri);
    VkPipeline p = present_pipeline(VK_FORMAT_R8G8B8A8_UNORM);
    VkDescriptorSet ds = vk_alloc_set(present_set_layout);
    VkDescriptorImageInfo ii = {vk_default_sampler(true), raw_view(b), VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet wr = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = 0, .descriptorCount = 1,
                               .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii};
    vkUpdateDescriptorSets(g_vk.dev, 1, &wr, 0, NULL);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, present_layout, 0, 1, &ds, 0, NULL);
    VkViewport vp = {0, 0, (float)w, (float)h, 0, 1};
    VkRect2D sc = {{0, 0}, {w, h}};
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdSetScissor(cb, 0, 1, &sc);
    float pv[8] = {flip ? 1.0f : 0.0f, 0, 0, 0, crop[0], crop[1], crop[2], crop[3]};
    vkCmdPushConstants(cb, present_layout, VK_SHADER_STAGE_VERTEX_BIT, 0, 32, pv);
    vkCmdDraw(cb, 3, 1, 0, 0);
    vkCmdEndRendering(cb);
    vk_full_barrier(cb);
    VkSpan out = vk_readback((uint64_t)w * h * 4);
    VkBufferImageCopy c = {.bufferOffset = out.off, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {w, h, 1}};
    vkCmdCopyImageToBuffer(cb, img, VK_IMAGE_LAYOUT_GENERAL, out.buf, 1, &c);
    renderer_flush();
    vk_save_png(path, out.ptr, w, h);
    vkDestroyImageView(g_vk.dev, tv, NULL);
    vmaDestroyImage(g_vk.vma, img, mem);
}

// ---- the thumbnail ring (feedback.c; metal/device.m thumbs_encode): every 6th frame the game image drawn small into
// a half-float image and copied to a host buffer of its own, read a few frames later (no waiting); NaN / Inf are anomalies
#define THUMB_W 192
#define THUMB_H 108
static struct {
    VkImage img; VmaAllocation mem; VkImageView view;
    VkBuffer buf; VmaAllocation bmem; void *ptr;
    uint64_t frame, seq; bool pending;
} thumbs[4];
static void thumbs_collect(void) {
    extern void feedback_thumb(uint64_t frame, const uint8_t *rgba, uint32_t w, uint32_t h);
    static uint8_t out[THUMB_W * THUMB_H * 4];
    uint64_t done = vk_completed_seq();
    for (int k = 0; k < 4; k++) {
        if (!thumbs[k].pending || done < thumbs[k].seq) continue;
        thumbs[k].pending = false;
        vmaInvalidateAllocation(g_vk.vma, thumbs[k].bmem, 0, VK_WHOLE_SIZE);
        const _Float16 *px = thumbs[k].ptr;
        int bad = 0;
        for (int i = 0; i < THUMB_W * THUMB_H; i++) {
            for (int c = 0; c < 3; c++) {
                float v = (float)px[i * 4 + c];
                if (v != v || v > 65000.0f || v < -65000.0f) { bad++; v = 0; }
                out[i * 4 + c] = (uint8_t)lroundf(fminf(fmaxf(v, 0.0f), 1.0f) * 255.0f);
            }
            out[i * 4 + 3] = 255;
        }
        if (bad) redline("NaN / Inf in the game image", "%d thumbnail values at frame %llu", bad, (unsigned long long)thumbs[k].frame);
        if (ENV("NX_LOG_LUMA")) {  // (debug) each thumbnail's mean brightness: with NX_THUMB_EVERY=1, one-frame flicker
            uint64_t sum = 0;
            for (int i = 0; i < THUMB_W * THUMB_H; i++) sum += out[i * 4] * 2 + out[i * 4 + 1] * 5 + out[i * 4 + 2];
            LOG("[luma] frame %llu %.2f\n", (unsigned long long)thumbs[k].frame, sum / (8.0 * THUMB_W * THUMB_H));
        }
        feedback_thumb(thumbs[k].frame, out, THUMB_W, THUMB_H);
    }
}
static bool thumb_slot(int k) {
    if (thumbs[k].img) return true;
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_R16G16B16A16_SFLOAT,
                            .extent = {THUMB_W, THUMB_H, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                            .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    if (vmaCreateImage(g_vk.vma, &ci, &ai, &thumbs[k].img, &thumbs[k].mem, NULL) != VK_SUCCESS) { thumbs[k].img = VK_NULL_HANDLE; return false; }
    VkImageViewCreateInfo vci = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = thumbs[k].img, .viewType = VK_IMAGE_VIEW_TYPE_2D,
                                 .format = VK_FORMAT_R16G16B16A16_SFLOAT, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VK_CHECK(vkCreateImageView(g_vk.dev, &vci, NULL, &thumbs[k].view));
    // (host-cached like vk_readback: CPU reads of the write-combined ring crawl)
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = THUMB_W * THUMB_H * 8, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    VmaAllocationCreateInfo bai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                   .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
    VmaAllocationInfo info;
    VK_CHECK(vmaCreateBuffer(g_vk.vma, &bi, &bai, &thumbs[k].buf, &thumbs[k].bmem, &info));
    thumbs[k].ptr = info.pMappedData;
    vk_image_init_layout(vk_cmd(), thumbs[k].img, VK_IMAGE_ASPECT_COLOR_BIT);
    return true;
}
// device.c backend_present, outside any rendering (after vk_end_pass); frame = the present count this image will get
void vk_thumbs_encode(TexBackend *b, uint64_t frame) {
    static int off = -1;
    if (off < 0) off = getenv("NX_NO_THUMBS") != NULL;
    if (off) return;
    thumbs_collect();
    static int every = -1;  // NX_THUMB_EVERY=<n>: a thumbnail every n frames (default 6)
    if (every < 0) every = getenv("NX_THUMB_EVERY") && atoi(getenv("NX_THUMB_EVERY")) > 0 ? atoi(getenv("NX_THUMB_EVERY")) : 6;
    if (frame % every || !b || !b->image || (b->aspect & ~VK_IMAGE_ASPECT_COLOR_BIT) || b->samples > 1) return;
    int k = 0;
    while (k < 4 && thumbs[k].pending) k++;
    if (k == 4 || !thumb_slot(k)) return;
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    VkRenderingAttachmentInfo ca = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = thumbs[k].view,
                                    .imageLayout = VK_IMAGE_LAYOUT_GENERAL, .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
                                    .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {THUMB_W, THUMB_H}}, .layerCount = 1,
                          .colorAttachmentCount = 1, .pColorAttachments = &ca};
    VkPipeline p = present_pipeline(VK_FORMAT_R16G16B16A16_SFLOAT);  // (first: creates present_set_layout)
    VkDescriptorSet ds = vk_alloc_set(present_set_layout);
    VkDescriptorImageInfo ii = {vk_default_sampler(true), raw_view(b), VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet wr = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = 0, .descriptorCount = 1,
                               .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii};
    vkCmdBeginRendering(cb, &ri);
    vkUpdateDescriptorSets(g_vk.dev, 1, &wr, 0, NULL);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, present_layout, 0, 1, &ds, 0, NULL);
    VkViewport vp = {0, 0, THUMB_W, THUMB_H, 0, 1};
    VkRect2D sc = {{0, 0}, {THUMB_W, THUMB_H}};
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdSetScissor(cb, 0, 1, &sc);
    float pv[8] = {renderer_origin_lower_left() ? 1.0f : 0.0f, 0, 0, 0, 0, 0, 1, 1};
    vkCmdPushConstants(cb, present_layout, VK_SHADER_STAGE_VERTEX_BIT, 0, 32, pv);
    vkCmdDraw(cb, 3, 1, 0, 0);
    vkCmdEndRendering(cb);
    vk_full_barrier(cb);
    VkBufferImageCopy c = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {THUMB_W, THUMB_H, 1}};
    vkCmdCopyImageToBuffer(cb, thumbs[k].img, VK_IMAGE_LAYOUT_GENERAL, thumbs[k].buf, 1, &c);
    vk_full_barrier(cb);
    thumbs[k].frame = frame;
    thumbs[k].seq = vk_pending_seq();
    thumbs[k].pending = true;
}

// (debug frame) a small float render target's exact RGBA values in the log ("[raw]"): luminance histograms, 1x1
// exposure / adaptation targets - what the 8-bit pass PNG can't show (alpha, values past 1, NaN / Inf).
void vk_log_raw_texels(TexBackend *b, const char *label) {
    if (!b || !b->image || b->aspect != VK_IMAGE_ASPECT_COLOR_BIT || b->samples > 1) return;
    int nc = b->format == VK_FORMAT_R32G32B32A32_SFLOAT ? 4 : b->format == VK_FORMAT_R32G32_SFLOAT ? 2
           : b->format == VK_FORMAT_R32_SFLOAT ? 1 : 0;
    if (!nc || (uint64_t)b->width * b->height > 256) return;
    uint32_t w = b->width, h = b->height;
    vk_end_pass();
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    VkSpan out = vk_readback((uint64_t)w * h * nc * 4);
    VkBufferImageCopy c = {.bufferOffset = out.off, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {w, h, 1}};
    vkCmdCopyImageToBuffer(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, out.buf, 1, &c);
    renderer_flush();
    const float *f = (const float *)out.ptr;
    LOG("[raw] %s %ux%u x%d:", label, w, h, nc);
    for (uint32_t i = 0; i < w * h; i++) {
        LOG(" (");
        for (int k = 0; k < nc; k++) LOG(k ? " %g" : "%g", f[i * nc + k]);
        LOG(")");
    }
    LOG("\n");
}

// (debug frame) a small 3D texture's contents on both sides ("[tex3d]"): nonzero bytes in guest memory (what the game
// wrote) and in our Vulkan image (what shaders sample) - a black LUT whose guest data isn't black was never re-uploaded.
void vk_log_tex_contents(NvnTexture *t) {
    TexBackend *b = (TexBackend *)t->backend;
    if (!b || !b->image || b->aspect != VK_IMAGE_ASPECT_COLOR_BIT) return;
    uint64_t n = (uint64_t)b->width * b->height * b->depth;
    if (n > 65536) return;
    static NvnTexture *seen[32];
    static uint64_t seen_frame = ~0ull;
    if (seen_frame != renderer_present_count()) { seen_frame = renderer_present_count(); memset(seen, 0, sizeof seen); }
    for (int i = 0; i < 32; i++) {
        if (seen[i] == t) return;
        if (!seen[i]) { seen[i] = t; break; }
    }
    const FormatInfo *fi = nvn_format_info(t->format);
    uint64_t gsz = (uint64_t)t->width * t->height * t->depth * (fi ? fi->bpb : 4), gnz = 0;
    const uint8_t *g = t->addr ? (const uint8_t *)GP(t->addr) : NULL;
    for (uint64_t i = 0; g && i < gsz; i++) gnz += g[i] != 0;
    vk_end_pass();
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    VkSpan out = vk_readback(n * 16);
    VkBufferImageCopy c = {.bufferOffset = out.off, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                           .imageExtent = {b->width, b->height, b->depth}};
    vkCmdCopyImageToBuffer(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, out.buf, 1, &c);
    renderer_flush();
    uint64_t vsz = n * (fi ? fi->bpb : 4), vnz = 0;
    const uint8_t *v = (const uint8_t *)out.ptr;
    for (uint64_t i = 0; i < vsz; i++) vnz += v[i] != 0;
    const uint32_t *gw = (const uint32_t *)g, *vw = (const uint32_t *)out.ptr;
    LOG("[tex3d] %p %ux%ux%u f%#x guest %llx: %llu/%llu bytes nonzero (first %08x %08x) | vulkan: %llu/%llu nonzero (first %08x %08x)\n",
        (void *)t, t->width, t->height, t->depth, t->format, (unsigned long long)t->addr, (unsigned long long)gnz,
        (unsigned long long)gsz, g ? gw[0] : 0, g ? gw[1] : 0, (unsigned long long)vnz, (unsigned long long)vsz, vw[0], vw[1]);
}

// (debug frame) what an image binding's texture holds right now, read back: words that are 0xFFFFFFFF / 0 / other
// ("[imgdump]") - a tile list's head image cleared to -1 must hold -1 afterwards, not a canonical NaN.
static void vk_log_image_contents(NvnTexture *t, const char *what) {
    TexBackend *b = (TexBackend *)t->backend;
    const FormatInfo *fi = nvn_format_info(t->format);
    if (!b || !b->image || b->aspect != VK_IMAGE_ASPECT_COLOR_BIT || !fi || b->depth > 1 || b->layers > 1) return;
    uint64_t bytes = (uint64_t)b->width * b->height * fi->bpb;
    if (bytes > (4u << 20)) return;
    vk_end_pass();
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    VkSpan out = vk_readback(bytes);
    VkBufferImageCopy c = {.bufferOffset = out.off, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                           .imageExtent = {b->width, b->height, 1}};
    vkCmdCopyImageToBuffer(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, out.buf, 1, &c);
    renderer_flush();
    const uint32_t *w = (const uint32_t *)out.ptr;
    uint64_t n = bytes / 4, ones = 0, zeros = 0;
    for (uint64_t i = 0; i < n; i++) ones += w[i] == 0xFFFFFFFFu, zeros += w[i] == 0;
    LOG("[imgdump] %s %p %ux%u f%#x: %llu words: %llu are ffffffff, %llu are 0, %llu other; first %08x %08x %08x %08x %08x %08x %08x %08x\n", what,
        (void *)t, b->width, b->height, t->format, (unsigned long long)n, (unsigned long long)ones, (unsigned long long)zeros,
        (unsigned long long)(n - ones - zeros), w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
}

// ================================================================== executor (renderer.m exec_list)
uint64_t cmd_resolve(uint64_t h);  // (cmdbuf.c: the list at a handle as the running job was submitted)
static void exec_list(uint64_t handle, int depth) {
    uint64_t p = handle;
    for (int guard = 0; guard < 10000000; guard++) {
        CmdRec *r = (CmdRec *)GP(p);
        // (the game thread wrote these on another core: a cache miss each, a fifth of this thread in Mario Kart World, 34000 records a frame)
        __builtin_prefetch((const char *)r + 512), __builtin_prefetch((const char *)r + 576), __builtin_prefetch((const char *)r + 640);
        void *x = r->extra;
        if (r->op < CMD_COUNT) op_counts[r->op]++;
        if (!g_fc_replay) cmd_refresh_deferred(r);
        if (g_fc_on && r->op > CMD_CALL) fc_record(r);
        switch (r->op) {
        case CMD_END: return;
        case CMD_JUMP:
            p = r->x[0];
            continue;
        case CMD_CALL: {
            const uint64_t *h = x;
            static long long log_calls = -1;  // NX_LOG_CALLS=<frame>: from that frame on, each called list - its handle,
            if (log_calls < 0) log_calls = getenv("NX_LOG_CALLS") ? atoll(getenv("NX_LOG_CALLS")) : 0;  // the record there, what it ran
            for (uint64_t i = 0; i < r->x[0] && depth < 8; i++) {
                if (log_calls && (long long)renderer_present_count() >= log_calls) {
                    static int n;
                    uint64_t before = 0;
                    for (int k = 0; k < CMD_COUNT; k++) before += op_counts[k];
                    const CmdRec *t = (const CmdRec *)GP(h[i]);
                    uint32_t op0 = t->op, sz0 = t->size;
                    char ops[160] = "";  // the list's first records (jumps followed): op/size
                    uint64_t q = h[i];
                    for (int k = 0, m = 0; k < 40 && m < 150; k++) {
                        const CmdRec *u = (const CmdRec *)GP(q);
                        if (u->op == CMD_END) break;
                        if (u->op == CMD_JUMP) { q = u->x[0]; continue; }
                        m += snprintf(ops + m, sizeof ops - m, " %u/%u", u->op, u->size);
                        q += u->size;
                    }
                    exec_list(cmd_resolve(h[i]), depth + 1);
                    uint64_t after = 0;
                    for (int k = 0; k < CMD_COUNT; k++) after += op_counts[k];
                    if (n++ < 400)
                        LOG("[call] frame %llu depth %d handle %llx: op %u size %u -> %llu records:%s\n",
                            (unsigned long long)renderer_present_count(), depth, (unsigned long long)h[i], op0, sz0,
                            (unsigned long long)(after - before), ops);
                } else
                    exec_list(cmd_resolve(h[i]), depth + 1);
            }
            break;
        }
        case CMD_BIND_PROGRAM:
            // (NULL unbinds the stages in x[1]: it clears the bound program only when those cover it - the vertex
            // stage of a graphics program, the compute stage of a compute one)
            // Each stage in x[1] (bit i = stage i: vertex, fragment, geometry, tess control, tess eval, compute) comes
            // from the program, or is unbound (NULL program / a stage it lacks). Games may bind one program for every
            // stage, or separate vertex and fragment programs (Fire Emblem: Three Houses).
            {
                const NvnProgram *np = (const NvnProgram *)(uintptr_t)r->x[0];
                for (int i = 0; i < 8; i++) {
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
            }
            break;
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
            for (uint64_t i = 0; i < r->x[2] && r->x[1] + i < 18 && r->x[0] < 8; i++)
                memcpy(&st.ubuf[r->x[0]][r->x[1] + i], (uint8_t *)x + i * 16, 16);
            break;
        case CMD_PUSH_GRAPHICS_CONSTANTS:
        case CMD_PUSH_COMPUTE_CONSTANTS: {
            uint64_t off = r->x[1], n = r->x[2] < 0x100 ? r->x[2] & ~3ull : 0x100;
            if (off + n <= PUSH_SIZE) memcpy(st.push[r->op == CMD_PUSH_COMPUTE_CONSTANTS] + off, x, n);
            break;
        }
        case CMD_BIND_STORAGE_BUFFERS:
            for (uint64_t i = 0; i < r->x[2] && r->x[1] + i < 16 && r->x[0] < 8; i++)
                memcpy(&st.sbuf[r->x[0]][r->x[1] + i], (uint8_t *)x + i * 16, 16);
            break;
        case CMD_BIND_TEXTURES:
            if (ENV("NX_LOG_BINDS"))  // (debug) every texture bind: stage, first slot, the handles (tic | tsc << 20)
                for (uint64_t i = 0; i < r->x[2] && i < 8; i++)
                    LOG("[bind] draw %u stage %llu slot %llu handle %08llx (tic %llu)%s\n", fc_draw_no, (unsigned long long)r->x[0],
                        (unsigned long long)(r->x[1] + i), (unsigned long long)((uint64_t *)x)[i],
                        (unsigned long long)(((uint64_t *)x)[i] & 0xFFFFF), r->x[6] == CMD_DEFERRED_TAG ? " deferred" : "");
            for (uint64_t i = 0; i < r->x[2] && r->x[1] + i < 32 && r->x[0] < 8; i++)
                memcpy(&st.tex[r->x[0]][r->x[1] + i], (uint8_t *)x + i * 8, 8);
            break;
        case CMD_BIND_IMAGES:
            for (uint64_t i = 0; i < r->x[2] && r->x[1] + i < 8 && r->x[0] < 8; i++)
                memcpy(&st.img[r->x[0]][r->x[1] + i], (uint8_t *)x + i * 8, 8);
            break;
        case CMD_BIND_SEPARATE_TEXTURES:
            for (uint64_t i = 0; i < r->x[2] && r->x[1] + i < 128 && r->x[0] < 8; i++)
                memcpy(&st.septex[r->x[0]][r->x[1] + i], (uint8_t *)x + i * 8, 8);
            break;
        case CMD_BIND_SEPARATE_SAMPLERS:
            for (uint64_t i = 0; i < r->x[2] && r->x[1] + i < 32 && r->x[0] < 8; i++)
                memcpy(&st.sepsmp[r->x[0]][r->x[1] + i], (uint8_t *)x + i * 8, 8);
            break;
        case CMD_SET_TEXTURE_POOL: st.tpool = (NvnDescPool *)(uintptr_t)r->x[0]; break;
        case CMD_SET_SAMPLER_POOL: st.spool = (NvnDescPool *)(uintptr_t)r->x[0]; break;
        case CMD_SET_RENDER_TARGETS: {
            const struct { uint64_t tex[8]; NvnTextureView views[8]; uint8_t has_view[8]; uint64_t depth;
                           NvnTextureView dview; uint8_t has_dview; } *rt = x;
            RtState prev = st.rt;  // the same targets again: keep the pass (a restart = full barrier + reload)
            memset(&st.rt, 0, sizeof st.rt);
            st.rt.ncolor = (int)r->x[0] > 8 ? 8 : (int)r->x[0];
            for (int i = 0; i < st.rt.ncolor; i++) {
                st.rt.color[i] = (NvnTexture *)(uintptr_t)rt->tex[i];
                st.rt.cview[i] = rt->views[i];
                st.rt.has_cview[i] = rt->has_view[i];
                NvnTexture *ct = st.rt.color[i];
                static int nlog3d, nlogcube = -1;
                if (ct && (ct->depth > 1 || ct->target == 2) && nlog3d++ < 32)  // (layered / volume targets: rare, worth a line)
                    LOG("[rt] color%d %p %ux%ux%u target %u fmt %#x at %llx view(mask %#x layers %u+%u)\n", i, (void *)ct,
                        ct->width, ct->height, ct->depth, ct->target, ct->format, (unsigned long long)ct->addr,
                        rt->has_view[i] ? rt->views[i].setmask : 0, rt->views[i].min_layer, rt->views[i].num_layers);
                if (nlogcube < 0) nlogcube = getenv("NX_LOG_CUBE_RT") ? 0 : 1 << 30;  // (debug) NX_LOG_CUBE_RT=1: cube targets
                if (ct && (ct->target == 8 || ct->target == 9) && nlogcube++ < 600)  // (the first 600: face, level, frame)
                    LOG("[rt] frame %llu: cube color%d %p %ux%u fmt %#x view(mask %#x level %u+%u layers %u+%u)\n",
                        (unsigned long long)renderer_present_count(), i, (void *)ct, ct->width, ct->height, ct->format,
                        rt->has_view[i] ? rt->views[i].setmask : 0, rt->views[i].base_level, rt->views[i].num_levels,
                        rt->views[i].min_layer, rt->views[i].num_layers);
            }
            st.rt.depth = (NvnTexture *)(uintptr_t)rt->depth;
            st.rt.dview = rt->dview;
            st.rt.has_dview = rt->has_dview;
            static int always = -1;
            if (always < 0) always = getenv("NX_VK_PASS_RESTART") != NULL;
            if (always || memcmp(&prev, &st.rt, sizeof prev)) st.rt_dirty = true;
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
        case CMD_SET_DEPTH_CLAMP:
            st.depth_clamp = r->x[0] != 0;
            if (st.depth_clamp && !g_vk.depth_clamp) redline("depth clamp not applied (Vulkan)", "no depthClamp feature");
            break;
        case CMD_SET_ALPHA_REF: st.alpha_ref = r->f[0]; break;
        case CMD_SET_POINT_SIZE: st.point_size = r->f[0]; break;
        case CMD_SET_PRIMITIVE_RESTART: st.prim_restart = r->x[0] != 0; st.restart_index = (uint32_t)r->x[1]; break;
        case CMD_SET_COPY_STRIDES: st.copy_row_stride = r->x[0]; st.copy_image_stride = r->x[1]; break;
        case CMD_CLEAR_COLOR: {
            snap_reason = "clear-color"; snapshots_invalidate(NULL);
            int index = (int)r->x[0];
            if (ENV("NX_LOG_CLEARS") && index < st.rt.ncolor && st.rt.color[index])
                LOG("[cclear] frame %llu idx %d %ux%u f%#x mask %#x kind %d color %g %g %g %g (%08x %08x %08x %08x)\n",
                    (unsigned long long)renderer_present_count(), index, st.rt.color[index]->width, st.rt.color[index]->height,
                    st.rt.color[index]->format, (uint32_t)r->x[2], (int)r->x[5], ((const float *)x)[0], ((const float *)x)[1],
                    ((const float *)x)[2], ((const float *)x)[3], ((const uint32_t *)x)[0], ((const uint32_t *)x)[1],
                    ((const uint32_t *)x)[2], ((const uint32_t *)x)[3]);
            if (ct_on() && index < st.rt.ncolor && st.rt.color[index])
                LOG("[ct] clear-color %p mask %#x sc %d %d %d %d\n", (void *)st.rt.color[index], (uint32_t)r->x[2], st.scissor[0][0], st.scissor[0][1],
                    st.scissor[0][2], st.scissor[0][3]);
            if (index < st.rt.ncolor && st.rt.color[index]) storage_sync(st.rt.color[index]), storage_written(st.rt.color[index]);
            if (index < st.rt.ncolor && st.rt.color[index]) alias_before_write(st.rt.color[index], 0, "clear");
            if (index < st.rt.ncolor && st.rt.color[index]) clear(index, (int)r->x[5], x, (uint32_t)r->x[2], false, 0, false, 0, 0);
            break;
        }
        case CMD_CLEAR_TEXTURE: {
            // ClearTexture(cmd, texture, view, region, color, mask): a render-target clear of the texture alone (renderer.m)
            const struct { uint64_t tex; NvnTextureView view; uint8_t has_view; int32_t region[6]; float color[4]; } *ct = x;
            NvnTexture *t = (NvnTexture *)(uintptr_t)ct->tex;
            if (!t) break;
            snap_reason = "clear-texture"; snapshots_invalidate(NULL);
            storage_sync(t);
            storage_written(t);
            alias_before_write(t, 0, "clear");
            RtState saved = st.rt;
            int32_t sc[4];
            memcpy(sc, st.scissor[0], sizeof sc);
            vk_end_pass();
            memset(&st.rt, 0, sizeof st.rt);
            st.rt.ncolor = 1;
            st.rt.color[0] = t;
            if (ct->has_view) { st.rt.cview[0] = ct->view; st.rt.has_cview[0] = 1; }
            st.rt_dirty = true;
            const int32_t *rg = ct->region;
            if (rg[3] > 0 && rg[4] > 0) { st.scissor[0][0] = rg[0]; st.scissor[0][1] = rg[1]; st.scissor[0][2] = rg[3]; st.scissor[0][3] = rg[4]; }
            else { st.scissor[0][0] = st.scissor[0][1] = 0; st.scissor[0][2] = st.scissor[0][3] = 16384; }
            clear(0, (int)r->x[6], ct->color, (uint32_t)r->x[4] ? (uint32_t)r->x[4] : 0xF, false, 0, false, 0, 0);
            vk_end_pass();
            st.rt = saved;
            memcpy(st.scissor[0], sc, sizeof sc);
            st.rt_dirty = true;
            break;
        }
        case CMD_CLEAR_DEPTH_STENCIL:
            snap_reason = "clear-depth"; snapshots_invalidate(NULL);
            if (ct_on() && st.rt.depth)
                LOG("[ct] clear-depth %p d%d s%d sc %d %d %d %d\n", (void *)st.rt.depth, r->x[0] != 0, r->x[2] != 0, st.scissor[0][0],
                    st.scissor[0][1], st.scissor[0][2], st.scissor[0][3]);
            if (st.rt.depth && naliases) {  // (copy aliases: which aspects of the depth target this clear replaces whole)
                NvnTexture *d = st.rt.depth;
                bool whole = st.scissor[0][0] <= 0 && st.scissor[0][1] <= 0 && (int64_t)st.scissor[0][0] + st.scissor[0][2] >= (int64_t)d->width &&
                             (int64_t)st.scissor[0][1] + st.scissor[0][3] >= (int64_t)d->height &&
                             !(st.rt.has_dview && (((st.rt.dview.setmask & 1) && st.rt.dview.base_level) ||
                                                   ((st.rt.dview.setmask & 2) && st.rt.dview.min_layer)));
                for (int i = 0; i < st.rt.ncolor; i++)  // (the clear covers the smallest attachment only)
                    if (st.rt.color[i] && (st.rt.color[i]->width < d->width || st.rt.color[i]->height < d->height)) whole = false;
                VkImageAspectFlags full = 0;
                if (whole && r->x[0] != 0) full |= VK_IMAGE_ASPECT_DEPTH_BIT;
                if (whole && renderer_format_has_stencil(d->format) && (r->x[2] & 0xFF) == 0xFF) full |= VK_IMAGE_ASPECT_STENCIL_BIT;
                if (!renderer_format_has_stencil(d->format)) full |= VK_IMAGE_ASPECT_STENCIL_BIT;
                if (ct_on())
                    LOG("[ct] alias clear %p full %#x (whole %d, x0 %llu x1 %#llx x2 %#llx, dview %d/%#x, ncolor %d)\n", (void *)d, full, whole,
                        (unsigned long long)r->x[0], (unsigned long long)r->x[1], (unsigned long long)r->x[2], st.rt.has_dview,
                        st.rt.dview.setmask, st.rt.ncolor);
                alias_before_write(d, full, "clear");
            }
            if (st.rt.depth) {
                bool has_stencil = renderer_format_has_stencil(st.rt.depth->format);
                clear(-1, 0, NULL, 0, r->x[0] != 0, r->f[0], has_stencil && r->x[2] != 0, (uint32_t)r->x[1], (uint32_t)r->x[2]);
            }
            break;
        case CMD_RESET_COUNTER: occ_reset((uint32_t)r->x[0]); break;
        case CMD_SET_RENDER_ENABLE: occ_render_enable(r->x[0] != 0); break;
        case CMD_SET_RENDER_ENABLE_COND: occ_conditional((uint32_t)r->x[0], r->x[1]); break;
        case CMD_DISPATCH: dispatch_compute((uint32_t)r->x[0], (uint32_t)r->x[1], (uint32_t)r->x[2]); break;
        case CMD_DRAW_ARRAYS_INDIRECT: draw_indirect(r, false, r->x[1], 0, 1, 0); break;
        case CMD_DRAW_ELEMENTS_INDIRECT: draw_indirect(r, true, r->x[3], 0, 1, 0); break;
        case CMD_DRAW_MESH_TASKS: draw_mesh(r); break;
        case CMD_MULTI_DRAW_ARRAYS_INDIRECT: draw_indirect(r, false, r->x[1], r->x[2], (uint32_t)r->x[3], (uint32_t)r->x[4]); break;
        case CMD_MULTI_DRAW_ELEMENTS_INDIRECT: draw_indirect(r, true, r->x[3], r->x[4], (uint32_t)r->x[5], (uint32_t)r->x[6]); break;
        case CMD_DISPATCH_INDIRECT: {
            const uint32_t *g = os_readable(r->x[0], 12) ? (const uint32_t *)GP(r->x[0]) : NULL;  // (the values now: only for what the program's support data says)
            dispatch_ind = r->x[0];
            dispatch_compute(g && g[0] ? g[0] : 1, g && g[1] ? g[1] : 1, g && g[2] ? g[2] : 1);
            dispatch_ind = 0;
            break;
        }
        case CMD_DRAW_ARRAYS: draw(r, false); break;
        case CMD_DRAW_ELEMENTS: draw(r, true); break;
        case CMD_UPDATE_UNIFORM_BUFFER:
            FC_MEM(r->x[0] + r->x[2], r->x[3]);
            memcpy((void *)GP(r->x[0] + r->x[2]), x, r->x[3]);
            guest_copy_written(r->x[0] + r->x[2], r->x[3]);
            break;
        case CMD_FENCE_SYNC: {
            static int fence_flush = -1;
            if (fence_flush < 0) fence_flush = getenv("NX_FENCE_FLUSH") ? 1 : 0;
            if (fence_flush) renderer_flush();
            extern void nvn_sync_set_seq(uint64_t guest, uint64_t seq);
            if (r->x[0]) nvn_sync_set_seq(r->x[0], renderer_fence_seq());
            break;
        }
        case CMD_SIGNAL_EVENT:  // (event, mode, location, flags, value)
            ev_push(r->x[0], (uint32_t)r->x[1], (uint32_t)r->x[4], renderer_fence_seq());
            break;
        case CMD_REPORT_COUNTER: {
            // The game times its GPU work with these (two per frame) and drops to 30 fps when that looks slow: the
            // host clock now, replaced by the GPU's time at this point once the submission is done (cq_resolve).
            uint64_t *out = (uint64_t *)GP(r->x[1]);
            uint32_t type = (uint32_t)r->x[0];
            static uint32_t seen;
            if (type < 32 && !(seen & (1u << type))) { seen |= 1u << type; LOG("[nvn] ReportCounter type %u\n", type); }
            if (ct_on()) LOG("[ct] report counter type %u to %llx\n", type, (unsigned long long)r->x[1]);
            int mode = vk_counter_mode();
            static uint64_t frame_seen = ~0ull, frame_ts;
            extern uint64_t vk_frame_counter(void);
            if (mode == 1 && vk_frame_counter() != frame_seen) { frame_seen = vk_frame_counter(); frame_ts = ns_to_gpu_ticks(plat_now_ns()); }
            if (!out) break;
            if (type != 1) out[0] = 0;  // (SAMPLES_PASSED: the GPU writes it, occ_report)
            out[1] = mode == 1 ? frame_ts : mode == 3 ? SDL_GetTicksNS() : ns_to_gpu_ticks(plat_now_ns());  // (3 legacy: ns, the old bug)
            if (type == 1) {  // SAMPLES_PASSED: the occlusion query's value replaces the 0 (occ_report)
                occ_report(r->x[1], out);
                break;
            }
            static uint64_t *prev_out;  // (frame pacing: the pair's start)
            if (mode == 0 || mode == 2) out[1] = pace_end_counter(prev_out, out, out[1]);
            prev_out = out;
            {   // (test) NX_TEST_COUNTER_DELAY_MS=<ms>: stall the host after a frame's first counter - a slow CPU
                static double delay = -1;
                static uint64_t delayed_frame = ~0ull;
                if (delay < 0) delay = getenv("NX_TEST_COUNTER_DELAY_MS") ? atof(getenv("NX_TEST_COUNTER_DELAY_MS")) : 0;
                if (delay > 0 && vk_frame_counter() != delayed_frame) {
                    delayed_frame = vk_frame_counter();
                    SDL_DelayPrecise((Uint64)(delay * 1e6));
                }
            }
            if (mode == 2 && type == 0) {  // (type 0: timestamp)
                VkCommandBuffer cb = vk_cmd();  // (first: may begin the buffer, which resets the slot's queries)
                CounterQ *q = &cq[cur_sub];
                pthread_mutex_lock(&cq_lock);
                if (q->pool && q->n < CQ_MAX) {
                    vkCmdWriteTimestamp2(cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, q->pool, q->n);
                    q->out[q->n++] = out;
                }
                pthread_mutex_unlock(&cq_lock);
            }
            break;
        }
        case CMD_COPY_TEXTURE_TO_TEXTURE: {
            const TexRefRec *t = x;
            dlss_mv = (r->x[6] & 0x30) == 0x30 ? &t[2] : NULL;  // (the DLSS stand-in's motion vectors and their scale)
            dlss_depth = (r->x[6] & 0x50) == 0x50 ? &t[3] : NULL;
            dlss_mv_scale[0] = r->f[0], dlss_mv_scale[1] = r->f[1];
            copy_texture(&t[0], &t[1], r->x[6]);
            break;
        }
        case CMD_DOWNSAMPLE: { const TexRefRec *t = x; copy_texture(&t[0], &t[1], 1); break; }
        case CMD_COPY_BUFFER_TO_TEXTURE: copy_buffer_to_texture(r->x[0], x); break;
        case CMD_COPY_TEXTURE_TO_BUFFER: copy_texture_to_buffer(x, r->x[3]); break;
        case CMD_COPY_BUFFER_TO_BUFFER:
            writes_to_hit(r->x[1], r->x[2], "buffer -> buffer copy", r->x[0]);
            wait_why = "buffer -> buffer copy";
            renderer_flush();
            FC_MEM(r->x[0], r->x[2]);
            FC_MEM(r->x[1], r->x[2]);
            memmove((void *)GP(r->x[1]), (void *)GP(r->x[0]), r->x[2]);
            break;
        default: break;
        }
        p += r->size;
    }
}

void backend_execute(uint64_t handle) {
    PROF_T0();
    if (g_fc_on) fc_submit_begin();
    exec_list(cmd_resolve(handle), 0);
    if (g_fc_on) fc_submit_end();
    PROF_ADD(prof_exec);
    if (prof) cum_exec += SDL_GetTicksNS() - prof_t0_;
    static int sync_submit = -1;
    if (sync_submit < 0) sync_submit = getenv("NX_SYNC_SUBMIT") ? 1 : 0;
    if (sync_submit) renderer_flush();
    else renderer_submit();
}
