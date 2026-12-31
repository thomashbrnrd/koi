// NVN objects, builders, and state objects (everything except command recording).
#include <pthread.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "nvn.h"
#include "../waits64.h"
#include "redline.h"
#include "shaders.h"

void renderer_sync(void);

// The Vulkan backend is single-threaded (one command buffer being recorded, one submission stream), but games may
// submit, present and write textures from several threads (Fire Emblem: Three Houses does): every call into it from
// here goes through BACKEND(...), one thread at a time. Recursive per thread, as backend calls can nest.
static OsMutex backend_lock = OS_MUTEX_INIT;
static __thread int backend_depth;
static void backend_enter(void) { if (backend_depth++ == 0) os_mutex_lock(&backend_lock); }
static void backend_leave(void) { if (--backend_depth == 0) os_mutex_unlock(&backend_lock); }
#define BACKEND(call) do { backend_enter(); call; backend_leave(); } while (0)

static uint64_t next_debug_id = 1;

// ================================================================== device
// NVNdeviceInfo -> value
static uint32_t device_integer(uint32_t which) {
    static const uint32_t v[] = {
        [0] = 53, [1] = 312,           // API version (v1.4.1 wants 53.312 or later; LAS reports 53.207)
        [2] = 14, [3] = 65536, [4] = 256, [5] = 8, [6] = 16, [7] = 4, [8] = 16, [9] = 32,
        [10] = 16, [11] = 4, [12] = 4, [13] = 4, [14] = 16, [15] = 32, [16] = 32,
        [17] = 256, [18] = 256,        // reserved texture / sampler descriptors
        [19] = 4, [20] = 8, [21] = 0x10000, [22] = 0x1000,
        [23] = 256, [24] = 256, [25] = 4096, [26] = 0x20000, [27] = 16,
        [28] = 1536, [29] = 1024, [30] = 64, [31] = 1536,
        [32] = 0x7FFFFFFF, [33] = 65535, [34] = 65535,
        [35] = 8, [36] = 1048576, [37] = 4096, [38] = 16, [39] = 0x10000,
        [40] = 1, [41] = 1, [42] = 1,  // min/max filtering, stencil8, ASTC
        [43] = 0x40000, [44] = 15, [45] = 2048,
        // GLSLC GPU code versions supported: [46] max major, [47] min major, [48] max minor, [49] min minor (the enum
        // order Super Mario Party checks its shaders against, min <= v <= max on each). Any: the shader translator
        // reads Maxwell code whatever GLSLC version wrote it (1, 5, 1, 15 here had min > max and rejected SMP's).
        [46] = 255, [47] = 0, [48] = 255, [49] = 0,
        // [57]: the linear texture stride alignment - 32, as a pitch-linear texture's pitch is in 32-byte units (and
        // as nvnTextureBuilderGetStorageAlignment says for linear ones). It was 0x1000: BotW pads each row of its
        // linear textures to it (agl TextureData: stride = align(width * bpp, [57])), 16x the memory for a 64-wide
        // RGBA8 one, and ran its resource heaps out (Model/Npc_Rito_Hero_Low.bfres at the title, frame 117).
        [50] = 256, [51] = 1, [52] = 0, [53] = 0, [54] = 0, [55] = 256, [56] = 1, [57] = 32,
        [58] = 1, [59] = 1, [60] = 1, [62] = 1, [63] = 1,
        // [64]: the largest cube texture side - Unreal's NVN RHI takes it for GMaxCubeTextureDimensions, the clamp of
        // its reflection capture and sky light resolutions. It was 1 (a flag, we thought): Pikmin 4's reflection
        // captures came out 1x1, none registered, every room lit and mirrored by the bare sky - milky, Pikmin pink /
        // white instead of red / yellow (feedback 20261022_234534 snap 5). Maxwell's 16384, as [61].
        [64] = 16384,
        // [61]: the largest texture side - Unreal's NVN RHI takes it for GMaxTextureDimensions (cube, shadow depth
        // too) and its mip count from it. It was 1: Pikmin 4 clamped its 1280x720 viewport to 1x0, and a render
        // target resized to that came out null (the crash at frame ~110). Maxwell's 16384, as Unreal's default.
        [61] = 16384,
        // [81]: a queue's command memory size - Darksiders II passes it to nvnQueueBuilderSetCommandMemorySize and
        // SetCommandFlushThreshold (0 before: past the table). 64 KB, as nvnQueueBuilderSetDefaults sets.
        [81] = 0x10000,
        // [103]: a buffer alignment - Switch 2 Ocarina of Time's movie upscaler rounds its memory pool sizes up to it (0: pools of
        // size 0, a buffer at offset -1, an abort in MovieOperateThread). 256, as the uniform buffer alignment.
        [103] = 256,
    };
    // NX_NVN_API=<major>.<minor> (game.toml [env]): the API version this game's NVN headers want - NVN is linked into
    // each game, so the driver it asks is always its own. totk: 55.15 or later, major exactly 55, or it makes no device
    if (which <= 1 && ENV("NX_NVN_API")) {
        unsigned maj = 0, min = 0;
        if (sscanf(ENV("NX_NVN_API"), "%u.%u", &maj, &min) == 2) return which ? min : maj;
    }
    {   // (debug) NX_NVN_DEVINT=<which>=<value>[,...]: a device integer overridden (which ones a game's choices hang on)
        const char *e = ENV("NX_NVN_DEVINT");
        for (const char *p = e; p && *p; p = strchr(p, ',') ? strchr(p, ',') + 1 : NULL) {
            unsigned w = 0, val = 0;
            if (sscanf(p, "%u=%u", &w, &val) == 2 && w == which) return val;
        }
    }
    return which < sizeof v / sizeof *v ? v[which] : 0;
}

NVN(nvnDeviceBuilderSetDefaults) { G(uint32_t, A(0), 0) = 0; }
NVN(nvnDeviceBuilderSetFlags) { G(uint32_t, A(0), 0) = (uint32_t)A(1); }
NVN(nvnDeviceBuilderGetFlags) { RET(G(uint32_t, A(0), 0)); }
NVN(nvnDeviceInitialize) {
    static bool once;
    if (!once) { once = true; BACKEND(backend_init()); }
    LOG("[nvn] device initialized\n");
    RET(1);
}
NVN(nvnDeviceFinalize) { (void)c; }
NVN(nvnDeviceSetDebugLabel) { (void)c; }
NVN(nvnCommandBufferSetComputeWorkloadPriority) { (void)c; }  // (a scheduling hint: one queue here)
NVN(nvnDeviceGetInteger) {
    static volatile uint64_t seen[4];  // (each query once in the log: what a game sizes from these)
    uint32_t which = (uint32_t)A(1);
    if (which < 256 && !(__atomic_fetch_or(&seen[which / 64], 1ull << (which % 64), __ATOMIC_RELAXED) & (1ull << (which % 64))))
        LOG("[nvn] device integer %u = %u (from guest %llx)\n", which, device_integer(which), (unsigned long long)c->x[30]);
    *(int32_t *)AP(2) = (int32_t)device_integer(which);
}
NVN(nvnDeviceGetCurrentTimestampInNanoseconds) {
    RET(os_now_ns());
}
NVN(nvnDeviceGetTimestampInNanoseconds) {  // counter.timestamp: Switch GPU ticks (614.4 MHz, as the counters are written)
    RET((uint64_t)((unsigned __int128)G(uint64_t, A(1), 8) * 625 / 384));
}
NVN(nvnDeviceSetIntermediateShaderCache) { (void)c; }
NVN(nvnDeviceGetTextureHandle) { RET((A(1) & 0xFFFFF) | ((A(2) & 0xFFF) << 20)); }
NVN(nvnDeviceGetTexelFetchHandle) { RET(A(1) & 0xFFFFF); }
NVN(nvnDeviceGetImageHandle) { RET(A(1) & 0xFFFFF); }
// (a struct: 32-bit code passes where to put it, before the arguments)
#define RET_HANDLE(v) do { uint64_t v_ = (v); if (g_arm32) ST64(A(0), v_); else RET(v_); } while (0)
NVN(nvnDeviceGetSeparateTextureHandle) { RET_HANDLE((g_arm32 ? c->x[2] : A(1)) & 0xFFFFF); }
NVN(nvnDeviceGetSeparateSamplerHandle) { RET_HANDLE(((g_arm32 ? c->x[2] : A(1)) & 0xFFF) << 20); }
NVN(nvnDeviceInstallDebugCallback) { (void)c; }
NVN(nvnDeviceGenerateDebugDomainId) { RET(1); }
static uint32_t window_origin, depth_mode;
NVN(nvnDeviceSetWindowOriginMode) { window_origin = (uint32_t)A(1); LOG("[nvn] window origin mode %u\n", window_origin); }
uint32_t nvn_window_origin(void) { return window_origin; }
uint32_t nvn_depth_mode(void) { return depth_mode; }
void nvn_set_modes(uint32_t origin, uint32_t depth) { window_origin = origin; depth_mode = depth; }  // (a frame replay)
NVN(nvnDeviceGetWindowOriginMode) { RET(window_origin); }
NVN(nvnDeviceSetDepthMode) { depth_mode = (uint32_t)A(1); LOG("[nvn] depth mode %u\n", depth_mode); }
NVN(nvnDeviceGetDepthMode) { RET(depth_mode); }
NVN(nvnDeviceRegisterFastClearColor) { RET(1); }
NVN(nvnDeviceRegisterFastClearColori) { RET(1); }
NVN(nvnDeviceRegisterFastClearColorui) { RET(1); }
NVN(nvnDeviceRegisterFastClearDepth) { RET(1); }
NVN(nvnDeviceApplyDeferredFinalizes) { (void)c; }
NVN(nvnDeviceFinalizeCommandHandle) { (void)c; }
NVN(nvnDeviceIsExternalDebuggerAttached) { RET(0); }
NVN(nvnSetExternalDebuggerEnabledNVX) { (void)c; (void)na; }  // (no debugger here: nothing to enable)
NVN(nvnDeviceWalkDebugDatabase) { (void)c; }

// ================================================================== queue
// QueueBuilder layout: device@0 flags@8 cmd@0xC compute@0x10 control@0x14 mem@0x18 memsize@0x20
//                      flush@0x28 priority@0x2C
NVN(nvnQueueBuilderSetDevice) { G(uint64_t, A(0), 0) = A(1); }
NVN(nvnQueueBuilderSetPrimaryQueue) { (void)c; }  // (NVN2: a queue that follows another)
NVN(nvnQueueBuilderSetDefaults) {
    memset(AP(0), 0, 0x30);
    G(uint32_t, A(0), 0x0C) = 0x10000;
    G(uint32_t, A(0), 0x10) = 0x40000;
    G(uint32_t, A(0), 0x14) = 0x4000;
    G(uint32_t, A(0), 0x28) = 0x8000;
    G(uint32_t, A(0), 0x2C) = 1;
}
NVN(nvnQueueBuilderSetFlags) { G(uint32_t, A(0), 8) = (uint32_t)A(1); }
NVN(nvnQueueBuilderSetCommandMemorySize) { G(uint32_t, A(0), 0x0C) = (uint32_t)A(1); }
NVN(nvnQueueBuilderSetComputeMemorySize) { G(uint32_t, A(0), 0x10) = (uint32_t)A(1); }
NVN(nvnQueueBuilderSetControlMemorySize) { G(uint32_t, A(0), 0x14) = (uint32_t)A(1); }
NVN(nvnQueueBuilderSetQueueMemory) { G(uint64_t, A(0), 0x18) = A(1); G(uint64_t, A(0), 0x20) = A(2); }
NVN(nvnQueueBuilderSetCommandFlushThreshold) { G(uint32_t, A(0), 0x28) = (uint32_t)A(1); }
NVN(nvnQueueBuilderSetQueuePriority) { G(uint32_t, A(0), 0x2C) = (uint32_t)A(1); }
NVN(nvnQueueBuilderGetDevice) { RET(G(uint64_t, A(0), 0)); }
NVN(nvnQueueBuilderGetFlags) { RET(G(uint32_t, A(0), 8)); }
NVN(nvnQueueBuilderGetCommandMemorySize) { *(int32_t *)AP(1) = G(int32_t, A(0), 0x0C); RET(1); }
NVN(nvnQueueBuilderGetComputeMemorySize) { *(int32_t *)AP(1) = G(int32_t, A(0), 0x10); RET(1); }
NVN(nvnQueueBuilderGetControlMemorySize) { *(int32_t *)AP(1) = G(int32_t, A(0), 0x14); RET(1); }
NVN(nvnQueueBuilderGetCommandFlushThreshold) { *(int32_t *)AP(1) = G(int32_t, A(0), 0x28); RET(1); }
NVN(nvnQueueBuilderGetQueuePriority) { RET(G(uint32_t, A(0), 0x2C)); }
NVN(nvnQueueBuilderGetMemorySize) { RET(0x10000); }  // required queue memory
// The queue memory a game has to give the queue (nvnQueueBuilderSetQueueMemory), from the builder's sizes - not the size
// it gave (that was returned here: 0 before SetQueueMemory, and Darksiders II allocates this much, gets null for 0 and
// gives up making its device - its game thread ended right after nvnDeviceInitialize, no frame ever drawn).
NVN(nvnQueueBuilderGetQueueMemorySize) {
    uint64_t n = (uint64_t)G(uint32_t, A(0), 0x0C) + G(uint32_t, A(0), 0x10) + G(uint32_t, A(0), 0x14);
    RET(n < 0x10000 ? 0x10000 : (n + 0xFFF) & ~0xFFFull);
}
NVN(nvnQueueBuilderGetMemory) { RET(G(uint64_t, A(0), 0x18)); }

NVN(nvnQueueInitialize) { RET(1); }
NVN(nvnQueueFinalize) { (void)c; }
NVN(nvnQueueSetDebugLabel) { (void)c; }
NVN(nvnQueueGetError) { RET(0); }
NVN(nvnQueueGetTotalCommandMemoryUsed) { RET(0); }
NVN(nvnQueueGetTotalControlMemoryUsed) { RET(0); }
NVN(nvnQueueGetTotalComputeMemoryUsed) { RET(0); }
NVN(nvnQueueResetMemoryUsageCounts) { (void)c; }
// (NX_LOG_PACE: a frame's timeline against the previous present's vsync deadline - when its submits start and end)
// NX_PRESENT_INTERVAL=<n>: present every n vsyncs whatever the game sets (BotW at 60 fps: games/botw/patches.py),
// and the vsyncs each frame took, for the game's frame-time scaling (rt_frame_vblanks)
static int g_forced_interval = -1;
static volatile uint64_t g_last_deadline;  // (NX_LOG_PACE: event times are logged against the last vsync deadline)
uint64_t nvn_pace_now_rel(void) { return os_now_ns() - g_last_deadline; }  // (as a signed value: now against the last deadline)
static uint32_t g_frame_vblanks;
// (generated code: games/botw/patches.py at the game's VFR::updateInterval call) the vsyncs the last frame took, in place
// of the game's own measure (`game`, which never goes under its 2-vsync minimum). A game that asks can run at 60 fps:
// every vsync, unless NX_PRESENT_INTERVAL says otherwise; one that doesn't (a version not patched) keeps its own rate
static bool g_unlocked;            // (NX_UNLOCK_FPS: no vsync pacing)
static volatile uint64_t g_frame_ns;  // the time between the last two presents
uint32_t rt_frame_vblanks(uint32_t game) {
    if (g_unlocked) return 1;  // (the step comes from the frame time: rt_frame_ratio)
    if (!g_forced_interval) g_forced_interval = 1;
    if (g_forced_interval < 0 || !g_frame_vblanks) return game;
    return g_frame_vblanks < 3 ? g_frame_vblanks : 3;  // (the game's own maximum: 20 fps)
}
// (generated code: games/botw/patches.py in VFR::updateInterval) the game's step ratio over its 30 fps base; unlocked,
// from the time the last frame took - the game keeps real time at whatever rate frames come (1/60 s: 0.5)
float rt_frame_ratio(float game) {
    if (!g_unlocked || !g_frame_ns) return game;
    double r = (double)g_frame_ns * 30e-9;
    r = r < 0.125 ? 0.125 : r > 1.5 ? 1.5 : r;  // (240 fps .. the game's own 20 fps floor)
    static uint32_t n;
    if (ENV("NX_LOG_PACE") && n++ % 600 == 0) LOG("[frame] step ratio %.3f (game's %.3f), frame %.2f ms\n", r, game, g_frame_ns / 1e6);
    return (float)r;
}
// (generated code: games/pikmin4/patches.py) an Unreal game's frame rate. NX_MAX_FPS=<n> (unset: the game's own, 30 in
// Pikmin 4) is the rate its fixed frame rate waits to (the engine's game thread sleeps to 1 / n), and the RHI's sync
// interval (rhi.SyncInterval: the vsyncs between presents, which it waits for itself) 60 / n - none for a rate that
// doesn't divide 60 (the engine's wait alone paces it). The world's step follows the frame's real time between the two
// (rt_frame_step_rate): a frame that misses n doesn't slow the game down, one under the game's own rate does (as on
// the console).
static int max_fps(void) {
    static int want = -2;
    if (want == -2) {
        want = getenv("NX_MAX_FPS") ? atoi(getenv("NX_MAX_FPS")) : -1;
        if (want == 0) want = -1;  // (no fixed frame rate of 0: the step is 1 / n)
    }
    return want;
}
// (at each read of UEngine::FixedFrameRate)
float rt_fixed_frame_rate(float game) {
    int n = max_fps();
    static float logged = -1;  // (each new value the game has)
    if (game != logged) { logged = game; LOG("[frame] FixedFrameRate: the game's %.1f -> %.1f\n", game, n < 0 ? game : (float)n); }
    return n < 0 ? game : (float)n;
}
// (where the engine steps its clock by 1 / FixedFrameRate, once a frame) the rate of the frame's real time since the
// last step, between the game's own rate and NX_MAX_FPS
float rt_frame_step_rate(float game) {
    int n = max_fps();
    static uint64_t last;
    uint64_t now = os_now_ns(), dt = last ? now - last : 0;
    last = now;
    if (n < 0 || !dt) return n < 0 ? game : (float)n;
    double r = 1e9 / (double)dt;
    r = r > n ? n : r < game ? game : r;
    static double stepped, real;  // NX_LOG_PACE: every 600 frames, the game's time against the real time
    static uint32_t k;
    stepped += 1 / r, real += dt / 1e9;
    if (++k % 600 == 0 && ENV("NX_LOG_PACE")) {
        LOG("[frame] Unreal's clock: %.2f s in %.2f s (%.1f fps)\n", stepped, real, 600 / real);
        stepped = real = 0;
    }
    return (float)r;
}
// (at each read of rhi.SyncInterval's value) the vsyncs between presents
uint32_t rt_sync_interval(uint32_t game) {
    int n = max_fps();
    uint32_t v = n < 0 ? game : n <= 60 && 60 % n == 0 ? (uint32_t)(60 / n) : 0;
    static uint32_t logged = ~0u;
    if (game != logged) { logged = game; LOG("[frame] rhi.SyncInterval: the game's %u -> %u\n", game, v); }
    return v;
}
static uint64_t g_frame_sub_first, g_frame_sub_last, g_frame_sub_ns, g_frame_throttle_ns, g_frame_sync_ns;
static int g_frame_syncs;
static int g_frame_subs;

