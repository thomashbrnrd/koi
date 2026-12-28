// The player's problem reports (nx.py play; .claude/skills/feedback reads them). F10 (hle/input64.c) takes a
// snapshot into $NX_FEEDBACK_DIR, the session folder nx.py play made, a folder per snapshot:
//   snap_<n>/screen.bmp   the game image (BMP: front_save_image; nx.py play converts)
//   snap_<n>/save/        the save folder as it is then (a replay can start from it: nx.py run --save)
//   snap_<n>/redline.txt  the red line report (nvn/redline): every kind of trouble so far, with its first frame
//   snap_<n>/thumbs.bmp   the last ~10 s of the game image, small (and thumbs.txt: their frames)
//   snap_<n>/frame/       the next frame, captured whole for an offline replay (nvn/capture.h)
//   snap_<n>/marks.txt    the spots the player clicked while paused (below)
//   a "[feedback] snapshot <n> at frame <f>" line in the log, and "#F10:<f>," in the input recording (nx.py run
//   --input turns those marks into the same screenshots on replay)
// Then the game pauses on the captured frame (the present waits: feedback_hold): the player clicks where it looks
// wrong, each click a line in marks.txt (where on the captured image, 0..1 from its top left: nx.py pinpoint / analyze
// find the draw that painted it), and F10 / Esc goes on. NX_FEEDBACK_MARKS="x,y;x,y" writes marks without the pause.
// The player sees it took: a border flashes round the game image (green: saved; red: not saved, the game was not
// started by nx.py play) and the window title says so.
#include "front.h"
#include "rt64.h"
#if __has_include("nvn/redline.h")
#include "nvn/redline.h"
#endif
#ifdef __APPLE__
#include <TargetConditionals.h>
#endif

volatile int g_feedback_request;  // (input64.c: F10 pressed)
static volatile int g_feedback_count, g_feedback_failed;
static volatile uint64_t g_feedback_ms;  // (ms, os_host_now_ns, of the last F10, saved or not)
static char snap_dir[1100];              // the last snapshot's folder
static volatile uint64_t hold_frame;     // pause at this present (the captured frame in the window); 0: none
static volatile int holding, hold_marks, hold_resume;

// (each present: the backend draws it) the border round the game image after an F10, fading out over 1.2 s; false
// when there is none
bool feedback_flash(float rgba[4]) {
    uint64_t t = g_feedback_ms, now = (os_host_now_ns() / 1000000);
    if (!t || now - t > 1200) return false;
    float a = 1.0f - (float)(now - t) / 1200.0f;
    bool ok = !g_feedback_failed;
    rgba[0] = ok ? 0.1f : 0.95f, rgba[1] = ok ? 0.85f : 0.15f, rgba[2] = ok ? 0.3f : 0.1f, rgba[3] = a;
    return true;
}

// ---- the thumbnail ring: the last ~10 s of the game image, small (the backends feed one every few frames: metal/device.m, vulkan/exec.c)
#define NTHUMB 100
static struct { uint64_t frame; uint32_t w, h; uint8_t *rgba; } thumbs[NTHUMB];
static int thumb_next;
static OsMutex thumb_lock = OS_MUTEX_INIT;
void feedback_thumb(uint64_t frame, const uint8_t *rgba, uint32_t w, uint32_t h) {
    os_mutex_lock(&thumb_lock);
    int k = thumb_next++ % NTHUMB;
    if (thumbs[k].w != w || thumbs[k].h != h) { free(thumbs[k].rgba); thumbs[k].rgba = malloc((size_t)w * h * 4); }
    thumbs[k].frame = frame; thumbs[k].w = w; thumbs[k].h = h;
    memcpy(thumbs[k].rgba, rgba, (size_t)w * h * 4);
    os_mutex_unlock(&thumb_lock);
}

