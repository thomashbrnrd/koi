// POSIX implementation of os.h: macOS (Apple silicon and Intel), with the Linux variants where they are short.
// What it can't do is reported, not faked: no GetWriteWatch-style page write tracking (os_written_pages -1; the
// generation-based os_wtrack_* below is what the Metal renderer uses instead), no hardware watchpoints (NX_WATCH / NX_BREAK), and on Linux no thread suspension (no preemption of a
// lower-priority core owner: kernel64.c then waits for its next safe point).
#ifndef _WIN32
#ifdef __linux__
#define _GNU_SOURCE
#endif
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <execinfo.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <limits.h>
#include <unistd.h>

#ifdef __APPLE__
#include <crt_externs.h>
#include <mach-o/dyld.h>
#include <TargetConditionals.h>
#include <mach/mach.h>
#if TARGET_OS_IPHONE  // (no mach_vm.h on iOS: the vm_ calls are 64-bit there anyway)
#define mach_vm_address_t vm_address_t
#define mach_vm_size_t vm_size_t
#define mach_vm_region vm_region_64
#else
#include <mach/mach_vm.h>
#endif
#include <os/os_sync_wait_on_address.h>
#else
#include <linux/futex.h>
#include <ucontext.h>
#include <sys/random.h>
#include <sys/syscall.h>
#endif

#include "rt64.h"

extern char **environ;

// ---- locks: a 32-bit futex word at the start of the pointer-sized OsMutex / OsCond (zero = unlocked / empty)
_Static_assert(sizeof(OsMutex) >= 4 && sizeof(OsCond) >= 4, "lock word");

// false: timed out
static bool futex_wait(uint32_t *a, uint32_t v, int64_t timeout_ns) {
#ifdef __APPLE__
    int r = timeout_ns < 0
                ? os_sync_wait_on_address(a, v, 4, OS_SYNC_WAIT_ON_ADDRESS_NONE)
                : os_sync_wait_on_address_with_timeout(a, v, 4, OS_SYNC_WAIT_ON_ADDRESS_NONE, OS_CLOCK_MACH_ABSOLUTE_TIME,
                                                       (uint64_t)(timeout_ns ? timeout_ns : 1));
    return r >= 0 || errno != ETIMEDOUT;
#else
    struct timespec ts = {timeout_ns / 1000000000, timeout_ns % 1000000000};
    long r = syscall(SYS_futex, a, FUTEX_WAIT_PRIVATE, v, timeout_ns < 0 ? NULL : &ts, NULL, 0);
    return r == 0 || errno != ETIMEDOUT;
#endif
}
static void futex_wake(uint32_t *a, bool all) {
#ifdef __APPLE__
    if (all) os_sync_wake_by_address_all(a, 4, OS_SYNC_WAKE_BY_ADDRESS_NONE);
    else os_sync_wake_by_address_any(a, 4, OS_SYNC_WAKE_BY_ADDRESS_NONE);
#else
    syscall(SYS_futex, a, FUTEX_WAKE_PRIVATE, all ? 0x7fffffff : 1, NULL, NULL, 0);
#endif
}

