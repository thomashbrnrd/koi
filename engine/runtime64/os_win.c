// Windows implementation of os.h (os_posix.c: the others).
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <intrin.h>
#include <mmsystem.h>
#include <process.h>
#include <io.h>
#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <stdlib.h>

#include "rt64.h"

_Static_assert(sizeof(OsMutex) == sizeof(SRWLOCK), "OsMutex");
_Static_assert(sizeof(OsCond) == sizeof(CONDITION_VARIABLE), "OsCond");

void os_mutex_lock(OsMutex *m) { AcquireSRWLockExclusive((SRWLOCK *)m); }
void os_mutex_unlock(OsMutex *m) { ReleaseSRWLockExclusive((SRWLOCK *)m); }

void (*os_block_hook)(void);  // (kernel64.c: a guest thread gives its core up before host code blocks)

bool os_cond_wait(OsCond *c, OsMutex *m, int64_t timeout_ns) {
    if (os_block_hook) os_block_hook();
    DWORD ms = timeout_ns < 0 ? INFINITE : (DWORD)((timeout_ns + 999999) / 1000000);
    if (SleepConditionVariableSRW((CONDITION_VARIABLE *)c, (SRWLOCK *)m, ms, 0)) return true;
    return GetLastError() != ERROR_TIMEOUT;
}
void os_cond_signal(OsCond *c) { WakeConditionVariable((CONDITION_VARIABLE *)c); }
void os_cond_broadcast(OsCond *c) { WakeAllConditionVariable((CONDITION_VARIABLE *)c); }

typedef struct { void (*fn)(void *); void *arg; } ThreadStart;
static unsigned __stdcall thread_tramp(void *p) {
    ThreadStart s = *(ThreadStart *)p;
    free(p);
    s.fn(s.arg);
    return 0;
}
OsThread os_thread_create(void (*fn)(void *), void *arg, uint64_t stack_size) {
    ThreadStart *s = malloc(sizeof *s);
    s->fn = fn;
    s->arg = arg;
    // (guest recursion runs on the host stack: reserve a lot, commit as it grows)
    uintptr_t h = _beginthreadex(NULL, (unsigned)stack_size, thread_tramp, s, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
    if (!h) FATAL("cannot create a thread\n");
    return (OsThread)h;
}
void os_thread_join(OsThread t) { WaitForSingleObject((HANDLE)t, INFINITE); }
void os_yield(void) { SwitchToThread(); }

void os_sleep_ns(uint64_t ns) {
    if (os_block_hook) os_block_hook();
    static __thread HANDLE timer;
    if (!timer) timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    LARGE_INTEGER due = {.QuadPart = -(LONGLONG)(ns / 100 ? ns / 100 : 1)};
    if (timer && SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE)) WaitForSingleObject(timer, INFINITE);
    else Sleep((DWORD)(ns / 1000000));
}

uint64_t os_host_now_ns(void) {
    static LARGE_INTEGER freq;
    if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    uint64_t q = (uint64_t)t.QuadPart, f = (uint64_t)freq.QuadPart;
    return q / f * 1000000000ull + q % f * 1000000000ull / f;
}

// The guest's clock (system tick, waits, vsync, GPU timestamps) leaves out the time the process spent frozen by
// nxhub (host64.c), as a Switch's tick does not jump on waking from sleep. Frozen: the clock stops at the guest time
// of the freeze (threads still run until nxhub suspends the process, and again before the thaw is handled). Thawed:
// the offset moves first, then the stop is lifted, so the clock never goes back or jumps.
static volatile uint64_t g_clock_skipped, g_clock_frozen;  // (frozen: guest time + 1 at the freeze, 0 when running)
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
    unsigned v = 0;
    extern int __cdecl rand_s(unsigned int *);
    rand_s(&v);
    return v;
}

// ---- guest memory: the window is reserved once and committed per region
static bool g_write_watch;  // (os_written_pages)
bool os_reserve_guest(void) {
    // With write tracking (MEM_WRITE_WATCH, as LAS's platform/windows.c): the renderer re-reads only pages the CPU
    // wrote (texture change checks, the vertex / index cache). NX_NO_WRITE_WATCH=1, or refused: none.
    void *p = NULL;
    if (!getenv("NX_NO_WRITE_WATCH"))
        p = VirtualAlloc((void *)(uintptr_t)GUEST_LO, GUEST_HI - GUEST_LO, MEM_RESERVE | MEM_WRITE_WATCH, PAGE_READWRITE);
    if (p == (void *)(uintptr_t)GUEST_LO) g_write_watch = true;
    else p = VirtualAlloc((void *)(uintptr_t)GUEST_LO, GUEST_HI - GUEST_LO, MEM_RESERVE, PAGE_READWRITE);
    return p == (void *)(uintptr_t)GUEST_LO;
}

// Committed 64 KB granules of the guest window (os_commit). Guest memory is only ever committed here, never
// decommitted or protected, so this answers os_readable inside the window exactly. VirtualQuery there is slow: in
// the window's one reservation it walks the page tables of the whole committed run around the address (the 3 GB
// heap: milliseconds a call), and cmdbuf.c's overflow-chunk collection asks for every kept chunk on every command
// buffer finalize - toad fell to 2 fps.
#define GRAN_SHIFT 16
static volatile LONG64 g_committed[((GUEST_HI - GUEST_LO) >> GRAN_SHIFT) / 64];

bool os_readable(uint64_t addr, uint64_t size) {
    if (addr >= GUEST_LO && size && addr + size <= GUEST_HI && addr + size > addr) {
        for (uint64_t g = (addr - GUEST_LO) >> GRAN_SHIFT; g <= (addr + size - 1 - GUEST_LO) >> GRAN_SHIFT; g++)
            if (!(g_committed[g / 64] & (1ll << (g % 64)))) return false;
        return true;
    }
    MEMORY_BASIC_INFORMATION mi;
    for (uint64_t a = addr; a < addr + size; a = (uint64_t)(uintptr_t)mi.BaseAddress + mi.RegionSize)
        if (!VirtualQuery((void *)(uintptr_t)a, &mi, sizeof mi) || mi.State != MEM_COMMIT ||
            (mi.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
            return false;
    return true;
}

// Pages of [addr, addr + size) written since the last query (the query resets them): their addresses into pages[],
// the page size into *page. -1: no tracking. More than max: max reported, and all of them reset (the caller then
// treats the whole range as written).
int os_written_pages(uint64_t addr, uint64_t size, uint64_t *pages, int max, uint64_t *page) {
    if (!g_write_watch || addr < GUEST_LO || addr + size > GUEST_HI || max <= 0) return -1;
    ULONG_PTR n = (ULONG_PTR)max;
    DWORD gran = 4096;
    if (GetWriteWatch(WRITE_WATCH_FLAG_RESET, (void *)(uintptr_t)addr, (SIZE_T)size, (PVOID *)pages, &n, &gran) != 0) return -1;
    *page = gran;
    if (n >= (ULONG_PTR)max) ResetWriteWatch((void *)(uintptr_t)addr, (SIZE_T)size);
    return (int)n;
}
// (generation-based write tracking: not here - the Vulkan backend asks GetWriteWatch above; every range reads as written)
uint64_t os_wtrack_now(void) { return 1; }
void os_wtrack_protect(uint64_t addr, uint64_t size) { (void)addr, (void)size; }
bool os_wtrack_since(uint64_t addr, uint64_t size, uint64_t stamp) { (void)addr, (void)stamp; return size != 0; }
void os_wtrack_touch(uint64_t addr, uint64_t size) { (void)addr, (void)size; }
void os_wtrack_stats(uint64_t *faults, uint64_t *protects) { *faults = *protects = 0; }

int os_reexec(void) {
    // (the same log: without these the new process's output went nowhere, and a run that re-executed looked hung)
    STARTUPINFOW si = {.cb = sizeof si, .dwFlags = STARTF_USESTDHANDLES, .hStdInput = GetStdHandle(STD_INPUT_HANDLE),
                       .hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE), .hStdError = GetStdHandle(STD_ERROR_HANDLE)};
    PROCESS_INFORMATION pi;
    if (!CreateProcessW(NULL, GetCommandLineW(), NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi)) return 1;
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    return (int)code;
}

const char *os_player_name(void) {
    static char name[64];
    wchar_t w[32];
    DWORD n = GetEnvironmentVariableW(L"NX_PLAYER_NAME", w, 32);
    if (!n || n >= 32 || !WideCharToMultiByte(CP_UTF8, 0, w, -1, name, sizeof name, NULL, NULL)) return NULL;
    return name;
}

// The player's exe (<title>.exe) runs in playdir when there is one, the agent's (<title>_priv.exe) in rundir: each its
// own logs, caches and scratch files, so nx.py run / ctl can test while the player plays (nx.py play makes playdir).
void os_enter_rundir(void) {
    wchar_t dir[MAX_PATH + 16];
    DWORD n = GetModuleFileNameW(NULL, dir, MAX_PATH);
    if (!n || n >= MAX_PATH) return;
    wchar_t *slash = wcsrchr(dir, L'\\');
    if (!slash) return;
    wchar_t *dot = wcsrchr(slash, L'.');
    bool priv = dot && dot - slash > 5 && !_wcsnicmp(dot - 5, L"_priv", 5);
    DWORD a = INVALID_FILE_ATTRIBUTES;
    if (!priv) {
        wcscpy(slash + 1, L"playdir");
        a = GetFileAttributesW(dir);
    }
    if (a == INVALID_FILE_ATTRIBUTES || !(a & FILE_ATTRIBUTE_DIRECTORY)) {
        wcscpy(slash + 1, L"rundir");
        a = GetFileAttributesW(dir);
    }
    if (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY)) SetCurrentDirectoryW(dir);
}