// redline.txt (the red line report: every kind of trouble so far with the frame it was first seen, nvn/redline) and
// thumbs.bmp (a contact sheet, oldest first, row by row; thumbs.txt: the frame of each cell) in the snapshot's folder
static void write_ring(const char *dir) {
    char path[1200];
#if __has_include("nvn/redline.h")
    snprintf(path, sizeof path, "%s/redline.txt", dir);
    redline_dump(path);
#endif
    os_mutex_lock(&thumb_lock);
    int have = thumb_next < NTHUMB ? thumb_next : NTHUMB, cols = 10;
    uint32_t tw = have ? thumbs[(thumb_next - have) % NTHUMB].w : 0, th = have ? thumbs[(thumb_next - have) % NTHUMB].h : 0;
    if (have && tw && th) {
        int rows = (have + cols - 1) / cols;
        uint32_t W = tw * cols, H = th * rows;
        uint8_t *sheet = calloc((size_t)W * H, 4);
        snprintf(path, sizeof path, "%s/thumbs.txt", dir);
        FILE *t = fopen(path, "w");
        if (t) fprintf(t, "# the frame of each cell of thumbs.png, row by row (%d per row), oldest first\n", cols);
        for (int i = 0; i < have; i++) {
            int k = (thumb_next - have + i) % NTHUMB;
            if (thumbs[k].w != tw || thumbs[k].h != th) continue;
            uint32_t x0 = (uint32_t)(i % cols) * tw, y0 = (uint32_t)(i / cols) * th;
            for (uint32_t y = 0; y < th; y++) memcpy(sheet + ((size_t)(y0 + y) * W + x0) * 4, thumbs[k].rgba + (size_t)y * tw * 4, (size_t)tw * 4);
            if (t) fprintf(t, "%llu%c", (unsigned long long)thumbs[k].frame, i % cols == cols - 1 ? '\n' : '\t');
        }
        if (t) { fprintf(t, "\n"); fclose(t); }
        os_mutex_unlock(&thumb_lock);
        snprintf(path, sizeof path, "%s/thumbs.bmp", dir);
        front_save_image(path, sheet, W, H);
        free(sheet);
    } else {
        os_mutex_unlock(&thumb_lock);
    }
}

static void copy_tree(const char *from, const char *to);
typedef struct { const char *from, *to; } CopyArg;
static void copy_entry(const char *name, bool is_dir, uint64_t size, void *arg) {
    (void)size;
    CopyArg *a = arg;
    char src[1200], dst[1200];
    snprintf(src, sizeof src, "%s/%s", a->from, name);
    snprintf(dst, sizeof dst, "%s/%s", a->to, name);
    if (is_dir) { copy_tree(src, dst); return; }
    OsFile in = os_file_open(src, OS_OPEN_READ), out;
    if (in == OS_FILE_NONE) return;
    out = os_file_open(dst, OS_OPEN_WRITE | OS_OPEN_CREATE_NEW);
    if (out != OS_FILE_NONE) {
        static char buf[1 << 16];
        uint64_t off = 0;
        int64_t n;
        while ((n = os_file_pread(in, buf, sizeof buf, off)) > 0 && os_file_pwrite(out, buf, (uint64_t)n, off))
            off += (uint64_t)n;
        os_file_close(out);
    }
    os_file_close(in);
}
static void copy_tree(const char *from, const char *to) {
    os_dir_make(to);
    CopyArg a = {from, to};
    os_dir_each(from, copy_entry, &a);
}
void host_copy_tree(const char *from, const char *to) { copy_tree(from, to); }  // (fs64.c: a save folder's first use)

