// Runtime for 64-bit (AArch64) titles, built like runtime32 (clang + MSVC, SDL3, Vulkan) on LAS's 64-bit core:
// declarations shared by runtime64/*.c. The recompiled code comes from tools/gen.py --plain (LAS's lifter).
// Guest addresses are host addresses: the guest lives in a window claimed at startup (os_reserve_guest).
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cpu.h"
#include "os.h"

#define LOG(...) fprintf(stderr, __VA_ARGS__)
#define FATAL(...) (fprintf(stderr, "FATAL: " __VA_ARGS__), rt_fatal_trace())
// Environment lookups: once per call site. ENV("NX_X") -> const char * or NULL.
#define ENV(name) ({ static const char *env_v_; static int env_i_; if (!env_i_) { env_v_ = getenv(name); env_i_ = 1; } env_v_; })

// Guest <-> host pointers: the same, but for a 32-bit game (arm32.c), whose addresses are offsets in a 4 GB window.
#define ARM32_WINDOW 0x7100000000ull
extern bool g_arm32;
static inline uint64_t g2h(uint64_t a) { return g_arm32 && a - 1 < 0xFFFFFFFFull ? a | ARM32_WINDOW : a; }
#define G2H(a) ((void *)(uintptr_t)g2h((uint64_t)(uintptr_t)(a)))
#undef LD8
#undef LD16
#undef LD32
#undef LD64
#undef ST8
#undef ST16
#undef ST32
#undef ST64
#define LD8(a)  (*(const u8a *)G2H(a))
#define LD16(a) (*(const u16u *)G2H(a))
#define LD32(a) (*(const u32u *)G2H(a))
#define LD64(a) (*(const u64u *)G2H(a))
#define ST8(a, v)  (*(u8a *)G2H(a) = (uint8_t)(v))
#define ST16(a, v) (*(u16u *)G2H(a) = (uint16_t)(v))
#define ST32(a, v) (*(u32u *)G2H(a) = (uint32_t)(v))
#define ST64(a, v) (*(u64u *)G2H(a) = (uint64_t)(v))
// A pointer of the game's: 4 bytes in a 32-bit one
#define STPTR(a, v) do { if (g_arm32) ST32(a, v); else ST64(a, v); } while (0)
#define LDPTR(a, i) (g_arm32 ? LD32((a) + 4 * (uint64_t)(i)) : LD64((a) + 8 * (uint64_t)(i)))
#define H2G(p) ((uint64_t)(uintptr_t)(p))

