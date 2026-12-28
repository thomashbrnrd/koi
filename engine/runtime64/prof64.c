// Sampling CPU profiler (Windows): where the game's CPU time goes, per guest function, for tools/hle/hlekit.py
// (inventory / status --profile) and for picking what to make native.
//
// Started by `nx.py run|play --prof [seconds] [--prof-start s]`, which sets the three variables below (and prints the
// hottest guest functions by name): do not set them by hand. Windows only; the exe's PDB (linked with /debug) names the
// guest functions.
//
//   NX_PROF=<seconds>        profile this long (default when set to 1: 30), starting after
//   NX_PROF_START=<seconds>  this delay (default 10: past boot and loading); "bench": once a frame replay's
//                                  benchmark starts (nx.py frame --bench --prof; capture.c g_prof_go)
//   NX_PROF_OUT=<path>       guest functions, 'hexaddr weight' lines (default prof.txt; the details next to it
//                                  in <path>.host.txt)
//
// A sampler thread wakes about every millisecond, suspends each other thread of the process in turn, reads its
// registers and walks its stack (the unwind tables, .pdata), and resumes it; the weight of a sample is the CPU
// cycles the thread used since its previous one (QueryThreadCycleTime), so a thread blocked in a wait weighs
// nothing. After the window, DbgHelp names the addresses from the PDB: a sample counts for the innermost generated
// function on its stack (f_<guest address>: time in HLE code, svc calls and runtime helpers it called counts for
// it), and for its innermost host function (the .host.txt report: runtime hot spots and threads).
//
// A sample that finds its thread blocked (innermost in a wait syscall: blocked()) is where the thread is now, not
// where its cycles went: it worked since the last pass and then went to sleep. Credited to that stack, every worker
// thread's jobs counted for the wait it sleeps in between them (BotW: nn::os's condition variable Wait got 18% of all
// CPU, ZwWaitForAlertByThreadId 40%, also on host-only threads). So such a sample counts for the thread's sample of
// the pass just before, when it was running then (it was working there 1 ms earlier and has since blocked: the work
// most likely continued from there), and otherwise for "(between waits)": it woke, worked and slept again between two
// passes, and nothing says where - its own line in .host.txt and the thread reports, not in the guest functions. The
// waits themselves are still in each thread report's "OS waits" list.
// Starts itself (a constructor): nothing else in the runtime calls it.
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <dbghelp.h>  // (types only: dbghelp.dll is loaded at report time)
#include <intrin.h>
#include <mmsystem.h>
#include <tlhelp32.h>

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { MAX_FRAMES = 96, MAX_THREADS = 256 };  // (32: driver and runtime stacks are deep)

typedef struct {
    uint64_t pc[MAX_FRAMES];
    uint64_t weight;  // CPU cycles
    uint32_t tid;
    uint32_t round;  // the sampler's pass (consecutive passes are about 1 ms apart)
    uint8_t n;
} Sample;

static Sample *g_samples;
static size_t g_nsamples, g_cap;
static uint32_t g_round;

typedef struct {
    DWORD tid;
    HANDLE h;
    uint64_t cycles;
    uint64_t total;
    char name[64];
} Thr;
static Thr g_thr[MAX_THREADS];
static int g_nthr;
static double g_core_cycles;  // (the cycles one core has in the sampled window: a thread's share of them is how busy it was)

static void refresh_threads(void) {
    DWORD self = GetCurrentThreadId(), pid = GetCurrentProcessId();
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) return;
    THREADENTRY32 te = {.dwSize = sizeof te};
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
        if (te.th32OwnerProcessID != pid || te.th32ThreadID == self) continue;
        int known = 0;
        for (int i = 0; i < g_nthr; i++) known |= g_thr[i].tid == te.th32ThreadID;
        if (known || g_nthr >= MAX_THREADS) continue;
        HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE,
                              te.th32ThreadID);
        if (!h) continue;
        Thr *t = &g_thr[g_nthr++];
        t->tid = te.th32ThreadID;
        t->h = h;
        QueryThreadCycleTime(h, &t->cycles);
        t->name[0] = 0;
        PWSTR desc = NULL;  // (thread names, where the runtime set them)
        if (SUCCEEDED(GetThreadDescription(h, &desc)) && desc) {
            WideCharToMultiByte(CP_UTF8, 0, desc, -1, t->name, sizeof t->name, NULL, NULL);
            LocalFree(desc);
        }
    }
    CloseHandle(snap);
}

