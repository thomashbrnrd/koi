// Guest address -> recompiled function lookup, host (HLE) functions, fatal error reports.
#include "rt64.h"
#include "nvn/redline.h"
#include "nvn/nvn.h"  // (nvn_sig_of, nvn_decode: the arguments of unimplemented NVN calls)

// recompiled code (<gen dir>/*/<module>_table.c from tools/gen.py, listed by the generated modules.c)
typedef struct { const uint64_t *addrs; const GuestFn *fns; uint64_t count, lo, hi; } FnTable;
static FnTable tables[256];  // (static modules and NROs: as g_modules)
static int ntables;

volatile int g_fnprof;
void fnprof_hit(uint64_t addr, uint64_t lr, uint64_t x0) { (void)addr; (void)lr; (void)x0; }

// ---- host functions at fake guest addresses HLE_BASE + 16 * i (NCE: real stubs, cpu_nce/nce.S _nce_hle_stubs)
#define MAX_HLE 4096
#ifdef NX_CPU_NCE
extern const uint8_t nce_hle_stubs[];
#define HLE_ADDR(i) ((uint64_t)(uintptr_t)nce_hle_stubs + 16ull * (i))
#else
#define HLE_ADDR(i) (HLE_BASE + 16ull * (i))
#endif
static struct { const char *name; HostFn fn; uint64_t target; } hle_slots[MAX_HLE];
static int hle_count;
static OsMutex hle_lock = OS_MUTEX_INIT;

RT_SECTION_BOUNDS(HleImplEntry, hle)  // (HLE_FUNC entries: hle_start .. hle_stop)

// By name, through a hash table of the HLE_FUNC entries made at the first lookup: the loader looks up every symbol its
// relocations name twice (Smash's main: 337,481 relocations), and a walk of the entries for each took most of 180 ms
static uint64_t name_hash(const char *s) {
    uint64_t h = 1469598103934665603ull;
    while (*s) h = (h ^ (uint8_t)*s++) * 1099511628211ull;
    return h;
}
HostFn hle_lookup_impl(const char *name) {
    if (g_arm32 && !(name = arm32_hle_name(name))) return NULL;
    static const HleImplEntry **tab;
    static uint32_t mask;
    static OsMutex mx = OS_MUTEX_INIT;
    if (!__atomic_load_n(&tab, __ATOMIC_ACQUIRE)) {
        os_mutex_lock(&mx);
        if (!tab) {
            const HleImplEntry *p = hle_start, *stop = hle_stop;
            __asm__("" : "+r"(p), "+r"(stop));  // separate objects: keep the compiler from reasoning about them
            uint32_t n = 0;
            for (const HleImplEntry *q = p; q < stop; q++) n += q->name != NULL;
            uint32_t cap = 64;
            while (cap < 2 * n + 2) cap <<= 1;
            const HleImplEntry **t = calloc(cap, sizeof *t);
            for (; p < stop; p++) {
                if (!p->name) continue;
                uint32_t i = (uint32_t)name_hash(p->name) & (cap - 1);
                while (t[i] && strcmp(t[i]->name, p->name)) i = (i + 1) & (cap - 1);
                if (!t[i]) t[i] = p;  // (the first of a duplicate name, as the walk found it)
            }
            mask = cap - 1;
            __atomic_store_n(&tab, t, __ATOMIC_RELEASE);
        }
        os_mutex_unlock(&mx);
    }
    for (uint32_t i = (uint32_t)name_hash(name) & mask; tab[i]; i = (i + 1) & mask)
        if (!strcmp(tab[i]->name, name)) return tab[i]->fn;
    return NULL;
}

uint64_t hle_register(const char *name, HostFn fn) {
    os_mutex_lock(&hle_lock);
    for (int i = 0; i < hle_count; i++)
        if (!strcmp(hle_slots[i].name, name)) { os_mutex_unlock(&hle_lock); return g_arm32 ? arm32_hle(i, HLE_ADDR(i)) : HLE_ADDR(i); }
    if (hle_count == MAX_HLE) FATAL("too many HLE functions\n");
    hle_slots[hle_count].name = strdup(name);
    hle_slots[hle_count].fn = fn;
    uint64_t a = g_arm32 ? arm32_hle(hle_count, HLE_ADDR(hle_count)) : HLE_ADDR(hle_count);
    hle_count++;
    os_mutex_unlock(&hle_lock);
    return a;
}

