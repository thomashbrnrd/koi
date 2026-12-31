// NCE backend: loading the embedded rewritten modules, the thread slots the rewritten code reads, and the C side
// of the ways in and out of guest code (nce.S). Nothing here writes code: the images come from the executable's
// signed pages (iOS executes nothing else), placed at the module bases with vm_remap.
#include "nce.h"

#include <libkern/OSCacheControl.h>
#include <mach/mach.h>
#include <pthread.h>
#include <sys/mman.h>

// The slots of tools/nce/patch_nso.py KEYS (in that order in each key page), and the Cpu (nce.S CPU_OF_THREAD)
static pthread_key_t k18, ktls, ktlr, kgate;
pthread_key_t g_nce_kcpu;
extern void nce_gate(void);
extern void nce_call(Cpu *c, uint64_t addr);
extern const uint8_t nce_hle_stubs[];
void nce_hle_invoke(Cpu *c, int i);  // (dispatch64.c)

static struct { const NceImage *img; uint64_t base; int *hle; } mods[16];
static int nmods;

static void keys_init(void) {
    static bool done;
    if (done) return;
    done = true;
    pthread_key_t *ks[] = {&k18, &ktls, &ktlr, &kgate, &g_nce_kcpu};
    for (int i = 0; i < 5; i++)
        if (pthread_key_create(ks[i], NULL)) FATAL("nce: pthread_key_create\n");
}

static void remap(const char *name, uint64_t to, const void *from, uint64_t size, bool copy, vm_prot_t need) {
    if (!size) return;
    vm_address_t a = (vm_address_t)to;
    vm_prot_t cur, max;
    kern_return_t kr = vm_remap(mach_task_self(), &a, size, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, mach_task_self(),
                                (vm_address_t)from, copy, &cur, &max, VM_INHERIT_NONE);
    if (kr != KERN_SUCCESS || a != to)
        FATAL("nce: %s: vm_remap %p -> %llx (%llx bytes): %d\n", name, from, (unsigned long long)to,
              (unsigned long long)size, kr);
    if ((cur & need) != need && mprotect((void *)a, size, need))
        FATAL("nce: %s: %llx is %x after vm_remap, needs %x\n", name, (unsigned long long)to, cur, need);
}