// ---- NX_ASYNC_SUBMIT=1: the backend on a thread of its own, as the console's GPU reads the game's commands on its own.
// Translating a submission to Vulkan is the host's work: done in nvnQueueSubmitCommands, it held the game's render
// thread for it (BotW: ~13 ms a frame), and the game's next frame waits for that thread - 60 fps never fit, though the
// game itself has room for it (with the draws taken out it ran at 60). Here every backend call goes to one host thread
// in order: submits, presents, fences, pool notifications and the graveyard return at once; fence waits wait for their
// own fence (then the GPU), Finish and the rare rest for everything queued. A present waits for the one before it to be
// done (one frame in flight, as a swapchain): the game never runs further ahead than that.
uint64_t renderer_fence_seq(void);
void renderer_wait_seq(uint64_t seq);
typedef struct { int kind; uint64_t a, b, c; void *p; } BJob;
enum { BJ_EXEC, BJ_PRESENT, BJ_FENCE, BJ_POOL_CREATED, BJ_POOL_WRITTEN, BJ_SUBMIT, BJ_POOL_MAP };
void renderer_submit(void);
bool renderer_wait_submitted(uint64_t seq, uint64_t timeout_ns);
#define BJQ 8192
static BJob bjq[BJQ];
static uint64_t bjq_put, bjq_done;  // (jobs queued / run so far: job n is bjq[n % BJQ])
static OsMutex bjq_lock = OS_MUTEX_INIT;
static OsCond bjq_work = OS_COND_INIT, bjq_progress = OS_COND_INIT;
static int g_async = -1;
// NX_ASYNC_FENCE=early (with NX_ASYNC_SUBMIT): a fence counts as reached once its work is translated and submitted -
// the backend thread has read everything it takes from the game's memory - and the GPU has finished the frame before
// it, as emulators with asynchronous GPU emulation do: the GPU runs at most a frame behind. BotW waits for its last
// frame's GPU work at the end of every frame (sead's waitForGpuDone_): translation, then that GPU work, one after the
// other, never fit 60 fps. What the game reads back from the GPU (timer counters, compute results, render targets
// written back) can be a frame old.
// NX_ASYNC_FENCE=ahead: not even the translation is waited for - only the GPU's work up to the last frame the backend
// thread presented. The game's data stays safe through the present throttle (nvnQueuePresentTexture: frame N is queued
// once frame N-1 is translated and presented), so a frame's buffers - BotW alternates two sets - are written again only
// after the frame that used them was translated. BotW waited at the end of each frame for the one before to be
// translated, then recorded the rest of its frame (~2.5 ms) while the backend thread had nothing to do.
static int g_early_fence = -1;
extern bool g_cmd_versions;  // (cmdbuf.c: NX_ASYNC_FENCE=ahead, the lists recorded over while a job may need them)
extern uint64_t g_cmd_job;
static volatile uint64_t g_last_present_seq;  // (the backend thread: its last present's submission)
static bool early_fence(void) {  // (early or ahead)
    if (g_early_fence < 0) {
        const char *e = getenv("NX_ASYNC_FENCE");
        g_early_fence = !e ? 0 : !strcmp(e, "early") ? 1 : !strcmp(e, "ahead") ? 2 : 0;
        g_cmd_versions = g_early_fence == 2;
    }
    return g_early_fence;
}
static bool ahead_fence(void) { return early_fence() && g_early_fence == 2; }
static bool async_on(void) {
    if (g_async < 0) g_async = getenv("NX_ASYNC_SUBMIT") && atoi(getenv("NX_ASYNC_SUBMIT")) > 0;
    return g_async;
}
bool nvn_early_fences(void) { return async_on() && early_fence(); }
static void grave_reap(void);
static void bjob_run(BJob *j) {
    switch (j->kind) {
    case BJ_EXEC: {
        static int log = -1;  // (NX_LOG_PACE: when the backend thread translated it, against the last vsync deadline)
        if (log < 0) log = getenv("NX_LOG_PACE") != NULL;
        uint64_t t0 = log ? os_now_ns() : 0;
        backend_execute(j->a);
        if (log)
            LOG("[frame] exec %+.2f..%+.2f ms\n", ((int64_t)t0 - (int64_t)g_last_deadline) / 1e6,
                ((int64_t)os_now_ns() - (int64_t)g_last_deadline) / 1e6);
        break;
    }
    case BJ_PRESENT:
        for (int k = 0; k < 4; k++) g_present_window_crop[k] = (int32_t)(j->a >> (16 * k) & 0xFFFF);
        backend_present((NvnTexture *)j->p);
        grave_reap();
        g_last_present_seq = renderer_fence_seq();
        break;
    case BJ_FENCE: {
        NvnSync *s = j->p;
        s->seq = renderer_fence_seq();
        s->early = g_last_present_seq;
        __atomic_store_n(&s->pending, 0, __ATOMIC_RELEASE);
        break;
    }
    case BJ_POOL_CREATED: backend_pool_created(j->a, j->b, (uint32_t)j->c); break;
    case BJ_POOL_WRITTEN: backend_pool_written(j->a, j->b); break;
    case BJ_POOL_MAP: { uint64_t *m = j->p; backend_pool_map(m[0], m[1], m[2], m[3], m[4], m[5]); free(m); break; }
    case BJ_SUBMIT: renderer_submit(); break;  // (a fence waited on is in work not submitted yet: nvnSyncWait)
    }
}
static void bjq_worker(void *arg) {
    (void)arg;
    os_thread_set_name("nvn backend (NX_ASYNC_SUBMIT)");
    os_thread_set_urgent();
    nx_wait_thread = 1;
    for (;;) {
        os_mutex_lock(&bjq_lock);
        if (bjq_done == bjq_put) {
            uint64_t t0 = os_now_ns();
            while (bjq_done == bjq_put) os_cond_wait(&bjq_work, &bjq_lock, -1);
            nx_wait_add(NXW_BACKEND_IDLE, os_now_ns() - t0);
        }
        BJob j = bjq[bjq_done % BJQ];
        g_cmd_job = bjq_done;
        os_mutex_unlock(&bjq_lock);
        backend_enter();
        bjob_run(&j);
        backend_leave();
        os_mutex_lock(&bjq_lock);
        bjq_done++;
        os_cond_broadcast(&bjq_progress);
        os_mutex_unlock(&bjq_lock);
    }
}
static uint64_t bjq_push(BJob j) {  // -> the job's number
    static bool started;
    os_mutex_lock(&bjq_lock);
    if (!started) {
        started = true;
        os_thread_create(bjq_worker, NULL, 16 << 20);
    }
    if (bjq_put - bjq_done >= BJQ) {
        uint64_t t0 = os_now_ns();
        while (bjq_put - bjq_done >= BJQ) os_cond_wait(&bjq_progress, &bjq_lock, -1);
        nx_wait_add(NXW_GAME_FINISH, os_now_ns() - t0);
    }
    uint64_t n = bjq_put++;
    bjq[n % BJQ] = j;
    os_cond_signal(&bjq_work);
    os_mutex_unlock(&bjq_lock);
    return n;
}
static void bjq_wait(uint64_t n) {  // until job n has run
    os_mutex_lock(&bjq_lock);
    while (bjq_done <= n) os_cond_wait(&bjq_progress, &bjq_lock, -1);
    os_mutex_unlock(&bjq_lock);
}
static void bjq_drain(void) {  // until everything queued so far has run
    os_mutex_lock(&bjq_lock);
    uint64_t n = bjq_put;
    os_mutex_unlock(&bjq_lock);
    uint64_t t0 = os_now_ns();
    if (n) bjq_wait(n - 1);
    nx_wait_add(NXW_GAME_FINISH, os_now_ns() - t0);
}

uint64_t nvn_jobs_queued(void) { return __atomic_load_n(&bjq_put, __ATOMIC_ACQUIRE); }  // (cmdbuf.c: when a dead list's
uint64_t nvn_jobs_done(void) { return __atomic_load_n(&bjq_done, __ATOMIC_ACQUIRE); }   //  records may go)

NVN(nvnQueueSubmitCommands) {
    int n = (int)A(1);
    const uint64_t *handles = AP(2);
    uint64_t t0 = os_now_ns();
    {
        static int log = -1;  // (NX_LOG_PACE: the lists of each submit)
        if (log < 0) log = getenv("NX_LOG_PACE") != NULL;
        for (int i = 0; log && i < n && i < 8; i++)
            LOG("[frame] Submit %d/%d: %llx at %+.2f ms\n", i + 1, n, (unsigned long long)handles[i],
                ((int64_t)t0 - (int64_t)g_last_deadline) / 1e6);
    }
    if (async_on()) {
        for (int i = 0; i < n; i++)
            bjq_push((BJob){.kind = BJ_EXEC, .a = handles[i]});
    } else {
        BACKEND(for (int i = 0; i < n; i++) backend_execute(handles[i]));
    }
    uint64_t t1 = os_now_ns();
    if (!g_frame_subs++) g_frame_sub_first = t0;
    g_frame_sub_last = t1, g_frame_sub_ns += t1 - t0;
}
NVN(nvnQueueFlush) { (void)c; }
NVN(nvnQueueFinish) {
    (void)c;
    if (async_on()) bjq_drain();
    BACKEND(renderer_sync());
}

static NvnSync *sync_of(uint64_t guest) {
    NvnSync *s = HOST(NvnSync, guest);
    if (!s) { s = calloc(1, sizeof *s); SET_HOST(guest, s); }
    return s;
}
NVN(nvnQueueFenceSync) {
    NvnSync *s = sync_of(A(1));
    s->signaled = 1;
    if (async_on()) {  // (its submission is known once the backend thread gets to it)
        __atomic_store_n(&s->pending, 1, __ATOMIC_RELEASE);
        bjq_push((BJob){.kind = BJ_FENCE, .p = s});
        return;
    }
    BACKEND(s->seq = renderer_fence_seq());
}
void nvn_sync_set_seq(uint64_t guest, uint64_t seq) {  // (a command list's FenceSync, as it runs)
    NvnSync *s = sync_of(guest);
    s->signaled = 1;
    s->seq = seq;
    s->early = g_last_present_seq;
    __atomic_store_n(&s->pending, 0, __ATOMIC_RELEASE);
}
void nvn_sync_recorded(uint64_t guest) {  // (cmdbuf.c: a FenceSync recorded into a command list: pending until it runs)
    if (async_on()) __atomic_store_n(&sync_of(guest)->pending, 1, __ATOMIC_RELEASE);
}
NVN(nvnQueueWaitSync) {
    static int log = -1, n;  // (debug) NX_LOG_QUEUE_SYNC=1: each queue's waits on a sync (the first 200)
    if (log < 0) log = getenv("NX_LOG_QUEUE_SYNC") != NULL;
    if (log && n++ < 200) {
        NvnSync *s = sync_of(A(1));
        LOG("[qsync] queue %llx waits on sync %llx (signaled %d seq %llu) lr %llx\n", (unsigned long long)A(0),
            (unsigned long long)A(1), s->signaled, (unsigned long long)s->seq, (unsigned long long)c->x[30]);
    }
    RET(1);
}

// ================================================================== sync / event
NVN(nvnSyncInitialize) { SET_HOST(A(0), calloc(1, sizeof(NvnSync))); RET(1); }
NVN(nvnSyncFinalize) { free(HOST(NvnSync, A(0))); SET_HOST(A(0), 0); }
NVN(nvnSyncSetDebugLabel) { (void)c; }
void renderer_flush(void);
NVN(nvnSyncWait) {  // NVN_SYNC_WAIT_RESULT_ALREADY_SIGNALED
    static int flush = -1;
    static uint64_t n;
    if (flush < 0) flush = getenv("NX_SYNC_FLUSH") ? 1 : 0;
    if (ENV("NX_LOG_SYNC") && n++ % 60 == 0) LOG("[nvn] SyncWait #%llu (lr %llx)\n", (unsigned long long)n, c->x[30]);
    static int whole = -1;  // NX_SYNC_ALL=1: old behaviour, wait for all submitted work
    if (whole < 0) whole = getenv("NX_SYNC_ALL") ? 1 : 0;
    NvnSync *s = sync_of(A(0));
    uint64_t t_sw = os_now_ns();
    g_frame_syncs++;
    if (async_on() && ahead_fence() && !flush && !whole) {
        renderer_wait_seq(g_last_present_seq);
        uint64_t t_end = os_now_ns();
        g_frame_sync_ns += t_end - t_sw;
        nx_wait_add(NXW_GAME_FENCE_GPU, t_end - t_sw);
        if (ENV("NX_LOG_PACE"))
            LOG("[frame] SyncWait (ahead) lr %llx: %.2f ms for the GPU (seq %llu) %+.2f..%+.2f\n", (unsigned long long)c->x[30],
                (t_end - t_sw) / 1e6, (unsigned long long)g_last_present_seq, ((int64_t)t_sw - (int64_t)g_last_deadline) / 1e6,
                ((int64_t)t_end - (int64_t)g_last_deadline) / 1e6);
        RET(0);
        return;
    }
    if (async_on() && __atomic_load_n(&s->pending, __ATOMIC_ACQUIRE)) {
        // NX_ASYNC_SUBMIT: the backend thread hasn't reached the fence yet - wait for it, as long as the game allows
        // (nvnSyncWait(sync, timeout ns): NVN_SYNC_WAIT_RESULT_TIMEOUT_EXPIRED = 2 when it doesn't come in time)
        uint64_t timeout = A(1), end = timeout > (1ull << 62) ? ~0ull : os_now_ns() + timeout;
        os_mutex_lock(&bjq_lock);
        while (__atomic_load_n(&s->pending, __ATOMIC_ACQUIRE)) {
            uint64_t now = os_now_ns();
            if (now >= end) break;
            if (bjq_done == bjq_put) {  // (nothing queued: the list with this fence was recorded, never submitted - NVN
                __atomic_store_n(&s->pending, 0, __ATOMIC_RELEASE);  //  arms a sync at submission: it is as it was)
                break;
            }
            os_cond_wait(&bjq_progress, &bjq_lock, end - now < 1000000 ? (int64_t)(end - now) : 1000000);  // (1 ms at most)
        }
        os_mutex_unlock(&bjq_lock);
        if (__atomic_load_n(&s->pending, __ATOMIC_ACQUIRE)) { RET(2); return; }
    }
    if (async_on() && (flush || whole)) bjq_drain();
    uint64_t t_gpu = os_now_ns();
    if (flush) BACKEND(renderer_flush());
    else if (whole) BACKEND(renderer_sync());
    // only the submission that holds this fence. (NX_ASYNC_SUBMIT: without the backend's lock - it waits on the timeline
    // semaphore, thread-safe - or the game's thread would wait for the backend thread's whole current job: BotW's main
    // thread, twice a frame, ~13 ms of translation)
    else if (async_on()) {
        // The fence's submission may still be being built (a FenceSync in a command list gets its number): wait until
        // the backend thread submits it - asking for that if it has nothing else to do - then for the GPU. (Waiting
        // only for what was submitted, as without NX_ASYNC_SUBMIT, let the game go on before the work it fenced.)
        uint64_t t_sub = os_now_ns();
        while (!renderer_wait_submitted(s->seq, 2000000)) {
            os_mutex_lock(&bjq_lock);
            bool idle = bjq_done == bjq_put;
            os_mutex_unlock(&bjq_lock);
            if (idle) bjq_wait(bjq_push((BJob){.kind = BJ_SUBMIT}));
        }
        t_gpu += os_now_ns() - t_sub;  // (still the translation's: its submission)
        renderer_wait_seq(early_fence() ? (s->early < s->seq ? s->early : s->seq) : s->seq);
    } else {
        BACKEND(renderer_wait_seq(s->seq));
    }
    uint64_t t_end = os_now_ns();
    g_frame_sync_ns += t_end - t_sw;
    nx_wait_add(NXW_GAME_FENCE_XLATE, t_gpu - t_sw);
    nx_wait_add(NXW_GAME_FENCE_GPU, t_end - t_gpu);
    {
        static int log = -1;  // (NX_LOG_PACE: each wait - who, for how long for the backend thread, for the GPU)
        if (log < 0) log = getenv("NX_LOG_PACE") != NULL;
        extern uint64_t renderer_fence_seq(void);
        KThread *kt = kernel_current_thread();
        if (log)
            LOG("[frame] SyncWait guest %llu lr %llx: %.2f ms for the backend thread, %.2f ms for the GPU (seq %llu) %+.2f..%+.2f\n",
                kt ? (unsigned long long)kt->id : 0ull, (unsigned long long)c->x[30], (t_gpu - t_sw) / 1e6, (t_end - t_gpu) / 1e6,
                (unsigned long long)s->seq, ((int64_t)t_sw - (int64_t)g_last_deadline) / 1e6,
                ((int64_t)t_end - (int64_t)g_last_deadline) / 1e6);
    }
    RET(0);
}
NVN(nvnSyncCreateGLSync) { RET(0); }
NVN(nvnSyncInitializeFromFencedGLSync) { RET(0); }

