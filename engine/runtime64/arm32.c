// 32-bit games (AArch32). tools/a32 makes their code ARM64 when they are installed; from there it runs as any other game's.
// What is left is here: their addresses (offsets in a 4 GB window: rt64.h G2H), and the registers of a call into the host.
// In the window: modules below 0x08000000, host functions, TLS, the host's heap, stacks, aliases, the heap (rt64.h).
#include "rt64.h"

bool g_arm32;

#define MAGIC 0x3436332Au  // (tools/a32/a32.c)
#define CODE_END 0x08100000u
#define RETURN (CODE_END - 4)  // where a call from the host returns to
// By 32-bit address / 4, the ARM64 address of its code: read by the game's own code, through x20
static uint64_t *code_map;

#ifdef NX_CPU_NCE
extern const uint8_t nce_return[];
#endif

void arm32_init(void) {
    g_arm32 = g_game_nmodules && g_game_modules[0].base >> 32 == ARM32_WINDOW >> 32;
    if (!g_arm32) return;
    code_map = calloc(CODE_END / 4, sizeof *code_map);  // (only the pages of the modules are ever touched)
    if (!code_map) FATAL("no memory for the code's addresses\n");
#ifdef NX_CPU_NCE
    code_map[RETURN / 4] = (uint64_t)(uintptr_t)nce_return;
#endif
}

uint64_t arm32_code(uint64_t addr) {
    uint32_t a = (uint32_t)addr;
    return a < CODE_END ? code_map[a / 4] : 0;
}

bool arm32_module(Module *m) {
    if (!g_arm32) return false;
    const uint32_t *head = G2H(m->base);  // nop, MOD0, magic, the image's offset, the table's, its words
    if (head[2] != MAGIC) FATAL("%s: not converted: install the game again\n", m->name);
    uint64_t base = m->base + head[3];
    const uint32_t *table = G2H(m->base + head[4]);
    uint32_t words = head[5], first = (uint32_t)base / 4;
    if ((uint64_t)first + words > (ARM32_HLE & 0xFFFFFFFF) / 4) FATAL("%s: too large\n", m->name);
    for (uint32_t i = 0; i < words; i++) code_map[first + i] = m->base + (table[i] & ~3u);  // (its low bits: a32.c START, CODE)
    m->size = m->data_off + m->data_size - head[3];
    m->text_off = 0;
    m->text_size = words * 4ull;
    m->ro_off = (m->text_size + 0xFFF) & ~0xFFFull;
    m->data_off -= head[3];
    m->ro_size = m->data_off - m->ro_off;
    m->base = base;
    return true;
}

uint64_t arm32_hle(int i, uint64_t code) {
    uint64_t a = ARM32_HLE + 4ull * i;
    code_map[(uint32_t)a / 4] = code;
    return a;
}

void arm32_enter(Cpu *c) {
    c->x[14] = RETURN;
    c->x[20] = (uint64_t)(uintptr_t)code_map;
    c->x[28] = ARM32_WINDOW;
}

// The game's sp is w13. The ARM64 sp only serves the gates to the host: a few saved registers
void arm32_thread(Cpu *c) {
    c->x[13] = (uint32_t)c->sp;
    c->sp = (uint64_t)(uintptr_t)os_aligned_alloc(0x4000, 0x4000) + 0x4000;
}

void arm32_hle_in(Cpu *c) {
    for (int i = 0; i < 4; i++) c->x[i] = (uint32_t)c->x[i];
}
void arm32_hle_out(Cpu *c) { c->x[1] = c->x[0] >> 32; }  // (a 64-bit result: r0 and r1)

