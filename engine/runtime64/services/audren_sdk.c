// audren through the game SDK's own CPU audio renderer: the plan and its evidence are in docs/AUDIO_SDK_RENDERER.md.
//
// The SDK linked into the game carries an in-process ("DFC") audio renderer for nn::audio's manual execution mode:
// AudioRenderSystem (the server: Update parses RequestUpdate, GenerateCommand builds a frame's command list) and
// dsp::CommandListProcessor (the DSP on the CPU). The game opens its renderer in automatic mode, through audren:u;
// our audren:u opens a manual-mode CPU renderer of its own with the same parameters and hands it every request, so
// mixing, effects, splitters, resampling and decoding are the game's SDK version's own. All of it is recompiled
// guest code, called by symbol:
//   - open: nn::audio::GetAudioRendererWorkBufferSize / OpenAudioRenderer (the public API, with the parameter set
//     to manual execution on the CPU: it takes the DFC path), on the game thread;
//   - RequestUpdate: AudioRenderSystem::Update (the sf method does only that), on the calling game thread: it locks
//     an nn::os mutex, which needs that thread's TLS;
//   - a frame: AudioRenderSystem::GenerateCommand into its command buffer, then a CommandListProcessor of ours
//     (ExecuteAudioRendererRendering keeps its own on the stack, and its mix buffers with it), on the audio thread
//     with a Cpu and stack of its own (neither takes a lock or reads TLS).
// The caller (audio64.c) serializes update and render.
#include "audren_sdk.h"

#include <stdlib.h>
#include <string.h>

#include "../kernel64.h"
#include "../rt64.h"

#define SYM_OPEN "_ZN2nn5audio17OpenAudioRendererEPNS0_19AudioRendererHandleERKNS0_22AudioRendererParameterEPvm"
#define SYM_WBSIZE "_ZN2nn5audio30GetAudioRendererWorkBufferSizeERKNS0_22AudioRendererParameterE"
#define SYM_UPDATE "_ZN2nn5audio6server17AudioRenderSystem6UpdateEPvmS3_mPKvm"
#define SYM_START "_ZN2nn5audio6server17AudioRenderSystem5StartEv"
#define SYM_STOP "_ZN2nn5audio6server17AudioRenderSystem4StopEv"
#define SYM_GENCMD "_ZN2nn5audio6server17AudioRenderSystem15GenerateCommandEPvm"
#define SYM_CMDBUF "_ZNK2nn5audio6server17AudioRenderSystem26GetCommandBufferWorkBufferEv"
#define SYM_CMDBUFSZ "_ZNK2nn5audio6server17AudioRenderSystem30GetCommandBufferWorkBufferSizeEv"
#define SYM_SETUP "_ZN2nn5audio3dsp20CommandListProcessor5SetupEPKvm"
#define SYM_TIMEMAX "_ZN2nn5audio3dsp20CommandListProcessor17SetProcessTimeMaxEj"
#define SYM_PROCESS "_ZN2nn5audio3dsp20CommandListProcessor7ProcessEv"
#define SYM_MIXBUF "_ZNK2nn5audio3dsp20CommandListProcessor13GetMixBuffersEv"
#define SYM_BUFCOUNT "_ZNK2nn5audio3dsp20CommandListProcessor14GetBufferCountEv"
#define SYM_SAMPLES "_ZNK2nn5audio3dsp20CommandListProcessor14GetSampleCountEv"
#define SYM_CMDCOUNT "_ZNK2nn5audio3dsp20CommandListProcessor15GetCommandCountEv"
#define SYM_DONE "_ZNK2nn5audio3dsp20CommandListProcessor24GetProcessedCommandCountEv"

enum { F_OPEN, F_WBSIZE, F_UPDATE, F_START, F_STOP, F_GENCMD, F_CMDBUF, F_CMDBUFSZ, F_SETUP, F_TIMEMAX, F_PROCESS,
       F_MIXBUF, F_BUFCOUNT, F_SAMPLES, F_CMDCOUNT, F_DONE, F_N };
static const char *const fn_names[F_N] = {SYM_OPEN, SYM_WBSIZE, SYM_UPDATE, SYM_START, SYM_STOP, SYM_GENCMD,
                                          SYM_CMDBUF, SYM_CMDBUFSZ, SYM_SETUP, SYM_TIMEMAX, SYM_PROCESS, SYM_MIXBUF,
                                          SYM_BUFCOUNT, SYM_SAMPLES, SYM_CMDCOUNT, SYM_DONE};

