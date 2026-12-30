// Host OS layer for runtime64: threads, locks, time, guest memory, crash reports (os_win.c, os_posix.c).
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

// Locks: pointer-sized, and all zero is a valid unlocked mutex / empty condition (calloc'ed structs, = {0}).
// Windows: SRWLOCK / CONDITION_VARIABLE; elsewhere a futex-style word (os_posix.c).
typedef struct { void *p; } OsMutex;
typedef struct { void *p; } OsCond;
#define OS_MUTEX_INIT {0}
#define OS_COND_INIT {0}
typedef void *OsThread;

void os_mutex_lock(OsMutex *m);
void os_mutex_unlock(OsMutex *m);
bool os_cond_wait(OsCond *c, OsMutex *m, int64_t timeout_ns);  // timeout_ns < 0: forever; false on timeout
void os_cond_signal(OsCond *c);
void os_cond_broadcast(OsCond *c);
OsThread os_thread_create(void (*fn)(void *), void *arg, uint64_t stack_size);
void os_thread_join(OsThread t);
void os_yield(void);
void os_sleep_ns(uint64_t ns);
uint64_t os_now_ns(void);  // monotonic: the guest's clock (without the time nxhub kept the process frozen)
uint64_t os_host_now_ns(void);  // monotonic, the host's own
void os_clock_freeze(void), os_clock_thaw(void);  // stop os_now_ns / go on without the stopped time (host64.c)
uint32_t os_random(void);
const char *os_player_name(void);  // NX_PLAYER_NAME, in UTF-8 (getenv's is not on Windows); NULL: none

bool os_reserve_guest(void);                     // claim the 4 GB guest window at GUEST_BASE
int os_reexec(void);  // run this program again (same command line) and return its exit code
void os_enter_rundir(void);  // cwd = <exe folder>/rundir when there is one (double-click and nxhub start like nx.py run)
bool os_single_instance(void);  // false: this game (exe name) already runs; nxhub checks the same named mutex
void os_commit(uint64_t host_addr, uint64_t size);  // back pages of the window (zero-filled, read/write)
int os_written_pages(uint64_t addr, uint64_t size, uint64_t *pages, int max, uint64_t *page);  // -1: no tracking
// Write generations of guest pages (POSIX: write protection, os_posix.c; elsewhere none - every range reads as
// written). A reader takes os_wtrack_now() before it reads a range, os_wtrack_protect()s it after, and later asks
// os_wtrack_since(range, stamp): was any page of it written since? The first write to a protected page faults once
// and bumps that page's generation. Writes the CPU does not make (the GPU's, through no-copy buffers) are reported
// with os_wtrack_touch; the host's system calls into guest memory (a file read) unprotect their pages first.
uint64_t os_wtrack_now(void);
void os_wtrack_protect(uint64_t addr, uint64_t size);
bool os_wtrack_since(uint64_t addr, uint64_t size, uint64_t stamp);
void os_wtrack_touch(uint64_t addr, uint64_t size);
void os_wtrack_stats(uint64_t *faults, uint64_t *protects);  // (cumulative)
void os_crash_handler_install(void);
// What this thread is doing, for a crash report (printed for the thread that crashes; "" none): set it around work
// that may crash out of our hands - the GPU driver compiling a pipeline - so the report names what it was.
extern _Thread_local char os_thread_doing[256];
void os_log_tee(void);        // a player's run (stderr a console): the log also goes to rundir/player.log
void os_log_tee_flush(void);  // before the process ends: the rest of the log reaches the file
bool os_readable(uint64_t addr, uint64_t size);  // committed and readable (diagnostics: dumping guest memory)
void os_print_thread_backtrace(OsThread t);      // where a running thread is now (diagnostics: spinning threads)
bool os_thread_suspend(OsThread t);   // stop it (synchronously: returns once it is off the CPU)
void os_thread_resume(OsThread t);
void os_thread_set_name(const char *name);       // the calling thread's (debuggers, nx.py run --prof's thread list)
void os_thread_set_urgent(void);                 // the calling thread: high priority, never throttled (the backend's)
uint64_t os_thread_cpu_ns(void);
// What else the machine does (slow64.c: the slow stretches' causes); false / 0 where the OS gives none.
bool os_cpu_times(uint64_t *sys_busy_ns, uint64_t *sys_total_ns, uint64_t *proc_ns);  // all cores, so far; this process's
int os_cpu_count(void);
uint32_t os_pid(void);
typedef struct { uint32_t pid; uint64_t cpu_ns; char name[32]; } OsProcCpu;
int os_processes_cpu(OsProcCpu *out, int max);         // every process's CPU time so far
bool os_memory(uint64_t *avail_bytes, uint64_t *page_faults);  // the machine's free memory; this process's page faults so far
bool os_process_memory(uint64_t *resident_bytes);  // this process's memory in RAM now (F11's overlay)
bool os_gpu_process(float *busy_pct, uint64_t *vram_bytes);  // this process's GPU use and VRAM now (F11's overlay)
bool os_gpu_busy(int *all_pct, int *process_pct);      // GPU utilization now (NVIDIA: NVML): all, this process (-1: unknown)                 // the calling thread's CPU time so far (what its work costs, whatever
                                                 // else the machine runs)