// ---- guest address space (AddressSpaceType 3: 39-bit; the layout of LAS's runtime/rt.h)
// macOS on arm64 keeps 0x1000000000-0x7000000000 for itself in every process (reserved, no access, can't be
// mapped over): there the alias region goes above the guest heap instead, up to the top of the 39-bit space, and is
// 44 GB rather than 64 (docs/PLATFORMS.md). Everything else is at the same address on every host.
#if defined(__APPLE__) && defined(__aarch64__)
#define GUEST_LO     0x7000000000ull   // (the modules, then the alias region: one host reservation)
#define GUEST_HI     0x7360000000ull
#else
#define GUEST_LO     0x6000000000ull   // (the alias region, then the modules: one host reservation)
#define GUEST_HI     0x7500000000ull
#endif
#define AS_BASE      0x0008000000ull   // address space reported to the guest (39-bit)
#define AS_END       0x8000000000ull
// (the modules' bases are the game's: build64.py writes them into the generated modules.c)
#define HLE_BASE     0x7080000000ull   // fake addresses of host-implemented functions (16 bytes apart)
#define HLE_SIZE     0x0000100000ull
#define TLS_BASE     (g_arm32 ? 0x7108200000ull : 0x7090000000ull)   // thread local regions, 0x200 bytes each
#define ARM32_HLE    0x7108000000ull   // (the same for a 32-bit game, 4 bytes apart)
#define TLS_SIZE     0x0000100000ull
#define HLE_HEAP     (g_arm32 ? 0x7109000000ull : 0x7092000000ull)   // guest-visible memory owned by host code
#define HLE_HEAP_SIZE (g_arm32 ? 0x0007000000ull : 0x000E000000ull)
// The alias region: svcMapMemory targets, and nn::os's virtual address memory manager reserves its address regions
// here (Smash takes 62 GB of address space for its page allocator) - 64 GB, as in a 39-bit Horizon process.
#if defined(__APPLE__) && defined(__aarch64__)
#define ALIAS_BASE   (g_arm32 ? 0x7120000000ull : 0x7320000000ull)
#define ALIAS_SIZE   (g_arm32 ? 0x0010000000ull : 0x0040000000ull)
#else
#define ALIAS_BASE   (g_arm32 ? 0x7120000000ull : 0x6000000000ull)
#define ALIAS_SIZE   (g_arm32 ? 0x0010000000ull : 0x1000000000ull)
#endif
#define STACK_BASE   (g_arm32 ? 0x7110000000ull : 0x7200000000ull)   // main thread stack region
#define STACK_SIZE   (g_arm32 ? 0x0010000000ull : 0x0040000000ull)   // (up to the heap: GRID Autosport maps dozens of 8 MB stacks)
#define HEAP_BASE    (g_arm32 ? 0x7130000000ull : 0x7240000000ull)   // svcSetHeapSize
#define HEAP_MAX     0x00D0000000ull   // 11 GB: what the heap region can hold (Switch 2 Mario Kart World's heap is 8 GB)
#define HEAP_MAX_NX1 0x00D0000000ull   // 3.25 GB: what a Switch 1 game is told (without NX_APP_MEMORY)

// ---- loader64.c
typedef struct Module {
    const char *name;
    uint64_t base, size;
    uint64_t text_off, text_size, ro_off, ro_size, data_off, data_size;
    uint64_t dynamic, init, fini, init_array, init_array_sz, fini_array, fini_array_sz;
    uint64_t symtab, strtab, nsyms, hash;  // (hash: DT_HASH, the image's own symbol index; nsyms = its nchain)
    uint64_t gnu_hash;                     // (DT_GNU_HASH where there is no DT_HASH: newer SDKs, totk's sdk/subsdk0)
} Module;
extern Module g_modules[256];  // (the static modules, then NROs as nn::ro maps them)
extern int g_nmodules;

// ---- arm32.c: 32-bit games, whose code tools/a32 made ARM64 when they were installed
void arm32_init(void);                       // g_arm32, before anything uses an address
bool arm32_module(Module *m);                // a module just loaded: its 32-bit image, its code's addresses
uint64_t arm32_code(uint64_t addr);          // the ARM64 code of a 32-bit address
uint64_t arm32_hle(int i, uint64_t code);    // host function i's 32-bit address
void arm32_enter(Cpu *c);                    // before the game's code is called
void arm32_thread(Cpu *c);                   // a new thread's registers
void arm32_hle_in(Cpu *c);
void arm32_hle_out(Cpu *c);
void arm32_svc_in(uint32_t imm, Cpu *c);     // the registers of a system call, as a 64-bit game has them
void arm32_svc_out(uint32_t imm, Cpu *c, const uint64_t *in);
const char *arm32_hle_name(const char *name);  // the 64-bit name of a function the host implements for 32-bit games too

