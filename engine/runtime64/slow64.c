// Slow stretches (every game): a thread compares the frame rate every half second with the usual one of the last
// ~20 s; a stretch well under it (under 75%), or a frame over 150 ms, is logged when it ends (a long one every 10 s:
// "[slow]") with what
// else happened in it, the likely causes first, and appended to <rundir>/slow.txt for `nx.py run`'s summary:
//   - the machine: other processes' CPU (the busiest ones by name), the GPU's utilization and this game's share
//     (NVML), free memory;
//   - this process: shader / pipeline builds, texture uploads, file reads (loading);
//   - the wait ledger (waits64.h): whether the game waited for the translation or the GPU, the translation for the
//     GPU or its recorder, the game's threads for a core - or nobody waited (the game's own threads were the slow part).
#include <stdio.h>
#include <string.h>

#include "rt64.h"
#include "waits64.h"

static _Atomic uint64_t s_frames, s_last_ns, s_max_gap;
static void slow_thread(void *arg);

void slow_frame(void) {  // (each presented frame)
    uint64_t now = os_host_now_ns(), last = atomic_exchange(&s_last_ns, now);
    if (last) {
        uint64_t gap = now - last, m = atomic_load(&s_max_gap);
        while (gap > m && !atomic_compare_exchange_weak(&s_max_gap, &m, gap)) {}
    }
    atomic_fetch_add(&s_frames, 1);
    static atomic_flag started = ATOMIC_FLAG_INIT;
    if (!atomic_flag_test_and_set(&started)) os_thread_create(slow_thread, NULL, 1 << 20);
}

typedef struct {
    uint64_t t, frames, wait[NXW_COUNT], ev[NXE_COUNT], read_bytes, sys_busy, sys_total, proc, faults;
} Sample;

static void sample(Sample *s) {
    s->t = os_host_now_ns();
    s->frames = atomic_load(&s_frames);
    for (int i = 0; i < NXW_COUNT; i++) s->wait[i] = atomic_load(&nx_wait_ns[i]);
    for (int i = 0; i < NXE_COUNT; i++) s->ev[i] = atomic_load(&nx_event[i]);
    s->read_bytes = atomic_load(&nx_file_read_bytes);
    if (!os_cpu_times(&s->sys_busy, &s->sys_total, &s->proc)) s->sys_busy = s->sys_total = s->proc = 0;
    uint64_t avail;
    if (!os_memory(&avail, &s->faults)) s->faults = 0;
}

// Processes' CPU time, sampled every second: the busiest others over a stretch
#define NPROC 1024
typedef struct { OsProcCpu p[NPROC]; int n; } Procs;
static Procs procs_a, procs_b, *procs_now = &procs_a;
static Procs procs_start;  // (the last sample before the stretch began)
static bool have_start;

static uint64_t proc_cpu_of(const Procs *ps, uint32_t pid) {
    for (int i = 0; i < ps->n; i++) if (ps->p[i].pid == pid) return ps->p[i].cpu_ns;
    return ~0ull;
}

typedef struct {  // a stretch: the windows of it summed
    Sample a, b;            // its first sample, its last
    uint64_t max_gap, gpu_sum, gpu_ours_sum, gpu_n, gpu_ours_n, avail_min;
    double usual, at_s;     // (at_s: when it began, seconds into the run)
} Stretch;

static uint64_t procs_t0, procs_t1;  // (when procs_start and procs_now were taken)
static FILE *slow_file;
static int slow_count;

