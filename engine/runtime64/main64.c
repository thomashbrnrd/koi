// Entry for 64-bit titles: load the modules, set up the kernel, run nn::init::Start on the main thread, and run
// the window (nvn/vulkan/device.c) on the host's main thread.
// Usage: <game>64 [game root with exefs/ and romfs.bin, default the one it was built from]
#include "kernel64.h"

// rtld normally runs these from nn::init::Start: x2 right after nnosInitialize, x3 after nninitStartup (just
// before nnMain). A module's DT_INIT registers it with musl and runs its init_array; without one, the array.
static void run_array(Cpu *c, uint64_t arr, uint64_t size) {
    for (uint64_t i = 0; i < size / 8; i++) {
        uint64_t fn = LD64(arr + 8 * i);
        if (fn) guest_call(c, fn);
    }
}
static void module_init(Cpu *c, Module *m) {
    LOG("init %s (DT_INIT %llx, %llu init_array entries)\n", m->name, (unsigned long long)m->init,
        (unsigned long long)(m->init_array_sz / 8));
    if (m->init) guest_call(c, m->init);
    else run_array(c, m->init_array, m->init_array_sz);
}
// sdk (libc) first; then the rest in reverse load order, so main's subsdk dependencies are ready before main
static void rtld_init_sdk(Cpu *c) {
    for (int i = 0; i < g_nmodules; i++)
        if (!strcmp(g_modules[i].name, "sdk")) module_init(c, &g_modules[i]);
}
static void rtld_init_main(Cpu *c) {
    for (int i = g_nmodules - 1; i >= 0; i--)
        if (strcmp(g_modules[i].name, "sdk")) module_init(c, &g_modules[i]);
}

static void rtld_init_none(Cpu *c) { (void)c; }

static void dir_nop(const char *name, bool is_dir, uint64_t size, void *arg) { (void)name, (void)is_dir, (void)size, (void)arg; }
// No root given: a packaged game's own files, <exe folder>/data/<title> (moved elsewhere, another machine), else the
// ones it was built from
static const char *packaged_root(void) {
    static char path[4096];
    if (!os_exe_path(path, sizeof path - 300)) return g_game_default_root;
    const char *t = g_game_default_root + strlen(g_game_default_root);
    while (t > g_game_default_root && t[-1] != '/' && t[-1] != '\\') t--;  // (data/<title>: its last part)
    char *slash = strrchr(path, '/'), *bs = strrchr(path, '\\');
    if (bs > slash) slash = bs;
    if (!slash) return g_game_default_root;
    snprintf(slash + 1, path + sizeof path - slash - 1, "data/%s", t);
    return os_dir_each(path, dir_nop, NULL) ? path : g_game_default_root;
}

// The log (stderr) fully buffered, flushed every 50 ms by a thread of its own: unbuffered, every LOG was a write to
// the file or the tee pipe (and the CRT's stream lock) - Smash's boot logs enough that it was ~8% of its main thread.
// Every path that ends the process flushes first (FATAL, the crash handlers, ExitProcess, quick_exit_handler); a run
// killed from outside loses at most its last 50 ms. NX_LOG_UNBUFFERED=1: a write per line, as before.
static void log_flusher(void *arg) {
    (void)arg;
    os_thread_set_name("log flusher");
    for (;;) {
        os_sleep_ns(50000000);
        fflush(stderr);
    }
}
static void log_buffering(void) {
    if (getenv("NX_LOG_UNBUFFERED") && atoi(getenv("NX_LOG_UNBUFFERED"))) return;
    static char buf[1 << 16];
    setvbuf(stderr, buf, _IOFBF, sizeof buf);
    os_thread_create(log_flusher, NULL, 1 << 16);
}

static void dump_after(void *arg) {
    for (;;) {
        os_sleep_ns(*(uint64_t *)arg * 1000000000ull);
        kernel_dump_threads();
    }
}