__thread const char *rt_last_hle;  // the last host (HLE) function this thread entered, and its guest caller
__thread uint64_t rt_last_hle_lr;
// Host functions run through here: entering and leaving the runtime are scheduling safe points (kernel64.c's
// per-core scheduling: yield to a higher-priority thread of the core, take back a core host code gave up).
static __thread HostFn hle_target;
static void hle_call(Cpu *c) {
    HostFn f = hle_target;
    kernel_runtime_enter();
    kernel_sched_safepoint();
    if (g_arm32) arm32_hle_in(c);
    f(c);
    if (g_arm32) arm32_hle_out(c);
    kernel_sched_safepoint();
    kernel_runtime_leave();
}

bool hle_is_host_addr(uint64_t a) { return g_arm32 ? a >= ARM32_HLE && a < ARM32_HLE + 4 * MAX_HLE : a >= HLE_ADDR(0) && a < HLE_ADDR(MAX_HLE); }

static __thread uint64_t unimpl_pc;
// The recompiled guest function a guest address is in ("f_<start>+<off>", with the nearest symbol when there is
// one), for reports of who called something
static void guest_fn_at(uint64_t a, char *out, size_t n) {
    for (int t = 0; t < ntables; t++) {
        const FnTable *ft = &tables[t];
        if (a < ft->lo || a > ft->hi + 0x100000) continue;
        uint64_t lo = 0, hi = ft->count;
        while (lo < hi) {
            uint64_t mid = (lo + hi) / 2;
            if (ft->addrs[mid] <= a) lo = mid + 1;
            else hi = mid;
        }
        if (!lo) break;
        uint64_t fa = ft->addrs[lo - 1], off = 0;
        const char *s = loader_symbol_at(fa, &off);
        if (s && !off) snprintf(out, n, "f_%llx+%llx %.60s", (unsigned long long)fa, (unsigned long long)(a - fa), s);
        else snprintf(out, n, "f_%llx+%llx", (unsigned long long)fa, (unsigned long long)(a - fa));
        return;
    }
    uint64_t off = 0;
    const char *s = loader_symbol_at(a, &off);
    snprintf(out, n, "%.60s+%llx", s ? s : "?", (unsigned long long)off);
}

