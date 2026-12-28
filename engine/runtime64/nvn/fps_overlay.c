// The frame-rate overlay (fps_overlay.h).
#include "fps_overlay.h"

#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../os.h"

static const float colors[FPS_NCOLOR][4] = {
    [FPS_BG] = {0.02f, 0.02f, 0.03f, 0.55f}, [FPS_SHADOW] = {0, 0, 0, 0.85f},          [FPS_TEXT] = {0.95f, 0.95f, 0.95f, 1},
    [FPS_DIM] = {0.68f, 0.80f, 1.00f, 1},    [FPS_LINE] = {0.55f, 0.55f, 0.55f, 0.6f}, [FPS_OK] = {0.20f, 0.85f, 0.35f, 1},
    [FPS_WARN] = {0.98f, 0.78f, 0.15f, 1},   [FPS_BAD] = {0.98f, 0.25f, 0.20f, 1},
};

static int env_int(const char *name, int dflt) {
    const char *e = getenv(name);
    return e && *e ? atoi(e) : dflt;
}

// NX_FPS_ALPHA=0..100: the panel's opacity in percent (default 55; the text and the graph stay opaque)
void fps_overlay_color(uint8_t color, float rgba[4]) {
    static int alpha = -1;
    if (alpha < 0) {
        int a = env_int("NX_FPS_ALPHA", 55);
        alpha = a < 0 ? 0 : a > 100 ? 100 : a;
    }
    memcpy(rgba, colors[color < FPS_NCOLOR ? color : FPS_TEXT], sizeof(float[4]));
    if (color == FPS_BG) rgba[3] = (float)alpha / 100.0f;
}

static atomic_int on = -1;  // (-1: NX_SHOW_FPS not read yet)
bool fps_overlay_on(void) {
    int v = atomic_load(&on);
    if (v < 0) {
        int want = env_int("NX_SHOW_FPS", 0) != 0;
        atomic_compare_exchange_strong(&on, &v, want);
        v = atomic_load(&on);
    }
    return v > 0;
}
void fps_overlay_toggle(void) {
    bool now = !fps_overlay_on();
    atomic_store(&on, now);
}

// ---- measuring: the time between presents, which is what the player sees
#define HIST 120          // graph: the last 2 s at 60 fps
#define WINDOW_NS 500000000ull  // the numbers: over the last half second
static float hist_ms[HIST];
static int hist_at;
static uint64_t prev_ns, win_start, win_frames;
static float win_max_ms;
static float shown_fps, shown_max_ms, shown_avg_ms, shown_p99_ms;

static void sampler_start(void);

void fps_overlay_frame(void) {
    uint64_t now = os_host_now_ns();
    if (prev_ns) {
        float ms = (float)(now - prev_ns) / 1e6f;
        hist_ms[hist_at] = ms;
        hist_at = (hist_at + 1) % HIST;
        if (ms > win_max_ms) win_max_ms = ms;
        win_frames++;
    } else {
        win_start = now;
    }
    prev_ns = now;
    if (now - win_start >= WINDOW_NS) {
        shown_fps = (float)((double)win_frames * 1e9 / (double)(now - win_start));
        shown_avg_ms = win_frames ? (float)((double)(now - win_start) / 1e6 / (double)win_frames) : 0;
        shown_max_ms = win_max_ms;
        win_start = now;
        win_frames = 0;
        win_max_ms = 0;
        // the slowest 1% of the graph's frames (with 120: the second slowest)
        float top[2] = {0, 0};
        for (int i = 0; i < HIST; i++) {
            float ms = hist_ms[i];
            if (ms > top[0]) top[1] = top[0], top[0] = ms;
            else if (ms > top[1]) top[1] = ms;
        }
        shown_p99_ms = top[1];
    }
    if (fps_overlay_on()) sampler_start();
}

static _Atomic uint32_t res_rw, res_rh, res_sw, res_sh;
void fps_overlay_res(uint32_t render_w, uint32_t render_h, uint32_t shown_w, uint32_t shown_h) {
    res_rw = render_w, res_rh = render_h, res_sw = shown_w, res_sh = shown_h;
}

// ---- this game's CPU, GPU and memory, once a second while the overlay is up (a thread: the OS counters can take
// milliseconds, which the frame graph would show as spikes)
static struct {
    volatile float cpu_pct, cores;  // (cpu_pct: of all cores, as Task Manager; cores: how many of them)
    volatile float gpu_pct;         // (< 0: unknown)
    volatile float ram_gb, vram_gb; // (< 0: unknown)
    volatile bool ready;
} m = {.gpu_pct = -1, .ram_gb = -1, .vram_gb = -1};

