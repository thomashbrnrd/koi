// A small Horizon kernel for 64-bit processes: handles, threads, synchronization, memory, and the SVC
// dispatcher (runtime32/kernel32.c with 64-bit guest addresses and the AArch64 SVC register layout of
// LAS's runtime/kernel.c).
#include "waits64.h"
#include "kernel64.h"

#define R_OK 0
#define R_TIMEOUT 0xEA01
#define R_CANCELLED 0xEC01
#define R_INVALID_HANDLE 0xE401
#define R_INVALID_STATE 0xFA01
#define R_INVALID_COMBINATION 0xE801
#define R_INVALID_CORE_ID 0xE201
#define R_NOT_FOUND 0xF201
#define R_INVALID_ENUM 0xF001
#define R_OUT_OF_RESOURCE 0xD001

#define PSEUDO_THREAD 0xFFFF8000u
#define WAITERS_BIT 0x40000000u

OsMutex g_klock = OS_MUTEX_INIT;
static __thread KThread *t_cur;
__thread uint64_t g_blocked_ns;  // time this thread spent blocked in the kernel (the renderer's frame pacing)

void kernel_commit(uint64_t addr, uint64_t size) { os_commit(addr, size); }

// ------------------------------------------------------------------ handle table
#define MAX_HANDLES 4096
static KObject *handles[MAX_HANDLES];

static uint32_t handle_alloc(KObject *o) {
    for (int i = 1; i < MAX_HANDLES; i++)
        if (!handles[i]) {
            handles[i] = o;
            o->refs++;
            return 0x100 + i;
        }
    FATAL("out of handles\n");
}

KObject *handle_get(uint32_t h) {
    if (h == PSEUDO_THREAD) return t_cur ? &t_cur->obj : NULL;
    if (h < 0x101 || h >= 0x100 + MAX_HANDLES) return NULL;
    return handles[h - 0x100];
}

uint32_t kernel_new_handle(KObject *o) {
    os_mutex_lock(&g_klock);
    uint32_t h = handle_alloc(o);
    os_mutex_unlock(&g_klock);
    return h;
}

static KThread *thread_of(KObject *o) { return o && o->type == KOBJ_THREAD ? (KThread *)((char *)o - offsetof(KThread, obj)) : NULL; }

// Thread local regions of threads that are gone (finished, last handle closed), for the next ones: a game that keeps
// creating threads (Super Mario Party) ran out of TLS_SIZE's 2048 regions in a few minutes otherwise. (g_klock held)
static uint64_t tls_free[TLS_SIZE / 0x200];
static int tls_nfree;
static void tlr_release(KThread *t) {
    if (t && t->tlr && t->finished && t->obj.refs <= 0) {
        tls_free[tls_nfree++] = t->tlr;
        t->tlr = 0;
    }
}

static void handle_close(uint32_t h) {
    KObject *o = handle_get(h);
    if (!o || h == PSEUDO_THREAD) return;
    handles[h - 0x100] = NULL;
    o->refs--;
    if (o->type == KOBJ_THREAD) tlr_release(thread_of(o));
}

// Threads blocked in WaitSynchronization; object signals wake only these (caller holds g_klock).
static KThread *g_syncwaiters;
static void wake(KThread *t) { os_cond_signal(&t->cond); }

void kernel_signal(KObject *o) {
    o->signaled = true;
    for (KThread *t = g_syncwaiters; t; t = t->snext) wake(t);
}

// ------------------------------------------------------------------ time
uint64_t rt_ticks(void) {  // 19.2 MHz system tick
    // NX_TIME_SCALE=<f>: the game's clock runs at f times real time (0.5: a frame that takes 60 ms real is 30 ms of game
    // time). The game steps its physics by the tick difference between frames, and it is built for 30 fps; a build that
    // runs the world at 15 fps hands it frames twice as long (A/B for what only shows up when the frame rate drops)
    static double scale = -1;
    if (scale < 0) { const char *e = getenv("NX_TIME_SCALE"); scale = e && atof(e) > 0 ? atof(e) : 1.0; }
    uint64_t ns = os_now_ns();
    if (scale != 1.0) ns = (uint64_t)((double)ns * scale);
    // NX_TICK_HZ: Switch 2's tick is 31.25 MHz (the SDK's frequency: Mario Kart World measures its frames with it, and its 1 / 2 vsync
    // choice read a 33 ms frame as 20 ms)
    static uint64_t hz;
    if (!hz) { const char *e = getenv("NX_TICK_HZ"); hz = e ? strtoull(e, NULL, 0) : 19200000; }
    return (uint64_t)((__uint128_t)ns * hz / 1000000000u);
}

// Sleep on the current thread's condition until `end` (0: forever). Returns false once it has passed. g_klock held.
static OsCond g_nothread_cond = OS_COND_INIT;
static bool kwait(uint64_t end) {
    OsCond *cv = t_cur ? &t_cur->cond : &g_nothread_cond;
    uint64_t t0 = os_now_ns();
    if (!end) { bool r = os_cond_wait(cv, &g_klock, -1); g_blocked_ns += os_now_ns() - t0; return r; }
    if (t0 >= end) return false;
    os_cond_wait(cv, &g_klock, (int64_t)(end - t0));
    uint64_t now = os_now_ns();
    g_blocked_ns += now - t0;
    return now < end;
}
static uint64_t deadline(int64_t timeout_ns) { return timeout_ns < 0 ? 0 : os_now_ns() + (uint64_t)timeout_ns + 1; }

// ------------------------------------------------------------------ memory map
typedef struct { uint64_t addr, size; uint32_t type, perm; } Region;
// Sorted, non-overlapping. Physical memory mappings (type 7: nn::os's page allocator maps 64 KB at a time) merge
// with their neighbours and split on partial unmaps, as the kernel's own block list does. Threads map concurrently.
static Region *regions;
static int nregions, cap_regions;
static OsMutex regions_lock = OS_MUTEX_INIT;
static uint64_t heap_size;
uint64_t g_system_resource_size, g_program_id;  // (main64.c, from main.npdm)
uint64_t g_process_core_mask = 0x7;             // (main64.c, from main.npdm: the cores an application may use)
// The scheduler's cores: as many as the application has (Switch 2: 0-5, main.npdm). NX_FOLD_CORES=1: four, a Switch 2
// application's cores 4 and 5 run on 0 and 1 (as eden-nx2 folds them) - Fire Emblem Fortune's Weave's priority-28
// thread of core 4 then waited ~10 ms a frame for core 0, its main thread's: ~44 fps on the battle map
#define NCORE 8
static bool fold_cores(void) {
    static int on = -1;
    if (on < 0) on = getenv("NX_FOLD_CORES") && atoi(getenv("NX_FOLD_CORES")) != 0;
    return on;
}
#define SCHED_MASK(m) (fold_cores() ? (((m) | (m) >> 4) & 0xFull) : (m) & 0xFFull)
int g_default_core;                             // (the process's default core: ideal core -2)
static uint64_t tls_next;
uint64_t kernel_heap_size(void) { return heap_size; }

// Application memory: 3.2 GB as on a Switch 1. NX_APP_MEMORY (game.toml [env]) for a Switch 2 game, which sizes its heap
// from it (Mario Kart World: total - 0x60400000 - used, then a 7.1 GB RootHeap in it); the heap region grows with it.
#define APP_MEMORY_NX1 0xCD500000ull
static uint64_t app_memory(void) {
    static uint64_t v;
    if (!v) { const char *e = getenv("NX_APP_MEMORY"); v = e ? strtoull(e, NULL, 0) : 0; if (!v) v = APP_MEMORY_NX1; }
    return v;
}
static uint64_t heap_region_size(void) { return app_memory() > APP_MEMORY_NX1 ? HEAP_MAX : HEAP_MAX_NX1; }

// Physical memory mapped in the alias region (nn::os's virtual address manager: Smash's allocator), as one span from
// the lowest to the highest mapping so far. Never shrinks: unmapped memory stays committed (region_unmap).
static uint64_t alias_lo = ~0ull, alias_hi;
bool kernel_alias_extent(uint64_t *lo, uint64_t *hi) {
    os_mutex_lock(&regions_lock);
    *lo = alias_lo;
    *hi = alias_hi;
    os_mutex_unlock(&regions_lock);
    return *hi > *lo;
}
// MapPhysicalMemory's memory reads zero. Unmapped memory keeps its old bytes (it stays committed), so the pages mapped
// before are zeroed; a page mapped for the first time is a freshly committed one, zero already - writing it anyway made
// the OS back it at once (Smash maps 1.8 GB while it boots, most of it untouched for a while: 0.6 s of the start).
static uint64_t *alias_used;  // a bit per 4 KB page of the alias region: mapped at some point
// Every mapping of the region marks its pages (region_add: physical, shared and transfer memory, MapMemory - any of
// them may leave bytes behind); MapPhysicalMemory zeroes the marked pages of its range before it maps it.
static void alias_mark(uint64_t addr, uint64_t size) {
    if (addr >= ALIAS_BASE + ALIAS_SIZE || addr + size <= ALIAS_BASE || !size) return;
    uint64_t lo = addr < ALIAS_BASE ? 0 : (addr - ALIAS_BASE) >> 12;
    uint64_t hi = addr + size > ALIAS_BASE + ALIAS_SIZE ? ALIAS_SIZE >> 12 : (addr + size - ALIAS_BASE + 0xFFF) >> 12;
    os_mutex_lock(&regions_lock);
    if (!alias_used) alias_used = calloc(ALIAS_SIZE >> 18, 8);
    for (uint64_t k = lo; k < hi; k++) alias_used[k >> 6] |= 1ull << (k & 63);
    os_mutex_unlock(&regions_lock);
}
// Every page of [addr, addr + size) in the alias region was mapped at some point (so it is committed and the host can
// read it): a texture whose storage runs into pages never mapped yet (chickenrun) is not read from the CPU.
bool kernel_alias_readable(uint64_t addr, uint64_t size) {
    if (addr < ALIAS_BASE || addr + size > ALIAS_BASE + ALIAS_SIZE) return false;
    if (!size) return true;
    uint64_t lo = (addr - ALIAS_BASE) >> 12, hi = (addr + size - ALIAS_BASE + 0xFFF) >> 12;
    bool ok = true;
    os_mutex_lock(&regions_lock);
    for (uint64_t k = lo; k < hi && ok; k++) ok = alias_used && (alias_used[k >> 6] >> (k & 63) & 1);
    os_mutex_unlock(&regions_lock);
    return ok;
}
static void alias_map_zero(uint64_t addr, uint64_t size) {
    if (addr < ALIAS_BASE || addr + size > ALIAS_BASE + ALIAS_SIZE || ((addr | size) & 0xFFF)) {
        kernel_commit(addr, size);
        memset(G2H(addr), 0, size);
        return;
    }
    os_mutex_lock(&regions_lock);
    uint64_t p = (addr - ALIAS_BASE) >> 12, n = size >> 12, end = addr + size;
    int r = 0;  // (regions are sorted; physical-memory ones don't overlap)
    // a page mapped now keeps its bytes: MapPhysicalMemory maps only the unmapped pages of its range (Switch 2 Fire
    // Emblem's heap maps one page, builds its TlsHeapCentral there, then maps the whole heap over it)
#define USED(k) (alias_used && (alias_used[(k) >> 6] >> ((k) & 63) & 1))
#define LIVE(a) (r < nregions && regions[r].type == 7 && regions[r].addr <= (a))
    for (uint64_t i = 0; i < n;) {  // (marked pages are committed: no commit needed to clear them)
        uint64_t a = addr + (i << 12);
        while (r < nregions && regions[r].addr + regions[r].size <= a) r++;
        if (LIVE(a)) {
            uint64_t to = regions[r].addr + regions[r].size;
            i = ((to < end ? to : end) - addr) >> 12;
            continue;
        }
        if (!USED(p + i)) { i++; continue; }
        uint64_t stop = end;  // (the next mapped physical memory)
        for (int k = r; k < nregions && regions[k].addr < end; k++)
            if (regions[k].type == 7) { stop = regions[k].addr; break; }
        uint64_t j = i;
        while (j < n && USED(p + j) && addr + (j << 12) < stop) j++;
        memset(G2H(addr + (i << 12)), 0, (j - i) << 12);
        i = j;
    }
#undef USED
#undef LIVE
    os_mutex_unlock(&regions_lock);
}