// A host function nothing implements: returns 0. What an agent needs to implement it goes into the red line (each
// function a kind of its own, "unimplemented NVN function: <name>" / "unimplemented HLE function: <name>", whose first
// detail is its first call: the red line's list of them is every unimplemented function a game calls) and,
// for the first UNIMPL_LOG calls of each, the log: the arguments decoded by the function's parameter types
// (nvn_sigs.txt; without an entry, and for other HLE functions, x0-x3), the guest return address and the game
// function it is in. nx.py run / play list them at the end.
#define UNIMPL_LOG 4
static void hle_unimplemented(Cpu *c) {
    int i = (int)((unimpl_pc - HLE_ADDR(0)) / 16);
    static int counts[MAX_HLE];
    static const char *kinds[MAX_HLE];
    const char *name = hle_slots[i].name;
    bool nvn = !strncmp(name, "nvn", 3);
    int k = __atomic_fetch_add(&counts[i], 1, __ATOMIC_RELAXED);
    const char *kind = kinds[i];
    if (!kind) {  // (once per function: a kind's name is kept by the red line, so it lives as long as the process)
        os_mutex_lock(&hle_lock);
        if (!kinds[i]) {
            char *s = malloc(strlen(name) + 32);
            sprintf(s, "unimplemented %s function: %s", nvn ? "NVN" : "HLE", name);
            kinds[i] = s;
        }
        kind = kinds[i];
        os_mutex_unlock(&hle_lock);
    }
    if (k < UNIMPL_LOG) {  // (the first calls: the arguments; later ones only count, formatting them would not be cheap)
        char args[160], at[112];
        int n = 0;
        const char *sig = nvn ? nvn_sig_of(name) : NULL;
        if (sig) {
            NvnArgs a;
            nvn_decode(c, sig, &a);
            int xi = 0, fi = 0;
            for (const char *t = sig; *t && n < (int)sizeof args - 24; t++) {
                const char *sep = t == sig ? "" : ", ";
                if (*t == 'f') n += snprintf(args + n, sizeof args - n, "%s%gf", sep, fi < 8 ? a.f[fi++] : 0.0f);
                else if (*t == 'i') n += snprintf(args + n, sizeof args - n, "%s%d", sep, (int)(xi < 8 ? a.x[xi++] : 0));
                else n += snprintf(args + n, sizeof args - n, "%s0x%llx", sep, (unsigned long long)(xi < 8 ? a.x[xi++] : 0));
            }
        } else
            snprintf(args, sizeof args, "x0=0x%llx, x1=0x%llx, x2=0x%llx, x3=0x%llx%s", (unsigned long long)c->x[0],
                     (unsigned long long)c->x[1], (unsigned long long)c->x[2], (unsigned long long)c->x[3],
                     nvn ? " (no signature)" : "");
        guest_fn_at(c->x[30], at, sizeof at);
        redline(kind, "%s(%s) lr=%llx in %s", name, args, (unsigned long long)c->x[30], at);
        LOG("[hle] UNIMPLEMENTED %s(%s) lr=%llx in %s -> returning 0%s\n", name, args, (unsigned long long)c->x[30],
                at, k == UNIMPL_LOG - 1 ? " (later calls: only counted)" : "");
    } else
        redline(kind, "%s, call %d", name, k + 1);
    c->x[0] = 0;
}

uint64_t guest_sym(const char *name) {
    uint64_t a = loader_find_symbol(name);
    if (!a) FATAL("guest symbol %s not found\n", name);
    return a;
}

static uint64_t hle_next;
static struct { void *caller; uint64_t bytes, n; } hle_users[32];  // (who used the HLE heap: reported when it runs out)
void *hle_alloc(uint64_t size) {
    static OsMutex m = OS_MUTEX_INIT;
    void *caller = __builtin_return_address(0);
    os_mutex_lock(&m);
    if (!hle_next) hle_next = HLE_HEAP;
    uint64_t a = hle_next;
    hle_next += (size + 63) & ~63ull;
    for (int i = 0; i < 32; i++)
        if (hle_users[i].caller == caller || !hle_users[i].caller) {
            hle_users[i].caller = caller;
            hle_users[i].bytes += size;
            hle_users[i].n++;
            break;
        }
    if (hle_next > HLE_HEAP + HLE_HEAP_SIZE) {
        for (int i = 0; i < 32 && hle_users[i].caller; i++) {
            uint64_t off = 0;
            const char *s = rt_host_fn_name((uint64_t)(uintptr_t)hle_users[i].caller, &off);
            fprintf(stderr, "[hle] heap user %p (%s+%llx): %llu bytes in %llu allocations\n", hle_users[i].caller,
                    s ? s : "?", (unsigned long long)off, (unsigned long long)hle_users[i].bytes,
                    (unsigned long long)hle_users[i].n);
        }
        FATAL("HLE heap exhausted\n");
    }
    os_mutex_unlock(&m);
    kernel_commit(a, size);
    memset(G2H(a), 0, size);
    return G2H(a);
}