static void sampler_thread(void *arg) {
    (void)arg;
    os_thread_set_name("F11 overlay (fps_overlay.c)");
    uint64_t pt = 0, pproc = 0;
    int ncpu = os_cpu_count();
    for (bool first = true;; first = false) {
        if (!first) os_sleep_ns(1000000000ull);
        if (!fps_overlay_on()) {  // (off: counted again from the next sample)
            pt = 0;
            continue;
        }
        uint64_t t = os_host_now_ns(), busy, total, proc, rss, vram;
        bool have_cpu = os_cpu_times(&busy, &total, &proc);
        float gpu;
        if (os_gpu_process(&gpu, &vram)) m.gpu_pct = gpu, m.vram_gb = (float)((double)vram / (1 << 30));
        m.ram_gb = os_process_memory(&rss) ? (float)((double)rss / (1 << 30)) : -1;
        if (have_cpu && pt && t > pt) {
            m.cores = (float)((double)(proc - pproc) / (double)(t - pt));
            m.cpu_pct = ncpu > 0 ? 100.0f * m.cores / (float)ncpu : 0;
            m.ready = true;
        }
        if (have_cpu) pt = t, pproc = proc;
    }
}
static void sampler_start(void) {
    static atomic_flag started = ATOMIC_FLAG_INIT;
    if (!atomic_flag_test_and_set(&started)) os_thread_create(sampler_thread, NULL, 1 << 20);
}

// ---- layout: a 3x5 pixel font, each lit run of a row one rectangle (a shadow under it: readable over a bright game)
static const uint8_t *glyph(char ch) {
    static const uint8_t digits[10][5] = {
        {7, 5, 5, 5, 7}, {2, 6, 2, 2, 7}, {7, 1, 7, 4, 7}, {7, 1, 7, 1, 7}, {5, 5, 7, 1, 1},
        {7, 4, 7, 1, 7}, {7, 4, 7, 5, 7}, {7, 1, 1, 1, 1}, {7, 5, 7, 5, 7}, {7, 5, 7, 1, 7},
    };
    static const uint8_t letters[26][5] = {
        {7, 5, 7, 5, 5}, {6, 5, 6, 5, 6}, {7, 4, 4, 4, 7}, {6, 5, 5, 5, 6}, {7, 4, 6, 4, 7}, {7, 4, 7, 4, 4},  // A-F
        {7, 4, 5, 5, 7}, {5, 5, 7, 5, 5}, {7, 2, 2, 2, 7}, {1, 1, 1, 5, 7}, {5, 5, 6, 5, 5}, {4, 4, 4, 4, 7},  // G-L
        {5, 7, 7, 5, 5}, {5, 7, 7, 7, 5}, {7, 5, 5, 5, 7}, {7, 5, 7, 4, 4}, {7, 5, 5, 7, 1}, {6, 5, 6, 5, 5},  // M-R
        {7, 4, 7, 1, 7}, {7, 2, 2, 2, 2}, {5, 5, 5, 5, 7}, {5, 5, 5, 5, 2}, {5, 5, 7, 7, 5}, {5, 5, 2, 5, 5},  // S-X
        {5, 5, 2, 2, 2}, {7, 1, 2, 4, 7},                                                                      // Y-Z
    };
    static const uint8_t dot[5] = {0, 0, 0, 0, 2}, pct[5] = {5, 1, 2, 4, 5}, slash[5] = {1, 1, 2, 4, 4},
                         colon[5] = {0, 2, 0, 2, 0}, minus[5] = {0, 0, 7, 0, 0}, plus[5] = {0, 2, 7, 2, 0},
                         lpar[5] = {1, 2, 2, 2, 1}, rpar[5] = {4, 2, 2, 2, 4};
    if (ch >= '0' && ch <= '9') return digits[ch - '0'];
    if (ch >= 'A' && ch <= 'Z') return letters[ch - 'A'];
    if (ch >= 'a' && ch <= 'z') return letters[ch - 'a'];
    switch (ch) {
    case '.': return dot;
    case '%': return pct;
    case '/': return slash;
    case ':': return colon;
    case '-': return minus;
    case '+': return plus;
    case '(': return lpar;
    case ')': return rpar;
    default: return NULL;
    }
}