// The game's modules in load order (main, subsdk*, sdk), from build64.py's generated modules.c: name, base and
// the recompiled code's lookup table (tools/gen.py's <name>_fn_addrs / _fn_ptrs / _fn_count).
typedef struct GameModule {
    const char *name;
    uint64_t base;
    const uint64_t *fn_addrs;
    const GuestFn *fn_ptrs;
    const uint64_t *fn_count;
    const char *nro_build_id;  // NROs (loaded at run time through ldr:ro): the build ID (hex) that selects this code
} GameModule;
extern const GameModule g_game_modules[];
extern const int g_game_nmodules;
extern const char g_game_default_root[];
extern const char g_game_save_dir[];  // host folder for save data and the SD card (NX_SAVE_DIR overrides)
extern const char g_game_title[];  // window title (nxnative: generated modules.c)
extern const char g_game_display_version[];  // control.nacp's display version (am GetDisplayVersion)
// game.toml [video] (generated modules.c; off for games that don't ask). render_scale: 0 the Switch's resolution,
// > 0 render height = 1080 x that (2: 3840 x 2160), -1 match the window, -2 dynamic (runtime64/nvn/output_scale.c);
// NX_RENDER_SCALE=<same> overrides. texture_pack: folder of replacement textures, "" none.
// (nvn/objects.c, for hle/movie64.c) a guest NVNtexture's size, format and bytes per texel (false: none, or compressed);
// its level 0 replaced by RGBA8 rows `stride` bytes apart
bool nvn_texture_info(uint64_t tex, uint32_t *w, uint32_t *h, uint32_t *fmt, uint32_t *bpb);
void nvn_texture_upload_rgba(uint64_t tex, const void *rgba, uint32_t w, uint32_t h, uint32_t stride);
extern const double g_game_render_scale;
extern const char g_game_texture_pack[];
extern const int g_game_native_w, g_game_native_h;  // (game.toml [video] native: the size the game renders its frame at)
extern const int g_game_scale_min_width;  // (game.toml [video] scale_min_width: narrower render targets keep their size)
// The body hash (16 hex digits, tools/hle/hlehash.py) of a guest function of this game, for a host path that holds
// only for some versions of it; NULL when the game has no such function. Only names marked `// HLE-HASH: <mangled>`
// somewhere in runtime64/ are known (pipeline/build.py hashes them into the generated modules.c). `hlekit hash`
// prints a game's hash of a function.
const char *rt_guest_fn_hash(const char *mangled);
// Whether the native version of a function replaces the game's in this build (its HLE mark is verified for this game's
// code: pipeline/build.py writes the list into modules.c, g_hle_active), and not under NX_HLE_CHECK (a checked
// function is reached through its entry point, where the check is: hle/sdk_check.c). A native function calls another
// directly only then.
extern const char *const g_hle_active[];
int rt_hle_active(const char *mangled);
void loader_load(const char *exefs_dir);
uint64_t loader_find_symbol(const char *name);
// An NRO that ldr:ro mapped at base (header, MOD0 and dynamic section already in guest memory): known to symbol
// lookups (lazy binding, crash reports) from now on. The guest's nn::ro relocates it.
Module *loader_add_nro(const char *name, uint64_t base, uint64_t size);
void loader_remove_nro(uint64_t base);
const char *loader_symbol_at(uint64_t addr, uint64_t *offset);

// ---- dispatch64.c
typedef void (*HostFn)(Cpu *c);
void dispatch_init(void);
void dispatch_add_table(const char *name, const uint64_t *addrs, const GuestFn *fns, uint64_t n);  // (an NRO's DLL)
GuestFn dispatch_lookup(uint64_t addr);
uint64_t hle_register(const char *name, HostFn fn);  // fake guest address for a host function
bool hle_is_host_addr(uint64_t addr);                // (one of hle_register's)
HostFn hle_lookup_impl(const char *name);
void kernel_sched_safepoint(void);
void kernel_runtime_enter(void);  // (around runtime code on a guest thread: it is never preempted there)
void kernel_runtime_leave(void);  // (kernel64.c per-core scheduling: the runtime was entered or left)
void guest_call(Cpu *c, uint64_t addr);                 // call guest code, return when it returns
uint64_t guest_sym(const char *name);                    // address of a guest symbol (fatal if missing)
void *hle_alloc(uint64_t size);                          // zeroed guest memory for host code (HLE heap)
const char *rt_host_fn_name(uint64_t host_pc, uint64_t *offset);  // host pc -> "f_<guest addr>"
void rt_fatal_trace(void) __attribute__((noreturn));
void rt_guest_backtrace(Cpu *c);
void rt_guest_objects(Cpu *c);  // (diagnostics: what the registers point at, and the strings that leads to)
void rt_guest_thread_info(Cpu *c);  // (diagnostics: the guest thread - nn::os ThreadType, its name, TLS slots)
void kernel_dump_mem(void);  // (diagnostics: NX_DUMP_MEM ranges)