static void sample_thread(Thr *t) {
    uint64_t cyc;
    if (!QueryThreadCycleTime(t->h, &cyc)) return;
    uint64_t d = cyc - t->cycles;
    t->cycles = cyc;
    if (!d || g_nsamples >= g_cap) return;  // (idle since the last sample)
    t->total += d;
    if (SuspendThread(t->h) == (DWORD)-1) return;
    CONTEXT ctx = {.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER};
    Sample *s = &g_samples[g_nsamples];
    s->n = 0;
    if (GetThreadContext(t->h, &ctx)) {
        // (only stack reads and the unwind tables while it is stopped: no allocation, no locks it may hold)
        for (int i = 0; i < MAX_FRAMES && ctx.Rip; i++) {
            s->pc[s->n++] = ctx.Rip;
            DWORD64 base;
            PRUNTIME_FUNCTION fe = RtlLookupFunctionEntry(ctx.Rip, &base, NULL);
            if (!fe) {  // a leaf without unwind data: the return address is on top of the stack
                ctx.Rip = *(DWORD64 *)ctx.Rsp;
                ctx.Rsp += 8;
                continue;
            }
            PVOID hd;
            DWORD64 est;
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, ctx.Rip, fe, &ctx, &hd, &est, NULL);
        }
    }
    ResumeThread(t->h);
    if (s->n) {
        s->weight = d;
        s->tid = t->tid;
        s->round = g_round;
        g_nsamples++;
    }
}

// ------------------------------------------------------------------ report

typedef BOOL(WINAPI *SymInitialize_t)(HANDLE, PCSTR, BOOL);
typedef BOOL(WINAPI *SymFromAddr_t)(HANDLE, DWORD64, PDWORD64, void *);
typedef DWORD(WINAPI *SymSetOptions_t)(DWORD);

typedef struct {
    uint64_t pc;
    int32_t name;  // index into g_names, -1: unnamed
} PcName;
static PcName *g_pcs;
static size_t g_npcs, g_pcs_cap;
static char **g_names;
static size_t g_nnames;

static int cmp_u64(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}

static int32_t name_of(uint64_t pc) {
    size_t lo = 0, hi = g_npcs;
    while (lo < hi) {
        size_t m = (lo + hi) / 2;
        if (g_pcs[m].pc < pc) lo = m + 1;
        else hi = m;
    }
    return lo < g_npcs && g_pcs[lo].pc == pc ? g_pcs[lo].name : -1;
}

typedef struct {
    char *key;
    uint64_t w;
} Agg;

static int cmp_agg(const void *a, const void *b) {
    uint64_t x = ((const Agg *)a)->w, y = ((const Agg *)b)->w;
    return x < y ? 1 : x > y ? -1 : 0;
}

static void agg_add(Agg **a, size_t *n, size_t *cap, const char *key, uint64_t w) {
    for (size_t i = 0; i < *n; i++)  // (a few thousand keys: linear is fine at report time)
        if (!strcmp((*a)[i].key, key)) { (*a)[i].w += w; return; }
    if (*n == *cap) {
        *cap = *cap ? *cap * 2 : 1024;
        *a = realloc(*a, *cap * sizeof **a);
    }
    (*a)[(*n)++] = (Agg){strdup(key), w};
}