#ifndef NX_CPU_NCE
// Indirect calls into the game's own modules: one word per guest instruction, the host function's offset from the lowest one
// (0: not called yet, dispatch_other fills it in). A hashed cache per thread cost Zelda's main thread 9% of its time.
static uint32_t *flat;
static uint64_t flat_lo, flat_size, flat_fns;
static void flat_init(void) {
    uint64_t lo = ~0ull, hi = 0, f0 = ~0ull, f1 = 0;
    for (int t = 0; t < ntables; t++) {
        if (tables[t].lo < lo) lo = tables[t].lo;
        if (tables[t].hi > hi) hi = tables[t].hi;
        for (uint64_t i = 0; i < tables[t].count; i++) {
            uint64_t f = (uint64_t)(uintptr_t)tables[t].fns[i];
            if (f < f0) f0 = f;
            if (f > f1) f1 = f;
        }
    }
    if (!ntables || hi - lo > (1ull << 30) || f1 - f0 >= UINT32_MAX) return;
    flat_fns = f0 - 1;  // (no offset is 0)
    flat_lo = lo;
    flat = calloc((hi - lo) / 4 + 1, sizeof *flat);
    if (flat) flat_size = hi - lo + 4;
}
#endif

void dispatch_init(void) {
    for (int i = 0; i < g_game_nmodules; i++) {
        const GameModule *g = &g_game_modules[i];
        if (!g->fn_count) continue;  // (an NRO in a DLL: dispatch_add_table when ldr:ro loads it)
        uint64_t n = *g->fn_count;
        tables[ntables++] = (FnTable){g->fn_addrs, g->fn_ptrs, n, g->fn_addrs[0], g->fn_addrs[n - 1]};
        LOG("recompiled functions: %-7s %llu\n", g->name, (unsigned long long)n);
    }
#ifndef NX_CPU_NCE
    flat_init();
#endif
}

// A module's code that arrived later (services/ro64.c: an NRO's DLL). Lookups run concurrently: the entry is
// complete before the count includes it.
void dispatch_add_table(const char *name, const uint64_t *addrs, const GuestFn *fns, uint64_t n) {
    static OsMutex m = OS_MUTEX_INIT;
    if (!n) return;
    os_mutex_lock(&m);
    if (ntables < (int)(sizeof tables / sizeof *tables)) {
        tables[ntables] = (FnTable){addrs, fns, n, addrs[0], addrs[n - 1]};
        __atomic_store_n(&ntables, ntables + 1, __ATOMIC_RELEASE);
    }
    os_mutex_unlock(&m);
    LOG("recompiled functions: %-7s %llu\n", name, (unsigned long long)n);
}

GuestFn dispatch_lookup(uint64_t addr) {
    for (int t = 0, nt = __atomic_load_n(&ntables, __ATOMIC_ACQUIRE); t < nt; t++) {
        FnTable *ft = &tables[t];
        if (addr < ft->lo || addr > ft->hi) continue;
        uint64_t lo = 0, hi = ft->count;
        while (lo < hi) {
            uint64_t mid = (lo + hi) / 2;
            if (ft->addrs[mid] < addr) lo = mid + 1;
            else hi = mid;
        }
        if (lo < ft->count && ft->addrs[lo] == addr) return ft->fns[lo];
    }
    return NULL;
}

#define DCACHE 4096
// (host: a host function the guest calls by address - NVN through its function pointers, imports: cached too, the
// entry naming it for hle_call. Each call went through dispatch_slow before, ~5% of Smash's boot thread.)
static __thread struct { uint64_t addr; GuestFn fn; HostFn host; const char *name; } dcache[DCACHE];

static void nro_capture_stub(Cpu *c) { c->x[0] = 0; }