// (Drepper, "Futexes Are Tricky", mutex 2: 0 unlocked, 1 locked, 2 locked with waiters)
static void mutex_lock_slow(uint32_t *w) {
    while (__atomic_exchange_n(w, 2, __ATOMIC_ACQUIRE) != 0) futex_wait(w, 2, -1);
}
void os_mutex_lock(OsMutex *m) {
    uint32_t *w = (uint32_t *)m, z = 0;
    if (__atomic_compare_exchange_n(w, &z, 1, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return;
    for (int i = 0; i < 64; i++) {  // (short holds: spin a little before sleeping)
        z = 0;
        if (__atomic_load_n(w, __ATOMIC_RELAXED) == 0 &&
            __atomic_compare_exchange_n(w, &z, 1, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
            return;
#if defined(__aarch64__)
        __asm__ volatile("yield");
#elif defined(__x86_64__)
        __builtin_ia32_pause();
#endif
    }
    mutex_lock_slow(w);
}
void os_mutex_unlock(OsMutex *m) {
    uint32_t *w = (uint32_t *)m;
    if (__atomic_exchange_n(w, 0, __ATOMIC_RELEASE) == 2) futex_wake(w, false);
}

void (*os_block_hook)(void);  // (kernel64.c: a guest thread gives its core up before host code blocks)

// The condition is a sequence number: a waiter sleeps while it is unchanged, signal / broadcast bump it.
bool os_cond_wait(OsCond *c, OsMutex *m, int64_t timeout_ns) {
    if (os_block_hook) os_block_hook();
    uint32_t *seq = (uint32_t *)c;
    uint32_t s = __atomic_load_n(seq, __ATOMIC_RELAXED);
    os_mutex_unlock(m);
    bool ok = futex_wait(seq, s, timeout_ns);
    mutex_lock_slow((uint32_t *)m);  // (as contended: other waiters may be woken behind this one)
    return ok;
}
void os_cond_signal(OsCond *c) {
    __atomic_fetch_add((uint32_t *)c, 1, __ATOMIC_RELEASE);
    futex_wake((uint32_t *)c, false);
}
void os_cond_broadcast(OsCond *c) {
    __atomic_fetch_add((uint32_t *)c, 1, __ATOMIC_RELEASE);
    futex_wake((uint32_t *)c, true);
}

// ---- threads
static void alt_stack_install(void);
typedef struct { void (*fn)(void *); void *arg; } ThreadStart;
static void *thread_tramp(void *p) {
    ThreadStart s = *(ThreadStart *)p;
    free(p);
    alt_stack_install();  // (the crash report of a stack overflow runs on it)
    s.fn(s.arg);
    return NULL;
}
OsThread os_thread_create(void (*fn)(void *), void *arg, uint64_t stack_size) {
    ThreadStart *s = malloc(sizeof *s);
    s->fn = fn;
    s->arg = arg;
    pthread_attr_t a;
    pthread_attr_init(&a);
    // (guest recursion runs on the host stack: reserve a lot; pages are only backed as the stack grows)
    long pg = sysconf(_SC_PAGESIZE);
    uint64_t sz = (stack_size + (uint64_t)pg - 1) & ~(uint64_t)(pg - 1);
    if (sz < 1 << 20) sz = 1 << 20;
    pthread_attr_setstacksize(&a, (size_t)sz);
    pthread_t t;
    if (pthread_create(&t, &a, thread_tramp, s)) FATAL("cannot create a thread\n");
    pthread_attr_destroy(&a);
    return (OsThread)t;
}
void os_thread_join(OsThread t) { pthread_join((pthread_t)t, NULL); }
void os_thread_set_urgent(void) {
#ifdef __APPLE__
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);  // (the performance cores)
#endif
}
bool os_cpu_times(uint64_t *sys_busy_ns, uint64_t *sys_total_ns, uint64_t *proc_ns) {
    struct timespec ts;
    if (clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts)) return false;
    *proc_ns = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
    uint64_t tick = 1000000000ull / (uint64_t)sysconf(_SC_CLK_TCK);  // (the machine's counts: clock ticks, all cores)
#ifdef __APPLE__
    host_cpu_load_info_data_t li;
    mach_msg_type_number_t n = HOST_CPU_LOAD_INFO_COUNT;
    if (host_statistics(mach_host_self(), HOST_CPU_LOAD_INFO, (host_info_t)&li, &n) != KERN_SUCCESS) return false;
    uint64_t busy = (uint64_t)li.cpu_ticks[CPU_STATE_USER] + li.cpu_ticks[CPU_STATE_SYSTEM] + li.cpu_ticks[CPU_STATE_NICE];
    *sys_busy_ns = busy * tick;
    *sys_total_ns = (busy + li.cpu_ticks[CPU_STATE_IDLE]) * tick;
#else
    unsigned long long u = 0, ni = 0, sy = 0, id = 0, io = 0, irq = 0, sirq = 0, st = 0;
    FILE *f = fopen("/proc/stat", "r");  // ("cpu  user nice system idle iowait irq softirq steal ...": all cores)
    if (!f) return false;
    int got = fscanf(f, "cpu %llu %llu %llu %llu %llu %llu %llu %llu", &u, &ni, &sy, &id, &io, &irq, &sirq, &st);
    fclose(f);
    if (got < 4) return false;
    uint64_t busy = u + ni + sy + irq + sirq + st;
    *sys_busy_ns = busy * tick;
    *sys_total_ns = (busy + id + io) * tick;
#endif
    return true;
}
uint32_t os_pid(void) { return (uint32_t)getpid(); }
int os_cpu_count(void) { long n = sysconf(_SC_NPROCESSORS_ONLN); return n > 0 ? (int)n : 1; }
int os_processes_cpu(OsProcCpu *out, int max) { (void)out, (void)max; return 0; }
bool os_memory(uint64_t *avail_bytes, uint64_t *page_faults) {
    struct rusage ru;
    if (getrusage(RUSAGE_SELF, &ru)) return false;
    *page_faults = (uint64_t)ru.ru_minflt + (uint64_t)ru.ru_majflt;  // (as Windows counts them: soft ones too)
#ifdef __APPLE__
    vm_statistics64_data_t vs;
    mach_msg_type_number_t n = HOST_VM_INFO64_COUNT;
    if (host_statistics64(mach_host_self(), HOST_VM_INFO64, (host_info64_t)&vs, &n) != KERN_SUCCESS) return false;
    *avail_bytes = ((uint64_t)vs.free_count + vs.inactive_count + vs.purgeable_count) * (uint64_t)vm_page_size;
    return true;
#else
    char line[128];
    unsigned long long kb = 0;
    bool ok = false;
    FILE *f = fopen("/proc/meminfo", "r");
    if (!f) return false;
    while (!ok && fgets(line, sizeof line, f)) ok = sscanf(line, "MemAvailable: %llu kB", &kb) == 1;
    fclose(f);
    *avail_bytes = (uint64_t)kb << 10;
    return ok;
#endif
}
bool os_process_memory(uint64_t *resident_bytes) {
#ifdef __APPLE__
    task_vm_info_data_t vi;
    mach_msg_type_number_t n = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&vi, &n) != KERN_SUCCESS) return false;
    *resident_bytes = vi.phys_footprint;
    return true;
#else
    long pages = 0;
    FILE *f = fopen("/proc/self/statm", "r");
    if (!f) return false;
    bool ok = fscanf(f, "%*ld %ld", &pages) == 1;
    fclose(f);
    *resident_bytes = (uint64_t)pages * (uint64_t)sysconf(_SC_PAGESIZE);
    return ok;
#endif
}
#ifdef __APPLE__
bool os_gpu_process(float *busy_pct, uint64_t *vram_bytes) { (void)busy_pct, (void)vram_bytes; return false; }
bool os_gpu_busy(int *all_pct, int *process_pct) { (void)all_pct, (void)process_pct; return false; }
#else
// Linux: this process's GPU use from the DRM drivers' per-client counters (/proc/self/fdinfo: amdgpu, i915, xe,
// nouveau, panfrost ... - "drm-engine-<name>: <ns> ns", "drm-resident-vram0: <n> KiB"), the busiest engine as Windows'
// Task Manager counts; NVIDIA's own driver has none of those - NVML (libnvidia-ml.so.1) for it, as os_win.c.
typedef struct { unsigned int gpu, memory; } NvmlUtil;
typedef struct { unsigned int pid; unsigned long long ts; unsigned int sm, mem, enc, dec; } NvmlProcUtil;
typedef struct { unsigned int pid; unsigned long long used; unsigned int gi, ci; } NvmlProc;  // (nvmlProcessInfo_t, v2+)
static struct {
    int state;  // 0 not tried, 1 up, -1 none
    unsigned ndev;
    void *dev[8];
    int (*util)(void *, NvmlUtil *);
    int (*proc_util)(void *, NvmlProcUtil *, unsigned int *, unsigned long long);
    int (*procs)(void *, unsigned int *, NvmlProc *);
    unsigned long long seen[8];
} nvml;
static bool nvml_up(void) {
    if (nvml.state) return nvml.state > 0;
    nvml.state = -1;
    void *m = dlopen("libnvidia-ml.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!m) return false;
    int (*init)(void) = (int (*)(void))dlsym(m, "nvmlInit_v2");
    int (*count)(unsigned int *) = (int (*)(unsigned int *))dlsym(m, "nvmlDeviceGetCount_v2");
    int (*get)(unsigned int, void **) = (int (*)(unsigned int, void **))dlsym(m, "nvmlDeviceGetHandleByIndex_v2");
    nvml.util = (int (*)(void *, NvmlUtil *))dlsym(m, "nvmlDeviceGetUtilizationRates");
    nvml.proc_util = (int (*)(void *, NvmlProcUtil *, unsigned int *, unsigned long long))dlsym(m, "nvmlDeviceGetProcessUtilization");
    void *p = dlsym(m, "nvmlDeviceGetGraphicsRunningProcesses_v3");
    if (!p) p = dlsym(m, "nvmlDeviceGetGraphicsRunningProcesses_v2");
    nvml.procs = (int (*)(void *, unsigned int *, NvmlProc *))p;
    unsigned int n = 0;
    if (!init || !count || !get || !nvml.util || init() || count(&n)) return false;
    for (unsigned int i = 0; i < n && nvml.ndev < 8; i++)
        if (!get(i, &nvml.dev[nvml.ndev])) nvml.ndev++;
    nvml.state = nvml.ndev ? 1 : -1;
    return nvml.state > 0;
}

// the DRM counters: every DRM client of this process (each once: fds can share one), engine busy time summed by name
#define DRM_ENGINES 16
typedef struct { char name[24]; uint64_t ns; } DrmEngine;
static int drm_read(DrmEngine *eng, uint64_t *vram, bool *any) {
    int ne = 0;
    *vram = 0, *any = false;
    DIR *d = opendir("/proc/self/fdinfo");
    if (!d) return 0;
    unsigned long long clients[64];
    int nc = 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        char path[64], line[160];
        snprintf(path, sizeof path, "/proc/self/fdinfo/%s", e->d_name);
        FILE *f = fopen(path, "r");
        if (!f) continue;
        unsigned long long id = ~0ull, resident = 0, memory = 0, total = 0;
        bool dup = false, have_res = false, have_mem = false;
        DrmEngine mine[DRM_ENGINES];
        int nm = 0;
        while (fgets(line, sizeof line, f)) {
            unsigned long long v;
            char key[64], unit[8] = "";
            if (sscanf(line, "drm-client-id: %llu", &id) == 1) {
                for (int i = 0; i < nc; i++) dup |= clients[i] == id;
                continue;
            }
            if (sscanf(line, "drm-engine-%23[^:]: %llu", key, &v) == 2 && strncmp(key, "capacity", 8)) {
                if (nm < DRM_ENGINES) snprintf(mine[nm].name, sizeof mine[nm].name, "%s", key), mine[nm++].ns = v;
                continue;
            }
            if (sscanf(line, "drm-%63[^:]: %llu %7s", key, &v, unit) >= 2) {
                uint64_t b = !strcmp(unit, "KiB") ? v << 10 : !strcmp(unit, "MiB") ? v << 20 : !strcmp(unit, "GiB") ? v << 30 : v;
                // (the device's own memory: amdgpu "vram", xe "vram0", i915 "local0"; resident first, else the older
                // "memory-" or the allocated "total-")
                bool dev_mem = strstr(key, "vram") || strstr(key, "local");
                if (!dev_mem) continue;
                if (!strncmp(key, "resident-", 9)) resident += b, have_res = true;
                else if (!strncmp(key, "memory-", 7)) memory += b, have_mem = true;
                else if (!strncmp(key, "total-", 6)) total += b;
            }
        }
        fclose(f);
        if (id == ~0ull || dup) continue;
        if (nc < 64) clients[nc++] = id;
        *any = true;
        *vram += have_res ? resident : have_mem ? memory : total;
        for (int i = 0; i < nm; i++) {
            int k = 0;
            while (k < ne && strcmp(eng[k].name, mine[i].name)) k++;
            if (k == ne) {
                if (ne == DRM_ENGINES) continue;
                eng[ne] = mine[i], eng[ne++].ns = 0;
            }
            eng[k].ns += mine[i].ns;
        }
    }
    closedir(d);
    return ne;
}