// A thread sampled in one of these is asleep (ntdll / win32u exports: SymFromAddr names a stub by either alias).
static int blocked(const char *leaf) {
    static const char *const waits[] = {
        "WaitForAlertByThreadId", "WaitForSingleObject", "WaitForMultipleObjects", "WaitForMultipleObjects32",
        "SignalAndWaitForSingleObject", "DelayExecution", "WaitForKeyedEvent", "RemoveIoCompletion",
        "RemoveIoCompletionEx", "WaitForWorkViaWorkerFactory", "UserMsgWaitForMultipleObjectsEx", "UserGetMessage",
        "UserWaitMessage", "GdiDdDDIWaitForSynchronizationObjectFromCpu",
    };
    if (!leaf || (strncmp(leaf, "Nt", 2) && strncmp(leaf, "Zw", 2))) return 0;
    for (size_t i = 0; i < sizeof waits / sizeof *waits; i++)
        if (!strcmp(leaf + 2, waits[i])) return 1;
    return 0;
}

static const Sample *g_between = (const Sample *)&g_between;  // (stack_of: "(between waits)")

// The stack a sample's cycles count for (the header comment): its own, its thread's running sample of the pass
// before, or g_between.
static const Sample **credit_stacks(size_t *n_moved, uint64_t *w_moved, uint64_t *w_between) {
    const Sample **st = malloc((g_nsamples ? g_nsamples : 1) * sizeof *st);
    struct { uint32_t tid; size_t last; } *th = calloc(MAX_THREADS + 1, sizeof *th);  // (each thread's latest sample)
    int nth = 0;
    *n_moved = 0, *w_moved = 0, *w_between = 0;
    for (size_t i = 0; i < g_nsamples; i++) {  // (in sampling order)
        const Sample *s = &g_samples[i];
        int k = 0;
        while (k < nth && th[k].tid != s->tid) k++;
        if (k == nth && nth <= MAX_THREADS) th[nth++].tid = s->tid, th[k].last = (size_t)-1;
        size_t prev = k < nth ? th[k].last : (size_t)-1;
        int32_t leaf = name_of(s->pc[0]);
        st[i] = s;
        if (blocked(leaf >= 0 ? g_names[leaf] : NULL)) {
            const Sample *p = prev != (size_t)-1 ? &g_samples[prev] : NULL;
            int32_t pl = p ? name_of(p->pc[0]) : -1;
            if (p && p->round + 1 == s->round && !blocked(pl >= 0 ? g_names[pl] : NULL)) {
                st[i] = p;
                (*n_moved)++, *w_moved += s->weight;
            } else {
                st[i] = g_between;
                *w_between += s->weight;
            }
        }
        if (k < nth) th[k].last = i;
    }
    free(th);
    return st;
}

static int is_guest_fn(const char *nm) {
    return nm && (nm[0] == 'f' || nm[0] == 'g') && nm[1] == '_' && strspn(nm + 2, "0123456789abcdef") >= 6;
}