struct AudrenSdk {
    uint64_t fn[F_N];
    uint64_t handle[2];      // nn::audio::AudioRendererHandle: the IAudioRenderer sf object
    uint64_t sys;            // its AudioRenderSystem (sf object + 0x70: the sf methods' `add x0, x0, #0x70`)
    uint8_t *work;           // the renderer's work buffer (host memory: guest addresses are host addresses)
    uint64_t cmdbuf, cmdbuf_size;
    uint8_t proc[0x100] __attribute__((aligned(16)));  // the CommandListProcessor (ExecuteAudioRendererRendering: 0x50)
    Cpu *cpu;                // the audio thread's
    uint8_t *stack;
};

// Guest code on the calling guest thread: a copy of its registers (same TLS and thread), the stack below its own.
static uint64_t call_here(uint64_t fn, const uint64_t *args, int n) {
    KThread *t = kernel_current_thread();
    if (!t) return ~0ull;
    Cpu *c = calloc(1, sizeof *c);
    *c = t->cpu;
    for (int i = 0; i < n; i++) c->x[i] = args[i];
    c->sp = (t->cpu.sp - 0x4000) & ~15ull;
    guest_call(c, fn);
    uint64_t r = c->x[0];
    free(c);
    return r;
}

// Guest code on the audio thread: its own Cpu and stack (no TLS: only for code that never needs it).
static uint64_t call_audio(AudrenSdk *a, uint64_t fn, const uint64_t *args, int n) {
    Cpu *c = a->cpu;
    for (int i = 0; i < n; i++) c->x[i] = args[i];
    c->sp = ((uint64_t)(uintptr_t)(a->stack + (1 << 20))) & ~15ull;
    c->fpcr = c->fpsr = 0;
    guest_call(c, fn);
    return c->x[0];
}

AudrenSdk *audren_sdk_open(const uint8_t *ip) {
    if (g_arm32) return NULL;  // (its functions take addresses of the host's here)
    AudrenSdk *a = calloc(1, sizeof *a);
    for (int i = 0; i < F_N; i++) {
        a->fn[i] = loader_find_symbol(fn_names[i]);
        if (!a->fn[i]) {
            LOG("[audren-sdk] the game's SDK has no %s: no in-process renderer\n", fn_names[i]);
            free(a);
            return NULL;
        }
    }
    // the public nn::audio::AudioRendererParameter from the internal one, set to manual execution on the CPU:
    // internal 0x00..0x1f -> 0x00..0x1f, voice drop 0x20, splitters 0x24 / 0x28 -> 0x24 / 0x28, execution mode and
    // rendering device (internal bytes 0x22 / 0x23) -> words 0x2c / 0x30, internal 0x2c / 0x30 -> 0x34 / 0x38
    // (OpenAudioRenderer's DFC branch builds the internal one back exactly so)
    static uint8_t param[0x40] __attribute__((aligned(16)));
    memset(param, 0, sizeof param);
    memcpy(param, ip, 0x20);
    param[0x20] = ip[0x20];
    memcpy(param + 0x24, ip + 0x24, 8);
    uint32_t one = 1;
    memcpy(param + 0x2c, &one, 4);
    memcpy(param + 0x30, &one, 4);
    memcpy(param + 0x34, ip + 0x2c, 8);
    uint64_t pa = (uint64_t)(uintptr_t)param;
    uint64_t size = call_here(a->fn[F_WBSIZE], &pa, 1);
    if (!size || size > (1ull << 30)) {
        LOG("[audren-sdk] GetAudioRendererWorkBufferSize: %#llx\n", (unsigned long long)size);
        free(a);
        return NULL;
    }
    size = (size + 0xFFF) & ~0xFFFull;
    a->work = os_aligned_alloc(size, 0x1000);
    memset(a->work, 0, size);
    uint64_t args[4] = {(uint64_t)(uintptr_t)a->handle, pa, (uint64_t)(uintptr_t)a->work, size};
    uint32_t rc = (uint32_t)call_here(a->fn[F_OPEN], args, 4);
    if (rc || !a->handle[0]) {
        LOG("[audren-sdk] OpenAudioRenderer (manual, CPU): result %#x\n", rc);
        os_aligned_free(a->work);
        free(a);
        return NULL;
    }
    a->sys = a->handle[0] + 0x70;
    a->cpu = os_aligned_alloc(sizeof(Cpu), 16);
    memset(a->cpu, 0, sizeof(Cpu));
    a->stack = calloc(1, 1 << 20);
    uint64_t s = a->sys;
    a->cmdbuf = call_here(a->fn[F_CMDBUF], &s, 1);
    a->cmdbuf_size = call_here(a->fn[F_CMDBUFSZ], &s, 1);
    LOG("[audren-sdk] renderer open: work buffer %#llx bytes, command buffer %#llx (%#llx bytes)\n",
        (unsigned long long)size, (unsigned long long)a->cmdbuf, (unsigned long long)a->cmdbuf_size);
    return a;
}