// EventBuilder: pool@0 offset@8 ; Event: storage address (u32 value lives in guest memory)
NVN(nvnEventBuilderSetDefaults) { G(uint64_t, A(0), 0) = 0; G(uint64_t, A(0), 8) = 0; }
NVN(nvnEventBuilderSetStorage) { G(uint64_t, A(0), 0) = A(1); G(uint64_t, A(0), 8) = A(2); }
NVN(nvnEventBuilderGetStorage) { RET(G(uint64_t, A(0), 0)); }
NVN(nvnEventBuilderGetMemoryPool) { RET(G(uint64_t, A(0), 0)); }
NVN(nvnEventBuilderGetMemoryOffset) { RET(G(uint64_t, A(0), 8)); }
static uint64_t event_addr(uint64_t ev) { return G(uint64_t, ev, 0); }
NVN(nvnEventInitialize) {
    uint64_t pool = G(uint64_t, A(1), 0), off = G(uint64_t, A(1), 8);
    G(uint64_t, A(0), 0) = HOST(NvnPool, pool)->storage + off;
    G(uint64_t, A(0), 8) = pool;
    G(uint64_t, A(0), 16) = off;
    RET(1);
}
NVN(nvnEventFinalize) { (void)c; }
void renderer_events_poll(void);
bool renderer_events_unsubmitted(void);
NVN(nvnEventGetValue) {
    renderer_events_poll();  // (the GPU's SignalEvents of the submissions done by now)
    uint32_t v = *(uint32_t *)GP(event_addr(A(0)));
    if (!v && !async_on() && renderer_events_unsubmitted()) {  // (a signal still in unsent work: send it, as the
        BACKEND(renderer_submit());                             // Switch's GPU would already run it)
        renderer_events_poll();
        v = *(uint32_t *)GP(event_addr(A(0)));
    }
    if (ENV("NX_LOG_EVENTS")) {  // (debug) the CPU polling an event (cmdbuf.c logs the GPU side)
        static int n;
        if (n++ < 200) LOG("[event] GetValue %llx (memory %llx) = %u (lr %llx)\n", (unsigned long long)A(0),
                           (unsigned long long)event_addr(A(0)), v, (unsigned long long)c->x[30]);
    }
    RET(v);
}
NVN(nvnEventSignal) { *(uint32_t *)GP(event_addr(A(0))) = (uint32_t)A(2); }
NVN(nvnEventGetMemoryPool) { RET(G(uint64_t, A(0), 8)); }
NVN(nvnEventGetMemoryOffset) { RET(G(uint64_t, A(0), 16)); }

// ================================================================== memory pools
// Builder: device@0 flags@8 storage@0x10 size@0x18
NVN(nvnMemoryPoolBuilderSetDevice) { G(uint64_t, A(0), 0) = A(1); }
NVN(nvnMemoryPoolBuilderSetDefaults) { memset(AP(0), 0, 0x20); G(uint32_t, A(0), 8) = 0x9; }
NVN(nvnMemoryPoolBuilderSetFlags) { G(uint32_t, A(0), 8) = (uint32_t)A(1); }
NVN(nvnMemoryPoolBuilderSetStorage) { G(uint64_t, A(0), 0x10) = ADDR(A(1)); G(uint64_t, A(0), 0x18) = A(2); }
NVN(nvnMemoryPoolBuilderGetDevice) { RET(G(uint64_t, A(0), 0)); }
NVN(nvnMemoryPoolBuilderGetFlags) { RET(G(uint32_t, A(0), 8)); }
NVN(nvnMemoryPoolBuilderGetMemory) { RET(G(uint64_t, A(0), 0x10)); }
NVN(nvnMemoryPoolBuilderGetSize) { RET(G(uint64_t, A(0), 0x18)); }

NVN(nvnMemoryPoolInitialize) {
    NvnPool *p = calloc(1, sizeof *p);
    p->storage = G(uint64_t, A(1), 0x10);
    p->size = G(uint64_t, A(1), 0x18);
    p->flags = G(uint32_t, A(1), 8);
    p->obj = A(0);
    SET_HOST(A(0), p);
    if (getenv("NX_LOG_POOLS"))
        LOG("[nvn] pool %llx + %llx flags %x\n", (unsigned long long)p->storage, (unsigned long long)p->size, p->flags);
    if (async_on()) bjq_push((BJob){.kind = BJ_POOL_CREATED, .a = p->storage, .b = p->size, .c = p->flags});
    else BACKEND(backend_pool_created(p->storage, p->size, p->flags));
    RET(1);
}
NVN(nvnMemoryPoolFinalize) {
    NvnPool *p = HOST(NvnPool, A(0));
    cmd_ovf_pool_gone(p);
    free(p);
    SET_HOST(A(0), 0);
}
NVN(nvnMemoryPoolSetDebugLabel) { (void)c; }
NVN(nvnMemoryPoolMap) { RET(HOST(NvnPool, A(0))->storage); }
// GPU address == CPU address. (A pool not initialized yet reads 0: Mario Kart World's allocator asks before it makes one)
NVN(nvnMemoryPoolGetBufferAddress) { NvnPool *p = HOST(NvnPool, A(0)); RET(p ? p->storage : 0); }
NVN(nvnMemoryPoolGetSize) { RET(HOST(NvnPool, A(0))->size); }
NVN(nvnMemoryPoolGetFlags) { RET(HOST(NvnPool, A(0))->flags); }
static void pool_written(uint64_t addr, uint64_t size) {  // (in order with the submissions: NX_ASYNC_SUBMIT)
    if (async_on()) bjq_push((BJob){.kind = BJ_POOL_WRITTEN, .a = addr, .b = size});
    else BACKEND(backend_pool_written(addr, size));
}
NVN(nvnMemoryPoolFlushMappedRange) {
    NvnPool *p = HOST(NvnPool, A(0));
    pool_written(p->storage + A(1), A(2));
}
NVN(nvnMemoryPoolInvalidateMappedRange) { (void)c; }
// Virtual pools (flags 0x200): NVNmappingRequest {physical pool, physical offset, virtual offset, size, storage class}
extern uint64_t renderer_present_count(void);
NVN(nvnMemoryPoolMapVirtual) {
    static int on = -1;
    if (on < 0) on = getenv("NX_LOG_VMAP") != NULL;
    if (on) {
        const uint8_t *q = AP(2);
        for (uint32_t i = 0; i < (uint32_t)A(1); i++, q += 0x28) {
            uint64_t ph = LDPTR(H2G(q), 0);
            NvnPool *pp = ph ? HOST(NvnPool, ph) : NULL;
            LOG("[vmap] pool %llx virt %llx size %llx <- phys %llx (storage %llx size %llx flags %x) + %llx class %x frame %llu\n", (unsigned long long)A(0),
                (unsigned long long)*(const uint64_t *)(q + 16), (unsigned long long)*(const uint64_t *)(q + 24), (unsigned long long)ph,
                (unsigned long long)(pp ? pp->storage : 0), (unsigned long long)(pp ? pp->size : 0), pp ? pp->flags : 0,
                (unsigned long long)*(const uint64_t *)(q + 8), *(const uint32_t *)(q + 32), (unsigned long long)renderer_present_count());
        }
    }
    const uint8_t *q = AP(2);
    for (uint32_t i = 0; i < (uint32_t)A(1); i++, q += 0x28) {
        uint64_t ph = LDPTR(H2G(q), 0);
        NvnPool *pp = ph ? HOST(NvnPool, ph) : NULL;
        {   // NX_DUMP_VMAP=<dir>: the physical memory of mappings of small pools, as it is when mapped
            static const char *dir = (const char *)1;
            static int nd;
            if (dir == (const char *)1) dir = getenv("NX_DUMP_VMAP");
            if (dir && pp && pp->size <= 0x400000 && nd < 40) {
                char path[512];
                uint64_t sz = *(const uint64_t *)(q + 24), po = *(const uint64_t *)(q + 8);
                snprintf(path, sizeof path, "%s/s%03d_%llx_%llx.bin", dir, nd++, (unsigned long long)*(const uint64_t *)(q + 16), (unsigned long long)sz);
                FILE *f = fopen(path, "wb");
                if (f) { fwrite(GP(pp->storage + po), 1, sz, f); fclose(f); }
            }
        }
        uint64_t *m = malloc(6 * sizeof *m);
        m[0] = A(0), m[1] = *(const uint64_t *)(q + 16), m[2] = *(const uint64_t *)(q + 24), m[3] = ph;
        m[4] = *(const uint64_t *)(q + 8), m[5] = pp ? pp->size : 0;
        if (async_on()) bjq_push((BJob){.kind = BJ_POOL_MAP, .p = m});
        else { BACKEND(backend_pool_map(m[0], m[1], m[2], m[3], m[4], m[5])); free(m); }
    }
    RET(1);
}

// ================================================================== buffers
// Builder: device@0 pool@8 offset@0x10 size@0x18. Buffer: address@0 pool@8 offset@0x10 size@0x18 id@0x20
NVN(nvnBufferBuilderSetDevice) { G(uint64_t, A(0), 0) = A(1); }
NVN(nvnBufferBuilderSetDefaults) { memset(AP(0) + 8, 0, 0x18); }
NVN(nvnBufferBuilderSetStorage) {
    G(uint64_t, A(0), 8) = A(1); G(uint64_t, A(0), 0x10) = A(2); G(uint64_t, A(0), 0x18) = A(3);
}
NVN(nvnBufferBuilderGetDevice) { RET(G(uint64_t, A(0), 0)); }
NVN(nvnBufferBuilderGetMemoryPool) { RET(G(uint64_t, A(0), 8)); }
NVN(nvnBufferBuilderGetMemoryOffset) { RET(G(uint64_t, A(0), 0x10)); }
NVN(nvnBufferBuilderGetSize) { RET(G(uint64_t, A(0), 0x18)); }
NVN(nvnBufferInitialize) {
    uint64_t pool = G(uint64_t, A(1), 8), off = G(uint64_t, A(1), 0x10);
    G(uint64_t, A(0), 0) = HOST(NvnPool, pool)->storage + off;
    G(uint64_t, A(0), 8) = pool;
    G(uint64_t, A(0), 0x10) = off;
    G(uint64_t, A(0), 0x18) = G(uint64_t, A(1), 0x18);
    G(uint64_t, A(0), 0x20) = next_debug_id++;
    RET(1);
}
NVN(nvnBufferFinalize) { (void)c; }
NVN(nvnBufferSetDebugLabel) { (void)c; }
NVN(nvnBufferMap) { RET(G(uint64_t, A(0), 0)); }
NVN(nvnBufferGetAddress) { RET(G(uint64_t, A(0), 0)); }
NVN(nvnBufferGetMemoryPool) { RET(G(uint64_t, A(0), 8)); }
NVN(nvnBufferGetMemoryOffset) { RET(G(uint64_t, A(0), 0x10)); }
NVN(nvnBufferGetSize) { RET(G(uint64_t, A(0), 0x18)); }
NVN(nvnBufferGetDebugID) { RET(G(uint64_t, A(0), 0x20)); }
NVN(nvnBufferFlushMappedRange) { pool_written(G(uint64_t, A(0), 0) + A(1), A(2)); }
NVN(nvnBufferInvalidateMappedRange) { (void)c; }

// ================================================================== textures
// TextureBuilder: device@0 flags@8 target@0xC width@0x10 height@0x14 depth@0x18 levels@0x1C
//   format@0x20 samples@0x24 swizzle@0x28 dsmode@0x2C stride@0x30 pool@0x38 offset@0x40
//   packaged@0x48 layout@0x50 glname@0x58
#define TB(T, off) G(T, A(0), off)
NVN(nvnTextureBuilderSetDevice) { TB(uint64_t, 0) = A(1); }
NVN(nvnTextureBuilderSetDefaults) {
    memset(AP(0) + 8, 0, 0x58);
    TB(uint32_t, 0xC) = 1;  // 2D
    TB(uint32_t, 0x10) = TB(uint32_t, 0x14) = TB(uint32_t, 0x18) = 1;
    TB(uint32_t, 0x1C) = 1;
    TB(uint8_t, 0x28) = 2; TB(uint8_t, 0x29) = 3; TB(uint8_t, 0x2A) = 4; TB(uint8_t, 0x2B) = 5;
}
NVN(nvnTextureBuilderSetFlags) { TB(uint32_t, 8) = (uint32_t)A(1); }
NVN(nvnTextureBuilderSetTarget) { TB(uint32_t, 0xC) = (uint32_t)A(1); }
NVN(nvnTextureBuilderSetWidth) { TB(uint32_t, 0x10) = (uint32_t)A(1); }
NVN(nvnTextureBuilderSetHeight) { TB(uint32_t, 0x14) = (uint32_t)A(1); }
NVN(nvnTextureBuilderSetDepth) { TB(uint32_t, 0x18) = (uint32_t)A(1); }
NVN(nvnTextureBuilderSetSize1D) { TB(uint32_t, 0x10) = (uint32_t)A(1); TB(uint32_t, 0x14) = 1; TB(uint32_t, 0x18) = 1; }
NVN(nvnTextureBuilderSetSize2D) { TB(uint32_t, 0x10) = (uint32_t)A(1); TB(uint32_t, 0x14) = (uint32_t)A(2); TB(uint32_t, 0x18) = 1; }
NVN(nvnTextureBuilderSetSize3D) {
    TB(uint32_t, 0x10) = (uint32_t)A(1); TB(uint32_t, 0x14) = (uint32_t)A(2); TB(uint32_t, 0x18) = (uint32_t)A(3);
}
NVN(nvnTextureBuilderSetLevels) { TB(uint32_t, 0x1C) = (uint32_t)A(1); }
NVN(nvnTextureBuilderSetFormat) { TB(uint32_t, 0x20) = (uint32_t)A(1); }
NVN(nvnTextureBuilderSetSamples) { TB(uint32_t, 0x24) = (uint32_t)A(1); }
NVN(nvnTextureBuilderSetSwizzle) {
    TB(uint8_t, 0x28) = (uint8_t)A(1); TB(uint8_t, 0x29) = (uint8_t)A(2);
    TB(uint8_t, 0x2A) = (uint8_t)A(3); TB(uint8_t, 0x2B) = (uint8_t)A(4);
}
NVN(nvnTextureBuilderSetDepthStencilMode) { TB(uint32_t, 0x2C) = (uint32_t)A(1); }
NVN(nvnTextureBuilderSetStride) { TB(uint64_t, 0x30) = A(1); }
NVN(nvnTextureBuilderSetStorage) { TB(uint64_t, 0x38) = A(1); TB(uint64_t, 0x40) = A(2); }
NVN(nvnTextureBuilderSetPackagedTextureData) { TB(uint64_t, 0x48) = A(1); }
NVN(nvnTextureBuilderSetPackagedTextureLayout) { TB(uint64_t, 0x50) = A(1) ? *(uint64_t *)AP(1) : 0; }
NVN(nvnTextureBuilderSetGLTextureName) { TB(uint32_t, 0x58) = (uint32_t)A(1); }
NVN(nvnTextureBuilderGetDevice) { RET(TB(uint64_t, 0)); }
NVN(nvnTextureBuilderGetFlags) { RET(TB(uint32_t, 8)); }
NVN(nvnTextureBuilderGetTarget) { RET(TB(uint32_t, 0xC)); }
NVN(nvnTextureBuilderGetWidth) { RET(TB(uint32_t, 0x10)); }
NVN(nvnTextureBuilderGetHeight) { RET(TB(uint32_t, 0x14)); }
NVN(nvnTextureBuilderGetDepth) { RET(TB(uint32_t, 0x18)); }
NVN(nvnTextureBuilderGetLevels) { RET(TB(uint32_t, 0x1C)); }
NVN(nvnTextureBuilderGetFormat) { RET(TB(uint32_t, 0x20)); }
NVN(nvnTextureBuilderGetSamples) { RET(TB(uint32_t, 0x24)); }
NVN(nvnTextureBuilderGetSwizzle) {
    for (int i = 0; i < 4; i++) *(uint32_t *)AP(1 + i) = TB(uint8_t, 0x28 + i);
}
NVN(nvnTextureBuilderGetDepthStencilMode) { RET(TB(uint32_t, 0x2C)); }
NVN(nvnTextureBuilderGetStride) { RET(TB(uint64_t, 0x30)); }
NVN(nvnTextureBuilderGetMemoryPool) { RET(TB(uint64_t, 0x38)); }
NVN(nvnTextureBuilderGetMemoryOffset) { RET(TB(uint64_t, 0x40)); }
NVN(nvnTextureBuilderGetPackagedTextureData) { RET(TB(uint64_t, 0x48)); }
NVN(nvnTextureBuilderGetPackagedTextureLayout) { RET(0); }
NVN(nvnTextureBuilderGetGLTextureName) { RET(TB(uint32_t, 0x58)); }
// NVNtextureSparseTileLayout: the levels made of whole 64 KB tiles, then a tile's size in texels (the 16 bytes written
// here; the game keeps its saved registers 0x20 bytes on). The tile's
// shape: square in blocks (128x128 at 4 bytes). Mario Kart World's agl::TextureData reads it for its virtual textures.
void nvn_sparse_tile(uint32_t format, uint32_t w, uint32_t h, uint32_t levels, uint32_t *tiled, uint32_t *tile_w, uint32_t *tile_h) {
    const FormatInfo *f = nvn_format_info(format);
    *tiled = *tile_w = *tile_h = 0;
    if (!f || !f->bpb) return;
    uint32_t bits = 0, n = 0;
    while ((1u << bits) < 0x10000u / f->bpb) bits++;
    *tile_w = (1u << (bits + 1) / 2) * f->bw;
    *tile_h = (1u << bits / 2) * f->bh;
    while (n < levels && (w >> n) >= *tile_w && (h >> n) >= *tile_h) n++;
    *tiled = n;
}
static void sparse_tile_layout(uint32_t *out, uint32_t format, uint32_t w, uint32_t h, uint32_t levels) {
    memset(out, 0, 16);
    nvn_sparse_tile(format, w, h, levels, &out[0], &out[1], &out[2]);
    if (out[1]) out[3] = 1;
}
NVN(nvnTextureBuilderGetSparseTileLayout) {
    sparse_tile_layout(AP(1), TB(uint32_t, 0x20), TB(uint32_t, 0x10), TB(uint32_t, 0x14), TB(uint32_t, 0x1C) ? TB(uint32_t, 0x1C) : 1);
}
NVN(nvnTextureBuilderGetZCullStorageSize) { RET(0); }
NVN(nvnTextureBuilderGetStorageClass) { RET(0); }
NVN(nvnTextureBuilderGetRawStorageClass) { RET(0); }