static void report(const char *out) {
    HMODULE dh = LoadLibraryA("dbghelp.dll");
    SymInitialize_t sym_init = dh ? (SymInitialize_t)(void *)GetProcAddress(dh, "SymInitialize") : NULL;
    SymFromAddr_t sym_from = dh ? (SymFromAddr_t)(void *)GetProcAddress(dh, "SymFromAddr") : NULL;
    SymSetOptions_t sym_opt = dh ? (SymSetOptions_t)(void *)GetProcAddress(dh, "SymSetOptions") : NULL;
    if (!sym_init || !sym_from) { fprintf(stderr, "[prof] no dbghelp: no report\n"); return; }
    HANDLE proc = GetCurrentProcess();
    if (sym_opt) sym_opt(0x00000002 /*UNDNAME*/ | 0x00000004 /*DEFERRED_LOADS*/);
    fprintf(stderr, "[prof] %zu samples; reading symbols\n", g_nsamples);
    sym_init(proc, NULL, TRUE);

    // every distinct address once
    uint64_t *all = malloc(g_nsamples * MAX_FRAMES * sizeof *all);
    size_t na = 0;
    for (size_t i = 0; i < g_nsamples; i++)
        for (int k = 0; k < g_samples[i].n; k++) all[na++] = g_samples[i].pc[k];
    qsort(all, na, sizeof *all, cmp_u64);
    g_pcs_cap = na ? na : 1;
    g_pcs = malloc(g_pcs_cap * sizeof *g_pcs);
    g_names = malloc(g_pcs_cap * sizeof *g_names);
    struct { SYMBOL_INFO si; char name[512]; } sb;
    for (size_t i = 0; i < na; i++) {
        if (i && all[i] == all[i - 1]) continue;
        memset(&sb.si, 0, sizeof sb.si);
        sb.si.SizeOfStruct = sizeof(SYMBOL_INFO);
        sb.si.MaxNameLen = sizeof sb.name;
        DWORD64 disp = 0;
        int32_t id = -1;
        if (sym_from(proc, all[i], &disp, &sb.si)) {
            g_names[g_nnames] = strdup(sb.si.Name);
            id = (int32_t)g_nnames++;
        }
        g_pcs[g_npcs++] = (PcName){all[i], id};
    }
    free(all);

    size_t n_moved;
    uint64_t w_moved, w_between;
    const Sample **cred = credit_stacks(&n_moved, &w_moved, &w_between);

    Agg *guest = NULL, *host = NULL, *thr = NULL;
    size_t ng = 0, cg = 0, nh = 0, ch = 0, nt = 0, ct = 0;
    uint64_t total = 0, unattributed = 0;
    for (size_t i = 0; i < g_nsamples; i++) {
        Sample *s = &g_samples[i];
        const Sample *c = cred[i];  // (whose stack: the header comment)
        total += s->weight;
        if (c == g_between) {
            agg_add(&host, &nh, &ch, "(between waits)", s->weight);
            unattributed += s->weight;
            goto thread;
        }
        int32_t leaf = name_of(c->pc[0]);
        agg_add(&host, &nh, &ch, leaf >= 0 ? g_names[leaf] : "?", s->weight);
        const char *gf = NULL;
        for (int k = 0; k < c->n && !gf; k++) {
            int32_t id = name_of(c->pc[k]);
            if (id >= 0 && is_guest_fn(g_names[id])) gf = g_names[id] + 2;
        }
        if (gf) {
            char key[32];
            snprintf(key, sizeof key, "%.*s", (int)strspn(gf, "0123456789abcdef"), gf);
            agg_add(&guest, &ng, &cg, key, s->weight);
        } else {
            unattributed += s->weight;
        }
    thread:;
        const char *tn = "?";
        for (int t = 0; t < g_nthr; t++)
            if (g_thr[t].tid == s->tid) tn = g_thr[t].name[0] ? g_thr[t].name : "(unnamed)";
        char tk[96];
        snprintf(tk, sizeof tk, "%u %s", s->tid, tn);
        agg_add(&thr, &nt, &ct, tk, s->weight);
    }
    qsort(guest, ng, sizeof *guest, cmp_agg);
    qsort(host, nh, sizeof *host, cmp_agg);
    qsort(thr, nt, sizeof *thr, cmp_agg);
    FILE *f = fopen(out, "w");
    if (f) {
        fprintf(f, "# guest functions by CPU cycles (runtime64/prof64.c): hexaddr weight(%% of all sampled CPU)\n");
        for (size_t i = 0; i < ng; i++) fprintf(f, "%s %.4f\n", guest[i].key, guest[i].w * 100.0 / total);
        fclose(f);
    }
    char hp[1024];
    snprintf(hp, sizeof hp, "%s.host.txt", out);
    f = fopen(hp, "w");
    if (f) {
        fprintf(f, "%zu samples; %.1f%% of the CPU time in no guest function (render, audio, runtime threads)\n",
                g_nsamples, unattributed * 100.0 / total);
        fprintf(f, "found blocked in a wait: %.1f%% of the CPU time credited to the pass before (%zu samples), %.1f%% (between waits)\n\n",
                w_moved * 100.0 / total, n_moved, w_between * 100.0 / total);
        fprintf(f, "threads: share of the sampled CPU, how busy (of one core), id and name (guest threads: kernel64.c)\n");
        for (size_t i = 0; i < nt; i++)
            fprintf(f, "  %6.2f%%  %5.1f%% busy  %s\n", thr[i].w * 100.0 / total, g_core_cycles ? thr[i].w * 100.0 / g_core_cycles : 0.0,
                    thr[i].key);
        fprintf(f, "\ninnermost host functions:\n");
        for (size_t i = 0; i < nh && i < 80; i++) fprintf(f, "  %6.2f%%  %s\n", host[i].w * 100.0 / total, host[i].key);
        fclose(f);
    }
    // the four busiest threads, each alone (the game's main thread, as a rule): its guest functions and host leaves, and
    // its waits in the OS by who called them - <path>.thread1.txt .. thread4.txt
    for (size_t rank = 0; rank < nt && rank < 4; rank++) {
        unsigned busiest = (unsigned)strtoul(thr[rank].key, NULL, 10);
        Agg *mg = NULL, *mh = NULL, *mw = NULL, *mi = NULL, *mgi = NULL;
        size_t nmg = 0, cmg = 0, nmh = 0, cmh = 0, nmw = 0, cmw = 0, nmi = 0, cmi = 0, nmgi = 0, cmgi = 0;
        uint64_t mtotal = 0;
        for (size_t i = 0; i < g_nsamples; i++) {
            Sample *s = &g_samples[i];
            if (s->tid != busiest) continue;
            mtotal += s->weight;
            const Sample *c = cred[i];  // (the stack its cycles count for; the waits list below is by its own)
            int32_t leaf = name_of(s->pc[0]);
            const char *ln = leaf >= 0 ? g_names[leaf] : "?";
            const char *gf = NULL;
            if (c == g_between) {
                agg_add(&mh, &nmh, &cmh, "(between waits)", s->weight);
            } else {
                int32_t cl = name_of(c->pc[0]);
                agg_add(&mh, &nmh, &cmh, cl >= 0 ? g_names[cl] : "?", s->weight);
                // inclusive: each host function on the stack once, up to the innermost guest function (its callers are
                // the game's code)
                int32_t seen[MAX_FRAMES];
                int nseen = 0;
                for (int k = 0; k < c->n; k++) {
                    int32_t id = name_of(c->pc[k]);
                    if (id < 0) continue;
                    const char *nm = g_names[id];
                    if (is_guest_fn(nm)) break;
                    int dup = 0;
                    for (int j = 0; j < nseen; j++) dup |= seen[j] == id;
                    if (dup) continue;
                    seen[nseen++] = id;
                    agg_add(&mi, &nmi, &cmi, nm, s->weight);
                }
                for (int k = 0; k < c->n && !gf; k++) {
                    int32_t id = name_of(c->pc[k]);
                    if (id >= 0 && is_guest_fn(g_names[id])) gf = g_names[id] + 2;
                }
                // guest functions inclusive: each one on the stack once (recompiled code calls recompiled code
                // directly, so the host stack is the guest call chain): which part of the game the time belongs to
                uint64_t gseen[MAX_FRAMES];
                int ngseen = 0;
                for (int k = 0; k < c->n; k++) {
                    int32_t id = name_of(c->pc[k]);
                    if (id < 0) continue;
                    const char *nm = g_names[id], *hx = NULL;
                    if (is_guest_fn(nm)) hx = nm + 2;
                    else if (nm[0] == 'f' && nm[1] == 'b' && nm[2] == '_' && strspn(nm + 3, "0123456789abcdef") >= 6) hx = nm + 3;
                    if (!hx) continue;
                    uint64_t ga = strtoull(hx, NULL, 16);
                    int dup = 0;
                    for (int j = 0; j < ngseen; j++) dup |= gseen[j] == ga;
                    if (dup) continue;
                    gseen[ngseen++] = ga;
                    char gk[32];
                    snprintf(gk, sizeof gk, "%llx", (unsigned long long)ga);
                    agg_add(&mgi, &nmgi, &cmgi, gk, s->weight);
                }
            }
            if (!strncmp(ln, "Nt", 2) || !strncmp(ln, "Zw", 2) || !strncmp(ln, "Rtl", 3) || !strcmp(ln, "strchr") || !strncmp(ln, "str", 3)) {  // an OS wait or a libc string call: who called it
                const char *caller = "?";
                for (int k = 1; k < s->n; k++) {
                    int32_t id = name_of(s->pc[k]);
                    if (id < 0) continue;
                    const char *nm = g_names[id];
                    if (!strncmp(nm, "Nt", 2) || !strncmp(nm, "Zw", 2) || !strncmp(nm, "Rtl", 3) || !strncmp(nm, "Wait", 4) ||
                        !strncmp(nm, "Sleep", 5) || !strncmp(nm, "_NLG", 4) || !strcmp(nm, "getenv") || !strncmp(nm, "str", 3)) continue;
                    caller = nm;
                    break;
                }
                char ck[256];
                snprintf(ck, sizeof ck, "%s <- %s", ln, caller);
                agg_add(&mw, &nmw, &cmw, ck, s->weight);
            }
            char key[64];
            if (gf) snprintf(key, sizeof key, "%.*s", (int)strspn(gf, "0123456789abcdef"), gf);
            else snprintf(key, sizeof key, c == g_between ? "(between waits)" : "(none)");
            agg_add(&mg, &nmg, &cmg, key, s->weight);
        }
        qsort(mg, nmg, sizeof *mg, cmp_agg);
        qsort(mh, nmh, sizeof *mh, cmp_agg);
        qsort(mw, nmw, sizeof *mw, cmp_agg);
        qsort(mi, nmi, sizeof *mi, cmp_agg);
        qsort(mgi, nmgi, sizeof *mgi, cmp_agg);
        char mp[1024];
        snprintf(mp, sizeof mp, "%s.thread%zu.txt", out, rank + 1);
        f = fopen(mp, "w");
        if (f && mtotal) {
            fprintf(f, "thread %u (%.1f%% of all sampled CPU, %.1f%% busy): its guest functions (share of this thread), then its host leaves\n\n",
                    busiest, mtotal * 100.0 / total, g_core_cycles ? mtotal * 100.0 / g_core_cycles : 0.0);
            for (size_t i = 0; i < nmg && i < 40; i++) fprintf(f, "  %6.2f%%  guest %s\n", mg[i].w * 100.0 / mtotal, mg[i].key);
            fprintf(f, "\n");
            for (size_t i = 0; i < nmh && i < 40; i++) fprintf(f, "  %6.2f%%  host  %s\n", mh[i].w * 100.0 / mtotal, mh[i].key);
            fprintf(f, "\nOS waits by their first non-OS caller (where the samples found it; the cycles of those found blocked count above\n"
                       "for where it ran before):\n");
            for (size_t i = 0; i < nmw && i < 25; i++) fprintf(f, "  %6.2f%%  %s\n", mw[i].w * 100.0 / mtotal, mw[i].key);
            fprintf(f, "\nhost functions inclusive (the time in them and what they call, below the innermost guest function):\n");
            for (size_t i = 0; i < nmi && i < 80; i++) fprintf(f, "  %6.2f%%  %s\n", mi[i].w * 100.0 / mtotal, mi[i].key);
            fprintf(f, "\nguest functions inclusive (the time in them and in everything they call):\n");
            for (size_t i = 0; i < nmgi && i < 120; i++) fprintf(f, "  %6.2f%%  guest %s\n", mgi[i].w * 100.0 / mtotal, mgi[i].key);
        }
        if (f) fclose(f);
    }
    {   // NX_PROF_LINES=<host function>[,<function>...]: the samples whose innermost function is one of them, by address
        // (exe-relative, with their weight) - llvm-symbolizer --obj=<exe> turns them into source lines: which lines of a
        // hot function the time goes to
        const char *want = getenv("NX_PROF_LINES");
        uint64_t base = (uint64_t)(uintptr_t)GetModuleHandleW(NULL);
        if (want && *want) {
            Agg *pl = NULL;
            size_t npl = 0, cpl = 0;
            for (size_t i = 0; i < g_nsamples; i++) {
                Sample *s = &g_samples[i];
                const Sample *c = cred[i];
                if (c == g_between) continue;
                int32_t leaf = name_of(c->pc[0]);
                if (leaf < 0) continue;
                const char *nm = g_names[leaf], *p = strstr(want, nm);
                size_t l = strlen(nm);
                if (strcmp(want, "*") && (!p || (p != want && p[-1] != ',') || (p[l] && p[l] != ','))) continue;  // (*: all)
                const char *only = getenv("NX_PROF_LINES_THREAD");  // (only the threads whose name has this in it)
                if (only) {
                    const char *tn = "";
                    for (int t = 0; t < g_nthr; t++) if (g_thr[t].tid == s->tid) tn = g_thr[t].name;
                    if (!strstr(tn, only)) continue;
                }
                char key[32];
                snprintf(key, sizeof key, "%llx", (unsigned long long)(c->pc[0] - base));
                agg_add(&pl, &npl, &cpl, key, s->weight);
            }
            qsort(pl, npl, sizeof *pl, cmp_agg);
            char lp[1024];
            snprintf(lp, sizeof lp, "%s.lines.txt", out);
            FILE *lf = fopen(lp, "w");
            if (lf) {
                fprintf(lf, "# exe-relative address, weight (%% of all sampled CPU): samples innermost in %s\n", want);
                for (size_t i = 0; i < npl; i++) fprintf(lf, "%s %.4f\n", pl[i].key, pl[i].w * 100.0 / total);
                fclose(lf);
            }
        }
    }
    free(cred);
    fprintf(stderr, "[prof] wrote %s (%zu guest functions) and %s\n", out, ng, hp);
}