bool os_gpu_process(float *busy_pct, uint64_t *vram_bytes) {
    static DrmEngine prev[DRM_ENGINES];
    static int nprev;
    static uint64_t prev_t;
    DrmEngine eng[DRM_ENGINES];
    uint64_t vram, t = os_host_now_ns();
    bool any;
    int ne = drm_read(eng, &vram, &any);
    if (any && ne) {  // (busy: each engine's time since the last call over the wall time; the busiest engine)
        float busy = 0;
        if (prev_t && t > prev_t)
            for (int i = 0; i < ne; i++)
                for (int k = 0; k < nprev; k++)
                    if (!strcmp(prev[k].name, eng[i].name) && eng[i].ns >= prev[k].ns) {
                        float p = (float)(100.0 * (double)(eng[i].ns - prev[k].ns) / (double)(t - prev_t));
                        if (p > busy) busy = p;
                    }
        memcpy(prev, eng, sizeof eng), nprev = ne, prev_t = t;
        *busy_pct = busy > 100 ? 100 : busy;
        *vram_bytes = vram;
        return true;
    }
    if (!nvml_up()) return false;
    float busy = 0;
    uint64_t used = 0;
    static float last_busy[8];
    for (unsigned d = 0; d < nvml.ndev; d++) {
        if (nvml.proc_util) {  // (no samples since the last call: as it was)
            NvmlProcUtil s[64];
            unsigned int n = 64;
            if (!nvml.proc_util(nvml.dev[d], s, &n, nvml.seen[d])) {
                unsigned int sum = 0, k = 0;
                for (unsigned int i = 0; i < n; i++) {
                    if (s[i].ts > nvml.seen[d]) nvml.seen[d] = s[i].ts;
                    if (s[i].pid == (unsigned int)getpid()) sum += s[i].sm, k++;
                }
                last_busy[d] = k ? (float)sum / (float)k : 0;
            }
            if (last_busy[d] > busy) busy = last_busy[d];
        }
        if (nvml.procs) {
            NvmlProc p[64];
            unsigned int n = 64;
            if (!nvml.procs(nvml.dev[d], &n, p))
                for (unsigned int i = 0; i < n; i++)
                    if (p[i].pid == (unsigned int)getpid() && p[i].used != ~0ull) used += p[i].used;
        }
    }
    *busy_pct = busy;
    *vram_bytes = used;
    return true;
}
bool os_gpu_busy(int *all_pct, int *process_pct) {  // (slow64.c: the whole GPU's, NVML only)
    if (!nvml_up()) return false;
    NvmlUtil u;
    if (nvml.util(nvml.dev[0], &u)) return false;
    *all_pct = (int)u.gpu;
    *process_pct = -1;  // (os_gpu_process keeps the overlay's last sample: one caller, or the deltas mix)
    return true;
}
#endif
uint64_t os_thread_cpu_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
void os_thread_set_name(const char *name) {
#ifdef __APPLE__
    pthread_setname_np(name);
#else
    pthread_setname_np(pthread_self(), name);
#endif
}
static volatile uint64_t g_clock_skipped, g_clock_frozen;
void os_yield(void) { g_clock_frozen ? (void)usleep(2000) : (void)sched_yield(); }  // (frozen: who waits for a time waits long)

