// The wait ledger (waits64.h).
#include "waits64.h"

#include <stdio.h>
#include <string.h>

_Atomic uint64_t nx_wait_ns[NXW_COUNT];
_Atomic uint64_t nx_event[NXE_COUNT];
_Atomic uint64_t nx_file_read_bytes;
_Atomic uint64_t nx_core_wait_tid[512];
_Thread_local int nx_wait_thread;

static const char *const names[NXW_COUNT] = {
    [NXW_GAME_FENCE_XLATE] = "game: fence/translation", [NXW_GAME_FENCE_GPU] = "fence/GPU",
    [NXW_GAME_THROTTLE] = "present throttle",           [NXW_GAME_PACING] = "vsync pacing",
    [NXW_GAME_FINISH] = "finish",                       [NXW_BACKEND_IDLE] = "| backend: idle",
    [NXW_BACKEND_RECORDER] = "recorder",                [NXW_BACKEND_GPU] = "GPU",
    [NXW_RECORDER_IDLE] = "| recorder: idle",           [NXW_FILE_READ] = "| file reads",
    [NXW_CORE] = "| guest threads: core wait",            [NXW_CORE_MAIN] = "(the watched thread's",
};

const char *nx_waits_text(uint64_t frames) {
    static char buf[1024];
    size_t n = (size_t)snprintf(buf, sizeof buf, "[waits] ms/frame:");
    static uint64_t prev[NXW_COUNT], prev_bytes;
    for (int i = 0; i < NXW_COUNT; i++) {
        uint64_t now = atomic_load(&nx_wait_ns[i]), ns = now - prev[i];
        prev[i] = now;
        n += (size_t)snprintf(buf + n, sizeof buf - n, " %s %.2f%s", names[i], frames ? ns / 1e6 / (double)frames : 0.0,
                              i == NXW_FILE_READ ? "" : i == NXW_CORE_MAIN ? ")" : "");
        if (i == NXW_FILE_READ) {
            uint64_t b = atomic_load(&nx_file_read_bytes);
            n += (size_t)snprintf(buf + n, sizeof buf - n, " (%.1f MB/frame)", frames ? (b - prev_bytes) / 1048576.0 / (double)frames : 0.0);
            prev_bytes = b;
        }
    }
    {   // (the threads that waited most for a core)
        uint64_t top[4] = {0}, id[4] = {0};
        for (int t = 0; t < 512; t++) {
            uint64_t v = atomic_exchange(&nx_core_wait_tid[t], 0);
            for (int k = 0; k < 4; k++)
                if (v > top[k]) {
                    for (int m = 3; m > k; m--) top[m] = top[m - 1], id[m] = id[m - 1];
                    top[k] = v, id[k] = (uint64_t)t;
                    break;
                }
        }
        for (int k = 0; k < 4 && top[k]; k++)
            n += (size_t)snprintf(buf + n, sizeof buf - n, "%s%llu %.2f", k ? ", " : " by thread: ", (unsigned long long)id[k],
                                  frames ? top[k] / 1e6 / (double)frames : 0.0);
    }
    return buf;
}