// (a frame replay, nvn/capture.c: no game runs) the heap and alias extents the captured frame saw
void kernel_replay_layout(uint64_t heap, uint64_t lo, uint64_t hi) { heap_size = heap; alias_lo = lo; alias_hi = hi; }

static void region_insert(int i, Region r) {  // regions_lock held
    if (nregions == cap_regions) {
        cap_regions = cap_regions ? cap_regions * 2 : 1024;
        regions = realloc(regions, cap_regions * sizeof *regions);
    }
    memmove(&regions[i + 1], &regions[i], (nregions - i) * sizeof *regions);
    regions[i] = r;
    nregions++;
}
static void region_delete(int i) {  // regions_lock held
    memmove(&regions[i], &regions[i + 1], (nregions - i - 1) * sizeof *regions);
    nregions--;
}

static void region_record(uint64_t addr, uint64_t size, uint32_t type, uint32_t perm) {
    os_mutex_lock(&regions_lock);
    int i = 0;
    while (i < nregions && regions[i].addr < addr) i++;
    region_insert(i, (Region){addr, size, type, perm});
    if (type == 7) {  // merge with contiguous physical-memory neighbours
        if (i + 1 < nregions && regions[i + 1].type == 7 && regions[i + 1].perm == perm && addr + size == regions[i + 1].addr) {
            regions[i].size += regions[i + 1].size;
            region_delete(i + 1);
        }
        if (i > 0 && regions[i - 1].type == 7 && regions[i - 1].perm == perm && regions[i - 1].addr + regions[i - 1].size == addr) {
            regions[i - 1].size += regions[i].size;
            region_delete(i);
        }
    }
    os_mutex_unlock(&regions_lock);
}
static void region_add(uint64_t addr, uint64_t size, uint32_t type, uint32_t perm) {
    kernel_commit(addr, size);
    alias_mark(addr, size);
    region_record(addr, size, type, perm);
}

static void region_remove(uint64_t addr) {
    os_mutex_lock(&regions_lock);
    for (int i = 0; i < nregions; i++)
        if (regions[i].addr == addr) { region_delete(i); break; }
    os_mutex_unlock(&regions_lock);
}

// [addr, addr + size) of physical-memory regions is unmapped: trim, split or drop what overlaps it
static void region_unmap(uint64_t addr, uint64_t size) {
    uint64_t end = addr + size;
    os_mutex_lock(&regions_lock);
    for (int i = 0; i < nregions; i++) {
        Region *r = &regions[i];
        uint64_t rend = r->addr + r->size;
        if (r->type != 7 || rend <= addr || r->addr >= end) continue;
        if (r->addr >= addr && rend <= end) { region_delete(i--); continue; }  // inside: gone
        if (r->addr < addr && rend > end) {                                     // around: split in two
            Region tail = {end, rend - end, r->type, r->perm};
            r->size = addr - r->addr;
            region_insert(i + 1, tail);
            break;
        }
        if (r->addr < addr) r->size = addr - r->addr;                           // overlaps the start
        else { r->size = rend - end; r->addr = end; }                            // overlaps the end
    }
    os_mutex_unlock(&regions_lock);
}

static void query_memory(uint64_t addr, uint64_t out) {
    // MemoryInfo: u64 addr, u64 size, u32 type, attr, perm, ipc refs, device refs, pad (0x28 bytes)
    uint64_t base = 0, size = 0;
    uint32_t type = 0, perm = 0;
    uint64_t prev_end = 0;
    int i;
    os_mutex_lock(&regions_lock);
    for (i = 0; i < nregions; i++) {
        Region *r = &regions[i];
        if (addr >= r->addr && addr - r->addr < r->size) { base = r->addr; size = r->size; type = r->type; perm = r->perm; break; }
        if (addr < r->addr) { base = prev_end; size = r->addr - prev_end; break; }
        prev_end = r->addr + r->size;
    }
    if (i == nregions) { base = prev_end; size = AS_END - prev_end; }
    os_mutex_unlock(&regions_lock);
    uint8_t info[0x28] = {0};
    memcpy(info, &base, 8);
    memcpy(info + 8, &size, 8);
    memcpy(info + 0x10, &type, 4);
    memcpy(info + 0x18, &perm, 4);
    memcpy(G2H(out), info, sizeof info);
}

// ------------------------------------------------------------------ threads
static uint64_t next_thread_id = 0x50;
static KThread *g_threads;
static OsCond g_exit_cond = OS_COND_INIT;
static bool g_exited;

// ---- per-core scheduling (Horizon's: one thread at a time on each core)
// Horizon runs one thread at a time per core: by priority, round robin only where a thread yields, and a thread
// that becomes ready preempts a lower-priority one at once. Games share per-core state without locks on that (BotW:
// a sead heap's free list, a ksys::tera::Scene list, corrupted when two threads of a core ran at once). Here every
// guest thread is a host thread, so a guest thread runs guest code only as its core's owner:
// - each core has an owner and a queue of waiting threads (by priority, then first come, as KPriorityQueue); an
//   owner that stops hands the core straight to the best waiter (no barging, so a yield lets equals run first);
// - the owner gives the core up around the SVCs that may block, and around host code that blocks (os_block_hook:
//   HLE waiting for the GPU, frame pacing), taking it back where it holds no host lock (SVC and HLE returns);
// - preemption: a waiting thread of higher priority than the owner suspends it (SuspendThread) - but only while it
//   is in guest code (in_runtime == 0: rt_svc, hle_call and dispatch_slow count themselves in), so it never stops
//   holding a host lock. Parked, it goes back to the front of its priority in the queue and is resumed when the core
//   is handed back to it. An owner caught in the runtime yields at its next safe point (kernel_sched_safepoint).
// NX_CORE_SCHED=0 turns it off (every guest thread free-running, as before).
typedef struct { KThread *owner, *queue; } CoreRun;
static CoreRun g_run[NCORE];
static OsMutex g_run_lock = OS_MUTEX_INIT;  // (a leaf lock: nothing else is taken under it)
static int g_preempt_wanted[NCORE];           // (the best waiting priority per core, 64: none; read without the lock)

static bool core_sched(void) {
    static int on = -1;
    if (on < 0) on = !(getenv("NX_CORE_SCHED") && !strcmp(getenv("NX_CORE_SCHED"), "0"));
    return on;
}

static void run_queue_update(int k) {  // (g_run_lock held)
    __atomic_store_n(&g_preempt_wanted[k], g_run[k].queue ? g_run[k].queue->prio : 64, __ATOMIC_RELAXED);
}

static void run_queue_add(int k, KThread *t, bool front) {  // (by priority; after its equals, or before: preempted)
    KThread **p = &g_run[k].queue;
    while (*p && (front ? (*p)->prio < t->prio : (*p)->prio <= t->prio)) p = &(*p)->rnext;
    t->rnext = *p;
    *p = t;
    run_queue_update(k);
}

static void run_queue_remove(int k, KThread *t) {
    for (KThread **p = &g_run[k].queue; *p; p = &(*p)->rnext)
        if (*p == t) { *p = t->rnext; break; }
    run_queue_update(k);
}

static bool core_free(int i) { return !g_run[i].owner && !g_run[i].queue; }

// A free core of t's affinity other than k, or -1.
static int core_free_for(KThread *t, int k) {
    uint64_t mask = SCHED_MASK(t->affinity & g_process_core_mask);
    for (int i = 0; i < NCORE; i++)
        if (i != k && mask >> i & 1 && core_free(i)) return i;
    return -1;
}

// Core k has nothing to run: take the best thread waiting on another core that may run on k - Horizon schedules a
// thread of another core's queue on an idle core of its affinity. Without it a thread preempted on a core whose new
// owner never gives it up (Pikmin 4's GameThread busy-waiting for loading) waited there for good, holding the mutex
// the loading threads needed, while the other cores idled. g_run_lock held.
static KThread *core_steal(int k) {
    KThread *best = NULL;
    int from = -1;
    for (int i = 0; i < NCORE; i++) {
        if (i == k) continue;
        for (KThread *q = g_run[i].queue; q; q = q->rnext)  // (by priority: the first that may run on k)
            if (SCHED_MASK(q->affinity & g_process_core_mask) >> k & 1) {
                if (!best || q->prio < best->prio) best = q, from = i;
                break;
            }
    }
    if (best) run_queue_remove(from, best);
    return best;
}

// Hand core k to t (from a queue): resumed if it was preempted, woken if it waits in core_enter.
static void core_give(int k, KThread *t) {
    g_run[k].owner = t;
    t->qcore = k;
    if (t->parked) {
        t->parked = false;
        t->run_core = k;
        t->core = k;
        os_thread_resume(t->host);
    } else {
        os_cond_signal(&t->run_cond);
    }
}