// One instance per game: two would write the same saves. The mutex is "nxnative.<exe name without .exe>", held
// for the life of the process (hub/nxhub.c shows the game as running while it exists). Taken after
// os_reserve_guest, so a re-exec for the address window (whose parent waits) doesn't see its own parent.
bool os_single_instance(void) {
    char exe[MAX_PATH], name[MAX_PATH + 16];
    DWORD n = GetModuleFileNameA(NULL, exe, sizeof exe);
    if (!n || n >= sizeof exe) return true;
    char *b = strrchr(exe, '\\'), *dot = strrchr(exe, '.');
    if (dot && dot > b) *dot = 0;
    snprintf(name, sizeof name, "Local\\nxnative.%s", b ? b + 1 : exe);
    HANDLE m = CreateMutexA(NULL, TRUE, name);
    if (m && GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(m);
        MessageBoxA(NULL, "This game is already running.", name + 6, MB_ICONINFORMATION | MB_OK);
        return false;
    }
    return true;  // (the handle stays open: released when the process ends)
}

void os_commit(uint64_t addr, uint64_t size) {
    uint64_t a = addr & ~0xFFFFull, e = (addr + size + 0xFFFF) & ~0xFFFFull;
    if (e > a && !VirtualAlloc((void *)(uintptr_t)a, e - a, MEM_COMMIT, PAGE_READWRITE))
        FATAL("cannot commit guest memory %llx-%llx (error %lu)\n", (unsigned long long)a,
              (unsigned long long)e, GetLastError());
    for (uint64_t g = a; g < e; g += 1ull << GRAN_SHIFT)  // (os_readable)
        if (g >= GUEST_LO && g < GUEST_HI) {
            uint64_t i = (g - GUEST_LO) >> GRAN_SHIFT;
            InterlockedOr64(&g_committed[i / 64], 1ll << (i % 64));
        }
    // The first page of every 4 MB gets another protection (read / write / execute: the same for the guest, which only
    // reads and writes it): VirtualQuery reports a run of pages alike as one region, and finding where that region ends
    // walks the page tables of all of it. The Vulkan driver asks it of each block of guest memory the GPU imports
    // (vkAllocateMemory from a host pointer, exec.c vk_import_host): in one committed run as large as the heap that took
    // 15-60 ms an import - Mario Kart 8 Deluxe's race start stood still for most of 2 s importing the course's 4 MB
    // heap chunks. Cut every 4 MB, it walks at most that far. NX_NO_COMMIT_SPLIT=1: not cut.
    static int split = -1;
    if (split < 0) split = getenv("NX_NO_COMMIT_SPLIT") == NULL;
    if (split)
        for (uint64_t b = (a + (4ull << 20) - 1) & ~((4ull << 20) - 1); b < e; b += 4ull << 20) {
            DWORD old;
            VirtualProtect((void *)(uintptr_t)b, 4096, PAGE_EXECUTE_READWRITE, &old);
        }
}

// ---- crash reports
static const char *host_name(uint64_t pc, uint64_t *off) {
    const char *s = rt_host_fn_name(pc, off);
    HMODULE m = NULL;
    if (s) {  // (+ the exe offset: the guess is only "the last recompiled function before pc", which may be wrong)
        static __thread char gbuf[200];
        uint64_t rva = 0;
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               (const char *)(uintptr_t)pc, &m))
            rva = pc - (uint64_t)(uintptr_t)m;
        snprintf(gbuf, sizeof gbuf, "[exe+%llx] %s", (unsigned long long)rva, s);
        return gbuf;
    }
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (const char *)(uintptr_t)pc, &m)) {
        static __thread char buf[MAX_PATH + 32];
        char path[MAX_PATH];
        GetModuleFileNameA(m, path, sizeof path);
        const char *b = strrchr(path, '\\');
        snprintf(buf, sizeof buf, "%s", b ? b + 1 : path);
        *off = pc - (uint64_t)(uintptr_t)m;
        return buf;
    }
    return NULL;
}

void os_print_host_backtrace(void) {
    void *frames[64];
    USHORT n = RtlCaptureStackBackTrace(1, 64, frames, NULL);
    for (USHORT i = 0; i < n; i++) {
        uint64_t off = 0;
        const char *s = host_name((uint64_t)(uintptr_t)frames[i], &off);
        fprintf(stderr, "  #%-2u %p %s+%llx\n", i, frames[i], s ? s : "?", (unsigned long long)off);
    }
}