static GuestFn hle_resolve(Cpu *c, int i);
#ifndef NX_CPU_NCE
static GuestFn dispatch_slow_impl(Cpu *c);
static GuestFn dispatch_slow(Cpu *c) {  // (runtime code: logs, locks - counted in, never preempted here)
    kernel_runtime_enter();
    GuestFn f = dispatch_slow_impl(c);
    kernel_runtime_leave();
    return f;
}
#endif
// Host function i reached (its address called): what runs - the host function (through hle_call), the guest
// function it was bound to late (c->pc set, NULL returned), or the unimplemented report.
// NX_TRACE_HLE=1 | <name part>[,<name part>...][@<first frame>-<last frame>]: every host-function call (NVN, SDK,
// libc) - or those whose name contains one of the parts, in that frame range - with its first arguments and caller.
// Host calls are never cached: every one passes here. (Frames: presents; the GPU debugging tool for "what did the
// game ask for around frame N", e.g. NX_TRACE_HLE=nvnCommandBuffer,nvnTexturePool@100-110.)
static bool trace_hle(const char *name) {
    static char parts[16][64];
    static int nparts = -1;
    static uint64_t f0, f1 = ~0ull;
    const char *spec = ENV("NX_TRACE_HLE");
    if (!spec) return false;
    if (nparts < 0) {
        nparts = 0;
        const char *at = strchr(spec, '@');
        size_t n = at ? (size_t)(at - spec) : strlen(spec);
        if (at) { f0 = strtoull(at + 1, NULL, 10); const char *d = strchr(at, '-'); f1 = d ? strtoull(d + 1, NULL, 10) : f0; }
        if (!(n == 1 && spec[0] == '1'))
            for (const char *p = spec; p < spec + n && nparts < 16;) {
                const char *e = memchr(p, ',', (size_t)(spec + n - p));
                size_t l = (size_t)((e ? e : spec + n) - p);
                if (l && l < 64) { memcpy(parts[nparts], p, l); parts[nparts++][l] = 0; }
                p += l + 1;
            }
    }
    uint64_t renderer_present_count(void);
    uint64_t f = renderer_present_count();
    if (f < f0 || f > f1) return false;
    if (!nparts) return true;
    for (int k = 0; k < nparts; k++) if (strstr(name, parts[k])) return true;
    return false;
}

static GuestFn hle_resolve(Cpu *c, int i) {
    if (trace_hle(hle_slots[i].name)) {
        uint64_t renderer_present_count(void);
        LOG("[hle] f%llu %s (x0=%llx x1=%llx x2=%llx x3=%llx x4=%llx lr=%llx)\n", (unsigned long long)renderer_present_count(),
            hle_slots[i].name, (unsigned long long)c->x[0], (unsigned long long)c->x[1], (unsigned long long)c->x[2],
            (unsigned long long)c->x[3], (unsigned long long)c->x[4], (unsigned long long)c->x[30]);
    }
    rt_last_hle = hle_slots[i].name;  // (crash reports name the host function a guest thread was in)
    rt_last_hle_lr = c->x[30];
    if (hle_slots[i].fn) {  // (through hle_call: a scheduling safe point on the way in and out)
        hle_target = hle_slots[i].fn;
        return hle_call;
    }
    // An import nothing defined at load time may be defined by an NRO loaded since (main's references to
    // its lua2cpp NROs in Smash): bound on its first call from then on, as rtld's lazy binding does.
    if (!hle_slots[i].target) {
        uint64_t a = loader_find_symbol(hle_slots[i].name);
        if (a && !hle_is_host_addr(a)) {
            LOG("[hle] bound %s -> %llx\n", hle_slots[i].name, (unsigned long long)a);
            hle_slots[i].target = a;
        }
    }
    if (hle_slots[i].target) {
        c->pc = hle_slots[i].target;
        return NULL;
    }
    unimpl_pc = HLE_ADDR(i);
    return hle_unimplemented;
}

