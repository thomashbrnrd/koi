// Differential check of native SDK functions against the emulated ones they replace (tools/hle/README.md).
//
//   NX_HLE_CHECK=1                every native function (or a comma-separated list of mangled names)
//   NX_HLE_CHECK_EVERY=<n>        after a function's first 200 checks, check one call in n (default 50)
//
// gen.py --hle-check emits each replaced function as a call to rt_hle_check, and next to the module's code a
// checked copy (<module>_chk.c) of its emulated body and of everything it calls in its module: f_<addr>_chk, built
// with memory accesses that read through and write into a per-thread overlay instead of guest memory. A checked
// call runs that copy on a copy of the registers (guest memory untouched), then the native function for real, and
// compares: the results (x0; x1 and v0-v3 where the native version sets them), what must survive a call (x19-x29, sp, d8-d15), and every byte the
// emulated version wrote outside its own stack frame, against memory after the native one. The native result is
// what the game goes on with. An emulated path that leaves the checked code (an svc, an indirect jump out of it,
// a function it has no copy of) can't be compared: that call is counted as unchecked, nothing else happens.
// Not seen: memory the native version writes and the emulated one doesn't.
#include <setjmp.h>

#include "sdk_hle.h"

volatile int g_hle_check;
static const char *g_only;  // (NULL: all)
static int g_every = 50;

// ------------------------------------------------------------------ overlay (per thread)

enum { OV_BITS = 16, OV_N = 1 << OV_BITS, OV_MAX = OV_N / 2 };
typedef struct {
    uint64_t addr[OV_N];  // byte addresses (0: free; guest memory starts far above 0)
    uint8_t val[OV_N];
    uint32_t used[OV_MAX];
    int n;
    jmp_buf leave;
    const char *why;
    uint64_t why_addr;
    // indirect calls: the module's checked functions (rt_chk_register)
} Overlay;
static _Thread_local Overlay *t_ov;

static inline uint32_t ov_slot(uint64_t a) { return (uint32_t)((a * 0x9E3779B97F4A7C15ull) >> (64 - OV_BITS)); }

static __attribute__((noreturn)) void ov_leave(const char *why, uint64_t addr) {
    t_ov->why = why;
    t_ov->why_addr = addr;
    longjmp(t_ov->leave, 1);
}

static inline int ov_get(uint64_t a, uint8_t *v) {
    for (uint32_t i = ov_slot(a);; i = (i + 1) & (OV_N - 1)) {
        if (t_ov->addr[i] == a) { *v = t_ov->val[i]; return 1; }
        if (!t_ov->addr[i]) return 0;
    }
}

static inline void ov_put(uint64_t a, uint8_t v) {
    for (uint32_t i = ov_slot(a);; i = (i + 1) & (OV_N - 1)) {
        if (t_ov->addr[i] == a) { t_ov->val[i] = v; return; }
        if (!t_ov->addr[i]) {
            if (t_ov->n >= OV_MAX) ov_leave("writes more than the overlay holds", a);
            t_ov->addr[i] = a;
            t_ov->val[i] = v;
            t_ov->used[t_ov->n++] = i;
            return;
        }
    }
}

static void ov_reset(void) {
    for (int k = 0; k < t_ov->n; k++) t_ov->addr[t_ov->used[k]] = 0;
    t_ov->n = 0;
}

uint64_t rt_chk_ld(uint64_t a, int n) {
    uint64_t v = 0;
    for (int i = 0; i < n; i++) {
        uint8_t b;
        if (!ov_get(a + i, &b)) b = *(volatile uint8_t *)(uintptr_t)(a + i);
        v |= (uint64_t)b << (8 * i);
    }
    return v;
}

void rt_chk_st(uint64_t a, uint64_t v, int n) {
    for (int i = 0; i < n; i++) ov_put(a + i, (uint8_t)(v >> (8 * i)));
}

__uint128_t rt_chk_ld128(uint64_t a) { return rt_chk_ld(a, 8) | (__uint128_t)rt_chk_ld(a + 8, 8) << 64; }

void rt_chk_st128(uint64_t a, __uint128_t v) {
    rt_chk_st(a, (uint64_t)v, 8);
    rt_chk_st(a + 8, (uint64_t)(v >> 64), 8);
}

uint64_t rt_chk_ldx(Cpu *c, uint64_t a, int n) {
    uint64_t v = rt_chk_ld(a, n);
    c->excl_addr = a;
    c->excl_val = v;
    return v;
}

