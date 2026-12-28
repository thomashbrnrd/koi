// Where the threads wait, per frame: every place a game thread, the NVN backend thread (NX_ASYNC_SUBMIT) or its
// recorder (NX_VK_RECORDER) blocks adds its time here, and the renderer's fps line prints it every interval
// ("[waits]", ms per frame) - which side waits for which, and for how long, without a profiler (a sampler only sees
// threads that run). waits64.c has the names.
#pragma once
#include <stdatomic.h>
#include <stdint.h>

enum {
    NXW_GAME_FENCE_XLATE,  // a game thread in nvnSyncWait: its fence's work not translated / submitted yet
    NXW_GAME_FENCE_GPU,    // ... then the GPU
    NXW_GAME_THROTTLE,     // nvnQueuePresentTexture: the frame before not presented by the backend thread yet
    NXW_GAME_PACING,       // ... the vsync deadline (NX_PRESENT_INTERVAL / the game's interval)
    NXW_GAME_FINISH,       // nvnQueueFinish / a full queue: everything queued for the backend thread
    NXW_BACKEND_IDLE,      // the backend thread with no job
    NXW_BACKEND_RECORDER,  // the backend thread waiting for its recorder to empty the queue (vk_cmd, submits)
    NXW_BACKEND_GPU,       // the backend thread waiting for the GPU (a ring slot, a readback, a flush)
    NXW_RECORDER_IDLE,     // the recorder with nothing queued
    NXW_FILE_READ,         // file reads (the game's romfs / save data; any thread)
    NXW_CORE,              // guest threads waiting for a free core of theirs to run on (kernel64.c core_enter), all
    NXW_CORE_MAIN,         // ... the busiest one's (NX_WAITS_THREAD=<guest id>, default 80: BotW's render thread)
    NXW_COUNT
};
// what else happened (slow64.c's causes)
enum { NXE_COMPILES, NXE_COMPILE_NS, NXE_TEX_UPLOAD_BYTES, NXE_COUNT };
extern _Atomic uint64_t nx_event[NXE_COUNT];
// (all of these only grow: each reader keeps what it last saw)
extern _Atomic uint64_t nx_wait_ns[NXW_COUNT];
extern _Atomic uint64_t nx_file_read_bytes;
extern _Atomic uint64_t nx_core_wait_tid[512];  // (NXW_CORE by guest thread id)
extern _Thread_local int nx_wait_thread;  // 1: the backend thread, 2: its recorder (vk_wait_seq attributes by it)
static inline void nx_wait_add(int kind, uint64_t ns) { atomic_fetch_add_explicit(&nx_wait_ns[kind], ns, memory_order_relaxed); }
static inline void nx_event_add(int kind, uint64_t v) { atomic_fetch_add_explicit(&nx_event[kind], v, memory_order_relaxed); }
void slow_frame(void);  // (slow64.c) each presented frame
// "[waits] ..." for the `frames` frames since the last call
const char *nx_waits_text(uint64_t frames);