#ifdef NX_CPU_NCE
// (cpu_nce/nce.c: the guest called host function i through its stub)
void nce_hle_invoke(Cpu *c, int i) {
    if (i >= hle_count) FATAL("host function stub %d called: not registered\n", i);
    kernel_runtime_enter();
    GuestFn f = hle_resolve(c, i);
    kernel_runtime_leave();
    if (f) f(c);
    else guest_call(c, c->pc);
}
#else
static GuestFn dispatch_slow_impl(Cpu *c) {
    uint64_t pc = c->pc;
    if (pc >= HLE_BASE && pc < HLE_BASE + HLE_SIZE) {
        int i = (int)((pc - HLE_BASE) / 16);
        if (i < hle_count) {
            GuestFn f = hle_resolve(c, i);
            if (f == hle_call && !ENV("NX_TRACE_HLE")) {  // (traced calls stay here: every one is logged)
                unsigned h = (unsigned)(pc >> 2) & (DCACHE - 1);
                dcache[h].addr = pc;
                dcache[h].fn = hle_call;
                dcache[h].host = hle_slots[i].fn;
                dcache[h].name = hle_slots[i].name;
            }
            if (f) return f;
            f = dispatch_lookup(c->pc);
            if (f) return f;
            unimpl_pc = pc;
            return hle_unimplemented;
        }
    }
    GuestFn f = dispatch_lookup(pc);
    // NX_NRO_CAPTURE=1: code of an NRO with no recompiled copy (ldr:ro maps those from 0x7060000000, and writes
    // them out for the next build) returns 0 at once, so one run gets through every NRO the game loads
    if (!f && pc >= 0x7060000000ull && pc < HLE_BASE && ENV("NX_NRO_CAPTURE")) {
        static int nlog;
        if (nlog++ < 20) LOG("[ro] capture: skipping NRO code at %llx\n", (unsigned long long)pc);
        return nro_capture_stub;
    }
    if (!f) {
        // (an indirect branch into a function the lifter split no entry for: missing_entries.txt collects them for
        // <gen dir>/entries.txt - tools/gen.py --entries - and the next build)
        FILE *mf = fopen("missing_entries.txt", "a");
        if (mf) { fprintf(mf, "%llx\n", (unsigned long long)pc); fclose(mf); }
        uint64_t off = 0;
        const char *s = loader_symbol_at(c->x[30], &off);
        FATAL("no function at %llx (lr=%llx %s+%llx)\n", (unsigned long long)pc, (unsigned long long)c->x[30],
              s ? s : "?", (unsigned long long)off);
    }
    if (pc - flat_lo < flat_size) {
        __atomic_store_n(&flat[(pc - flat_lo) >> 2], (uint32_t)((uint64_t)(uintptr_t)f - flat_fns), __ATOMIC_RELAXED);
        return f;
    }
    unsigned h = (unsigned)(pc >> 2) & (DCACHE - 1);
    dcache[h].addr = pc;
    dcache[h].fn = f;
    dcache[h].host = NULL;
    return f;
}

static __attribute__((noinline)) void dispatch_other(Cpu *c) {
    unsigned h = (unsigned)(c->pc >> 2) & (DCACHE - 1);
    GuestFn f;
    if (dcache[h].addr == c->pc && c->pc) {
        f = dcache[h].fn;
        if (dcache[h].host) {  // (a host function: what hle_resolve sets for it)
            hle_target = dcache[h].host;
            rt_last_hle = dcache[h].name;
            rt_last_hle_lr = c->x[30];
        }
    } else {
        f = dispatch_slow(c);
    }
    __attribute__((musttail)) return f(c);
}

// Always tail-calls, so chains of indirect jumps don't grow the host stack.
void rt_dispatch(Cpu *c) {
    uint64_t at = c->pc - flat_lo;
    if (__builtin_expect(at < flat_size, 1)) {
        uint32_t f = __atomic_load_n(&flat[at >> 2], __ATOMIC_RELAXED);
        if (__builtin_expect(f != 0, 1)) __attribute__((musttail)) return ((GuestFn)(uintptr_t)(flat_fns + f))(c);
    }
    __attribute__((musttail)) return dispatch_other(c);
}

void guest_call(Cpu *c, uint64_t addr) {
    uint64_t lr = c->x[30];
    uint64_t lr32 = c->x[14];
    c->x[30] = 0;
    if (g_arm32) { arm32_enter(c); addr = arm32_code(addr); }
    c->pc = addr;
    rt_dispatch(c);
    c->x[30] = lr;
    if (g_arm32) c->x[14] = lr32;
}
#endif  // (NCE: rt_dispatch and guest_call in cpu_nce/nce.c)