uint32_t rt_chk_stx(Cpu *c, uint64_t a, uint64_t v, int n) {
    if (c->excl_addr != a) return 1;
    c->excl_addr = ~0ull;
    rt_chk_st(a, v, n);
    return 0;
}

// ------------------------------------------------------------------ leaving the checked code

typedef struct {
    const uint64_t *addrs;
    const GuestFn *fns;
    uint64_t n;
} ChkTable;
static ChkTable g_tables[16];
static int g_ntables;

void rt_chk_register(const uint64_t *addrs, const GuestFn *fns, uint64_t n) {
    if (g_ntables < 16) g_tables[g_ntables++] = (ChkTable){addrs, fns, n};
}

void rt_chk_dispatch(Cpu *c) {
    for (int t = 0; t < g_ntables; t++) {
        const ChkTable *tb = &g_tables[t];
        uint64_t lo = 0, hi = tb->n;  // (sorted addresses)
        while (lo < hi) {
            uint64_t m = (lo + hi) / 2;
            if (tb->addrs[m] < c->pc) lo = m + 1;
            else hi = m;
        }
        if (lo < tb->n && tb->addrs[lo] == c->pc) { tb->fns[lo](c); return; }
    }
    ov_leave("an indirect jump out of the checked code", c->pc);
}

void rt_chk_leave(Cpu *c, uint64_t addr, const char *why) {
    (void)c;
    ov_leave(why, addr);
}

// ------------------------------------------------------------------ the check

typedef struct {
    const char *name;
    uint64_t addr;
    uint64_t calls, checked, mismatched, unchecked;
    const char *last_why;
} FnStat;
enum { MAX_FN = 4096 };
static FnStat g_stats[MAX_FN];
static int g_nstats;
static OsMutex g_lock = OS_MUTEX_INIT;

static FnStat *stat_for(uint64_t addr, const char *name) {
    for (int i = 0; i < g_nstats; i++)
        if (g_stats[i].addr == addr) return &g_stats[i];
    if (g_nstats >= MAX_FN) return &g_stats[MAX_FN - 1];
    g_stats[g_nstats] = (FnStat){.name = name, .addr = addr};
    return &g_stats[g_nstats++];
}

static int wanted(const char *name) {
    if (!g_only) return 1;
    size_t n = strlen(name);
    for (const char *p = g_only; (p = strstr(p, name)); p += n)
        if ((p == g_only || p[-1] == ',') && (p[n] == ',' || !p[n])) return 1;
    return 0;
}

static void report(FnStat *s, uint64_t call, const char *reg, int k, uint64_t emu, uint64_t nat) {
    if (s->mismatched >= 20) return;
    char r[8];
    snprintf(r, sizeof r, k >= 0 ? "%s%d" : "%s", reg, k);
    LOG("[hle-check] %s call %llu: %s: emulated %llx, native %llx\n", s->name, (unsigned long long)call, r,
        (unsigned long long)emu, (unsigned long long)nat);
}

// The statistics lock, held as runtime code (kernel_runtime_enter): the scheduler preempts a guest thread by suspending
// it only outside the runtime, and these checks are reached from the generated stubs, not through hle_call - a thread
// suspended holding the lock left every other thread's native functions waiting on it, cores held (toad hung at boot
// with NX_HLE_CHECK on, whatever it named).
static void stats_lock(void) { kernel_runtime_enter(); os_mutex_lock(&g_lock); }
static void stats_unlock(void) { os_mutex_unlock(&g_lock); kernel_runtime_leave(); }