void os_sleep_ns(uint64_t ns) {
    if (os_block_hook) os_block_hook();
    struct timespec ts = {(time_t)(ns / 1000000000), (long)(ns % 1000000000)};
    while (nanosleep(&ts, &ts) && errno == EINTR) {}
}

uint64_t os_host_now_ns(void) {
    struct timespec ts;
#ifdef __APPLE__
    clock_gettime(CLOCK_UPTIME_RAW, &ts);  // (does not run while the machine sleeps, as a Switch's tick)
#else
    clock_gettime(CLOCK_MONOTONIC, &ts);
#endif
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

// The guest's clock leaves out the time the process spent frozen by nxhub (os_win.c has the whole story).
uint64_t os_now_ns(void) {
    uint64_t f = g_clock_frozen, v = os_host_now_ns() - g_clock_skipped;
    return f && v > f - 1 ? f - 1 : v;
}
void os_clock_freeze(void) { g_clock_frozen = os_now_ns() + 1; }
void os_clock_thaw(void) {
    uint64_t f = g_clock_frozen;
    if (!f) return;
    g_clock_skipped = os_host_now_ns() - (f - 1);
    g_clock_frozen = 0;
}

uint32_t os_random(void) {
#ifdef __APPLE__
    return arc4random();
#else
    uint32_t v = 0;
    if (getrandom(&v, sizeof v, 0) != sizeof v) v = (uint32_t)os_host_now_ns() * 2654435761u;
    return v;
#endif
}

static void wt_prep_write(uint64_t addr, uint64_t size);  // (write tracking, below)

// ---- guest memory: the window is reserved (no access) once and made read/write per region
bool os_reserve_guest(void) {
    size_t size = GUEST_HI - GUEST_LO;
    int flags = MAP_PRIVATE | MAP_ANON | MAP_NORESERVE;
#ifdef MAP_FIXED_NOREPLACE
    flags |= MAP_FIXED_NOREPLACE;
#endif
    void *p = mmap((void *)(uintptr_t)GUEST_LO, size, PROT_NONE, flags, -1, 0);
    if (p == MAP_FAILED) return false;
    if (p != (void *)(uintptr_t)GUEST_LO) {  // (a hint taken elsewhere: something is in the window)
        munmap(p, size);
        return false;
    }
    return true;
}

void os_commit(uint64_t addr, uint64_t size) {
    uint64_t a = addr & ~0xFFFFull, e = (addr + size + 0xFFFF) & ~0xFFFFull;  // (64 KB: a multiple of any host page)
    wt_prep_write(a, e - a);  // (protected pages of the range: unprotected the tracked way first)
    if (e > a && mprotect((void *)(uintptr_t)a, e - a, PROT_READ | PROT_WRITE))
        FATAL("cannot commit guest memory %llx-%llx (%s)\n", (unsigned long long)a, (unsigned long long)e,
              strerror(errno));
}

bool os_readable(uint64_t addr, uint64_t size) {
#ifdef __APPLE__
    mach_vm_address_t a = addr;
    while (a < addr + size) {
        mach_vm_address_t r = a;
        mach_vm_size_t rs = 0;
        vm_region_basic_info_data_64_t info;
        mach_msg_type_number_t n = VM_REGION_BASIC_INFO_COUNT_64;
        mach_port_t obj;
        if (mach_vm_region(mach_task_self(), &r, &rs, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&info, &n, &obj) ||
            r > a || !(info.protection & VM_PROT_READ))
            return false;
        a = r + rs;
    }
    return true;
#else
    // (/proc/self/maps: the mappings that cover [addr, addr + size) all readable)
    FILE *f = fopen("/proc/self/maps", "r");
    if (!f) return false;
    uint64_t at = addr, lo, hi;
    char perm[8], line[512];
    while (at < addr + size && fgets(line, sizeof line, f))
        if (sscanf(line, "%llx-%llx %7s", (unsigned long long *)&lo, (unsigned long long *)&hi, perm) == 3 &&
            lo <= at && at < hi) {
            if (perm[0] != 'r') break;
            at = hi;
        }
    fclose(f);
    return at >= addr + size;
#endif
}

int os_written_pages(uint64_t addr, uint64_t size, uint64_t *pages, int max, uint64_t *page) {
    (void)addr, (void)size, (void)pages, (void)max, (void)page;
    return -1;  // (no GetWriteWatch-style tracking here: callers treat every range as written)
}

// ---- page write generations by write protection (os.h os_wtrack_*). Ported from d2r-mobile's dm/gfx/nvn/nvn_dirty.c
// (MIT, (c) 2026 jhaizhou), over the whole guest window instead of per memory pool.
// A page's state and its real protection change in this order (whoever changes the protection first sets BUSY; the
// final state is stored only once mprotect has landed; others seeing BUSY wait):
//   protect: NONE -> BUSY -> mprotect(read) -> PROT;  unprotect: PROT -> BUSY -> mprotect(read/write) -> NONE.
// So a NONE page is always writable and a PROT page always read-only. The fault path uses atomics and mprotect only
// (no locks, no allocation): it runs in the SIGSEGV / SIGBUS handler of whichever thread wrote.
enum { PG_NONE = 0, PG_PROT = 1, PG_BUSY = 2 };
static _Atomic uint8_t *wt_state;   // per host page of [GUEST_LO, GUEST_HI) (lazily zero: mmap'd, untouched pages free)
static _Atomic uint64_t *wt_gen;    // generation of the last write seen
static _Atomic uint64_t wt_clock = 1, wt_faults, wt_protects;
static uintptr_t wt_pg, wt_shift;
static _Atomic int wt_on = -1;      // NX_NO_WTRACK=1: off (every range reads as written)

static bool wt_init(void) {
    int on = atomic_load(&wt_on);
    if (on >= 0) return on;
    static pthread_mutex_t lk = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&lk);
    if (atomic_load(&wt_on) < 0) {
        wt_pg = (uintptr_t)getpagesize();
        wt_shift = (uintptr_t)__builtin_ctzl(wt_pg);
        size_t n = (GUEST_HI - GUEST_LO) >> wt_shift;
        void *s = getenv("NX_NO_WTRACK") ? MAP_FAILED : mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
        void *g = s == MAP_FAILED ? MAP_FAILED : mmap(NULL, n * 8, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
        if (s != MAP_FAILED && g != MAP_FAILED) { wt_state = s; wt_gen = g; }
        atomic_store(&wt_on, wt_state != NULL);
    }
    pthread_mutex_unlock(&lk);
    return atomic_load(&wt_on);
}
static bool wt_busy_wait(uintptr_t p) {  // (signal-safe: atomic loads and sched_yield; false after ~2 s)
    for (unsigned n = 0; atomic_load(&wt_state[p]) == PG_BUSY; n++) {
        if (n > (1u << 22)) return false;
        if ((n & 0x3ff) == 0x3ff) sched_yield();
    }
    return true;
}
static void wt_unprotect(uintptr_t p) {  // (the caller moved it PROT -> BUSY)
    mprotect((void *)(GUEST_LO + (p << wt_shift)), wt_pg, PROT_READ | PROT_WRITE);
    atomic_store(&wt_gen[p], atomic_fetch_add(&wt_clock, 1) + 1);
    atomic_store(&wt_state[p], PG_NONE);
}
// The crash handler's first question: a write to a page we protected? Then unprotect it and run the write again.
static __thread uint64_t wt_last_fault, wt_same_faults;
static bool wt_fault(uint64_t a) {
    if (atomic_load(&wt_on) != 1 || a < GUEST_LO || a >= GUEST_HI) return false;
    uintptr_t p = (uintptr_t)(a - GUEST_LO) >> wt_shift;
    for (;;) {
        uint8_t st = PG_PROT;
        if (atomic_compare_exchange_strong(&wt_state[p], &st, PG_BUSY)) {
            wt_unprotect(p);
            atomic_fetch_add(&wt_faults, 1);
            wt_last_fault = 0;
            return true;
        }
        if (st == PG_BUSY) { if (!wt_busy_wait(p)) return false; continue; }  // (another thread is changing it)
        // NONE: unprotected by another thread after this fault happened - unless the page is not ours at all (then
        // the fault is real). A NONE page is writable, so running the write again succeeds - or faults the same way
        // again, and then it was a real fault after all.
        if (!atomic_load(&wt_gen[p])) return false;
        if (wt_last_fault == a + 1 && ++wt_same_faults > 16) return false;
        if (wt_last_fault != a + 1) { wt_last_fault = a + 1; wt_same_faults = 0; }
        return true;
    }
}
// Before the host writes guest memory with a system call (no fault handler runs for those: EFAULT instead)
static void wt_prep_write(uint64_t addr, uint64_t size) {
    if (atomic_load(&wt_on) != 1 || !size) return;
    uint64_t lo = addr < GUEST_LO ? GUEST_LO : addr, hi = addr + size > GUEST_HI ? GUEST_HI : addr + size;
    for (uintptr_t p = (uintptr_t)(lo - GUEST_LO) >> wt_shift; lo < hi && p <= (uintptr_t)(hi - 1 - GUEST_LO) >> wt_shift; p++)
        for (;;) {
            uint8_t st = PG_PROT;
            if (atomic_compare_exchange_strong(&wt_state[p], &st, PG_BUSY)) { wt_unprotect(p); break; }
            if (st != PG_BUSY || !wt_busy_wait(p)) break;
        }
}
uint64_t os_wtrack_now(void) { return atomic_load(&wt_clock); }
void os_wtrack_protect(uint64_t addr, uint64_t size) {
    if (!size || !wt_init() || addr < GUEST_LO || addr + size > GUEST_HI) return;
    uintptr_t p = (uintptr_t)(addr - GUEST_LO) >> wt_shift, q = (uintptr_t)(addr + size - 1 - GUEST_LO) >> wt_shift, run = 0;
    bool open = false;
    for (uintptr_t i = p; i <= q + 1; i++) {  // (runs of NONE pages: one mprotect each; PROT / BUSY pages end a run)
        uint8_t st = PG_NONE;
        bool took = i <= q && atomic_compare_exchange_strong(&wt_state[i], &st, PG_BUSY);
        if (took && !open) { run = i; open = true; }
        if (!took && open) {
            mprotect((void *)(GUEST_LO + (run << wt_shift)), (i - run) << wt_shift, PROT_READ);
            for (uintptr_t k = run; k < i; k++) atomic_store(&wt_state[k], PG_PROT);
            atomic_fetch_add(&wt_protects, i - run);
            open = false;
        }
    }
}
bool os_wtrack_since(uint64_t addr, uint64_t size, uint64_t stamp) {
    if (!size) return false;
    if (atomic_load(&wt_on) != 1 || addr < GUEST_LO || addr + size > GUEST_HI) return true;
    uintptr_t p = (uintptr_t)(addr - GUEST_LO) >> wt_shift, q = (uintptr_t)(addr + size - 1 - GUEST_LO) >> wt_shift;
    for (uintptr_t i = p; i <= q; i++) {
        if (atomic_load(&wt_state[i]) != PG_PROT) return true;  // (not protected: writes to it are not seen)
        if (atomic_load(&wt_gen[i]) > stamp) return true;
    }
    return false;
}
void os_wtrack_touch(uint64_t addr, uint64_t size) {
    if (atomic_load(&wt_on) != 1 || !size) return;
    uint64_t lo = addr < GUEST_LO ? GUEST_LO : addr, hi = addr + size > GUEST_HI ? GUEST_HI : addr + size;
    if (lo >= hi) return;
    uint64_t g = atomic_fetch_add(&wt_clock, 1) + 1;
    for (uintptr_t p = (uintptr_t)(lo - GUEST_LO) >> wt_shift; p <= (uintptr_t)(hi - 1 - GUEST_LO) >> wt_shift; p++)
        atomic_store(&wt_gen[p], g);
}
void os_wtrack_stats(uint64_t *faults, uint64_t *protects) { *faults = atomic_load(&wt_faults); *protects = atomic_load(&wt_protects); }

// ---- the process
bool os_exe_path(char *buf, size_t n) {
#ifdef __APPLE__
    char raw[4096];
    uint32_t sz = sizeof raw;
    if (_NSGetExecutablePath(raw, &sz)) return false;
    char real[PATH_MAX];
    const char *p = realpath(raw, real) ? real : raw;
    if (strlen(p) >= n) return false;
    strcpy(buf, p);
    return true;
#else
    ssize_t k = readlink("/proc/self/exe", buf, n - 1);
    if (k <= 0) return false;
    buf[k] = 0;
    return true;
#endif
}

void os_terminate(int code) { _exit(code); }

void *os_dl_open(const char *path) { return dlopen(path, RTLD_NOW | RTLD_LOCAL); }
void *os_dl_sym(void *lib, const char *name) { return dlsym(lib, name); }
const char *os_dl_error(void) {
    const char *e = dlerror();
    return e ? e : "?";
}

int os_reexec(void) {
    char exe[4096];
    if (!os_exe_path(exe, sizeof exe)) return 1;
#ifdef __APPLE__
    char **argv = *_NSGetArgv();
#else
    static char *argv[64];
    static char cmd[8192];
    FILE *f = fopen("/proc/self/cmdline", "rb");
    size_t len = f ? fread(cmd, 1, sizeof cmd - 1, f) : 0;
    if (f) fclose(f);
    int argc = 0;
    for (size_t i = 0; i < len && argc < 63; i += strlen(cmd + i) + 1) argv[argc++] = cmd + i;
    argv[argc] = NULL;
#endif
    execv(exe, argv);  // (in place: who started the game knows it by its process)
    return 1;
}

const char *os_player_name(void) {
    const char *name = getenv("NX_PLAYER_NAME");
    return name && *name ? name : NULL;
}

void os_enter_rundir(void) {  // (the player's exe: playdir when there is one; os_win.c)
    char dir[4096];
    if (!os_exe_path(dir, sizeof dir - 16)) return;
    char *slash = strrchr(dir, '/');
    if (!slash) return;
    size_t l = strlen(slash + 1);
    bool priv = l > 5 && !strcmp(slash + 1 + l - 5, "_priv");
    struct stat st;
    if (!priv) {
        strcpy(slash + 1, "playdir");
        if (!stat(dir, &st) && S_ISDIR(st.st_mode)) {
            if (chdir(dir)) {}
            return;
        }
    }
    strcpy(slash + 1, "rundir");
    if (!stat(dir, &st) && S_ISDIR(st.st_mode)) {
        if (chdir(dir)) {}
    }
}

// One instance per game: a lock on $TMPDIR/nxnative.<exe name>.lock, held for the life of the process.
bool os_single_instance(void) {
    char exe[4096], path[4200];
    if (!os_exe_path(exe, sizeof exe)) return true;
    const char *b = strrchr(exe, '/');
    const char *tmp = getenv("TMPDIR");
    snprintf(path, sizeof path, "%s/nxnative.%s.lock", tmp && *tmp ? tmp : "/tmp", b ? b + 1 : exe);
    int fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0) return true;
    if (flock(fd, LOCK_EX | LOCK_NB)) {
        close(fd);
        fprintf(stderr, "This game is already running (%s).\n", path);
        return false;
    }
    return true;  // (the descriptor stays open: released when the process ends)
}

