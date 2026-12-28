// ldr:ro: the loader side of nn::ro (NRO modules loaded at run time - Smash's lua2cpp fighter code).
// The SDK's nn::ro stays recompiled: it reads the NRO, asks this service to map it and then relocates it, binds it
// and runs its initializers itself. Mapping here means copying it to the fixed address its recompiled code was
// generated for: the game's module table (build64.py) lists each NRO by build ID. An NRO with no recompiled code
// is written out (<game root>/nro/<build id>.nro) for the next build, and mapped at a spare address - running it
// fails at its first call.
#include "../ipc64.h"
#include "../rt64.h"
#include "../nro_dll.h"
#include <setjmp.h>

extern const char *g_game_root;

#define SPARE_BASE 0x7060000000ull  // (unknown NROs: from build64.py NRO_END, below HLE_BASE)
static uint64_t spare_next = SPARE_BASE;
static int dumped;

static void hex(char *out, const uint8_t *b, int n) {
    for (int i = 0; i < n; i++) sprintf(out + 2 * i, "%02x", b[i]);
}

static void dump_nro(const char *id, const uint8_t *p, uint64_t size) {
    char dir[1024], path[1100];
    snprintf(dir, sizeof dir, "%s/nro", g_game_root);
    os_dir_make(dir);
    snprintf(path, sizeof path, "%s/%s.nro", dir, id);
    FILE *f = fopen(path, "rb");
    if (f) { fclose(f); return; }  // (already there)
    f = fopen(path, "wb");
    if (!f) { LOG("[ro] cannot write %s\n", path); return; }
    fwrite(p, 1, size, f);
    fclose(f);
    dumped++;
    LOG("[ro] new NRO written to %s (%llu bytes): rebuild to run it\n", path, (unsigned long long)size);
}

// An NRO's recompiled code: <exe>_nro/<name>.dll (tools/build64.py, nro_dll.h; .dylib / .so elsewhere), loaded
// once, its table added to dispatch. Without it the NRO runs as one without recompiled code.
static bool load_nro_dll(const GameModule *gm) {
    static const GameModule *loaded[256];
    static int nloaded;
    for (int i = 0; i < nloaded; i++)
        if (loaded[i] == gm) return true;
    char path[1100];
    if (!os_exe_path(path, sizeof path)) return false;
    size_t n = strlen(path);
    if (n > 4 && !strcmp(path + n - 4, ".exe")) path[n -= 4] = 0;
    snprintf(path + n, sizeof path - n, "_nro/%s%s", gm->name, OS_DL_SUFFIX);
    void *h = os_dl_open(path);
    NroDllInit init = h ? (NroDllInit)os_dl_sym(h, "nro_dll_init") : NULL;
    if (!init) {
        LOG("[ro] %s: cannot load %s (%s)\n", gm->name, path, os_dl_error());
        return false;
    }
    extern void rt_svc(Cpu *, uint32_t, uint64_t);
    extern void fnprof_hit(uint64_t, uint64_t, uint64_t);
    extern jmp_buf *rt_setjmp_slot(Cpu *c);
#ifdef _WIN32
    extern int rt_lp_filter(void *, uint64_t, uint64_t, uint64_t, int, volatile uint64_t *, Cpu *);
#else
    int (*rt_lp_filter)(void *, uint64_t, uint64_t, uint64_t, int, volatile uint64_t *, Cpu *) = NULL;  // (SEH only)
#endif
    static RtImports rt;
    rt = (RtImports){NRO_DLL_VERSION, rt_dispatch, rt_svc, rt_brk, rt_udf, rt_ticks, fnprof_hit, rt_lp_filter,
                     (void *(*)(Cpu *))rt_setjmp_slot};
    const uint64_t *addrs;
    const GuestFn *fns;
    uint64_t count;
    init(&rt, &addrs, &fns, &count);
    dispatch_add_table(gm->name, addrs, fns, count);
    if (nloaded < 256) loaded[nloaded++] = gm;
    return true;
}

