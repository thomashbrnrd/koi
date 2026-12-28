// A list of records in a file, each starting with the s32 distance to the next one (SMO's shader program archive,
// games/smo/patches.py). The game finds record k by walking from the head every time: k steps, for each of the
// k records it asks for in turn, which is quadratic and was the most expensive plain guest code while loading.
//
// The file doesn't change while it is read, and the indices mostly go up, so a cursor remembers where the last walk
// ended: the same pointers, each step taken once. hle_offset_list_reset, at the entry of the function that walks,
// forgets it: the next file may be at the same address.
//
// NX_OFFSET_LIST_CHECK=1: every answer is compared with the walk from the head (as slow as the game's own code).
extern "C" {
#include <stdio.h>
#include <stdlib.h>
#include "cpu.h"
}

namespace {

struct Cursor {
    uint64_t head, at;
    uint32_t index;
};
thread_local Cursor cursor;

inline uint64_t next(uint64_t record) {
    int32_t distance;
    memcpy(&distance, reinterpret_cast<const void *>(record), sizeof distance);
    return record + int64_t(distance);
}

uint64_t walk(uint64_t from, uint32_t steps) {
    for (uint32_t i = 0; i < steps; i++) from = next(from);
    return from;
}

int check_mode() {
    static int mode = -1;
    if (mode < 0) {
        const char *v = getenv("NX_OFFSET_LIST_CHECK");
        mode = v && *v == '1';
        if (mode) fprintf(stderr, "[offset_list] checking every walk\n");
    }
    return mode;
}

}  // namespace

extern "C" void hle_offset_list_reset() { cursor = {}; }

// The record `index` steps after head.
extern "C" uint64_t hle_offset_list_at(uint64_t head, uint32_t index) {
    Cursor &c = cursor;
    bool resume = c.head == head && c.index <= index;
    uint32_t steps = resume ? index - c.index : index;
    uint64_t record = walk(resume ? c.at : head, steps);
    c = {head, record, index};
    if (check_mode()) {
        static uint64_t checked, resumed, taken, whole;
        resumed += resume;
        taken += steps;
        whole += index;
        uint64_t want = walk(head, index);
        if (want != record) {
            fprintf(stderr, "[offset_list] FATAL: head %llx index %u: cursor %llx, walk %llx\n", (unsigned long long)head,
                    index, (unsigned long long)record, (unsigned long long)want);
            abort();
        }
        if (++checked % 1000 == 0)
            fprintf(stderr, "[offset_list] %llu walks checked, %llu resumed; steps %llu, from the head %llu\n",
                    (unsigned long long)checked, (unsigned long long)resumed, (unsigned long long)taken,
                    (unsigned long long)whole);
    }
    return record;
}