// ---- kernel64.c
typedef struct KThread KThread;
void kernel_init(void);
KThread *kernel_create_main_thread(uint64_t entry, uint64_t stack_size, int prio);
void kernel_run_main(KThread *t, uint64_t x0, uint64_t x1, uint64_t x2, uint64_t x3);
void kernel_wait_exit(void);  // host main thread: until the guest process exits (or a fatal error)
Cpu *kernel_current_cpu(void);
void kernel_commit(uint64_t addr, uint64_t size);
void kernel_add_module_regions(const Module *m);     // (QueryMemory: an NRO mapped at run time)
void kernel_remove_module_regions(const Module *m);
void kernel_dump_threads(void);  // every guest thread's state and call chain, to the log
void kernel_watch_threads(void);  // (NX_BREAK_WATCH) os_watch_thread on every other running guest thread

// ---- ipc64.c
int ipc_handle_request(Cpu *c, uint32_t handle, uint64_t msg_addr);
uint32_t ipc_connect_named_port(const char *name);

// ---- tables the linker gathers from every object (HLE_FUNC, SERVICE): RT_SECTION(name) on each entry,
// RT_SECTION_BOUNDS(type, name) where the table is read: name##_start .. name##_stop (entries with a NULL name are
// padding). PE/COFF sorts .<name>$a < .<name>$m < .<name>$z; Mach-O and ELF give the bounds as linker symbols.
#if defined(_WIN32)
#define RT_SECTION(name) section("." #name "$m")
#define RT_SECTION_BOUNDS(T, name)                                                          \
    __attribute__((section("." #name "$a"), used)) static const T name##_start[1];          \
    __attribute__((section("." #name "$z"), used)) static const T name##_stop[1];
#elif defined(__APPLE__)
#define RT_SECTION(name) section("__DATA,nx_" #name)
#define RT_SECTION_BOUNDS(T, name)                                                          \
    extern const T name##_start[] __asm("section$start$__DATA$nx_" #name);                 \
    extern const T name##_stop[] __asm("section$end$__DATA$nx_" #name);
#else
#define RT_SECTION(name) section("nx_" #name)
#define RT_SECTION_BOUNDS(T, name)                                                          \
    extern const T name##_start[] __asm("__start_nx_" #name);                              \
    extern const T name##_stop[] __asm("__stop_nx_" #name);
#endif

// ---- HLE function registration: HLE_FUNC("mangled_symbol", c_function)
typedef struct { const char *name; HostFn fn; } HleImplEntry;
#define HLE_CAT2(a, b) a##b
#define HLE_CAT(a, b) HLE_CAT2(a, b)
#define HLE_FUNC(sym, fn)                                                                   \
    static void fn(Cpu *c);                                                                 \
    __attribute__((used, RT_SECTION(hle))) static const HleImplEntry                        \
        HLE_CAT(hle_entry_, __LINE__) = {sym, fn};                                          \
    static void fn(Cpu *c)
// HLE_FORCE: also replaces a function the guest defines itself, wherever it is reached through a GOT (PLT calls,
// function pointers taken through relocations); direct calls inside the defining module stay guest code.
#define HLE_FORCE(sym, fn) HLE_FUNC("!" sym, fn)
