// The guest <-> native bridge (bridge.h).
#include "bridge.h"

uint64_t guest_sym_opt(const char *name) { return loader_find_symbol(name); }

static uint64_t bits(uint32_t w, int lo, int n) { return (w >> lo) & ((1u << n) - 1); }

uint64_t guest_insn_ref(uint64_t fn, uint32_t off) {
    uint64_t pc = fn + off;
    uint32_t w = *G(uint32_t, pc);
    if ((w & 0x9F000000) != 0x90000000)
        FATAL("guest_insn_ref: %llx+%x is not an ADRP (%08x)\n", (unsigned long long)fn, off, w);
    int64_t imm = (int64_t)(bits(w, 5, 19) << 2 | bits(w, 29, 2));
    if (imm & (1 << 20)) imm -= 1 << 21;
    uint64_t page = (pc & ~0xFFFull) + ((uint64_t)imm << 12);
    unsigned rd = w & 31;
    for (int i = 1; i <= 8; i++) {  // (the low 12 bits: the nearest ADD / load / store on the register)
        uint32_t x = *G(uint32_t, pc + 4 * i);
        if ((x & 0xFFC00000) == 0x91000000 && bits(x, 5, 5) == rd)  // ADD xD, xN, #imm (no shift)
            return page + bits(x, 10, 12);
        if ((x & 0x3B000000) == 0x39000000 && bits(x, 5, 5) == rd) {  // LDR / STR (unsigned offset), any size
            unsigned size = (unsigned)bits(x, 30, 2), scale = size;
            if (bits(x, 26, 1) && size == 0 && (bits(x, 22, 2) & 2)) scale = 4;  // (128-bit q)
            return page + (bits(x, 10, 12) << scale);
        }
        if ((x & 31) == rd && (x & 0x9F000000) != 0x10000000) break;  // (the register is overwritten first)
    }
    return page;
}

uint64_t guest_callv(Cpu *c, uint64_t fn, int n, const uint64_t *args) {
    if (n > 8) FATAL("guest_callv: %d arguments (at most 8 in registers)\n", n);
    for (int i = 0; i < n; i++) c->x[i] = args[i];
    guest_call(c, fn);
    return c->x[0];
}

uint64_t guest_malloc(Cpu *c, uint64_t size) { return GCALL(c, GUEST_SYM("malloc"), size); }
void guest_free(Cpu *c, uint64_t p) { GCALL(c, GUEST_SYM("free"), p); }
uint64_t guest_new(Cpu *c, uint64_t size) { return GCALL(c, GUEST_SYM("_Znwm"), size); }
void guest_delete(Cpu *c, uint64_t p) { GCALL(c, GUEST_SYM("_ZdlPv"), p); }