uint32_t audren_sdk_update(AudrenSdk *a, void *out, size_t out_size, void *perf, size_t perf_size, const void *in,
                           size_t in_size) {
    uint64_t args[7] = {a->sys, (uint64_t)(uintptr_t)out, out_size, (uint64_t)(uintptr_t)perf, perf_size,
                        (uint64_t)(uintptr_t)in, in_size};
    return (uint32_t)call_here(a->fn[F_UPDATE], args, 7);
}

void audren_sdk_start(AudrenSdk *a) { call_here(a->fn[F_START], &a->sys, 1); }
void audren_sdk_stop(AudrenSdk *a) { call_here(a->fn[F_STOP], &a->sys, 1); }

// The device sink command of a command list (CommandBuffer::GenerateDeviceSinkCommand): list header 0x20 bytes
// (+4 command count); a command: u32 0xCAFEBABE, u16 size, u16 type (DeviceSink: 0x10); its +0x130 input count and
// +0x134 s16 inputs, already offset to the final mix's buffers.
static void find_device_sink(const uint8_t *list, uint64_t size, int16_t in[6], int *n) {
    *n = 0;
    uint32_t count;
    memcpy(&count, list + 4, 4);
    uint64_t off = 0x20;
    for (uint32_t k = 0; k < count && off + 8 <= size; k++) {
        uint32_t magic;
        uint16_t csize, type;
        memcpy(&magic, list + off, 4);
        memcpy(&csize, list + off + 4, 2);
        memcpy(&type, list + off + 6, 2);
        if (magic != 0xCAFEBABE || !csize) return;
        if (type == 0x10 && off + 0x134 + 12 <= size) {
            int32_t ni;
            memcpy(&ni, list + off + 0x130, 4);
            if (ni > 6) ni = 6;
            for (int i = 0; i < ni; i++) memcpy(&in[i], list + off + 0x134 + 2 * i, 2);
            *n = ni < 0 ? 0 : ni;
            return;
        }
        off += csize;
    }
}

const int32_t *audren_sdk_render(AudrenSdk *a, uint32_t *buffers, uint32_t *samples, int16_t sink_in[6], int *sink_n) {
    uint64_t gen[3] = {a->sys, a->cmdbuf, a->cmdbuf_size};
    uint64_t n = call_audio(a, a->fn[F_GENCMD], gen, 3);
    find_device_sink((const uint8_t *)(uintptr_t)a->cmdbuf, n, sink_in, sink_n);
    memset(a->proc, 0, sizeof a->proc);
    uint64_t p = (uint64_t)(uintptr_t)a->proc;
    uint64_t tm[2] = {p, 0xFFFFFFFFull};
    call_audio(a, a->fn[F_TIMEMAX], tm, 2);
    uint64_t su[3] = {p, a->cmdbuf, n};
    call_audio(a, a->fn[F_SETUP], su, 3);
    call_audio(a, a->fn[F_PROCESS], &p, 1);
    *buffers = (uint32_t)call_audio(a, a->fn[F_BUFCOUNT], &p, 1);
    *samples = (uint32_t)call_audio(a, a->fn[F_SAMPLES], &p, 1);
    const int32_t *mb = (const int32_t *)(uintptr_t)call_audio(a, a->fn[F_MIXBUF], &p, 1);
    static int dbg = -1;
    if (dbg < 0) dbg = getenv("NX_AUDREN_DEBUG") ? 1 : 0;
    static uint32_t frames;
    if (dbg && frames++ % 400 == 0) {  // (NX_AUDREN_DEBUG: what a frame did)
        uint32_t cmds = (uint32_t)call_audio(a, a->fn[F_CMDCOUNT], &p, 1), done = (uint32_t)call_audio(a, a->fn[F_DONE], &p, 1);
        int64_t peak = 0;
        uint32_t loud = 0;
        for (uint32_t b = 0; mb && b < *buffers; b++) {
            int64_t pb = 0;
            for (uint32_t i = 0; i < *samples; i++) {
                int64_t v = mb[(size_t)b * *samples + i];
                if (v < 0) v = -v;
                if (v > pb) pb = v;
            }
            if (pb) loud++;
            if (pb > peak) peak = pb;
            if (pb && loud <= 16) LOG("%s%u:%lld", loud == 1 ? "[audren-sdk]   buffers with signal:" : " ", b, (long long)pb);
        }
        if (loud) LOG("\n");
        LOG("[audren-sdk] frame %u: command list %llu bytes, %u commands, %u processed; mix buffers %p: %u x %u, %u with signal, peak %lld\n",
            frames, (unsigned long long)n, cmds, done, (const void *)mb, *buffers, *samples, loud, (long long)peak);
    }
    return mb;
}