bool g_nce_from_files;
// Code read from a file: macOS runs it from MAP_JIT memory only, which takes the address as a hint (never MAP_FIXED)
static void place_code(const char *name, uint64_t to, const void *from, uint64_t size) {
    if (!g_nce_from_files) { remap(name, to, from, size, false, VM_PROT_READ | VM_PROT_EXECUTE); return; }
    if (!size) return;
    munmap((void *)to, size);
    void *p = mmap((void *)to, size, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
    if (p != (void *)to) FATAL("nce: %s: no room for its code at %llx\n", name, (unsigned long long)to);
    pthread_jit_write_protect_np(0);
    memcpy(p, from, size);
    pthread_jit_write_protect_np(1);
    sys_icache_invalidate(p, size);
}

void nce_map_module(Module *m, uint64_t base) {
    keys_init();
    const NceImage *img = NULL;
    for (int i = 0; i < g_nce_nimages; i++)
        if (!strcmp(g_nce_images[i].name, m->name)) img = &g_nce_images[i];
    if (!img) FATAL("nce: module %s is not in this executable (pipeline/nce.py)\n", m->name);
    if (base & 0x3FFF) FATAL("nce: %s base %llx is not 16 KB aligned\n", m->name, (unsigned long long)base);
    place_code(m->name, base, img->x0, img->w_off);
    remap(m->name, base + img->w_off, img->w, img->x1_off - img->w_off, true, VM_PROT_READ | VM_PROT_WRITE);
    place_code(m->name, base + img->x1_off, img->x1, img->size - img->x1_off);
    m->base = base;
    m->size = img->size;
    m->text_off = 0; m->text_size = img->text_size;
    m->ro_off = img->ro_off; m->ro_size = img->ro_size;
    m->data_off = img->data_off; m->data_size = img->data_size;
    if (nmods == 16) FATAL("nce: too many modules\n");
    mods[nmods].img = img;
    mods[nmods].base = base;
    nmods++;
}

void nce_modules_ready(void) {
    for (int i = 0; i < nmods; i++) {
        const NceImage *img = mods[i].img;
        uint64_t *kp = (uint64_t *)G2H(mods[i].base + img->key_page_off);
        kp[0] = k18 * 8; kp[1] = ktls * 8; kp[2] = ktlr * 8; kp[3] = kgate * 8;
        if (mprotect(kp, 0x4000, PROT_READ)) FATAL("nce: key page of %s\n", img->name);
        mods[i].hle = calloc(img->ngates, sizeof(int));
        for (uint32_t g = 0; g < img->ngates; g++) {  // (the module's own functions the host implements)
            if (img->gates[g].kind != NCE_HLE) continue;
            HostFn f = img->gates[g].fn;
            mods[i].hle[g] = (int)((hle_register(img->gates[g].name, f) - (uint64_t)(uintptr_t)nce_hle_stubs) / 16);
        }
        LOG("nce: %-7s %u gates, key page at %llx\n", img->name, img->ngates,
            (unsigned long long)(mods[i].base + img->key_page_off));
    }
}

// ---- the Cpu <-> the thread slots (the guest's x18, tpidr_el0, tpidrro_el0 as the rewritten code sees them)
static inline void slots_from(Cpu *c) {
    pthread_setspecific(k18, (void *)(uintptr_t)c->x[18]);
    pthread_setspecific(ktls, (void *)(uintptr_t)c->tpidr);
    pthread_setspecific(ktlr, (void *)(uintptr_t)c->tpidrro);
    pthread_setspecific(kgate, (void *)nce_gate);
    pthread_setspecific(g_nce_kcpu, c);
}
static inline void slots_to(Cpu *c) {
    c->x[18] = (uint64_t)(uintptr_t)pthread_getspecific(k18);
    c->tpidr = (uint64_t)(uintptr_t)pthread_getspecific(ktls);
}

// Host -> guest: as the IR backend's (dispatch64.c), x30 the caller's again afterwards
void guest_call(Cpu *c, uint64_t addr) {
    Cpu *outer = pthread_getspecific(g_nce_kcpu);
    uint64_t lr = c->x[30], lr32 = c->x[14];
    if (g_arm32) { arm32_enter(c); addr = arm32_code(addr); }
    c->pc = addr;
    slots_from(c);
    nce_call(c, addr);
    slots_to(c);
    c->x[30] = lr;
    if (g_arm32) c->x[14] = lr32;
    pthread_setspecific(g_nce_kcpu, outer);  // (an outer gate puts the rest of its slots back on its way out)
}
void rt_dispatch(Cpu *c) { guest_call(c, c->pc); }

static const NceGate *gate_at(uint64_t ret, int *mi, uint32_t *gi) {
    for (int i = 0; i < nmods; i++) {
        const NceImage *img = mods[i].img;
        if (ret < mods[i].base || ret >= mods[i].base + img->size) continue;
        uint32_t off = (uint32_t)(ret - mods[i].base), lo = 0, hi = img->ngates;
        while (lo < hi) {
            uint32_t mid = (lo + hi) / 2;
            if (img->gates[mid].ret < off) lo = mid + 1;
            else hi = mid;
        }
        if (lo < img->ngates && img->gates[lo].ret == off) {
            *mi = i;
            *gi = lo;
            return &img->gates[lo];
        }
    }
    return NULL;
}

// Guest -> host from a rewritten site (nce.S _nce_gate): ret = the block's return point. The block pushed the
// guest's x29 / x30: the host sees them, and the sp, as they were at the original instruction.
void nce_gate_c(Cpu *c, uint64_t ret) {
    slots_to(c);
    int mi;
    uint32_t gi;
    const NceGate *g = gate_at(ret, &mi, &gi);
    if (!g) FATAL("nce: gate entered from %llx: not a rewritten site\n", (unsigned long long)ret);
    uint64_t pc = mods[mi].base + g->orig;
    c->x[29] = LD64(c->sp);
    c->x[30] = LD64(c->sp + 8);
    c->sp += 16;
    c->pc = pc;
    switch (g->kind) {
    case NCE_SVC:
        if (g->arg == NCE_SVC_VBLANKS) c->x[1] = rt_frame_vblanks((uint32_t)c->x[0]);
        else rt_svc(c, g->arg, pc);
        break;
    case NCE_CNTPCT:
    case NCE_CNTVCT:
        if (g->arg != 31) c->x[g->arg] = rt_ticks();
        break;
    case NCE_HLE: nce_hle_invoke(c, mods[mi].hle[gi]); break;
    default: FATAL("nce: gate kind %d\n", g->kind);
    }
    c->sp -= 16;  // (the block pops these: what the host left in them is the guest's x29 / x30 after it)
    ST64(c->sp, c->x[29]);
    ST64(c->sp + 8, c->x[30]);
    c->x[30] = ret;
    slots_from(c);
}

// Guest -> host function (nce.S _nce_hle_entry, from stub x17)
void nce_hle_c(Cpu *c) {
    slots_to(c);
    nce_hle_invoke(c, (int)c->x[17]);
    if (g_arm32) c->x[30] = arm32_code(c->x[14]);  // (reached by a jump: x30 is an older call's)
    slots_from(c);
}