static void report(const Stretch *x) {
    const Sample *a = &x->a, *b = &x->b;
    double dt = (double)(b->t - a->t) / 1e9, frames = (double)(b->frames - a->frames);
    double fps = dt > 0 ? frames / dt : 0, per = frames > 0 ? frames : 1;  // (per frame; a stall with no frame: as one)
    int ncpu = os_cpu_count();
    char why[1024] = "", more[1024] = "";
    size_t n = 0, m = 0;
#define WHY(...) (n += (size_t)snprintf(why + n, sizeof why - n, "%s", n ? "; " : ""), \
                  n += (size_t)snprintf(why + n, sizeof why - n, __VA_ARGS__))
    // the machine
    double total = (double)(b->sys_total - a->sys_total), busy = (double)(b->sys_busy - a->sys_busy);
    double ours = (double)(b->proc - a->proc), others = busy - ours;  // (ns of CPU, all cores)
    if (total > 0 && dt > 0) {
        double others_cores = others / 1e9 / dt;
        if (others_cores >= 1.5 || others / total > 0.25) {
            char top[256] = "";
            size_t tn = 0;
            if (have_start) {  // (the busiest other processes over the stretch, by the per-second samples)
                struct { const char *name; double cores; } best[4] = {{0}};
                uint32_t self = os_pid();
                double dt_p = (double)(procs_t1 - procs_t0) / 1e9;
                for (int i = 0; i < procs_now->n; i++) {
                    const OsProcCpu *p = &procs_now->p[i];
                    uint64_t c0 = proc_cpu_of(&procs_start, p->pid);
                    if (c0 == ~0ull || p->cpu_ns < c0 || p->pid == self || dt_p <= 0) continue;
                    double cores = (double)(p->cpu_ns - c0) / 1e9 / dt_p;
                    for (int k = 0; k < 4; k++)
                        if (cores > best[k].cores) {
                            for (int q = 3; q > k; q--) best[q] = best[q - 1];
                            best[k].name = p->name, best[k].cores = cores;
                            break;
                        }
                }
                for (int k = 0; k < 4 && best[k].name && best[k].cores >= 0.1; k++)
                    tn += (size_t)snprintf(top + tn, sizeof top - tn, "%s%s %.0f%%", k ? ", " : " (", best[k].name, best[k].cores * 100);
                if (tn) snprintf(top + tn, sizeof top - tn, ")");
            }
            WHY("other processes used %.1f of %d cores%s", others_cores, ncpu, top);
        }
    }
    if (x->gpu_n) {
        double g = (double)x->gpu_sum / (double)x->gpu_n;
        double go = x->gpu_ours_n ? (double)x->gpu_ours_sum / (double)x->gpu_ours_n : -1;
        if (go >= 0 && g >= 70 && g - go >= 25) WHY("the GPU %.0f%% busy, this game %.0f%%: others use it", g, go);
        else if (g >= 95) WHY("the GPU %.0f%% busy", g);
        m += (size_t)snprintf(more + m, sizeof more - m, " | GPU %.0f%%%s", g, go >= 0 ? "" : "");
        if (go >= 0) m += (size_t)snprintf(more + m, sizeof more - m, " (this game %.0f%%)", go);
    }
    if (x->avail_min && x->avail_min < (1ull << 30)) WHY("free memory down to %.0f MB", x->avail_min / 1048576.0);
    // this process's own events
    double comp_ms = (double)(b->ev[NXE_COMPILE_NS] - a->ev[NXE_COMPILE_NS]) / 1e6;
    if (comp_ms >= 20) WHY("%llu shader / pipeline builds (%.0f ms)", (unsigned long long)(b->ev[NXE_COMPILES] - a->ev[NXE_COMPILES]), comp_ms);
    double rd = (double)(b->read_bytes - a->read_bytes) / 1048576.0;
    if (rd >= 8 || (dt > 0 && rd / dt >= 20)) WHY("loading: %.0f MB read (%.0f ms in reads)", rd, (b->wait[NXW_FILE_READ] - a->wait[NXW_FILE_READ]) / 1e6);
    double up = (double)(b->ev[NXE_TEX_UPLOAD_BYTES] - a->ev[NXE_TEX_UPLOAD_BYTES]) / 1048576.0;
    if (up >= 32) WHY("texture uploads %.0f MB", up);
    // the waits, per frame
    double w[NXW_COUNT];
    for (int i = 0; i < NXW_COUNT; i++) w[i] = (double)(b->wait[i] - a->wait[i]) / 1e6 / per;
    double frame_ms = fps > 0 ? 1000 / fps : dt * 1000;
    if (w[NXW_GAME_FENCE_XLATE] >= 3) WHY("the game waited for the translation %.1f ms/frame", w[NXW_GAME_FENCE_XLATE]);
    if (w[NXW_GAME_FENCE_GPU] >= 3) WHY("the game waited for the GPU %.1f ms/frame", w[NXW_GAME_FENCE_GPU]);
    if (w[NXW_GAME_THROTTLE] >= 3) WHY("the game waited for the last frame's present %.1f ms/frame", w[NXW_GAME_THROTTLE]);
    if (w[NXW_GAME_FINISH] >= 3) WHY("the game waited for everything queued (Finish) %.1f ms/frame", w[NXW_GAME_FINISH]);
    if (w[NXW_BACKEND_GPU] >= 3) WHY("the translation waited for the GPU %.1f ms/frame", w[NXW_BACKEND_GPU]);
    if (w[NXW_BACKEND_RECORDER] >= 3) WHY("the translation waited for its recorder %.1f ms/frame", w[NXW_BACKEND_RECORDER]);
    if (w[NXW_CORE_MAIN] >= 2) WHY("the render thread waited for a core %.1f ms/frame", w[NXW_CORE_MAIN]);
    if (w[NXW_CORE] >= frame_ms) WHY("the game's threads waited for cores %.0f ms/frame", w[NXW_CORE]);
    if (!n) {
        if (w[NXW_BACKEND_IDLE] >= frame_ms * 0.3) WHY("nobody waited on the host side: the game's own threads (the translation idle %.0f%% of the time)",
                                                       100 * w[NXW_BACKEND_IDLE] / frame_ms);
        else WHY("no clear cause: translation busy (idle %.1f ms/frame)", w[NXW_BACKEND_IDLE]);
    }
    char line[2600];
    snprintf(line, sizeof line, "[slow] %.1f s for %.1f s: %.1f fps (usual %.1f), longest frame %.0f ms | likely: %s%s | waits ms/frame: "
             "game fence/translation %.1f fence/GPU %.1f throttle %.1f; translation idle %.1f recorder %.1f GPU %.1f; core waits %.1f\n",
             x->at_s, dt, fps, x->usual, x->max_gap / 1e6, why, more, w[NXW_GAME_FENCE_XLATE], w[NXW_GAME_FENCE_GPU],
             w[NXW_GAME_THROTTLE], w[NXW_BACKEND_IDLE], w[NXW_BACKEND_RECORDER], w[NXW_BACKEND_GPU], w[NXW_CORE]);
    LOG("%s", line);
    if (!slow_file) slow_file = fopen("slow.txt", "w");
    if (slow_file) { fputs(line, slow_file); fflush(slow_file); }
    slow_count++;
}