static bool target_is_array(uint32_t t) { return t == 3 || t == 4 || t == 6 || t == 8 || t == 9; }

static void builder_layout(uint64_t b, TexLayout *t) {
    uint32_t target = G(uint32_t, b, 0xC);
    t->fmt = nvn_format_info(G(uint32_t, b, 0x20));
    t->width = G(uint32_t, b, 0x10);
    t->height = target == 0 || target == 3 ? 1 : G(uint32_t, b, 0x14);
    if (target == 3) {  // 1D array: height is the layer count
        t->layers = G(uint32_t, b, 0x14);
    }
    t->depth = target == 2 ? G(uint32_t, b, 0x18) : 1;
    if (target_is_array(target) && target != 3) t->layers = G(uint32_t, b, 0x18);
    if (target == 8) t->layers = 6;
    if (!t->layers) t->layers = 1;
    t->levels = G(uint32_t, b, 0x1C) ? G(uint32_t, b, 0x1C) : 1;
    tegra_layout_init(t);
    // NVN_TEXTURE_FLAGS_MINIMAL_LAYOUT: no padding rows. Mario Kart World's terrain tiles (260x260, 516x516, 68x68: 33, 65 and 9 GOBs
    // high) come off the disc one GOB per block; read with the default 16 they had a zero GOB every 18 and the heights rose into spikes.
    if ((G(uint32_t, b, 8) & 0x200) && t->depth == 1) {
        uint32_t gobs = (t->height + t->fmt->bh - 1) / t->fmt->bh, n = (gobs + 7) / 8;
        while (t->block_height_log2 && (n & ((1u << t->block_height_log2) - 1))) t->block_height_log2--;
    }
    // Packaged textures (BNTX) were swizzled offline with their own block height, which can differ
    // from the driver default: NVNpackagedTextureLayout's low word is log2(GOBs per block).
    uint64_t pl = G(uint64_t, b, 0x50);
    if (pl && (uint32_t)pl <= 5) t->block_height_log2 = (uint32_t)pl;
    if (t->depth > 1 && getenv("NX_LOG_3D"))
        LOG("[nvn] 3D texture %ux%ux%u fmt %#x lv %u packaged %016llx -> bh %u bd %u\n", t->width, t->height, t->depth,
            G(uint32_t, b, 0x20), t->levels, (unsigned long long)pl, t->block_height_log2, t->block_depth_log2);
    if (pl && getenv("NX_LOG_PACKAGED")) {
        static int n;
        if (n++ < 4000) LOG("[nvn] packaged layout %016llx fmt %#x %ux%u lv %u -> default bh %u\n", pl, G(uint32_t, b, 0x20), t->width, t->height, t->levels, t->block_height_log2);
    }
}

static bool is_linear(uint64_t b) { return (G(uint32_t, b, 8) & 0x10) || G(uint32_t, b, 0xC) == 10; }

static uint64_t builder_storage_size(uint64_t b) {
    if (G(uint32_t, b, 0xC) == 10) {  // buffer texture
        return (uint64_t)G(uint32_t, b, 0x10) * nvn_format_info(G(uint32_t, b, 0x20))->bpb;
    }
    if (is_linear(b)) return G(uint64_t, b, 0x30) * G(uint32_t, b, 0x14);
    TexLayout t = {0};
    builder_layout(b, &t);
    return tegra_total_size(&t);
}
NVN(nvnTextureBuilderGetStorageSize) { RET(builder_storage_size(A(0))); }
NVN(nvnTextureBuilderGetStorageAlignment) { RET(is_linear(A(0)) ? 32 : 512); }

static NvnTexture *texture_from_builder(uint64_t b) {
    NvnTexture *t = calloc(1, sizeof *t);
    t->target = G(uint32_t, b, 0xC);
    t->flags = G(uint32_t, b, 8);
    t->width = G(uint32_t, b, 0x10);
    t->height = G(uint32_t, b, 0x14);
    t->depth = G(uint32_t, b, 0x18);
    t->levels = G(uint32_t, b, 0x1C) ? G(uint32_t, b, 0x1C) : 1;
    t->format = G(uint32_t, b, 0x20);
    t->samples = G(uint32_t, b, 0x24);
    memcpy(t->swizzle, GP(b + 0x28), 4);
    t->ds_mode = G(uint32_t, b, 0x2C);
    t->stride = G(uint64_t, b, 0x30);
    uint64_t pool = G(uint64_t, b, 0x38);
    t->pool = pool ? HOST(NvnPool, pool) : NULL;
    t->pool_id = t->pool;
    t->pool_offset = G(uint64_t, b, 0x40);
    // (a virtual / GPU-only pool has no CPU storage: its textures have no texels to upload, addr 0)
    t->addr = t->pool && t->pool->storage ? t->pool->storage + t->pool_offset : 0;
    builder_layout(b, &t->layout);
    t->debug_id = next_debug_id++;
    return t;
}

// Texture lifetime. Recorded commands (and display lists the game replays for many frames) hold host
// NvnTexture pointers, but real NVN commands hold GPU state, so a game may finalize a texture object while
// work that uses it is still recorded: agl's NVNtexture_::operator= finalizes and re-initializes in place,
// often with the very same description. Finalized textures therefore go to a graveyard instead of being
// freed: an Initialize with an identical description (same storage, format, size) revives the old object,
// GPU image and contents included; otherwise the image is released a few presents later, and the small
// struct is kept, so a stale reference finds no image (recreated from storage if used) but never freed memory.
#define GRAVE_FRAMES 8
static uint32_t grave_frames = GRAVE_FRAMES;
static uint32_t g_presents = 1;
uint32_t nvn_present_count(void) { return __atomic_load_n(&g_presents, __ATOMIC_RELAXED) - 1; }  // (vi64.c)
static OsMutex grave_lock = OS_MUTEX_INIT;
static NvnTexture **grave;
static uint32_t ngrave, grave_cap;
int g_nvn_shared_storage;  // (some texture has shared_storage: the backends look at the others only then)

// (a GPU-only pool has no address: there the storage is the pool and the offset, as the same offset in another
// pool is other memory)
static bool same_texels(const NvnTexture *a, const NvnTexture *b) {  // (the swizzle aside: how a view reads them)
    return a->target == b->target && a->format == b->format && a->flags == b->flags && a->width == b->width &&
           a->height == b->height && a->depth == b->depth && a->levels == b->levels && a->samples == b->samples &&
           a->ds_mode == b->ds_mode && a->stride == b->stride &&
           a->addr == b->addr && (a->addr || a->pool == b->pool) && a->pool_offset == b->pool_offset &&
           !memcmp(&a->layout, &b->layout, sizeof a->layout);
}
static bool same_texture(const NvnTexture *a, const NvnTexture *b) {
    return same_texels(a, b) && !memcmp(a->swizzle, b->swizzle, 4);
}
// the same memory, whatever the description
static bool same_storage(const NvnTexture *a, const NvnTexture *b) {
    return a->addr ? a->addr == b->addr : !b->addr && a->pool_id && a->pool_id == b->pool_id && a->pool_offset == b->pool_offset;
}

// Live textures sharing one storage. On the console a texture object is a description of memory, so two objects
// with the same description over the same storage are the same texels: a game that keeps a transient render
// target set per frame (toad: the next frame's set is initialized before the last one is finalized, over the same
// pool memory) samples last frame's object while this frame's renders into it. One host object (one GPU image)
// per such storage keeps that; Finalize drops a reference. Keyed by storage, a few entries per bucket.
typedef struct { NvnTexture *t; uint32_t refs; } LiveTex;
static struct { LiveTex *e; uint32_t n, cap; } live_tex[1024];
static uint32_t live_bucket(const NvnTexture *t) {
    uint64_t k = t->addr ? t->addr : (uint64_t)(uintptr_t)t->pool_id ^ t->pool_offset;
    return (uint32_t)((k >> 8) ^ (k >> 20) ^ (k >> 32)) & 1023;
}
static LiveTex *live_find(const NvnTexture *t, bool same_object) {
    uint32_t b = live_bucket(t);
    for (uint32_t i = 0; i < live_tex[b].n; i++) {
        LiveTex *l = &live_tex[b].e[i];
        if (same_object ? l->t == t : same_texture(l->t, t)) return l;
    }
    return NULL;
}
static void live_add(NvnTexture *t) {
    uint32_t b = live_bucket(t);
    if (live_tex[b].n == live_tex[b].cap)
        live_tex[b].e = realloc(live_tex[b].e, (live_tex[b].cap = live_tex[b].cap ? live_tex[b].cap * 2 : 4) * sizeof(LiveTex));
    live_tex[b].e[live_tex[b].n++] = (LiveTex){t, 1};
}
// false: other objects still share it
static bool live_release(NvnTexture *t) {
    LiveTex *l = live_find(t, true);
    if (!l) return true;
    if (--l->refs) return false;
    uint32_t b = live_bucket(t);
    *l = live_tex[b].e[--live_tex[b].n];
    return true;
}

// (backends, when sampling a texture in GPU-only memory whose own image was never drawn) another texture over the same
// storage with the same texels - the same description but for the swizzle, which is how a view reads them - that the
// GPU has drawn (drawn()), alive or finalized with its image still kept; NULL if none. The sampler keeps its own
// swizzle and reads that image: on the console both objects are that memory. BotW's inventory copies the scene, Link
// included, into a 1920x1080 target at the start of a GPU-only pool and reads it back through a second object made
// RGB1 instead of RGBA: as an image of its own, never drawn, it was black and covered Link on the right half of the
// menu. (Not one host texture for both: a slot that samples through such an object must keep its own swizzle - the
// menu's blurred background is drawn with alpha from one.)
NvnTexture *nvn_texture_drawn_alias(NvnTexture *t, bool (*drawn)(NvnTexture *)) {
    if (t->addr || !t->pool) return NULL;
    NvnTexture *r = NULL;
    os_mutex_lock(&grave_lock);
    uint32_t b = live_bucket(t);
    for (uint32_t i = 0; i < live_tex[b].n && !r; i++) {
        NvnTexture *o = live_tex[b].e[i].t;
        if (o != t && same_texels(o, t) && drawn(o)) r = o;
    }
    for (uint32_t i = ngrave; i-- > 0 && !r;)  // (newest first)
        if (grave[i] != t && grave[i]->backend && same_texels(grave[i], t) && drawn(grave[i])) r = grave[i];
    os_mutex_unlock(&grave_lock);
    return r;
}

// Release the images of textures dead for GRAVE_FRAMES presents. Only on the presenting thread, which is the one
// that submits: another guest thread (a loader initializing textures) must never free an image a command list
// being executed still uses.
static void grave_reap(void) {
    static bool asked;  // NX_GRAVE_FRAMES=<n>: (debug) keep a dead texture's image n presents
    os_mutex_lock(&grave_lock);
    if (!asked && getenv("NX_GRAVE_FRAMES")) grave_frames = (uint32_t)atol(getenv("NX_GRAVE_FRAMES"));
    asked = true;
    uint32_t frames = grave_frames;
    uint32_t now = __atomic_load_n(&g_presents, __ATOMIC_RELAXED);
    for (uint32_t i = 0; i < ngrave; i++)
        if (grave[i]->backend && now - grave[i]->dead_at > frames) BACKEND(backend_texture_destroyed(grave[i]));
    // (entries whose image is gone stay findable for revival until the list is compacted)
    if (ngrave > 4096) {
        uint32_t n = 0;
        for (uint32_t i = 0; i < ngrave; i++)
            if (grave[i]->backend || now - grave[i]->dead_at <= frames) grave[n++] = grave[i];
        ngrave = n;
    }
    os_mutex_unlock(&grave_lock);
    BACKEND(backend_textures_trim());
}

NVN(nvnTextureInitialize) {
    NvnTexture *t = texture_from_builder(A(1));
    if (t->flags & 2)
        LOG("[nvn] video texture %p: %ux%u fmt %#x flags %#x target %u addr %llx stride %llu\n", t, t->width, t->height,
            t->format, t->flags, t->target, t->addr, t->stride);
    // NX_LOG_TEXINIT=1: every texture made - which ones share storage (aliases of one memory); =2: and the guest call
    // chain that made one with a side of 0 (only those: a chain for every texture slows the game down a lot)
    static int log_init = -1;
    if (log_init < 0) log_init = getenv("NX_LOG_TEXINIT") ? atoi(getenv("NX_LOG_TEXINIT")) : 0;
    if (log_init) {
        LOG("[texinit] %ux%ux%u fmt %#x target %u levels %u flags %#x addr %llx pool %llx+%llx swizzle %u%u%u%u obj %llx builder %llx (lr %llx)\n",
            t->width, t->height, t->depth, t->format, t->target, t->levels, t->flags, (unsigned long long)t->addr,
            (unsigned long long)t->pool, (unsigned long long)t->pool_offset, t->swizzle[0], t->swizzle[1], t->swizzle[2],
            t->swizzle[3], (unsigned long long)A(0), (unsigned long long)A(1), (unsigned long long)c->x[30]);
        if (log_init > 1 && (!t->width || !t->height || !t->depth))
            rt_guest_backtrace(c);
    }
    {   // (debug) NX_TEXINIT_BT=<w>x<h>x<d>[:<target>]: the guest call chain that makes a texture of that size
        const char *e = ENV("NX_TEXINIT_BT");
        unsigned w, h, d, tg = ~0u;
        static int n;
        if (e && sscanf(e, "%ux%ux%u:%u", &w, &h, &d, &tg) >= 3 && t->width == w && t->height == h && t->depth == d &&
            (tg == ~0u || t->target == tg) && n++ < 6) {
            LOG("[texinit] %ux%ux%u target %u fmt %#x levels %u (builder %llx):\n", t->width, t->height, t->depth, t->target,
                t->format, t->levels, (unsigned long long)A(1));
            rt_guest_backtrace(c);
        }
    }
    os_mutex_lock(&grave_lock);
    LiveTex *l = ENV("NX_NO_TEX_SHARE") ? NULL : live_find(t, false);
    if (!l && log_init) {  // (NX_LOG_TEXINIT) a live texture over the same storage that is not this one: what differs
        uint32_t b = live_bucket(t);
        for (uint32_t i = 0; i < live_tex[b].n; i++) {
            const NvnTexture *o = live_tex[b].e[i].t;
            if (o->addr != t->addr || (!t->addr && (o->pool != t->pool || o->pool_offset != t->pool_offset))) continue;
            LOG("[texinit]   same storage as live %p but not shared:%s%s%s%s%s%s%s%s%s%s%s%s\n", (void *)o,
                o->target != t->target ? " target" : "", o->format != t->format ? " format" : "", o->flags != t->flags ? " flags" : "",
                o->width != t->width || o->height != t->height || o->depth != t->depth ? " size" : "", o->levels != t->levels ? " levels" : "",
                o->samples != t->samples ? " samples" : "", o->ds_mode != t->ds_mode ? " ds_mode" : "",
                memcmp(o->swizzle, t->swizzle, 4) ? " swizzle" : "", o->stride != t->stride ? " stride" : "",
                memcmp(&o->layout, &t->layout, sizeof o->layout) ? " layout" : "", o->pool != t->pool ? " pool" : "",
                o->pool_offset != t->pool_offset ? " offset" : "");
            if (memcmp(o->swizzle, t->swizzle, 4))
                LOG("[texinit]     swizzle %u%u%u%u vs %u%u%u%u\n", o->swizzle[0], o->swizzle[1], o->swizzle[2], o->swizzle[3],
                    t->swizzle[0], t->swizzle[1], t->swizzle[2], t->swizzle[3]);
        }
    }
    if (l) {  // the same storage, still alive: the same texture
        l->refs++;
        free(t);
        t = l->t;
    } else {
        for (uint32_t i = ngrave; i-- > 0;) {
            NvnTexture *d = grave[i];
            if (same_texture(d, t)) {  // revive (newest first)
                memmove(&grave[i], &grave[i + 1], (--ngrave - i) * sizeof *grave);  // (kept by date: nvn_texture_storage_siblings)
                d->dead_at = 0;
                d->pool = t->pool;
                d->pool_id = t->pool_id;
                d->pool_offset = t->pool_offset;
                free(t);
                t = d;
                break;
            }
        }
        live_add(t);
    }
    {   // the same storage seen through another object (Mario Kart 8 Deluxe: its RGB10A2 normal target is read back as
        // RGBA8 for the shadow factor in its top byte, through two RGBA8 objects): all flagged, for the backends' storage_sync
        uint32_t b = live_bucket(t);
        for (uint32_t i = 0; i < live_tex[b].n; i++) {
            NvnTexture *o = live_tex[b].e[i].t;
            if (o != t && same_storage(o, t)) o->shared_storage = t->shared_storage = 1;
        }
        for (uint32_t i = 0; i < ngrave; i++)  // (made and finalized in turn: the other one's image may still be kept)
            if (grave[i] != t && grave[i]->backend && same_storage(grave[i], t)) grave[i]->shared_storage = t->shared_storage = 1;
        if (t->shared_storage) g_nvn_shared_storage = 1;
    }
    os_mutex_unlock(&grave_lock);
    SET_HOST(A(0), t);
    RET(1);
}