// Loads the modules, sets up the kernel and starts nn::init::Start on the guest main thread - on a thread of its own,
// while the host's main thread creates the window and the Vulkan device (ui_run). The two ran one after the other,
// and the game then waited ~0.7 s in backend_init for the window (Smash).
static uint64_t g_t_main;
static void boot_game(void *arg) {
    (void)arg;
    extern const char *g_game_root;
    char exefs[1024], npdm_path[1024];
    snprintf(exefs, sizeof exefs, "%s/exefs", g_game_root);
    snprintf(npdm_path, sizeof npdm_path, "%s/main.npdm", exefs);
    uint64_t t0 = os_now_ns();
    loader_load(exefs);
    uint64_t t1 = os_now_ns();
    kernel_init();
    dispatch_init();
    extern void ro_rtld_init(void);
    ro_rtld_init();  // (services/ro64.c: what rtld sets up for nn::ro)
    LOG("[boot] main() to the loader %.0f ms (guest memory reserved, the log), modules loaded %.0f ms, kernel / dispatch / "
        "rtld %.0f ms\n", (t0 - g_t_main) / 1e6, (t1 - t0) / 1e6, (os_now_ns() - t1) / 1e6);

    uint32_t stack_size = 0x100000;
    int prio = 44;
    FILE *f = fopen(npdm_path, "rb");
    if (f) {
        uint8_t meta[0x80];
        if (fread(meta, 1, sizeof meta, f) == sizeof meta && !memcmp(meta, "META", 4)) {
            prio = meta[0xE];
            memcpy(&stack_size, meta + 0x1C, 4);
            if (!(meta[0xC] & 1) != g_arm32) FATAL("%s: a 32-bit game not converted (pipeline/arm32.py), or the reverse\n", npdm_path);
            // system resource size (svcGetInfo 16: non-zero turns on nn::os's virtual address memory manager) and the
            // program id from the ACI0 section (svcGetInfo 18)
            extern uint64_t g_system_resource_size, g_program_id;
            uint32_t res, aci0;
            memcpy(&res, meta + 0x14, 4);
            memcpy(&aci0, meta + 0x70, 4);
            g_system_resource_size = res;
            if (fseek(f, aci0 + 0x10, SEEK_SET) == 0 && fread(&g_program_id, 8, 1, f) != 1) g_program_id = 0;
            LOG("program %016llx, system resource size 0x%x\n", (unsigned long long)g_program_id, res);
            extern bool g_tegra_gob2;  // (Switch 2 titles are 04...: their GPU's GOB layout, nvn/tegra.c)
            g_tegra_gob2 = (g_program_id >> 56) == 0x04;
            // the cores the process may use (ACI0 kernel capability ThreadInfo: bits 16-23 lowest core, 24-31
            // highest; svcGetInfo 0) and its default core (META +0xF: ideal core -2). An application gets cores
            // 0-2; games size per-core state by this mask.
            extern uint64_t g_process_core_mask;
            extern int g_default_core;
            uint32_t kc[2], cap;
            g_default_core = meta[0xF];
            if (fseek(f, aci0 + 0x30, SEEK_SET) == 0 && fread(kc, 4, 2, f) == 2 && fseek(f, aci0 + kc[0], SEEK_SET) == 0)
                for (uint32_t i = 0; i < kc[1] / 4 && fread(&cap, 4, 1, f) == 1; i++)
                    if ((cap & 0xF) == 7) {
                        uint32_t lo = cap >> 16 & 0xFF, hi = cap >> 24 & 0xFF;
                        if (lo <= hi && hi < 6) g_process_core_mask = (2ull << hi) - (1ull << lo);  // (Switch 2: 0-5)
                    }
            LOG("cores mask 0x%llx, default core %d\n", (unsigned long long)g_process_core_mask, g_default_core);
        }
        fclose(f);
    }
    LOG("main thread: prio %d, stack 0x%x\n", prio, stack_size);

    // nn::init::Start(thread handle, args, init_sdk, init_main): newer SDKs (Pikmin 4) take a fifth callback, run
    // after nnMain's setup; nothing for rtld to do there yet
    uint64_t start = loader_find_symbol("_ZN2nn4init5StartEmmPFvvES2_");
    if (g_arm32) start = loader_find_symbol("_ZN2nn4init5StartEjjPFvvES2_");
    bool start5 = false;
    if (!start && (start = loader_find_symbol("_ZN2nn4init5StartEmmPFvvES2_S2_"))) start5 = true;
    if (!start) FATAL("nn::init::Start not found\n");
    uint64_t init_sdk = hle_register("<rtld_init_sdk>", rtld_init_sdk);
    uint64_t init_main = hle_register("<rtld_init_main>", rtld_init_main);
    const char *dump = getenv("NX_DUMP_AFTER");  // (debug) seconds: then dump every guest thread's state
    if (dump) {
        static uint64_t secs;
        secs = strtoull(dump, NULL, 10);
        os_thread_create((void (*)(void *))(void *)dump_after, &secs, 1 << 20);
    }
    KThread *t = kernel_create_main_thread(start, stack_size, prio);
    if (start5) t->cpu.x[4] = hle_register("<rtld_init_none>", rtld_init_none);
    kernel_run_main(t, t->handle, 0, init_sdk, init_main);  // nn::init::Start(thread handle, args, init, init[, none])
}