bool os_thread_suspend(OsThread t) {
    if (SuspendThread((HANDLE)t) == (DWORD)-1) return false;
    CONTEXT ctx = {.ContextFlags = CONTEXT_CONTROL};  // (SuspendThread is asynchronous: this waits for it)
    GetThreadContext((HANDLE)t, &ctx);
    return true;
}
void os_thread_resume(OsThread t) { ResumeThread((HANDLE)t); }
void os_thread_set_urgent(void) {
    // (a hybrid CPU's scheduler keeps it on the performance cores: above-normal priority, and execution speed never
    // throttled - an efficiency core made the backend thread's frame ~15% slower)
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    THREAD_POWER_THROTTLING_STATE pt = {.Version = THREAD_POWER_THROTTLING_CURRENT_VERSION,
                                        .ControlMask = THREAD_POWER_THROTTLING_EXECUTION_SPEED, .StateMask = 0};
    SetThreadInformation(GetCurrentThread(), ThreadPowerThrottling, &pt, sizeof pt);
}
uint64_t os_thread_cpu_ns(void) {  // (its cycles - QueryThreadCycleTime counts at the time-stamp counter's rate)
    static double ns_per_cycle;
    if (!ns_per_cycle) {
        LARGE_INTEGER f, a, b;
        QueryPerformanceFrequency(&f);
        QueryPerformanceCounter(&a);
        uint64_t c0 = __rdtsc();
        Sleep(20);
        QueryPerformanceCounter(&b);
        ns_per_cycle = (double)(b.QuadPart - a.QuadPart) * 1e9 / (double)f.QuadPart / (double)(__rdtsc() - c0);
    }
    ULONG64 c = 0;
    QueryThreadCycleTime(GetCurrentThread(), &c);
    return (uint64_t)((double)c * ns_per_cycle);
}
// ---- what else the machine does (slow64.c)
static uint64_t ft_ns(FILETIME f) { return (((uint64_t)f.dwHighDateTime << 32) | f.dwLowDateTime) * 100; }
bool os_cpu_times(uint64_t *sys_busy_ns, uint64_t *sys_total_ns, uint64_t *proc_ns) {
    FILETIME idle, kern, user, c, e, pk, pu;
    if (!GetSystemTimes(&idle, &kern, &user) || !GetProcessTimes(GetCurrentProcess(), &c, &e, &pk, &pu)) return false;
    *sys_total_ns = ft_ns(kern) + ft_ns(user);  // (kernel time includes the idle time)
    *sys_busy_ns = *sys_total_ns - ft_ns(idle);
    *proc_ns = ft_ns(pk) + ft_ns(pu);
    return true;
}
uint32_t os_pid(void) { return (uint32_t)GetCurrentProcessId(); }
int os_cpu_count(void) {
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    return (int)si.dwNumberOfProcessors;
}
#include <tlhelp32.h>
int os_processes_cpu(OsProcCpu *out, int max) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    PROCESSENTRY32 pe = {.dwSize = sizeof pe};
    int n = 0;
    for (BOOL ok = Process32First(snap, &pe); ok && n < max; ok = Process32Next(snap, &pe)) {
        if (!pe.th32ProcessID) continue;  // (the idle process)
        HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID);
        if (!h) continue;
        FILETIME c, e, k, u;
        if (GetProcessTimes(h, &c, &e, &k, &u)) {
            out[n].pid = pe.th32ProcessID;
            out[n].cpu_ns = ft_ns(k) + ft_ns(u);
            snprintf(out[n].name, sizeof out[n].name, "%s", pe.szExeFile);
            n++;
        }
        CloseHandle(h);
    }
    CloseHandle(snap);
    return n;
}
#include <psapi.h>
bool os_memory(uint64_t *avail_bytes, uint64_t *page_faults) {
    MEMORYSTATUSEX ms = {.dwLength = sizeof ms};
    PROCESS_MEMORY_COUNTERS pc = {.cb = sizeof pc};
    if (!GlobalMemoryStatusEx(&ms) || !GetProcessMemoryInfo(GetCurrentProcess(), &pc, sizeof pc)) return false;
    *avail_bytes = ms.ullAvailPhys;
    *page_faults = pc.PageFaultCount;
    return true;
}
bool os_process_memory(uint64_t *resident_bytes) {
    PROCESS_MEMORY_COUNTERS pc = {.cb = sizeof pc};
    if (!GetProcessMemoryInfo(GetCurrentProcess(), &pc, sizeof pc)) return false;
    *resident_bytes = pc.WorkingSetSize;
    return true;
}
// NVML (nvml.dll, with the NVIDIA driver): the GPU's utilization, and this process's share where the GPU reports
// per-process samples
typedef struct { unsigned int gpu, memory; } NvmlUtil;
typedef struct { unsigned int pid; unsigned long long ts; unsigned int sm, mem, enc, dec; } NvmlProcUtil;
bool os_gpu_busy(int *all_pct, int *process_pct) {
    static int state = -1;  // 1: NVML up
    static void *dev;
    static int (*util)(void *, NvmlUtil *);
    static int (*proc_util)(void *, NvmlProcUtil *, unsigned int *, unsigned long long);
    static unsigned long long seen;
    if (state < 0) {
        state = 0;
        HMODULE m = LoadLibraryA("nvml.dll");
        int (*init)(void) = m ? (int (*)(void))(void *)GetProcAddress(m, "nvmlInit_v2") : NULL;
        int (*get)(unsigned int, void **) = m ? (int (*)(unsigned int, void **))(void *)GetProcAddress(m, "nvmlDeviceGetHandleByIndex_v2") : NULL;
        util = m ? (int (*)(void *, NvmlUtil *))(void *)GetProcAddress(m, "nvmlDeviceGetUtilizationRates") : NULL;
        proc_util = m ? (int (*)(void *, NvmlProcUtil *, unsigned int *, unsigned long long))(void *)GetProcAddress(m, "nvmlDeviceGetProcessUtilization") : NULL;
        if (init && get && util && !init() && !get(0, &dev)) state = 1;
    }
    if (state != 1) return false;
    NvmlUtil u;
    if (util(dev, &u)) return false;
    *all_pct = (int)u.gpu;
    *process_pct = -1;
    if (proc_util) {
        NvmlProcUtil s[64];
        unsigned int n = 64;
        unsigned long long last = seen;
        if (!proc_util(dev, s, &n, last)) {
            unsigned int sum = 0, k = 0;
            for (unsigned int i = 0; i < n; i++) {
                if (s[i].ts > seen) seen = s[i].ts;
                if (s[i].pid == GetCurrentProcessId()) sum += s[i].sm, k++;
            }
            *process_pct = k ? (int)(sum / k) : 0;
        }
    }
    return true;
}
// This process's GPU use as Task Manager shows it (any vendor): the "GPU Engine" counters' utilization, summed per
// engine type, the busiest type; the "GPU Process Memory" counters' dedicated (VRAM) bytes. pdh.dll, loaded here.
typedef struct { DWORD status; union { LONG l; double d; LONGLONG ll; }; } PdhValue;
typedef struct { wchar_t *name; PdhValue v; } PdhItem;
bool os_gpu_process(float *busy_pct, uint64_t *vram_bytes) {
    static int state = -1;  // 1: counters up
    static HANDLE query, eng, mem;
    static LONG (WINAPI *collect)(HANDLE);
    static LONG (WINAPI *array)(HANDLE, DWORD, DWORD *, DWORD *, PdhItem *);
    if (state < 0) {
        state = 0;
        HMODULE m = LoadLibraryA("pdh.dll");
        LONG (WINAPI *open)(const wchar_t *, DWORD_PTR, HANDLE *) = m ? (void *)GetProcAddress(m, "PdhOpenQueryW") : NULL;
        LONG (WINAPI *add)(HANDLE, const wchar_t *, DWORD_PTR, HANDLE *) = m ? (void *)GetProcAddress(m, "PdhAddEnglishCounterW") : NULL;
        collect = m ? (void *)GetProcAddress(m, "PdhCollectQueryData") : NULL;
        array = m ? (void *)GetProcAddress(m, "PdhGetFormattedCounterArrayW") : NULL;
        wchar_t pe[96], pm[96];
        swprintf(pe, 96, L"\\GPU Engine(pid_%lu_*)\\Utilization Percentage", GetCurrentProcessId());
        swprintf(pm, 96, L"\\GPU Process Memory(pid_%lu_*)\\Dedicated Usage", GetCurrentProcessId());
        if (open && add && collect && array && !open(NULL, 0, &query) && !add(query, pe, 0, &eng) && !add(query, pm, 0, &mem)) {
            collect(query);  // (a rate: from the next collect on)
            state = 1;
        }
    }
    if (state != 1 || collect(query)) return false;
    static _Alignas(8) unsigned char buf[64 << 10];
    PdhItem *it = (PdhItem *)buf;
    DWORD size = sizeof buf, n = 0;
    float busy = 0;
    if (!array(eng, 0x200 /* PDH_FMT_DOUBLE */, &size, &n, it)) {
        struct { wchar_t type[32]; double sum; } types[16];
        int nt = 0;
        for (DWORD i = 0; i < n; i++) {
            const wchar_t *t = wcsstr(it[i].name, L"engtype_");
            if (!t || it[i].v.status > 1) continue;
            t += 8;
            int k = 0;
            while (k < nt && wcscmp(types[k].type, t)) k++;
            if (k == nt) {
                if (nt == 16) continue;
                wcsncpy(types[nt].type, t, 31), types[nt].type[31] = 0, types[nt++].sum = 0;
            }
            types[k].sum += it[i].v.d;
        }
        for (int k = 0; k < nt; k++) if (types[k].sum > busy) busy = (float)types[k].sum;
    }
    *busy_pct = busy > 100 ? 100 : busy;
    size = sizeof buf, n = 0;
    uint64_t vram = 0;
    if (!array(mem, 0x400 /* PDH_FMT_LARGE */, &size, &n, it))
        for (DWORD i = 0; i < n; i++) if (it[i].v.status <= 1) vram += (uint64_t)it[i].v.ll;
    *vram_bytes = vram;
    return true;
}
void os_thread_set_name(const char *name) {
    wchar_t w[64];
    if (MultiByteToWideChar(CP_UTF8, 0, name, -1, w, 64)) SetThreadDescription(GetCurrentThread(), w);
}

// A running thread's host stack (diagnostics: a guest thread that spins instead of waiting). The frames are taken
// while it is suspended and printed after it resumes (it may hold the CRT's stream lock).
void os_print_thread_backtrace(OsThread t) {
    uint64_t frames[16];
    int n = 0;
    CONTEXT ctx = {.ContextFlags = CONTEXT_FULL};
    if (SuspendThread((HANDLE)t) == (DWORD)-1) return;
    if (GetThreadContext((HANDLE)t, &ctx)) {
        for (; n < 16 && ctx.Rip; n++) {
            frames[n] = ctx.Rip;
            DWORD64 image;
            PRUNTIME_FUNCTION f = RtlLookupFunctionEntry(ctx.Rip, &image, NULL);
            if (!f) break;  // (a leaf function: no unwind data)
            void *handler;
            DWORD64 frame;
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, image, ctx.Rip, f, &ctx, &handler, &frame, NULL);
        }
    }
    ResumeThread((HANDLE)t);
    for (int i = 0; i < n; i++) {
        uint64_t off = 0;
        const char *s = host_name(frames[i], &off);
        fprintf(stderr, "    host #%-2d %s+%llx\n", i, s ? s : "?", (unsigned long long)off);
    }
}