// ---- files
static __thread int g_file_err;
static void file_failed(void) {
    int e = errno;
    g_file_err = e == ENOENT || e == ENOTDIR ? OS_ERR_NOT_FOUND
                 : e == EEXIST               ? OS_ERR_EXISTS
                 : e == ENOTEMPTY            ? OS_ERR_NOT_EMPTY
                                             : OS_ERR_OTHER;
}
int os_file_error(void) { return g_file_err; }

OsFile os_file_open(const char *path, int flags) {
    int f = (flags & OS_OPEN_WRITE) ? ((flags & OS_OPEN_READ) ? O_RDWR : O_WRONLY) : O_RDONLY;
    if (flags & OS_OPEN_CREATE_NEW) f |= O_CREAT | O_EXCL;
    int fd = open(path, f | O_CLOEXEC, 0644);
    if (fd < 0) { file_failed(); return OS_FILE_NONE; }
    return (OsFile)fd;
}
void os_file_close(OsFile f) { close((int)f); }
int64_t os_file_pread(OsFile f, void *dst, uint64_t n, uint64_t off) {
    uint64_t got = 0;
    wt_prep_write((uint64_t)(uintptr_t)dst, n);  // (a write-protected page would make pread fail with EFAULT)
    while (got < n) {
        ssize_t r = pread((int)f, (char *)dst + got, n - got, (off_t)(off + got));
        if (r < 0 && errno == EINTR) continue;
        if (r < 0) { file_failed(); return got ? (int64_t)got : -1; }
        if (r == 0) break;
        got += (uint64_t)r;
    }
    return (int64_t)got;
}
bool os_file_pwrite(OsFile f, const void *src, uint64_t n, uint64_t off) {
    uint64_t put = 0;
    while (put < n) {
        ssize_t r = pwrite((int)f, (const char *)src + put, n - put, (off_t)(off + put));
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) { file_failed(); return false; }
        put += (uint64_t)r;
    }
    return true;
}
uint64_t os_file_size(OsFile f) {
    struct stat st;
    return fstat((int)f, &st) ? 0 : (uint64_t)st.st_size;
}
bool os_file_set_size(OsFile f, uint64_t size) {
    if (!ftruncate((int)f, (off_t)size)) return true;
    file_failed();
    return false;
}
void os_file_flush(OsFile f) { fsync((int)f); }
int os_path_type(const char *path) {
    struct stat st;
    if (stat(path, &st)) { file_failed(); return 0; }
    return S_ISDIR(st.st_mode) ? 2 : 1;
}
bool os_file_remove(const char *path) {
    if (!unlink(path)) return true;
    file_failed();
    return false;
}
bool os_dir_make(const char *path) {
    if (!mkdir(path, 0755)) return true;
    file_failed();
    return false;
}
bool os_dir_remove(const char *path) {
    if (!rmdir(path)) return true;
    file_failed();
    return false;
}
bool os_path_rename(const char *from, const char *to) {
    if (!rename(from, to)) return true;
    file_failed();
    return false;
}
bool os_dir_each(const char *dir, void (*fn)(const char *name, bool is_dir, uint64_t size, void *arg), void *arg) {
    DIR *d = opendir(dir);
    if (!d) { file_failed(); return false; }
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        struct stat st;
        bool isdir = false;
        uint64_t size = 0;
        if (!fstatat(dirfd(d), e->d_name, &st, 0)) {
            isdir = S_ISDIR(st.st_mode);
            size = (uint64_t)st.st_size;
        }
        fn(e->d_name, isdir, size, arg);
    }
    closedir(d);
    return true;
}