// (debug) NX_FIND_F32=<x>,<y>,<z>[,<tolerance>] NX_FIND_AT=<frame>: where in the guest heap three consecutive floats lie
// near these values (an actor's position, from a constant buffer's translation) - then NX_FIND_EVERY=<n> frames (default
// 60) the values at each hit, to see which of them move and how. NX_WATCH=<addr> then finds who writes one.
void kernel_each_writable(void (*fn)(uint64_t addr, uint64_t size));
static float g_find_want[3], g_find_tol = 3.0f;
static uint64_t g_find_hit[4096];
static int g_find_nhit;
static void find_region(uint64_t a, uint64_t size) {  // (every writable guest region, not only the heap)
    const float *f = (const float *)a;
    for (uint64_t i = 0; i + 3 <= size / 4 && g_find_nhit < 4096; i++)
        if (f[i] - g_find_want[0] < g_find_tol && g_find_want[0] - f[i] < g_find_tol && f[i + 1] - g_find_want[1] < g_find_tol &&
            g_find_want[1] - f[i + 1] < g_find_tol && f[i + 2] - g_find_want[2] < g_find_tol && g_find_want[2] - f[i + 2] < g_find_tol)
            g_find_hit[g_find_nhit++] = a + i * 4;
}
static void find_f32(uint64_t frame) {
    static uint64_t at, every = 60;
    static int init;
    if (!init) {
        init = 1;
        const char *e = getenv("NX_FIND_F32");
        at = getenv("NX_FIND_AT") ? (uint64_t)atoll(getenv("NX_FIND_AT")) : 0;
        if (getenv("NX_FIND_EVERY")) every = (uint64_t)atoll(getenv("NX_FIND_EVERY"));
        char *p = (char *)e;
        int k = 0;
        for (; e && *p && k < 3; k++) {
            g_find_want[k] = strtof(p, &p);
            if (*p == ',') p++;
        }
        if (k == 3 && *p) g_find_tol = strtof(p, NULL);
        if (k < 3) at = 0;
    }
    if (!at) return;
    if (frame == at) {
        kernel_each_writable(find_region);
        LOG("[find] frame %llu: %d hit%s near %g %g %g (+-%g)\n", (unsigned long long)frame, g_find_nhit, g_find_nhit == 1 ? "" : "s",
            g_find_want[0], g_find_want[1], g_find_want[2], g_find_tol);
    }
    if (frame >= at && every && (frame - at) % every == 0)
        for (int i = 0; i < g_find_nhit; i++)
            if (os_readable(g_find_hit[i], 12))
                LOG("[find] f%llu %llx: %.4f %.4f %.4f\n", (unsigned long long)frame, (unsigned long long)g_find_hit[i],
                    ((float *)g_find_hit[i])[0], ((float *)g_find_hit[i])[1], ((float *)g_find_hit[i])[2]);
}

// (debug) NX_TRACE_F32=<addr>[,<addr>...] (hex, up to 16): the float at each address, every frame from NX_TRACE_FROM to
// NX_TRACE_TO (present counts), one line per frame - how known variables (an actor's height, a bone's) move over a
// stretch of frames, e.g. a character settling into the ground after it spawns. "-" where the address isn't mapped.
static void trace_f32(uint64_t frame) {
    static uint64_t addr[16], from, to;
    static int n = -1;
    if (n < 0) {
        n = 0;
        for (const char *p = getenv("NX_TRACE_F32"); p && *p && n < 16; p = strchr(p, ',') ? strchr(p, ',') + 1 : NULL)
            addr[n++] = strtoull(p, NULL, 16);
        from = getenv("NX_TRACE_FROM") ? (uint64_t)atoll(getenv("NX_TRACE_FROM")) : 0;
        to = getenv("NX_TRACE_TO") ? (uint64_t)atoll(getenv("NX_TRACE_TO")) : ~0ull;
    }
    if (!n || frame < from || frame > to) return;
    char line[16 * 20 + 64];
    int k = snprintf(line, sizeof line, "[trace] f%llu", (unsigned long long)frame);
    for (int i = 0; i < n; i++)
        k += os_readable(addr[i], 4) ? snprintf(line + k, sizeof line - k, " %.4f", (double)*(volatile float *)(uintptr_t)addr[i])
                                     : snprintf(line + k, sizeof line - k, " -");
    LOG("%s\n", line);
}

// (debug) NX_POKE=<frame>:<addr>:<value>[;...] (addr, value hex): write that 32-bit value at that present - a game
// variable set by hand to see what it does (BotW's VFR interval override: the 60 fps experiment, games/botw/NOTES.md).
static void poke_u32(uint64_t frame) {
    static struct { uint64_t frame, addr; uint32_t v; } p[8];
    static int n = -1;
    if (n < 0) {
        n = 0;
        for (const char *e = getenv("NX_POKE"); e && *e && n < 8; e = strchr(e, ';') ? strchr(e, ';') + 1 : NULL) {
            char *q;
            p[n].frame = strtoull(e, &q, 10);
            if (*q++ != ':') break;
            p[n].addr = strtoull(q, &q, 16);
            if (*q++ != ':') break;
            p[n++].v = (uint32_t)strtoul(q, NULL, 16);
        }
    }
    for (int i = 0; i < n; i++)
        if (p[i].frame == frame && os_readable(p[i].addr, 4)) {
            LOG("[poke] f%llu %llx: %08x -> %08x\n", (unsigned long long)frame, (unsigned long long)p[i].addr,
                *(volatile uint32_t *)(uintptr_t)p[i].addr, p[i].v);
            *(volatile uint32_t *)(uintptr_t)p[i].addr = p[i].v;
        }
}