// ---- host pc -> recompiled guest function ("f_<addr>"), for crash reports
static int cmp_host(const void *a, const void *b) {
    uint64_t x = ((const uint64_t *)a)[0], y = ((const uint64_t *)b)[0];
    return x < y ? -1 : x > y;
}
const char *rt_host_fn_name(uint64_t pc, uint64_t *offset) {
    static uint64_t (*byhost)[2];
    static uint64_t n;
    static __thread char name[128];
    if (!tables[0].count) return NULL;
    if (!byhost) {
        uint64_t total = 0, k = 0;
        for (int t = 0; t < ntables; t++) total += tables[t].count;
        uint64_t (*v)[2] = malloc(total * sizeof *v);
        for (int t = 0; t < ntables; t++)
            for (uint64_t i = 0; i < tables[t].count; i++) {
                v[k][0] = (uint64_t)(uintptr_t)tables[t].fns[i];
                v[k++][1] = tables[t].addrs[i];
            }
        qsort(v, k, sizeof *v, cmp_host);
        n = k;
        byhost = v;
    }
    // (only inside the recompiled code: the runtime's own functions are left to the module lookup)
    if (pc < byhost[0][0] || pc > byhost[n - 1][0] + 0x100000) return NULL;
    uint64_t lo = 0, hi = n;
    while (lo < hi) {
        uint64_t mid = (lo + hi) / 2;
        if (byhost[mid][0] <= pc) lo = mid + 1;
        else hi = mid;
    }
    if (!lo || pc - byhost[lo - 1][0] > 0x100000) return NULL;
    uint64_t ga = byhost[lo - 1][1], off = 0;
    const char *s = loader_symbol_at(ga, &off);
    if (s && !off) snprintf(name, sizeof name, "f_%llx %.80s", (unsigned long long)ga, s);
    else snprintf(name, sizeof name, "f_%llx", (unsigned long long)ga);
    if (offset) *offset = pc - byhost[lo - 1][0];
    return name;
}

// Guest call chain from the frame pointer (x29: {previous x29, x30} records on the stack).
void rt_guest_backtrace(Cpu *c) {
    uint64_t off = 0;
    const char *s = loader_symbol_at(c->x[30], &off);
    fprintf(stderr, "guest lr %llx %s+%llx\n", (unsigned long long)c->x[30], s ? s : "?", (unsigned long long)off);
    uint64_t fp = c->x[29];
    // (frames live on stacks: never in the module images or the unmapped HLE function range below HLE_HEAP)
    for (int i = 0; i < 24 && fp >= HLE_HEAP && fp < GUEST_HI && !(fp & 7); i++) {
        uint64_t lr = LD64(fp + 8), next = LD64(fp);
        s = loader_symbol_at(lr, &off);
        fprintf(stderr, "  [%2d] %llx %s+%llx\n", i, (unsigned long long)lr, s ? s : "?", (unsigned long long)off);
        if (next <= fp) break;
        fp = next;
    }
}

static const char *guest_cstr(uint64_t a);

void rt_fatal_trace(void) {
    fprintf(stderr, "host backtrace (recompiled guest functions are f_<addr>):\n");
    os_print_host_backtrace();
    Cpu *c = kernel_current_cpu();
    if (c) {
        for (int i = 0; i < 31; i += 4) {
            for (int j = i; j < i + 4 && j < 31; j++) fprintf(stderr, "  x%-2d %016llx", j, (unsigned long long)c->x[j]);
            fputc('\n', stderr);
        }
        fprintf(stderr, "  sp  %016llx\n", (unsigned long long)c->sp);
        rt_guest_backtrace(c);
        rt_guest_objects(c);
        rt_guest_thread_info(c);
        kernel_dump_mem();
    }
    fflush(stderr);
    os_log_tee_flush();
    _Exit(2);
}