// ---- crash reports
static const char *host_name(uint64_t pc, uint64_t *off) {
    const char *s = rt_host_fn_name(pc, off);
    Dl_info di;
    bool have = dladdr((void *)(uintptr_t)pc, &di) && di.dli_fname;
    if (s) {  // (+ the image offset: the guess is only "the last recompiled function before pc", which may be wrong)
        static __thread char gbuf[200];
        snprintf(gbuf, sizeof gbuf, "[exe+%llx] %s",
                 (unsigned long long)(have ? pc - (uint64_t)(uintptr_t)di.dli_fbase : 0), s);
        return gbuf;
    }
    if (have) {
        static __thread char buf[600];
        const char *b = strrchr(di.dli_fname, '/');
        if (di.dli_sname) {
            snprintf(buf, sizeof buf, "%s!%s", b ? b + 1 : di.dli_fname, di.dli_sname);
            *off = pc - (uint64_t)(uintptr_t)di.dli_saddr;
        } else {
            snprintf(buf, sizeof buf, "%s", b ? b + 1 : di.dli_fname);
            *off = pc - (uint64_t)(uintptr_t)di.dli_fbase;
        }
        return buf;
    }
    return NULL;
}

void os_print_host_backtrace(void) {
    void *frames[64];
    int n = backtrace(frames, 64);
    for (int i = 1; i < n; i++) {
        uint64_t off = 0;
        const char *s = host_name((uint64_t)(uintptr_t)frames[i], &off);
        fprintf(stderr, "  #%-2d %p %s+%llx\n", i - 1, frames[i], s ? s : "?", (unsigned long long)off);
    }
}