void os_watch_thread(OsThread t);                // NX_WATCH: a hardware write watchpoint on this thread
void os_watch_arm(uint64_t addr);                // (debug) NX_WATCH armed late on that address, every other guest thread
void os_wtrap_arm(uint64_t addr, uint64_t size, const char *what);  // (debug) the next CPU write there is logged
extern void (*os_block_hook)(void);              // called before host code blocks (os_cond_wait, os_sleep_ns)
void os_print_host_backtrace(void);

// ---- files (fs64.c: save data and the SD card on host directories; the RomFS image). Paths are UTF-8 with '/'.
typedef intptr_t OsFile;
#define OS_FILE_NONE ((OsFile)-1)
enum { OS_OPEN_READ = 1, OS_OPEN_WRITE = 2, OS_OPEN_CREATE_NEW = 4 };  // (CREATE_NEW: fails if it exists)
enum { OS_ERR_OTHER = 1, OS_ERR_NOT_FOUND, OS_ERR_EXISTS, OS_ERR_NOT_EMPTY };
OsFile os_file_open(const char *path, int flags);
void os_file_close(OsFile f);
int64_t os_file_pread(OsFile f, void *dst, uint64_t n, uint64_t off);  // bytes read (short at the end), -1: error
bool os_file_pwrite(OsFile f, const void *src, uint64_t n, uint64_t off);
uint64_t os_file_size(OsFile f);
bool os_file_set_size(OsFile f, uint64_t size);
void os_file_flush(OsFile f);
int os_path_type(const char *path);  // 0 none, 1 file, 2 directory
bool os_file_remove(const char *path);
bool os_dir_make(const char *path);
bool os_dir_remove(const char *path);  // (empty)
bool os_path_rename(const char *from, const char *to);
int os_file_error(void);  // OS_ERR_* of the last failed call on this thread
// every entry of a directory (not . and ..): name, directory or not, size of a file; false if it can't be read
bool os_dir_each(const char *dir, void (*fn)(const char *name, bool is_dir, uint64_t size, void *arg), void *arg);

// ---- host fibers (hle/fiber64.c: nn::os fibers): a stack of their own each; a thread becomes one on first use
typedef struct OsFiber OsFiber;
OsFiber *os_fiber_current(void);  // this thread's running fiber (the thread itself, the first time)
OsFiber *os_fiber_create(uint64_t stack_size, void (*fn)(void *), void *arg);  // (fn never returns)
void os_fiber_switch(OsFiber *to);  // returns when something switches back to the caller's fiber
void os_fiber_delete(OsFiber *f);   // (not the running one)

// ---- the process
bool os_exe_path(char *buf, size_t n);  // this executable
void os_terminate(int code) __attribute__((noreturn));  // now, without atexit handlers
void *os_dl_open(const char *path);     // a shared library (NULL: os_dl_error says why)
void *os_dl_sym(void *lib, const char *name);
const char *os_dl_error(void);
#if defined(_WIN32)
#define OS_DL_SUFFIX ".dll"
#elif defined(__APPLE__)
#define OS_DL_SUFFIX ".dylib"
#else
#define OS_DL_SUFFIX ".so"
#endif

// ---- C library names: the runtime uses the POSIX ones; on Windows they map to the MSVC CRT's
#ifdef _WIN32
#include <malloc.h>
#include <direct.h>
#define strtok_r strtok_s
#define strcasecmp _stricmp
#define strncasecmp _strnicmp
#define mkdir(p, m) _mkdir(p)
static inline void *os_aligned_alloc(size_t size, size_t align) { return _aligned_malloc(size, align); }
static inline void os_aligned_free(void *p) { _aligned_free(p); }
static inline int setenv(const char *k, const char *v, int overwrite) {
    return !overwrite && getenv(k) ? 0 : _putenv_s(k, v);
}
static inline struct tm *gmtime_r(const time_t *t, struct tm *r) { return gmtime_s(r, t) ? NULL : r; }
static inline struct tm *localtime_r(const time_t *t, struct tm *r) { return localtime_s(r, t) ? NULL : r; }
#define timegm _mkgmtime
static inline size_t strlcpy(char *d, const char *s, size_t n) {
    size_t len = strlen(s);
    if (n) {
        size_t k = len < n - 1 ? len : n - 1;
        memcpy(d, s, k);
        d[k] = 0;
    }
    return len;
}
#else
#include <strings.h>
#include <sys/stat.h>
static inline void *os_aligned_alloc(size_t size, size_t align) {
    void *p = NULL;
    return posix_memalign(&p, align < sizeof(void *) ? sizeof(void *) : align, size) ? NULL : p;
}
static inline void os_aligned_free(void *p) { free(p); }
#endif