// ---- host functions: only those whose arguments and structures are the same in 32-bit code (or read through LDPTR). The
// game's SDK runs its own code for the rest, down to the system calls.
const char *arm32_hle_name(const char *name) {
    static const char *const same[] = {"nvn", "_ZN2nn2vi", "_ZN2nn3hid", "_ZNK2nn3hid", "_ZN2nn2pl", "_ZN2nv"};
    static const char *const as[][2] = {  // (size_t is an unsigned int)
        {"_ZN2nn3hid22SetSupportedNpadIdTypeEPKjj", "_ZN2nn3hid22SetSupportedNpadIdTypeEPKjm"},
        {"_ZN2nn3hid19GetTouchScreenStateILj1EEEvPNS0_16TouchScreenStateIXT_EEE",
         "_ZN2nn3hid19GetTouchScreenStateILm1EEEvPNS0_16TouchScreenStateIXT_EEE"},
        {"_ZN2nv18InitializeGraphicsEPvj", "_ZN2nv18InitializeGraphicsEPvm"},
        {"_ZN2nv20SetGraphicsAllocatorEPFPvjjS0_EPFvS0_S0_EPFS0_S0_jS0_ES0_",
         "_ZN2nv20SetGraphicsAllocatorEPFPvmmS0_EPFvS0_S0_EPFS0_S0_mS0_ES0_"},
        {"_ZN2nv28SetGraphicsDevtoolsAllocatorEPFPvjjS0_EPFvS0_S0_EPFS0_S0_jS0_ES0_",
         "_ZN2nv28SetGraphicsDevtoolsAllocatorEPFPvmmS0_EPFvS0_S0_EPFS0_S0_mS0_ES0_"},
    };
    for (unsigned i = 0; i < sizeof as / sizeof *as; i++)
        if (!strcmp(name, as[i][0])) return as[i][1];
    for (unsigned i = 0; i < sizeof same / sizeof *same; i++)
        if (!strncmp(name, same[i], strlen(same[i]))) return name;
    return NULL;
}

// ---- system calls: a 64-bit value takes two registers, and some arguments are in another order
static uint64_t pair(const uint64_t *r, int lo, int hi) { return (uint32_t)r[lo] | r[hi] << 32; }

void arm32_svc_in(uint32_t imm, Cpu *c) {
    uint64_t *x = c->x, r[6];
    for (int i = 0; i < 6; i++) r[i] = x[i] = (uint32_t)x[i];
    switch (imm) {
    case 0x04: case 0x05: case 0x1C:
        x[0] = g2h(r[0]);
        x[1] = g2h(r[1]);
        if (imm == 0x1C) x[3] = pair(r, 3, 4);
        break;
    case 0x06: x[0] = g2h(r[0]); x[2] = g2h(r[2]); break;
    case 0x08: x[1] = g2h(r[1]); x[3] = g2h(r[3]); x[4] = r[0]; x[5] = r[4]; break;
    case 0x0B: x[0] = pair(r, 0, 1); break;
    case 0x0F: x[2] = pair(r, 2, 3); break;
    case 0x13: case 0x14: case 0x15: case 0x1A: case 0x1F: case 0x26: x[1] = g2h(r[1]); break;
    case 0x18: x[1] = g2h(r[1]); x[3] = pair(r, 0, 3); break;
    case 0x29: x[3] = pair(r, 0, 3); break;
    case 0x34: x[2] = (uint64_t)(int64_t)(int32_t)r[2]; x[3] = pair(r, 3, 4); x[0] = g2h(r[0]); break;
    case 0x1B: case 0x1D: case 0x22: case 0x27: case 0x2C: case 0x2D: case 0x35: x[0] = g2h(r[0]); break;
    }
}

void arm32_svc_out(uint32_t imm, Cpu *c, const uint64_t *in) {
    uint64_t *x = c->x;
    switch (imm) {
    case 0x06: {  // MemoryInfo { address, size, ... }: within the window
        uint64_t info = g2h((uint32_t)in[0]), lo = LD64(info), hi = lo + LD64(info + 8), end = ARM32_WINDOW + (1ull << 32);
        if (lo < ARM32_WINDOW) lo = ARM32_WINDOW;
        if (hi > end) hi = end;
        ST64(info, lo - ARM32_WINDOW);
        ST64(info + 8, hi - lo);
        break;
    }
    case 0x0E: x[3] = x[2] >> 32; break;
    case 0x1E: x[1] = x[0] >> 32; break;
    case 0x24: case 0x25: x[2] = x[1] >> 32; break;
    case 0x29:
        switch ((uint32_t)in[1]) {  // the address space, and addresses
        case 12: x[1] = 0x00200000; break;
        case 13: x[1] = 0xFFE00000; break;
        case 2: case 4: case 14: case 20: x[1] = (uint32_t)x[1]; break;
        }
        x[2] = x[1] >> 32;
        break;
    }
    for (int i = 0; i < 4; i++) x[i] = (uint32_t)x[i];
    x[4] = in[4];
    x[5] = in[5];
}