// Park the owner o of core k for t, if it is in guest code. g_run_lock held (o can't be holding it: in guest code).
// A free core of o's affinity takes it instead of a park (it goes on running there).
static bool core_preempt(int k, KThread *o, KThread *t) {
    static int off = -1;  // NX_CORE_PREEMPT=0: never suspend an owner (it gives the core up at its SVCs only)
    if (off < 0) off = getenv("NX_CORE_PREEMPT") && !strcmp(getenv("NX_CORE_PREEMPT"), "0");
    if (off) return false;
    // (Horizon doesn't preempt a thread while its user disable count - the u16 at TLS+0x100 - is set: newer SDKs'
    // nn::os light primitives (totk's LightMessageQueue) spin with wfe on a lock taken that way, so a holder parked
    // here left a waiter of its core spinning for good)
    volatile uint16_t *nopreempt = o->tlr ? (volatile uint16_t *)G2H(o->tlr + 0x100) : NULL;
    if (__atomic_load_n(&o->in_runtime, __ATOMIC_SEQ_CST) || (nopreempt && *nopreempt) || !os_thread_suspend(o->host))
        return false;
    if (__atomic_load_n(&o->in_runtime, __ATOMIC_SEQ_CST) || (nopreempt && *nopreempt)) {  // (meanwhile: its safe
        os_thread_resume(o->host);                                                        //  point / a locked spot)
        return false;
    }
    run_queue_remove(k, t);
    g_run[k].owner = t;
    int j = core_free_for(o, k);
    if (j >= 0) {
        g_run[j].owner = o;
        o->run_core = o->core = o->qcore = j;
        os_thread_resume(o->host);
    } else {
        o->parked = true;
        o->qcore = k;
        run_queue_add(k, o, true);
    }
    return true;
}

#define EQUAL_WAIT_NS 1000000  // (how long a thread waits behind a running one of its priority)

// Take a core to run guest code on: a free one of its affinity (its own core first), else wait for its core.
// Never with g_klock or another host lock held (an owner takes them in its SVCs and HLE calls).
static void core_enter(KThread *t) {
    if (!core_sched() || t->run_core >= 0) return;
    os_mutex_lock(&g_run_lock);
    t->core_lost = false;
    int k = fold_cores() ? t->core & 3 : t->core & (NCORE - 1);
    uint64_t mask = SCHED_MASK(t->affinity & g_process_core_mask);
    if (g_run[k].owner || g_run[k].queue) {  // (its core is busy: another of its cores that is free)
        for (int i = 0; i < NCORE; i++)
            if (mask >> i & 1 && !g_run[i].owner && !g_run[i].queue) { k = i; break; }
    }
    uint64_t q0 = 0;
    if (g_run[k].owner || g_run[k].queue) {
        t->qcore = k;
        q0 = os_now_ns();
        run_queue_add(k, t, false);
        while (g_run[t->qcore].owner != t) {  // (qcore: core_give may hand it another core)
            k = t->qcore;
            KThread *o = g_run[k].owner;
            // (an equal that may go on elsewhere moves to a free core, as on Horizon: GRID Autosport's loader spins on
            // the clock for a thread that may run only on the spinner's core)
            // (and one that has kept the core for a while lets its equal by: Zelda's main thread waited 22 ms, each second,
            // for 6 us of work queued behind a long job of the same priority)
            bool gives = o && (o->prio > t->prio ||
                               (o->prio == t->prio && (core_free_for(o, k) >= 0 || os_now_ns() - q0 >= EQUAL_WAIT_NS)));
            if (gives && g_run[k].queue == t && core_preempt(k, o, t)) break;
            int j = core_free_for(t, k);
            if (j >= 0) {  // (a core of its affinity went idle meanwhile)
                run_queue_remove(k, t);
                g_run[j].owner = t;
                t->qcore = j;
                break;
            }
            os_cond_wait(&t->run_cond, &g_run_lock, !o || o->prio < t->prio ? 5000000 : o->prio == t->prio ? EQUAL_WAIT_NS : 200000);
        }
        k = t->qcore;
        {
            static int watched = -1;
            if (watched < 0) watched = getenv("NX_WAITS_THREAD") ? atoi(getenv("NX_WAITS_THREAD")) : 80;
            uint64_t d = os_now_ns() - q0;
            nx_wait_add(NXW_CORE, d);
            if ((int)t->id == watched) nx_wait_add(NXW_CORE_MAIN, d);
            if (t->id < 512) atomic_fetch_add_explicit(&nx_core_wait_tid[t->id], d, memory_order_relaxed);
        }
        {   // NX_LOG_WAITS=<thread id>: that thread's waits for a core, every 5 s ("[corewait]")
            static int want = -2;
            if (want == -2) want = getenv("NX_LOG_WAITS") ? atoi(getenv("NX_LOG_WAITS")) : -1;
            if (want >= 0 && (int)t->id == want) {
                static uint64_t n, ns, mx, last;
                uint64_t now = os_now_ns(), d = now - q0;
                n++; ns += d; if (d > mx) mx = d;
                if (!last) last = now;
                if (now - last >= 5000000000ull) {
                    LOG("[corewait] thread %d: %llu core waits in 5 s, %.1f ms in all, longest %.1f ms\n", want, (unsigned long long)n, ns / 1e6, mx / 1e6);
                    n = ns = mx = 0;
                    last = now;
                }
            }
        }
    } else {
        g_run[k].owner = t;
    }
    t->run_core = k;
    t->core = k;
    os_mutex_unlock(&g_run_lock);
}

static void core_leave(KThread *t) {
    if (t->run_core < 0) return;
    os_mutex_lock(&g_run_lock);
    int k = t->run_core;
    KThread *next = g_run[k].queue;
    if (next) {  // (handed straight over: the best waiter - resumed if it was preempted)
        g_run[k].queue = next->rnext;
        run_queue_update(k);
        core_give(k, next);
    } else if ((next = core_steal(k))) {  // (none: one waiting on another core that may run here)
        core_give(k, next);
    } else {
        g_run[k].owner = NULL;
    }
    t->run_core = -1;
    os_mutex_unlock(&g_run_lock);
}

// A safe point (the owner is in the runtime): yield to a higher-priority thread waiting for this core, and take a
// core back if host code gave it up.
void kernel_sched_safepoint(void) {
    KThread *t = t_cur;
    if (!t || !core_sched()) return;
    if (t->run_core >= 0 && __atomic_load_n(&g_preempt_wanted[t->run_core], __ATOMIC_RELAXED) < t->prio) {
        core_leave(t);
        core_enter(t);
    } else if (t->core_lost) {
        core_enter(t);
    }
}

// WFE (tools/lifter.py): a spin-wait for a lock another thread holds - newer SDKs' nn::os light primitives spin on
// it, with preemption held off (TLS+0x100), and on the console WFE sleeps until the holder lets go. Here the spinner
// owned its emulated core meanwhile, and a holder or anything else queued for that core waited - totk's boot: its
// threads waited seconds for cores while loading. So a WFE with a thread waiting for this core hands the core over
// and queues for it again (after its equals); with none, a host yield.
void rt_wfe(Cpu *c) {
    (void)c;
    KThread *t = t_cur;
    if (!t) return;
    kernel_runtime_enter();
    int k = t->run_core;
    if (core_sched() && k >= 0 && __atomic_load_n(&g_run[k].queue, __ATOMIC_RELAXED)) {
        core_leave(t);
        core_enter(t);
    } else {
        os_yield();
    }
    kernel_runtime_leave();
}

// The runtime entered / left on a guest thread (rt_svc, hle_call, dispatch_slow): it is not preempted inside.
void kernel_runtime_enter(void) { if (t_cur) __atomic_add_fetch(&t_cur->in_runtime, 1, __ATOMIC_SEQ_CST); }
void kernel_runtime_leave(void) { if (t_cur) __atomic_sub_fetch(&t_cur->in_runtime, 1, __ATOMIC_SEQ_CST); }

// os_block_hook: host code is about to block on this thread (a host condition / sleep): give the core up; it is
// taken back at the next safe point (kernel_sched_safepoint: the HLE call's return, the next SVC).
static void core_block_hook(void) {
    KThread *t = t_cur;
    if (t && t->run_core >= 0) {
        core_leave(t);
        t->core_lost = true;
    }
}

static bool svc_may_block(uint32_t imm) {
    switch (imm) {
    case 0x0A: case 0x0B: case 0x0F: case 0x18: case 0x1A: case 0x1C: case 0x21: case 0x22: case 0x34: return true;
    default: return false;
    }
}