// (capture.c, a frame replay) a texture object made from the capture: known by its storage like one the game made, so
// storage_sync copies between the objects over one memory there as in the live frame
void nvn_texture_register_replayed(NvnTexture *t) {
    os_mutex_lock(&grave_lock);
    live_add(t);
    uint32_t b = live_bucket(t);
    for (uint32_t i = 0; i < live_tex[b].n; i++) {
        NvnTexture *o = live_tex[b].e[i].t;
        if (o != t && same_storage(o, t)) o->shared_storage = t->shared_storage = 1;
    }
    if (t->shared_storage) g_nvn_shared_storage = 1;
    os_mutex_unlock(&grave_lock);
}

// (backends: storage_sync) the other textures over t's storage, live or finalized with their image still kept - what
// t's memory may hold since one of them was drawn
int nvn_texture_storage_siblings(NvnTexture *t, NvnTexture **out, int max) {
    int n = 0;
    os_mutex_lock(&grave_lock);
    uint32_t b = live_bucket(t);
    for (uint32_t i = 0; i < live_tex[b].n && n < max; i++) {
        NvnTexture *o = live_tex[b].e[i].t;
        if (o != t && o->backend && same_storage(o, t)) out[n++] = o;
    }
    uint32_t now = __atomic_load_n(&g_presents, __ATOMIC_RELAXED);
    for (uint32_t i = ngrave; i-- > 0 && n < max;) {
        if (!grave[i]->backend && now - grave[i]->dead_at > grave_frames) break;  // (the older ones have no image left either)
        if (grave[i] != t && grave[i]->backend && same_storage(grave[i], t)) out[n++] = grave[i];
    }
    os_mutex_unlock(&grave_lock);
    return n;
}
NVN(nvnTextureFinalize) {
    NvnTexture *t = HOST(NvnTexture, A(0));
    SET_HOST(A(0), 0);
    if (!t) return;
    os_mutex_lock(&grave_lock);
    if (!live_release(t)) { os_mutex_unlock(&grave_lock); return; }
    bool buried = t->dead_at;  // (Zelda finalizes some twice: buried twice, a revived texture would lose its image)
    t->dead_at = __atomic_load_n(&g_presents, __ATOMIC_RELAXED);
    if (buried) { os_mutex_unlock(&grave_lock); return; }
    if (ngrave == grave_cap) grave = realloc(grave, (grave_cap = grave_cap ? grave_cap * 2 : 256) * sizeof *grave);
    grave[ngrave++] = t;
    os_mutex_unlock(&grave_lock);
}
NVN(nvnTextureSetDebugLabel) {
    NvnTexture *t = HOST(NvnTexture, A(0));
    if (t && A(1)) strncpy(t->label, (const char *)AP(1), sizeof t->label - 1);
}
#define TEX HOST(NvnTexture, A(0))
NVN(nvnTextureGetFlags) {
    static int hide = -1;  // (test) NX_TEX_NO_COMPRESSIBLE=1: the COMPRESSIBLE flag (0x8) not reported
    if (hide < 0) hide = getenv("NX_TEX_NO_COMPRESSIBLE") != NULL;
    RET(hide ? TEX->flags & ~8u : TEX->flags);
}
NVN(nvnTextureGetTarget) { RET(TEX->target); }
NVN(nvnTextureGetWidth) { RET(TEX->width); }
NVN(nvnTextureGetHeight) { RET(TEX->height); }
NVN(nvnTextureGetDepth) { RET(TEX->depth); }
NVN(nvnTextureGetLevels) { RET(TEX->levels); }
NVN(nvnTextureGetFormat) { RET(TEX->format); }
NVN(nvnTextureGetSamples) { RET(TEX->samples); }
NVN(nvnTextureGetSwizzle) { for (int i = 0; i < 4; i++) *(uint32_t *)AP(1 + i) = TEX->swizzle[i]; }
NVN(nvnTextureGetDepthStencilMode) { RET(TEX->ds_mode); }
NVN(nvnTextureGetStride) {
    extern uint64_t renderer_present_count(void);
    static long from = -2;  // (debug) NX_LOG_TEXSTRIDE=<frame>: the textures asked for their stride from then on (the first
    if (from == -2) from = getenv("NX_LOG_TEXSTRIDE") ? atol(getenv("NX_LOG_TEXSTRIDE")) : -1;  // 40; a CPU mapping
    if (from >= 0 && renderer_present_count() >= (uint64_t)from) {                               // one to read it)
        static int n;
        NvnTexture *t = TEX;
        if (n++ < 40)
            LOG("[texstride] frame %llu: %ux%ux%u fmt %#x flags %#x target %u addr %llx stride %llu pool flags %#x\n",
                (unsigned long long)renderer_present_count(), t->width, t->height, t->depth, t->format, t->flags, t->target,
                (unsigned long long)t->addr, (unsigned long long)t->stride, t->pool ? t->pool->flags : 0);
    }
    RET(TEX->stride);
}
NVN(nvnTextureGetTextureAddress) { RET(TEX->addr); }
// (Luigi's Mansion 3 makes its dynamic-resolution textures, 1920x1080 down to 1600x900, over its targets' memory with
// SetStorage(GetMemoryPool(t), GetMemoryOffset(t)): with no pool they were empty images, and a slow GPU (a lower
// resolution) showed the new-game screen black)
NVN(nvnTextureGetMemoryPool) { RET(TEX->pool ? TEX->pool->obj : 0); }
NVN(nvnTextureGetMemoryOffset) { RET(TEX->pool_offset); }
NVN(nvnTextureGetStorageSize) { RET(tegra_total_size(&TEX->layout)); }
NVN(nvnTextureGetDebugID) { RET(TEX->debug_id); }
// (texture, view): where the view's first level and layer start in the storage. totk points its per-level, per-layer
// texel pointers with it; 0 for each sent its streaming reads to the wrong place
NVN(nvnTextureGetViewOffset) {
    NvnTexture *t = TEX;
    const NvnTextureView *v = A(1) ? (const NvnTextureView *)AP(1) : NULL;
    uint32_t level = v && (v->setmask & 1) ? v->base_level : 0, layer = v && (v->setmask & 2) ? v->min_layer : 0;
    if (t->stride) RET((uint64_t)layer * t->stride * t->height);  // (pitch-linear: one level)
    else RET((uint64_t)layer * tegra_layer_size(&t->layout) + tegra_level(&t->layout, level).offset);
}
NVN(nvnTextureGetStorageClass) { RET(0); }
NVN(nvnTextureGetRawStorageClass) { RET(0); }
NVN(nvnTextureGetSparseTileLayout) {
    NvnTexture *t = HOST(NvnTexture, A(0));
    sparse_tile_layout(AP(1), t->format, t->width, t->height, t->levels);
}
NVN(nvnTextureGetZCullStorageSize) { RET(0); }
// Same texture: the same description (format, size, storage...), as NVN compares the objects' contents. Not the same
// object: agl (NVNtexture_::registerTexture -> NVNMgr::isEqual) compares a texture with the 0xC0-byte copy it kept,
// and on "different" releases its descriptor slot and registers a new one. Toad's LUT display lists, recorded at
// load, kept binding the released slots; the per-frame descriptor ring reused them for render targets, and the
// characters sampled a depth buffer as their colour ramp ("silver ghost" Toads). (The guest objects hold our host
// pointers: the kept copy's points at the object as it was then, finalized ones live on in the graveyard.)
NVN(nvnTextureCompare) {
    const NvnTexture *a = HOST(NvnTexture, A(0)), *b = HOST(NvnTexture, A(1));
    RET(a == b || (a && b && same_texture(a, b)));
}
NVN(nvnTextureFlushTexels) { (void)c; }
NVN(nvnTextureInvalidateTexels) { (void)c; }

// Texture views (nvn.h NvnTextureView: 16 bytes, all a guest view has in totk; only those are ever written)
#define TV ((NvnTextureView *)AP(0))
_Static_assert(sizeof(NvnTextureView) == 16, "texture view fits the smallest guest object");
NVN(nvnTextureViewSetDefaults) { memset(AP(0), 0, sizeof(NvnTextureView)); }
NVN(nvnTextureViewSetLevels) { TV->setmask |= 1; TV->base_level = (uint8_t)A(1); TV->num_levels = (uint8_t)A(2); }
NVN(nvnTextureViewSetLayers) { TV->setmask |= 2; TV->min_layer = (uint16_t)A(1); TV->num_layers = (uint16_t)A(2); }
NVN(nvnTextureViewSetFormat) { TV->setmask |= 4; TV->format = (uint16_t)A(1); }
NVN(nvnTextureViewSetSwizzle) {
    NvnTextureView *v = AP(0);
    v->setmask |= 8;
    v->swizzle[0] = (uint8_t)A(1); v->swizzle[1] = (uint8_t)A(2); v->swizzle[2] = (uint8_t)A(3); v->swizzle[3] = (uint8_t)A(4);
}
NVN(nvnTextureViewSetDepthStencilMode) { NvnTextureView *v = AP(0); v->setmask |= 16; v->ds_mode = (uint32_t)A(1); }
NVN(nvnTextureViewSetTarget) { NvnTextureView *v = AP(0); v->setmask |= 32; v->target = (uint32_t)A(1); }
NVN(nvnTextureViewGetLevels) { *(int32_t *)AP(1) = TV->base_level; *(int32_t *)AP(2) = TV->num_levels; RET(TV->setmask & 1); }
NVN(nvnTextureViewGetLayers) { *(int32_t *)AP(1) = TV->min_layer; *(int32_t *)AP(2) = TV->num_layers; RET(!!(TV->setmask & 2)); }
NVN(nvnTextureViewGetFormat) { *(uint32_t *)AP(1) = TV->format; RET(!!(TV->setmask & 4)); }
NVN(nvnTextureViewGetSwizzle) { NvnTextureView *v = AP(0); for (int i = 0; i < 4; i++) *(uint32_t *)AP(1 + i) = v->swizzle[i]; RET(!!(v->setmask & 8)); }
NVN(nvnTextureViewGetDepthStencilMode) { NvnTextureView *v = AP(0); *(uint32_t *)AP(1) = v->ds_mode; RET(!!(v->setmask & 16)); }
NVN(nvnTextureViewGetTarget) { NvnTextureView *v = AP(0); *(uint32_t *)AP(1) = v->target; RET(!!(v->setmask & 32)); }
NVN(nvnTextureViewCompare) { RET(memcmp(AP(0), AP(1), sizeof(NvnTextureView)) == 0); }

NVN(nvnTextureWriteTexels) {
    // (texture, view, region, data) -- linear texels (rows, then slices or layers, packed) into block-linear storage.
    // The view picks the level and the first layer; the region's z is the 3D slice or the layer after it. BotW
    // writes each terrain tile's material maps into its own layer of a 2D array: all of them going to layer 0 left
    // the others as whatever the memory held (the ground drew with scrambled materials, its water showing through).
    NvnTexture *t = HOST(NvnTexture, A(0));
    const NvnTextureView *v = A(1) ? (const NvnTextureView *)AP(1) : NULL;
    const int32_t *r = A(2) ? (const int32_t *)AP(2) : NULL;  // xoffset, yoffset, zoffset, width, height, depth
    const FormatInfo *f = t->layout.fmt;
    uint32_t level = v && (v->setmask & 1) ? v->base_level : 0, layer0 = v && (v->setmask & 2) ? v->min_layer : 0;
    LevelLayout l = tegra_level(&t->layout, level);
    uint32_t x = r ? (uint32_t)r[0] : 0, y = r ? (uint32_t)r[1] : 0, z = r ? (uint32_t)r[2] : 0;
    uint32_t w = r ? (uint32_t)r[3] : l.w, h = r ? (uint32_t)r[4] : l.h, d = r && r[5] > 0 ? (uint32_t)r[5] : 1;
    bool vol = t->layout.depth > 1;  // 3D: z is a slice of the level's volume; else a layer
    uint32_t xb = x / f->bw, yb = y / f->bh, wb = (w + f->bw - 1) / f->bw, hb = (h + f->bh - 1) / f->bh;
    if (xb + wb > l.wb || yb + hb > l.hb || (vol ? z + d > l.d : layer0 + z + d > (t->layout.layers ? t->layout.layers : 1))) {
        redline("WriteTexels region outside the texture", "%ux%u fmt %#x region %u,%u,%u %ux%ux%u", t->width, t->height,
                t->format, x, y, z, w, h, d);
        return;
    }
    const uint8_t *src = AP(3);
    uint64_t row = (uint64_t)wb * f->bpb, slice = row * hb, lrow = (uint64_t)l.wb * f->bpb;
    uint32_t nd = vol ? l.d : 1;  // (slices swizzled together)
    bool whole = !xb && !yb && wb == l.wb && hb == l.hb;
    uint8_t *tmp = whole ? NULL : malloc(lrow * l.hb * nd);
    for (uint32_t s = 0; s < (vol ? 1 : d); s++) {
        uint8_t *dst = (uint8_t *)GP(t->addr) + (vol ? 0 : (uint64_t)(layer0 + z + s) * tegra_layer_size(&t->layout)) + l.offset;
        if (whole && (!vol || (!z && d == l.d))) {
            tegra_swizzle(src + s * slice, dst, l.wb, l.hb, vol ? d : 1, f->bpb, l.block_height_log2, l.block_depth_log2);
            continue;
        }
        if (!tmp) tmp = malloc(lrow * l.hb * nd);
        tegra_deswizzle(dst, tmp, l.wb, l.hb, nd, f->bpb, l.block_height_log2, l.block_depth_log2);
        for (uint32_t k = 0; k < (vol ? d : 1); k++)
            for (uint32_t j = 0; j < hb; j++)
                memcpy(tmp + ((uint64_t)(vol ? z + k : 0) * l.hb + yb + j) * lrow + (uint64_t)xb * f->bpb,
                       src + (uint64_t)(vol ? k : s) * slice + j * row, row);
        tegra_swizzle(tmp, dst, l.wb, l.hb, nd, f->bpb, l.block_height_log2, l.block_depth_log2);
    }
    free(tmp);
    pool_written(t->addr, tegra_total_size(&t->layout));
    if (ENV("NX_LOG_WRITETEXELS"))
        LOG("[nvn] WriteTexels %ux%ux%u fmt %#x target %u: level %u layer %u region %u,%u,%u %ux%ux%u\n", t->width, t->height,
            t->layout.layers, t->format, t->target, level, layer0, x, y, z, w, h, d);
}
// (hle/movie64.c: nn::movie's NVN texture output) a guest NVNtexture's size and format, and its texels replaced by
// host-made RGBA rows (on the GPU at the texture's next use: renderer_upload_rgba)
bool nvn_texture_info(uint64_t tex, uint32_t *w, uint32_t *h, uint32_t *fmt, uint32_t *bpb) {
    const NvnTexture *t = tex ? HOST(NvnTexture, tex) : NULL;
    if (!t || !t->layout.fmt || t->layout.fmt->bw != 1) return false;
    *w = t->width, *h = t->height, *fmt = t->format, *bpb = t->layout.fmt->bpb;
    return true;
}
void nvn_texture_upload_rgba(uint64_t tex, const void *rgba, uint32_t w, uint32_t h, uint32_t stride) {
    if (async_on()) bjq_drain();  // (rare: movies; the rows are the caller's)
    BACKEND(renderer_upload_rgba(HOST(NvnTexture, tex), rgba, w, h, stride));
}
NVN(nvnTextureWriteTexelsStrided) { redline("WriteTexelsStrided not implemented", "-"); (void)c; }
// (texture, view, region, data): WriteTexels the other way - block-linear storage to packed linear rows. From the guest
// storage: what the CPU wrote there (WriteTexels, the pool's memory); what the GPU drew is not copied back (except
// linear render targets, exec.c linear_rt_writeback)
NVN(nvnTextureReadTexels) {
    NvnTexture *t = HOST(NvnTexture, A(0));
    const NvnTextureView *v = A(1) ? (const NvnTextureView *)AP(1) : NULL;
    const int32_t *r = A(2) ? (const int32_t *)AP(2) : NULL;
    const FormatInfo *f = t->layout.fmt;
    uint32_t level = v && (v->setmask & 1) ? v->base_level : 0, layer0 = v && (v->setmask & 2) ? v->min_layer : 0;
    LevelLayout l = tegra_level(&t->layout, level);
    uint32_t x = r ? (uint32_t)r[0] : 0, y = r ? (uint32_t)r[1] : 0, z = r ? (uint32_t)r[2] : 0;
    uint32_t w = r ? (uint32_t)r[3] : l.w, h = r ? (uint32_t)r[4] : l.h, d = r && r[5] > 0 ? (uint32_t)r[5] : 1;
    bool vol = t->layout.depth > 1;
    static int nlog;
    if (nlog++ < 4) {  // (who reads texels back, and what)
        LOG("[nvn] ReadTexels %ux%u fmt %#x target %u flags %#x: level %u layer %u region %u,%u,%u %ux%ux%u\n", t->width,
            t->height, t->format, t->target, t->flags, level, layer0, x, y, z, w, h, d);
        rt_guest_backtrace(c);
    }
    uint32_t xb = x / f->bw, yb = y / f->bh, wb = (w + f->bw - 1) / f->bw, hb = (h + f->bh - 1) / f->bh;
    if (!t->addr || xb + wb > l.wb || yb + hb > l.hb ||
        (vol ? z + d > l.d : layer0 + z + d > (t->layout.layers ? t->layout.layers : 1))) {
        redline("ReadTexels region outside the texture (or no CPU storage)", "%ux%u fmt %#x region %u,%u,%u %ux%ux%u",
                t->width, t->height, t->format, x, y, z, w, h, d);
        return;
    }
    uint8_t *out = AP(3);
    uint64_t row = (uint64_t)wb * f->bpb, slice = row * hb, lrow = (uint64_t)l.wb * f->bpb;
    uint32_t nd = vol ? l.d : 1;
    uint8_t *tmp = malloc(lrow * l.hb * nd);
    for (uint32_t s = 0; s < (vol ? 1 : d); s++) {
        const uint8_t *src = (const uint8_t *)GP(t->addr) + (vol ? 0 : (uint64_t)(layer0 + z + s) * tegra_layer_size(&t->layout)) + l.offset;
        tegra_deswizzle(src, tmp, l.wb, l.hb, nd, f->bpb, l.block_height_log2, l.block_depth_log2);
        for (uint32_t k = 0; k < (vol ? d : 1); k++)
            for (uint32_t j = 0; j < hb; j++)
                memcpy(out + (uint64_t)(vol ? k : s) * slice + j * row,
                       tmp + ((uint64_t)(vol ? z + k : 0) * l.hb + yb + j) * lrow + (uint64_t)xb * f->bpb, row);
    }
    free(tmp);
}
NVN(nvnTextureReadTexelsStrided) { redline("ReadTexelsStrided not implemented", "-"); (void)c; }

