// Arguments of an NVN call from 64-bit guest code (AAPCS64) -> NvnArgs, by parameter types (nvn_sigs.txt).
// Integer / pointer arguments come in x0-x7 and floats in s0-s7, numbered separately, then 8-byte stack slots;
// so NvnArgs is the registers as LAS's bodies read them: A(i) the i-th integer argument, AF(i) the i-th float.
// 'w' (a pointer or a 32-bit integer: the table was written for 32-bit guests) keeps the whole register, as the
// bodies cast where they want 32 bits; 'i' is sign-extended from its low 32 bits.
#include "nvn.h"

void nvn_decode(Cpu *c, const char *sig, NvnArgs *a) {
    memset(a, 0, sizeof *a);
    int ngrn = 0, nsrn = 0, xi = 0, fi = 0;  // next general / SIMD register, next x / f slot
    uint64_t sp = c->sp;                     // next stacked argument
    for (const char *t = sig; *t; t++) {
        if (*t == 'f') {
            uint32_t bits;
            if (nsrn < 8) bits = (uint32_t)c->v[nsrn++];
            else { bits = LD32(sp); sp += 8; }
            if (fi < 8) memcpy(&a->f[fi++], &bits, 4);
            continue;
        }
        uint64_t v;
        if (ngrn < 8) v = c->x[ngrn++];
        else { v = LD64(sp); sp += 8; }
        if (*t == 'i') v = (uint64_t)(int64_t)(int32_t)v;
        if (xi < 8) a->x[xi++] = v;
    }
}

// A function's parameter types by its name (NULL: not in nvn_sigs.txt), for calls the runtime does not implement:
// dispatch64.c's hle_unimplemented reports their arguments.
static const struct { const char *name, *sig; } sig_table[] = {
#define X(n, s) {#n, s},
    NVNSIG_LIST(X)
#undef X
};
static int cmp_sig(const void *k, const void *e) { return strcmp(k, *(const char *const *)e); }
const char *nvn_sig_of(const char *name) {
    const char *const *e = bsearch(name, sig_table, sizeof sig_table / sizeof *sig_table, sizeof *sig_table, cmp_sig);
    return e ? e[1] : NULL;
}