// MapManualLoadModuleMemory(pid, nro address, nro size, bss address, bss size) -> load address
static uint32_t load_nro(uint64_t nro, uint64_t nro_size, uint64_t bss_size, uint64_t *out) {
    if (LD32(nro + 0x10) != 0x304F524E) return MAKE_RESULT(22, 4);  // "NRO0"
    uint64_t size = LD32(nro + 0x18);
    if (size > nro_size) size = nro_size;
    char id[65];
    hex(id, (const uint8_t *)G2H(nro + 0x40), 16);
    const GameModule *gm = NULL;
    for (int i = 0; i < g_game_nmodules; i++)
        if (g_game_modules[i].nro_build_id && !strncmp(g_game_modules[i].nro_build_id, id, 32)) gm = &g_game_modules[i];
    uint64_t total = (size + bss_size + 0xFFF) & ~0xFFFull, base;
    if (gm) {
        base = gm->base;
    } else {
        dump_nro(id, (const uint8_t *)G2H(nro), size);
        base = spare_next;
        spare_next += (total + 0xFFFFF) & ~0xFFFFFull;
    }
    kernel_commit(base, total);
    memmove(G2H(base), G2H(nro), size);
    memset((uint8_t *)G2H(base) + size, 0, total - size);
    char name[48];
    snprintf(name, sizeof name, "%s", gm ? gm->name : "");
    if (!gm) snprintf(name, sizeof name, "nro_%.8s", id);
    if (gm && !gm->fn_count && !load_nro_dll(gm)) gm = NULL;  // (no DLL: as an NRO without recompiled code)
    Module *m = loader_add_nro(name, base, total);
    kernel_add_module_regions(m);
    LOG("[ro] %s (%.32s) mapped at %llx, %llu + %llu bytes, %llu symbols%s\n", name, id, (unsigned long long)base,
        (unsigned long long)size, (unsigned long long)bss_size, (unsigned long long)m->nsyms, gm ? "" : " (no recompiled code)");
    *out = base;
    return RES_OK;
}

static void ro_service(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    switch (req->cmd) {
    case 0: {  // MapManualLoadModuleMemory
        uint64_t addr = 0;
        resp->result = load_nro(IN(uint64_t, 8), IN(uint64_t, 16), IN(uint64_t, 32), &addr);
        OUT(uint64_t, 0) = addr;
        resp_size(resp, 8);
        break;
    }
    case 1:  // UnmapManualLoadModuleMemory (the memory itself is kept)
        for (int i = 0; i < g_nmodules; i++)
            if (g_modules[i].base == IN(uint64_t, 8) && g_modules[i].size) kernel_remove_module_regions(&g_modules[i]);
        loader_remove_nro(IN(uint64_t, 8));
        break;
    case 2: {  // RegisterModuleInfo(pid, nrr address, nrr size): kept as <game root>/nro/registered_<n>.nrr - the
        // hashes of the NROs this version loads (tools/nrr_filter.py picks those from everything data.arc holds)
        uint64_t a = IN(uint64_t, 8), n = IN(uint64_t, 16);
        static int count;
        char path[600];
        snprintf(path, sizeof path, "%s/nro/registered_%d.nrr", g_game_root, count++);
        FILE *f = a && n < (64u << 20) ? fopen(path, "wb") : NULL;
        if (f) { fwrite(G2H(a), 1, n, f); fclose(f); LOG("[ro] NRR (%llu bytes) -> %s\n", (unsigned long long)n, path); }
        break;
    }
    case 3: case 4: case 10: break;  // UnregisterModuleInfo (NRRs), Initialize
    default: ipc_report_unhandled(s, req);
    }
}
SERVICE("ldr:ro", ldr_ro) { ro_service(s, req, resp); }
SERVICE("ro:1", ro_1) { ro_service(s, req, resp); }

// ---- rtld's side of nn::ro
// rtld points these SDK variables at its own state when the process starts: the auto-load list (the static
// modules), the manual-load list (nn::ro's NROs), a debug flag, and the symbol lookup functions nn::ro uses to bind
// an NRO. runtime64 is the rtld here: the lists start empty (circular, the list object is the sentinel), and the
// lookup over the static modules is a host function, binding as the loader does (host implementations first).
static void rtld_lookup_global_auto(Cpu *c) {  // uintptr_t LookupGlobalAuto(const char *name)
    const char *name = (const char *)G2H(c->x[0]);
    uint64_t a = 0;
    if (hle_lookup_impl(name)) a = hle_register(name, hle_lookup_impl(name));
    if (!a) a = loader_find_symbol(name);  // (NROs too, once mapped: they come after the static modules)
    if (ENV("NX_TRACE_RO")) LOG("[ro] LookupGlobalAuto %s -> %llx\n", name, (unsigned long long)a);
    c->x[0] = a;
}

void ro_rtld_init(void) {
    static const char *const lists[] = {"_ZN2nn2ro6detail15g_pAutoLoadListE", "_ZN2nn2ro6detail17g_pManualLoadListE"};
    for (int i = 0; i < 2; i++) {
        uint64_t var = loader_find_symbol(lists[i]);
        if (!var) continue;
        uint64_t *list = hle_alloc(16);
        list[0] = list[1] = H2G(list);
        ST64(var, H2G(list));
    }
    uint64_t var = loader_find_symbol("_ZN2nn2ro6detail14g_pRoDebugFlagE");
    if (var) ST64(var, H2G(hle_alloc(8)));
    var = loader_find_symbol("_ZN2nn2ro6detail34g_pLookupGlobalAutoFunctionPointerE");
    if (var) ST64(var, hle_register("<rtld LookupGlobalAuto>", rtld_lookup_global_auto));  // (the function itself)
    var = loader_find_symbol("_ZN2nn2ro6detail36g_pLookupGlobalManualFunctionPointerE");
    if (var) ST64(var, H2G(hle_alloc(8)));  // (nn::ro::Initialize stores its LookupGlobalManual here)
}