typedef struct { FpsRect *out; int n, max; } Out;
static void put(Out *o, int32_t x, int32_t y, int32_t w, int32_t h, uint8_t color) {
    if (o->n < o->max && w > 0 && h > 0) o->out[o->n++] = (FpsRect){x, y, w, h, color};
}
// a glyph row's lit run from column c0 to c1 (exclusive), with nothing lit next to it
static bool is_run(uint8_t bits, int c0, int c1) {
    for (int c = c0 - 1; c <= c1; c++) {
        bool lit = c >= 0 && c < 3 && bits >> (2 - c) & 1;
        if (lit != (c >= c0 && c < c1)) return false;
    }
    return true;
}
static int text_w(int s, const char *str) { return (int)strlen(str) * 4 * s; }
// str at (x, y), its shadow first; returns where the next text goes
static int32_t text(Out *o, int32_t x, int32_t y, int s, const char *str, uint8_t color) {
    int sh = s / 2 < 1 ? 1 : s / 2;
    for (int pass = 0; pass < 2; pass++) {
        int32_t cx = x;
        for (const char *p = str; *p; p++, cx += 4 * s) {
            const uint8_t *g = glyph(*p);
            if (!g) continue;
            for (int row = 0; row < 5; row++)
                for (int col = 0; col < 3;) {
                    if (!(g[row] >> (2 - col) & 1)) { col++; continue; }
                    int run = col;
                    while (run < 3 && g[row] >> (2 - run) & 1) run++;
                    if (!(row && is_run(g[row - 1], col, run))) {  // (the same run in the rows below: one taller rectangle)
                        int rows = 1;
                        while (row + rows < 5 && is_run(g[row + rows], col, run)) rows++;
                        if (pass) put(o, cx + col * s, y + row * s, (run - col) * s, rows * s, color);
                        else put(o, cx + col * s + sh, y + row * s + sh, (run - col) * s, rows * s, FPS_SHADOW);
                    }
                    col = run;
                }
        }
    }
    return x + text_w(s, str);
}
// (green: a 60 fps frame with vsync jitter; yellow: up to a 30 fps one; red: longer)
static uint8_t ms_color(float ms) { return ms <= 20.0f ? FPS_OK : ms <= 34.0f ? FPS_WARN : FPS_BAD; }
static uint8_t pct_color(float pct) { return pct < 70 ? FPS_TEXT : pct < 90 ? FPS_WARN : FPS_BAD; }

// NX_FPS_CORNER=tl|tr|bl|br: the window corner it sits in (default top left). A game whose HUD has something there sets
// another in its game.toml - BotW's hearts and equipment are top left, its top right is empty: tr.
static int corner(void) {
    static int c = -1;
    if (c < 0) {
        const char *e = getenv("NX_FPS_CORNER");
        c = !e ? 0 : !strcmp(e, "tr") ? 1 : !strcmp(e, "bl") ? 2 : !strcmp(e, "br") ? 3 : 0;
    }
    return c;  // (bit 0: right, bit 1: bottom)
}
// NX_FPS_DETAIL=0: frame rate, frame times, resolution and the graph only; 1 (default): this game's CPU, GPU, RAM and VRAM too
static bool detail(void) {
    static int d = -1;
    if (d < 0) d = env_int("NX_FPS_DETAIL", 1) != 0;
    return d;
}