void rt_hle_check(Cpu *c, uint64_t addr, const char *name, GuestFn native, GuestFn emu) {
    if (!emu || !wanted(name)) { native(c); return; }  // (not under check: memcpy and the rest never take the lock)
    stats_lock();
    FnStat *s = stat_for(addr, name);
    uint64_t call = ++s->calls;
    stats_unlock();
    if (call > 200 && call % g_every) { native(c); return; }
    if (!t_ov) t_ov = calloc(1, sizeof *t_ov);

    static _Thread_local int depth;  // (a check inside a check: the inner one just runs natively)
    if (depth) { native(c); return; }
    depth++;
    Cpu *e = os_aligned_alloc(sizeof(Cpu), 16);
    *e = *c;
    uint64_t sp0 = c->sp;
    ov_reset();
    int ok = !setjmp(t_ov->leave);
    if (ok) emu(e);
    depth--;
    if (!ok) {
        stats_lock();
        s->unchecked++;
        if (s->last_why != t_ov->why)
            LOG("[hle-check] %s: can't compare (%s, %llx)\n", name, t_ov->why, (unsigned long long)t_ov->why_addr);
        s->last_why = t_ov->why;
        stats_unlock();
        os_aligned_free(e);
        native(c);
        return;
    }
    // x1 and v0-v3 are results only for some return types (a 128-bit integer, a pair, floats); otherwise they are
    // scratch the emulated version may leave anything in (memcpy copies through q0-q3). They are compared when the
    // native version set them, i.e. returns something there.
    uint64_t x1_in = c->x[1];
    uint64_t v_in[4];
    for (int r = 0; r < 4; r++) v_in[r] = (uint64_t)c->v[r];
    native(c);

    stats_lock();
    s->checked++;
    int bad = 0;
    if (e->x[0] != c->x[0]) { bad++; report(s, call, "x", 0, e->x[0], c->x[0]); }
    if (c->x[1] != x1_in && e->x[1] != c->x[1]) { bad++; report(s, call, "x", 1, e->x[1], c->x[1]); }
    for (int r = 19; r <= 30; r++)
        if (e->x[r] != c->x[r]) { bad++; report(s, call, "x", r, e->x[r], c->x[r]); }
    if (e->sp != c->sp) { bad++; report(s, call, "sp", -1, e->sp, c->sp); }
    for (int r = 0; r < 4; r++)
        if ((uint64_t)c->v[r] != v_in[r] && (uint64_t)e->v[r] != (uint64_t)c->v[r]) {
            bad++;
            report(s, call, "d", r, (uint64_t)e->v[r], (uint64_t)c->v[r]);
        }
    for (int r = 8; r < 16; r++)
        if ((uint64_t)e->v[r] != (uint64_t)c->v[r]) { bad++; report(s, call, "d", r, (uint64_t)e->v[r], (uint64_t)c->v[r]); }
    for (int k = 0; k < t_ov->n; k++) {
        uint32_t i = t_ov->used[k];
        uint64_t a = t_ov->addr[i];
        if (a < sp0 && a >= sp0 - (1u << 20)) continue;  // (its own stack frame: scratch)
        uint8_t now = *(volatile uint8_t *)(uintptr_t)a;
        if (now != t_ov->val[i]) {
            bad++;
            if (s->mismatched + bad <= 20)
                LOG("[hle-check] %s call %llu: memory %llx: emulated wrote %02x, now %02x\n", name,
                    (unsigned long long)call, (unsigned long long)a, t_ov->val[i], now);
        }
    }
    if (bad) s->mismatched++;
    // (the counts at 1, 10, 100... checks, in case the run ends without the summary: tools/hle/hlekit.py verify)
    uint64_t k = s->checked;
    while (k >= 10 && k % 10 == 0) k /= 10;
    if (k == 1)
        LOG("[hle-check] %s: %llu checked, %llu mismatched, %llu couldn't compare\n", name,
            (unsigned long long)s->checked, (unsigned long long)s->mismatched, (unsigned long long)s->unchecked);
    stats_unlock();
    os_aligned_free(e);
}

static void summary(void) {
    if (!g_nstats) return;
    LOG("[hle-check] summary: function, calls, checked, mismatched, couldn't compare\n");
    for (int i = 0; i < g_nstats; i++) {
        FnStat *s = &g_stats[i];
        LOG("[hle-check]   %-60s %8llu %8llu %8llu %8llu%s%s\n", s->name, (unsigned long long)s->calls,
            (unsigned long long)s->checked, (unsigned long long)s->mismatched, (unsigned long long)s->unchecked,
            s->last_why ? "  last: " : "", s->last_why ? s->last_why : "");
    }
}

__attribute__((constructor)) static void check_init(void) {
    const char *e = getenv("NX_HLE_CHECK");
    if (!e || !*e || !strcmp(e, "0")) return;
    if (strcmp(e, "1") && strcmp(e, "*")) g_only = e;
    const char *n = getenv("NX_HLE_CHECK_EVERY");
    if (n && atoi(n) > 0) g_every = atoi(n);
    g_hle_check = 1;
    atexit(summary);
    LOG("[hle-check] on%s%s\n", g_only ? " for " : " for every native function", g_only ? g_only : "");
}

// rt64.h: the build's native functions (modules.c g_hle_active) less those under check
int rt_hle_active(const char *mangled) {
    if (g_hle_check && wanted(mangled)) return 0;
    for (int i = 0; g_hle_active[i]; i++)
        if (!strcmp(g_hle_active[i], mangled)) return 1;
    return 0;
}