#ifdef __APPLE__
static thread_act_t mach_thread(OsThread t) { return pthread_mach_thread_np((pthread_t)t); }
bool os_thread_suspend(OsThread t) {
    // (synchronous, as SuspendThread + GetThreadContext: once it returns the thread runs no more user code)
    return thread_suspend(mach_thread(t)) == KERN_SUCCESS;
}
void os_thread_resume(OsThread t) { thread_resume(mach_thread(t)); }

// A running thread's host stack (diagnostics: a guest thread that spins instead of waiting), by its frame pointers
// (always kept on Apple platforms). Taken while it is suspended, printed after it resumes.
void os_print_thread_backtrace(OsThread t) {
    uint64_t frames[16];
    int n = 0;
    thread_act_t th = mach_thread(t);
    if (thread_suspend(th) != KERN_SUCCESS) return;
    uint64_t pc = 0, fp = 0;
#if defined(__aarch64__)
    arm_thread_state64_t ts;
    mach_msg_type_number_t cnt = ARM_THREAD_STATE64_COUNT;
    if (thread_get_state(th, ARM_THREAD_STATE64, (thread_state_t)&ts, &cnt) == KERN_SUCCESS) {
        pc = (uint64_t)arm_thread_state64_get_pc(ts);
        fp = (uint64_t)arm_thread_state64_get_fp(ts);
    }
#elif defined(__x86_64__)
    x86_thread_state64_t ts;
    mach_msg_type_number_t cnt = x86_THREAD_STATE64_COUNT;
    if (thread_get_state(th, x86_THREAD_STATE64, (thread_state_t)&ts, &cnt) == KERN_SUCCESS) {
        pc = ts.__rip;
        fp = ts.__rbp;
    }
#endif
    if (pc) frames[n++] = pc;
    for (uint64_t prev = 0; n < 16 && fp && !(fp & 7) && fp > prev && os_readable(fp, 16); prev = fp) {
        uint64_t lr = ((uint64_t *)(uintptr_t)fp)[1] & 0x0000FFFFFFFFFFFFull;  // (pointer authentication bits off)
        if (!lr) break;
        frames[n++] = lr;
        fp = ((uint64_t *)(uintptr_t)fp)[0];
    }
    thread_resume(th);
    for (int i = 0; i < n; i++) {
        uint64_t off = 0;
        const char *s = host_name(frames[i], &off);
        fprintf(stderr, "    host #%-2d %s+%llx\n", i, s ? s : "?", (unsigned long long)off);
    }
}
#else
bool os_thread_suspend(OsThread t) { (void)t; return false; }  // (kernel64.c: no preemption then)
void os_thread_resume(OsThread t) { (void)t; }
void os_print_thread_backtrace(OsThread t) { (void)t; }
#endif