// ================================================================== samplers
// SamplerBuilder: device@0 then the settings packed at 8 - 48 bytes in all. totk's NVN (API 55) gives a builder 64
// bytes on the stack, its frame record right after: an NvnSamplerDesc there (80 bytes) overwrote the saved x29/x30
typedef struct {
    uint8_t min_filter, mag_filter, wrap[3], compare_mode, compare_func, reduction;
    float lod_min, lod_max, lod_bias, max_aniso;
    float border[4];
} NvnSamplerBuilderData;
_Static_assert(8 + sizeof(NvnSamplerBuilderData) <= 64, "sampler builder fits the smallest guest object");
#define SD ((NvnSamplerBuilderData *)(AP(0) + 8))
static void sampler_desc_from_builder(NvnSamplerDesc *d, const NvnSamplerBuilderData *b) {
    memset(d, 0, sizeof *d);
    d->min_filter = b->min_filter; d->mag_filter = b->mag_filter;
    for (int i = 0; i < 3; i++) d->wrap[i] = b->wrap[i];
    d->compare_mode = b->compare_mode; d->compare_func = b->compare_func; d->reduction = b->reduction;
    d->lod_min = b->lod_min; d->lod_max = b->lod_max; d->lod_bias = b->lod_bias; d->max_aniso = b->max_aniso;
    memcpy(d->border, b->border, sizeof d->border);
}
NVN(nvnSamplerBuilderSetDevice) { G(uint64_t, A(0), 0) = A(1); }
NVN(nvnSamplerBuilderSetDefaults) {
    NvnSamplerBuilderData *d = SD;
    memset(d, 0, sizeof *d);
    d->min_filter = 0; d->mag_filter = 0;
    d->wrap[0] = d->wrap[1] = d->wrap[2] = 1;  // REPEAT
    d->lod_min = 0; d->lod_max = 1000.0f; d->max_aniso = 1.0f;
    d->compare_func = 4;
}
NVN(nvnSamplerBuilderSetMinMagFilter) { SD->min_filter = (uint32_t)A(1); SD->mag_filter = (uint32_t)A(2); }
NVN(nvnSamplerBuilderSetWrapMode) { SD->wrap[0] = (uint32_t)A(1); SD->wrap[1] = (uint32_t)A(2); SD->wrap[2] = (uint32_t)A(3); }
NVN(nvnSamplerBuilderSetLodClamp) { SD->lod_min = AF(0); SD->lod_max = AF(1); }
NVN(nvnSamplerBuilderSetLodBias) { SD->lod_bias = AF(0); }
NVN(nvnSamplerBuilderSetCompare) { SD->compare_mode = (uint32_t)A(1); SD->compare_func = (uint32_t)A(2); }
NVN(nvnSamplerBuilderSetBorderColor) { memcpy(SD->border, AP(1), 16); }
NVN(nvnSamplerBuilderSetBorderColori) { memcpy(SD->border, AP(1), 16); }
NVN(nvnSamplerBuilderSetBorderColorui) { memcpy(SD->border, AP(1), 16); }
NVN(nvnSamplerBuilderSetMaxAnisotropy) { SD->max_aniso = AF(0); }
NVN(nvnSamplerBuilderSetReductionFilter) { SD->reduction = (uint32_t)A(1); }
NVN(nvnSamplerBuilderSetLodSnap) { (void)c; }
NVN(nvnSamplerBuilderGetDevice) { RET(G(uint64_t, A(0), 0)); }
NVN(nvnSamplerBuilderGetMinMagFilter) { *(uint32_t *)AP(1) = SD->min_filter; *(uint32_t *)AP(2) = SD->mag_filter; }
NVN(nvnSamplerBuilderGetWrapMode) { for (int i = 0; i < 3; i++) *(uint32_t *)AP(1 + i) = SD->wrap[i]; }
NVN(nvnSamplerBuilderGetLodClamp) { *(float *)AP(1) = SD->lod_min; *(float *)AP(2) = SD->lod_max; }
NVN(nvnSamplerBuilderGetLodBias) { RETF(SD->lod_bias); }
NVN(nvnSamplerBuilderGetCompare) { *(uint32_t *)AP(1) = SD->compare_mode; *(uint32_t *)AP(2) = SD->compare_func; }
NVN(nvnSamplerBuilderGetBorderColor) { memcpy(AP(1), SD->border, 16); }
NVN(nvnSamplerBuilderGetBorderColori) { memcpy(AP(1), SD->border, 16); }
NVN(nvnSamplerBuilderGetBorderColorui) { memcpy(AP(1), SD->border, 16); }
NVN(nvnSamplerBuilderGetMaxAnisotropy) { RETF(SD->max_aniso); }
NVN(nvnSamplerBuilderGetReductionFilter) { RET(SD->reduction); }
NVN(nvnSamplerBuilderGetLodSnap) { RETF(0); }

// A sampler keeps its settings inline in the guest object, packed at +8 as the builder's (48 bytes in all), and they
// become an NvnSamplerDesc only in the (host) sampler pool. No host allocation: the game copies sampler objects and
// compares them after the original's Finalize (agl), which a host pointer turned into a use after free; a copied
// description is simply equal, as on the console. Not the 72-byte NvnSamplerDesc: totk's NVN (API 55) sampler is 64
// bytes - its sampler cache keeps one at +0x28 of each 0x80-byte entry, the entry's hash key and reference count at
// +0x74 / +0x76 - and a description written to +0x50 zeroed every key: the cache's lookups missed, its 3839 slots ran
// out ~10 s into a prerendered movie, and the movie's planes got no sampler - a black screen (games/totk/NOTES.md).
_Static_assert(8 + sizeof(NvnSamplerBuilderData) <= 64, "sampler settings fit the smallest guest object");
#define SMP ((NvnSamplerBuilderData *)(AP(0) + 8))
NVN(nvnSamplerInitialize) {
    memcpy(SMP, AP(1) + 8, sizeof(NvnSamplerBuilderData));
    RET(1);
}
NVN(nvnSamplerFinalize) { (void)c; }
NVN(nvnSamplerSetDebugLabel) { (void)c; }
NVN(nvnSamplerGetMinMagFilter) { *(uint32_t *)AP(1) = SMP->min_filter; *(uint32_t *)AP(2) = SMP->mag_filter; }
NVN(nvnSamplerGetWrapMode) { for (int i = 0; i < 3; i++) *(uint32_t *)AP(1 + i) = SMP->wrap[i]; }
NVN(nvnSamplerGetLodClamp) { *(float *)AP(1) = SMP->lod_min; *(float *)AP(2) = SMP->lod_max; }
NVN(nvnSamplerGetLodBias) { RETF(SMP->lod_bias); }
NVN(nvnSamplerGetCompare) { *(uint32_t *)AP(1) = SMP->compare_mode; *(uint32_t *)AP(2) = SMP->compare_func; }
NVN(nvnSamplerGetBorderColor) { memcpy(AP(1), SMP->border, 16); }
NVN(nvnSamplerGetBorderColori) { memcpy(AP(1), SMP->border, 16); }
NVN(nvnSamplerGetBorderColorui) { memcpy(AP(1), SMP->border, 16); }
NVN(nvnSamplerGetMaxAnisotropy) { RETF(SMP->max_aniso); }
NVN(nvnSamplerGetReductionFilter) { RET(SMP->reduction); }
NVN(nvnSamplerCompare) { RET(memcmp(AP(0) + 8, AP(1) + 8, sizeof(NvnSamplerBuilderData)) == 0); }
NVN(nvnSamplerGetDebugID) { RET(A(0)); }

// ================================================================== descriptor pools
NvnDescPool *g_texture_pools[64], *g_sampler_pools[64];

static NvnDescPool *desc_pool_init(uint64_t guest, uint64_t pool, uint64_t off, int count, size_t entry, NvnDescPool **reg) {
    NvnDescPool *d = calloc(1, sizeof *d);
    d->addr = HOST(NvnPool, pool)->storage + off;
    d->count = count;
    d->entries = calloc(count, entry);
    SET_HOST(guest, d);
    G(uint64_t, guest, 8) = pool;
    G(uint64_t, guest, 16) = off;
    G(uint32_t, guest, 24) = (uint32_t)count;
    for (int i = 0; i < 64; i++) if (!reg[i]) { reg[i] = d; break; }
    return d;
}

NVN(nvnTexturePoolInitialize) {
    desc_pool_init(A(0), A(1), A(2), (int)A(3), sizeof(NvnTexEntry), g_texture_pools);
    RET(1);
}
NVN(nvnTexturePoolFinalize) { (void)c; }
NVN(nvnTexturePoolSetDebugLabel) { (void)c; }
NVN(nvnTexturePoolGetMemoryPool) { RET(G(uint64_t, A(0), 8)); }
NVN(nvnTexturePoolGetMemoryOffset) { RET(G(uint64_t, A(0), 16)); }
NVN(nvnTexturePoolGetSize) { RET(G(uint32_t, A(0), 24)); }
static void register_texture(Cpu *c, NvnArgs *na) {
    NvnDescPool *d = HOST(NvnDescPool, A(0));
    int id = (int)A(1);
    if (id < 0 || id >= d->count) return;
    NvnTexEntry *e = &((NvnTexEntry *)d->entries)[id];
    NvnTexture *was = e->tex;
    e->tex = HOST(NvnTexture, A(2));
    e->has_view = A(3) != 0;
    if (e->has_view) memcpy(&e->view, AP(3), sizeof e->view);
    if (e->tex) backend_texture_prefetch(e->tex);
    const char *watch = ENV("NX_LOG_TEXREG");  // NX_LOG_TEXREG=<slot>|all|multi: who registers what, when (multi: a slot
    if (id < (1 << 20)) {  // (texreg_check: when each slot was last registered, and how often)   registered twice in a frame)
        extern uint32_t g_texreg_frame[1 << 20];
        extern uint16_t g_texreg_count[1 << 20];
        uint64_t renderer_present_count(void);
        uint32_t now = (uint32_t)renderer_present_count();
        if (watch && !strcmp(watch, "multi") && g_texreg_frame[id] == now && was && was != e->tex) {
            static int n;
            if (n++ < 400)
                LOG("[texreg] frame %u slot %d re-registered: was %ux%u fmt %#x -> now %ux%u fmt %#x (lr %llx)\n", now, id, was->width,
                    was->height, was->format, e->tex ? e->tex->width : 0, e->tex ? e->tex->height : 0, e->tex ? e->tex->format : 0,
                    (unsigned long long)c->x[30]);
        }
        g_texreg_frame[id] = now;
        extern uint64_t g_texreg_addr[1 << 20];
        g_texreg_addr[id] = e->tex ? e->tex->addr : 0;
        if (g_texreg_count[id] < 65535) g_texreg_count[id]++;
    }
    // (NX_LOG_TEXREG=movie: only a video's planes - 1920x1080 R8, 960x540 RG8 - as totk's movie player registers them)
    bool movie = watch && !strcmp(watch, "movie") && e->tex &&
                 ((e->tex->width == 1920 && e->tex->height == 1080 && e->tex->format == 0x1) ||
                  (e->tex->width == 960 && e->tex->height == 540 && e->tex->format == 0xd));
    if (watch && (!strcmp(watch, "all") || atoi(watch) == id || movie)) {
        uint64_t renderer_present_count(void);
        NvnTexture *t = e->tex;
        LOG("[texreg] frame %llu pool %llx slot %d: %ux%u fmt %#x target %u%s (tex %llx, lr %llx)\n",
            (unsigned long long)renderer_present_count(), (unsigned long long)A(0), id, t ? t->width : 0, t ? t->height : 0,
            t ? t->format : 0, t ? t->target : 0, e->has_view ? " +view" : "", (unsigned long long)A(2),
            (unsigned long long)c->x[30]);
    }
}
NVN(nvnTexturePoolRegisterTexture) { register_texture(c, na); }
NVN(nvnTexturePoolRegisterImage) { register_texture(c, na); }

NVN(nvnSamplerPoolInitialize) {
    desc_pool_init(A(0), A(1), A(2), (int)A(3), sizeof(NvnSamplerDesc), g_sampler_pools);
    RET(1);
}
NVN(nvnSamplerPoolFinalize) { (void)c; }
NVN(nvnSamplerPoolSetDebugLabel) { (void)c; }
NVN(nvnSamplerPoolGetMemoryPool) { RET(G(uint64_t, A(0), 8)); }
NVN(nvnSamplerPoolGetMemoryOffset) { RET(G(uint64_t, A(0), 16)); }
NVN(nvnSamplerPoolGetSize) { RET(G(uint32_t, A(0), 24)); }
NVN(nvnSamplerPoolRegisterSampler) {
    NvnDescPool *d = HOST(NvnDescPool, A(0));
    int id = (int)A(1);
    if (id >= 0 && id < d->count)
        sampler_desc_from_builder(&((NvnSamplerDesc *)d->entries)[id], (const NvnSamplerBuilderData *)(AP(2) + 8));
}
NVN(nvnSamplerPoolRegisterSamplerBuilder) {
    NvnDescPool *d = HOST(NvnDescPool, A(0));
    int id = (int)A(1);
    if (id >= 0 && id < d->count)
        sampler_desc_from_builder(&((NvnSamplerDesc *)d->entries)[id], (const NvnSamplerBuilderData *)(AP(2) + 8));
}

NvnDescPool *nvn_find_pool(NvnDescPool **reg, uint64_t guest_pool) {
    return guest_pool ? HOST(NvnDescPool, guest_pool) : NULL;
}

// ================================================================== programs
NVN(nvnProgramInitialize) { SET_HOST(A(0), calloc(1, sizeof(NvnProgram))); RET(1); }
NVN(nvnProgramFinalize) { free(HOST(NvnProgram, A(0))); SET_HOST(A(0), 0); }
NVN(nvnProgramSetDebugLabel) { (void)c; }
NVN(nvnProgramSetSampleShading) { (void)c; }
NVN(nvnProgramSetSubroutineLinkage) { RET(1); }
// A stage's control section, copied: the game may free or reuse its own once nvnProgramSetShaders returns. Smash
// does while it loads fighters: a compute program dispatched later read a work group of [119641348, 4051473796,
// 92050785] from it and the GPU was lost. Interned by contents and kept for good (a few MB), so one control section
// is one pointer (nx_code's cache keys on it).
const uint8_t *nvn_control_intern(const void *src) {
    static struct { uint64_t h; uint8_t *p; } *tab;
    static uint32_t cap, n;
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    uint64_t h = nx_hash(0xcbf29ce484222325ull, src, NVN_CONTROL_SIZE) | 1;
    pthread_mutex_lock(&lock);
    if (2 * (n + 1) > cap) {  // (grow: rehash)
        uint32_t nc = cap ? cap * 2 : 4096;
        void *nt = calloc(nc, sizeof *tab);
        for (uint32_t i = 0; i < cap; i++)
            if (tab[i].h) {
                uint32_t s = (uint32_t)tab[i].h & (nc - 1);
                while (((typeof(tab))nt)[s].h) s = (s + 1) & (nc - 1);
                ((typeof(tab))nt)[s] = tab[i];
            }
        free(tab);
        tab = nt;
        cap = nc;
    }
    uint32_t s = (uint32_t)h & (cap - 1);
    for (; tab[s].h; s = (s + 1) & (cap - 1))
        if (tab[s].h == h && !memcmp(tab[s].p, src, NVN_CONTROL_SIZE)) break;
    if (!tab[s].h) {
        tab[s].h = h;
        tab[s].p = malloc(NVN_CONTROL_SIZE);
        memcpy(tab[s].p, src, NVN_CONTROL_SIZE);
        n++;
    }
    const uint8_t *p = tab[s].p;
    pthread_mutex_unlock(&lock);
    return p;
}