// What the registers point at (the objects a crashed function worked on): the first words, and the C strings those
// words (or the words of what they point to) lead to - names of sead heaps, threads, resources... (The registers
// are Cpu's: the last sync, so some may be stale.)
static const char *guest_cstr(uint64_t a) {
    static char buf[48];
    if (a < GUEST_LO || a >= GUEST_HI || !os_readable(a, 32)) return NULL;
    int n = 0;
    for (; n < 40; n++) {
        char ch = (char)LD8(a + n);
        if (!ch) break;
        if (ch < 0x20 || ch > 0x7e) return NULL;
        buf[n] = ch;
    }
    if (n < 3) return NULL;
    buf[n] = 0;
    return buf;
}
void rt_guest_objects(Cpu *c) {
    for (int r = 0; r < 29; r++) {
        uint64_t a = c->x[r];
        if (a < GUEST_LO || a >= GUEST_HI || (a & 7) || !os_readable(a, 128)) continue;
        fprintf(stderr, "  *x%-2d %llx:", r, (unsigned long long)a);
        for (int i = 0; i < 16; i++) fprintf(stderr, " %llx", (unsigned long long)LD64(a + 8 * i));
        for (int i = 0; i < 16; i++) {  // (a string, or an object holding a string pointer: sead's names & co.)
            uint64_t w = LD64(a + 8 * i);
            const char *s = guest_cstr(w);
            bool direct = s != NULL;
            for (int k = 0; !s && k < 8 && w >= GUEST_LO && w < GUEST_HI && !(w & 7) && os_readable(w, 64); k++)
                s = guest_cstr(LD64(w + 8 * k));
            if (s) fprintf(stderr, "  [+%x]%s\"%s\"", 8 * i, direct ? "" : "->", s);
        }
        fputc('\n', stderr);
    }
}

void rt_udf(Cpu *c, uint64_t pc) {
    (void)c;
    FATAL("undefined instruction / trap at %llx\n", (unsigned long long)pc);
}

void rt_brk(Cpu *c, uint32_t imm, uint64_t pc) {
    (void)c;
    FATAL("brk #%u at %llx\n", imm, (unsigned long long)pc);
}

// The crashed guest thread: nn::os's ThreadType (the thread local region's word at 0x1F8, as nn::os reads it) with
// the strings in it (its name), and its non-zero TLS slots (ThreadType + 0x80: nn::os::Get/SetTlsValue - a game
// framework's thread object, e.g. sead::Thread, is usually one of them).
void rt_guest_thread_info(Cpu *c) {
    uint64_t tlr = c->tpidrro, tt = tlr && os_readable(tlr + 0x1F8, 8) ? LD64(tlr + 0x1F8) : 0;
    fprintf(stderr, "  guest thread: TLR %llx, nn::os::ThreadType %llx\n", (unsigned long long)tlr, (unsigned long long)tt);
    if (!tt || !os_readable(tt, 0x200)) return;
    for (int o = 0; o < 0x200; o += 8) {
        const char *s = guest_cstr(tt + o);  // (an inline name)
        bool inl = s != NULL;
        if (!s) s = guest_cstr(LD64(tt + o));
        if (s) fprintf(stderr, "    [+%x] %s\"%s\"\n", o, inl ? "" : "-> ", s);
        if (inl) o += 24;
    }
    fprintf(stderr, "    TLS:");
    for (int i = 0; i < 16; i++)
        if (LD64(tt + 0x80 + 8 * i)) fprintf(stderr, " [%d] %llx", i, (unsigned long long)LD64(tt + 0x80 + 8 * i));
    fputc('\n', stderr);
    for (int i = 0; i < 16; i++) {  // (the objects they point to: words, and the strings those lead to)
        uint64_t a = LD64(tt + 0x80 + 8 * i);
        if (a < GUEST_LO || a >= GUEST_HI || (a & 7) || !os_readable(a, 0xC0)) continue;
        fprintf(stderr, "    TLS[%d] %llx:\n", i, (unsigned long long)a);
        for (int o = 0; o < 0xC0; o += 0x20) {
            fprintf(stderr, "      +%02x:", o);
            for (int j = 0; j < 4; j++) fprintf(stderr, " %016llx", (unsigned long long)LD64(a + o + 8 * j));
            for (int j = 0; j < 4; j++) {
                const char *s = guest_cstr(LD64(a + o + 8 * j));
                if (s) fprintf(stderr, "  [+%x]\"%s\"", o + 8 * j, s);
            }
            fputc('\n', stderr);
        }
    }
}