// one line of the panel: up to 4 parts, each its own colour
typedef struct { char s[4][40]; uint8_t c[4]; int n; } Line;
static Line *add_line(Line *l, int *nl) {
    Line *x = &l[(*nl)++];
    x->n = 0;
    return x;
}
static void part(Line *l, uint8_t color, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static void part(Line *l, uint8_t color, const char *fmt, ...) {
    if (l->n >= 4) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(l->s[l->n], sizeof l->s[0], fmt, ap);
    va_end(ap);
    l->c[l->n++] = color;
}

int fps_overlay_rects(uint32_t w, uint32_t h, FpsRect *out, int max) {
    Out o = {out, 0, max};
    int s = (int)(h / 360);
    s = s < 2 ? 2 : s > 6 ? 6 : s;
    int bw = s * 2 / 3 < 1 ? 1 : s * 2 / 3;  // graph bar width
    int pad = 3 * s, line = 7 * s, gh = 20 * s, gw = HIST * bw, gap = 2 * s;
    Line top[4], bot[4];
    int nt = 0, nb = 0;
    Line *l = add_line(top, &nt);
    part(l, shown_fps >= 57 ? FPS_TEXT : shown_fps >= 29 ? FPS_WARN : FPS_BAD, "%.1f FPS ", shown_fps);
    part(l, FPS_DIM, "%.1f MS", shown_avg_ms);
    l = add_line(top, &nt);
    part(l, FPS_DIM, "MAX ");
    part(l, ms_color(shown_max_ms) == FPS_OK ? FPS_TEXT : ms_color(shown_max_ms), "%.1f ", shown_max_ms);
    part(l, FPS_DIM, "1%% ");
    part(l, ms_color(shown_p99_ms) == FPS_OK ? FPS_TEXT : ms_color(shown_p99_ms), "%.1f MS", shown_p99_ms);
    if (res_rw) {
        l = add_line(top, &nt);
        part(l, FPS_DIM, "RES ");
        part(l, FPS_TEXT, "%uX%u", (unsigned)res_rw, (unsigned)res_rh);  // (what the game renders at)
        l = add_line(top, &nt);
        part(l, FPS_DIM, "WIN ");
        part(l, FPS_TEXT, "%uX%u", (unsigned)res_sw, (unsigned)res_sh);  // (its place in the window)
    }
    if (detail() && m.ready) {
        l = add_line(bot, &nb);
        part(l, FPS_DIM, "CPU ");
        part(l, pct_color(m.cpu_pct), "%.0f%% ", m.cpu_pct);
        part(l, FPS_DIM, "(%.1f CORES)", m.cores);
        if (m.gpu_pct >= 0) {
            l = add_line(bot, &nb);
            part(l, FPS_DIM, "GPU ");
            part(l, pct_color(m.gpu_pct), "%.0f%%", m.gpu_pct);
        }
        if (m.ram_gb >= 0) {
            l = add_line(bot, &nb);
            part(l, FPS_DIM, "RAM ");
            part(l, FPS_TEXT, "%.2f GB", m.ram_gb);
        }
        if (m.vram_gb >= 0) {
            l = add_line(bot, &nb);
            part(l, FPS_DIM, "VRAM ");
            part(l, FPS_TEXT, "%.2f GB", m.vram_gb);
        }
    }
    // the panel: as wide as the graph or the widest line
    int tw = gw;
    for (int i = 0; i < nt + nb; i++) {
        Line *x = i < nt ? &top[i] : &bot[i - nt];
        int lw = 0;
        for (int k = 0; k < x->n; k++) lw += text_w(s, x->s[k]);
        if (lw - s > tw) tw = lw - s;
    }
    int pw = tw + 2 * pad, ph = pad + nt * line + gh + (nb ? gap + nb * line - 2 * s : 0) + pad, mg = 4 * s, c = corner();
    int x0 = c & 1 ? (int)w - pw - mg : mg, y0 = c & 2 ? (int)h - ph - mg : mg;
    if (x0 < 0 || y0 < 0 || (uint32_t)(x0 + pw) > w || (uint32_t)(y0 + ph) > h) return 0;
    put(&o, x0, y0, pw, ph, FPS_BG);
    // graph: 0 at the bottom, 50 ms at the top; lines at 60 and 30 fps
    int gx = x0 + pad, gy = y0 + pad + nt * line, gb = gy + gh;
    const float top_ms = 50.0f;
    for (int i = 0; i < HIST; i++) {
        float ms = hist_ms[(hist_at + i) % HIST];  // oldest first
        if (ms <= 0) continue;
        int bh = (int)(gh * (ms < top_ms ? ms : top_ms) / top_ms);
        put(&o, gx + i * bw, gb - (bh < 1 ? 1 : bh), bw, bh < 1 ? 1 : bh, ms_color(ms));
    }
    put(&o, gx, gb - (int)(gh * 16.7f / top_ms), gw, 1, FPS_LINE);  // (over the bars: blended, they show through)
    put(&o, gx, gb - (int)(gh * 33.3f / top_ms), gw, 1, FPS_LINE);
    for (int i = 0; i < nt + nb; i++) {
        Line *x = i < nt ? &top[i] : &bot[i - nt];
        int32_t tx = x0 + pad, ty = i < nt ? y0 + pad + i * line : gb + gap + (i - nt) * line;
        for (int k = 0; k < x->n; k++) tx = text(&o, tx, ty, s, x->s[k], x->c[k]);
    }
    return o.n;
}