static void set_shaders(Cpu *c, NvnArgs *na, int stride) {
    NvnProgram *p = HOST(NvnProgram, A(0));
    int n = (int)A(1);
    const uint8_t *data = AP(2);  // NVNshaderData[n] = {u64 data (GPU addr), const void *control}
    memset(p->stages, 0, sizeof p->stages);
    p->stage_mask = 0;
    p->backend = NULL;
    for (int i = 0; i < n; i++) {
        uint64_t code = *(uint64_t *)(data + i * stride);
        const uint8_t *control = nvn_control_intern(GP(LDPTR(H2G(data + i * stride + 8), 0)));
        // (Switch 1's control sections have the same magic: its code starts with the 0x30-byte NVN header, 0x12345678)
        if (*(const uint32_t *)control == 0x98761234 && *(const uint32_t *)GP(code) != 0x12345678 &&
            *(const uint32_t *)(control + 0x38)) {  // (a size of 0: Switch 1 compute code, which has no NVN header either)
            // NVN2 control section (0xe0 bytes and tables): +0x38 the code's size, +0x4c registers, +0x58 the work group,
            // +0x64 shared memory bytes (+0x74: uses it). The code starts with the program header (graphics) or the
            // instructions (compute) - no 0x30-byte NVN header.
            uint32_t sph0 = *(const uint32_t *)GP(code), kind = sph0 >> 10 & 0xF;
            uint32_t stage = (sph0 & 0x1F) == 1 || (sph0 & 0x1F) == 2 ? (kind == 1 ? 0 : kind == 5 ? 1 : kind == 4 ? 2
                             : kind == 2 ? 3 : kind == 3 ? 4 : 5) : 5;
            // (NVN2: the task and mesh stages, 6 and 7, carry a vertex and a tessellation program header; the control section says)
            if (*(const uint16_t *)(control + 0x56) == 6 || *(const uint16_t *)(control + 0x56) == 7) stage = *(const uint16_t *)(control + 0x56);
            NvnShaderStage *ss = &p->stages[stage];
            if (getenv("NX_LOG_MESH") && (n > 2 || ss->code_addr)) {
                static int nlog;
                if (nlog++ < 300) {
                    uint32_t sz = *(const uint32_t *)(control + 0x38);
                    { const uint32_t *cw = (const uint32_t *)control; char hx[640]; int o = 0; for (int q = 0; q < 48; q++) o += snprintf(hx + o, sizeof hx - o, "%x ", cw[q]); LOG("[mesh] control %s\n", hx); }
                    LOG("[mesh] program %p: %d stages, stage %d sph %08x kind %u code %llx size %u again %d\n", (void *)p, n, i, sph0, kind, (unsigned long long)code, sz, ss->code_addr != 0);
                    char path[256];
                    snprintf(path, sizeof path, "%s/%llx.bin", getenv("NX_LOG_MESH"), (unsigned long long)code);
                    FILE *f = fopen(path, "wb");
                    if (f) { fwrite(GP(code), 1, sz + 0x80, f); fclose(f); }
                }
            }
            ss->stage = stage;
            ss->code_addr = code;
            ss->control = control;
            ss->native = true;
            ss->code_size = *(const uint32_t *)(control + 0x38);
            // the compiler's constants (c1: jump tables, folded constants) after the code: +0x40 where, +0x3c bytes
            ss->const_size = *(const uint32_t *)(control + 0x3c);
            ss->const_offset = ss->const_size ? *(const uint32_t *)(control + 0x40) : 0;
            for (int k = 0; k < 3; k++) ss->local[k] = *(const uint32_t *)(control + 0x58 + 4 * k);
            ss->shared = *(const uint32_t *)(control + 0x64);
            p->stage_mask |= 1u << stage;
            continue;
        }
        // stage from the Maxwell shader program header (after the 0x30-byte NVN header)
        uint32_t sph0 = *(uint32_t *)GP(code + 0x30);
        uint32_t stage;
        switch ((sph0 >> 10) & 0xF) {
        case 1: stage = 0; break;  // vertex
        case 5: stage = 1; break;  // fragment
        case 4: stage = 2; break;  // geometry
        case 2: stage = 3; break;  // tess control
        case 3: stage = 4; break;  // tess eval
        default: stage = 5; break; // compute (no SPH)
        }
        if (*(uint32_t *)GP(code) != 0x12345678) stage = 5;
        p->stages[stage].stage = stage;
        p->stages[stage].code_addr = code;
        p->stages[stage].control = control;
        p->stages[stage].const_offset = *(const uint32_t *)(control + 0x700);
        p->stages[stage].const_size = *(const uint32_t *)(control + 0x6FC);
        if (ENV("NX_LOG_SHADER_CONTROL")) {  // (debug) the control section's header words and constants
            const uint32_t *w = (const uint32_t *)control;
            const uint32_t *k = (const uint32_t *)GP(code + p->stages[stage].const_offset);
            LOG("[ctl] code %llx stage %u: const off %#x size %#x = %08x %08x | %08x %08x %08x %08x %08x %08x %08x %08x\n",
                (unsigned long long)code, stage, p->stages[stage].const_offset, p->stages[stage].const_size, k[0], k[1],
                w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
        }
        p->stage_mask |= 1u << stage;
        static const char *dump = (const char *)1;  // NX_DUMP_SHADERS=<dir>: each program's code (up to 64 KB, what
        if (dump == (const char *)1) dump = getenv("NX_DUMP_SHADERS");  // is mapped) and 4 KB of its control section
        if (dump) {
            char path[1024];
            uint64_t ctl = LDPTR(H2G(data + i * stride + 8), 0);
            for (int part = 0; part < 2; part++) {
                uint64_t a = part ? ctl : code, n = 0;
                while (n < (part ? 0x1000u : 0x10000u) && os_readable(a + n, 0x100)) n += 0x100;
                snprintf(path, sizeof path, "%s/%llx.%s", dump, (unsigned long long)code, part ? "ctl" : "code");
                FILE *f = fopen(path, "wb");
                if (f) fwrite(GP(a), 1, (size_t)n, f), fclose(f);
            }
        }
    }
    RET(1);
}

NVN(nvnProgramSetShaders) { set_shaders(c, na, 16); }    // NVNshaderData {data, control}
NVN(nvnProgramSetShadersExt) { set_shaders(c, na, 24); } // NVNshaderDataExt {data, control, debug hash}
// ProgramBuilder (newer SDKs: Mario Kart World's, instead of Initialize + SetShaders): device@0 count@8 shaders@0x10
NVN(nvnProgramBuilderSetDefaults) { memset(AP(0), 0, 0x18); }
NVN(nvnProgramBuilderSetDevice) { G(uint64_t, A(0), 0) = A(1); }
NVN(nvnProgramBuilderSetShaders) { G(uint64_t, A(0), 8) = (uint32_t)A(1); G(uint64_t, A(0), 0x10) = A(2); }
NVN(nvnProgramInitializeFromBuilder) {
    SET_HOST(A(0), calloc(1, sizeof(NvnProgram)));
    uint64_t b = A(1);
    A(1) = G(uint64_t, b, 8);
    A(2) = G(uint64_t, b, 0x10);
    set_shaders(c, na, 16);
}

// ================================================================== window
// WindowBuilder: device@0 native@8 num@0x10 textures@0x18 interval@0x20 active@0x24
NVN(nvnWindowBuilderSetDevice) { G(uint64_t, A(0), 0) = A(1); }
NVN(nvnWindowBuilderSetDefaults) { memset(AP(0) + 8, 0, 0x20); G(uint32_t, A(0), 0x20) = 1; }
NVN(nvnWindowBuilderSetNativeWindow) { G(uint64_t, A(0), 8) = A(1); }
NVN(nvnWindowBuilderSetTextures) { G(uint32_t, A(0), 0x10) = (uint32_t)A(1); G(uint64_t, A(0), 0x18) = A(2); }
NVN(nvnWindowBuilderSetPresentInterval) { G(uint32_t, A(0), 0x20) = (uint32_t)A(1); }
NVN(nvnWindowBuilderSetNumActiveTextures) { G(uint32_t, A(0), 0x24) = (uint32_t)A(1); }
NVN(nvnWindowBuilderGetDevice) { RET(G(uint64_t, A(0), 0)); }
NVN(nvnWindowBuilderGetNativeWindow) { RET(G(uint64_t, A(0), 8)); }
NVN(nvnWindowBuilderGetNumTextures) { RET(G(uint32_t, A(0), 0x10)); }
NVN(nvnWindowBuilderGetTexture) {
    int i = (int)A(1);
    RET(i < (int)G(uint32_t, A(0), 0x10) ? LDPTR(G(uint64_t, A(0), 0x18), i) : 0);
}
NVN(nvnWindowBuilderGetPresentInterval) { RET(G(uint32_t, A(0), 0x20)); }
NVN(nvnWindowBuilderGetNumActiveTextures) { RET(G(uint32_t, A(0), 0x24)); }

NVN(nvnWindowInitialize) {
    NvnWindow *w = calloc(1, sizeof *w);
    w->num = (int)G(uint32_t, A(1), 0x10);
    if (w->num > 8) w->num = 8;
    for (int i = 0; i < w->num; i++) w->textures[i] = LDPTR(G(uint64_t, A(1), 0x18), i);
    w->interval = (int)G(uint32_t, A(1), 0x20);
    w->active = G(uint32_t, A(1), 0x24) ? (int)G(uint32_t, A(1), 0x24) : w->num;
    // (the crop starts as the whole texture, as NVN has it: Unreal sizes its viewport from nvnWindowGetCrop - an
    // all-zero crop made Pikmin 4 resize a render target to 1x0 and crash on the null texture)
    NvnTexture *t0 = w->num ? HOST(NvnTexture, w->textures[0]) : NULL;
    if (t0) w->crop[2] = (int)t0->width, w->crop[3] = (int)t0->height;
    SET_HOST(A(0), w);
    LOG("[nvn] window with %d textures\n", w->num);
    RET(1);
}
NVN(nvnWindowFinalize) { (void)c; }
NVN(nvnWindowSetDebugLabel) { (void)c; }
#define WIN HOST(NvnWindow, A(0))
NVN(nvnWindowGetNativeWindow) { RET(0); }
NVN(nvnWindowGetNumTextures) { RET(WIN->num); }
NVN(nvnWindowGetNumActiveTextures) { RET(WIN->active); }
NVN(nvnWindowSetNumActiveTextures) { WIN->active = (int)A(1); }
NVN(nvnWindowGetPresentInterval) { RET(WIN->interval); }
NVN(nvnWindowSetPresentInterval) {
    static int log = -1;  // (NX_LOG_PACE: who sets the present interval, to what - changes only)
    if (log < 0) log = getenv("NX_LOG_PACE") != NULL;
    if (log && WIN->interval != (int)A(1))
        LOG("[frame] SetPresentInterval %d -> %d (lr %llx)\n", WIN->interval, (int)A(1), (unsigned long long)c->x[30]);
    WIN->interval = (int)A(1);
}
int32_t g_present_window_crop[4];
NVN(nvnWindowSetCrop) { int *cr = WIN->crop; cr[0] = (int)A(1); cr[1] = (int)A(2); cr[2] = (int)A(3); cr[3] = (int)A(4); }
NVN(nvnWindowGetCrop) { memcpy(AP(1), WIN->crop, 16); }
static int log_win(void) {  // (debug) NX_LOG_WINDOW=<from present>: each acquire and present, the next 60
    static long from = -2;
    static int n;
    if (from == -2) from = getenv("NX_LOG_WINDOW") ? atol(getenv("NX_LOG_WINDOW")) : -1;
    return from >= 0 && g_presents >= (uint32_t)from && n++ < 60;
}
// The submission each window texture was last presented in: acquiring it again, the texture's sync stands for that
// frame's GPU work (on the Switch the sync signals once the display gives the texture back - two frames on, so a game
// waiting on it never runs more than the window's textures ahead of the GPU). Off by default (signaled at once): it made
// no difference to Pikmin 4's flicker; NX_WINDOW_SYNC=1 turns it on.
static struct { const NvnWindow *w; uint64_t seq[8]; } g_wseq[8];
static uint64_t *window_seqs(const NvnWindow *w) {
    for (int i = 0; i < 8; i++) if (g_wseq[i].w == w) return g_wseq[i].seq;
    for (int i = 0; i < 8; i++) if (!g_wseq[i].w) { g_wseq[i].w = w; return g_wseq[i].seq; }
    return NULL;
}
static bool window_sync_on(void) {
    static int on = -1;
    if (on < 0) on = getenv("NX_WINDOW_SYNC") && atoi(getenv("NX_WINDOW_SYNC")) != 0;
    return on;
}
NVN(nvnWindowAcquireTexture) {
    NvnWindow *w = WIN;
    if (A(1)) {
        NvnSync *s = sync_of(A(1));
        s->signaled = 1;
        uint64_t *ws = window_seqs(w);
        if (window_sync_on() && !async_on() && ws && w->next < 8) s->seq = ws[w->next];
    }
    if (log_win()) LOG("[window] %u: acquire window %p -> %d (of %d active, %d)\n", g_presents, (void *)w, w->next, w->active, w->num);
    *(int32_t *)AP(2) = w->next;
    w->next = (w->next + 1) % (w->active ? w->active : 1);
    RET(0);  // NVN_WINDOW_ACQUIRE_TEXTURE_RESULT_SUCCESS
}
NVN(nvnQueueAcquireTexture) {
    NvnWindow *w = HOST(NvnWindow, A(1));
    if (log_win()) LOG("[window] %u: queue acquire window %p -> %d\n", g_presents, (void *)w, w->next);
    *(int32_t *)AP(2) = w->next;
    w->next = (w->next + 1) % (w->active ? w->active : 1);
    RET(0);
}
NVN(nvnQueuePresentTexture) {
    NvnWindow *w = HOST(NvnWindow, A(1));
    int i = (int)A(2);
    if (log_win()) LOG("[window] %u: present window %p texture %d (%llx)\n", g_presents, (void *)w, i,
                       (unsigned long long)(i >= 0 && i < w->num ? w->textures[i] : 0));
    if (async_on()) {  // (one frame in flight: the last present done before this one is queued; it reaps the graveyard too)
        static uint64_t last_job = ~0ull;
        uint64_t t_th = os_now_ns();
        if (last_job != ~0ull) bjq_wait(last_job);
        g_frame_throttle_ns += os_now_ns() - t_th;
        nx_wait_add(NXW_GAME_THROTTLE, os_now_ns() - t_th);
        uint64_t crop = 0;  // (the window's crop, 16 bits a field: the backend thread presents it later)
        for (int k = 0; k < 4; k++) crop |= (uint64_t)(w->crop[k] & 0xFFFF) << (16 * k);
        if (i >= 0 && i < w->num)
            last_job = bjq_push((BJob){.kind = BJ_PRESENT, .a = crop, .p = HOST(NvnTexture, w->textures[i])});
    } else if (i >= 0 && i < w->num) {
        memcpy(g_present_window_crop, w->crop, sizeof w->crop);
        BACKEND(backend_present(HOST(NvnTexture, w->textures[i])));
        uint64_t *ws = window_seqs(w);
        if (ws && i < 8) BACKEND(ws[i] = renderer_fence_seq());
    }
    __atomic_add_fetch(&g_presents, 1, __ATOMIC_RELAXED);
    // The present interval paces the game: real NVN holds the next window texture back until that many vsyncs
    // have passed, and the game steps its world once per frame. Here: a 60 Hz deadline (no drift; after a stall
    // it restarts from now instead of rushing to catch up). NX_UNLOCK_FPS=1 turns it off.
    static uint64_t deadline;
    // (NX_UNLOCK_FPS_AT=<n>: from the n-th present on, for measuring a scene reached at the normal speed)
    const char *unlock_at = ENV("NX_UNLOCK_FPS_AT");
    // (NX_UNLOCK_FPS_UNTIL=<n> | movie: unpaced up to the n-th present, or until a movie's first video frame is decoded
    // (at most 1800 presents) - a boot whose loading screen is black and steps once a frame: Smash's ~90 frames before
    // its opening movie took 1.5 s at 60 fps)
    extern volatile int g_movie_video;
    const char *until = ENV("NX_UNLOCK_FPS_UNTIL");
    bool booting = until && (strcmp(until, "movie") ? g_presents < (uint32_t)atoi(until) : !g_movie_video && g_presents < 1800);
    bool unlocked = ENV("NX_UNLOCK_FPS") || booting || (unlock_at && g_presents >= (uint32_t)atoi(unlock_at));
    slow_frame();
    {
        static uint64_t last;
        uint64_t t = os_now_ns();
        if (last && t - last < 500000000ull) g_frame_ns = t - last;  // (a longer gap - a load - is no frame time)
        last = t;
        g_unlocked = unlocked;
    }
    if (g_forced_interval < 0) g_forced_interval = getenv("NX_PRESENT_INTERVAL") ? atoi(getenv("NX_PRESENT_INTERVAL")) : 0;
    int interval = g_forced_interval > 0 ? g_forced_interval : w->interval;
    // Switch 2: a present interval of 0 still shows at most one frame per vsync - Fortune's Weave presents everything at 0
    // and paces itself after its submits (scenes at 30 fps), menus not enough (110 fps here). Each present waits for the
    // next tick of the 60 Hz vsync clock (vi64.c's, the one nn::vi's vsync event follows; else a grid of our own) unless
    // the last present was before the current tick: frames land on whole vsyncs. (Only 1/60 s since the last present -
    // no phase - gave 20, 33, 22 ms frames: the player saw it judder. A grid from the last present stacked on the game's
    // own wait: 30 fps everywhere.)
    extern bool g_tegra_gob2;
    if (!interval && g_tegra_gob2 && !unlocked) {
        extern volatile uint64_t g_vsync_count;
        static uint64_t last_tick = ~0ull, origin;
        const uint64_t period = 1000000000ull / 60;
        uint64_t now = os_now_ns();
        if (!origin) origin = now;
        uint64_t tick = g_vsync_count ? g_vsync_count : (now - origin) / period;
        // NX_PRESENT_VSYNCS=<n> (game.toml [env]): at least n vsyncs between presents. Fortune's Weave is a locked 30 fps game
        // whose logic steps once a frame: at the 45-60 fps it reaches here, it walks and scrolls 1.5-2 times too fast
        static int min_vsyncs;
        if (!min_vsyncs) min_vsyncs = getenv("NX_PRESENT_VSYNCS") && atoi(getenv("NX_PRESENT_VSYNCS")) > 0 ? atoi(getenv("NX_PRESENT_VSYNCS")) : 1;
        if (last_tick != ~0ull && tick - last_tick < (uint64_t)min_vsyncs) {
            uint64_t target = last_tick + (uint64_t)min_vsyncs;
            if (g_vsync_count) {
                while (g_vsync_count < target) os_sleep_ns(200000);
            } else {
                uint64_t until = origin + target * period;
                if (until > now + 1500000) os_sleep_ns(until - now - 1000000);
                while (os_now_ns() < until) os_yield();
            }
            nx_wait_add(NXW_GAME_PACING, os_now_ns() - now);
            now = os_now_ns();
            tick = g_vsync_count ? g_vsync_count : (now - origin) / period;
        }
        last_tick = tick;
        {   // NX_LOG_FRAMETIMES=1: every 5 s, how many presents came 1, 2, 3, 4+ vsyncs after the one before
            static int on = -1;
            static uint64_t prev, since, hist[5];
            if (on < 0) on = getenv("NX_LOG_FRAMETIMES") != NULL;
            if (on) {
                if (prev) hist[(now - prev + period / 2) / period < 4 ? (now - prev + period / 2) / period : 4]++;
                prev = now;
                if (!since) since = now;
                if (now - since >= 5000000000ull) {
                    LOG("[frametimes] vsyncs between presents: 1 x%llu, 2 x%llu, 3 x%llu, 4+ x%llu\n", (unsigned long long)hist[1],
                        (unsigned long long)hist[2], (unsigned long long)hist[3], (unsigned long long)hist[4]);
                    memset(hist, 0, sizeof hist);
                    since = now;
                }
            }
        }
        static int logged;
        if (!logged++) LOG("[frame] Switch 2 interval 0: paced to %s\n", g_vsync_count ? "nn::vi's vsync clock" : "a 60 Hz grid of our own");
    }
    if (interval > 0 && !unlocked) {
        const uint64_t vsync = 1000000000ull / 60, period = vsync * (uint64_t)interval;
        uint64_t now = os_now_ns();
        // The vsync grid, as the display has it: a frame that is ready waits for the next boundary after the last one
        // (`interval` vsyncs on), and one that is late waits for the first boundary after it is ready - 25 ms of work at
        // 60 Hz is shown at 33 ms (30 fps), not 25 + 16.7: restarting the grid from `now` after every late frame
        // added a whole period to each of them (Super Mario Party's plaza: 25 ms of work ran at 23 fps). A stall of
        // several periods (a load) restarts the grid from now instead of rushing to catch up.
        uint64_t prev = deadline;
        if (!deadline || now > deadline + 6 * period) {
            deadline = now + period;
            g_frame_vblanks = 0;
        } else {
            // (late: the next vsync after it is ready, as the display does - not the next `interval` boundary: at interval 2,
            // 1 ms late was shown at 66 ms, 15 fps, where the Switch shows it at 50)
            deadline += now <= deadline + period ? period : vsync * ((now - deadline) / vsync + 1);
            g_frame_vblanks = (uint32_t)((deadline - prev + vsync / 2) / vsync);  // (the vsyncs this frame is on screen after the last)
        }
        static int log = -1;  // NX_LOG_PACE=1: each frame against the last deadline - when its submits ran, when it presented
        if (log < 0) log = getenv("NX_LOG_PACE") != NULL;
        if (log && prev)
            LOG("[frame] present at +%.2f ms after the last deadline: %d submits from +%.2f to +%.2f (%.2f ms in them), %u vsyncs;"
                " %d sync waits %.2f ms, throttle %.2f ms\n",
                ((int64_t)now - (int64_t)prev) / 1e6, g_frame_subs, ((int64_t)g_frame_sub_first - (int64_t)prev) / 1e6,
                ((int64_t)g_frame_sub_last - (int64_t)prev) / 1e6, g_frame_sub_ns / 1e6, g_frame_vblanks, g_frame_syncs,
                g_frame_sync_ns / 1e6, g_frame_throttle_ns / 1e6);
        g_frame_subs = 0, g_frame_sub_ns = 0, g_frame_syncs = 0, g_frame_sync_ns = 0, g_frame_throttle_ns = 0;
        g_last_deadline = deadline;
        if (deadline > now + 1500000) os_sleep_ns(deadline - now - 1000000);  // (timer slack: the rest spins)
        while (os_now_ns() < deadline) os_yield();
        nx_wait_add(NXW_GAME_PACING, os_now_ns() - now);
        {   // NX_PACE_STATS=1: every 5 s the present interval, how many presents were paced (ahead of the deadline) and how long
            // the pacing took in all - a game at its frame rate cap sleeps here, one below it never does
            static int on = -1;
            static uint64_t n, paced, paced_ns, last;
            if (on < 0) on = getenv("NX_PACE_STATS") != NULL;
            if (on) {
                uint64_t done = os_now_ns();
                n++;
                if (done - now > 200000) { paced++; paced_ns += done - now; }
                if (!last) last = done;
                if (done - last >= 5000000000ull) {
                    LOG("[pace] interval %d: %llu presents in 5 s (%.1f fps), %llu paced, %.0f ms spent pacing\n", interval, (unsigned long long)n,
                        n / ((done - last) / 1e9), (unsigned long long)paced, paced_ns / 1e6);
                    n = paced = paced_ns = 0;
                    last = done;
                }
            }
        }
    }
    if (!async_on()) grave_reap();
}

// ================================================================== small state objects
// BlendState (8): target, srcC, dstC, srcA, dstA, eqC, eqA, advanced
NVN(nvnBlendStateSetDefaults) {
    uint8_t *b = AP(0);
    b[0] = 0; b[1] = 2; b[2] = 1; b[3] = 2; b[4] = 1; b[5] = 1; b[6] = 1; b[7] = 0;
}
NVN(nvnBlendStateSetBlendTarget) { G(uint8_t, A(0), 0) = (uint8_t)A(1); }
NVN(nvnBlendStateSetBlendFunc) {
    uint8_t *b = AP(0);
    b[1] = (uint8_t)A(1); b[2] = (uint8_t)A(2); b[3] = (uint8_t)A(3); b[4] = (uint8_t)A(4);
}
NVN(nvnBlendStateSetBlendEquation) { G(uint8_t, A(0), 5) = (uint8_t)A(1); G(uint8_t, A(0), 6) = (uint8_t)A(2); }
NVN(nvnBlendStateSetAdvancedMode) { G(uint8_t, A(0), 7) = (uint8_t)A(1); }
NVN(nvnBlendStateSetAdvancedOverlap) { (void)c; }
NVN(nvnBlendStateSetAdvancedPremultipliedSrc) { (void)c; }
NVN(nvnBlendStateSetAdvancedNormalizedDst) { (void)c; }
NVN(nvnBlendStateGetBlendTarget) { RET(G(uint8_t, A(0), 0)); }
NVN(nvnBlendStateGetBlendFunc) {
    uint8_t *b = AP(0);
    for (int i = 0; i < 4; i++) *(uint32_t *)AP(1 + i) = b[1 + i];
}
NVN(nvnBlendStateGetBlendEquation) { *(uint32_t *)AP(1) = G(uint8_t, A(0), 5); *(uint32_t *)AP(2) = G(uint8_t, A(0), 6); }
NVN(nvnBlendStateGetAdvancedMode) { RET(G(uint8_t, A(0), 7)); }
NVN(nvnBlendStateGetAdvancedOverlap) { RET(0); }
NVN(nvnBlendStateGetAdvancedPremultipliedSrc) { RET(1); }
NVN(nvnBlendStateGetAdvancedNormalizedDst) { RET(1); }

// ChannelMaskState (4): 4 bits per target
NVN(nvnChannelMaskStateSetDefaults) { G(uint32_t, A(0), 0) = 0xFFFFFFFF; }
NVN(nvnChannelMaskStateSetChannelMask) {
    int t = (int)A(1);
    uint32_t m = (A(2) ? 1 : 0) | (A(3) ? 2 : 0) | (A(4) ? 4 : 0) | (A(5) ? 8 : 0);
    G(uint32_t, A(0), 0) = (G(uint32_t, A(0), 0) & ~(0xFu << (t * 4))) | (m << (t * 4));
}
NVN(nvnChannelMaskStateGetChannelMask) {
    uint32_t m = G(uint32_t, A(0), 0) >> ((int)A(1) * 4);
    for (int i = 0; i < 4; i++) *(uint8_t *)AP(2 + i) = (m >> i) & 1;
}

// ColorState (4): blend enable mask, logic op, alpha test
NVN(nvnColorStateSetDefaults) { G(uint8_t, A(0), 0) = 0; G(uint8_t, A(0), 1) = 3; G(uint8_t, A(0), 2) = 8; }
NVN(nvnColorStateSetBlendEnable) {
    uint8_t m = G(uint8_t, A(0), 0), bit = (uint8_t)(1u << A(1));
    G(uint8_t, A(0), 0) = A(2) ? (m | bit) : (m & ~bit);
}
NVN(nvnColorStateSetLogicOp) { G(uint8_t, A(0), 1) = (uint8_t)A(1); }
NVN(nvnColorStateSetAlphaTest) { G(uint8_t, A(0), 2) = (uint8_t)A(1); }
NVN(nvnColorStateGetBlendEnable) { RET((G(uint8_t, A(0), 0) >> A(1)) & 1); }
NVN(nvnColorStateGetLogicOp) { RET(G(uint8_t, A(0), 1)); }
NVN(nvnColorStateGetAlphaTest) { RET(G(uint8_t, A(0), 2)); }

// DepthStencilState (8): [0]=depthTest [1]=depthWrite [2]=depthFunc [3]=stencilTest
//   [4]=front func|back func<<4 [5..7]=ops (front fail,zfail,zpass / back) in 4-bit fields
NVN(nvnDepthStencilStateSetDefaults) {
    uint8_t *d = AP(0);
    d[0] = 0; d[1] = 1; d[2] = 2; d[3] = 0; d[4] = 0x88;
    d[5] = 0x11; d[6] = 0x11; d[7] = 0x11;
}
NVN(nvnDepthStencilStateSetDepthTestEnable) { G(uint8_t, A(0), 0) = (uint8_t)A(1); }
NVN(nvnDepthStencilStateSetDepthWriteEnable) { G(uint8_t, A(0), 1) = (uint8_t)A(1); }
NVN(nvnDepthStencilStateSetDepthFunc) { G(uint8_t, A(0), 2) = (uint8_t)A(1); }
NVN(nvnDepthStencilStateSetStencilTestEnable) { G(uint8_t, A(0), 3) = (uint8_t)A(1); }
NVN(nvnDepthStencilStateSetStencilFunc) {
    uint8_t *d = AP(0);
    int face = (int)A(1);  // 1 front, 2 back, 3 both
    if (face & 1) d[4] = (d[4] & 0xF0) | (A(2) & 0xF);
    if (face & 2) d[4] = (d[4] & 0x0F) | (uint8_t)((A(2) & 0xF) << 4);
}
NVN(nvnDepthStencilStateSetStencilOp) {
    uint8_t *d = AP(0);
    int face = (int)A(1);
    uint32_t ops = (uint32_t)((A(2) & 0xF) | (A(3) & 0xF) << 4 | (A(4) & 0xF) << 8);
    uint32_t packed = d[5] | d[6] << 8 | d[7] << 16;
    if (face & 1) packed = (packed & ~0xFFFu) | ops;
    if (face & 2) packed = (packed & 0xFFF) | ops << 12;
    d[5] = (uint8_t)packed; d[6] = (uint8_t)(packed >> 8); d[7] = (uint8_t)(packed >> 16);
}
NVN(nvnDepthStencilStateGetDepthTestEnable) { RET(G(uint8_t, A(0), 0)); }
NVN(nvnDepthStencilStateGetDepthWriteEnable) { RET(G(uint8_t, A(0), 1)); }
NVN(nvnDepthStencilStateGetDepthFunc) { RET(G(uint8_t, A(0), 2)); }
NVN(nvnDepthStencilStateGetStencilTestEnable) { RET(G(uint8_t, A(0), 3)); }
NVN(nvnDepthStencilStateGetStencilFunc) { RET((A(1) & 2) ? G(uint8_t, A(0), 4) >> 4 : G(uint8_t, A(0), 4) & 0xF); }
NVN(nvnDepthStencilStateGetStencilOp) {
    uint8_t *d = AP(0);
    uint32_t packed = d[5] | d[6] << 8 | d[7] << 16;
    if (A(1) & 2) packed >>= 12;
    for (int i = 0; i < 3; i++) *(uint32_t *)AP(2 + i) = (packed >> (4 * i)) & 0xF;
}

// MultisampleState (0x18): enable@0 samples@4 raster@8 a2c@0xC a2cdither@0xD cov2color@0xE output@0xF
NVN(nvnMultisampleStateSetDefaults) { memset(AP(0), 0, 0x18); G(uint8_t, A(0), 0) = 1; G(uint8_t, A(0), 0xD) = 1; }
NVN(nvnMultisampleStateSetMultisampleEnable) { G(uint8_t, A(0), 0) = (uint8_t)A(1); }
NVN(nvnMultisampleStateSetSamples) { G(uint32_t, A(0), 4) = (uint32_t)A(1); }
NVN(nvnMultisampleStateSetRasterSamples) { G(uint32_t, A(0), 8) = (uint32_t)A(1); }
NVN(nvnMultisampleStateSetAlphaToCoverageEnable) { G(uint8_t, A(0), 0xC) = (uint8_t)A(1); }
NVN(nvnMultisampleStateSetAlphaToCoverageDither) { G(uint8_t, A(0), 0xD) = (uint8_t)A(1); }
NVN(nvnMultisampleStateSetCoverageToColorEnable) { G(uint8_t, A(0), 0xE) = (uint8_t)A(1); }
NVN(nvnMultisampleStateSetCoverageToColorOutput) { G(uint8_t, A(0), 0xF) = (uint8_t)A(1); }
NVN(nvnMultisampleStateSetCoverageModulationMode) { G(uint8_t, A(0), 0x10) = (uint8_t)A(1); }
NVN(nvnMultisampleStateSetSampleLocations) { (void)c; }
NVN(nvnMultisampleStateSetSampleLocationsEnable) { (void)c; }
NVN(nvnMultisampleStateSetSampleLocationsGridEnable) { (void)c; }
NVN(nvnMultisampleStateGetMultisampleEnable) { RET(G(uint8_t, A(0), 0)); }
NVN(nvnMultisampleStateGetSamples) { RET(G(uint32_t, A(0), 4)); }
NVN(nvnMultisampleStateGetRasterSamples) { RET(G(uint32_t, A(0), 8)); }
NVN(nvnMultisampleStateGetAlphaToCoverageEnable) { RET(G(uint8_t, A(0), 0xC)); }
NVN(nvnMultisampleStateGetAlphaToCoverageDither) { RET(G(uint8_t, A(0), 0xD)); }
NVN(nvnMultisampleStateGetCoverageToColorEnable) { RET(G(uint8_t, A(0), 0xE)); }
NVN(nvnMultisampleStateGetCoverageToColorOutput) { RET(G(uint8_t, A(0), 0xF)); }
NVN(nvnMultisampleStateGetCoverageModulationMode) { RET(G(uint8_t, A(0), 0x10)); }
NVN(nvnMultisampleStateGetSampleLocationsEnable) { RET(0); }
NVN(nvnMultisampleStateGetSampleLocationsGrid) { (void)c; }
NVN(nvnMultisampleStateGetSampleLocationsGridEnable) { RET(0); }

// PolygonState (4): cull, front face, polygon mode, offset enables
NVN(nvnPolygonStateSetDefaults) { uint8_t *p = AP(0); p[0] = 0; p[1] = 1; p[2] = 2; p[3] = 0; }
NVN(nvnPolygonStateSetCullFace) { G(uint8_t, A(0), 0) = (uint8_t)A(1); }
NVN(nvnPolygonStateSetFrontFace) { G(uint8_t, A(0), 1) = (uint8_t)A(1); }
NVN(nvnPolygonStateSetPolygonMode) { G(uint8_t, A(0), 2) = (uint8_t)A(1); }
NVN(nvnPolygonStateSetPolygonOffsetEnables) { G(uint8_t, A(0), 3) = (uint8_t)A(1); }
NVN(nvnPolygonStateGetCullFace) { RET(G(uint8_t, A(0), 0)); }
NVN(nvnPolygonStateGetFrontFace) { RET(G(uint8_t, A(0), 1)); }
NVN(nvnPolygonStateGetPolygonMode) { RET(G(uint8_t, A(0), 2)); }
NVN(nvnPolygonStateGetPolygonOffsetEnables) { RET(G(uint8_t, A(0), 3)); }

// VertexAttribState (4): format bits 0-7, stream bits 8-12, relative offset bits 13-31
NVN(nvnVertexAttribStateSetDefaults) { G(uint32_t, A(0), 0) = 0; }
NVN(nvnVertexAttribStateSetFormat) {
    uint32_t v = G(uint32_t, A(0), 0);
    G(uint32_t, A(0), 0) = (v & 0x1F00) | (uint32_t)(A(1) & 0xFF) | (uint32_t)(A(2) << 13);
}
NVN(nvnVertexAttribStateSetStreamIndex) {
    G(uint32_t, A(0), 0) = (G(uint32_t, A(0), 0) & ~0x1F00u) | (uint32_t)((A(1) & 0x1F) << 8);
}
NVN(nvnVertexAttribStateGetFormat) {
    uint32_t v = G(uint32_t, A(0), 0);
    *(uint32_t *)AP(1) = v & 0xFF;
    STPTR(A(2), v >> 13);  // (ptrdiff_t)
}
NVN(nvnVertexAttribStateGetStreamIndex) { RET((G(uint32_t, A(0), 0) >> 8) & 0x1F); }

// VertexStreamState (8): stride u32, divisor u32
NVN(nvnVertexStreamStateSetDefaults) { G(uint64_t, A(0), 0) = 0; }
NVN(nvnVertexStreamStateSetStride) { G(uint32_t, A(0), 0) = (uint32_t)A(1); }
NVN(nvnVertexStreamStateSetDivisor) { G(uint32_t, A(0), 4) = (uint32_t)A(1); }
NVN(nvnVertexStreamStateGetStride) { RET(G(uint32_t, A(0), 0)); }
NVN(nvnVertexStreamStateGetDivisor) { RET(G(uint32_t, A(0), 4)); }