static void thread_main(void *arg) {
    KThread *t = arg;
    t_cur = t;
    {   // which guest thread this host thread runs (nx.py run --prof's thread list, NX_LOG_WAITS=<id>, debuggers)
        char nm[48];
        snprintf(nm, sizeof nm, "guest %llu prio %d core %d", (unsigned long long)t->id, t->prio, t->ideal);
        os_thread_set_name(nm);
    }
    if (!getenv("NX_NO_URGENT")) os_thread_set_urgent();  // (macOS: else the efficiency cores and late wake-ups)
    os_crash_handler_install();
    int up = 0;  // (thread_start may have set 2 already when it did not wait for us: a plain store of 1 would overwrite it
                 // and this thread would wait for a 2 that never comes - the game hung at start)
    if (__atomic_compare_exchange_n(&t->host_up, &up, 1, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        while (__atomic_load_n(&t->host_up, __ATOMIC_ACQUIRE) == 1) os_yield();  // (until thread_start armed it)
    t->in_runtime = 1;
    core_enter(t);
    t->in_runtime = 0;
    if (!setjmp(t->unwind)) guest_call(&t->cpu, t->entry);
    t->in_runtime = 1;  // (ExitThread longjmps here from inside rt_svc: still counted in)
    core_leave(t);
    os_mutex_lock(&g_klock);
    t->finished = true;
    kernel_signal(&t->obj);
    tlr_release(t);
    os_mutex_unlock(&g_klock);
    t_cur = NULL;
}

static void stall_watch(void *arg);
static KThread *thread_new(uint64_t entry, uint64_t arg, uint64_t stack_top, int prio, int core) {
    static bool watch_started;
    if (!watch_started) {
        watch_started = true;
        const char *e = getenv("NX_LOG_STALL");
        if (e && atoi(e) > 0) os_thread_create(stall_watch, (void *)(uintptr_t)atoi(e), 1 << 20);
    }
    KThread *t = calloc(1, sizeof *t);
    t->obj.type = KOBJ_THREAD;
    t->entry = entry;
    t->prio = prio;
    t->ideal = core < 0 ? g_default_core : core;  // (-2: the process's default core)
    t->affinity = 1ull << t->ideal;
    t->core = t->ideal;
    t->run_core = -1;
    t->cpu.x[0] = arg;
    t->cpu.sp = stack_top & ~15ull;
    if (g_arm32) arm32_thread(&t->cpu);
    t->cpu.excl_addr = ~0ull;
    {   // NX_FPCR_INIT=<hex>: the FPCR every new guest thread starts with (default 0). FZ is bit 24 (0x1000000): the console's
        // threads may start with flush-to-zero on; a thread that never sets FPCR itself then runs with it
        static uint64_t init = ~0ull;
        if (init == ~0ull) { const char *e = getenv("NX_FPCR_INIT"); init = e ? strtoull(e, NULL, 16) & 0x7c00000ull : 0; }
        t->cpu.fpcr = init;
    }
    os_mutex_lock(&g_klock);
    t->id = next_thread_id++;
    if (tls_nfree) {
        t->tlr = tls_free[--tls_nfree];
    } else {
        t->tlr = tls_next;
        tls_next += 0x200;
        if (tls_next > TLS_BASE + TLS_SIZE) FATAL("out of thread local regions\n");
    }
    t->anext = g_threads;
    g_threads = t;
    os_mutex_unlock(&g_klock);
    memset(G2H(t->tlr), 0, 0x200);
    t->cpu.tpidrro = t->tlr;
    t->cpu.thread = t;
    return t;
}

static void thread_start(KThread *t) {
    t->started = true;
#ifdef NX_CPU_NCE  // (the guest runs on its own stack: the host's is for host code only - iOS has little address space)
    t->host = os_thread_create(thread_main, t, 16ull << 20);
#else
    t->host = os_thread_create(thread_main, t, 256ull << 20);  // guest recursion runs on the host stack
#endif
    // (NX_WATCH / NX_BREAK) the debug registers of a thread that has not reached user mode yet can be reset when it
    // does: set them once it runs
    static int dbg = -1;
    if (dbg < 0) dbg = getenv("NX_WATCH") || getenv("NX_BREAK");
    if (dbg)
        while (!__atomic_load_n(&t->host_up, __ATOMIC_ACQUIRE)) os_yield();
    os_watch_thread(t->host);
    __atomic_store_n(&t->host_up, 2, __ATOMIC_RELEASE);
}

KThread *kernel_create_main_thread(uint64_t entry, uint64_t stack_size, int prio) {
    stack_size = (stack_size + 0xFFF) & ~0xFFFull;
    uint64_t stack = STACK_BASE + STACK_SIZE - stack_size;
    region_add(stack, stack_size, 0xB, 3);
    KThread *t = thread_new(entry, 0, stack + stack_size, prio, 0);
    t->handle = kernel_new_handle(&t->obj);
    ST32(t->tlr + 0x110, t->handle);  // (see CreateThread)
    return t;
}

void kernel_run_main(KThread *t, uint64_t x0, uint64_t x1, uint64_t x2, uint64_t x3) {
    t->cpu.x[0] = x0; t->cpu.x[1] = x1; t->cpu.x[2] = x2; t->cpu.x[3] = x3;
    thread_start(t);
}

void kernel_wait_exit(void) {
    os_mutex_lock(&g_klock);
    while (!g_exited) os_cond_wait(&g_exit_cond, &g_klock, -1);
    os_mutex_unlock(&g_klock);
}

Cpu *kernel_current_cpu(void) { return t_cur ? &t_cur->cpu : NULL; }
KThread *kernel_current_thread(void) { return t_cur; }

// ------------------------------------------------------------------ mutex / condvar (Horizon semantics)
// Mutex word: owner handle | WAITERS_BIT. Waiting threads are handed ownership.
static uint32_t *u32p(uint64_t a) { return (uint32_t *)G2H(a); }
static KThread *g_waitlist;

static bool mutex_acquire_or_mark(uint64_t m, uint32_t tag) {
    for (;;) {
        uint32_t v = __atomic_load_n(u32p(m), __ATOMIC_SEQ_CST);
        if (v == 0) {
            if (__atomic_compare_exchange_n(u32p(m), &v, tag, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) return true;
        } else if ((v & WAITERS_BIT) ||
                   __atomic_compare_exchange_n(u32p(m), &v, v | WAITERS_BIT, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
            return false;
        }
    }
}

static void mutex_release(uint64_t addr) {  // g_klock held
    KThread *next = NULL;
    int count = 0;
    for (KThread *t = g_waitlist; t; t = t->wnext)
        if (t->wait_kind == WAIT_MUTEX && t->wait_addr == addr) {
            if (!next || t->prio < next->prio) next = t;
            count++;
        }
    if (!next) {
        __atomic_store_n(u32p(addr), 0, __ATOMIC_SEQ_CST);
        return;
    }
    __atomic_store_n(u32p(addr), next->wait_tag | (count > 1 ? WAITERS_BIT : 0), __ATOMIC_SEQ_CST);
    next->wait_kind = WAIT_NONE;
    next->wait_result = R_OK;
    wake(next);
}

static void waitlist_add(KThread *t) {  // (at the end: wakers pick by priority, then the longest waiting - Horizon's)
    KThread **p = &g_waitlist;
    while (*p) p = &(*p)->wnext;
    t->wnext = NULL;
    *p = t;
}
static void waitlist_remove(KThread *t) {
    for (KThread **p = &g_waitlist; *p; p = &(*p)->wnext)
        if (*p == t) { *p = t->wnext; return; }
}

// NX_LOG_WAITS=<thread id>: that thread's blocking waits by their guest caller (lr), every 5 s: count, total and
// longest ms, the wait kind and how they ended (timeout / woken) - where a thread that should be busy spends its time.
typedef struct { uint64_t lr, n, ns, max_ns, timeouts; int kind; } WaitStat;
static void wait_stat(KThread *t, uint64_t ns, bool timed_out) {
    // NX_LOG_WAITS=<thread id>[,<id>...] (up to 4): each one's waits by kind and guest caller, every 5 s
    static int wants[4], nwant = -1;
    if (nwant < 0) {
        nwant = 0;
        for (const char *e = getenv("NX_LOG_WAITS"); e && *e && nwant < 4; e = strchr(e, ',') ? strchr(e, ',') + 1 : NULL)
            wants[nwant++] = atoi(e);
    }
    int slot = 0;
    while (slot < nwant && wants[slot] != (int)t->id) slot++;
    if (slot == nwant) return;
    int want = wants[slot];
    static WaitStat tabs[4][64];
    static int nts[4];
    static uint64_t t0s[4], lasts[4];
    WaitStat *tab = tabs[slot];
    int nt = nts[slot];
    uint64_t t0 = t0s[slot], last = lasts[slot];
    uint64_t lr = t->last_svc_lr;
    int i = 0;
    while (i < nt && !(tab[i].lr == lr && tab[i].kind == t->wait_kind)) i++;
    if (i == nt && nt < 64) tab[nt++] = (WaitStat){.lr = lr, .kind = t->wait_kind};
    if (i < nt) { tab[i].n++; tab[i].ns += ns; if (ns > tab[i].max_ns) tab[i].max_ns = ns; tab[i].timeouts += timed_out; }
    uint64_t now = os_now_ns();
    if (!t0) t0 = last = now;
    if (now - last >= 5000000000ull) {
        uint64_t tot = 0;
        for (int k = 0; k < nt; k++) tot += tab[k].ns;
        LOG("[waits] thread %d, last 5 s: %.0f ms of %.0f ms blocked\n", want, tot / 1e6, (now - last) / 1e6);
        for (int rep = 0; rep < 6; rep++) {  // (the six biggest)
            int b = -1;
            for (int k = 0; k < nt; k++) if (tab[k].n && (b < 0 || tab[k].ns > tab[b].ns)) b = k;
            if (b < 0) break;
            LOG("[waits]   %7.1f ms in %5llu waits (max %.1f ms, %llu timeouts) kind %d from guest %llx\n", tab[b].ns / 1e6, (unsigned long long)tab[b].n,
                tab[b].max_ns / 1e6, (unsigned long long)tab[b].timeouts, tab[b].kind, (unsigned long long)tab[b].lr);
            tab[b].n = 0;
        }
        nt = 0;
        last = now;
    }
    nts[slot] = nt, t0s[slot] = t0, lasts[slot] = last;
}

// NX_LOG_STALL=<ms>: a guest thread that has waited for a mutex (or a condition variable's mutex) that long is reported
// once per wait while it still waits - the waiter, the lock word's owner, and every thread (kernel_dump_threads, the
// owner's guest backtrace): who holds the main thread up when the whole process stands idle.
void kernel_dump_threads(void);
static void stall_watch(void *arg) {
    uint64_t lim = (uint64_t)(uintptr_t)arg * 1000000ull;
    os_thread_set_name("stall watch");
    for (;;) {
        os_sleep_ns(50000000);
        os_mutex_lock(&g_klock);
        uint64_t now = os_now_ns();
        for (KThread *t = g_waitlist; t; t = t->wnext) {
            if (t->wait_kind != WAIT_MUTEX || now - t->wait_since < lim || t->stall_noted == t->wait_since) continue;
            t->stall_noted = t->wait_since;
            uint32_t word = LD32(t->wait_addr), owner_h = word & ~WAITERS_BIT;
            KThread *o = NULL;
            for (KThread *k = g_threads; k; k = k->anext) if (k->handle == owner_h) o = k;
            uint64_t off = 0;
            const char *s = loader_symbol_at(t->last_svc_lr, &off);
            LOG("[stall] thread %llu has waited %.0f ms for the lock at %llx (from %s+%llx); its owner: handle %x = thread %lld\n",
                (unsigned long long)t->id, (now - t->wait_since) / 1e6, (unsigned long long)t->wait_addr, s ? s : "?",
                (unsigned long long)off, owner_h, o ? (long long)o->id : -1LL);
            kernel_dump_threads();
            if (o && o != t) {
                LOG("[stall] the owner's guest stack (its registers as of its last system call):\n");
                rt_guest_backtrace(&o->cpu);
            }
        }
        os_mutex_unlock(&g_klock);
    }
}

static uint32_t block_current(int64_t timeout_ns) {  // g_klock held
    KThread *t = t_cur;
    uint64_t end = deadline(timeout_ns);
    uint64_t blocked_at = os_now_ns();
    t->wait_since = blocked_at;
    waitlist_add(t);
    while (t->wait_kind != WAIT_NONE) {
        // (CancelSynchronization is for WaitSynchronization alone, as on Horizon: it stays pending through a mutex, condition
        // variable or address wait. Answering one here aborted Mario Kart World's video thread in its condition variable.)
        // (a wake that raced the timeout - while this thread waited to get g_klock back - wins: a condvar signal may
        // have handed it the mutex, and reporting a timeout then makes nn::os enter that mutex a second time)
        if (!kwait(end) && end && t->wait_kind != WAIT_NONE) {
            t->wait_kind = WAIT_NONE;
            t->wait_result = R_TIMEOUT;
            break;
        }
    }
    waitlist_remove(t);
    wait_stat(t, os_now_ns() - blocked_at, t->wait_result == R_TIMEOUT);
    return t->wait_result;
}

static uint32_t svc_arbitrate_lock(uint32_t owner, uint64_t addr, uint32_t tag) {
    os_mutex_lock(&g_klock);
    uint32_t v = __atomic_load_n(u32p(addr), __ATOMIC_SEQ_CST);
    if (v != (owner | WAITERS_BIT)) {
        os_mutex_unlock(&g_klock);
        return R_OK;
    }
    KThread *t = t_cur;
    t->wait_kind = WAIT_MUTEX;
    t->wait_addr = addr;
    t->wait_tag = tag;
    uint32_t r = block_current(-1);
    os_mutex_unlock(&g_klock);
    return r == R_CANCELLED ? R_OK : r;
}

static uint32_t svc_arbitrate_unlock(uint64_t addr) {
    os_mutex_lock(&g_klock);
    mutex_release(addr);
    os_mutex_unlock(&g_klock);
    return R_OK;
}

static uint32_t svc_wait_process_wide_key(uint64_t mutex, uint64_t key, uint32_t tag, int64_t timeout) {
    os_mutex_lock(&g_klock);
    KThread *t = t_cur;
    // The key's "has waiters" first, then the mutex (Horizon's order): nn::os's Signal / Broadcast read the key in
    // guest code and skip the SVC while it is 0. Released first, a signaller on another core took the free mutex,
    // signalled and saw 0 before this store - the wakeup was lost, and an nn::os event then stayed signalled with its
    // waiter asleep (SignalEvent skips an event already signalled): Chicken Run's RenderThread, the game stopped
    // presenting 30-130 s in.
    __atomic_store_n(u32p(key), 1, __ATOMIC_SEQ_CST);
    mutex_release(mutex);
    t->wait_kind = WAIT_CONDVAR;
    t->wait_addr = key;
    t->wait_mutex = mutex;
    t->wait_tag = tag;
    // Timed out / cancelled: return without the mutex, as Horizon does - nn::os (InternalConditionVariableImpl-
    // ByHorizon::TimedWait) then enters the critical section itself. Taking it here as well made that Enter wait on
    // its own thread forever (Fire Emblem: Three Houses hung at boot).
    uint32_t r = block_current(timeout);
    os_mutex_unlock(&g_klock);
    return r;
}

static void svc_signal_process_wide_key(uint64_t key, int32_t count) {
    os_mutex_lock(&g_klock);
    int woken = 0;
    bool any_left = false;
    for (;;) {
        if (count > 0 && woken >= count) break;
        KThread *best = NULL;
        for (KThread *t = g_waitlist; t; t = t->wnext)
            if (t->wait_kind == WAIT_CONDVAR && t->wait_addr == key && (!best || t->prio < best->prio)) best = t;
        if (!best) break;
        woken++;
        best->wait_result = R_OK;
        if (mutex_acquire_or_mark(best->wait_mutex, best->wait_tag)) {
            best->wait_kind = WAIT_NONE;
            wake(best);
        } else {
            best->wait_kind = WAIT_MUTEX;
            best->wait_addr = best->wait_mutex;
        }
    }
    for (KThread *t = g_waitlist; t; t = t->wnext)
        if (t->wait_kind == WAIT_CONDVAR && t->wait_addr == key) any_left = true;
    if (!any_left) __atomic_store_n(u32p(key), 0, __ATOMIC_SEQ_CST);
    os_mutex_unlock(&g_klock);
}

// ------------------------------------------------------------------ address arbiter
enum { ARB_WAIT_LESS = 0, ARB_DEC_WAIT_LESS = 1, ARB_WAIT_EQ = 2, ARB_WAIT_EQ64 = 3 };  // (3: nn::os::WaitForAddress, std::atomic::wait)
enum { ARB_SIGNAL = 0, ARB_SIGNAL_INC_EQ = 1, ARB_SIGNAL_MOD_EQ = 2 };

static uint32_t svc_wait_for_address(uint64_t addr, uint32_t type, int64_t value64, int64_t timeout) {
    int32_t value = (int32_t)value64;
    os_mutex_lock(&g_klock);
    int32_t cur = (int32_t)__atomic_load_n(u32p(addr), __ATOMIC_SEQ_CST);
    bool wait;
    if (type == ARB_WAIT_LESS) wait = cur < value;
    else if (type == ARB_DEC_WAIT_LESS) {  // (atomic: the guest updates the word with its own atomics, without g_klock)
        while ((wait = cur < value) && !__atomic_compare_exchange_n(u32p(addr), (uint32_t *)&cur, (uint32_t)(cur - 1),
                                                                    false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {}
    } else if (type == ARB_WAIT_EQ) wait = cur == value;
    else if (type == ARB_WAIT_EQ64) wait = (int64_t)__atomic_load_n((uint64_t *)u32p(addr), __ATOMIC_SEQ_CST) == value64;
    else { os_mutex_unlock(&g_klock); return R_INVALID_ENUM; }
    if (!wait) { os_mutex_unlock(&g_klock); return R_INVALID_STATE; }
    if (timeout == 0) { os_mutex_unlock(&g_klock); return R_TIMEOUT; }
    t_cur->wait_kind = WAIT_ARBITER;
    t_cur->wait_addr = addr;
    uint32_t r = block_current(timeout);
    os_mutex_unlock(&g_klock);
    return r;
}

static int arbiter_wake(uint64_t addr, int32_t count) {  // (by priority, then in wait order: Horizon's)
    int woken = 0;
    while (count <= 0 || woken < count) {
        KThread *best = NULL;
        for (KThread *t = g_waitlist; t; t = t->wnext)
            if (t->wait_kind == WAIT_ARBITER && t->wait_addr == addr && (!best || t->prio < best->prio)) best = t;
        if (!best) break;
        best->wait_kind = WAIT_NONE;
        best->wait_result = R_OK;
        wake(best);
        woken++;
    }
    return woken;
}

// Compare-and-swap the arbiter word: Horizon's UpdateIfEqual. The guest changes it with its own atomics without
// g_klock, so a load-then-store lost those updates (counts went wrong).
static bool arbiter_update_if_equal(uint64_t addr, int32_t value, int32_t nv) {
    uint32_t expect = (uint32_t)value;
    return __atomic_compare_exchange_n(u32p(addr), &expect, (uint32_t)nv, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}

static uint32_t svc_signal_to_address(uint64_t addr, uint32_t type, int32_t value, int32_t count) {
    os_mutex_lock(&g_klock);
    uint32_t r = R_OK;
    if (type == ARB_SIGNAL) {
        arbiter_wake(addr, count);
    } else if (type == ARB_SIGNAL_INC_EQ) {
        if (!arbiter_update_if_equal(addr, value, value + 1)) r = R_INVALID_STATE;
        else arbiter_wake(addr, count);
    } else if (type == ARB_SIGNAL_MOD_EQ) {
        int waiting = 0;
        for (KThread *t = g_waitlist; t; t = t->wnext)
            if (t->wait_kind == WAIT_ARBITER && t->wait_addr == addr) waiting++;
        int32_t nv;
        if (count <= 0) nv = waiting > 0 ? value - 2 : value + 1;
        else nv = waiting == 0 ? value + 1 : (waiting <= count ? value - 1 : value);
        if (!arbiter_update_if_equal(addr, value, nv)) r = R_INVALID_STATE;
        else arbiter_wake(addr, count);
    } else {
        r = R_INVALID_ENUM;
    }
    os_mutex_unlock(&g_klock);
    return r;
}

// ------------------------------------------------------------------ wait synchronization
static uint32_t svc_wait_synchronization(uint64_t handles_ptr, int32_t count, int64_t timeout, int32_t *index) {
    os_mutex_lock(&g_klock);
    uint64_t end = deadline(timeout);
    KThread *t = t_cur;
    uint32_t r;
    for (;;) {
        for (int i = 0; i < count; i++) {
            KObject *o = handle_get(LD32(handles_ptr + 4 * i));
            if (!o) { r = R_INVALID_HANDLE; goto out; }
            if (o->signaled) { *index = i; r = R_OK; goto out; }
        }
        if (t->cancel) { t->cancel = false; r = R_CANCELLED; goto out; }
        if (timeout == 0) { r = R_TIMEOUT; goto out; }
        t->in_sync_wait = true;
        t->snext = g_syncwaiters;
        g_syncwaiters = t;
        bool ok = kwait(end);
        for (KThread **p = &g_syncwaiters; *p; p = &(*p)->snext)
            if (*p == t) { *p = t->snext; break; }
        t->in_sync_wait = false;
        if (!ok && end) { r = R_TIMEOUT; goto out; }
    }
out:
    os_mutex_unlock(&g_klock);
    return r;
}

// ------------------------------------------------------------------ SVC dispatch
// AArch64 register layout: arguments in x0.. (the output pointer's x0 reused for an input), outputs from x1 up.
static void svc_impl(Cpu *c, uint32_t imm, uint64_t pc);

static void svc_traced(Cpu *c, uint32_t imm, uint64_t pc);

static void svc_run(Cpu *c, uint32_t imm, uint64_t pc) {
    KThread *t = t_cur;
    if (t) __atomic_add_fetch(&t->in_runtime, 1, __ATOMIC_SEQ_CST);  // (not preempted in the runtime)
    if (t && (t->run_core >= 0 || t->core_lost) && core_sched()) {
        // (a yield - SleepThread <= 0 - is for equals, as on Horizon: when only lower priorities wait, the thread goes on.
        // Zelda's PlacementMgr yields up to 1,900 times a frame: each one woke a lower thread, only to stop it again)
        if (imm == 0x0B && (int64_t)c->x[0] <= 0 && t->run_core >= 0 &&
            __atomic_load_n(&g_preempt_wanted[t->run_core], __ATOMIC_RELAXED) > t->prio) {
            os_yield();
            __atomic_sub_fetch(&t->in_runtime, 1, __ATOMIC_SEQ_CST);
            return;
        }
        if (svc_may_block(imm)) {  // (the core's other threads run meanwhile; a yield (SleepThread <= 0) queues it
            core_leave(t);         //  behind its equals: core_leave hands the core to a waiter first)
            t->core_lost = false;
            svc_traced(c, imm, pc);
            core_enter(t);  // (its core now: SetThreadCoreMask may have moved it)
            __atomic_sub_fetch(&t->in_runtime, 1, __ATOMIC_SEQ_CST);
            return;
        }
        kernel_sched_safepoint();
    }
    svc_traced(c, imm, pc);
    if (t) __atomic_sub_fetch(&t->in_runtime, 1, __ATOMIC_SEQ_CST);
}

void rt_svc(Cpu *c, uint32_t imm, uint64_t pc) {
    if (!g_arm32) { svc_run(c, imm, pc); return; }
    uint64_t in[6];
    memcpy(in, c->x, sizeof in);
    arm32_svc_in(imm, c);
    svc_run(c, imm, pc);
    arm32_svc_out(imm, c, in);
}

// (debug, feedback.c find_f32) calls fn(address, size) for every writable guest region
void kernel_each_writable(void (*fn)(uint64_t addr, uint64_t size)) {
    os_mutex_lock(&regions_lock);
    for (int i = 0; i < nregions; i++) {
        Region r = regions[i];
        if (!(r.perm & 2) || r.size > (8ull << 30)) continue;
        fn(r.addr, r.size);
    }
    os_mutex_unlock(&regions_lock);
}

// NX_DUMP_GUEST=<present count>[,<count>...]: at each of those frames, every writable region of guest memory (the heap,
// stacks, TLS, .data/.bss) as runs {u64 address, u64 size, bytes} into build/guest_<count>.bin - the game's CPU-side state
// (a frame capture holds only the pages the GPU read). tools/guestmem.py searches such a dump.
static void guest_dump_write(const char *path, uint64_t now);
// NX_DUMP_WHEN=<addr>:<lo>:<hi>[:<n>] (address hex): an event instead of a frame - loading is timed, so the same moment
// falls on a different frame each run (only the heap layout repeats). Once the float at addr has been in [lo, hi],
// the first frame it isn't: build/guest_when_a.bin, and n frames later (default 12) build/guest_when_b.bin. E.g. a
// character's height leaving its spawn value: the frame its physics starts, and just after.
static void guest_dump_when(uint64_t now) {
    static int init, phase;  // phase 0: waiting for the range, 1: in it, 2: left (a written), 3: done
    static uint64_t addr, n = 12, left;
    static float lo, hi;
    if (!init) {
        init = 1;
        const char *e = getenv("NX_DUMP_WHEN");
        if (!e) { phase = 3; return; }
        addr = strtoull(e, (char **)&e, 16);
        if (*e == ':') lo = strtof(e + 1, (char **)&e);
        if (*e == ':') hi = strtof(e + 1, (char **)&e);
        if (*e == ':') n = strtoull(e + 1, NULL, 10);
    }
    if (phase == 3 || !os_readable(addr, 4)) return;
    float v = *(volatile float *)(uintptr_t)addr;
    bool in = v >= lo && v <= hi;
    if (phase == 0 && in) phase = 1;
    else if (phase == 1 && !in) {
        LOG("[dump] %llx left [%g, %g] at frame %llu: %g\n", (unsigned long long)addr, (double)lo, (double)hi,
            (unsigned long long)now, (double)v);
        guest_dump_write("build/guest_when_a.bin", now);
        left = now;
        phase = 2;
    } else if (phase == 2 && now >= left + n) {
        guest_dump_write("build/guest_when_b.bin", now);
        phase = 3;
    }
}

static void guest_dump_maybe(void) {
    static int init;
    static uint64_t at[8];
    static int nat, done;
    if (!init) {
        init = 1;
        const char *e = getenv("NX_DUMP_GUEST");
        for (; e && *e && nat < 8; nat++) {
            at[nat] = strtoull(e, (char **)&e, 10);
            if (*e == ',') e++;
        }
    }
    extern uint64_t renderer_present_count(void);
    uint64_t now = renderer_present_count();
    static uint64_t when_frame = ~0ull;
    uint64_t seen = __atomic_load_n(&when_frame, __ATOMIC_RELAXED);
    if (now != seen && __atomic_compare_exchange_n(&when_frame, &seen, now, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
        guest_dump_when(now);  // (once a frame, one thread)
    if (done >= nat) return;
    if (now < at[done]) return;
    char path[256];
    snprintf(path, sizeof path, "build/guest_%llu.bin", (unsigned long long)at[done++]);
    guest_dump_write(path, now);
}

static void guest_dump_write(const char *path, uint64_t now) {
    FILE *f = fopen(path, "wb");
    if (!f) { LOG("[dump] cannot write %s\n", path); return; }
    uint64_t total = 0;
    os_mutex_lock(&regions_lock);
    for (int i = 0; i < nregions; i++) {
        Region r = regions[i];
        if (!(r.perm & 2) || r.size > (8ull << 30)) continue;
        uint64_t hdr[2] = {r.addr, r.size};
        fwrite(hdr, sizeof hdr, 1, f);
        fwrite((const void *)(uintptr_t)r.addr, 1, r.size, f);  // (guest addresses are host addresses)
        total += r.size;
    }
    os_mutex_unlock(&regions_lock);
    fclose(f);
    LOG("[dump] guest memory at frame %llu (%llu MB) -> %s\n", (unsigned long long)now, (unsigned long long)(total >> 20), path);
}

static void svc_traced(Cpu *c, uint32_t imm, uint64_t pc) {
    if (t_cur) { t_cur->last_svc = imm; t_cur->last_svc_lr = c->x[30]; }
    guest_dump_maybe();
#if defined(__x86_64__) || defined(_M_X64)
    {   // NX_FTZ=1: the host's FP flushes denormals (MXCSR FTZ | DAZ) on every guest thread, as the guest's FPCR.FZ does on
        // the console (BotW's threads run with FZ set); the native FP lowering does not model FZ. An A/B for what only
        // shows up when values go tiny
        static int on = -1;
        if (on < 0) on = getenv("NX_FTZ") != NULL;
        if (on) {
            unsigned int m;
            __asm__ volatile("stmxcsr %0" : "=m"(m));
            if ((m & 0x8040u) != 0x8040u) { m |= 0x8040u; __asm__ volatile("ldmxcsr %0" :: "m"(m)); }
        }
    }
#endif
    {   // NX_LOG_FPCR=1: each distinct FPCR a guest thread runs with, at its system calls (FZ = bit 24: the guest flushes
        // denormals, which the native FP lowering does not model; RMode = bits 22-23, DN = bit 25)
        static int on = -1;
        if (on < 0) on = getenv("NX_LOG_FPCR") != NULL;
        if (on && t_cur) {  // (per thread: its first FPCR, and each change after that)
            if (!t_cur->last_fpcr) t_cur->last_fpcr = ~0ull;  // (calloc'ed: 0 means "not seen yet")
            uint64_t now = c->fpcr + 1;  // (stored +1 so that an FPCR of 0 is distinguishable from "none yet")
            if (t_cur->last_fpcr != now) {
                LOG("[fpcr] thread %u (entry %llx): FPCR %#llx (FZ %d, DN %d, RMode %d) at svc %#x, pc %llx%s\n", t_cur->id,
                    (unsigned long long)t_cur->entry, (unsigned long long)c->fpcr, (int)((c->fpcr >> 24) & 1),
                    (int)((c->fpcr >> 25) & 1), (int)((c->fpcr >> 22) & 3), (unsigned)imm, (unsigned long long)pc,
                    t_cur->last_fpcr == ~0ull ? " (first system call)" : " (changed)");
                t_cur->last_fpcr = now;
            }
        }
    }
    {   // NX_SVC_STATS=1: every 5 s the svcs by number - calls per second and how long they took (all threads), the
        // cost of the kernel emulation (g_klock, host waits) as the game's task system drives it
        static int on = -1;
        if (on < 0) on = getenv("NX_SVC_STATS") != NULL;
        if (on) {
            static uint64_t calls[256], ns[256], t_last;
            uint64_t t0 = os_now_ns();
            svc_impl(c, imm, pc);
            uint64_t t1 = os_now_ns();
            __atomic_fetch_add(&calls[imm & 255], 1, __ATOMIC_RELAXED);
            __atomic_fetch_add(&ns[imm & 255], t1 - t0, __ATOMIC_RELAXED);
            uint64_t last = __atomic_load_n(&t_last, __ATOMIC_RELAXED);
            if (!last) __atomic_store_n(&t_last, t1, __ATOMIC_RELAXED);
            else if (t1 - last >= 5000000000ull && __atomic_compare_exchange_n(&t_last, &last, t1, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
                LOG("[svcstat] last %.1f s:", (t1 - last) / 1e9);
                for (int k = 0; k < 256; k++) {
                    uint64_t n = __atomic_exchange_n(&calls[k], 0, __ATOMIC_RELAXED), d = __atomic_exchange_n(&ns[k], 0, __ATOMIC_RELAXED);
                    if (n > 200) LOG(" %02x:%llu/s(%.0f ms)", k, (unsigned long long)(n * 1000000000ull / (t1 - last)), d / 1e6);
                }
                LOG("\n");
            }
            return;
        }
    }
    static int trace = -1;
    if (trace < 0) trace = getenv("NX_TRACE_SVC") != NULL;
    if (!trace) { svc_impl(c, imm, pc); return; }
    uint64_t in[6] = {c->x[0], c->x[1], c->x[2], c->x[3], c->x[4], c->x[5]};
    svc_impl(c, imm, pc);
    LOG("[svc] t%llu %02x(%llx, %llx, %llx, %llx, %llx, %llx) -> %llx %llx %llx  @%llx\n",
        (unsigned long long)(t_cur ? t_cur->id : 0), imm, (unsigned long long)in[0], (unsigned long long)in[1],
        (unsigned long long)in[2], (unsigned long long)in[3], (unsigned long long)in[4], (unsigned long long)in[5],
        (unsigned long long)c->x[0], (unsigned long long)c->x[1], (unsigned long long)c->x[2], (unsigned long long)pc);
}

static void svc_impl(Cpu *c, uint32_t imm, uint64_t pc) {
    uint64_t *x = c->x;
    switch (imm) {
    case 0x01: {  // SetHeapSize(_, size) -> x1 address
        uint64_t size = x[1];
        if (size > heap_region_size()) { x[0] = R_OUT_OF_RESOURCE; break; }
        os_mutex_lock(&g_klock);
        heap_size = size;
        region_remove(HEAP_BASE);
        if (size) region_add(HEAP_BASE, size, 5, 3);
        os_mutex_unlock(&g_klock);
        LOG("[kernel] SetHeapSize %llx\n", (unsigned long long)size);
        x[0] = R_OK;
        x[1] = HEAP_BASE;
        break;
    }
    case 0x02: case 0x03: x[0] = R_OK; break;  // SetMemoryPermission / SetMemoryAttribute
    case 0x04:  // MapMemory(dst, src, size): src is inaccessible while mapped, so copying is equivalent
        kernel_commit(x[0], x[2]);
        memcpy(G2H(x[0]), G2H(x[1]), x[2]);
        region_add(x[0], x[2], 0xB, 3);
        x[0] = R_OK;
        break;
    case 0x05:  // UnmapMemory(dst, src, size): copy back
        memcpy(G2H(x[1]), G2H(x[0]), x[2]);
        region_remove(x[0]);
        x[0] = R_OK;
        break;
    case 0x06:  // QueryMemory(info, _, addr) -> x1 page info
        query_memory(x[2], x[0]);
        x[0] = R_OK;
        x[1] = 0;
        break;
    case 0x07: LOG("[kernel] ExitProcess\n"); fflush(stderr); _Exit(0);
    case 0x08: {  // CreateThread(_, entry, arg, stack_top, prio, core) -> x1 handle
        if ((int)x[5] >= 0 && ((int)x[5] > 5 || !(g_process_core_mask >> (int)x[5] & 1))) { x[0] = R_INVALID_CORE_ID; break; }
        KThread *t = thread_new(x[1], x[2], x[3], (int)x[4], (int)x[5]);
        t->handle = kernel_new_handle(&t->obj);
        // firmware 22+ kernels put the thread's handle in its thread local region (+0x110: after the disable
        // count, interrupt flag and CPU time); SDK 22's critical sections take it as their owner word, and with 0 an
        // unlocked one (word 0) reads as held by the caller: pthread_mutex_lock aborted in the C++ library's init
        ST32(t->tlr + 0x110, t->handle);
        uint64_t off = 0;
        const char *s = loader_symbol_at(x[1], &off);
        LOG("[kernel] CreateThread entry %llx (%s+%llx) stack %llx prio %d core %d -> %x\n", (unsigned long long)x[1],
            s ? s : "?", (unsigned long long)off, (unsigned long long)x[3], (int)x[4], (int)x[5], t->handle);
        x[0] = R_OK;
        x[1] = t->handle;
        break;
    }
    case 0x09: {  // StartThread(handle)
        KThread *t = thread_of(handle_get((uint32_t)x[0]));
        if (!t) { x[0] = R_INVALID_HANDLE; break; }
        thread_start(t);
        x[0] = R_OK;
        break;
    }
    case 0x0A: longjmp(t_cur->unwind, 1);  // ExitThread
    case 0x0B: {  // SleepThread(ns)
        int64_t ns = (int64_t)x[0];
        if (ns <= 0) os_yield();
        else os_sleep_ns((uint64_t)ns);
        break;
    }
    case 0x0C: {  // GetThreadPriority(_, handle) -> x1
        KThread *t = thread_of(handle_get((uint32_t)x[1]));
        x[0] = t ? R_OK : R_INVALID_HANDLE;
        x[1] = t ? (uint64_t)t->prio : 0;
        break;
    }
    case 0x0D: {  // SetThreadPriority(handle, prio)
        KThread *t = thread_of(handle_get((uint32_t)x[0]));
        if (t) t->prio = (int)x[1];
        x[0] = t ? R_OK : R_INVALID_HANDLE;
        break;
    }
    case 0x0E: {  // GetThreadCoreMask(_, _, handle) -> x1 core, x2 mask
        KThread *t = thread_of(handle_get((uint32_t)x[2]));
        x[0] = t ? R_OK : R_INVALID_HANDLE;
        x[1] = t ? (uint64_t)(int64_t)t->ideal : 0;
        x[2] = t ? t->affinity : 0;
        break;
    }
    case 0x0F: {  // SetThreadCoreMask(handle, ideal core, affinity mask)
        // Horizon's rules (switchbrew, Atmosphere KThread::SetCoreMask): ideal -3 keeps the ideal core, -2 takes
        // the process's default, -1 is none. The thread then runs on its ideal core if the mask has it, else on
        // the mask's lowest core. Games pick per-core state by GetCurrentProcessorNumber (BotW's frame sync waits
        // for each core's worker): ignoring this put every thread on core 0.
        KThread *t = thread_of(handle_get((uint32_t)x[0]));
        int ideal = (int)(int32_t)x[1];
        uint64_t mask = x[2];
        if (!t) { x[0] = R_INVALID_HANDLE; break; }
        if (ideal == -3) ideal = t->ideal;
        else if (ideal == -2) { ideal = g_default_core; mask = 1ull << ideal; }
        if (mask & ~g_process_core_mask || (ideal >= 0 && !(g_process_core_mask >> ideal & 1)) || ideal < -1) {
            x[0] = R_INVALID_CORE_ID;  // (a core the process doesn't have: core 3 is the system's)
            break;
        }
        if (!mask || (ideal >= 0 && !(mask >> ideal & 1))) { x[0] = R_INVALID_COMBINATION; break; }
        t->ideal = ideal;
        t->affinity = mask;
        t->core = ideal >= 0 ? ideal : __builtin_ctzll(mask);
        x[0] = R_OK;
        break;
    }
    case 0x10: x[0] = t_cur ? (uint64_t)t_cur->core : 0; break;  // GetCurrentProcessorNumber
    case 0x11: case 0x12: case 0x17: {  // SignalEvent / ClearEvent / ResetSignal(handle)
        os_mutex_lock(&g_klock);
        KObject *o = handle_get((uint32_t)x[0]);
        if (!o || o->type != KOBJ_EVENT) x[0] = R_INVALID_HANDLE;
        else if (imm == 0x11) { kernel_signal(o); x[0] = R_OK; }
        else if (imm == 0x17 && !o->signaled) x[0] = R_INVALID_STATE;
        else { o->signaled = false; x[0] = R_OK; }
        os_mutex_unlock(&g_klock);
        break;
    }
    case 0x13: {  // MapSharedMemory(handle, addr, size, perm)
        KObject *o = handle_get((uint32_t)x[0]);
        if (!o || o->type != KOBJ_SHMEM) { x[0] = R_INVALID_HANDLE; break; }
        KSharedMem *s = (KSharedMem *)o;
        region_add(x[1], x[2], 6, 3);
        memset(G2H(x[1]), 0, x[2]);
        s->guest_addr = x[1];  // HLE services write straight into the guest mapping
        if (s->on_map) s->on_map(s);
        x[0] = R_OK;
        break;
    }
    case 0x14: region_remove(x[1]); x[0] = R_OK; break;  // UnmapSharedMemory(handle, addr, size)
    case 0x15: {  // CreateTransferMemory(_, addr, size, perm) -> x1 handle
        KTransferMem *t = calloc(1, sizeof *t);
        t->obj.type = KOBJ_TMEM;
        t->addr = x[1];
        t->size = x[2];
        x[0] = R_OK;
        x[1] = kernel_new_handle(&t->obj);
        break;
    }
    case 0x16:  // CloseHandle
        os_mutex_lock(&g_klock);
        handle_close((uint32_t)x[0]);
        os_mutex_unlock(&g_klock);
        x[0] = R_OK;
        break;
    case 0x18: {  // WaitSynchronization(_, handles, count, timeout) -> x1 index
        int32_t idx = -1;
        x[0] = svc_wait_synchronization(x[1], (int32_t)x[2], (int64_t)x[3], &idx);
        x[1] = (uint64_t)(int64_t)idx;
        break;
    }
    case 0x19: {  // CancelSynchronization(handle)
        os_mutex_lock(&g_klock);
        KThread *t = thread_of(handle_get((uint32_t)x[0]));
        if (t) { t->cancel = true; wake(t); x[0] = R_OK; }
        else x[0] = R_INVALID_HANDLE;
        os_mutex_unlock(&g_klock);
        break;
    }
    case 0x1A: x[0] = svc_arbitrate_lock((uint32_t)x[0], x[1], (uint32_t)x[2]); break;  // ArbitrateLock(owner, addr, tag)
    case 0x1B: x[0] = svc_arbitrate_unlock(x[0]); break;
    case 0x1C: x[0] = svc_wait_process_wide_key(x[0], x[1], (uint32_t)x[2], (int64_t)x[3]); break;
    case 0x1D: svc_signal_process_wide_key(x[0], (int32_t)x[1]); x[0] = R_OK; break;
    case 0x1E: x[0] = rt_ticks(); break;  // GetSystemTick
    case 0x1F: {  // ConnectToNamedPort(_, name) -> x1 handle
        uint32_t h = ipc_connect_named_port((const char *)G2H(x[1]));
        x[0] = h ? R_OK : R_NOT_FOUND;
        x[1] = h;
        break;
    }
    case 0x21: x[0] = ipc_handle_request(c, (uint32_t)x[0], c->tpidrro); break;  // SendSyncRequest(handle)
    case 0x22: x[0] = ipc_handle_request(c, (uint32_t)x[2], x[0]); break;  // SendSyncRequestWithUserBuffer(buf, size, handle)
    case 0x24: x[0] = R_OK; x[1] = 0x81; break;  // GetProcessId
    case 0x25: {  // GetThreadId(_, handle) -> x1
        KThread *t = thread_of(handle_get((uint32_t)x[1]));
        x[0] = t ? R_OK : R_INVALID_HANDLE;
        x[1] = t ? t->id : 0;
        break;
    }
    case 0x26:  // Break(reason, info, size)
        if (x[0] & 0x80000000u) { LOG("[kernel] Break notification %llx\n", (unsigned long long)x[0]); x[0] = R_OK; break; }
        if (x[1] && x[2] && x[2] <= 0x100 && os_readable(x[1], x[2])) {  // (the abort's info: an nn::Result when 4 bytes)
            LOG("[kernel] svcBreak info:");
            for (uint64_t k = 0; k < x[2]; k += 4) LOG(" %08x", LD32(x[1] + k));
            if (x[2] == 4) LOG("  (Result module %u, description %u)", LD32(x[1]) & 0x1FF, (LD32(x[1]) >> 9) & 0x1FFF);
            LOG("\n");
        }
        FATAL("svcBreak(reason=%llx, info=%llx, size=%llx) at %llx\n", (unsigned long long)x[0], (unsigned long long)x[1],
              (unsigned long long)x[2], (unsigned long long)pc);
    case 0x27: {  // OutputDebugString(ptr, size)
        const char *s = G2H(x[0]);
        fprintf(stderr, "[guest] %.*s", (int)x[1], s);
        if (x[1] && s[x[1] - 1] != '\n') fputc('\n', stderr);
        x[0] = R_OK;
        break;
    }
    case 0x29: {  // GetInfo(_, id0, handle, id1) -> x1
        uint32_t id0 = (uint32_t)x[1];
        uint64_t v = 0;
        uint32_t res = R_OK;
        switch (id0) {
        case 0: v = g_process_core_mask; break;                // core mask (main.npdm)
        case 1: v = 0xFFFFFFFFFFFFFFFFull; break;              // priority mask
        case 2: v = ALIAS_BASE; break;
        case 3: v = ALIAS_SIZE; break;
        case 4: v = HEAP_BASE; break;
        case 5: v = heap_region_size(); break;
        case 6: case 21: v = app_memory(); break;              // application memory
        case 7: case 22: v = heap_size + 0x4000000; break;     // used
        case 8: case 9: case 10: v = 0; break;                 // debugger, resource limit, idle ticks
        case 11: v = (uint64_t)os_random() << 32 | os_random(); break;
        case 12: v = GUEST_LO; break;
        case 13: v = GUEST_HI - GUEST_LO; break;
        case 14: v = STACK_BASE; break;
        case 15: v = STACK_SIZE; break;
        case 16: v = g_system_resource_size; break;            // (non-zero: nn::os manages virtual memory)
        case 17: v = 0; break;
        case 20: {  // user exception context address: a thread local region of the process's own, as Horizon gives
            // it (nn::os::SetDyingMessageRegion writes to +0x1c0 there: Pikmin 4 at boot)
            static uint64_t uexc;
            os_mutex_lock(&g_klock);
            if (!uexc) {
                uexc = tls_next;
                tls_next += 0x200;
                if (tls_next > TLS_BASE + TLS_SIZE) FATAL("out of thread local regions\n");
            }
            v = uexc;
            os_mutex_unlock(&g_klock);
            break;
        }
        case 18: v = g_program_id; break;
        case 28: v = 0; break;  // alias region extra size (18.0.0+; none without the npdm flag: totk's nn::os VammManager)
        // Switch 2 (firmware 20+): 29 / 30 the region nn::os's VammManager reserves address space in (backed with
        // MapPhysicalMemory, so: the alias region's upper half, as eden-nx2 gives it), 31 / 32 remote memory for the
        // graphics servers (nn::os::GetRemoteMemoryUsage), 33 the page granule (module ranges are checked against it,
        // VAMM maps one granule first), 37 / 38 unknown
        case 29: v = ALIAS_BASE + ALIAS_SIZE / 2; break;
        case 30: v = ALIAS_SIZE / 2; break;
        case 31: case 32: case 37: case 38: v = 0; break;
        case 33: v = 0x1000; break;
        default: res = R_INVALID_ENUM; LOG("[kernel] GetInfo unknown id %u/%llu\n", id0, (unsigned long long)x[3]);
        }
        x[0] = res;
        x[1] = v;
        break;
    }
    case 0x2C:  // MapPhysicalMemory(addr, size)
        alias_map_zero(x[0], x[1]);  // (before region_add marks the range)
        region_unmap(x[0], x[1]);    // (pages of it mapped already: one region for the whole range)
        region_add(x[0], x[1], 0x7, 3);
        if (x[0] >= ALIAS_BASE && x[0] + x[1] <= ALIAS_BASE + ALIAS_SIZE) {  // (the hull, for the GPU's import)
            os_mutex_lock(&regions_lock);
            if (x[0] < alias_lo) alias_lo = x[0];
            if (x[0] + x[1] > alias_hi) alias_hi = x[0] + x[1];
            os_mutex_unlock(&regions_lock);
        }
        x[0] = R_OK;
        break;
    case 0x2D: region_unmap(x[0], x[1]); x[0] = R_OK; break;  // UnmapPhysicalMemory(addr, size)
    case 0x34: x[0] = svc_wait_for_address(x[0], (uint32_t)x[1], (int64_t)x[2], (int64_t)x[3]); break;
    case 0x35: x[0] = svc_signal_to_address(x[0], (uint32_t)x[1], (int32_t)x[2], (int32_t)x[3]); break;
    case 0x36:  // SynchronizePreemptionState: the user disable count (TLS+0x100) dropped; clear the interrupt flag
        // (TLS+0x102). The preemption it held off happens at this SVC's return, a scheduling safe point
        if (c->tpidrro) ST16(c->tpidrro + 0x102, 0);
        break;
    case 0x45: {  // CreateEvent -> x1 writable, x2 readable
        uint32_t w, rd;
        kernel_create_event_pair(&w, &rd);
        x[0] = R_OK;
        x[1] = w;
        x[2] = rd;
        break;
    }
    case 0x5f: x[0] = R_OK; break;  // FlushProcessDataCache: guest memory is host memory, already coherent
    // Switch 2: SetGpuMemoryAttribute(addr, size, mask, attr) - nn::gpu / nn::gs set "GPU accessible" (0x20) before
    // they register memory with the GPU and clear it after; only QueryMemory would show it, nothing kept here yet
    case 0x80: x[0] = R_OK; break;
    default:
        FATAL("unimplemented svc 0x%x at %llx (x0=%llx x1=%llx x2=%llx x3=%llx)\n", imm, (unsigned long long)pc,
              (unsigned long long)x[0], (unsigned long long)x[1], (unsigned long long)x[2], (unsigned long long)x[3]);
    }
}

// NX_DUMP_MEM=<addr>:<bytes>[,...] (hex): guest memory, 8-byte words - with the thread dump and on a crash
void kernel_dump_mem(void) {
    const char *e = getenv("NX_DUMP_MEM");
    while (e && *e) {
        char *p;
        uint64_t a = strtoull(e, &p, 16) & ~7ull, n = *p == ':' ? strtoull(p + 1, &p, 16) : 0x40;
        LOG("===== memory %llx (+%llx) =====\n", (unsigned long long)a, (unsigned long long)n);
        for (uint64_t o = 0; o < n; o += 32)
            if (os_readable(a + o, 32))
                LOG("  %llx: %016llx %016llx %016llx %016llx\n", (unsigned long long)(a + o),
                    (unsigned long long)LD64(a + o), (unsigned long long)LD64(a + o + 8),
                    (unsigned long long)LD64(a + o + 16), (unsigned long long)LD64(a + o + 24));
        e = *p == ',' ? p + 1 : NULL;
    }
}

// (debug: NX_BREAK_WATCH) the write watchpoint set on every other running guest thread, after it was armed late
void kernel_watch_threads(void) {
    for (KThread *t = g_threads; t; t = t->anext)
        if (t->started && !t->finished && t != t_cur) os_watch_thread(t->host);
}

void kernel_dump_threads(void) {
    static const char *const waits[] = {"-", "mutex", "condvar", "arbiter"};
    LOG("===== guest threads =====\n");
    for (KThread *t = g_threads; t; t = t->anext) {
        if (!t->started) continue;
        uint64_t off = 0;
        const char *s = loader_symbol_at(t->last_svc_lr, &off);
        LOG("thread %llu (handle %x, prio %d)%s wait %s%s, last svc %02x from %llx %s+%llx\n", (unsigned long long)t->id,
            t->handle, t->prio, t->finished ? " finished" : "", waits[t->wait_kind & 3], t->in_sync_wait ? " (sync)" : "",
            t->last_svc, (unsigned long long)t->last_svc_lr, s ? s : "?", (unsigned long long)off);
        {  // (where it runs, and its name: nn::os's ThreadType, from the thread local region's word at 0x1F8)
            uint64_t tt = os_readable(t->tlr + 0x1F8, 8) ? LD64(t->tlr + 0x1F8) : 0;
            char name[33] = "";
            for (int o = 0x180; tt && o <= 0x1A0 && !name[0]; o += 0x20)  // (an inline name, or a pointer to one)
                for (int pass = 0; pass < 2 && !name[0]; pass++) {
                    uint64_t a = pass ? (os_readable(tt + o, 8) ? LD64(tt + o) : 0) : tt + o;
                    if (!a || !os_readable(a, 32)) continue;
                    int n = 0;
                    while (n < 32 && LD8(a + n) >= 0x20 && LD8(a + n) < 0x7f) { name[n] = (char)LD8(a + n); n++; }
                    name[n] = 0;
                    if (n < 3 || LD8(a + n)) name[0] = 0;
                }
            LOG("  core %d (ideal %d, affinity %llx, run core %d) \"%s\"\n", t->core, t->ideal,
                (unsigned long long)t->affinity, t->run_core, name);
        }
        if (!t->finished && t->wait_kind != WAIT_NONE)
            LOG("  waiting on %llx = %x (tag %x)\n", (unsigned long long)t->wait_addr, LD32(t->wait_addr), t->wait_tag);
        if (!t->finished && t->wait_kind == WAIT_CONDVAR)  // (the object around the key: e.g. a semaphore's count)
        {
            LOG("  key-16: %08x %08x %08x %08x, mutex %llx = %x\n", LD32(t->wait_addr - 16), LD32(t->wait_addr - 12),
                LD32(t->wait_addr - 8), LD32(t->wait_addr - 4), (unsigned long long)t->wait_mutex, LD32(t->wait_mutex));
            LOG("  key+4:");  // (and after it: the waiter's predicate is often there - counts, flags)
            for (int i = 1; i <= 12; i++) LOG(" %08x", LD32(t->wait_addr + 4 * i));
            LOG("\n");
        }
        if (!t->finished) {  // (callee-saved registers as of its last svc: the objects it works on)
            LOG("  x19 %llx x20 %llx x21 %llx x22 %llx x23 %llx\n  x24 %llx x25 %llx x26 %llx x27 %llx x28 %llx\n",
                (unsigned long long)t->cpu.x[19], (unsigned long long)t->cpu.x[20], (unsigned long long)t->cpu.x[21],
                (unsigned long long)t->cpu.x[22], (unsigned long long)t->cpu.x[23], (unsigned long long)t->cpu.x[24],
                (unsigned long long)t->cpu.x[25], (unsigned long long)t->cpu.x[26], (unsigned long long)t->cpu.x[27],
                (unsigned long long)t->cpu.x[28]);
            rt_guest_backtrace(&t->cpu);
            if (t->wait_kind == WAIT_NONE && !t->in_sync_wait && t != t_cur) {  // (running: where is it now?)
                LOG("  running now:\n");
                os_print_thread_backtrace(t->host);
            }
        }
    }
    kernel_dump_mem();
}

// a module's segments as QueryMemory reports them: code (r-x), read-only data (r--), data and bss (rw-)
void kernel_add_module_regions(const Module *m) {
#ifdef NX_CPU_NCE
#define region_add region_record  // (NCE: the pages are the executable's, placed with their own protection)
#endif
    os_mutex_lock(&g_klock);
    region_add(m->base + m->text_off, m->ro_off - m->text_off, 3, 5);
    region_add(m->base + m->ro_off, m->data_off - m->ro_off, 3, 1);
    region_add(m->base + m->data_off, m->size - m->data_off, 4, 3);
#undef region_add
    os_mutex_unlock(&g_klock);
}
void kernel_remove_module_regions(const Module *m) {
    os_mutex_lock(&g_klock);
    region_remove(m->base + m->text_off);
    region_remove(m->base + m->ro_off);
    region_remove(m->base + m->data_off);
    os_mutex_unlock(&g_klock);
}

void kernel_init(void) {
    if (core_sched()) os_block_hook = core_block_hook;
    tls_next = TLS_BASE;
    region_add(TLS_BASE, TLS_SIZE, 0xC, 3);
    // (nn::os maps shared memory at random where QueryMemory says free: now and then over the host's own, a crash at start)
    region_record(HLE_HEAP, HLE_HEAP_SIZE, 0x10, 0);
    for (int i = 0; i < g_nmodules; i++) kernel_add_module_regions(&g_modules[i]);
}

KEvent *kernel_create_event_pair(uint32_t *w, uint32_t *r) {
    KObject *ev = calloc(1, sizeof *ev);
    ev->type = KOBJ_EVENT;
    *w = kernel_new_handle(ev);
    *r = kernel_new_handle(ev);
    return ev;
}

KSharedMem *kernel_create_shared_memory(uint64_t size, void (*on_map)(KSharedMem *), uint32_t *handle) {
    KSharedMem *s = calloc(1, sizeof *s);
    s->obj.type = KOBJ_SHMEM;
    s->size = size;
    s->on_map = on_map;
    *handle = kernel_new_handle(&s->obj);
    return s;
}
