// Live control for an agent-driven run (nx.py run --live, nx.py ctl): NX_CTL_DIR=<dir>, files the agent writes and the
// runtime polls once per presented frame (no sockets: it works the same on every host and survives a hung game).
//
//   <dir>/pad.txt     "<buttons hex> <lx> <ly> <rx> <ry> [<frames> <seq>]": player 1's pad, held until the file changes
//                     (written by rename), or for exactly <frames> frames
//   <dir>/shot.req    a file name: the next frame's game image is saved as <dir>/<name>.png, then the request is deleted
//   <dir>/snap.req    as if the player pressed F10: a snapshot with its frame capture in NX_FEEDBACK_DIR (nx.py run --live
//                     sets one: build/game_<title>/ctl_sessions/<time>), for nx.py frame / repro; then the file is deleted
//   <dir>/quit.req    the game exits (status 0)
//   <dir>/status.txt  "<frame>" about every 6 frames: where the game is, for `nx.py ctl` to count frames against
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>  // (_exit: on Windows the compat header, runtime64/compat)

#include "rt64.h"  // (the runtime's common header: _exit and friends come with the host headers)

static const char *ctl_dir(void) {
    static const char *dir;
    static int init;
    if (!init) {
        init = 1;
        dir = getenv("NX_CTL_DIR");
        if (dir && !*dir) dir = NULL;
    }
    return dir;
}

static uint64_t pad_b;
static int32_t pad_lx, pad_ly, pad_rx, pad_ry;

// player 1's live pad merged into the polled state (input64.c)
void ctl_pad_merge(uint64_t *b, int32_t *lx, int32_t *ly, int32_t *rx, int32_t *ry) {
    if (!ctl_dir()) return;
    *b |= pad_b;
    *lx += pad_lx, *ly += pad_ly, *rx += pad_rx, *ry += pad_ry;
}

// Once per presented frame (the backends' present). Returns the path to save the game image to when the agent asked
// for a shot (valid until the next call), else NULL.
const char *ctl_present(uint64_t frame) {
    const char *dir = ctl_dir();
    if (!dir) return NULL;
    char path[1200];
    FILE *f;
    snprintf(path, sizeof path, "%s/pad.txt", dir);
    if ((f = fopen(path, "r"))) {
        unsigned long long b = 0, seq = 0;
        int lx = 0, ly = 0, rx = 0, ry = 0, n = 0;
        // (optional: "<frames> <seq>" - a press of exactly that many frames from the first frame this seq is seen, the
        // runtime releasing it: the agent's file polling holds a button far longer than a player's tap)
        static unsigned long long cur_seq;
        static uint64_t from;
        int got = fscanf(f, "%llx %d %d %d %d %d %llu", &b, &lx, &ly, &rx, &ry, &n, &seq);
        if (got >= 1) {
            if (got == 7 && n > 0) {
                if (seq != cur_seq) cur_seq = seq, from = frame;
                if (frame - from >= (uint64_t)n) b = 0, lx = ly = rx = ry = 0;
            }
            pad_b = b, pad_lx = lx, pad_ly = ly, pad_rx = rx, pad_ry = ry;
        }
        fclose(f);
    }
    if (frame % 6 == 0) {
        snprintf(path, sizeof path, "%s/status.tmp", dir);
        if ((f = fopen(path, "w"))) {
            fprintf(f, "%llu", (unsigned long long)frame);
            fclose(f);
            char dst[1200];
            snprintf(dst, sizeof dst, "%s/status.txt", dir);
            remove(dst);
            rename(path, dst);
        }
    }
    snprintf(path, sizeof path, "%s/quit.req", dir);
    if ((f = fopen(path, "r"))) {
        fclose(f);
        remove(path);
        fflush(stderr);
        _exit(0);
    }
    snprintf(path, sizeof path, "%s/snap.req", dir);
    if ((f = fopen(path, "r"))) {
        extern volatile int g_feedback_request;  // (feedback.c: F10's flag, taken at the next present)
        fclose(f);
        remove(path);
        g_feedback_request = 1;
    }
    static char shot[1200];
    snprintf(path, sizeof path, "%s/shot.req", dir);
    if ((f = fopen(path, "r"))) {
        char name[200] = "";
        if (fgets(name, sizeof name, f)) name[strcspn(name, "\r\n")] = 0;
        fclose(f);
        remove(path);
        if (!*name) snprintf(name, sizeof name, "frame_%llu", (unsigned long long)frame);
        for (char *c = name; *c; c++)
            if (*c == '/' || *c == '\\' || *c == ':') *c = '_';
        snprintf(shot, sizeof shot, "%s/%s.png", dir, name);
        return shot;
    }
    return NULL;
}