static DWORD WINAPI sampler(void *arg) {
    (void)arg;
    const char *e = getenv("NX_PROF");
    double secs = atof(e);
    if (secs <= 0 || !strcmp(e, "1")) secs = 30;
    const char *st = getenv("NX_PROF_START");
    double start = st ? atof(st) : 10;
    const char *out = getenv("NX_PROF_OUT");
    extern volatile int g_prof_go;
    if (st && !strcmp(st, "bench")) while (!g_prof_go) Sleep(10);
    else Sleep((DWORD)(start * 1000));
    g_cap = (size_t)(secs * 1000 * 6) + 1024;  // (about 6 busy threads at 1 kHz; sampling stops when full)
    g_samples = malloc(g_cap * sizeof *g_samples);
    timeBeginPeriod(1);
    fprintf(stderr, "[prof] sampling for %.0f s\n", secs);
    ULONGLONG t_end = GetTickCount64() + (ULONGLONG)(secs * 1000), t_refresh = 0;
    LARGE_INTEGER q0, q1, qf;
    QueryPerformanceCounter(&q0);
    uint64_t c0 = __rdtsc();  // (QueryThreadCycleTime counts these: the time-stamp counter)
    while (GetTickCount64() < t_end && g_nsamples < g_cap) {
        if (GetTickCount64() >= t_refresh) {
            refresh_threads();
            t_refresh = GetTickCount64() + 500;
        }
        for (int i = 0; i < g_nthr; i++) sample_thread(&g_thr[i]);
        g_round++;
        Sleep(1);
    }
    g_core_cycles = (double)(__rdtsc() - c0);
    QueryPerformanceCounter(&q1);
    QueryPerformanceFrequency(&qf);
    fprintf(stderr, "[prof] sampled %.1f s\n", (double)(q1.QuadPart - q0.QuadPart) / qf.QuadPart);
    timeEndPeriod(1);
    if (!g_nsamples) {  // (an idle process, e.g. a launcher that started the game as a second one: keep its output)
        fprintf(stderr, "[prof] no CPU time sampled: no report\n");
        return 0;
    }
    report(out ? out : "prof.txt");
    return 0;
}

__attribute__((constructor)) static void prof_init(void) {
    if (getenv("NX_PROF")) CloseHandle(CreateThread(NULL, 1 << 20, sampler, NULL, 0, NULL));
}
#endif