// (each present, before the frame's screenshots: device.c) The path to save this frame's image to, once per F10.
// NX_FEEDBACK_AT=<frame>: as if F10 were pressed then (testing the flow without a player).
const char *feedback_shot_path(uint64_t frame) {
    find_f32(frame);
    trace_f32(frame);
    poke_u32(frame);
    static long at[64];  // (NX_FEEDBACK_AT=<frame>[,<frame>...]: several, e.g. a good and a bad frame of one run)
    static int nat = -1;
    if (nat < 0) {
        nat = 0;
        for (const char *p = getenv("NX_FEEDBACK_AT"); p && *p && nat < 64; p = strchr(p, ',') ? strchr(p, ',') + 1 : NULL)
            if ((at[nat] = atol(p)) > 0) nat++;
    }
    bool by_player = g_feedback_request != 0;
    for (int i = 0; i < nat; i++)
        if ((long)frame == at[i]) g_feedback_request = 1;
    if (!g_feedback_request) return NULL;
    g_feedback_request = 0;
    const char *dir = getenv("NX_FEEDBACK_DIR");
    g_feedback_ms = (os_host_now_ns() / 1000000);
    if (!dir || !*dir) {
        LOG("[feedback] F10: no session folder (start the game with `nx.py play`)\n");
        g_feedback_failed++;
        return NULL;
    }
    g_feedback_failed = 0;
    int n = ++g_feedback_count;
    static char path[1200];
    char save[1200];
    snprintf(snap_dir, sizeof snap_dir, "%s/snap_%d", dir, n);
    os_dir_make(snap_dir);
    snprintf(path, sizeof path, "%s/screen.bmp", snap_dir);
    snprintf(save, sizeof save, "%s/save", snap_dir);
    const char *sd = getenv("NX_SAVE_DIR");
    if (!sd || !*sd) sd = g_game_save_dir;
    if (os_path_type(sd) == 2) copy_tree(sd, save);
    LOG("[feedback] snapshot %d at frame %llu: %s\n", n, (unsigned long long)frame, path);
    write_ring(snap_dir);
    void input_record_mark(const char *what);
    input_record_mark("F10");
    const char *pre = getenv("NX_FEEDBACK_MARKS");  // ("x,y;x,y": marks as if clicked, 0..1 of the image)
    if (pre && *pre) {
        char mp[1300];
        snprintf(mp, sizeof mp, "%s/marks.txt", snap_dir);
        FILE *f = fopen(mp, "w");
        int k = 0;
        for (const char *p = pre; f && *p;) {
            char *e;
            double x = strtod(p, &e), y;
            if (e == p || *e != ',') break;
            p = e + 1;
            y = strtod(p, &e);
            if (e == p) break;
            if (!k) fprintf(f, "# mark\tx\ty  (0..1 of frame/final.bmp, from its top left)\n");
            fprintf(f, "%d\t%.5f\t%.5f\n", ++k, x, y);
            p = *e == ';' ? e + 1 : e;
        }
        if (f) fclose(f);
    }
#if defined(__APPLE__) && TARGET_OS_IPHONE
    by_player = false;  // (no pointer to mark with)
#endif
    hold_frame = by_player && !getenv("NX_HIDDEN") && !getenv("NX_FEEDBACK_NO_PAUSE") ? frame : 0;
    return path;
}

// (backend_present) the snapshot's captured frame folder
const char *feedback_frame_dir(void) {
    static char d[1200];
    snprintf(d, sizeof d, "%s/frame", snap_dir);
    return d;
}

// (backend_present, the window's image shown, before the frame counts) the present after an F10's: the captured frame is
// in the window. The game waits here (its GPU thread does) while the player clicks the wrong spots, until F10 / Esc
// again or 5 minutes.
void feedback_hold(uint64_t frame) {
    if (!hold_frame || frame != hold_frame) return;
    hold_frame = 0;
    hold_marks = hold_resume = 0;
    holding = 1;
    LOG("[feedback] snapshot %d: paused on frame %llu for the player's marks\n", g_feedback_count, (unsigned long long)frame + 1);
    uint64_t t0 = os_host_now_ns();
    while (!hold_resume && os_host_now_ns() - t0 < 300000000000ull) os_sleep_ns(10000000);
    holding = 0;
    LOG("[feedback] snapshot %d: %d mark%s, going on\n", g_feedback_count, hold_marks, hold_marks == 1 ? "" : "s");
}