#ifdef NX_FRONT_IOS  // (iOS: UIKit owns main and the main thread; front/ios starts this on a thread of its own)
#define main nx_main
#endif
int main(int argc, char **argv) {
    uint64_t t_main = os_now_ns();
    setvbuf(stderr, NULL, _IONBF, 0);
    os_enter_rundir();
#ifdef __APPLE__
    {   // a shader cache per game: macOS's own is shared and bounded, other games pushed this one's effects out of it
        uint32_t h = 2166136261u;
        for (const char *c = g_game_title; *c; c++) h = (h ^ (uint8_t)*c) * 16777619u;
        char dir[32];
        snprintf(dir, sizeof dir, "koi.game.%08x", h);
        setenv("DIRHELPER_USER_DIR_SUFFIX", dir, 0);  // (before anything asks for the cache folder)
    }
#endif
    const char *root = NULL, *hosted = NULL;
    for (int i = 1; i < argc; i++) {  // [game root] [--hosted <mapping>] (started by nxhub: host64.c)
        if (!strcmp(argv[i], "--hosted") && i + 1 < argc) hosted = argv[++i];
        else root = argv[i];
    }
    bool own_root = !root;  // (started as a player does: one instance, below)
    if (own_root) root = packaged_root();
    extern const char *g_game_root;
    g_game_root = root;
    extern void fs_prefetch_start(void);
    fs_prefetch_start();
    arm32_init();
    if (!os_reserve_guest()) {
        // something landed in the window (address space layout randomization): start over, as LAS does
        const char *tries = getenv("NX_REEXEC");
        int n = tries ? atoi(tries) : 0;
        if (n >= 60) {
            fprintf(stderr, "FATAL: guest address range at %llx is not free\n", (unsigned long long)GUEST_LO);
            return 1;
        }
        char buf[16];
        snprintf(buf, sizeof buf, "%d", n + 1);
        setenv("NX_REEXEC", buf, 1);
        return os_reexec();
    }
    extern uint64_t renderer_present_count(void);
    extern void os_hot_start(uint64_t (*frames)(void));
    os_hot_start(renderer_present_count);  // (after the reservation: its memory must not land in the guest window)
    if (getenv("NX_FRAME_REPLAY")) {  // nx.py frame: a captured frame replayed through the renderer, no game (nvn/capture.c)
        extern int fc_replay(const char *dir);
        os_crash_handler_install();  // (a crash in the replay is reported too: where, and the host backtrace)
        return fc_replay(getenv("NX_FRAME_REPLAY"));
    }
    if (getenv("NX_PREPARE")) {  // the game's preparation: its known pipelines made now, no game
        extern int renderer_prepare(void);
        return renderer_prepare();
    }
    // (after the re-exec above, so only the process that runs the game talks to nxhub or holds the mutex.) One
    // instance of a game started as a player does (double-click, nxhub); runs given a game root (nx.py run, tests)
    // may run side by side.
    if (own_root && !os_single_instance()) return 1;
    os_log_tee();  // (after the re-exec: one player.log per run)
    log_buffering();
    extern bool host_attach(const char *name);
    if (hosted) host_attach(hosted);
    os_crash_handler_install();

    g_t_main = t_main;
    if (getenv("NX_HEADLESS")) {  // (no window: the renderer then waits forever)
        boot_game(NULL);
        kernel_wait_exit();
    } else {
        os_thread_create(boot_game, NULL, 8 << 20);
        extern int ui_run(void);
        ui_run();  // window and input on the main thread (nvn/vulkan/device.c)
    }
    return 0;
}