// A player's run (double-click, nxhub: stderr is a console) keeps its log too: stderr goes through a pipe that a
// thread copies to the console and to rundir/player.log (the run before: player.prev.log). A crash used to take its
// report with it - the console window closes with the process. Runs whose stderr is already a file or pipe (nx.py)
// are left alone.
static HANDLE tee_thread;
static unsigned __stdcall tee_main(void *arg) {
    HANDLE *h = arg;  // pipe read end, console, file
    char buf[16384];
    DWORD n, w;
    while (ReadFile(h[0], buf, sizeof buf, &n, NULL) && n) {
        WriteFile(h[1], buf, n, &w, NULL);
        WriteFile(h[2], buf, n, &w, NULL);
    }
    FlushFileBuffers(h[2]);
    return 0;
}
void os_log_tee(void) {
    if (!_isatty(2)) return;
    MoveFileExA("player.log", "player.prev.log", MOVEFILE_REPLACE_EXISTING);
    static HANDLE h[3];
    h[2] = CreateFileA("player.log", GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    HANDLE wr;
    if (h[2] == INVALID_HANDLE_VALUE || !CreatePipe(&h[0], &wr, NULL, 1 << 16)) return;
    h[1] = GetStdHandle(STD_ERROR_HANDLE);
    int fd = _open_osfhandle((intptr_t)wr, _O_WRONLY | _O_BINARY);
    if (fd < 0 || _dup2(fd, 2) < 0) return;
    _close(fd);
    SetStdHandle(STD_ERROR_HANDLE, wr);
    setvbuf(stderr, NULL, _IONBF, 0);
    tee_thread = (HANDLE)_beginthreadex(NULL, 0, tee_main, h, 0, NULL);
}
// before the process ends: the pipe's last bytes reach the file (the reader sees end of file once stderr closes)
void os_log_tee_flush(void) {
    if (!tee_thread) return;
    fflush(stderr);
    _close(2);
    WaitForSingleObject(tee_thread, 2000);
}

// NX_WATCH=<addr> (hex): a hardware write watchpoint (DR0, 8 bytes) on every guest thread - who writes a word that
// gets corrupted. Each hit is logged (host function, value, guest thread and call chain) and execution goes on.
static uint64_t g_watch_addr;
// NX_WATCH=<addr>[,<addr>[,<addr>[,<addr>]]]: up to four addresses, one debug register each (DR0-DR3; with NX_BREAK set
// only the first: the breakpoints use DR1-DR3) - a value that moves between buffer slots from frame to frame
static uint64_t g_watchv[4];
static int g_nwatch;
// NX_BREAK=<guest function address>[,<b>[,<c>]] (hex): hardware execution breakpoints (DR1-DR3) on the recompiled
// code of up to three guest functions - every call is logged with its guest arguments x0-x5, caller (x30) and guest
// thread, and execution goes on. (Cpu* ABI: the function's first host argument, rcx, is the guest's Cpu.)
// NX_BREAK_X0=<value> / NX_BREAK_X2=<value> (hex): only the calls whose x0 (x2) is that value are logged (one
// object's calls, e.g. the allocations from one heap; the heap argument of a GPU memory request).
// NX_BREAK_BT=1: each logged call with its guest call chain too. NX_BREAK_MEM=<offset>[,<offset>...] (hex): and the
// 64 bytes at x0 + offset (a field of the object the call is on, e.g. a render target's size); with more offsets, a
// pointer chain: f0,0 = the 64 bytes at *(x0 + 0xf0) + 0 (an object the call's object points to).
// NX_BREAK_MEM_X=<n>: the chain starts from xn instead of x0 (an object passed by pointer, e.g. *x1).
#define NBREAK 3
static uint64_t g_break_host[NBREAK], g_break_guest[NBREAK], g_break_x0, g_break_x2, g_break_mem[4];
static int g_break_n, g_break_x0_set, g_break_x2_set, g_break_bt, g_break_mem_n, g_break_mem_x;
void os_watch_thread(OsThread t) {
    static int init;
    if (!init) {
        init = 1;
        const char *e = getenv("NX_WATCH");
        if (e) {
            for (const char *p = e; p && *p && g_nwatch < 4; p = strchr(p, ',') ? strchr(p, ',') + 1 : NULL)
                g_watchv[g_nwatch++] = strtoull(p, NULL, 16) & ~7ull;
            g_watch_addr = g_watchv[0];
        }
        if ((e = getenv("NX_BREAK"))) {
            for (const char *p = e; p && g_break_n < NBREAK; p = strchr(p, ',') ? strchr(p, ',') + 1 : NULL) {
                int i = g_break_n++;
                g_break_guest[i] = strtoull(p, NULL, 16);
                g_break_host[i] = (uint64_t)(uintptr_t)dispatch_lookup(g_break_guest[i]);
                fprintf(stderr, "[break] %llx -> host %llx\n", (unsigned long long)g_break_guest[i],
                        (unsigned long long)g_break_host[i]);
            }
            if ((e = getenv("NX_BREAK_X0"))) g_break_x0 = strtoull(e, NULL, 16), g_break_x0_set = 1;
            if ((e = getenv("NX_BREAK_X2"))) g_break_x2 = strtoull(e, NULL, 16), g_break_x2_set = 1;
            g_break_bt = getenv("NX_BREAK_BT") != NULL;
            for (const char *p = getenv("NX_BREAK_MEM"); p && g_break_mem_n < 4; p = strchr(p, ',') ? strchr(p, ',') + 1 : NULL)
                g_break_mem[g_break_mem_n++] = strtoull(p, NULL, 16);
            if ((e = getenv("NX_BREAK_MEM_X"))) g_break_mem_x = atoi(e) & 31;
        }
    }
    if (!g_watch_addr && !g_break_n) return;
    CONTEXT ctx = {.ContextFlags = CONTEXT_DEBUG_REGISTERS};
    if (SuspendThread((HANDLE)t) == (DWORD)-1) return;
    if (GetThreadContext((HANDLE)t, &ctx)) {
        if (g_watch_addr) {
            uint64_t *wr[4] = {&ctx.Dr0, &ctx.Dr1, &ctx.Dr2, &ctx.Dr3};
            // NX_WATCH_RW=1: reads too (RW 11) - who reads memory only the GPU writes (a texture it drew)
            static int rw = -1;
            if (rw < 0) rw = getenv("NX_WATCH_RW") ? 3 : 1;
            for (int i = 0; i < (g_nwatch ? g_nwatch : 1) && (i == 0 || !g_break_n); i++) {
                *wr[i] = g_nwatch ? g_watchv[i] : g_watch_addr;
                // Li = bit 2i (+ Gi), RWi = write (01) or read/write (11) at 16 + 4i, LENi = 8 bytes (10) at 18 + 4i
                ctx.Dr7 = (ctx.Dr7 & ~((0xFull << (16 + 4 * i)) | (3ull << (2 * i)))) | (1ull << (2 * i)) |
                          ((uint64_t)rw << (16 + 4 * i)) | (2ull << (18 + 4 * i));
            }
        }
        uint64_t *dr[NBREAK] = {&ctx.Dr1, &ctx.Dr2, &ctx.Dr3};
        for (int i = 0; i < g_break_n; i++) {
            if (!g_break_host[i]) continue;
            *dr[i] = g_break_host[i];
            int k = i + 1;  // DRk: Lk = bit 2k, RWk/LENk = bits 16+4k..19+4k (execute: 0, LEN 1: 0)
            ctx.Dr7 = (ctx.Dr7 & ~(0xFull << (16 + 4 * k))) | (1ull << (2 * k));
        }
        SetThreadContext((HANDLE)t, &ctx);
    }
    ResumeThread((HANDLE)t);
}
static DWORD WINAPI watch_self_helper(LPVOID h) {  // (a thread can't set its own debug registers while it runs)
    os_watch_thread((OsThread)h);
    return 0;
}
void os_watch_arm(uint64_t addr) {
    g_watch_addr = addr & ~7ull;
    g_nwatch = 0;
    fprintf(stderr, "[watch] armed on %llx\n", (unsigned long long)addr);
    kernel_watch_threads();
    HANDLE self = OpenThread(THREAD_ALL_ACCESS, FALSE, GetCurrentThreadId());  // (and the calling thread too)
    if (self) {
        HANDLE t = CreateThread(NULL, 0, watch_self_helper, self, 0, NULL);
        if (t) { WaitForSingleObject(t, INFINITE); CloseHandle(t); }
        CloseHandle(self);
    }
}
static void break_hit(EXCEPTION_POINTERS *e, uint64_t guest) {
    static volatile long hits;
    const Cpu *c = (const Cpu *)(uintptr_t)e->ContextRecord->Rcx;
    if (g_break_x0_set && c->x[0] != g_break_x0) return;
    if (g_break_x2_set && c->x[2] != g_break_x2) return;
    static long from = -1;  // NX_BREAK_FROM=<present count>: only the calls from that frame on (a per-model function
    if (from < 0) from = getenv("NX_BREAK_FROM") ? atol(getenv("NX_BREAK_FROM")) : 0;  // would fill the log by then)
    extern uint64_t renderer_present_count(void);
    if (from && renderer_present_count() < (uint64_t)from) return;
    long n = InterlockedIncrement(&hits);
    if (n > 300000) return;
    fprintf(stderr, "[break] #%ld %llx(x0=%llx x1=%llx x2=%llx x3=%llx x4=%llx x5=%llx) lr %llx t %llx\n", n,
            (unsigned long long)guest, (unsigned long long)c->x[0], (unsigned long long)c->x[1],
            (unsigned long long)c->x[2], (unsigned long long)c->x[3], (unsigned long long)c->x[4],
            (unsigned long long)c->x[5], (unsigned long long)c->x[30], (unsigned long long)c->tpidrro);
    if (g_break_mem_n) {
        uint64_t p = c->x[g_break_mem_x];
        for (int i = 0; i + 1 < g_break_mem_n && p; i++)
            p = os_readable(p + g_break_mem[i], 8) ? LD64(p + g_break_mem[i]) : 0;
        uint64_t a = p + g_break_mem[g_break_mem_n - 1];
        if (p && os_readable(a, 64)) {
            const uint32_t *m = (const uint32_t *)G2H(a);
            fprintf(stderr, "    [%llx]:", (unsigned long long)a);
            for (int i = 0; i < 16; i++) fprintf(stderr, " %08x", m[i]);
            fputc('\n', stderr);
            // NX_BREAK_WATCH=1: the first hit arms NX_WATCH on that address (host) on every guest thread - who writes
            // a field of an object whose address differs from run to run
            static int armed;
            if (!armed && getenv("NX_BREAK_WATCH")) {
                armed = 1;
                g_watch_addr = (uint64_t)(uintptr_t)G2H(a) & ~7ull;
                fprintf(stderr, "[watch] armed on %llx (host %llx)\n", (unsigned long long)a, (unsigned long long)g_watch_addr);
                CONTEXT *x = e->ContextRecord;
                x->ContextFlags |= CONTEXT_DEBUG_REGISTERS;
                x->Dr0 = g_watch_addr;
                x->Dr7 = (x->Dr7 & ~0xF0003ull) | 1 | (1ull << 16) | (2ull << 18);
                kernel_watch_threads();
            }
        }
    }
    if (g_break_bt) rt_guest_backtrace((Cpu *)c);
}
static void watch_hit(EXCEPTION_POINTERS *e, int slot) {
    static volatile long hits;
    uint64_t wa = g_nwatch ? g_watchv[slot] : g_watch_addr;  // (the address of the debug register that fired)
    // NX_WATCH_FROM=<present count>: only the writes from that frame on are logged (an address often held something else
    // before the object of interest exists: its first 200 writes were not it); NX_WATCH_MAX=<n>: log n writes (200)
    static long from = -1, max = 0;
    if (from < 0) {
        const char *f = getenv("NX_WATCH_FROM"), *m = getenv("NX_WATCH_MAX");
        from = f ? atol(f) : 0;
        max = m ? atol(m) : 200;
    }
    extern uint64_t renderer_present_count(void);
    if (from && renderer_present_count() < (uint64_t)from) return;
    long n = InterlockedIncrement(&hits);
    if (n > max) return;
    uint64_t pc = e->ContextRecord->Rip, off = 0;
    const char *s = host_name(pc, &off);
    Cpu *gc = kernel_current_cpu();  // (which guest thread: its thread local region)
    fprintf(stderr, "[watch] #%ld frame %llu %llx = %016llx (floats %g %g), written at host %s+%llx (guest TLR %llx, host thread %lu)\n", n,
            (unsigned long long)renderer_present_count(), (unsigned long long)wa,
            (unsigned long long)*(volatile uint64_t *)(uintptr_t)wa,
            (double)((volatile float *)(uintptr_t)wa)[0], (double)((volatile float *)(uintptr_t)wa)[1],
            s ? s : "?", (unsigned long long)off, (unsigned long long)(gc ? gc->tpidrro : 0), GetCurrentThreadId());
    extern __thread const char *rt_last_hle;
    if (rt_last_hle) fprintf(stderr, "    last host function entered: %s\n", rt_last_hle);
    void *frames[12];
    USHORT k = RtlCaptureStackBackTrace(0, 12, frames, NULL);
    for (USHORT i = 0; i < k; i++) {
        uint64_t o = 0;
        const char *h = host_name((uint64_t)(uintptr_t)frames[i], &o);
        if (h && strstr(h, "f_")) fprintf(stderr, "    #%u %s+%llx\n", i, h, (unsigned long long)o);
    }
    fflush(stderr);
}

// (debug) os_trap_range: guest memory protected so that the first access to it faults, is logged (read / write, the
// guest call chain) and opens the pages again - each range once. exec.c traps what the GPU drew into a render target
// the CPU can access (NX_RT_TRAP=1): which of the GPU's outputs the game's CPU reads (they never reach guest memory).
#define NTRAP 1024
static struct { uint64_t lo, hi, addr, size; bool armed; char what[96]; } g_trap[NTRAP];
static int g_ntrap;
static SRWLOCK g_trap_lock = SRWLOCK_INIT;
void os_trap_range(uint64_t addr, uint64_t size, const char *what) {
    uint64_t lo = addr & ~0xFFFull, hi = (addr + size + 0xFFF) & ~0xFFFull;
    AcquireSRWLockExclusive(&g_trap_lock);
    bool known = false;
    for (int i = 0; i < g_ntrap && !known; i++) known = g_trap[i].lo < hi && lo < g_trap[i].hi;
    DWORD old;
    if (!known && g_ntrap < NTRAP && VirtualProtect((void *)(uintptr_t)lo, hi - lo, PAGE_NOACCESS, &old)) {
        g_trap[g_ntrap] = (typeof(g_trap[0])){lo, hi, addr, size, true, {0}};
        snprintf(g_trap[g_ntrap].what, sizeof g_trap[0].what, "%s", what);
        g_ntrap++;
    }
    ReleaseSRWLockExclusive(&g_trap_lock);
}
static bool trap_hit(EXCEPTION_POINTERS *e) {
    uint64_t fa = e->ExceptionRecord->ExceptionInformation[1];
    int k = -1;
    AcquireSRWLockExclusive(&g_trap_lock);
    for (int i = 0; i < g_ntrap && k < 0; i++)
        if (g_trap[i].armed && fa >= g_trap[i].lo && fa < g_trap[i].hi) k = i;
    if (k >= 0) {
        DWORD old;
        VirtualProtect((void *)(uintptr_t)g_trap[k].lo, g_trap[k].hi - g_trap[k].lo, PAGE_READWRITE, &old);
        g_trap[k].armed = false;
    }
    ReleaseSRWLockExclusive(&g_trap_lock);
    if (k < 0) return false;
    uint64_t pc = e->ContextRecord->Rip, off = 0;
    const char *s = host_name(pc, &off);
    Cpu *gc = kernel_current_cpu();
    extern uint64_t renderer_present_count(void);
    bool inside = fa >= g_trap[k].addr && fa < g_trap[k].addr + g_trap[k].size;
    const uint8_t *v = (const uint8_t *)(uintptr_t)(fa & ~7ull);  // (what the access finds: zero = the GPU's output never got here)
    fprintf(stderr, "[trap] frame %llu: %s %llx (%s+%llx of %s) at host %s+%llx (guest TLR %llx), there: %02x%02x%02x%02x%02x%02x%02x%02x\n",
            (unsigned long long)renderer_present_count(), e->ExceptionRecord->ExceptionInformation[0] ? "write" : "read",
            (unsigned long long)fa, inside ? "texels" : "same page, outside", (unsigned long long)(fa - g_trap[k].addr),
            g_trap[k].what, s ? s : "?", (unsigned long long)off, (unsigned long long)(gc ? gc->tpidrro : 0), v[0], v[1], v[2],
            v[3], v[4], v[5], v[6], v[7]);
    void *frames[16];
    USHORT n = RtlCaptureStackBackTrace(0, 16, frames, NULL);
    for (USHORT i = 0; i < n; i++) {
        uint64_t o = 0;
        const char *h = host_name((uint64_t)(uintptr_t)frames[i], &o);
        if (h && strstr(h, "f_")) fprintf(stderr, "    #%u %s+%llx\n", i, h, (unsigned long long)o);
    }
    fflush(stderr);
    return true;
}

// (debug) os_wtrap_arm: guest memory made read-only until its first write, which is logged (who: host function, guest
// call chain; inside the range or only on its pages) and opens the pages again; armed again by the next call - so a
// range armed once a frame shows the first writer each frame (exec.c NX_TEXEL_WTRAP: who writes what a frame's
// compute reads after the frame was translated)
#define NWTRAP 64
static struct { uint64_t lo, hi, addr, size; bool armed; char what[64]; } g_wtrap[NWTRAP];
static int g_nwtrap;
static SRWLOCK g_wtrap_lock = SRWLOCK_INIT;
void os_wtrap_arm(uint64_t addr, uint64_t size, const char *what) {
    uint64_t lo = addr & ~0xFFFull, hi = (addr + size + 0xFFF) & ~0xFFFull;
    AcquireSRWLockExclusive(&g_wtrap_lock);
    int k = -1;
    for (int i = 0; i < g_nwtrap && k < 0; i++) if (g_wtrap[i].addr == addr && g_wtrap[i].size == size) k = i;
    if (k < 0 && g_nwtrap < NWTRAP) k = g_nwtrap++;
    DWORD old;
    if (k >= 0 && !g_wtrap[k].armed && VirtualProtect((void *)(uintptr_t)lo, hi - lo, PAGE_READONLY, &old)) {
        g_wtrap[k] = (typeof(g_wtrap[0])){lo, hi, addr, size, true, {0}};
        snprintf(g_wtrap[k].what, sizeof g_wtrap[0].what, "%s", what);
    }
    ReleaseSRWLockExclusive(&g_wtrap_lock);
}
// A write to a protected page: the traps it lands in are logged and disarmed; the page opens for that one instruction
// and, while other traps still cover it (bone textures share pages), is protected again after it (single step).
static __thread uint64_t t_wtrap_repage;  // (the page to protect again at this thread's single step, +1)
static bool wtrap_page_armed(uint64_t page) {  // (g_wtrap_lock held)
    for (int i = 0; i < g_nwtrap; i++) if (g_wtrap[i].armed && g_wtrap[i].lo <= page && page < g_wtrap[i].hi) return true;
    return false;
}
static bool wtrap_step(EXCEPTION_POINTERS *e) {  // (EXCEPTION_SINGLE_STEP: the write done - protect its page again)
    if (!t_wtrap_repage) return false;
    uint64_t page = t_wtrap_repage - 1;
    t_wtrap_repage = 0;
    AcquireSRWLockExclusive(&g_wtrap_lock);
    DWORD old;
    if (wtrap_page_armed(page)) VirtualProtect((void *)(uintptr_t)page, 0x1000, PAGE_READONLY, &old);
    ReleaseSRWLockExclusive(&g_wtrap_lock);
    e->ContextRecord->EFlags &= ~0x100u;
    return true;
}
static bool wtrap_hit(EXCEPTION_POINTERS *e) {
    if (e->ExceptionRecord->ExceptionInformation[0] != 1) return false;  // (writes only)
    uint64_t fa = e->ExceptionRecord->ExceptionInformation[1], page = fa & ~0xFFFull;
    int hit[8], nhit = 0;
    bool ours = false;
    AcquireSRWLockExclusive(&g_wtrap_lock);
    for (int i = 0; i < g_nwtrap; i++) {  // (a trap's page, armed or not: a disarmed trap's other pages may still be closed)
        if (page < g_wtrap[i].lo || page >= g_wtrap[i].hi) continue;
        ours = true;
        if (g_wtrap[i].armed && fa >= g_wtrap[i].addr && fa < g_wtrap[i].addr + g_wtrap[i].size) {
            g_wtrap[i].armed = false;
            if (nhit < 8) hit[nhit++] = i;
        }
    }
    DWORD old;
    if (ours) VirtualProtect((void *)(uintptr_t)page, 0x1000, PAGE_READWRITE, &old);
    bool again = ours && wtrap_page_armed(page);
    ReleaseSRWLockExclusive(&g_wtrap_lock);
    if (!ours) return false;
    if (again) { t_wtrap_repage = page + 1; e->ContextRecord->EFlags |= 0x100u; }  // (TF: protect it again after the write)
    if (!nhit) return true;
    static volatile long hits;
    if (InterlockedIncrement(&hits) > (getenv("NX_WTRAP_MAX") ? atol(getenv("NX_WTRAP_MAX")) : 80)) return true;
    uint64_t pc = e->ContextRecord->Rip, off = 0;
    const char *s = host_name(pc, &off);
    Cpu *gc = kernel_current_cpu();
    extern uint64_t renderer_present_count(void);
    extern __thread const char *rt_last_hle;
    fprintf(stderr, "[wtrap] frame %llu: write %llx (+%llx of %s %llx) at host %s+%llx (guest TLR %llx, host thread %lu)%s%s\n",
            (unsigned long long)renderer_present_count(), (unsigned long long)fa, (unsigned long long)(fa - g_wtrap[hit[0]].addr),
            g_wtrap[hit[0]].what, (unsigned long long)g_wtrap[hit[0]].addr, s ? s : "?", (unsigned long long)off,
            (unsigned long long)(gc ? gc->tpidrro : 0), GetCurrentThreadId(), rt_last_hle ? ", last host function " : "",
            rt_last_hle ? rt_last_hle : "");
    if (getenv("NX_WTRAP_BT")) {  // (NX_WTRAP_BT=1: and the host call chain - guest functions are f_<addr>)
        void *frames[16];
        USHORT n = RtlCaptureStackBackTrace(0, 16, frames, NULL);
        for (USHORT i = 0; i < n; i++) {
            uint64_t o = 0;
            const char *h = host_name((uint64_t)(uintptr_t)frames[i], &o);
            if (h && strstr(h, "f_")) fprintf(stderr, "    #%u %s+%llx\n", i, h, (unsigned long long)o);
        }
    }
    fflush(stderr);
    return true;
}

_Thread_local char os_thread_doing[256];
static LONG WINAPI crash_handler(EXCEPTION_POINTERS *e) {
    DWORD code = e->ExceptionRecord->ExceptionCode;
    if (code == EXCEPTION_ACCESS_VIOLATION && g_nwtrap && wtrap_hit(e)) return EXCEPTION_CONTINUE_EXECUTION;
    if (code == EXCEPTION_SINGLE_STEP && g_nwtrap && wtrap_step(e)) return EXCEPTION_CONTINUE_EXECUTION;
    if (code == EXCEPTION_ACCESS_VIOLATION && g_ntrap && trap_hit(e)) return EXCEPTION_CONTINUE_EXECUTION;
    if (code == EXCEPTION_SINGLE_STEP && g_watch_addr && (e->ContextRecord->Dr6 & (g_break_n ? 1 : 0xF))) {
        uint64_t d6 = e->ContextRecord->Dr6;
        watch_hit(e, d6 & 1 ? 0 : d6 & 2 ? 1 : d6 & 4 ? 2 : 3);
        e->ContextRecord->Dr6 = 0;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (code == EXCEPTION_SINGLE_STEP && g_break_n && (e->ContextRecord->Dr6 & 0xE)) {
        int i = e->ContextRecord->Dr6 & 2 ? 0 : e->ContextRecord->Dr6 & 4 ? 1 : 2;
        break_hit(e, g_break_guest[i]);
        e->ContextRecord->Dr6 = 0;
        e->ContextRecord->EFlags |= 0x10000;  // (RF: resume past the breakpoint once)
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (code != EXCEPTION_ACCESS_VIOLATION && code != EXCEPTION_ILLEGAL_INSTRUCTION &&
        code != EXCEPTION_INT_DIVIDE_BY_ZERO && code != EXCEPTION_STACK_OVERFLOW && code != EXCEPTION_PRIV_INSTRUCTION)
        return EXCEPTION_CONTINUE_SEARCH;
    uint64_t pc = e->ContextRecord->Rip, off = 0;
    const char *s = host_name(pc, &off);
    fprintf(stderr, "\n*** exception %08lx at host %llx (%s+%llx)\n", code, (unsigned long long)pc, s ? s : "?",
            (unsigned long long)off);
    extern __thread const char *rt_last_hle;
    extern __thread uint64_t rt_last_hle_lr;
    if (os_thread_doing[0]) fprintf(stderr, "    this thread was %s\n", os_thread_doing);
    if (rt_last_hle)  // (the runtime has no symbols in the exe: which host function, if the fault is in one)
        fprintf(stderr, "    last host function entered: %s (from guest %llx)\n", rt_last_hle,
                (unsigned long long)rt_last_hle_lr);
    if (code == EXCEPTION_ACCESS_VIOLATION) {
        uint64_t fa = e->ExceptionRecord->ExceptionInformation[1];
        const char *rw = e->ExceptionRecord->ExceptionInformation[0] ? "write" : "read";
        if (fa >= GUEST_LO && fa < GUEST_HI)
            fprintf(stderr, "    %s of guest address %llx (not mapped)\n", rw, (unsigned long long)fa);
        else
            fprintf(stderr, "    %s of host address %llx\n", rw, (unsigned long long)fa);
    }
    if (code != EXCEPTION_STACK_OVERFLOW) rt_fatal_trace();
    os_log_tee_flush();
    TerminateProcess(GetCurrentProcess(), 3);
    return EXCEPTION_CONTINUE_SEARCH;
}

static void crt_fatal(const char *what) {
    extern __thread const char *rt_last_hle;
    fprintf(stderr, "\n*** %s (the C runtime would end the process with 0xC0000409)\n", what);
    if (os_thread_doing[0]) fprintf(stderr, "    this thread was %s\n", os_thread_doing);
    if (rt_last_hle) fprintf(stderr, "    last host function entered: %s\n", rt_last_hle);
    rt_fatal_trace();
}
static void crt_abort(int sig) { (void)sig; crt_fatal("abort() called (or std::terminate: an uncaught C++ exception, a failed new)"); }
static void crt_invalid_parameter(const wchar_t *expr, const wchar_t *fn, const wchar_t *file, unsigned line, uintptr_t r) {
    (void)expr, (void)fn, (void)file, (void)line, (void)r;  // (all NULL in the release CRT)
    crt_fatal("a C runtime function was given an invalid parameter");
}
static void crt_purecall(void) { crt_fatal("pure virtual function call"); }

void os_crash_handler_install(void) {
    static int done;
    if (!done) {
        done = 1;
        AddVectoredExceptionHandler(1, crash_handler);
        // The UCRT's own fatal paths end in __fastfail: exit code 0xC0000409, no exception for crash_handler, not a
        // line in the log (BotW died that way once at 20 s under memory pressure, with nothing to go on). These three
        // are the ones a handler can catch: abort() (and std::terminate: an uncaught C++ exception, a failed new), a
        // CRT function given a bad argument, a pure virtual call. /GS, CFG and CET failures can't be caught.
        signal(SIGABRT, crt_abort);
        _set_invalid_parameter_handler(crt_invalid_parameter);
        _set_purecall_handler(crt_purecall);
        // 1 ms timer resolution for the whole run: guest timed waits (svcWaitForAddress / condvar / WaitSynchronization
        // timeouts, SleepThread) otherwise round up to the 15.6 ms system tick - BotW polls with 1 ms timeouts
        timeBeginPeriod(1);
        {   // Execution speed never throttled (EcoQoS): Windows throttles a process whose window is hidden or in the
            // background, and on a hybrid CPU that puts the game's threads on the efficiency cores. BotW under `nx.py run`
            // (hidden) ran its heavy scenes at ~47 fps on an i5-12600KF; unthrottled, at 59-60.
            PROCESS_POWER_THROTTLING_STATE pt = {.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION,
                                                 .ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED, .StateMask = 0};
            SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &pt, sizeof pt);
        }
    }
}

// ---- files
static __thread int g_file_err;
static void file_failed(void) {
    DWORD e = GetLastError();
    g_file_err = e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND     ? OS_ERR_NOT_FOUND
                 : e == ERROR_FILE_EXISTS || e == ERROR_ALREADY_EXISTS ? OS_ERR_EXISTS
                 : e == ERROR_DIR_NOT_EMPTY                             ? OS_ERR_NOT_EMPTY
                                                                        : OS_ERR_OTHER;
}
int os_file_error(void) { return g_file_err; }

OsFile os_file_open(const char *path, int flags) {
    DWORD access = ((flags & OS_OPEN_READ) ? GENERIC_READ : 0) | ((flags & OS_OPEN_WRITE) ? GENERIC_WRITE : 0);
    HANDLE h = CreateFileA(path, access, (flags & OS_OPEN_CREATE_NEW) ? 0 : FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                           (flags & OS_OPEN_CREATE_NEW) ? CREATE_NEW : OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) { file_failed(); return OS_FILE_NONE; }
    return (OsFile)h;
}
void os_file_close(OsFile f) { CloseHandle((HANDLE)f); }
int64_t os_file_pread(OsFile f, void *dst, uint64_t n, uint64_t off) {
    uint64_t got = 0;
    while (got < n) {
        OVERLAPPED ov = {0};
        ov.Offset = (DWORD)(off + got);
        ov.OffsetHigh = (DWORD)((off + got) >> 32);
        DWORD want = n - got > 0x40000000 ? 0x40000000 : (DWORD)(n - got), r = 0;
        if (!ReadFile((HANDLE)f, (char *)dst + got, want, &r, &ov)) {
            if (GetLastError() == ERROR_HANDLE_EOF) break;
            file_failed();
            return got ? (int64_t)got : -1;
        }
        if (!r) break;
        got += r;
    }
    return (int64_t)got;
}
bool os_file_pwrite(OsFile f, const void *src, uint64_t n, uint64_t off) {
    uint64_t put = 0;
    while (put < n) {
        OVERLAPPED ov = {0};
        ov.Offset = (DWORD)(off + put);
        ov.OffsetHigh = (DWORD)((off + put) >> 32);
        DWORD want = n - put > 0x40000000 ? 0x40000000 : (DWORD)(n - put), w = 0;
        if (!WriteFile((HANDLE)f, (const char *)src + put, want, &w, &ov) || !w) { file_failed(); return false; }
        put += w;
    }
    return true;
}
uint64_t os_file_size(OsFile f) {
    LARGE_INTEGER s;
    return GetFileSizeEx((HANDLE)f, &s) ? (uint64_t)s.QuadPart : 0;
}
bool os_file_set_size(OsFile f, uint64_t size) {
    LARGE_INTEGER sz = {.QuadPart = (LONGLONG)size};
    if (SetFileInformationByHandle((HANDLE)f, FileEndOfFileInfo, &sz, sizeof sz)) return true;
    file_failed();
    return false;
}
void os_file_flush(OsFile f) { FlushFileBuffers((HANDLE)f); }
int os_path_type(const char *path) {
    DWORD a = GetFileAttributesA(path);
    if (a == INVALID_FILE_ATTRIBUTES) { file_failed(); return 0; }
    return (a & FILE_ATTRIBUTE_DIRECTORY) ? 2 : 1;
}
bool os_file_remove(const char *path) {
    if (DeleteFileA(path)) return true;
    file_failed();
    return false;
}
bool os_dir_make(const char *path) {
    if (CreateDirectoryA(path, NULL)) return true;
    file_failed();
    return false;
}
bool os_dir_remove(const char *path) {
    if (RemoveDirectoryA(path)) return true;
    file_failed();
    return false;
}
bool os_path_rename(const char *from, const char *to) {
    if (MoveFileA(from, to)) return true;
    file_failed();
    return false;
}
bool os_dir_each(const char *dir, void (*fn)(const char *name, bool is_dir, uint64_t size, void *arg), void *arg) {
    char pattern[1200];
    snprintf(pattern, sizeof pattern, "%s/*", dir);
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) { file_failed(); return false; }
    do {
        if (!strcmp(fd.cFileName, ".") || !strcmp(fd.cFileName, "..")) continue;
        bool isdir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        fn(fd.cFileName, isdir, isdir ? 0 : (uint64_t)fd.nFileSizeHigh << 32 | fd.nFileSizeLow, arg);
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    return true;
}

// ---- host fibers (Windows fibers; FLOAT_SWITCH: the guest's FP registers live in Cpu, the host's MXCSR doesn't
// matter, but keep it per fiber as before)
OsFiber *os_fiber_current(void) {
    if (!IsThreadAFiber() && !ConvertThreadToFiberEx(NULL, FIBER_FLAG_FLOAT_SWITCH))
        FATAL("ConvertThreadToFiber failed (%lu)\n", GetLastError());
    return (OsFiber *)GetCurrentFiber();
}
OsFiber *os_fiber_create(uint64_t stack_size, void (*fn)(void *), void *arg) {
    void *f = CreateFiberEx(64 << 10, (SIZE_T)stack_size, FIBER_FLAG_FLOAT_SWITCH, (LPFIBER_START_ROUTINE)fn, arg);
    if (!f) FATAL("CreateFiberEx failed (%lu)\n", GetLastError());
    return (OsFiber *)f;
}
void os_fiber_switch(OsFiber *to) { SwitchToFiber((void *)to); }
void os_fiber_delete(OsFiber *f) { DeleteFiber((void *)f); }

// ---- the process
bool os_exe_path(char *buf, size_t n) {
    DWORD k = GetModuleFileNameA(NULL, buf, (DWORD)n);
    return k && k < n;
}
void os_terminate(int code) { TerminateProcess(GetCurrentProcess(), (UINT)code); for (;;) {} }
void *os_dl_open(const char *path) { return (void *)LoadLibraryA(path); }
void *os_dl_sym(void *lib, const char *name) { return (void *)GetProcAddress((HMODULE)lib, name); }
const char *os_dl_error(void) {
    static __thread char buf[32];
    snprintf(buf, sizeof buf, "error %lu", (unsigned long)GetLastError());
    return buf;
}
// ------------------------------------------------------------------ the pages a start touches, read ahead
// The exe and shaders.pak are mapped, so a start reads them a page at a time, wherever the code happens to go: on a busy
// hard disk ~65 reads a second of ~23 KB, each waiting for the head, and Tears of the Kingdom's window stayed black for
// 95-138 s with its threads idle. Only what a start needs is read ahead, not the whole files: at frames 600, 3000 and 9000
// (the title; the world loaded) the resident pages are noted in the working folder, and the next run asks for those, in file order, gaps closed, from the
// first moment of main() (the romfs has the same: fs_prefetch_start). What's prefetched isn't in the working set until
// it's touched, so each run's list is what that run really used. NX_HOT_PAGES=0: off.
#define HOT_PAGES_FILE "hot_pages.bin"
#define HOT_MAX_RUNS 65536
#define HOT_GAP (1u << 20)  // (a small gap costs less than a seek)
typedef struct { uint64_t region, off, size; } HotRun;
typedef struct { void *addr; SIZE_T size; } HotMemRange;  // (WIN32_MEMORY_RANGE_ENTRY)
typedef struct { void *addr; ULONG_PTR attr; } HotWsEntry;  // (PSAPI_WORKING_SET_EX_INFORMATION)
static struct { uint8_t *base; uint64_t size; } hot_region[2];

static bool hot_on(void) {
    const char *e = getenv("NX_HOT_PAGES");
    return !e || atoi(e);
}

static void hot_read_thread(void *arg) {
    uint64_t region = (uint64_t)(uintptr_t)arg;
    BOOL (WINAPI *prefetch)(HANDLE, ULONG_PTR, void *, ULONG) =
        (void *)GetProcAddress(GetModuleHandleA("kernel32.dll"), "PrefetchVirtualMemory");
    FILE *f = fopen(HOT_PAGES_FILE, "rb");
    HotRun *r = malloc(sizeof(HotRun) * HOT_MAX_RUNS);
    HotMemRange *m = malloc(sizeof(HotMemRange) * HOT_MAX_RUNS);
    if (f && r && m && prefetch) {
        size_t n = fread(r, sizeof(HotRun), HOT_MAX_RUNS, f), k = 0;
        uint64_t bytes = 0, used = 0, end = 0, limit = hot_region[region].size;
        uint8_t *base = hot_region[region].base;
        for (size_t i = 0; i < n; i++) {  // (the file is in order)
            if (r[i].region != region || r[i].off >= limit) continue;
            uint64_t e = r[i].off + r[i].size < limit ? r[i].off + r[i].size : limit;
            used += e - r[i].off;
            if (k && r[i].off <= end + HOT_GAP) m[k - 1].size = (SIZE_T)(e - ((uint8_t *)m[k - 1].addr - base));
            else m[k++] = (HotMemRange){base + r[i].off, (SIZE_T)(e - r[i].off)};
            end = e;
        }
        uint64_t t0 = os_now_ns();
        for (size_t i = 0; i < k; i++) bytes += m[i].size;
        BOOL ok = TRUE;
        for (size_t i = 0; i < k; i += 256)
            ok &= prefetch(GetCurrentProcess(), k - i < 256 ? k - i : 256, m + i, 0);
        LOG("[boot] (beside the window) %s read ahead: %llu MB used last time, %llu MB in %zu spans, %.0f ms%s\n",
            region ? "shaders.pak" : "exe", (unsigned long long)(used >> 20), (unsigned long long)(bytes >> 20), k,
            (os_now_ns() - t0) / 1e6, ok ? "" : " (some refused)");
    }
    if (f) fclose(f);
    free(r);
    free(m);
}

static void hot_note_thread(void *arg) {
    uint64_t (*frames)(void) = (uint64_t (*)(void))arg;
    static const uint64_t at[] = {600, 3000, 9000};
    BOOL (WINAPI *query)(HANDLE, void *, DWORD) =
        (void *)GetProcAddress(GetModuleHandleA("kernel32.dll"), "K32QueryWorkingSetEx");
    enum { BATCH = 8192 };
    HotWsEntry *w = malloc(sizeof(HotWsEntry) * BATCH);
    HotRun *r = malloc(sizeof(HotRun) * HOT_MAX_RUNS);
    for (int pass = 0; pass < 3 && query && w && r; pass++) {
        while (frames() < at[pass]) os_sleep_ns(500000000ull);
        size_t n = 0;
        uint64_t total = 0;
        for (uint64_t region = 0; region < 2; region++) {
            uint64_t pages = hot_region[region].size >> 12;
            for (uint64_t p = 0; p < pages; p += BATCH) {
                uint64_t c = pages - p < BATCH ? pages - p : BATCH;
                for (uint64_t i = 0; i < c; i++) w[i].addr = hot_region[region].base + ((p + i) << 12);
                if (!query(GetCurrentProcess(), w, (DWORD)(c * sizeof(HotWsEntry)))) continue;
                for (uint64_t i = 0; i < c; i++) {
                    if (!(w[i].attr & 1)) continue;  // (Valid: resident in this process)
                    uint64_t off = (p + i) << 12;
                    total += 4096;
                    if (n && r[n - 1].region == region && r[n - 1].off + r[n - 1].size == off) r[n - 1].size += 4096;
                    else if (n < HOT_MAX_RUNS) r[n++] = (HotRun){region, off, 4096};
                }
            }
        }
        FILE *f = fopen(HOT_PAGES_FILE ".tmp", "wb");
        if (f) {
            fwrite(r, sizeof(HotRun), n, f);
            fclose(f);
            MoveFileExA(HOT_PAGES_FILE ".tmp", HOT_PAGES_FILE, MOVEFILE_REPLACE_EXISTING);
            LOG("[boot] the start's pages noted: %llu MB in %zu runs\n", (unsigned long long)(total >> 20), n);
        }
    }
    free(w);
    free(r);
}

void os_hot_region(int region, const void *base, uint64_t size) {
    if (!hot_on()) return;
    hot_region[region].base = (uint8_t *)base;
    hot_region[region].size = size & ~4095ull;
    if (GetFileAttributesA(HOT_PAGES_FILE) != INVALID_FILE_ATTRIBUTES)
        os_thread_create(hot_read_thread, (void *)(uintptr_t)region, 256 << 10);
}

void os_hot_start(uint64_t (*frames)(void)) {
    if (!hot_on()) return;
    uint8_t *image = (uint8_t *)GetModuleHandleA(NULL);
    IMAGE_NT_HEADERS *nt = (IMAGE_NT_HEADERS *)(image + ((IMAGE_DOS_HEADER *)image)->e_lfanew);
    os_hot_region(0, image, nt->OptionalHeader.SizeOfImage);
    os_thread_create(hot_note_thread, (void *)frames, 256 << 10);
}
#endif