void os_watch_arm(uint64_t addr) { (void)addr; }  // (no hardware watchpoints here)
void os_wtrap_arm(uint64_t addr, uint64_t size, const char *what) { (void)addr, (void)size, (void)what; }
void os_watch_thread(OsThread t) {
    (void)t;
    static int warned;
    if (!warned && (getenv("NX_WATCH") || getenv("NX_BREAK"))) {
        warned = 1;
        fprintf(stderr, "[watch] NX_WATCH / NX_BREAK: hardware watchpoints are Windows-only for now\n");
    }
}

// A player's run (stderr a terminal) keeps its log too: stderr goes through a pipe that a thread copies to the
// terminal and to rundir/player.log (the run before: player.prev.log). Runs whose stderr is a file or pipe (nx.py)
// are left alone.
static pthread_t tee_thread;
static bool tee_on;
static int tee_fd[3];  // pipe read end, terminal, file
static void *tee_main(void *arg) {
    (void)arg;
    char buf[16384];
    ssize_t n;
    while ((n = read(tee_fd[0], buf, sizeof buf)) > 0 || (n < 0 && errno == EINTR)) {
        if (n <= 0) continue;
        if (write(tee_fd[1], buf, (size_t)n) < 0) {}
        if (write(tee_fd[2], buf, (size_t)n) < 0) {}
    }
    fsync(tee_fd[2]);
    return NULL;
}
void os_log_tee(void) {
    if (!isatty(2)) return;
    rename("player.log", "player.prev.log");
    int file = open("player.log", O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644), p[2];
    if (file < 0 || pipe(p)) return;
    tee_fd[0] = p[0];
    tee_fd[1] = dup(2);
    tee_fd[2] = file;
    if (dup2(p[1], 2) < 0) return;
    close(p[1]);
    setvbuf(stderr, NULL, _IONBF, 0);
    tee_on = !pthread_create(&tee_thread, NULL, tee_main, NULL);
}
// before the process ends: the pipe's last bytes reach the file (the reader sees end of file once stderr closes)
void os_log_tee_flush(void) {
    if (!tee_on) return;
    tee_on = false;
    fflush(stderr);
    close(2);
    pthread_join(tee_thread, NULL);
}

static void alt_stack_install(void) {
    stack_t ss = {.ss_size = 256 << 10};
    ss.ss_sp = mmap(NULL, ss.ss_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (ss.ss_sp != MAP_FAILED) sigaltstack(&ss, NULL);
}

_Thread_local char os_thread_doing[256];
static void crash_handler(int sig, siginfo_t *si, void *ucv) {
    if ((sig == SIGSEGV || sig == SIGBUS) && wt_fault((uint64_t)(uintptr_t)si->si_addr)) return;  // (a tracked write)
    ucontext_t *uc = ucv;
    uint64_t pc = 0, off = 0;
#if defined(__APPLE__) && defined(__aarch64__)
    pc = (uint64_t)arm_thread_state64_get_pc(uc->uc_mcontext->__ss);
#elif defined(__APPLE__) && defined(__x86_64__)
    pc = uc->uc_mcontext->__ss.__rip;
#elif defined(__linux__) && defined(__aarch64__)
    pc = uc->uc_mcontext.pc;
#elif defined(__linux__) && defined(__x86_64__)
    pc = (uint64_t)uc->uc_mcontext.gregs[REG_RIP];
#endif
    const char *s = host_name(pc, &off);
    fprintf(stderr, "\n*** signal %d (%s) at host %llx (%s+%llx)\n", sig, strsignal(sig), (unsigned long long)pc,
            s ? s : "?", (unsigned long long)off);
    if (os_thread_doing[0]) fprintf(stderr, "    this thread was %s\n", os_thread_doing);
    extern __thread const char *rt_last_hle;
    extern __thread uint64_t rt_last_hle_lr;
    if (rt_last_hle)  // (which host function, if the fault is in one)
        fprintf(stderr, "    last host function entered: %s (from guest %llx)\n", rt_last_hle,
                (unsigned long long)rt_last_hle_lr);
    if (sig == SIGSEGV || sig == SIGBUS) {
        uint64_t fa = (uint64_t)(uintptr_t)si->si_addr;
        if (fa >= GUEST_LO && fa < GUEST_HI)
            fprintf(stderr, "    access to guest address %llx (not mapped)\n", (unsigned long long)fa);
        else
            fprintf(stderr, "    access to host address %llx\n", (unsigned long long)fa);
    }
#if defined(__APPLE__) && defined(__aarch64__)
    if (pc >= GUEST_LO && pc < GUEST_HI) {  // (nce: the fault is in the game's own code, the Cpu below is older)
        const uint64_t *x = uc->uc_mcontext->__ss.__x;
        fprintf(stderr, "    registers at the fault (lr %llx):\n", (unsigned long long)arm_thread_state64_get_lr(uc->uc_mcontext->__ss));
        for (int i = 0; i < 29; i++) fprintf(stderr, "    x%-2d %016llx%s", i, (unsigned long long)x[i], i % 4 == 3 ? "\n" : "");
        fprintf(stderr, "\n");
    }
#endif
    rt_fatal_trace();
    os_log_tee_flush();
    _exit(3);
}

void os_crash_handler_install(void) {
    static int done;
    if (done) return;
    done = 1;
    alt_stack_install();  // (the main thread's; the others get theirs in thread_tramp)
    struct sigaction sa = {0};
    sa.sa_sigaction = crash_handler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    int sigs[] = {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGTRAP};
    for (unsigned i = 0; i < sizeof sigs / sizeof *sigs; i++) sigaction(sigs[i], &sa, NULL);
    signal(SIGPIPE, SIG_IGN);
}

// (the pages a start touches, read ahead: Windows only so far, os_win.c)
void os_hot_region(int region, const void *base, uint64_t size) { (void)region, (void)base, (void)size; }
void os_hot_start(uint64_t (*frames)(void)) { (void)frames; }
#endif