bool feedback_holding(void) { return holding != 0; }
bool feedback_resume(void) {
    if (!holding) return false;
    hold_resume = 1;
    return true;
}
// (the front end, while paused) a click at drawable pixels px, py -> a line in marks.txt: where on the captured image
bool feedback_mark(float px, float py) {
    if (!holding) return false;
    extern float g_present_rect[4], g_present_crop[4];
    const float *r = g_present_rect, *c = g_present_crop;
    if (r[2] <= 0 || r[3] <= 0 || px < r[0] || py < r[1] || px >= r[0] + r[2] || py >= r[1] + r[3]) return true;
    float x = c[0] + (px - r[0]) / r[2] * c[2], y = c[1] + (py - r[1]) / r[3] * c[3];
    char mp[1300];
    snprintf(mp, sizeof mp, "%s/marks.txt", snap_dir);
    FILE *f = fopen(mp, hold_marks ? "a" : "w");
    if (f) {
        if (!hold_marks) fprintf(f, "# mark\tx\ty  (0..1 of frame/final.bmp, from its top left)\n");
        fprintf(f, "%d\t%.5f\t%.5f\n", hold_marks + 1, x, y);
        fclose(f);
    }
    hold_marks++;
    LOG("[feedback] snapshot %d mark %d at %.4f,%.4f of the image\n", g_feedback_count, hold_marks, x, y);
    return true;
}

// (ui thread, each turn of its loop) the window title: "snapshot <n> saved (F10)" for 3 s after one (or that it
// could not be saved); during a
// replay (NX_REPLAY_UNTIL) where it is, then "your turn" for 3 s
void feedback_ui(void) {
    static int shown;
    static uint64_t since, last_replay_ms;
    static long until = -1;
    extern const char g_game_title[];
    int n = g_feedback_count;
    static int shown_failed;
    uint64_t now = (os_host_now_ns() / 1000000);
    if (until < 0) until = getenv("NX_REPLAY_UNTIL") ? atol(getenv("NX_REPLAY_UNTIL")) : 0;
    static int shown_hold = -1;
    if (holding) {
        if (hold_marks != shown_hold) {
            char t[320];
            snprintf(t, sizeof t, "%s - PAUSED, snapshot %d saved: click where it looks wrong (%d marked) - F10 / Esc: go on",
                     g_game_title, n, hold_marks);
            front_set_title(t);
            shown_hold = hold_marks;
        }
        shown = n;
        since = now;
        return;
    }
    if (shown_hold >= 0) {
        char t[256];
        snprintf(t, sizeof t, "%s - snapshot %d saved with %d mark%s", g_game_title, n, shown_hold, shown_hold == 1 ? "" : "s");
        front_set_title(t);
        shown_hold = -1;
        since = now;
    }
    if (until) {
        extern uint64_t renderer_present_count(void);
        long f = (long)renderer_present_count();
        char t[256];
        if (f < until && now - last_replay_ms >= 500) {
            snprintf(t, sizeof t, "%s - replaying: frame %ld / %ld (your input is off)", g_game_title, f, until);
            front_set_title(t);
            last_replay_ms = now;
        } else if (f >= until) {
            snprintf(t, sizeof t, "%s - replay done at frame %ld: your turn", g_game_title, until);
            front_set_title(t);
            until = 0;
            since = now;
        }
        return;
    }
    if (n != shown) {
        char t[256];
        snprintf(t, sizeof t, "%s - snapshot %d saved (F10)", g_game_title, n);
        front_set_title(t);
        shown = n;
        since = now;
    } else if (g_feedback_failed != shown_failed) {
        shown_failed = g_feedback_failed;
        if (shown_failed) {
            char t[256];
            snprintf(t, sizeof t, "%s - F10: NOT saved (start the game with nx.py play)", g_game_title);
            front_set_title(t);
            since = now;
        }
    } else if (since && now - since > 3000) {
        front_set_title(g_game_title);
        since = 0;
    }
}