static void slow_thread(void *arg) {
    (void)arg;
    os_thread_set_name("slow stretches (slow64.c)");
    static double usual_ring[40];
    int nusual = 0, at = 0;
    Sample prev;
    sample(&prev);
    uint64_t t0 = prev.t, last_procs = 0;
    Stretch x;
    bool in = false;
    for (;;) {
        os_sleep_ns(500000000ull);
        Sample cur;
        sample(&cur);
        if (cur.t - last_procs >= 1000000000ull) {  // (processes: every second, two snapshots kept)
            Procs *next = procs_now == &procs_a ? &procs_b : &procs_a;
            next->n = os_processes_cpu(next->p, NPROC);
            procs_now = next;
            procs_t1 = last_procs = cur.t;
        }
        double dt = (double)(cur.t - prev.t) / 1e9, fps = dt > 0 ? (double)(cur.frames - prev.frames) / dt : 0;
        uint64_t gap = atomic_exchange(&s_max_gap, 0);
        if (cur.frames == prev.frames && atomic_load(&s_last_ns)) gap = cur.t - atomic_load(&s_last_ns);  // (no frame at all)
        {   // no frame for 10 s: every guest thread's state, once per such stop (what the game waits for: kernel64.c)
            static bool dumped;
            if (cur.frames != prev.frames) dumped = false;
            else if (!dumped && cur.frames && gap > 10000000000ull) {
                dumped = true;
                LOG("[slow] no frame for %.0f s: every guest thread follows\n", gap / 1e9);
                kernel_dump_threads();
            }
        }
        double usual = 0;
        if (nusual >= 6) {  // (the median of the recent ordinary windows)
            double v[40];
            int k = nusual < 40 ? nusual : 40;
            memcpy(v, usual_ring, sizeof v);
            for (int i = 1; i < k; i++) for (int j = i; j > 0 && v[j] < v[j - 1]; j--) { double t = v[j]; v[j] = v[j - 1]; v[j - 1] = t; }
            usual = v[k / 2];
        }
        bool started = cur.t - t0 > 5000000000ull && cur.frames > 30;  // (past the first frames: boot)
        bool slow = started && ((usual >= 20 && fps < 0.75 * usual) || gap > 150000000ull);
        int gpu = -1, gpu_ours = -1;
        uint64_t avail = 0, faults;
        if (slow || in) { os_gpu_busy(&gpu, &gpu_ours); os_memory(&avail, &faults); }
        if (slow) {
            if (!in) {
                memset(&x, 0, sizeof x);
                x.a = prev;
                x.usual = usual;
                x.at_s = (double)(prev.t - t0) / 1e9;
                procs_start = *procs_now;  // (the last sample before it: the busiest others are measured from there)
                procs_t0 = procs_t1;
                have_start = procs_start.n > 0;
                in = true;
            }
            x.b = cur;
            if (gap > x.max_gap) x.max_gap = gap;
            if (gpu >= 0) x.gpu_sum += (uint64_t)gpu, x.gpu_n++;
            if (gpu_ours >= 0) x.gpu_ours_sum += (uint64_t)gpu_ours, x.gpu_ours_n++;
            if (avail && (!x.avail_min || avail < x.avail_min)) x.avail_min = avail;
            if (cur.t - x.a.t >= 10000000000ull) {  // (a long one: reported every 10 s, so its causes over time show)
                report(&x);
                double u = x.usual;
                memset(&x, 0, sizeof x);
                x.a = cur;
                x.usual = u;
                x.at_s = (double)(cur.t - t0) / 1e9;
                procs_start = *procs_now;
                procs_t0 = procs_t1;
                have_start = procs_start.n > 0;
            }
        } else {
            if (in) { report(&x); in = false; }
            if (started && fps > 0) { usual_ring[at] = fps; at = (at + 1) % 40; if (nusual < 40) nusual++; }
        }
        prev = cur;
    }
}
