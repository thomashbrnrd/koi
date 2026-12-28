// The red line (redline.h).
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../rt64.h"
#include "redline.h"

#define NKIND 512  // (a kind per unimplemented function / service command: dispatch64.c, ipc64.c)
#define RING 600
typedef struct {
    const char *kind;
    uint64_t total, first_frame, last_frame, frames, cur_frame, cur_n, max_n;
    char first[320], last[320];  // (room for an unimplemented call's arguments and caller: dispatch64.c)
} Kind;
static Kind kinds[NKIND];
static int nkind;
static OsMutex lock = OS_MUTEX_INIT;
static struct { uint64_t frame; uint32_t events; } ring[RING];
uint64_t renderer_present_count(void);

// <rundir>/redline.txt (the process runs in the rundir): at exit and every 2 s (exec.m). Not from an `nx.py frame`
// replay (NX_FRAME_REPLAY), which runs in the same rundir and would overwrite the game's own.
void redline_save(void) {
    static int replay = -1;
    if (replay < 0) replay = getenv("NX_FRAME_REPLAY") != NULL;
    if (!replay && nkind) redline_dump("redline.txt");
}
static void at_exit(void) { redline_save(); }
// (and every 2 s from a thread of its own, once there is something: a run killed at its time limit, or one that
// leaves by _exit, keeps it on every backend)
static void saver(void *arg) {
    (void)arg;
    for (;;) { os_sleep_ns(2000000000ull); redline_save(); }
}

void redline(const char *kind, const char *fmt, ...) {
    uint64_t f = renderer_present_count() + 1;  // (the frame being made)
    os_mutex_lock(&lock);
    Kind *k = NULL;
    for (int i = 0; i < nkind && !k; i++) if (kinds[i].kind == kind || !strcmp(kinds[i].kind, kind)) k = &kinds[i];
    bool fresh = false;
    if (!k && nkind < NKIND) {
        if (!nkind) { atexit(at_exit); os_thread_create(saver, NULL, 1 << 20); }
        k = &kinds[nkind++];
        k->kind = kind;
        k->first_frame = f;
        fresh = true;
    }
    if (k) {
        bool new_frame = k->cur_frame != f;
        if (new_frame) { k->cur_frame = f; k->cur_n = 0; k->frames++; }
        k->total++;
        if (++k->cur_n > k->max_n) k->max_n = k->cur_n;
        k->last_frame = f;
        if (new_frame) {  // (each frame's first detail only: formatting every event would not be cheap)
            va_list ap;
            va_start(ap, fmt);
            vsnprintf(k->total == 1 ? k->first : k->last, sizeof k->last, fmt, ap);
            va_end(ap);
            if (k->total == 1) memcpy(k->last, k->first, sizeof k->last);
        }
    }
    if (ring[f % RING].frame != f) { ring[f % RING].frame = f; ring[f % RING].events = 0; }
    ring[f % RING].events++;
    os_mutex_unlock(&lock);
    if (fresh) LOG("[redline] %s first at frame %llu: %s\n", kind, (unsigned long long)f, k->first);
}

uint64_t redline_kinds(void) { return (uint64_t)nkind; }

static int by_first(const void *x, const void *y) {
    const Kind *a = x, *b = y;
    return a->first_frame < b->first_frame ? -1 : a->first_frame > b->first_frame;
}

void redline_dump(const char *path) {
    FILE *f = fopen(path, "w");
    if (!f) return;
    uint64_t frame = renderer_present_count();
    os_mutex_lock(&lock);
    int n = nkind;
    Kind *s = malloc(sizeof kinds);
    memcpy(s, kinds, sizeof kinds);
    os_mutex_unlock(&lock);
    qsort(s, n, sizeof *s, by_first);
    fprintf(f, "# red line up to frame %llu, by the frame first seen\n", (unsigned long long)frame);
    fprintf(f, "# first\tlast\tframes\ttotal\tmax/frame\tkind\tfirst detail | latest detail\n");
    for (int i = 0; i < n; i++)
        fprintf(f, "%llu\t%llu\t%llu\t%llu\t%llu\t%s\t%s | %s\n", (unsigned long long)s[i].first_frame,
                (unsigned long long)s[i].last_frame, (unsigned long long)s[i].frames, (unsigned long long)s[i].total,
                (unsigned long long)s[i].max_n, s[i].kind, s[i].first, s[i].last);
    if (!n) fprintf(f, "(none)\n");
    free(s);
    fprintf(f, "\n# events per frame, the last %d frames (frames without any are left out)\n", RING);
    for (uint64_t fr = frame >= RING ? frame - RING + 1 : 1; fr <= frame; fr++)
        if (ring[fr % RING].frame == fr && ring[fr % RING].events) fprintf(f, "%llu\t%u\n", (unsigned long long)fr, ring[fr % RING].events);
    fclose(f);
}
