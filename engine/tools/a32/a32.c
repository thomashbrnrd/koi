// A 32-bit game module (AArch32) made into an ordinary ARM64 one, once, when a game is installed: everything after that
// (tools/nce on a Mac, pipeline/ir.py on a PC, the loader) is what 64-bit games use.
// From nxnative's dm/tools/arm32_xlate.c (MIT, (c) 2026 nxnative contributors).
//
// The game's registers and memory in the ARM64 code:
//   w0-w12 = r0-r12, w13 = its sp, w14 = its lr, v0-v15 = q0-q15, NZCV = CPSR NZCV
//   w21 = CPSR Q / GE, w22 = FPSCR NZCV, w23 = FPSCR, x15-x17, x25, x26, v16-v31 = scratch
//   x28 = the 4 GB window its 32-bit addresses are in, x20 = the code map: x20 + 2 * address holds the ARM64 address of
//   the instruction at that address (runtime64/arm32.c fills it, and sets both registers)
// A call is a bl / blr, a return a ret, with x30 looked up from the 32-bit return address.
//
// Out: an uncompressed NSO. Text: { nop, MOD0 offset, magic, K, table offset, words, words of jump tables }, then the code. Read-only: the table
// (for each word of the 32-bit code, its place in the ARM64 one, | START where a function starts, | CODE if it is code and
// not a constant), the jump tables (each: the address of its br, a count, the targets), then at K the whole 32-bit image: its
// code still holds the constants it reads. A Mac runs all the code as it is; a PC's translator needs to know what is what.
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define REG_SP   31
#define REG_ZR   31
#define REG_X15  15
#define REG_X16  16
#define REG_X17  17
#define REG_MAP  20
#define REG_QGE  21
#define REG_FPNZCV 22
#define REG_FPSCR 23
#define REG_X25  25
#define REG_X26  26
#define REG_BASE 28
#define MAGIC 0x3436332Au
#define HEADER 8  // words
#define MOV_LR_PC 0xE1A0E00Fu

// ---- Dynamic code buffer and branch fixups ----
typedef struct {
    uint32_t tr_idx;       // index in buf->code of placeholder B instruction
    uint32_t guest_target; // guest .text byte offset of branch target
    uint32_t link;         // 1: bl
} br_fixup_t;

typedef struct {
    uint32_t *code;
    size_t len, cap;
    br_fixup_t *fix;
    size_t nfix, fixcap;
    uint32_t text_size;
    uint32_t cur_off;      // current guest .text byte offset
    uint32_t base;         // the 32-bit image's address in the window
    int calls;             // mov lr, pc came just before: this jump is a call
    uint32_t n_lowered, n_fallback;
} emit_t;

static void emit(emit_t *e, uint32_t insn) {
    if (e->len == e->cap) {
        e->cap = e->cap ? e->cap * 2 : 65536;
        e->code = realloc(e->code, e->cap * sizeof(uint32_t));
        if (!e->code) { fprintf(stderr, "arm32_xlate: out of memory\n"); exit(1); }
    }
    e->code[e->len++] = insn;
}

static void add_fixup(emit_t *e, uint32_t tr_idx, uint32_t guest_target, uint32_t link) {
    if (e->nfix == e->fixcap) {
        e->fixcap = e->fixcap ? e->fixcap * 2 : 16384;
        e->fix = realloc(e->fix, e->fixcap * sizeof(br_fixup_t));
        if (!e->fix) { fprintf(stderr, "arm32_xlate: out of memory\n"); exit(1); }
    }
    e->fix[e->nfix++] = (br_fixup_t){ tr_idx, guest_target, link };
}

// ---- AArch64 encoders ----
static inline uint32_t a64_nop(void) { return 0xD503201Fu; }
static inline uint32_t a64_movz_w(int rd, uint16_t imm, int hw) { return 0x52800000u | ((uint32_t)hw << 21) | ((uint32_t)imm << 5) | (uint32_t)rd; }
static inline uint32_t a64_movk_w(int rd, uint16_t imm, int hw) { return 0x72800000u | ((uint32_t)hw << 21) | ((uint32_t)imm << 5) | (uint32_t)rd; }
static inline uint32_t a64_movn_w(int rd, uint16_t imm, int hw) { return 0x12800000u | ((uint32_t)hw << 21) | ((uint32_t)imm << 5) | (uint32_t)rd; }
static inline uint32_t a64_mov_w(int rd, int rm) { return 0x2A0003E0u | ((uint32_t)rm << 16) | (uint32_t)rd; }
static inline uint32_t a64_mvn_w(int rd, int rm) { return 0x2A2003E0u | ((uint32_t)rm << 16) | (uint32_t)rd; }

static void emit_mov_imm32(emit_t *e, int rd, uint32_t imm) {
    if (imm <= 0xFFFFu) { emit(e, a64_movz_w(rd, (uint16_t)imm, 0)); return; }
    if ((imm & 0xFFFFu) == 0) { emit(e, a64_movz_w(rd, (uint16_t)(imm >> 16), 1)); return; }
    uint32_t inv = ~imm;
    if (inv <= 0xFFFFu) { emit(e, a64_movn_w(rd, (uint16_t)inv, 0)); return; }
    if ((inv & 0xFFFFu) == 0) { emit(e, a64_movn_w(rd, (uint16_t)(inv >> 16), 1)); return; }
    emit(e, a64_movz_w(rd, (uint16_t)(imm & 0xFFFFu), 0));
    emit(e, a64_movk_w(rd, (uint16_t)(imm >> 16), 1));
}

static inline uint32_t a64_adrp(int rd, int64_t page_delta) {
    uint32_t immlo = (uint32_t)(page_delta & 3);
    uint32_t immhi = (uint32_t)((page_delta >> 2) & 0x7FFFF);
    return 0x90000000u | (immlo << 29) | (immhi << 5) | (uint32_t)rd;
}

static inline uint32_t a64_add_imm(int sf, int S, int rd, int rn, uint32_t imm12, int sh12) {
    return ((uint32_t)sf << 31) | ((uint32_t)S << 29) | 0x11000000u | ((uint32_t)sh12 << 22) | ((imm12 & 0xFFFu) << 10) | ((uint32_t)rn << 5) | (uint32_t)rd;
}
static inline uint32_t a64_sub_imm(int sf, int S, int rd, int rn, uint32_t imm12, int sh12) {
    return ((uint32_t)sf << 31) | ((uint32_t)S << 29) | 0x51000000u | ((uint32_t)sh12 << 22) | ((imm12 & 0xFFFu) << 10) | ((uint32_t)rn << 5) | (uint32_t)rd;
}
static inline uint32_t a64_add_reg(int sf, int S, int rd, int rn, int rm, int sh, int imm6) {
    return ((uint32_t)sf << 31) | ((uint32_t)S << 29) | 0x0B000000u | ((uint32_t)sh << 22) | ((uint32_t)rm << 16) | ((uint32_t)(imm6 & 63) << 10) | ((uint32_t)rn << 5) | (uint32_t)rd;
}
static inline uint32_t a64_sub_reg(int sf, int S, int rd, int rn, int rm, int sh, int imm6) {
    return ((uint32_t)sf << 31) | ((uint32_t)S << 29) | 0x4B000000u | ((uint32_t)sh << 22) | ((uint32_t)rm << 16) | ((uint32_t)(imm6 & 63) << 10) | ((uint32_t)rn << 5) | (uint32_t)rd;
}
static inline uint32_t a64_adc(int sf, int S, int rd, int rn, int rm) {
    return ((uint32_t)sf << 31) | ((uint32_t)S << 29) | 0x1A000000u | ((uint32_t)rm << 16) | ((uint32_t)rn << 5) | (uint32_t)rd;
}
static inline uint32_t a64_sbc(int sf, int S, int rd, int rn, int rm) {
    return ((uint32_t)sf << 31) | ((uint32_t)S << 29) | 0x5A000000u | ((uint32_t)rm << 16) | ((uint32_t)rn << 5) | (uint32_t)rd;
}
static inline uint32_t a64_log_reg(int sf, uint32_t opc, int N, int rd, int rn, int rm, int sh, int imm6) {
    return ((uint32_t)sf << 31) | (opc << 29) | 0x0A000000u | ((uint32_t)sh << 22) | ((uint32_t)N << 21) | ((uint32_t)rm << 16) | ((uint32_t)(imm6 & 63) << 10) | ((uint32_t)rn << 5) | (uint32_t)rd;
}
static inline uint32_t a64_shiftv(int sf, int op2, int rd, int rn, int rm) {
    return ((uint32_t)sf << 31) | 0x1AC02000u | ((uint32_t)rm << 16) | ((uint32_t)op2 << 10) | ((uint32_t)rn << 5) | (uint32_t)rd;
}
static inline uint32_t a64_ubfm(int sf, int rd, int rn, int immr, int imms) {
    return ((uint32_t)sf << 31) | ((uint32_t)sf << 22) | 0x53000000u | ((uint32_t)(immr & 63) << 16) | ((uint32_t)(imms & 63) << 10) | ((uint32_t)rn << 5) | (uint32_t)rd;
}
static inline uint32_t a64_sbfm(int sf, int rd, int rn, int immr, int imms) {
    return ((uint32_t)sf << 31) | ((uint32_t)sf << 22) | 0x13000000u | ((uint32_t)(immr & 63) << 16) | ((uint32_t)(imms & 63) << 10) | ((uint32_t)rn << 5) | (uint32_t)rd;
}
static inline uint32_t a64_bfm(int sf, int rd, int rn, int immr, int imms) {
    return ((uint32_t)sf << 31) | ((uint32_t)sf << 22) | 0x33000000u | ((uint32_t)(immr & 63) << 16) | ((uint32_t)(imms & 63) << 10) | ((uint32_t)rn << 5) | (uint32_t)rd;
}
static inline uint32_t a64_extr(int sf, int rd, int rn, int rm, int imms) {
    return ((uint32_t)sf << 31) | ((uint32_t)sf << 22) | 0x13800000u | ((uint32_t)rm << 16) | ((uint32_t)(imms & 63) << 10) | ((uint32_t)rn << 5) | (uint32_t)rd;
}
static inline uint32_t a64_csel(int sf, int rd, int rn, int rm, int cond) {
    return ((uint32_t)sf << 31) | 0x1A800000u | ((uint32_t)rm << 16) | ((uint32_t)cond << 12) | ((uint32_t)rn << 5) | (uint32_t)rd;
}
static inline uint32_t a64_madd(int sf, int rd, int rn, int rm, int ra) {
    return ((uint32_t)sf << 31) | 0x1B000000u | ((uint32_t)rm << 16) | ((uint32_t)ra << 10) | ((uint32_t)rn << 5) | (uint32_t)rd;
}
static inline uint32_t a64_msub(int sf, int rd, int rn, int rm, int ra) {
    return ((uint32_t)sf << 31) | 0x1B008000u | ((uint32_t)rm << 16) | ((uint32_t)ra << 10) | ((uint32_t)rn << 5) | (uint32_t)rd;
}
static inline uint32_t a64_smaddl(int rd, int rn, int rm, int ra) {
    return 0x9B200000u | ((uint32_t)rm << 16) | ((uint32_t)ra << 10) | ((uint32_t)rn << 5) | (uint32_t)rd;
}
static inline uint32_t a64_umaddl(int rd, int rn, int rm, int ra) {
    return 0x9BA00000u | ((uint32_t)rm << 16) | ((uint32_t)ra << 10) | ((uint32_t)rn << 5) | (uint32_t)rd;
}
static inline uint32_t a64_sdiv_w(int rd, int rn, int rm) { return 0x1AC00C00u | ((uint32_t)rm << 16) | ((uint32_t)rn << 5) | (uint32_t)rd; }
static inline uint32_t a64_udiv_w(int rd, int rn, int rm) { return 0x1AC00800u | ((uint32_t)rm << 16) | ((uint32_t)rn << 5) | (uint32_t)rd; }
static inline uint32_t a64_clz_w(int rd, int rn)  { return 0x5AC01000u | ((uint32_t)rn << 5) | (uint32_t)rd; }
static inline uint32_t a64_rbit_w(int rd, int rn) { return 0x5AC00000u | ((uint32_t)rn << 5) | (uint32_t)rd; }
static inline uint32_t a64_rev_w(int rd, int rn)  { return 0x5AC00800u | ((uint32_t)rn << 5) | (uint32_t)rd; }
static inline uint32_t a64_rev16_w(int rd, int rn){ return 0x5AC00400u | ((uint32_t)rn << 5) | (uint32_t)rd; }
static inline uint32_t a64_add_uxtw(int rd, int rn, int rm) { return 0x8B204000u | ((uint32_t)rm << 16) | ((uint32_t)rn << 5) | (uint32_t)rd; }

// Memory access: unsigned offset [Xn, #uimm]
static inline uint32_t a64_ldr_uimm(int sz, int rt, int rn, uint32_t uimm) {
    return ((uint32_t)sz << 30) | 0x39400000u | (((uimm >> sz) & 0xFFFu) << 10) | ((uint32_t)rn << 5) | (uint32_t)rt;
}
static inline uint32_t a64_str_uimm(int sz, int rt, int rn, uint32_t uimm) {
    return ((uint32_t)sz << 30) | 0x39000000u | (((uimm >> sz) & 0xFFFu) << 10) | ((uint32_t)rn << 5) | (uint32_t)rt;
}
// Memory access: [Xn, Wm, uxtw]
static inline uint32_t a64_ldr_uxtw(int sz, int rt, int rn, int rm) {
    return ((uint32_t)sz << 30) | 0x38604800u | ((uint32_t)rm << 16) | ((uint32_t)rn << 5) | (uint32_t)rt;
}
static inline uint32_t a64_str_uxtw(int sz, int rt, int rn, int rm) {
    return ((uint32_t)sz << 30) | 0x38204800u | ((uint32_t)rm << 16) | ((uint32_t)rn << 5) | (uint32_t)rt;
}
static inline uint32_t a64_ldrsb_uxtw(int rt, int rn, int rm) {
    return 0x38E04800u | ((uint32_t)rm << 16) | ((uint32_t)rn << 5) | (uint32_t)rt;
}
static inline uint32_t a64_ldrsh_uxtw(int rt, int rn, int rm) {
    return 0x78E04800u | ((uint32_t)rm << 16) | ((uint32_t)rn << 5) | (uint32_t)rt;
}
// FP/SIMD memory access: [Xn, #uimm]
static inline uint32_t a64_ldr_s(int rt, int rn, uint32_t uimm) { return 0xBD400000u | (((uimm >> 2) & 0xFFFu) << 10) | ((uint32_t)rn << 5) | (uint32_t)rt; }
static inline uint32_t a64_str_s(int rt, int rn, uint32_t uimm) { return 0xBD000000u | (((uimm >> 2) & 0xFFFu) << 10) | ((uint32_t)rn << 5) | (uint32_t)rt; }
static inline uint32_t a64_ldr_d(int rt, int rn, uint32_t uimm) { return 0xFD400000u | (((uimm >> 3) & 0xFFFu) << 10) | ((uint32_t)rn << 5) | (uint32_t)rt; }
static inline uint32_t a64_str_d(int rt, int rn, uint32_t uimm) { return 0xFD000000u | (((uimm >> 3) & 0xFFFu) << 10) | ((uint32_t)rn << 5) | (uint32_t)rt; }

// Exclusives / acquire-release / barriers / system
static inline uint32_t a64_ldxr(int sz, int acq, int rt, int rn) {
    return ((uint32_t)sz << 30) | 0x085F7C00u | ((uint32_t)acq << 15) | ((uint32_t)rn << 5) | (uint32_t)rt;
}
static inline uint32_t a64_stxr(int sz, int rel, int rs, int rt, int rn) {
    return ((uint32_t)sz << 30) | 0x08007C00u | ((uint32_t)rs << 16) | ((uint32_t)rel << 15) | ((uint32_t)rn << 5) | (uint32_t)rt;
}
static inline uint32_t a64_ldar(int sz, int rt, int rn) { return ((uint32_t)sz << 30) | 0x08DFFC00u | ((uint32_t)rn << 5) | (uint32_t)rt; }
static inline uint32_t a64_stlr(int sz, int rt, int rn) { return ((uint32_t)sz << 30) | 0x089FFC00u | ((uint32_t)rn << 5) | (uint32_t)rt; }
static inline uint32_t a64_mrs_nzcv(int rt) { return 0xD53B4200u | (uint32_t)rt; }
static inline uint32_t a64_msr_nzcv(int rt) { return 0xD51B4200u | (uint32_t)rt; }
static inline uint32_t a64_b(int32_t imm26) { return 0x14000000u | ((uint32_t)imm26 & 0x03FFFFFFu); }
static inline uint32_t a64_bcond(int cond, int32_t imm19) { return 0x54000000u | (((uint32_t)imm19 & 0x7FFFFu) << 5) | (uint32_t)cond; }
static inline uint32_t a64_cbz(int sf, int rt, int32_t imm19) { return ((uint32_t)sf << 31) | 0x34000000u | (((uint32_t)imm19 & 0x7FFFFu) << 5) | (uint32_t)rt; }
static inline uint32_t a64_cbnz(int sf, int rt, int32_t imm19) { return ((uint32_t)sf << 31) | 0x35000000u | (((uint32_t)imm19 & 0x7FFFFu) << 5) | (uint32_t)rt; }
static inline uint32_t a64_br(int rn)  { return 0xD61F0000u | ((uint32_t)rn << 5); }
static inline uint32_t a64_blr(int rn) { return 0xD63F0000u | ((uint32_t)rn << 5); }

// FP/SIMD lane & move helpers
static inline uint32_t a64_dup_s(int vd, int vn, int idx) { return 0x5E040400u | ((uint32_t)idx << 19) | ((uint32_t)vn << 5) | (uint32_t)vd; }
static inline uint32_t a64_dup_d(int vd, int vn, int idx) { return 0x5E080400u | ((uint32_t)idx << 20) | ((uint32_t)vn << 5) | (uint32_t)vd; }
static inline uint32_t a64_ins_s(int vd, int dst_idx, int vn, int src_idx) {
    return 0x6E040400u | ((uint32_t)dst_idx << 19) | ((uint32_t)src_idx << 13) | ((uint32_t)vn << 5) | (uint32_t)vd;
}
static inline uint32_t a64_ins_d(int vd, int dst_idx, int vn, int src_idx) {
    return 0x6E080400u | ((uint32_t)dst_idx << 20) | ((uint32_t)src_idx << 14) | ((uint32_t)vn << 5) | (uint32_t)vd;
}
static inline uint32_t a64_ins_w(int vd, int idx, int rn) { return 0x4E041C00u | ((uint32_t)idx << 19) | ((uint32_t)rn << 5) | (uint32_t)vd; }
static inline uint32_t a64_umov_w(int rd, int vn, int idx) { return 0x0E043C00u | ((uint32_t)idx << 19) | ((uint32_t)vn << 5) | (uint32_t)rd; }
static inline uint32_t a64_ins_x(int vd, int idx, int rn) { return 0x4E081C00u | ((uint32_t)idx << 20) | ((uint32_t)rn << 5) | (uint32_t)vd; }
static inline uint32_t a64_umov_x(int rd, int vn, int idx) { return 0x4E083C00u | ((uint32_t)idx << 20) | ((uint32_t)vn << 5) | (uint32_t)rd; }
static inline uint32_t a64_fmov_ws(int rd, int vn) { return 0x1E260000u | ((uint32_t)vn << 5) | (uint32_t)rd; }
static inline uint32_t a64_fmov_sw(int vd, int rn) { return 0x1E270000u | ((uint32_t)rn << 5) | (uint32_t)vd; }
static inline uint32_t a64_fmov_dx(int vd, int rn) { return 0x9E670000u | ((uint32_t)rn << 5) | (uint32_t)vd; }
static inline uint32_t a64_mov_v(int vd, int vn)   { return 0x4EA01C00u | ((uint32_t)vn << 16) | ((uint32_t)vn << 5) | (uint32_t)vd; } // ORR Vd.16B, Vn.16B, Vn.16B

// Always two instructions: the code's size must not depend on the base
static void emit_load_guest_pc(emit_t *e, int rd, uint32_t off) {
    uint32_t a = e->base + off;
    emit(e, a64_movz_w(rd, (uint16_t)a, 0));
    emit(e, a64_movk_w(rd, (uint16_t)(a >> 16), 1));
}

// Read ARM32 reg r (0..15) into dst (if r<15 and dst==r, no-op; if r==15, loads cur_off + pc_bias)
static int read_reg(emit_t *e, int r, int scratch, int pc_bias) {
    if (r < 15) return r;
    emit_load_guest_pc(e, scratch, e->cur_off + (uint32_t)pc_bias);
    return scratch;
}

enum { JUMP, CALL, RETURN };
static void emit_indirect_branch(emit_t *e, int reg_with_target, int kind) {
    int to = kind == RETURN ? 30 : REG_X17;
    emit(e, a64_add_uxtw(REG_X17, REG_MAP, reg_with_target) | 1u << 10);
    emit(e, a64_ldr_uimm(3, to, REG_X17, 0));
    emit(e, kind == RETURN ? 0xD65F03C0u : kind == CALL ? a64_blr(to) : a64_br(to));
}

// An instruction this does not know: mostly constants among the code, never run. brk says which when it is.
static void emit_fallback(emit_t *e, uint32_t raw_word) {
    e->n_fallback++;
    (void)raw_word;
    emit(e, 0xD4200000u | 0xA32u << 5);
}

// Load VFP s(sn) into scratch s(dst_v) (e.g. v16)
static void emit_load_s(emit_t *e, int dst_v, int sn) {
    emit(e, a64_dup_s(dst_v, sn >> 2, sn & 3));
}
// Store scratch s(src_v) into VFP s(dn) without clobbering sibling lanes
static void emit_store_s(emit_t *e, int dn, int src_v) {
    emit(e, a64_ins_s(dn >> 2, dn & 3, src_v, 0));
}
// Load VFP/NEON d(dn) into scratch d(dst_v)
static void emit_load_d(emit_t *e, int dst_v, int dn) {
    emit(e, a64_dup_d(dst_v, dn >> 1, dn & 1));
}
// Store scratch d(src_v) into VFP/NEON d(dn) without clobbering sibling half
static void emit_store_d(emit_t *e, int dn, int src_v) {
    emit(e, a64_ins_d(dn >> 1, dn & 1, src_v, 0));
}

// Compute ARM32 logical S-flag merge:
// Before the op, old NZCV is in x25 (with updated C in bit 29 if carry_updated).
// After an AArch64 op that sets N,Z in NZCV (e.g. ANDS/BICS/CMP wD,#0), combine N,Z with C,V from x25.
static void emit_merge_nz_with_cv_in_x25(emit_t *e) {
    emit(e, a64_mrs_nzcv(REG_X16));                 // x16 = {N, Z, 0, 0}
    // Keep bits [31:30] of x16 and bits [29:28] of x25:
    // bfm w25, w16, #0, #29 -> no, easier: and x16, x16, #0xC0000000; and x25, x25, #0x30000000; orr x16, x16, x25
    emit(e, a64_ubfm(0, REG_X16, REG_X16, 30, 31)); // w16 = NZ in bits 1:0
    emit(e, a64_bfm(0, REG_X25, REG_X16, 2, 1));    // insert w16[1:0] into w25[31:30] (immr=(32-30)=2, imms=1)
    emit(e, a64_msr_nzcv(REG_X25));
}

// Emit ARM32 barrel-shifted register operand into w_out (REG_X16).
// If want_carry != 0: x25 MUST already hold old NZCV; this updates x25[29] with shifter carry-out!
// Uses REG_X15, REG_X17, REG_X26 as temporaries. Does not clobber w0..w14 or NZCV (except via x25).
static void emit_shift_reg(emit_t *e, int rm, int shift_type, int is_reg_shift, int shift_imm_or_rs, int want_carry) {
    int pc_bias = is_reg_shift ? 12 : 8;
    int rm_reg = read_reg(e, rm, REG_X16, pc_bias);
    if (!is_reg_shift) {
        int sh = shift_imm_or_rs;
        if (shift_type == 0) { // LSL #sh
            if (sh == 0) {
                if (rm_reg != REG_X16) emit(e, a64_mov_w(REG_X16, rm_reg));
                return;
            }
            if (want_carry) {
                // carry = (rm >> (32 - sh)) & 1 -> insert into w25[29]
                emit(e, a64_ubfm(0, REG_X15, rm_reg, 32 - sh, 32 - sh));
                emit(e, a64_bfm(0, REG_X25, REG_X15, 3, 0)); // bit 29: immr=32-29=3, imms=0
            }
            emit(e, a64_ubfm(0, REG_X16, rm_reg, 32 - sh, 31 - sh));
        } else if (shift_type == 1) { // LSR #(sh==0 ? 32 : sh)
            if (sh == 0) {
                if (want_carry) {
                    emit(e, a64_ubfm(0, REG_X15, rm_reg, 31, 31));
                    emit(e, a64_bfm(0, REG_X25, REG_X15, 3, 0));
                }
                emit(e, a64_movz_w(REG_X16, 0, 0));
            } else {
                if (want_carry) {
                    emit(e, a64_ubfm(0, REG_X15, rm_reg, sh - 1, sh - 1));
                    emit(e, a64_bfm(0, REG_X25, REG_X15, 3, 0));
                }
                emit(e, a64_ubfm(0, REG_X16, rm_reg, sh, 31));
            }
        } else if (shift_type == 2) { // ASR #(sh==0 ? 32 : sh)
            if (sh == 0) {
                if (want_carry) {
                    emit(e, a64_ubfm(0, REG_X15, rm_reg, 31, 31));
                    emit(e, a64_bfm(0, REG_X25, REG_X15, 3, 0));
                }
                emit(e, a64_sbfm(0, REG_X16, rm_reg, 31, 31));
            } else {
                if (want_carry) {
                    emit(e, a64_ubfm(0, REG_X15, rm_reg, sh - 1, sh - 1));
                    emit(e, a64_bfm(0, REG_X25, REG_X15, 3, 0));
                }
                emit(e, a64_sbfm(0, REG_X16, rm_reg, sh, 31));
            }
        } else { // ROR #sh, or RRX if sh == 0
            if (sh == 0) { // RRX: (old_C << 31) | (rm >> 1); carry = rm[0]
                if (!want_carry) emit(e, a64_mrs_nzcv(REG_X25));
                emit(e, a64_ubfm(0, REG_X15, REG_X25, 29, 29)); // old C
                if (want_carry) {
                    emit(e, a64_bfm(0, REG_X25, rm_reg, 3, 0)); // new C = rm[0]
                }
                emit(e, a64_ubfm(0, REG_X16, rm_reg, 1, 31));
                emit(e, a64_bfm(0, REG_X16, REG_X15, 1, 0));    // insert old C at bit 31 (immr=1, imms=0)
            } else {
                if (want_carry) {
                    emit(e, a64_ubfm(0, REG_X15, rm_reg, sh - 1, sh - 1));
                    emit(e, a64_bfm(0, REG_X25, REG_X15, 3, 0));
                }
                emit(e, a64_extr(0, REG_X16, rm_reg, rm_reg, sh));
            }
        }
        return;
    }

    // Register-shifted register: shift amount is Rs[7:0] (may be >= 32! AArch64 shiftv masks mod 32!)
    // Preserve NZCV across our comparisons!
    int rs = shift_imm_or_rs;
    int saved_nzcv = want_carry;
    if (!saved_nzcv) emit(e, a64_mrs_nzcv(REG_X25));
    emit(e, a64_ubfm(0, REG_X15, rs, 0, 7)); // w15 = shift & 0xFF
    if (rm_reg != REG_X16) emit(e, a64_mov_w(REG_X16, rm_reg));

    // If shift == 0: result = rm, carry unchanged
    size_t br_zero = e->len; emit(e, 0); // cbz w15, done
    if (shift_type == 0) { // LSL Rs
        // if w15 < 32: carry = (w16 >> (32 - w15)) & 1; w16 <<= w15
        // if w15 == 32: carry = w16 & 1; w16 = 0
        // if w15 > 32: carry = 0; w16 = 0
        emit(e, a64_sub_imm(0, 1, REG_ZR, REG_X15, 32, 0)); // cmp w15, #32
        size_t br_ge32 = e->len; emit(e, 0); // b.hs ge32
        if (want_carry) {
            emit(e, a64_movz_w(REG_X17, 32, 0));
            emit(e, a64_sub_reg(0, 0, REG_X17, REG_X17, REG_X15, 0, 0));
            emit(e, a64_shiftv(0, 1, REG_X17, REG_X16, REG_X17)); // lsrv
            emit(e, a64_bfm(0, REG_X25, REG_X17, 3, 0));
        }
        emit(e, a64_shiftv(0, 0, REG_X16, REG_X16, REG_X15)); // lslv
        size_t br_done1 = e->len; emit(e, 0);
        e->code[br_ge32] = a64_bcond(2 /*hs*/, (int32_t)(e->len - br_ge32));
        if (want_carry) {
            // eq -> carry = w16[0], hi -> carry = 0
            emit(e, a64_csel(0, REG_X17, REG_X16, REG_ZR, 0 /*eq*/));
            emit(e, a64_bfm(0, REG_X25, REG_X17, 3, 0));
        }
        emit(e, a64_movz_w(REG_X16, 0, 0));
        e->code[br_done1] = a64_b((int32_t)(e->len - br_done1));
    } else if (shift_type == 1) { // LSR Rs
        emit(e, a64_sub_imm(0, 1, REG_ZR, REG_X15, 32, 0));
        size_t br_ge32 = e->len; emit(e, 0);
        if (want_carry) {
            emit(e, a64_sub_imm(0, 0, REG_X17, REG_X15, 1, 0));
            emit(e, a64_shiftv(0, 1, REG_X17, REG_X16, REG_X17));
            emit(e, a64_bfm(0, REG_X25, REG_X17, 3, 0));
        }
        emit(e, a64_shiftv(0, 1, REG_X16, REG_X16, REG_X15));
        size_t br_done1 = e->len; emit(e, 0);
        e->code[br_ge32] = a64_bcond(2 /*hs*/, (int32_t)(e->len - br_ge32));
        if (want_carry) {
            emit(e, a64_ubfm(0, REG_X17, REG_X16, 31, 31));
            emit(e, a64_csel(0, REG_X17, REG_X17, REG_ZR, 0 /*eq*/));
            emit(e, a64_bfm(0, REG_X25, REG_X17, 3, 0));
        }
        emit(e, a64_movz_w(REG_X16, 0, 0));
        e->code[br_done1] = a64_b((int32_t)(e->len - br_done1));
    } else if (shift_type == 2) { // ASR Rs
        emit(e, a64_sub_imm(0, 1, REG_ZR, REG_X15, 32, 0));
        size_t br_ge32 = e->len; emit(e, 0);
        if (want_carry) {
            emit(e, a64_sub_imm(0, 0, REG_X17, REG_X15, 1, 0));
            emit(e, a64_shiftv(0, 2, REG_X17, REG_X16, REG_X17));
            emit(e, a64_bfm(0, REG_X25, REG_X17, 3, 0));
        }
        emit(e, a64_shiftv(0, 2, REG_X16, REG_X16, REG_X15));
        size_t br_done1 = e->len; emit(e, 0);
        e->code[br_ge32] = a64_bcond(2 /*hs*/, (int32_t)(e->len - br_ge32));
        if (want_carry) {
            emit(e, a64_ubfm(0, REG_X17, REG_X16, 31, 31));
            emit(e, a64_bfm(0, REG_X25, REG_X17, 3, 0));
        }
        emit(e, a64_sbfm(0, REG_X16, REG_X16, 31, 31));
        e->code[br_done1] = a64_b((int32_t)(e->len - br_done1));
    } else { // ROR Rs (Rs > 0: AArch64 rorv masks mod 32, exact for result; carry = result[31]!)
        emit(e, a64_shiftv(0, 3, REG_X16, REG_X16, REG_X15));
        if (want_carry) {
            emit(e, a64_ubfm(0, REG_X17, REG_X16, 31, 31));
            emit(e, a64_bfm(0, REG_X25, REG_X17, 3, 0));
        }
    }
    e->code[br_zero] = a64_cbz(0, REG_X15, (int32_t)(e->len - br_zero));
    if (!saved_nzcv) emit(e, a64_msr_nzcv(REG_X25));
}

// ---- VFP / NEON helpers ----
static uint32_t vfp_expand_imm32(uint32_t imm8) {
    uint32_t s = (imm8 >> 7) & 1;
    uint32_t b = (imm8 >> 6) & 1;
    uint32_t exp = ((b ^ 1) << 7) | (b ? 0x7Cu : 0u) | ((imm8 >> 4) & 3);
    uint32_t frac = (imm8 & 0xFu) << 19;
    return (s << 31) | (exp << 23) | frac;
}
static uint64_t vfp_expand_imm64(uint32_t imm8) {
    uint64_t s = (imm8 >> 7) & 1;
    uint64_t b = (imm8 >> 6) & 1;
    uint64_t exp = ((b ^ 1) << 10) | (b ? 0x3FCull : 0ull) | ((imm8 >> 4) & 3);
    uint64_t frac = (uint64_t)(imm8 & 0xFu) << 48;
    return (s << 63) | (exp << 52) | frac;
}

static uint64_t neon_expand_imm64(uint32_t cmode, uint32_t op, uint32_t imm8) {
    uint64_t a = imm8;
    switch (cmode >> 1) {
    case 0: return a | (a << 32);
    case 1: return (a << 8) | (a << 40);
    case 2: return (a << 16) | (a << 48);
    case 3: return (a << 24) | (a << 56);
    case 4: return a | (a << 16) | (a << 32) | (a << 48);
    case 5: return (a << 8) | (a << 24) | (a << 40) | (a << 56);
    case 6: {
        uint64_t v = (cmode & 1) ? ((a << 16) | 0xFFFFu) : ((a << 8) | 0xFFu);
        return v | (v << 32);
    }
    case 7:
        if ((cmode & 1) == 0 && op == 0) {
            return a * 0x0101010101010101ull;
        } else if ((cmode & 1) == 0 && op == 1) {
            uint64_t r = 0;
            for (int i = 0; i < 8; i++) if (imm8 & (1u << i)) r |= 0xFFull << (i * 8);
            return r;
        } else if ((cmode & 1) == 1 && op == 0) {
            uint64_t f = vfp_expand_imm32(imm8);
            return f | (f << 32);
        }
        return 0;
    }
    return 0;
}

// Emit loading a 64-bit constant into X_rd
static void emit_mov_imm64(emit_t *e, int rd, uint64_t imm) {
    emit(e, 0xD2800000u | ((uint32_t)(imm & 0xFFFFu) << 5) | (uint32_t)rd);
    for (int hw = 1; hw < 4; hw++) {
        uint16_t part = (uint16_t)((imm >> (hw * 16)) & 0xFFFFu);
        if (part) emit(e, 0xF2800000u | ((uint32_t)hw << 21) | ((uint32_t)part << 5) | (uint32_t)rd);
    }
}

// ---- Translate VFP (coproc 10/11) ----
static int translate_vfp(emit_t *e, uint32_t w) {
    uint32_t coproc = (w >> 8) & 0xFu;
    int dp = (coproc == 11);
    uint32_t op1_27_25 = (w >> 25) & 7u;

    // 1. VFP Load/Store (VLDR/VSTR/VLDM/VSTM/VPUSH/VPOP) & 64-bit transfer (VMOV two core <-> d or 2s)
    if (op1_27_25 == 6) {
        uint32_t P = (w >> 24) & 1, U = (w >> 23) & 1, D = (w >> 22) & 1, W = (w >> 21) & 1, L = (w >> 20) & 1;
        int rn = (int)((w >> 16) & 0xF);
        int vd4 = (int)((w >> 12) & 0xF);
        uint32_t imm8 = w & 0xFFu;
        // 64-bit transfer between ARM core and VFP: P=0, U=0, D=1, W=0 (0xEC4..... / 0xEC5.....)
        if (P == 0 && U == 0 && D == 1 && W == 0) {
            int rt = (int)((w >> 12) & 0xF);
            int rt2 = (int)((w >> 16) & 0xF);
            int vm = (int)(w & 0xF);
            int M = (int)((w >> 5) & 1);
            int op = (int)((w >> 4) & 1);
            if (!dp && op == 1) { // VMOV Rt, Rt2, Sm, Sm+1 (or reverse)
                int sm = (vm << 1) | M;
                if (L) { // to core
                    emit(e, a64_umov_w(rt, sm >> 2, sm & 3));
                    emit(e, a64_umov_w(rt2, (sm + 1) >> 2, (sm + 1) & 3));
                } else { // from core
                    emit(e, a64_ins_w(sm >> 2, sm & 3, rt));
                    emit(e, a64_ins_w((sm + 1) >> 2, (sm + 1) & 3, rt2));
                }
                return 1;
            } else if (dp && op == 1) { // VMOV Rt, Rt2, Dm (or reverse)
                int dm = (M << 4) | vm;
                if (L) { // to core: Rt = low32, Rt2 = high32
                    emit(e, a64_umov_x(REG_X15, dm >> 1, dm & 1));
                    emit(e, a64_mov_w(rt, REG_X15));
                    emit(e, a64_ubfm(1, rt2, REG_X15, 32, 63));
                } else { // from core
                    emit(e, a64_mov_w(REG_X15, rt));
                    emit(e, a64_bfm(1, REG_X15, rt2, 32, 31)); // insert w_rt2 into x15[63:32]
                    emit(e, a64_ins_x(dm >> 1, dm & 1, REG_X15));
                }
                return 1;
            }
            return 0;
        }
        // VLDR / VSTR: P=1, W=0
        if (P == 1 && W == 0) {
            uint32_t off = imm8 * 4;
            int rn_reg = read_reg(e, rn, REG_X15, 8);
            if (U) emit(e, a64_add_imm(0, 0, REG_X15, rn_reg, off, 0));
            else   emit(e, a64_sub_imm(0, 0, REG_X15, rn_reg, off, 0));
            emit(e, a64_add_uxtw(REG_X15, REG_BASE, REG_X15));
            if (!dp) {
                int sd = (vd4 << 1) | (int)D;
                if (L) { emit(e, a64_ldr_s(16, REG_X15, 0)); emit_store_s(e, sd, 16); }
                else   { emit_load_s(e, 16, sd); emit(e, a64_str_s(16, REG_X15, 0)); }
            } else {
                int dd = ((int)D << 4) | vd4;
                if (L) { emit(e, a64_ldr_d(16, REG_X15, 0)); emit_store_d(e, dd, 16); }
                else   { emit_load_d(e, 16, dd); emit(e, a64_str_d(16, REG_X15, 0)); }
            }
            return 1;
        }
        // VLDM / VSTM / VPUSH / VPOP: (P=0,U=1 -> IA; P=1,U=0,W=1 -> DB)
        if ((P == 0 && U == 1) || (P == 1 && U == 0 && W == 1)) {
            uint32_t bytes = imm8 * 4;
            int count = dp ? (int)(imm8 / 2) : (int)imm8;
            int start = dp ? (((int)D << 4) | vd4) : ((vd4 << 1) | (int)D);
            if ((dp && (imm8 & 1)) || count == 0 || start + count > 32) return 0;
            if (P == 1 && U == 0) { // DB (VPUSH / VSTMDB / VLDMDB)
                emit(e, a64_sub_imm(0, 0, REG_X15, rn, bytes, 0));
                if (W) emit(e, a64_mov_w(rn, REG_X15));
            } else { // IA (VPOP / VLDMIA / VSTMIA)
                emit(e, a64_mov_w(REG_X15, rn));
                if (W) emit(e, a64_add_imm(0, 0, rn, rn, bytes, 0));
            }
            emit(e, a64_add_uxtw(REG_X15, REG_BASE, REG_X15));
            for (int k = 0; k < count; k++) {
                if (!dp) {
                    if (L) { emit(e, a64_ldr_s(16, REG_X15, (uint32_t)k * 4)); emit_store_s(e, start + k, 16); }
                    else   { emit_load_s(e, 16, start + k); emit(e, a64_str_s(16, REG_X15, (uint32_t)k * 4)); }
                } else {
                    if (L) { emit(e, a64_ldr_d(16, REG_X15, (uint32_t)k * 8)); emit_store_d(e, start + k, 16); }
                    else   { emit_load_d(e, 16, start + k); emit(e, a64_str_d(16, REG_X15, (uint32_t)k * 8)); }
                }
            }
            return 1;
        }
        return 0;
    }

    // 2. VFP Data Processing (op1_27_25 == 7, bit 4 == 0)
    if (op1_27_25 == 7 && ((w >> 4) & 1) == 0) {
        uint32_t opc1 = (w >> 20) & 0xFu;
        uint32_t opc2 = (w >> 16) & 0xFu;
        uint32_t opc3 = (w >> 6) & 3u;
        int D = (int)((w >> 22) & 1), N = (int)((w >> 7) & 1), M = (int)((w >> 5) & 1);
        int vd4 = (int)((w >> 12) & 0xF), vn4 = (int)((w >> 16) & 0xF), vm4 = (int)(w & 0xF);
        int vd = dp ? ((D << 4) | vd4) : ((vd4 << 1) | D);
        int vn = dp ? ((N << 4) | vn4) : ((vn4 << 1) | N);
        int vm = dp ? ((M << 4) | vm4) : ((vm4 << 1) | M);
        uint32_t ftype = dp ? (1u << 22) : 0u;
        uint32_t op1_nb = opc1 & 0xBu; // opc1 without bit 2 (D)

        // Binary arithmetic: VMLA/VMLS/VNMLS/VNMLA/VMUL/VNMUL/VADD/VSUB/VDIV/VFMA/VFMS/VFNMA/VFNMS
        if (op1_nb == 0 || op1_nb == 1 || op1_nb == 2 || op1_nb == 3 || op1_nb == 8 || op1_nb == 9 || op1_nb == 10) {
            if (dp) { emit_load_d(e, 16, vn); emit_load_d(e, 17, vm); }
            else    { emit_load_s(e, 16, vn); emit_load_s(e, 17, vm); }
            if (op1_nb == 3 && (opc3 & 1) == 0) { // VADD
                emit(e, 0x1E202800u | ftype | (17u << 16) | (16u << 5) | 18u);
            } else if (op1_nb == 3 && (opc3 & 1) == 1) { // VSUB
                emit(e, 0x1E203800u | ftype | (17u << 16) | (16u << 5) | 18u);
            } else if (op1_nb == 2 && (opc3 & 1) == 0) { // VMUL
                emit(e, 0x1E200800u | ftype | (17u << 16) | (16u << 5) | 18u);
            } else if (op1_nb == 2 && (opc3 & 1) == 1) { // VNMUL: -(Vn*Vm)
                emit(e, 0x1E208800u | ftype | (17u << 16) | (16u << 5) | 18u); // FNMUL
            } else if (op1_nb == 8 && (opc3 & 1) == 0) { // VDIV
                emit(e, 0x1E201800u | ftype | (17u << 16) | (16u << 5) | 18u);
            } else if (op1_nb == 0 || op1_nb == 1) { // VMLA/VMLS/VNMLS/VNMLA (unfused!)
                if (dp) emit_load_d(e, 18, vd); else emit_load_s(e, 18, vd);
                emit(e, 0x1E200800u | ftype | (17u << 16) | (16u << 5) | 19u); // v19 = vn * vm
                if (op1_nb == 0 && (opc3 & 1) == 0)      // VMLA: vd + (vn*vm)
                    emit(e, 0x1E202800u | ftype | (19u << 16) | (18u << 5) | 18u);
                else if (op1_nb == 0 && (opc3 & 1) == 1) // VMLS: vd - (vn*vm)
                    emit(e, 0x1E203800u | ftype | (19u << 16) | (18u << 5) | 18u);
                else if (op1_nb == 1 && (opc3 & 1) == 0) // VNMLS: -vd + (vn*vm) = (vn*vm) - vd
                    emit(e, 0x1E203800u | ftype | (18u << 16) | (19u << 5) | 18u);
                else { // VNMLA: -(vd + vn*vm)
                    emit(e, 0x1E202800u | ftype | (19u << 16) | (18u << 5) | 18u);
                    emit(e, 0x1E214000u | ftype | (18u << 5) | 18u); // FNEG
                }
            } else if (op1_nb == 10 || op1_nb == 9) { // VFMA/VFMS/VFNMA/VFNMS
                if (dp) emit_load_d(e, 18, vd); else emit_load_s(e, 18, vd);
                // FMADD=0x1F000000, FMSUB=0x1F008000, FNMADD=0x1F200000, FNMSUB=0x1F208000 (type in bits 23:22)
                uint32_t base;
                if (op1_nb == 10 && (opc3 & 1) == 0)      base = 0x1F000000u; // FMADD: va + vn*vm
                else if (op1_nb == 10 && (opc3 & 1) == 1) base = 0x1F008000u; // FMSUB: va - vn*vm
                else if (op1_nb == 9 && (opc3 & 1) == 1)  base = 0x1F200000u; // FNMADD: -va - vn*vm (VFNMA)
                else                                      base = 0x1F208000u; // FNMSUB: -va + vn*vm (VFNMS)
                emit(e, base | ftype | (17u << 16) | (18u << 10) | (16u << 5) | 18u);
            } else return 0;
            if (dp) emit_store_d(e, vd, 18); else emit_store_s(e, vd, 18);
            return 1;
        }

        // VMOV immediate: op1_nb == 11, (opc3 & 1) == 0
        if (op1_nb == 11 && (opc3 & 1) == 0) {
            uint32_t imm8 = ((w >> 12) & 0xF0u) | (w & 0xFu);
            if (!dp) {
                emit_mov_imm32(e, REG_X15, vfp_expand_imm32(imm8));
                emit(e, a64_ins_w(vd >> 2, vd & 3, REG_X15));
            } else {
                emit_mov_imm64(e, REG_X15, vfp_expand_imm64(imm8));
                emit(e, a64_ins_x(vd >> 1, vd & 1, REG_X15));
            }
            return 1;
        }

        // Other VFP data processing: op1_nb == 11, (opc3 & 1) == 1
        if (op1_nb == 11 && (opc3 & 1) == 1) {
            if (opc2 == 0 && opc3 == 1) { // VMOV reg
                if (dp) emit(e, a64_ins_d(vd >> 1, vd & 1, vm >> 1, vm & 1));
                else    emit(e, a64_ins_s(vd >> 2, vd & 3, vm >> 2, vm & 3));
                return 1;
            }
            if (opc2 == 0 && opc3 == 3) { // VABS
                if (dp) emit_load_d(e, 16, vm); else emit_load_s(e, 16, vm);
                emit(e, 0x1E20C000u | ftype | (16u << 5) | 16u);
                if (dp) emit_store_d(e, vd, 16); else emit_store_s(e, vd, 16);
                return 1;
            }
            if (opc2 == 1 && opc3 == 1) { // VNEG
                if (dp) emit_load_d(e, 16, vm); else emit_load_s(e, 16, vm);
                emit(e, 0x1E214000u | ftype | (16u << 5) | 16u);
                if (dp) emit_store_d(e, vd, 16); else emit_store_s(e, vd, 16);
                return 1;
            }
            if (opc2 == 1 && opc3 == 3) { // VSQRT
                if (dp) emit_load_d(e, 16, vm); else emit_load_s(e, 16, vm);
                emit(e, 0x1E21C000u | ftype | (16u << 5) | 16u);
                if (dp) emit_store_d(e, vd, 16); else emit_store_s(e, vd, 16);
                return 1;
            }
            if (opc2 == 4 || opc2 == 5) { // VCMP / VCMPE (with Vm or #0.0)
                int with_zero = (opc2 == 5);
                if (dp) { emit_load_d(e, 16, vd); if (!with_zero) emit_load_d(e, 17, vm); }
                else    { emit_load_s(e, 16, vd); if (!with_zero) emit_load_s(e, 17, vm); }
                emit(e, a64_mrs_nzcv(REG_X25)); // preserve integer CPSR.NZCV!
                if (with_zero) emit(e, 0x1E202008u | ftype | (16u << 5)); // FCMP v16, #0.0
                else           emit(e, 0x1E202000u | ftype | (17u << 16) | (16u << 5)); // FCMP v16, v17
                emit(e, a64_mrs_nzcv(REG_X16));
                emit(e, a64_mov_w(REG_FPNZCV, REG_X16));
                emit(e, a64_msr_nzcv(REG_X25));
                return 1;
            }
            if (opc2 == 7 && opc3 == 3) { // VCVT f64<->f32
                if (dp) { // f64 -> f32: source is Dm, dest is Sd (vd4<<1 | D)
                    int sd = (vd4 << 1) | D;
                    emit_load_d(e, 16, vm);
                    emit(e, 0x1E624000u | (16u << 5) | 16u); // FCVT S16, D16
                    emit_store_s(e, sd, 16);
                } else { // f32 -> f64: source is Sm, dest is Dd (D<<4 | vd4)
                    int dd = (D << 4) | vd4;
                    emit_load_s(e, 16, vm);
                    emit(e, 0x1E22C000u | (16u << 5) | 16u); // FCVT D16, S16
                    emit_store_d(e, dd, 16);
                }
                return 1;
            }
            if (opc2 == 8) { // VCVT int -> float: opc3 bit 1 = signed (1) vs unsigned (0), src is ALWAYS Sm!
                int sm = (vm4 << 1) | M;
                int is_signed = (opc3 >> 1) & 1;
                emit(e, a64_umov_w(REG_X15, sm >> 2, sm & 3));
                // SCVTF: 0x1E220000 | ftype, UCVTF: 0x1E230000 | ftype
                emit(e, (is_signed ? 0x1E220000u : 0x1E230000u) | ftype | ((uint32_t)REG_X15 << 5) | 16u);
                if (dp) emit_store_d(e, vd, 16); else emit_store_s(e, vd, 16);
                return 1;
            }
            if (opc2 == 12 || opc2 == 13) { // VCVT float -> int (opc2=12 u32, opc2=13 s32), dst is ALWAYS Sd!
                int sd = (vd4 << 1) | D;
                int is_signed = (opc2 == 13);
                int to_zero = (opc3 >> 1) & 1; // 1 = RZ (CVTZ), 0 = FPSCR rounding (use nearest RN)
                if (dp) emit_load_d(e, 16, vm); else emit_load_s(e, 16, vm);
                uint32_t op = to_zero ? (is_signed ? 0x1E380000u : 0x1E390000u) : (is_signed ? 0x1E200000u : 0x1E210000u);
                emit(e, op | ftype | (16u << 5) | (uint32_t)REG_X15);
                emit(e, a64_ins_w(sd >> 2, sd & 3, REG_X15));
                return 1;
            }
            if (opc2 == 6 && (opc3 == 1 || opc3 == 3)) { // VRINTZ (opc3=3) / VRINTR (opc3=1)
                if (dp) emit_load_d(e, 16, vm); else emit_load_s(e, 16, vm);
                uint32_t rop = (opc3 == 3) ? 0x1E25C000u : 0x1E274000u; // FRINTZ / FRINTI
                emit(e, rop | ftype | (16u << 5) | 16u);
                if (dp) emit_store_d(e, vd, 16); else emit_store_s(e, vd, 16);
                return 1;
            }
            if (opc2 == 7 && opc3 == 1) { // VRINTX
                if (dp) emit_load_d(e, 16, vm); else emit_load_s(e, 16, vm);
                emit(e, 0x1E274000u | ftype | (16u << 5) | 16u);
                if (dp) emit_store_d(e, vd, 16); else emit_store_s(e, vd, 16);
                return 1;
            }
        }
        return 0;
    }

    // 3. VFP 32-bit transfer between ARM core and VFP (op1_27_25 == 7, bit 4 == 1)
    if (op1_27_25 == 7 && ((w >> 4) & 1) == 1) {
        uint32_t opc1 = (w >> 21) & 7u;
        uint32_t L = (w >> 20) & 1u;
        int vn4 = (int)((w >> 16) & 0xF);
        int rt = (int)((w >> 12) & 0xF);
        int N = (int)((w >> 7) & 1);
        uint32_t opc2 = (w >> 5) & 3u;

        // VMRS / VMSR: coproc=10, opc1=7, vn4=1 (FPSCR)
        if (!dp && opc1 == 7 && vn4 == 1 && N == 0 && opc2 == 0) {
            if (L) { // VMRS
                if (rt == 15) { // VMRS APSR_nzcv, FPSCR
                    emit(e, a64_msr_nzcv(REG_FPNZCV));
                } else {
                    emit(e, a64_mov_w(rt, REG_FPSCR));
                    emit(e, a64_ubfm(0, REG_X15, REG_FPNZCV, 28, 31));
                    emit(e, a64_bfm(0, rt, REG_X15, 4, 3)); // insert bits 3:0 into rt[31:28]
                }
            } else { // VMSR FPSCR, Rt
                emit(e, a64_mov_w(REG_FPSCR, rt));
                emit(e, a64_ubfm(0, REG_X15, rt, 28, 31));
                emit(e, a64_ubfm(0, REG_X15, REG_X15, 4, 3)); // shift left 28
                emit(e, a64_mov_w(REG_FPNZCV, REG_X15));
            }
            return 1;
        }
        // VMOV Rt <-> Sn: coproc=10, opc1=0, opc2=0
        if (!dp && opc1 == 0 && opc2 == 0) {
            int sn = (vn4 << 1) | N;
            if (L) emit(e, a64_umov_w(rt, sn >> 2, sn & 3));
            else   emit(e, a64_ins_w(sn >> 2, sn & 3, rt));
            return 1;
        }
        // VMOV Rt <-> Dn[lane] (32-bit scalar, coproc=11, (opc1 & 4)==0, opc2==0)
        if (dp && (opc1 & 4) == 0 && (opc1 & 2) == 0 && opc2 == 0) {
            int dn = (N << 4) | vn4;
            int lane = (int)(opc1 & 1);
            int q = dn >> 1, slane = (dn & 1) * 2 + lane;
            if (L) emit(e, a64_umov_w(rt, q, slane));
            else   emit(e, a64_ins_w(q, slane, rt));
            return 1;
        }
        // VDUP.32/16/8 Dd/Qd, Rt: cond 1110 1 B Q 0 Vd Rt 1011 D 0 E 1 0000
        // (coproc=11, L=0, opc1={1,B,Q}, opc2={0,E})
        if (dp && L == 0 && (opc1 & 4) == 4 && (opc2 & 2) == 0) {
            int B = (int)((opc1 >> 1) & 1);
            int Q = (int)(opc1 & 1);
            int E = (int)(opc2 & 1);
            int dn = (N << 4) | vn4;
            uint32_t imm5;
            if (B == 0 && E == 0) imm5 = 4;      // .32
            else if (B == 0 && E == 1) imm5 = 2; // .16
            else if (B == 1 && E == 0) imm5 = 1; // .8
            else return 0;
            if (Q) {
                emit(e, 0x4E000C00u | (imm5 << 16) | ((uint32_t)rt << 5) | (uint32_t)(dn >> 1));
            } else {
                emit(e, 0x0E000C00u | (imm5 << 16) | ((uint32_t)rt << 5) | 16u);
                emit_store_d(e, dn, 16);
            }
            return 1;
        }
        // VMOV between a core register and a byte or halfword lane. Bit 23 selects
        // unsigned extraction only in the lane-to-core direction (otherwise VDUP).
        if (dp && (L || !(opc1 & 4))) {
            int dn = (N << 4) | vn4;
            uint32_t q = (uint32_t)dn >> 1, imm5;
            if (opc1 & 2) {
                uint32_t lane = (dn & 1) * 8 + ((opc1 & 1) << 2) + opc2;
                imm5 = (lane << 1) | 1u;
            } else if (opc2 & 1) {
                uint32_t lane = (dn & 1) * 4 + ((opc1 & 1) << 1) + (opc2 >> 1);
                imm5 = (lane << 2) | 2u;
            } else return 0;
            if (L) emit(e, ((opc1 & 4) ? 0x0E003C00u : 0x0E002C00u) | (imm5 << 16) | (q << 5) | (uint32_t)rt);
            else   emit(e, 0x4E001C00u | (imm5 << 16) | ((uint32_t)rt << 5) | q); // INS
            return 1;
        }
    }
    return 0;
}

// ---- Translate unconditional VFPv8 (0xFE..) and NEON (0xF2.., 0xF3.., 0xF4..) ----
static int translate_uncond_simd(emit_t *e, uint32_t w) {
    // 1. ARMv8-A unconditional VFP: VSEL, VMAXNM, VMINNM, VRINTA/N/P/M, VCVTA/N/P/M (0xFE......)
    if ((w >> 24) == 0xFEu && ((w >> 8) & 0xEu) == 0xAu && ((w >> 4) & 1) == 0) {
        int dp = ((w >> 8) & 1);
        int D = (int)((w >> 22) & 1), N = (int)((w >> 7) & 1), M = (int)((w >> 5) & 1);
        int vd4 = (int)((w >> 12) & 0xF), vn4 = (int)((w >> 16) & 0xF), vm4 = (int)(w & 0xF);
        int vd = dp ? ((D << 4) | vd4) : ((vd4 << 1) | D);
        int vn = dp ? ((N << 4) | vn4) : ((vn4 << 1) | N);
        int vm = dp ? ((M << 4) | vm4) : ((vm4 << 1) | M);
        uint32_t ftype = dp ? (1u << 22) : 0u;
        uint32_t op1 = (w >> 20) & 0xFu;
        // VSEL: 1111 1110 0 D cc vn vd 101 sz N 0 M 0 vm
        if ((op1 & 8) == 0) {
            static const int cc_map[4] = { 0 /*eq*/, 6 /*vs*/, 10 /*ge*/, 12 /*gt*/ };
            int cond = cc_map[op1 & 3];
            if (dp) { emit_load_d(e, 16, vn); emit_load_d(e, 17, vm); }
            else    { emit_load_s(e, 16, vn); emit_load_s(e, 17, vm); }
            emit(e, 0x1E200C00u | ftype | (17u << 16) | ((uint32_t)cond << 12) | (16u << 5) | 18u); // FCSEL
            if (dp) emit_store_d(e, vd, 18); else emit_store_s(e, vd, 18);
            return 1;
        }
        // VMAXNM / VMINNM: op1 == 8 or 12, bit6 == 0 (max) / 1 (min)
        if ((op1 & 0xBu) == 8) {
            int is_min = (int)((w >> 6) & 1);
            if (dp) { emit_load_d(e, 16, vn); emit_load_d(e, 17, vm); }
            else    { emit_load_s(e, 16, vn); emit_load_s(e, 17, vm); }
            emit(e, (is_min ? 0x1E207800u : 0x1E206800u) | ftype | (17u << 16) | (16u << 5) | 18u);
            if (dp) emit_store_d(e, vd, 18); else emit_store_s(e, vd, 18);
            return 1;
        }
        // VRINTA/N/P/M: op1_nb == 11, vn4 in 8..11, bit6 == 1
        if ((op1 & 0xBu) == 11 && vn4 >= 8 && vn4 <= 11 && ((w >> 6) & 1) == 1) {
            static const uint32_t rm_op[4] = { 0x1E264000u /*A*/, 0x1E244000u /*N*/, 0x1E24C000u /*P*/, 0x1E254000u /*M*/ };
            if (dp) emit_load_d(e, 16, vm); else emit_load_s(e, 16, vm);
            emit(e, rm_op[vn4 - 8] | ftype | (16u << 5) | 16u);
            if (dp) emit_store_d(e, vd, 16); else emit_store_s(e, vd, 16);
            return 1;
        }
        // VCVTA/N/P/M (float -> s32/u32): op1_nb == 11, vn4 in 12..15, bit6 == 1
        if ((op1 & 0xBu) == 11 && vn4 >= 12 && vn4 <= 15 && ((w >> 6) & 1) == 1) {
            int sd = (vd4 << 1) | D;
            int is_signed = (int)((w >> 7) & 1); // N bit = op (1=s32, 0=u32)
            static const uint32_t cvt_s[4] = { 0x1E240000u /*A*/, 0x1E200000u /*N*/, 0x1E280000u /*P*/, 0x1E300000u /*M*/ };
            if (dp) emit_load_d(e, 16, vm); else emit_load_s(e, 16, vm);
            uint32_t op = cvt_s[vn4 - 12] | (is_signed ? 0u : 0x00010000u);
            emit(e, op | ftype | (16u << 5) | (uint32_t)REG_X15);
            emit(e, a64_ins_w(sd >> 2, sd & 3, REG_X15));
            return 1;
        }
        return 0;
    }

    // 2. NEON Element/Structure Load/Store (0xF4000000 .. 0xF4FFFFFF): VLD1/VST1/VLD2/VST2/VLD3/VST3/VLD4/VST4
    if ((w & 0xFF100000u) == 0xF4000000u) {
        int L = (int)((w >> 21) & 1);
        int bit23 = (int)((w >> 23) & 1);
        int D = (int)((w >> 22) & 1);
        int rn = (int)((w >> 16) & 0xF);
        int vd = (D << 4) | (int)((w >> 12) & 0xF);
        int rm = (int)(w & 0xF);
        if (bit23 == 0) { // Multiple structures (VLD1/VST1/VLD2/VST2/VLD3/VST3/VLD4/VST4)
            uint32_t type = (w >> 8) & 0xFu;
            uint32_t size = (w >> 6) & 3u;
            // VLD1/VST1 multiple: type = 7 (1 reg), 10 (2 regs), 6 (3 regs), 2 (4 regs)
            int nregs = 0;
            if (type == 7) nregs = 1;
            else if (type == 10) nregs = 2;
            else if (type == 6) nregs = 3;
            else if (type == 2) nregs = 4;
            if (nregs > 0) {
                emit(e, a64_add_uxtw(REG_X15, REG_BASE, rn));
                for (int k = 0; k < nregs; k++) {
                    if (L) { emit(e, a64_ldr_d(16, REG_X15, (uint32_t)k * 8)); emit_store_d(e, (vd + k) & 31, 16); }
                    else   { emit_load_d(e, 16, (vd + k) & 31); emit(e, a64_str_d(16, REG_X15, (uint32_t)k * 8)); }
                }
                if (rm == 13) emit(e, a64_add_imm(0, 0, rn, rn, (uint32_t)(nregs * 8), 0));
                else if (rm != 15) emit(e, a64_add_reg(0, 0, rn, rn, rm, 0, 0));
                return 1;
            }
            // VLD2/VST2 (type=8: 2 regs inc=1; type=9: 2 regs inc=2; type=3: 4 regs)
            if (type == 8 || type == 9 || type == 3) {
                int inc = (type == 9) ? 2 : 1;
                int n = (type == 3) ? 4 : 2;
                if (size > 2) return 0;
                emit(e, a64_add_uxtw(REG_X15, REG_BASE, rn));
                if (n == 2) {
                    // Load/store 2 D regs via AArch64 LD2/ST2 {v16, v17}.8B/4H/2S, [x15]
                    if (L) {
                        emit(e, 0x0C408000u | (size << 10) | ((uint32_t)REG_X15 << 5) | 16u); // LD2 {v16,v17}
                        emit_store_d(e, vd, 16);
                        emit_store_d(e, (vd + inc) & 31, 17);
                    } else {
                        emit_load_d(e, 16, vd);
                        emit_load_d(e, 17, (vd + inc) & 31);
                        emit(e, 0x0C008000u | (size << 10) | ((uint32_t)REG_X15 << 5) | 16u); // ST2 {v16,v17}
                    }
                } else { // n == 4: two 128-bit LD2/ST2 or two pairs
                    if (L) {
                        emit(e, 0x4C408000u | (size << 10) | ((uint32_t)REG_X15 << 5) | 16u); // LD2 {v16.16B,v17.16B}
                        emit_store_d(e, vd, 16);
                        emit(e, a64_dup_d(18, 16, 1)); emit_store_d(e, (vd + 1) & 31, 18);
                        emit_store_d(e, (vd + 2) & 31, 17);
                        emit(e, a64_dup_d(18, 17, 1)); emit_store_d(e, (vd + 3) & 31, 18);
                    } else {
                        emit_load_d(e, 16, vd); emit_load_d(e, 18, (vd + 1) & 31); emit(e, a64_ins_d(16, 1, 18, 0));
                        emit_load_d(e, 17, (vd + 2) & 31); emit_load_d(e, 18, (vd + 3) & 31); emit(e, a64_ins_d(17, 1, 18, 0));
                        emit(e, 0x4C008000u | (size << 10) | ((uint32_t)REG_X15 << 5) | 16u);
                    }
                }
                if (rm == 13) emit(e, a64_add_imm(0, 0, rn, rn, (uint32_t)(n * 8), 0));
                else if (rm != 15) emit(e, a64_add_reg(0, 0, rn, rn, rm, 0, 0));
                return 1;
            }
            // VLD3/VST3 (type 4/5) and VLD4/VST4 (type 0/1).
            if ((type & ~5u) == 0 && size <= 2) {
                int inc = 1 + (type & 1), count = type & 4 ? 3 : 4;
                uint32_t op = count == 3 ? 0x0C004000u : 0x0C000000u;
                if (vd + (count - 1) * inc >= 32) return 0;
                emit(e, a64_add_uxtw(REG_X15, REG_BASE, rn));
                if (!L) for (int k = 0; k < count; k++) emit_load_d(e, 16 + k, vd + k * inc);
                emit(e, op | ((uint32_t)L << 22) | (size << 10) | ((uint32_t)REG_X15 << 5) | 16u);
                if (L) for (int k = 0; k < count; k++) emit_store_d(e, vd + k * inc, 16 + k);
                if (rm == 13) emit(e, a64_add_imm(0, 0, rn, rn, 8 * count, 0));
                else if (rm != 15) emit(e, a64_add_reg(0, 0, rn, rn, rm, 0, 0));
                return 1;
            }
            return 0;
        } else { // Single element load/store/replicate (bit23 == 1)
            uint32_t op8_11 = (w >> 8) & 0xFu;
            if (L == 1 && op8_11 == 0xCu) { // VLD1 (single element to all lanes)
                uint32_t size = (w >> 6) & 3u;
                int T = (int)((w >> 5) & 1); // 0=1 D reg, 1=2 D regs
                if (size > 2) return 0;
                emit(e, a64_add_uxtw(REG_X15, REG_BASE, rn));
                emit(e, 0x0D40C000u | (size << 10) | ((uint32_t)REG_X15 << 5) | 16u); // LD1R {v16.8B/4H/2S}
                emit_store_d(e, vd, 16);
                if (T) emit_store_d(e, (vd + 1) & 31, 16);
                uint32_t esz = 1u << size;
                if (rm == 13) emit(e, a64_add_imm(0, 0, rn, rn, esz, 0));
                else if (rm != 15) emit(e, a64_add_reg(0, 0, rn, rn, rm, 0, 0));
                return 1;
            }
            // VLD2.16 / VLD4.16 into one lane. Use consecutive scratch registers
            // since adjacent guest D registers share a single host vector.
            if (L && (op8_11 == 5 || op8_11 == 7)) {
                int count = op8_11 - 3, stride = 1 + ((w >> 5) & 1);
                if (vd + (count - 1) * stride >= 32) return 0;
                for (int i = 0; i < count; i++) emit_load_d(e, 16 + i, vd + i * stride);
                emit(e, a64_add_uxtw(REG_X15, REG_BASE, rn));
                uint32_t base = count == 2 ? 0x0D604000u : 0x0D606000u;
                emit(e, base | (((w >> 6) & 3u) << 11) | (REG_X15 << 5) | 16u);
                for (int i = 0; i < count; i++) emit_store_d(e, vd + i * stride, 16 + i);
                if (rm == 13) emit(e, a64_add_imm(0, 0, rn, rn, 2 * count, 0));
                else if (rm != 15) emit(e, a64_add_reg(0, 0, rn, rn, rm, 0, 0));
                return 1;
            }
            // VLD1 / VST1 single element to/from one lane: op8_11 in {0(8-bit), 4(16-bit), 8(32-bit)}
            if (op8_11 == 0 || op8_11 == 4 || op8_11 == 8) {
                int esz = (int)(op8_11 >> 2); // 0=B, 1=H, 2=S
                uint32_t idx_align = (w >> 4) & 0xFu;
                int lane = (esz == 0) ? (int)(idx_align >> 1) : (esz == 1) ? (int)(idx_align >> 2) : (int)(idx_align >> 3);
                int q = vd >> 1;
                int qlane = (vd & 1) * (8 >> esz) + lane;
                uint32_t imm5 = ((uint32_t)qlane << (esz + 1)) | (1u << esz);
                if (L) {
                    emit(e, a64_ldr_uxtw(esz, REG_X15, REG_BASE, rn));
                    emit(e, 0x4E001C00u | (imm5 << 16) | ((uint32_t)REG_X15 << 5) | (uint32_t)q); // INS Vq.T[qlane], w15
                } else {
                    emit(e, 0x0E003C00u | (imm5 << 16) | ((uint32_t)q << 5) | (uint32_t)REG_X15); // UMOV w15, Vq.T[qlane]
                    emit(e, a64_str_uxtw(esz, REG_X15, REG_BASE, rn));
                }
                uint32_t bytes = 1u << esz;
                if (rm == 13) emit(e, a64_add_imm(0, 0, rn, rn, bytes, 0));
                else if (rm != 15) emit(e, a64_add_reg(0, 0, rn, rn, rm, 0, 0));
                return 1;
            }
            return 0;
        }
    }

    // 3. NEON Data Processing (0xF2000000 .. 0xF3FFFFFF)
    if ((w & 0xFE000000u) == 0xF2000000u) {
        int U = (int)((w >> 24) & 1);
        int D = (int)((w >> 22) & 1), N = (int)((w >> 7) & 1), Q = (int)((w >> 6) & 1), M = (int)((w >> 5) & 1);
        int vd = (D << 4) | (int)((w >> 12) & 0xF);
        int vn = (N << 4) | (int)((w >> 16) & 0xF);
        int vm = (M << 4) | (int)(w & 0xF);
        uint32_t size = (w >> 20) & 3u;
        uint32_t opc = (w >> 8) & 0xFu;
        int bit4 = (int)((w >> 4) & 1);
        int bit23 = (int)((w >> 23) & 1);
        uint32_t qbit = (uint32_t)Q << 30;
        int qd = vd >> 1, qn = vn >> 1, qm = vm >> 1;

        // Helper macro for D-vs-Q execution on AArch64 3-reg / 2-reg NEON instructions
        #define NEON_PREP_NM(a, b) do { \
            if (Q) { a = qn; b = qm; } \
            else { emit_load_d(e, 16, vn); emit_load_d(e, 17, vm); a = 16; b = 17; } \
        } while (0)
        #define NEON_PREP_M(b) do { \
            if (Q) { b = qm; } else { emit_load_d(e, 17, vm); b = 17; } \
        } while (0)
        #define NEON_FINISH(res_v) do { \
            if (!Q) emit_store_d(e, vd, res_v); \
        } while (0)

        // Modified immediate VMOV/VMVN/VORR/VBIC: bit23=1, bit4=1, (w>>19)&7 == 0 (i.e. bits 21:19 == 0)
        if (bit23 == 1 && bit4 == 1 && !N && ((w >> 19) & 7u) == 0) {
            uint32_t cmode = (w >> 8) & 0xFu;
            uint32_t op = (w >> 5) & 1u;
            uint32_t imm8 = ((uint32_t)U << 7) | (((w >> 16) & 7u) << 4) | (w & 0xFu);
            uint64_t val = neon_expand_imm64(cmode, op, imm8);
            emit_mov_imm64(e, REG_X15, val);
            emit(e, a64_fmov_dx(16, REG_X15));
            if (Q) emit(e, a64_ins_d(16, 1, 16, 0));
            // Decide VMOV vs VMVN vs VORR vs VBIC
            int is_orr = ((cmode & 1) == 1 && cmode < 12 && op == 0);
            int is_bic = ((cmode & 1) == 1 && cmode < 12 && op == 1);
            int is_mvn = ((cmode & 1) == 0 && cmode < 12 && op == 1) || ((cmode == 12 || cmode == 13) && op == 1);
            if (is_mvn) {
                emit(e, 0x2E205800u | qbit | (16u << 5) | (uint32_t)(Q ? qd : 16)); // NOT
                if (!Q) emit_store_d(e, vd, 16);
                return 1;
            } else if (is_orr) {
                int dst = Q ? qd : 17;
                if (!Q) emit_load_d(e, 17, vd);
                emit(e, 0x0EA01C00u | qbit | (16u << 16) | ((uint32_t)dst << 5) | (uint32_t)dst);
                if (!Q) emit_store_d(e, vd, 17);
                return 1;
            } else if (is_bic) {
                int dst = Q ? qd : 17;
                if (!Q) emit_load_d(e, 17, vd);
                emit(e, 0x0E601C00u | qbit | (16u << 16) | ((uint32_t)dst << 5) | (uint32_t)dst);
                if (!Q) emit_store_d(e, vd, 17);
                return 1;
            } else { // VMOV
                if (Q) emit(e, a64_mov_v(qd, 16));
                else   emit_store_d(e, vd, 16);
                return 1;
            }
        }

        // VEXT: U=0, bit23=1, bit4=0, (w>>20)&3 == 3
        if (bit23 == 1 && U == 0 && size == 3 && bit4 == 0) {
            uint32_t imm4 = (w >> 8) & 0xFu;
            if (!Q && imm4 >= 8) return 0;
            int a, b, d = Q ? qd : 18;
            NEON_PREP_NM(a, b);
            emit(e, 0x2E000000u | qbit | ((uint32_t)b << 16) | (imm4 << 11) | ((uint32_t)a << 5) | (uint32_t)d);
            NEON_FINISH(d);
            return 1;
        }

        // 3 registers of the same length (bit23 == 0)
        if (bit23 == 0) {
            // Bitwise (opc == 1, bit4 == 1)
            if (opc == 1 && bit4 == 1) {
                int a, b, d = Q ? qd : 18;
                NEON_PREP_NM(a, b);
                if (U == 0) {
                    static const uint32_t bw_op[4] = { 0x0E201C00u /*AND*/, 0x0E601C00u /*BIC*/, 0x0EA01C00u /*ORR*/, 0x0EE01C00u /*ORN*/ };
                    emit(e, bw_op[size] | qbit | ((uint32_t)b << 16) | ((uint32_t)a << 5) | (uint32_t)d);
                } else if (size == 0) { // VEOR
                    emit(e, 0x2E201C00u | qbit | ((uint32_t)b << 16) | ((uint32_t)a << 5) | (uint32_t)d);
                } else { // VBSL(1), VBIT(2), VBIF(3) — reads Vd too!
                    if (!Q) emit_load_d(e, 18, vd);
                    static const uint32_t bs_op[4] = { 0, 0x2E601C00u /*BSL*/, 0x2EA01C00u /*BIT*/, 0x2EE01C00u /*BIF*/ };
                    emit(e, bs_op[size] | qbit | ((uint32_t)b << 16) | ((uint32_t)a << 5) | (uint32_t)d);
                }
                NEON_FINISH(d);
                return 1;
            }
            // Integer VADD / VSUB (opc == 8, bit4 == 0); A64 has no 1D vector form so use 2D (Q=1) into scratch v18 when size==3
            if (opc == 8 && bit4 == 0) {
                int a, b, d = Q ? qd : 18;
                uint32_t qb = (size == 3) ? (1u << 30) : qbit;
                NEON_PREP_NM(a, b);
                emit(e, (U ? 0x2E208400u : 0x0E208400u) | qb | (size << 22) | ((uint32_t)b << 16) | ((uint32_t)a << 5) | (uint32_t)d);
                NEON_FINISH(d);
                return 1;
            }
            // VQADD (opc == 0, bit4 == 1) / VQSUB (opc == 2, bit4 == 1)
            if ((opc == 0 || opc == 2) && bit4 == 1) {
                int a, b, d = Q ? qd : 18;
                uint32_t qb = (size == 3) ? (1u << 30) : qbit;
                NEON_PREP_NM(a, b);
                uint32_t base = (opc == 0) ? 0x0E200C00u : 0x0E202C00u;
                emit(e, base | qb | ((uint32_t)U << 29) | (size << 22) | ((uint32_t)b << 16) | ((uint32_t)a << 5) | (uint32_t)d);
                NEON_FINISH(d);
                return 1;
            }
            // Integer VMUL (opc == 9, bit4 == 1, U == 0) / VMLA/VMLS (opc == 9, bit4 == 0)
            if (opc == 9 && size <= 2) {
                int a, b, d = Q ? qd : 18;
                NEON_PREP_NM(a, b);
                if (bit4 == 1 && U == 0) {
                    emit(e, 0x0E209C00u | qbit | (size << 22) | ((uint32_t)b << 16) | ((uint32_t)a << 5) | (uint32_t)d);
                    NEON_FINISH(d);
                    return 1;
                } else if (bit4 == 0) {
                    if (!Q) emit_load_d(e, 18, vd);
                    emit(e, (U ? 0x2E209400u : 0x0E209400u) | qbit | (size << 22) | ((uint32_t)b << 16) | ((uint32_t)a << 5) | (uint32_t)d);
                    NEON_FINISH(d);
                    return 1;
                }
            }
            // Integer VTST/VCEQ (opc=8, bit4=1), VCGT (opc=3, bit4=0), VCGE (opc=3, bit4=1), VMAX (opc=6, bit4=0), VMIN (opc=6, bit4=1)
            if (size <= 2) {
                if (opc == 8 && bit4 == 1) { // VTST -> CMTST (U=0), VCEQ -> CMEQ (U=1)
                    int a, b, d = Q ? qd : 18; NEON_PREP_NM(a, b);
                    emit(e, 0x0E208C00u | ((uint32_t)U << 29) | qbit | (size << 22) | ((uint32_t)b << 16) | ((uint32_t)a << 5) | (uint32_t)d);
                    NEON_FINISH(d); return 1;
                }
                if (opc == 3) { // CMGT / CMGE (signed if U=0, unsigned if U=1 -> CMHI/CMHS)
                    int a, b, d = Q ? qd : 18; NEON_PREP_NM(a, b);
                    uint32_t base = bit4 ? 0x0E203C00u : 0x0E203400u;
                    emit(e, base | qbit | ((uint32_t)U << 29) | (size << 22) | ((uint32_t)b << 16) | ((uint32_t)a << 5) | (uint32_t)d);
                    NEON_FINISH(d); return 1;
                }
                if (opc == 6) { // SMAX/UMAX/SMIN/UMIN
                    int a, b, d = Q ? qd : 18; NEON_PREP_NM(a, b);
                    uint32_t base = bit4 ? 0x0E206C00u : 0x0E206400u;
                    emit(e, base | qbit | ((uint32_t)U << 29) | (size << 22) | ((uint32_t)b << 16) | ((uint32_t)a << 5) | (uint32_t)d);
                    NEON_FINISH(d); return 1;
                }
                if (opc == 11 && bit4 == 1 && U == 0 && Q == 0) { // VPADD.I8/16/32 (64-bit only)
                    emit_load_d(e, 16, vn); emit_load_d(e, 17, vm);
                    emit(e, 0x0E20BC00u | (size << 22) | (17u << 16) | (16u << 5) | 18u); // ADDP
                    emit_store_d(e, vd, 18); return 1;
                }
            }
            // Float vector ops (.F32): (size & 1) == 0
            if ((size & 1) == 0) {
                int sz_hi = (int)((size >> 1) & 1);
                int a, b, d = Q ? qd : 18;
                if (U == 0 && opc == 13 && bit4 == 0) { // VADD.F32 (sz_hi=0) / VSUB.F32 (sz_hi=1)
                    NEON_PREP_NM(a, b);
                    emit(e, (sz_hi ? 0x0EA0D400u : 0x0E20D400u) | qbit | ((uint32_t)b << 16) | ((uint32_t)a << 5) | (uint32_t)d);
                    NEON_FINISH(d); return 1;
                }
                if (U == 1 && opc == 13 && bit4 == 1 && sz_hi == 0) { // VMUL.F32
                    NEON_PREP_NM(a, b);
                    emit(e, 0x2E20DC00u | qbit | ((uint32_t)b << 16) | ((uint32_t)a << 5) | (uint32_t)d);
                    NEON_FINISH(d); return 1;
                }
                if (U == 0 && opc == 12 && bit4 == 1) { // VFMA.F32 / VFMS.F32: single rounding, A64 FMLA / FMLS
                    NEON_PREP_NM(a, b);
                    if (!Q) emit_load_d(e, 18, vd);
                    emit(e, (sz_hi ? 0x0EA0CC00u : 0x0E20CC00u) | qbit | ((uint32_t)b << 16) | ((uint32_t)a << 5) | (uint32_t)d);
                    NEON_FINISH(d); return 1;
                }
                if (U == 0 && opc == 13 && bit4 == 1) { // VMLA.F32 (sz_hi=0) / VMLS.F32 (sz_hi=1)
                    NEON_PREP_NM(a, b);
                    if (!Q) emit_load_d(e, 18, vd);
                    // Unfused: v19 = a * b; d = d +/- v19
                    emit(e, 0x2E20DC00u | qbit | ((uint32_t)b << 16) | ((uint32_t)a << 5) | 19u);
                    emit(e, (sz_hi ? 0x0EA0D400u : 0x0E20D400u) | qbit | (19u << 16) | ((uint32_t)d << 5) | (uint32_t)d);
                    NEON_FINISH(d); return 1;
                }
                if (opc == 15 && bit4 == 0 && (!U || !Q)) { // VMAX/VMIN.F32, U=1: pairwise VPMAX/VPMIN (D only)
                    NEON_PREP_NM(a, b);
                    emit(e, (sz_hi ? 0x0EA0F400u : 0x0E20F400u) | ((uint32_t)U << 29) | qbit | ((uint32_t)b << 16) | ((uint32_t)a << 5) | (uint32_t)d);
                    NEON_FINISH(d); return 1;
                }
                if (U == 1 && opc == 13 && bit4 == 0 && sz_hi == 0 && Q == 0) { // VPADD.F32
                    emit_load_d(e, 16, vn); emit_load_d(e, 17, vm);
                    emit(e, 0x2E20D400u | (17u << 16) | (16u << 5) | 18u); // FADDP.2S
                    emit_store_d(e, vd, 18); return 1;
                }
                if (U == 0 && opc == 14 && bit4 == 0 && sz_hi == 0) { // VCEQ.F32
                    NEON_PREP_NM(a, b);
                    emit(e, 0x0E20E400u | qbit | ((uint32_t)b << 16) | ((uint32_t)a << 5) | (uint32_t)d);
                    NEON_FINISH(d); return 1;
                }
                if (U == 1 && opc == 14 && bit4 == 0) { // VCGE.F32 (sz_hi=0) / VCGT.F32 (sz_hi=1)
                    NEON_PREP_NM(a, b);
                    emit(e, (sz_hi ? 0x2EA0E400u : 0x2E20E400u) | qbit | ((uint32_t)b << 16) | ((uint32_t)a << 5) | (uint32_t)d);
                    NEON_FINISH(d); return 1;
                }
                if (U && opc == 15 && bit4) { // VMAXNM / VMINNM.F32
                    NEON_PREP_NM(a, b);
                    emit(e, (sz_hi ? 0x0EA0C400u : 0x0E20C400u) | qbit | ((uint32_t)b << 16) | ((uint32_t)a << 5) | (uint32_t)d);
                    NEON_FINISH(d); return 1;
                }
                if (U == 0 && opc == 15 && bit4 == 1) { // VRECPS.F32 (sz_hi=0) / VRSQRTS.F32 (sz_hi=1)
                    NEON_PREP_NM(a, b);
                    // Unfused, as VMLA: v25 = 2 - a * b, or (3 - a * b) / 2. FRECPS / FRSQRTS only for 0 * infinity and NaN
                    emit(e, 0x6E20DC00u | ((uint32_t)b << 16) | ((uint32_t)a << 5) | 24u);
                    emit(e, (sz_hi ? 0x4F00F500u : 0x4F00F400u) | 25u);
                    emit(e, 0x4EA0D400u | (24u << 16) | (25u << 5) | 25u);
                    if (sz_hi) {
                        emit(e, 0x4F03F400u | 26u);
                        emit(e, 0x6E20DC00u | (26u << 16) | (25u << 5) | 25u);
                    }
                    emit(e, 0x4E20E400u | (25u << 16) | (25u << 5) | 24u);
                    emit(e, (sz_hi ? 0x0EA0FC00u : 0x0E20FC00u) | qbit | ((uint32_t)b << 16) | ((uint32_t)a << 5) | (uint32_t)d);
                    emit(e, 0x6EA01C00u | (24u << 16) | (25u << 5) | (uint32_t)d);
                    NEON_FINISH(d); return 1;
                }
            }
            // VSHL (register): opc == 4, bit4 == 0 (note ARM32 VSHL uses Vm as shift amount, Vn as data — OPPOSITE of A64!)
            if (opc == 4 && bit4 == 0) {
                int a, b, d = Q ? qd : 18;
                uint32_t qb = (size == 3) ? (1u << 30) : qbit;
                NEON_PREP_NM(a, b);
                // ARM32: VSHL Vd, Vm, Vn (data=Vm=b, shift=Vn=a)! A64 SSHL/USHL: Vd, Vn(data), Vm(shift)
                emit(e, (U ? 0x2E204400u : 0x0E204400u) | qb | (size << 22) | ((uint32_t)a << 16) | ((uint32_t)b << 5) | (uint32_t)d);
                NEON_FINISH(d); return 1;
            }
        }

        // 2 registers + shift immediate (bit23 == 1, bit4 == 1, immh != 0)
        if (bit23 == 1 && bit4 == 1 && ((((w >> 7) & 1u) != 0) || (((w >> 19) & 7u) != 0))) {
            uint32_t imm6 = (w >> 16) & 0x3Fu;
            uint32_t L = (w >> 7) & 1u;
            uint32_t op_s = (w >> 8) & 0xFu;
            uint32_t immh = (L << 3) | (imm6 >> 3);
            uint32_t immb = imm6 & 7u;
            uint32_t sqbit = (immh >= 8) ? (1u << 30) : qbit; // A64 has no 1D vector shift; use 2D (Q=1) into scratch v18
            // VCVT.S32/U32.F32 #fbits: FCVTZS/U uses the same imm6 = 64 - fbits.
            if (op_s == 15 && !L && imm6 >= 32) {
                int b, d = Q ? qd : 18; NEON_PREP_M(b);
                emit(e, (U ? 0x2F00FC00u : 0x0F00FC00u) | qbit | (imm6 << 16) | ((uint32_t)b << 5) | (uint32_t)d);
                NEON_FINISH(d); return 1;
            }
            // VSHR / VSRA: A64 SSHR/USHR and SSRA/USRA use the same shift encoding.
            if (op_s <= 1 && immh != 0) {
                int b, d = Q ? qd : 18; NEON_PREP_M(b);
                if (op_s && !Q) emit_load_d(e, d, vd);
                emit(e, (U ? 0x2F000400u : 0x0F000400u) | (op_s << 12) | sqbit | (immh << 19) | (immb << 16) | ((uint32_t)b << 5) | (uint32_t)d);
                NEON_FINISH(d); return 1;
            }
            // VSHL imm (op_s == 5, U == 0)
            if (op_s == 5 && U == 0 && immh != 0) {
                int b, d = Q ? qd : 18; NEON_PREP_M(b);
                emit(e, 0x0F005400u | sqbit | (immh << 19) | (immb << 16) | ((uint32_t)b << 5) | (uint32_t)d);
                NEON_FINISH(d); return 1;
            }
            // VSHRN (op_s == 8, U == 0, L == 0, Q == 0)
            if (op_s == 8 && U == 0 && L == 0 && Q == 0 && immh >= 1 && immh <= 7) {
                emit(e, 0x0F008400u | (immh << 19) | (immb << 16) | ((uint32_t)qm << 5) | 18u); // SHRN
                emit_store_d(e, vd, 18); return 1;
            }
            // VQSHRN / VQRSHRN (op_s == 9, L == 0, Q == 0): bit6(Q)=R (round)
            if (op_s == 9 && L == 0 && immh >= 1 && immh <= 7) {
                int R = Q; // bit 6 is R for narrowing shift!
                uint32_t base = U ? (R ? 0x2F009C00u : 0x2F009400u) : (R ? 0x0F009C00u : 0x0F009400u);
                emit(e, base | (immh << 19) | (immb << 16) | ((uint32_t)qm << 5) | 18u);
                emit_store_d(e, vd, 18); return 1;
            }
            // VSHLL / VMOVL (op_s == 10, L == 0, Q == 0): dest is Qd, src is Dm!
            if (op_s == 10 && L == 0 && Q == 0 && immh >= 1 && immh <= 7) {
                emit_load_d(e, 17, vm);
                emit(e, (U ? 0x2F00A400u : 0x0F00A400u) | (immh << 19) | (immb << 16) | (17u << 5) | (uint32_t)qd);
                return 1;
            }
            return 0;
        }

        // 3 registers of different lengths (bit23 == 1, bit4 == 0, U == 0/1, opc in 0..14): VMULL/VMLAL/VMLSL
        if (bit23 == 1 && bit4 == 0 && size <= 2) {
            if (opc == 2 && Q == 0) { // VSUBL.S/U: widen both sources before subtracting
                emit_load_d(e, 16, vn); emit_load_d(e, 17, vm);
                emit(e, (U ? 0x2E202000u : 0x0E202000u) | (size << 22) | (17u << 16) | (16u << 5) | (uint32_t)qd);
                return 1;
            }
            if (opc == 12 && Q == 0) { // VMULL.S/U (Qd = Dn * Dm)
                emit_load_d(e, 16, vn); emit_load_d(e, 17, vm);
                emit(e, (U ? 0x2E20C000u : 0x0E20C000u) | (size << 22) | (17u << 16) | (16u << 5) | (uint32_t)qd);
                return 1;
            }
            if ((opc == 8 || opc == 10) && Q == 0) { // VMLAL (8) / VMLSL (10)
                emit_load_d(e, 16, vn); emit_load_d(e, 17, vm);
                uint32_t base = (opc == 8) ? 0x0E208000u : 0x0E20A000u;
                emit(e, base | ((uint32_t)U << 29) | (size << 22) | (17u << 16) | (16u << 5) | (uint32_t)qd);
                return 1;
            }
            // 2 registers + scalar: VMUL/VMLA/VMLS by scalar (opc == 0,1,4,5,8,9 with bit4==0? Wait bit23=1 bit4=1 is above)
        }

        // 2 registers + scalar (bit23 == 1, bit4 == 0, bit6 == 1 -> Q=1 in bit24=U!, size in {1,2}):
        // In ARM32: 1111 001 Q 1 D size vn vd opc N 1 M 0 vm (Q is bit 24 = U! bit 6 = 1!)
        if (bit23 == 1 && bit4 == 0 && Q == 1 && (size == 1 || size == 2)) {
            int is_q = U; // bit 24 is Q for 2-reg-and-scalar!
            uint32_t qb = (uint32_t)is_q << 30;
            // Scalar operand: for size==2 (.32): Dm[lane] where dm = vm&15, lane = M (bit 5)!
            // For size==1 (.16): Dm[lane] where dm = vm&7, lane = (M<<1) | ((vm>>3)&1)
            int s_dn = (size == 2) ? (vm & 15) : (vm & 7);
            int s_lane = (size == 2) ? M : ((M << 1) | ((vm >> 3) & 1));
            // Broadcast scalar into v17.4S / v17.8H (or 2S/4H)
            emit_load_d(e, 17, s_dn);
            uint32_t dup_imm5 = ((uint32_t)s_lane << (size + 1)) | (1u << size);
            emit(e, 0x0E000400u | qb | (dup_imm5 << 16) | (17u << 5) | 17u); // DUP v17, v17.T[s_lane]
            int a = is_q ? qn : 16;
            int d = is_q ? qd : 18;
            if (!is_q) emit_load_d(e, 16, vn);
            if (size == 2 && (opc == 1 || opc == 5 || opc == 9)) { // VMLA.F32 (1), VMLS.F32 (5), VMUL.F32 (9)
                if (opc == 9) {
                    emit(e, 0x2E20DC00u | qb | (17u << 16) | ((uint32_t)a << 5) | (uint32_t)d); // FMUL
                } else {
                    if (!is_q) emit_load_d(e, 18, vd);
                    emit(e, 0x2E20DC00u | qb | (17u << 16) | ((uint32_t)a << 5) | 19u); // v19 = a * scalar
                    emit(e, (opc == 5 ? 0x0EA0D400u : 0x0E20D400u) | qb | (19u << 16) | ((uint32_t)d << 5) | (uint32_t)d);
                }
                if (!is_q) emit_store_d(e, vd, d);
                return 1;
            }
            if (opc == 0 || opc == 4 || opc == 8) { // Integer VMLA (0), VMLS (4), VMUL (8) by scalar
                if (opc == 8) {
                    emit(e, 0x0E209C00u | qb | (size << 22) | (17u << 16) | ((uint32_t)a << 5) | (uint32_t)d); // MUL
                } else {
                    if (!is_q) emit_load_d(e, 18, vd);
                    emit(e, (opc == 4 ? 0x2E209400u : 0x0E209400u) | qb | (size << 22) | (17u << 16) | ((uint32_t)a << 5) | (uint32_t)d);
                }
                if (!is_q) emit_store_d(e, vd, d);
                return 1;
            }
        }

        // 2 registers miscellaneous (bit23 == 1, U == 1, size == 3, bit4 == 0)
        if (bit23 == 1 && U == 1 && size == 3 && bit4 == 0) {
            uint32_t a19_18 = (w >> 18) & 3u;
            uint32_t b17_16 = (w >> 16) & 3u;
            uint32_t op11_7 = (w >> 7) & 0x1Fu;
            // VDUP (scalar): bits 11:7 == 0x18 (11000) (imm4 in bits 19:16 != 0)
            if (op11_7 == 0x18u && ((w >> 16) & 0xFu) != 0) {
                uint32_t imm4 = (w >> 16) & 0xFu;
                int lane_idx = 0, esz = 0;
                if (imm4 & 1)      { esz = 0; lane_idx = (int)(imm4 >> 1); }
                else if (imm4 & 2) { esz = 1; lane_idx = (int)(imm4 >> 2); }
                else if (imm4 & 4) { esz = 2; lane_idx = (int)(imm4 >> 3); }
                else return 0;
                emit_load_d(e, 17, vm);
                uint32_t imm5 = ((uint32_t)lane_idx << (esz + 1)) | (1u << esz);
                int d = Q ? qd : 18;
                emit(e, 0x0E000400u | qbit | (imm5 << 16) | (17u << 5) | (uint32_t)d); // DUP Vd, V17.T[idx]
                NEON_FINISH(d); return 1;
            }
            // VTBL / VTBX: bits 11:10 == 2, bit 4 == 0, N in bit 7, op in bit 6 (0=VTBL, 1=VTBX)
            if (((w >> 10) & 3u) == 2 && ((w >> 6) & 1u) == 0) {
                int len = (int)((w >> 8) & 3u); // 0..3 -> 1..4 D regs
                emit(e, 0x4F000410u); // MOVI v16.16B, #0
                emit(e, 0x4F000411u); // MOVI v17.16B, #0
                emit_load_d(e, 18, vn); emit(e, a64_ins_d(16, 0, 18, 0));
                if (len >= 1) { emit_load_d(e, 18, (vn + 1) & 31); emit(e, a64_ins_d(16, 1, 18, 0)); }
                if (len >= 2) { emit_load_d(e, 18, (vn + 2) & 31); emit(e, a64_ins_d(17, 0, 18, 0)); }
                if (len >= 3) { emit_load_d(e, 18, (vn + 3) & 31); emit(e, a64_ins_d(17, 1, 18, 0)); }
                emit_load_d(e, 19, vm); // index vector in v19.8B
                uint32_t a64_len = (len >= 2) ? 1u : 0u;
                emit(e, 0x0E000000u | (19u << 16) | (a64_len << 13) | (16u << 5) | 18u); // TBL v18.8B
                emit_store_d(e, vd, 18);
                return 1;
            }
            // VREV64 (op=0), VREV32 (op=1), VREV16 (op=2): b17_16 == 0, a19_18 = size (<= 2 - op), op11_7 in 0..2
            if (b17_16 == 0 && op11_7 <= 2 && a19_18 <= 2u - op11_7) {
                int b, d = Q ? qd : 18; NEON_PREP_M(b);
                static const uint32_t rev_op[3] = { 0x0E200800u /*REV64*/, 0x2E200800u /*REV32*/, 0x0E201800u /*REV16*/ };
                emit(e, rev_op[op11_7] | qbit | (a19_18 << 22) | ((uint32_t)b << 5) | (uint32_t)d);
                NEON_FINISH(d); return 1;
            }
            // VTRN / VUZP / VZIP: b17_16 == 2, a19_18 = size (0..2), op11_7 in {1, 2, 3}
            if (b17_16 == 2 && a19_18 <= 2 && (op11_7 == 1 || op11_7 == 2 || op11_7 == 3)) {
                int a, b;
                if (Q) { a = qd; b = qm; }
                else { emit_load_d(e, 16, vd); emit_load_d(e, 17, vm); a = 16; b = 17; }
                uint32_t op1_a64, op2_a64;
                if (op11_7 == 1)      { op1_a64 = 0x0E002800u; op2_a64 = 0x0E006800u; } // TRN1 / TRN2
                else if (op11_7 == 2) { op1_a64 = 0x0E001800u; op2_a64 = 0x0E005800u; } // UZP1 / UZP2
                else                  { op1_a64 = 0x0E003800u; op2_a64 = 0x0E007800u; } // ZIP1 / ZIP2
                emit(e, op1_a64 | qbit | (a19_18 << 22) | ((uint32_t)b << 16) | ((uint32_t)a << 5) | 18u);
                emit(e, op2_a64 | qbit | (a19_18 << 22) | ((uint32_t)b << 16) | ((uint32_t)a << 5) | 19u);
                if (Q) { emit(e, a64_mov_v(qd, 18)); emit(e, a64_mov_v(qm, 19)); }
                else   { emit_store_d(e, vd, 18); emit_store_d(e, vm, 19); }
                return 1;
            }
            // VMOVN / VQMOVUN / VQMOVN.S / VQMOVN.U: bits 7:6 select the narrowing operation.
            if (b17_16 == 2 && a19_18 <= 2 && opc == 2) {
                static const uint32_t narrow[] = { 0x0E212800u, 0x2E212800u, 0x0E214800u, 0x2E214800u };
                emit(e, narrow[(w >> 6) & 3u] | (a19_18 << 22) | ((uint32_t)qm << 5) | 18u);
                emit_store_d(e, vd, 18); return 1;
            }
            // Compare against #0: b17_16 == 1, a19_18 <= 2, bits 11:7 in {0..4 (int), 8..12 (fp)}
            // A32: 1111 0011 1 D 11 size 01 vd 0 F op3 Q M 0 vm -> b17_16 == 1, a19_18 = size!
            if (b17_16 == 1 && a19_18 <= 2 && (op11_7 <= 4 || (op11_7 >= 8 && op11_7 <= 12))) {
                int b, d = Q ? qd : 18; NEON_PREP_M(b);
                int is_fp = (op11_7 >= 8);
                uint32_t c = op11_7 & 7u; // 0=GT, 1=GE, 2=EQ, 3=LE, 4=LT
                if (is_fp && a19_18 == 2) {
                    static const uint32_t fcmp0[5] = { 0x0EA0C800u /*FCMGT*/, 0x2EA0C800u /*FCMGE*/, 0x0EA0D800u /*FCMEQ*/, 0x2EA0D800u /*FCMLE*/, 0x0EA0E800u /*FCMLT*/ };
                    emit(e, fcmp0[c] | qbit | ((uint32_t)b << 5) | (uint32_t)d);
                    NEON_FINISH(d); return 1;
                } else if (!is_fp) {
                    static const uint32_t icmp0[5] = { 0x0E208800u /*CMGT*/, 0x2E208800u /*CMGE*/, 0x0E209800u /*CMEQ*/, 0x2E209800u /*CMLE*/, 0x0E20A800u /*CMLT*/ };
                    emit(e, icmp0[c] | qbit | (a19_18 << 22) | ((uint32_t)b << 5) | (uint32_t)d);
                    NEON_FINISH(d); return 1;
                }
            }
            // VABS / VNEG: b17_16 == 1, a19_18 <= 2, bits 11:7 in {6,7 (int), 14,15 (fp)}
            if (b17_16 == 1 && a19_18 <= 2 && (op11_7 == 6 || op11_7 == 7 || op11_7 == 14 || op11_7 == 15)) {
                int b, d = Q ? qd : 18; NEON_PREP_M(b);
                int is_fp = (op11_7 >= 14), is_neg = (op11_7 & 1);
                if (is_fp && a19_18 == 2) {
                    emit(e, (is_neg ? 0x2EA0F800u : 0x0EA0F800u) | qbit | ((uint32_t)b << 5) | (uint32_t)d);
                    NEON_FINISH(d); return 1;
                } else if (!is_fp) {
                    emit(e, (is_neg ? 0x2E20B800u : 0x0E20B800u) | qbit | (a19_18 << 22) | ((uint32_t)b << 5) | (uint32_t)d);
                    NEON_FINISH(d); return 1;
                }
            }
            // Vector VRINT.F32 modes N, X, A, Z, M and P.
            if (b17_16 == 2 && a19_18 == 2 && op11_7 >= 8 && op11_7 <= 15) {
                static const uint32_t round_op[] = {0x0E218800u, 0x2E219800u, 0x2E218800u, 0x0EA19800u, 0, 0x0E219800u, 0, 0x0EA18800u};
                uint32_t base = round_op[op11_7 - 8];
                if (!base) return 0;
                int b, d = Q ? qd : 18; NEON_PREP_M(b);
                emit(e, base | qbit | ((uint32_t)b << 5) | (uint32_t)d);
                NEON_FINISH(d); return 1;
            }
            // VCVT.F32.S32/U32 & VCVT.S32/U32.F32: b17_16 == 3, a19_18 == 2, bits 11:9 == 3 (op11_7 in 0x0C..0x0F)
            if (b17_16 == 3 && a19_18 == 2 && (op11_7 & 0x1Cu) == 0x0Cu) {
                int b, d = Q ? qd : 18; NEON_PREP_M(b);
                static const uint32_t cvt_op[4] = { 0x0E21D800u /*SCVTF*/, 0x2E21D800u /*UCVTF*/, 0x0EA1B800u /*FCVTZS*/, 0x2EA1B800u /*FCVTZU*/ };
                emit(e, cvt_op[op11_7 & 3u] | qbit | ((uint32_t)b << 5) | (uint32_t)d);
                NEON_FINISH(d); return 1;
            }
            // VRECPE.F32 / VRSQRTE.F32: b17_16 == 3, a19_18 == 2, op11_7 in {0x0A (VRECPE.F32), 0x0B (VRSQRTE.F32)}
            if (b17_16 == 3 && a19_18 == 2 && (op11_7 == 0x0Au || op11_7 == 0x0Bu)) {
                int b, d = Q ? qd : 18; NEON_PREP_M(b);
                emit(e, (op11_7 == 0x0Au ? 0x0EA1D800u : 0x2EA1D800u) | qbit | ((uint32_t)b << 5) | (uint32_t)d);
                NEON_FINISH(d); return 1;
            }
            // VMVN reg: b17_16 == 0, a19_18 == 0, op11_7 == 0x0B
            if (b17_16 == 0 && a19_18 == 0 && op11_7 == 0x0Bu) {
                int b, d = Q ? qd : 18; NEON_PREP_M(b);
                emit(e, 0x2E205800u | qbit | ((uint32_t)b << 5) | (uint32_t)d);
                NEON_FINISH(d); return 1;
            }
        }
        #undef NEON_PREP_NM
        #undef NEON_PREP_M
        #undef NEON_FINISH
    }

    // 4. Unconditional misc: DMB / DSB / ISB / CLREX / PLD / PLI
    if ((w & 0xFFFFFFF0u) == 0xF57FF050u) { emit(e, 0xD5033BBFu); return 1; } // DMB
    if ((w & 0xFFFFFFF0u) == 0xF57FF040u) { emit(e, 0xD5033B9Fu); return 1; } // DSB
    if ((w & 0xFFFFFFF0u) == 0xF57FF060u) { emit(e, 0xD5033FDFu); return 1; } // ISB
    if (w == 0xF57FF01Fu) { emit(e, 0xD5033F5Fu); return 1; } // CLREX
    if ((w & 0xFD30F000u) == 0xF510F000u || (w & 0xFD70F000u) == 0xF450F000u) { emit(e, a64_nop()); return 1; } // PLD/PLDW/PLI

    return 0;
}

// ---- Translate one ARM32 instruction ----
static void translate_insn(emit_t *e, uint32_t w) {
    uint32_t cond = w >> 28;
    if (cond == 0xFu) {
        if (translate_uncond_simd(e, w)) { e->n_lowered++; return; }
        emit_fallback(e, w);
        return;
    }

    // Conditional skip wrapper: b.<inv_cond> after_insn
    size_t cond_br = 0;
    int has_cond = (cond != 0xEu);
    if (has_cond) { cond_br = e->len; emit(e, 0); }

    int ok = 0;
    uint32_t op1 = (w >> 25) & 7u;

    // 1. Branch & Branch-with-Link (B / BL): op1 == 5
    if (op1 == 5) {
        int link = (int)((w >> 24) & 1);
        int32_t imm24 = (int32_t)(w & 0xFFFFFFu);
        if (imm24 & 0x800000) imm24 |= (int32_t)0xFF000000u;
        int64_t target = (int64_t)e->cur_off + 8 + ((int64_t)imm24 * 4);
        if (link) emit_load_guest_pc(e, 14, e->cur_off + 4);
        link |= e->calls;
        if (target >= 0 && target < (int64_t)e->text_size && (target & 3) == 0) {
            add_fixup(e, (uint32_t)e->len, (uint32_t)target, (uint32_t)link);
            emit(e, 0);
        } else {
            emit_load_guest_pc(e, REG_X17, (uint32_t)target);
            emit_indirect_branch(e, REG_X17, link ? CALL : JUMP);
        }
        ok = 1;
    }
    // 2. SVC (op1 == 7, bit 24 == 1)
    else if (op1 == 7 && ((w >> 24) & 1) == 1) {
        emit(e, 0xD4000001u | (w & 0xFFFFu) << 5);
        ok = 1;
    }
    // 3. Coprocessor (op1 == 6 or op1 == 7): VFP (cp10/11) & CP15 (TLS, barriers, CNTVCT/CNTPCT)
    else if (op1 == 6 || op1 == 7) {
        uint32_t cp = (w >> 8) & 0xFu;
        if (cp == 10 || cp == 11) {
            ok = translate_vfp(e, w);
        } else if (cp == 15) {
            if (op1 == 7 && ((w >> 4) & 1) == 1) { // MRC/MCR p15
                int L = (int)((w >> 20) & 1);
                int opc1 = (int)((w >> 21) & 7), crn = (int)((w >> 16) & 15);
                int rt = (int)((w >> 12) & 15), opc2 = (int)((w >> 5) & 7), crm = (int)(w & 15);
                if (L == 1 && opc1 == 0 && crn == 13 && crm == 0 && opc2 == 3) { // MRC TPIDRURO
                    emit(e, 0xD53BD060u | REG_X15); // tpidrro_el0
                    emit(e, a64_mov_w(rt, REG_X15));
                    ok = 1;
                } else if (opc1 == 0 && crn == 13 && crm == 0 && opc2 == 2) { // MRC/MCR TPIDRURW
                    if (L) { emit(e, 0xD53BD040u | REG_X15); emit(e, a64_mov_w(rt, REG_X15)); }
                    else { emit(e, a64_mov_w(REG_X15, rt)); emit(e, 0xD51BD040u | REG_X15); }
                    ok = 1;
                } else if (L == 0 && opc1 == 0 && crn == 7 && crm == 10 && opc2 == 5) { // CP15 DMB
                    emit(e, 0xD5033BBFu); ok = 1;
                } else if (L == 0 && opc1 == 0 && crn == 7 && crm == 10 && opc2 == 4) { // CP15 DSB
                    emit(e, 0xD5033B9Fu); ok = 1;
                } else if (L == 0 && opc1 == 0 && crn == 7 && crm == 5 && opc2 == 4) { // CP15 ISB
                    emit(e, 0xD5033FDFu); ok = 1;
                }
            } else if (op1 == 6 && ((w >> 21) & 0xFu) == 2 && ((w >> 20) & 1) == 1) { // MRRC p15
                int opc1 = (int)((w >> 4) & 0xF), crm = (int)(w & 0xF);
                int rt = (int)((w >> 12) & 0xF), rt2 = (int)((w >> 16) & 0xF);
                if (crm == 14 && (opc1 == 0 || opc1 == 1)) { // CNTPCT / CNTVCT
                    emit(e, 0xD53BE020u | REG_X15); // cntpct_el0
                    emit(e, a64_ubfm(1, REG_X16, REG_X15, 32, 63));
                    emit(e, a64_mov_w(rt, REG_X15));
                    emit(e, a64_mov_w(rt2, REG_X16));
                    ok = 1;
                }
            }
        }
    }
    // 4. LDM / STM (op1 == 4)
    else if (op1 == 4) {
        int P = (int)((w >> 24) & 1), U = (int)((w >> 23) & 1), S = (int)((w >> 22) & 1);
        int W = (int)((w >> 21) & 1), L = (int)((w >> 20) & 1);
        int rn = (int)((w >> 16) & 0xF);
        uint32_t reglist = w & 0xFFFFu;
        if (S == 0 && reglist != 0 && rn != 15) {
            int nregs = __builtin_popcount(reglist);
            uint32_t bytes = (uint32_t)nregs * 4;
            // Lowest address: IA(P=0,U=1): rn; IB(P=1,U=1): rn+4; DA(P=0,U=0): rn-bytes+4; DB(P=1,U=0): rn-bytes
            if (U && !P)      emit(e, a64_mov_w(REG_X15, rn));
            else if (U && P)  emit(e, a64_add_imm(0, 0, REG_X15, rn, 4, 0));
            else if (!U && !P) emit(e, a64_sub_imm(0, 0, REG_X15, rn, bytes - 4, 0));
            else              emit(e, a64_sub_imm(0, 0, REG_X15, rn, bytes, 0));
            emit(e, a64_add_uxtw(REG_X15, REG_BASE, REG_X15));

            // For STM with Rn in reglist & W=1: if Rn is lowest, store old Rn before writeback; we compute new Rn after stores!
            int load_pc = 0;
            uint32_t off = 0;
            for (int r = 0; r < 16; r++) {
                if (!(reglist & (1u << r))) continue;
                if (L) {
                    if (r == 15) { emit(e, a64_ldr_uimm(2, REG_X17, REG_X15, off)); load_pc = 1; }
                    else if (r == rn) { emit(e, a64_ldr_uimm(2, REG_X16, REG_X15, off)); }
                    else { emit(e, a64_ldr_uimm(2, r, REG_X15, off)); }
                } else {
                    if (r == 15) { emit_load_guest_pc(e, REG_X16, e->cur_off + 8); emit(e, a64_str_uimm(2, REG_X16, REG_X15, off)); }
                    else { emit(e, a64_str_uimm(2, r, REG_X15, off)); }
                }
                off += 4;
            }
            if (W && !(L && (reglist & (1u << rn)))) {
                if (U) emit(e, a64_add_imm(0, 0, rn, rn, bytes, 0));
                else   emit(e, a64_sub_imm(0, 0, rn, rn, bytes, 0));
            }
            if (L && (reglist & (1u << rn))) emit(e, a64_mov_w(rn, REG_X16));
            if (load_pc) emit_indirect_branch(e, REG_X17, rn == 13 ? RETURN : JUMP);
            ok = 1;
        }
    }
    // 5. Single Data Transfer: LDR / STR / LDRB / STRB (op1 == 2 imm, op1 == 3 reg with bit4 == 0)
    else if (op1 == 2 || (op1 == 3 && ((w >> 4) & 1) == 0)) {
        int P = (int)((w >> 24) & 1), U = (int)((w >> 23) & 1), B = (int)((w >> 22) & 1);
        int W = (int)((w >> 21) & 1), L = (int)((w >> 20) & 1);
        int rn = (int)((w >> 16) & 0xF), rt = (int)((w >> 12) & 0xF);
        int wb = (!P) || W;
        if (!(P == 0 && W == 1)) { // exclude LDRT/STRT
            int rn_reg = read_reg(e, rn, REG_X15, 8);
            if (op1 == 2) {
                uint32_t imm12 = w & 0xFFFu;
                if (P) {
                    if (imm12 == 0) emit(e, a64_mov_w(REG_X15, rn_reg));
                    else if (U) emit(e, a64_add_imm(0, 0, REG_X15, rn_reg, imm12, 0));
                    else        emit(e, a64_sub_imm(0, 0, REG_X15, rn_reg, imm12, 0));
                } else {
                    if (rn_reg != REG_X15) emit(e, a64_mov_w(REG_X15, rn_reg));
                }
            } else {
                int rm = (int)(w & 0xF);
                int sht = (int)((w >> 5) & 3), sh = (int)((w >> 7) & 0x1F);
                emit_shift_reg(e, rm, sht, 0, sh, 0); // w16 = offset
                if (P) {
                    if (U) emit(e, a64_add_reg(0, 0, REG_X15, rn_reg, REG_X16, 0, 0));
                    else   emit(e, a64_sub_reg(0, 0, REG_X15, rn_reg, REG_X16, 0, 0));
                } else {
                    if (rn_reg != REG_X15) emit(e, a64_mov_w(REG_X15, rn_reg));
                }
            }
            // Compute writeback address before load if P==0 (post-indexed)
            if (!P && wb && rn != 15) {
                if (op1 == 2) {
                    uint32_t imm12 = w & 0xFFFu;
                    if (U) emit(e, a64_add_imm(0, 0, REG_X17, REG_X15, imm12, 0));
                    else   emit(e, a64_sub_imm(0, 0, REG_X17, REG_X15, imm12, 0));
                } else {
                    if (U) emit(e, a64_add_reg(0, 0, REG_X17, REG_X15, REG_X16, 0, 0));
                    else   emit(e, a64_sub_reg(0, 0, REG_X17, REG_X15, REG_X16, 0, 0));
                }
            } else if (P && wb && rn != 15) {
                emit(e, a64_mov_w(REG_X17, REG_X15));
            }
            int sz = B ? 0 : 2;
            if (L) {
                int dst = (rt == 15) ? REG_X16 : rt;
                emit(e, a64_ldr_uxtw(sz, dst, REG_BASE, REG_X15));
                if (wb && rn != 15 && rn != rt) emit(e, a64_mov_w(rn, REG_X17));
                if (rt == 15) emit_indirect_branch(e, REG_X16, rn == 13 ? RETURN : JUMP);
            } else {
                int src = (rt == 15) ? (emit_load_guest_pc(e, REG_X16, e->cur_off + 8), REG_X16) : rt;
                emit(e, a64_str_uxtw(sz, src, REG_BASE, REG_X15));
                if (wb && rn != 15) emit(e, a64_mov_w(rn, REG_X17));
            }
            ok = 1;
        }
    }
    // 6. Media instructions (op1 == 3, bit4 == 1)
    else if (op1 == 3 && ((w >> 4) & 1) == 1) {
        uint32_t mop1 = (w >> 20) & 0x1Fu;
        uint32_t mop2 = (w >> 5) & 7u;
        int rd = (int)((w >> 12) & 0xF), rn = (int)((w >> 16) & 0xF), rm = (int)(w & 0xF);
        // SDIV / UDIV: mop1 == 0x11 (SDIV) or 0x13 (UDIV), mop2 == 0
        if ((mop1 == 0x11u || mop1 == 0x13u) && mop2 == 0 && rd == 15) {
            int dst = rn, a = rm, b = (int)((w >> 8) & 0xF);
            emit(e, (mop1 == 0x11u) ? a64_sdiv_w(dst, a, b) : a64_udiv_w(dst, a, b));
            ok = 1;
        }
        // UHADD8 averages four unsigned bytes independently, rounding down.
        else if (mop1 == 7 && (w & 0xff0) == 0xf90 && rn != 15 && rm != 15 && rd != 15) {
            emit(e, a64_fmov_sw(16, rn));
            emit(e, a64_fmov_sw(17, rm));
            emit(e, 0x2E310610u); // UHADD v16.8b, v16.8b, v17.8b
            emit(e, a64_fmov_ws(rd, 16));
            ok = 1;
        }
        // UBFX / SBFX: (mop1 & 0x1A) == 0x1A (bit 0 is widthm1[4]!), (mop2 & 3) == 2
        else if ((mop1 & 0x1Au) == 0x1Au && (mop2 & 3u) == 2) {
            int is_u = (int)((mop1 >> 2) & 1);
            int lsb = (int)((w >> 7) & 0x1F);
            int widthm1 = (int)((w >> 16) & 0x1F);
            int imms = lsb + widthm1;
            if (imms > 31) imms = 31;
            emit(e, is_u ? a64_ubfm(0, rd, rm, lsb, imms) : a64_sbfm(0, rd, rm, lsb, imms));
            ok = 1;
        }
        // BFI / BFC: mop1 == 0x1C or 0x1D, (mop2 & 3) == 0
        else if ((mop1 == 0x1Cu || mop1 == 0x1Du) && (mop2 & 3u) == 0) {
            int lsb = (int)((w >> 7) & 0x1F);
            int msb = (int)((w >> 16) & 0x1F);
            int width = msb - lsb + 1;
            if (width > 0) {
                int src = (rm == 15) ? REG_ZR : rm; // rm==15 is BFC!
                emit(e, a64_bfm(0, rd, src, (32 - lsb) & 31, width - 1));
                ok = 1;
            }
        }
        // UXTB / UXTH / SXTB / SXTH / UXTAB / UXTAH / SXTAB / SXTAH: (mop1 & 0x18) == 0x08, mop2 == 3
        else if ((mop1 & 0x18u) == 0x08u && mop2 == 3) {
            int rot = (int)(((w >> 10) & 3u) * 8);
            int op = (int)(mop1 & 7u); // 2=SXTB, 3=SXTH, 6=UXTB, 7=UXTH, 0=SXTB16, 4=UXTB16
            if (op == 2 || op == 3 || op == 6 || op == 7) {
                int src = rm;
                if (rot) { emit(e, a64_extr(0, REG_X16, rm, rm, rot)); src = REG_X16; }
                int imms = (op & 1) ? 15 : 7;
                int is_u = (op >= 4);
                if (rn == 15) {
                    emit(e, is_u ? a64_ubfm(0, rd, src, 0, imms) : a64_sbfm(0, rd, src, 0, imms));
                } else {
                    emit(e, is_u ? a64_ubfm(0, REG_X16, src, 0, imms) : a64_sbfm(0, REG_X16, src, 0, imms));
                    emit(e, a64_add_reg(0, 0, rd, rn, REG_X16, 0, 0));
                }
                ok = 1;
            } else if (op == 0 || op == 4) { // SXTB16 / UXTB16 / SXTAB16 / UXTAB16
                int src = rm;
                if (rot) { emit(e, a64_extr(0, REG_X16, rm, rm, rot)); src = REG_X16; }
                int is_u = (op == 4);
                emit(e, is_u ? a64_ubfm(0, REG_X15, src, 0, 7)  : a64_sbfm(0, REG_X15, src, 0, 7));
                emit(e, is_u ? a64_ubfm(0, REG_X17, src, 16, 23) : a64_sbfm(0, REG_X17, src, 16, 23));
                if (rn != 15) {
                    emit(e, a64_add_reg(0, 0, REG_X15, REG_X15, rn, 0, 0));
                    emit(e, a64_ubfm(0, REG_X16, rn, 16, 31));
                    emit(e, a64_add_reg(0, 0, REG_X17, REG_X17, REG_X16, 0, 0));
                }
                emit(e, a64_ubfm(0, rd, REG_X15, 0, 15));
                emit(e, a64_bfm(0, rd, REG_X17, 16, 15));
                ok = 1;
            }
        }
        // REV / REV16 / RBIT / REVSH: mop1 == 0x0B or 0x0F
        else if (mop1 == 0x0Bu && mop2 == 1) { emit(e, a64_rev_w(rd, rm)); ok = 1; }
        else if (mop1 == 0x0Bu && mop2 == 5) { emit(e, a64_rev16_w(rd, rm)); ok = 1; }
        else if (mop1 == 0x0Fu && mop2 == 1) { emit(e, a64_rbit_w(rd, rm)); ok = 1; }
        else if (mop1 == 0x0Fu && mop2 == 5) { emit(e, a64_rev16_w(REG_X16, rm)); emit(e, a64_sbfm(0, rd, REG_X16, 0, 15)); ok = 1; }
        // PKHBT / PKHTB: mop1 == 0x08, (mop2 & 1) == 0
        else if (mop1 == 0x08u && (mop2 & 1u) == 0) {
            int tb = (int)((w >> 6) & 1), sh = (int)((w >> 7) & 0x1F);
            if (!tb) { // PKHBT: rd[15:0]=rn[15:0], rd[31:16]=(rm<<sh)[31:16]
                if (sh) emit(e, a64_ubfm(0, REG_X16, rm, 32 - sh, 31 - sh));
                else    emit(e, a64_mov_w(REG_X16, rm));
                emit(e, a64_ubfm(0, REG_X16, REG_X16, 16, 31));
                if (rd != rn) emit(e, a64_mov_w(rd, rn));
                emit(e, a64_bfm(0, rd, REG_X16, 16, 15));
            } else { // PKHTB: rd[31:16]=rn[31:16], rd[15:0]=(rm>>sh)[15:0]
                emit(e, sh ? a64_sbfm(0, REG_X16, rm, sh, 31) : a64_sbfm(0, REG_X16, rm, 31, 31));
                if (rd != rn) emit(e, a64_mov_w(rd, rn));
                emit(e, a64_bfm(0, rd, REG_X16, 0, 15));
            }
            ok = 1;
        }
        // SMMUL[R] / SMMLA[R] / SMMLS[R]: mop1 == 0x15, bits 7:6 == 0 (SMMUL/SMMLA) or 3 (SMMLS, Ra!=15), bit 5 == R
        else if (mop1 == 0x15u && ((mop2 & 6u) == 0 || ((mop2 & 6u) == 6 && rd != 15))) {
            int ra = rd, dst = rn, a = rm, b = (int)((w >> 8) & 0xF);
            int R = (int)((w >> 5) & 1);
            int is_sub = (int)((w >> 6) & 3u) == 3;
            emit(e, a64_smaddl(REG_X15, a, b, REG_ZR)); // x15 = (int64)a * (int64)b
            if (is_sub) { // SMMLS: (ra<<32) - x15
                emit(e, a64_ubfm(1, REG_X16, ra, 32, 31)); // x16 = (uint64)ra << 32
                emit(e, a64_sub_reg(1, 0, REG_X15, REG_X16, REG_X15, 0, 0));
            } else if (ra != 15) { // SMMLA: (ra<<32) + x15
                emit(e, a64_ubfm(1, REG_X16, ra, 32, 31));
                emit(e, a64_add_reg(1, 0, REG_X15, REG_X16, REG_X15, 0, 0));
            }
            if (R) { emit(e, a64_movz_w(REG_X16, 0x8000u, 1)); emit(e, a64_add_reg(1, 0, REG_X15, REG_X15, REG_X16, 0, 0)); }
            emit(e, a64_ubfm(1, dst, REG_X15, 32, 63));
            ok = 1;
        }
        // SSAT / USAT: (mop1 & 0x1A) == 0x0A (0x0A/0x0B=SSAT, 0x0E/0x0F=USAT), (mop2 & 1) == 0
        else if ((mop1 & 0x1Au) == 0x0Au && (mop2 & 1u) == 0) {
            int is_u = (int)((mop1 >> 2) & 1);
            int sat = (int)((w >> 16) & 0x1F); // SSAT: 1..32 = sat+1; USAT: 0..31 = sat
            int sh_t = (int)((w >> 6) & 1);    // 0=LSL, 1=ASR
            int sh = (int)((w >> 7) & 0x1F);
            emit(e, a64_mrs_nzcv(REG_X25));
            emit_shift_reg(e, rm, sh_t ? 2 : 0, 0, sh, 0); // w16 = shifted (signed)
            if (is_u) {
                uint32_t hi = (sat == 31) ? 0x7FFFFFFFu : ((1u << sat) - 1u);
                emit_mov_imm32(e, REG_X15, hi);
                emit(e, a64_sub_imm(0, 1, REG_ZR, REG_X16, 0, 0)); // cmp w16, #0
                emit(e, a64_csel(0, rd, REG_ZR, REG_X16, 11 /*lt*/));
                emit(e, a64_sub_reg(0, 1, REG_ZR, rd, REG_X15, 0, 0)); // cmp rd, hi
                emit(e, a64_csel(0, rd, REG_X15, rd, 12 /*gt*/));
            } else {
                int bits = sat + 1;
                if (bits == 32) {
                    emit(e, a64_mov_w(rd, REG_X16));
                } else {
                    int32_t hi = (1 << (bits - 1)) - 1;
                    int32_t lo = -(1 << (bits - 1));
                    emit_mov_imm32(e, REG_X15, (uint32_t)hi);
                    emit_mov_imm32(e, REG_X17, (uint32_t)lo);
                    emit(e, a64_sub_reg(0, 1, REG_ZR, REG_X16, REG_X15, 0, 0));
                    emit(e, a64_csel(0, rd, REG_X15, REG_X16, 12 /*gt*/));
                    emit(e, a64_sub_reg(0, 1, REG_ZR, rd, REG_X17, 0, 0));
                    emit(e, a64_csel(0, rd, REG_X17, rd, 11 /*lt*/));
                }
            }
            emit(e, a64_msr_nzcv(REG_X25));
            ok = 1;
        }
        // UDF (0xE7F....F): leave ok = 0 so it hits fallback/trap cleanly!
    }
    // 7. Data Processing, Multiply, Extra Load/Store, Exclusives, BX/BLX, CLZ, MOVW/MOVT (op1 == 0 or op1 == 1)
    else if (op1 == 0 || op1 == 1) {
        uint32_t b7_4 = (w >> 4) & 0xFu;
        uint32_t b24_20 = (w >> 20) & 0x1Fu;

        // 7a. MOVW / MOVT (op1 == 1, b24_20 == 0x10 MOVW or 0x14 MOVT)
        if (op1 == 1 && (b24_20 == 0x10u || b24_20 == 0x14u)) {
            int rd = (int)((w >> 12) & 0xF);
            uint16_t imm16 = (uint16_t)(((w >> 4) & 0xF000u) | (w & 0xFFFu));
            emit(e, (b24_20 == 0x10u) ? a64_movz_w(rd, imm16, 0) : a64_movk_w(rd, imm16, 1));
            ok = 1;
        }
        // 7b. Hints / NOP / YIELD / WFE / WFI / SEV (op1 == 1, b24_20 == 0x12, (w>>16)&0xF == 0)
        else if (op1 == 1 && b24_20 == 0x12u && ((w >> 16) & 0xFu) == 0) {
            emit(e, a64_nop()); ok = 1;
        }
        // 7c. MSR imm (op1 == 1, (b24_20 & 0x1B) == 0x12, mask != 0)
        else if (op1 == 1 && (b24_20 & 0x1Bu) == 0x12u && ((w >> 16) & 0xFu) != 0) {
            uint32_t rot = ((w >> 8) & 0xFu) * 2;
            uint32_t imm8 = w & 0xFFu;
            uint32_t imm = rot ? ((imm8 >> rot) | (imm8 << (32 - rot))) : imm8;
            uint32_t mask = (w >> 16) & 0xFu;
            if (mask & 8) { emit_mov_imm32(e, REG_X15, imm & 0xF0000000u); emit(e, a64_msr_nzcv(REG_X15)); }
            ok = 1;
        }
        // 7d. Multiply & Exclusives & Acquire/Release (op1 == 0, b7_4 == 9)
        else if (op1 == 0 && b7_4 == 9) {
            uint32_t op = (w >> 20) & 0x1Fu;
            if (op <= 3) { // MUL (0/1) / MLA (2/3)
                int rd = (int)((w >> 16) & 0xF), ra = (int)((w >> 12) & 0xF), rm = (int)((w >> 8) & 0xF), rn = (int)(w & 0xF);
                int S = (int)(op & 1);
                emit(e, a64_madd(0, rd, rn, rm, (op >= 2) ? ra : REG_ZR));
                if (S) {
                    emit(e, a64_mrs_nzcv(REG_X25));
                    emit(e, a64_sub_imm(0, 1, REG_ZR, rd, 0, 0));
                    emit_merge_nz_with_cv_in_x25(e);
                }
                ok = 1;
            } else if (op == 6) { // MLS
                int rd = (int)((w >> 16) & 0xF), ra = (int)((w >> 12) & 0xF), rm = (int)((w >> 8) & 0xF), rn = (int)(w & 0xF);
                emit(e, a64_msub(0, rd, rn, rm, ra));
                ok = 1;
            } else if (op == 4) { // UMAAL: RdLo, RdHi = Rn*Rm + RdLo + RdHi (unsigned 64-bit)
                int rdhi = (int)((w >> 16) & 0xF), rdlo = (int)((w >> 12) & 0xF), rm = (int)((w >> 8) & 0xF), rn = (int)(w & 0xF);
                emit(e, a64_umaddl(REG_X15, rn, rm, REG_ZR));
                emit(e, a64_add_uxtw(REG_X15, REG_X15, rdlo));
                emit(e, a64_add_uxtw(REG_X15, REG_X15, rdhi));
                emit(e, a64_mov_w(rdlo, REG_X15));
                emit(e, a64_ubfm(1, rdhi, REG_X15, 32, 63));
                ok = 1;
            } else if (op >= 8 && op <= 15) { // UMULL(8/9), UMLAL(10/11), SMULL(12/13), SMLAL(14/15)
                int rdhi = (int)((w >> 16) & 0xF), rdlo = (int)((w >> 12) & 0xF), rm = (int)((w >> 8) & 0xF), rn = (int)(w & 0xF);
                int is_s = (op >= 12), is_acc = (op & 2) != 0, S = (int)(op & 1);
                if (is_acc) {
                    emit(e, a64_mov_w(REG_X16, rdlo));
                    emit(e, a64_bfm(1, REG_X16, rdhi, 32, 31));
                    emit(e, is_s ? a64_smaddl(REG_X15, rn, rm, REG_X16) : a64_umaddl(REG_X15, rn, rm, REG_X16));
                } else {
                    emit(e, is_s ? a64_smaddl(REG_X15, rn, rm, REG_ZR) : a64_umaddl(REG_X15, rn, rm, REG_ZR));
                }
                emit(e, a64_mov_w(rdlo, REG_X15));
                emit(e, a64_ubfm(1, rdhi, REG_X15, 32, 63));
                if (S) {
                    emit(e, a64_mrs_nzcv(REG_X25));
                    emit(e, a64_sub_imm(1, 1, REG_ZR, REG_X15, 0, 0)); // sets N,Z from 64-bit result
                    emit_merge_nz_with_cv_in_x25(e);
                }
                ok = 1;
            } else if (op >= 0x18u && op <= 0x1Fu) { // Exclusives & Acquire/Release (LDREX/STREX/LDAEX/STLEX/LDA/STL)
                int rn = (int)((w >> 16) & 0xF), rt = (int)((w >> 12) & 0xF), rm = (int)(w & 0xF);
                int is_load = (int)(op & 1);
                int sz_code = (int)((op >> 1) & 3); // 0=word, 1=double, 2=byte, 3=half
                // ARMv8 A32 sync primitives (bits 27:24=0001, 23=1, 7:4=1001):
                //   bit 11:8 = 0xF: LDREX/STREX (no acq/rel)
                //   bit 11:8 = 0xE: LDAEX/STLEX (acq/rel exclusive)
                //   bit 11:8 = 0xC: LDA/STL (acquire/release non-exclusive!)
                uint32_t b11_8 = (w >> 8) & 0xFu;
                emit(e, a64_add_uxtw(REG_X15, REG_BASE, rn));
                if (b11_8 == 0xCu && sz_code != 1) { // LDA / STL
                    int sz = (sz_code == 0) ? 2 : (sz_code == 2) ? 0 : 1;
                    if (is_load) emit(e, a64_ldar(sz, rt, REG_X15));
                    else         emit(e, a64_stlr(sz, rm, REG_X15));
                    ok = 1;
                } else if (b11_8 == 0xFu || b11_8 == 0xEu) {
                    // Emit acquire/release exclusives (LDAXR/STLXR) for plain LDREX/STREX too:
                    // ARM32 games tuned for Cortex-A57 (e.g. sead::mc::JobQueue spinlocks) omit
                    // the acquire DMB after STREX, which Apple Silicon's deeper OOO window can
                    // speculate past and read stale critical-section state.
                    int ord = 1;
                    if (sz_code == 1) { // LDREXD / STREXD / LDAEXD / STLEXD
                        if (is_load) {
                            emit(e, a64_ldxr(3, ord, REG_X16, REG_X15));
                            emit(e, a64_mov_w(rt, REG_X16));
                            emit(e, a64_ubfm(1, rt + 1, REG_X16, 32, 63));
                        } else {
                            emit(e, a64_mov_w(REG_X16, rm));
                            emit(e, a64_bfm(1, REG_X16, rm + 1, 32, 31));
                            emit(e, a64_stxr(3, ord, rt, REG_X16, REG_X15));
                        }
                        ok = 1;
                    } else {
                        int sz = (sz_code == 0) ? 2 : (sz_code == 2) ? 0 : 1;
                        if (is_load) emit(e, a64_ldxr(sz, ord, rt, REG_X15));
                        else         emit(e, a64_stxr(sz, ord, rt, rm, REG_X15));
                        ok = 1;
                    }
                }
            }
        }
        // 7e. Extra Load/Store: LDRH/STRH/LDRSB/LDRSH/LDRD/STRD (op1 == 0, (b7_4 & 9) == 9 && b7_4 != 9)
        else if (op1 == 0 && (b7_4 & 9u) == 9u && b7_4 != 9u) {
            int P = (int)((w >> 24) & 1), U = (int)((w >> 23) & 1), I = (int)((w >> 22) & 1);
            int W = (int)((w >> 21) & 1), L = (int)((w >> 20) & 1);
            int rn = (int)((w >> 16) & 0xF), rt = (int)((w >> 12) & 0xF);
            int op2 = (int)((w >> 5) & 3); // 1=H, 2=SB/D, 3=SH/D
            int wb = (!P) || W;
            if (!(P == 0 && W == 1)) {
                int rn_reg = read_reg(e, rn, REG_X15, 8);
                uint32_t imm8 = ((w >> 4) & 0xF0u) | (w & 0xFu);
                int rm = (int)(w & 0xF);
                if (P) {
                    if (I) {
                        if (imm8 == 0) emit(e, a64_mov_w(REG_X15, rn_reg));
                        else if (U) emit(e, a64_add_imm(0, 0, REG_X15, rn_reg, imm8, 0));
                        else        emit(e, a64_sub_imm(0, 0, REG_X15, rn_reg, imm8, 0));
                    } else {
                        if (U) emit(e, a64_add_reg(0, 0, REG_X15, rn_reg, rm, 0, 0));
                        else   emit(e, a64_sub_reg(0, 0, REG_X15, rn_reg, rm, 0, 0));
                    }
                } else {
                    if (rn_reg != REG_X15) emit(e, a64_mov_w(REG_X15, rn_reg));
                }
                if (wb && rn != 15) {
                    if (!P) {
                        if (I) {
                            if (U) emit(e, a64_add_imm(0, 0, REG_X17, REG_X15, imm8, 0));
                            else   emit(e, a64_sub_imm(0, 0, REG_X17, REG_X15, imm8, 0));
                        } else {
                            if (U) emit(e, a64_add_reg(0, 0, REG_X17, REG_X15, rm, 0, 0));
                            else   emit(e, a64_sub_reg(0, 0, REG_X17, REG_X15, rm, 0, 0));
                        }
                    } else {
                        emit(e, a64_mov_w(REG_X17, REG_X15));
                    }
                }
                if (L == 0 && op2 == 1) { // STRH
                    emit(e, a64_str_uxtw(1, rt, REG_BASE, REG_X15));
                    if (wb && rn != 15) emit(e, a64_mov_w(rn, REG_X17));
                    ok = 1;
                } else if (L == 1 && op2 == 1) { // LDRH
                    emit(e, a64_ldr_uxtw(1, rt, REG_BASE, REG_X15));
                    if (wb && rn != 15 && rn != rt) emit(e, a64_mov_w(rn, REG_X17));
                    ok = 1;
                } else if (L == 1 && op2 == 2) { // LDRSB
                    emit(e, a64_ldrsb_uxtw(rt, REG_BASE, REG_X15));
                    if (wb && rn != 15 && rn != rt) emit(e, a64_mov_w(rn, REG_X17));
                    ok = 1;
                } else if (L == 1 && op2 == 3) { // LDRSH
                    emit(e, a64_ldrsh_uxtw(rt, REG_BASE, REG_X15));
                    if (wb && rn != 15 && rn != rt) emit(e, a64_mov_w(rn, REG_X17));
                    ok = 1;
                } else if (L == 0 && op2 == 2) { // LDRD
                    emit(e, a64_add_uxtw(REG_X15, REG_BASE, REG_X15));
                    emit(e, a64_ldr_uimm(2, REG_X16, REG_X15, 0));
                    emit(e, a64_ldr_uimm(2, rt + 1, REG_X15, 4));
                    emit(e, a64_mov_w(rt, REG_X16));
                    if (wb && rn != 15 && rn != rt && rn != rt + 1) emit(e, a64_mov_w(rn, REG_X17));
                    ok = 1;
                } else if (L == 0 && op2 == 3) { // STRD
                    emit(e, a64_add_uxtw(REG_X15, REG_BASE, REG_X15));
                    emit(e, a64_str_uimm(2, rt, REG_X15, 0));
                    emit(e, a64_str_uimm(2, rt + 1, REG_X15, 4));
                    if (wb && rn != 15) emit(e, a64_mov_w(rn, REG_X17));
                    ok = 1;
                }
            }
        }
        // 7f. Misc instructions (op1 == 0, (b24_20 & 0x19) == 0x10): BX, BLX, CLZ, MRS, MSR, halfword muls
        else if (op1 == 0 && (b24_20 & 0x19u) == 0x10u && ((w >> 7) & 1) == 0) {
            uint32_t op = (w >> 21) & 3u;
            uint32_t op2 = (w >> 4) & 7u;
            int rd = (int)((w >> 12) & 0xF), rm = (int)(w & 0xF);
            if (op == 1 && op2 == 1) { // BX Rm
                int r = read_reg(e, rm, REG_X17, 8);
                emit_indirect_branch(e, r, e->calls ? CALL : rm == 14 ? RETURN : JUMP);
                ok = 1;
            } else if (op == 1 && op2 == 3) { // BLX Rm
                int r = read_reg(e, rm, REG_X17, 8);
                if (r != REG_X17) emit(e, a64_mov_w(REG_X17, r)); // read BEFORE clobbering w14 (in case blx lr!)
                emit_load_guest_pc(e, 14, e->cur_off + 4);
                emit_indirect_branch(e, REG_X17, CALL);
                ok = 1;
            } else if (op == 3 && op2 == 1) { // CLZ Rd, Rm
                emit(e, a64_clz_w(rd, rm));
                ok = 1;
            } else if ((op == 0 || op == 2) && op2 == 0) { // MRS Rd, APSR
                emit(e, a64_mrs_nzcv(rd));
                emit(e, a64_log_reg(0, 1 /*orr*/, 0, rd, rd, REG_QGE, 0, 0));
                ok = 1;
            } else if (op2 == 4 && op < 3 && cond == 0xEu && ((w >> 8) & 0xDu) == 0) {
                // ARMv8 A32 CRC32{C}{B,H,W} Rd, Rn, Rm -> AArch64 CRC32{C}{B,H,W} Wd, Wn, Wm
                int rn = (int)((w >> 16) & 0xF);
                uint32_t c_bit = (w >> 9) & 1u;
                emit(e, 0x1AC04000u | (c_bit << 12) | (op << 10) | ((uint32_t)rm << 16) | ((uint32_t)rn << 5) | (uint32_t)rd);
                ok = 1;
            } else if ((op == 1 || op == 3) && op2 == 0) { // MSR APSR, Rm
                uint32_t mask = (w >> 16) & 0xFu;
                if (mask & 8) {
                    emit(e, a64_msr_nzcv(rm));
                    // Q bit (bit 27)
                    emit(e, a64_ubfm(0, REG_X15, rm, 27, 27));
                    emit(e, a64_bfm(0, REG_QGE, REG_X15, 5, 0)); // bit 27: immr=32-27=5
                }
                if (mask & 4) { // GE[3:0] (bits 19:16)
                    emit(e, a64_ubfm(0, REG_X15, rm, 16, 19));
                    emit(e, a64_bfm(0, REG_QGE, REG_X15, 16, 3));
                }
                ok = 1;
            }
        }
        // 7g. Halfword multiplies: SMLAxy, SMLAWy, SMULWy, SMLALxy, SMULxy (op1 == 0, (b24_20 & 0x19) == 0x10, bit7==1, bit4==0)
        else if (op1 == 0 && (b24_20 & 0x19u) == 0x10u && ((w >> 7) & 1) == 1 && ((w >> 4) & 1) == 0) {
            uint32_t op = (w >> 21) & 3u;
            int rd = (int)((w >> 16) & 0xF), ra = (int)((w >> 12) & 0xF), rm = (int)((w >> 8) & 0xF), rn = (int)(w & 0xF);
            int M = (int)((w >> 6) & 1), N = (int)((w >> 5) & 1);
            if (op == 0 || op == 3) { // SMLAxy (0) / SMULxy (3)
                emit(e, a64_sbfm(0, REG_X15, rn, N ? 16 : 0, N ? 31 : 15));
                emit(e, a64_sbfm(0, REG_X16, rm, M ? 16 : 0, M ? 31 : 15));
                emit(e, a64_madd(0, rd, REG_X15, REG_X16, (op == 0) ? ra : REG_ZR));
                ok = 1;
            } else if (op == 1) { // SMLAWy (N==0) / SMULWy (N==1)
                emit(e, a64_sbfm(1, REG_X16, rm, M ? 16 : 0, M ? 31 : 15)); // sign-ext 16->64
                emit(e, a64_sbfm(1, REG_X15, rn, 0, 31));                  // sign-ext 32->64
                emit(e, a64_madd(1, REG_X15, REG_X15, REG_X16, REG_ZR));
                emit(e, a64_sbfm(1, REG_X15, REG_X15, 16, 47));
                if (N == 0) emit(e, a64_add_reg(0, 0, rd, REG_X15, ra, 0, 0));
                else        emit(e, a64_mov_w(rd, REG_X15));
                ok = 1;
            } else if (op == 2) { // SMLALxy
                emit(e, a64_sbfm(0, REG_X15, rn, N ? 16 : 0, N ? 31 : 15));
                emit(e, a64_sbfm(0, REG_X16, rm, M ? 16 : 0, M ? 31 : 15));
                emit(e, a64_mov_w(REG_X17, ra));
                emit(e, a64_bfm(1, REG_X17, rd, 32, 31));
                emit(e, a64_smaddl(REG_X15, REG_X15, REG_X16, REG_X17));
                emit(e, a64_mov_w(ra, REG_X15));
                emit(e, a64_ubfm(1, rd, REG_X15, 32, 63));
                ok = 1;
            }
        }
        // 7h. Standard Data Processing (ALU: imm, reg, reg-shifted-reg)
        else {
            uint32_t alu = (w >> 21) & 0xFu;
            int S = (int)((w >> 20) & 1);
            int rn = (int)((w >> 16) & 0xF), rd = (int)((w >> 12) & 0xF);
            int is_cmp = (alu >= 8 && alu <= 11);
            int is_mov = (alu == 13 || alu == 15);
            int is_log = (alu == 0 || alu == 1 || alu == 8 || alu == 9 || alu == 12 || alu == 13 || alu == 14 || alu == 15);
            if (!is_cmp || S == 1) { // tst/teq/cmp/cmn with S==0 were misc ops handled above
                int want_c = (S && is_log);
                if (want_c) emit(e, a64_mrs_nzcv(REG_X25));

                int is_reg_sh = (op1 == 0 && ((w >> 4) & 1) == 1 && ((w >> 7) & 1) == 0);
                // Compute operand2 into REG_X16 (and update x25[29] if want_c)
                if (op1 == 1) {
                    uint32_t rot = ((w >> 8) & 0xFu) * 2;
                    uint32_t imm8 = w & 0xFFu;
                    uint32_t imm = rot ? ((imm8 >> rot) | (imm8 << (32 - rot))) : imm8;
                    emit_mov_imm32(e, REG_X16, imm);
                    if (want_c && rot != 0) {
                        uint32_t cbit = (imm >> 31) & 1u;
                        emit(e, a64_movz_w(REG_X15, (uint16_t)cbit, 0));
                        emit(e, a64_bfm(0, REG_X25, REG_X15, 3, 0));
                    }
                } else {
                    int rm = (int)(w & 0xF);
                    int sht = (int)((w >> 5) & 3);
                    int sh = is_reg_sh ? (int)((w >> 8) & 0xF) : (int)((w >> 7) & 0x1F);
                    emit_shift_reg(e, rm, sht, is_reg_sh, sh, want_c);
                }

                int rn_reg = is_mov ? REG_ZR : read_reg(e, rn, REG_X15, is_reg_sh ? 12 : 8);
                int dst = is_cmp ? REG_ZR : (rd == 15 ? REG_X17 : rd);

                switch (alu) {
                case 0:  emit(e, a64_log_reg(0, S ? 3u : 0u, 0, dst, rn_reg, REG_X16, 0, 0)); break; // AND
                case 1:  emit(e, a64_log_reg(0, 2u, 0, dst, rn_reg, REG_X16, 0, 0));
                         if (S) emit(e, a64_sub_imm(0, 1, REG_ZR, dst, 0, 0)); break;                // EOR
                case 2:  emit(e, a64_sub_reg(0, S, dst, rn_reg, REG_X16, 0, 0)); break;              // SUB
                case 3:  emit(e, a64_sub_reg(0, S, dst, REG_X16, rn_reg, 0, 0)); break;              // RSB
                case 4:  emit(e, a64_add_reg(0, S, dst, rn_reg, REG_X16, 0, 0)); break;              // ADD
                case 5:  emit(e, a64_adc(0, S, dst, rn_reg, REG_X16)); break;                        // ADC
                case 6:  emit(e, a64_sbc(0, S, dst, rn_reg, REG_X16)); break;                        // SBC
                case 7:  emit(e, a64_sbc(0, S, dst, REG_X16, rn_reg)); break;                        // RSC
                case 8:  emit(e, a64_log_reg(0, 3u, 0, REG_ZR, rn_reg, REG_X16, 0, 0)); break;       // TST
                case 9:  emit(e, a64_log_reg(0, 2u, 0, REG_X16, rn_reg, REG_X16, 0, 0));
                         emit(e, a64_sub_imm(0, 1, REG_ZR, REG_X16, 0, 0)); break;                   // TEQ
                case 10: emit(e, a64_sub_reg(0, 1, REG_ZR, rn_reg, REG_X16, 0, 0)); break;           // CMP
                case 11: emit(e, a64_add_reg(0, 1, REG_ZR, rn_reg, REG_X16, 0, 0)); break;           // CMN
                case 12: emit(e, a64_log_reg(0, 1u, 0, dst, rn_reg, REG_X16, 0, 0));
                         if (S) emit(e, a64_sub_imm(0, 1, REG_ZR, dst, 0, 0)); break;                // ORR
                case 13: emit(e, a64_mov_w(dst, REG_X16));
                         if (S) emit(e, a64_sub_imm(0, 1, REG_ZR, dst, 0, 0)); break;                // MOV
                case 14: emit(e, a64_log_reg(0, S ? 3u : 0u, 1, dst, rn_reg, REG_X16, 0, 0)); break; // BIC
                case 15: emit(e, a64_mvn_w(dst, REG_X16));
                         if (S) emit(e, a64_sub_imm(0, 1, REG_ZR, dst, 0, 0)); break;                // MVN
                }
                if (want_c) emit_merge_nz_with_cv_in_x25(e);
                if (!is_cmp && rd == 15) emit_indirect_branch(e, REG_X17, JUMP);
                ok = 1;
            }
        }
    }

    if (!ok) {
        if (has_cond) { e->len = cond_br; has_cond = 0; } // conditional fallback: wrap fallback in cond!
        if (cond != 0xEu) { cond_br = e->len; emit(e, 0); has_cond = 1; }
        emit_fallback(e, w);
    } else {
        e->n_lowered++;
    }

    if (has_cond) {
        int32_t skip = (int32_t)(e->len - cond_br);
        e->code[cond_br] = a64_bcond((int)(cond ^ 1), skip);
    }
}

// ---- Minimal LZ4 block decompressor (for reading raw Switch NSOs directly) ----
static int lz4_decompress(const uint8_t *src, size_t src_sz, uint8_t *dst, size_t dst_sz) {
    size_t si = 0, di = 0;
    while (si < src_sz) {
        uint8_t tok = src[si++];
        size_t lit = tok >> 4;
        if (lit == 15) {
            uint8_t b;
            do { if (si >= src_sz) return -1; b = src[si++]; lit += b; } while (b == 255);
        }
        if (si + lit > src_sz || di + lit > dst_sz) return -1;
        memcpy(dst + di, src + si, lit);
        si += lit; di += lit;
        if (si >= src_sz) break;
        if (si + 2 > src_sz) return -1;
        uint16_t off = (uint16_t)(src[si] | (src[si + 1] << 8));
        si += 2;
        if (off == 0 || off > di) return -1;
        size_t mlen = (tok & 0xFu) + 4;
        if ((tok & 0xFu) == 15) {
            uint8_t b;
            do { if (si >= src_sz) return -1; b = src[si++]; mlen += b; } while (b == 255);
        }
        if (di + mlen > dst_sz) return -1;
        for (size_t k = 0; k < mlen; k++) dst[di + k] = dst[di - off + k];
        di += mlen;
    }
    return di == dst_sz ? 0 : -1;
}

static uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }

static void translate_text(emit_t *e, const uint8_t *text, uint32_t size, uint32_t base, uint32_t *table) {
    free(e->code);
    free(e->fix);
    *e = (emit_t){.text_size = size, .base = base};
    for (int i = 0; i < HEADER; i++) emit(e, a64_nop());
    for (uint32_t i = 0; i < size / 4; i++) {
        e->cur_off = i * 4;
        e->calls = i && rd32(text + i * 4 - 4) == MOV_LR_PC;
        table[i] = (uint32_t)(e->len * 4);
        translate_insn(e, rd32(text + i * 4));
    }
    emit(e, 0xD4200000u);
    for (size_t k = 0; k < e->nfix; k++) {
        uint32_t at = e->fix[k].tr_idx;
        int32_t delta = (int32_t)(table[e->fix[k].guest_target >> 2] / 4 - at);
        if (delta < -(1 << 25) || delta >= (1 << 25)) { fprintf(stderr, "a32: a branch out of range\n"); exit(1); }
        e->code[at] = a64_b(delta) | e->fix[k].link << 31;
    }
}

// ---- What is code, where its functions start and where its jump tables lead: followed from every address something holds
enum { START = 1, CODE = 2 };
typedef struct {
    const uint8_t *img;
    uint32_t size, words;   // the image's, the code's
    uint8_t *is;            // START | CODE, by word
    uint32_t *todo, ntodo;
    uint32_t *jumps, njumps, capjumps;  // { word of the jump, count, words it leads to }
} Scan;

static void found(Scan *s, uint32_t addr, int start) {
    uint32_t i = addr / 4;
    if (addr & 3 || i >= s->words) return;
    if (start) s->is[i] |= START;
    if (s->is[i] & CODE) return;
    s->is[i] |= CODE;
    s->todo[s->ntodo++] = i;
}

static void jump_word(Scan *s, uint32_t v) {
    if (s->njumps == s->capjumps) s->jumps = realloc(s->jumps, (s->capjumps = s->capjumps * 2 + 1024) * 4);
    if (!s->jumps) { fprintf(stderr, "a32: out of memory\n"); exit(1); }
    s->jumps[s->njumps++] = v;
}

static uint32_t imm12(uint32_t w) {
    uint32_t rot = (w >> 8 & 15) * 2, v = w & 0xFF;
    return rot ? v >> rot | v << (32 - rot) : v;
}

// add rB, pc, #table ; ldr rI, [rI, rB] ; add pc, rI, rB: offsets from the table, which ends before the first place it leads to
static void jump_table(Scan *s, uint32_t i, uint32_t w) {
    uint32_t a = w >> 16 & 15, b = w & 15, table = 0;
    for (uint32_t k = 1; k <= 32 && k <= i && !table; k++) {
        uint32_t v = rd32(s->img + (i - k) * 4);
        if ((v & 0x0FFF0000) == 0x028F0000 && ((v >> 12 & 15) == a || (v >> 12 & 15) == b)) table = (i - k) * 4 + 8 + imm12(v);
    }
    if (!table) return;
    uint32_t end = s->words * 4, at = s->njumps;
    jump_word(s, i);
    jump_word(s, 0);
    for (uint32_t t = table; t < end; t += 4) {
        uint32_t to = table + rd32(s->img + t);
        if (to & 3 || to >= s->words * 4) break;
        if (to > table && to < end) end = to;
        found(s, to, 0);
        jump_word(s, to / 4);
        s->jumps[at + 1]++;
    }
}

// The SDK's divisions jump into an unrolled loop: add r, pc, #end ; sub r, r, n, lsl #2 (or not) ; sub r, r, n, lsl #3 ; bx r
static void division(Scan *s, uint32_t i, uint32_t r) {
    uint32_t step = 0, at = s->njumps;
    for (uint32_t k = 1; k <= 6 && k <= i; k++) {
        uint32_t v = rd32(s->img + (i - k) * 4);
        if ((v & 0xFFFFFE70) == (0xE0400000 | r << 16 | r << 12)) step += 1u << (v >> 7 & 31);
        else if ((v & 0xFFFFF000) == (0xE28F0000 | r << 12) && step) {
            jump_word(s, i);
            jump_word(s, 0);
            for (uint32_t n = 0, to = (i - k) * 4 + 8 + imm12(v); n < 32 && to > i * 4; n++, to -= step) {
                found(s, to, 0);
                jump_word(s, to / 4);
                s->jumps[at + 1]++;
            }
            return;
        }
    }
}

static void follow(Scan *s, uint32_t i) {
    for (;; i++) {
        uint32_t w = rd32(s->img + i * 4), pc = i * 4 + 8;
        int always = w >> 28 == 14, leaves = 0, calls = i && rd32(s->img + i * 4 - 4) == MOV_LR_PC;
        if (w >> 28 != 15) {
            if ((w & 0x0E000000) == 0x0A000000) {  // b, bl
                found(s, pc + (uint32_t)((int32_t)(w << 8) >> 6), w >> 24 & 1 || calls);
                leaves = !(w >> 24 & 1 || calls);
            } else if ((w & 0x0FFFFFF0) == 0x012FFF10) {  // bx
                if (always) division(s, i, w & 15);
                leaves = !calls;
            }
            else if ((w & 0x0E108000) == 0x08108000) leaves = 1;                // ldm { pc }
            else if ((w & 0x0C10F000) == 0x0410F000 && (w & 0x02000010) != 0x02000010) leaves = 1;  // ldr pc
            else if ((w & 0x0FF0FFF0) == 0x0080F000) { jump_table(s, i, w); leaves = 1; }
            else if ((w & 0x0FE0F000) == 0x01A0F000 && (w & 0x90) != 0x90) leaves = 1;  // mov pc
            else if ((w & 0x0FF00FF0) == 0x00800000 && ((w & 15) == 15 || (w >> 16 & 15) == 15)) {
                // add r, pc, r: an address of the module, whose offset a ldr r, [pc, #n] before it reads
                uint32_t r = (w & 15) == 15 ? w >> 16 & 15 : w & 15;
                for (uint32_t k = 1; k <= 256 && k <= i; k++) {
                    uint32_t v = rd32(s->img + (i - k) * 4), at = (i - k) * 4 + 8;
                    if ((v & 0x0F7F0000) != 0x051F0000 || (v >> 12 & 15) != r) continue;
                    at += v >> 23 & 1 ? v & 0xFFF : 0u - (v & 0xFFF);
                    if (at < s->words * 4) found(s, pc + rd32(s->img + at), 1);
                    break;
                }
            }
        }
        if ((leaves && always) || i + 1 >= s->words || s->is[i + 1] & CODE) return;
        s->is[i + 1] |= CODE;
    }
}

static void scan(Scan *s) {
    uint32_t dyn[40] = {0}, mod0 = rd32(s->img + 4), word = mod0 + rd32(s->img + mod0 + 4);
    for (; word + 8 <= s->size && rd32(s->img + word); word += 8)
        if (rd32(s->img + word) < 40) dyn[rd32(s->img + word)] = rd32(s->img + word + 4);
    found(s, dyn[12], 1);  // DT_INIT, DT_FINI
    found(s, dyn[13], 1);
    uint32_t nsyms = dyn[4] ? rd32(s->img + dyn[4] + 4) : 0;  // DT_HASH
    for (uint32_t i = 0; i < nsyms; i++) {  // (type 2, or 0: hand-written assembly names its functions without a type)
        const uint8_t *sym = s->img + dyn[6] + 16 * i;
        if (!(sym[12] & 13) && (sym[14] || sym[15])) found(s, rd32(sym + 4), 1);
    }
    for (int k = 0; k < 2; k++) {  // DT_REL, DT_JMPREL: every address the module holds
        uint32_t at = dyn[k ? 23 : 17], n = dyn[k ? 2 : 18] / 8;
        for (uint32_t i = 0; i < n; i++) {
            uint32_t where = rd32(s->img + at + 8 * i);
            if (s->img[at + 8 * i + 4] == 23 && where + 4 <= s->size) found(s, rd32(s->img + where), 1);
        }
    }
    while (s->ntodo) follow(s, s->todo[--s->ntodo]);
}

static uint32_t up(uint32_t v, uint32_t to) { return (v + to - 1) & ~(to - 1); }

int main(int argc, char **argv) {
    if (argc != 4) { fprintf(stderr, "usage: a32 <in.nso> <out.nso> <address of the module, hex>\n"); return 1; }
    FILE *f = fopen(argv[1], "rb");
    if (!f) { perror(argv[1]); return 1; }
    fseek(f, 0, SEEK_END);
    size_t len = (size_t)ftell(f);
    rewind(f);
    uint8_t *nso = malloc(len);
    if (!nso || fread(nso, 1, len, f) != len || len < 0x100 || memcmp(nso, "NSO0", 4)) { fprintf(stderr, "%s: not an NSO\n", argv[1]); return 1; }
    fclose(f);
    uint32_t at[3], size[3], end = 0;
    for (int i = 0; i < 3; i++) {
        at[i] = rd32(nso + 0x14 + i * 0x10);
        size[i] = rd32(nso + 0x18 + i * 0x10);
        if (size[i] > 1u << 28 || at[i] < end) { fprintf(stderr, "%s: segments\n", argv[1]); return 1; }
        end = at[i] + size[i];
    }
    uint8_t *img = calloc(1, end + 4);
    for (int i = 0; i < 3; i++) {
        uint32_t from = rd32(nso + 0x10 + i * 0x10), packed = rd32(nso + 0x60 + i * 4);
        int lz = rd32(nso + 0xC) >> i & 1;
        if (!lz) packed = size[i];
        if ((size_t)from + packed > len || (lz ? lz4_decompress(nso + from, packed, img + at[i], size[i]) : (memcpy(img + at[i], nso + from, size[i]), 0))) {
            fprintf(stderr, "%s: segment %d\n", argv[1], i);
            return 1;
        }
    }
    uint32_t base = (uint32_t)strtoull(argv[3], NULL, 16), words = size[0] / 4;
    uint32_t *table = malloc((size_t)words * 4 + 4);
    emit_t e = {0};
    translate_text(&e, img + at[0], size[0], 0, table);  // (for its size, which says where the 32-bit image goes)
    Scan s = {.img = img, .size = end, .words = words, .is = calloc(words + 1, 1), .todo = malloc((size_t)words * 4 + 4)};
    scan(&s);
    uint32_t text = (uint32_t)(e.len * 4), ro = up(text, 0x4000), K = up(ro + (words + s.njumps) * 4, 0x10000);
    translate_text(&e, img + at[0], size[0], base + K + at[0], table);
    e.code[1] = K + rd32(img + 4);  // MOD0
    e.code[2] = MAGIC;
    e.code[3] = K;
    e.code[4] = ro;
    e.code[5] = words;
    e.code[6] = s.njumps;
    for (uint32_t i = 0; i < s.njumps;) {
        s.jumps[i] = table[s.jumps[i] + 1] - 4;
        uint32_t n = s.jumps[i + 1];
        for (i += 2; n; n--, i++) s.jumps[i] = table[s.jumps[i]];
    }
    uint32_t ro_size = K + at[1] + size[1] - ro, head[3][3] = {{0x100, 0, text}, {0x100 + text, ro, ro_size}, {0x100 + text + ro_size, K + at[2], size[2]}};
    uint8_t *rodata = calloc(1, ro_size);
    uint32_t code = 0, starts = 0;
    for (uint32_t i = 0; i < words; i++) {
        table[i] |= s.is[i];
        code += s.is[i] >> 1;
        starts += s.is[i] & START;
    }
    memcpy(rodata, table, (size_t)words * 4);
    memcpy(rodata + words * 4, s.jumps, (size_t)s.njumps * 4);
    memcpy(rodata + K - ro, img, at[1] + size[1]);
    memset(nso + 0xC, 0, 4);
    for (int i = 0; i < 3; i++) {
        memcpy(nso + 0x10 + i * 0x10, head[i], 12);
        memcpy(nso + 0x60 + i * 4, &head[i][2], 4);
    }
    f = fopen(argv[2], "wb");
    if (!f || fwrite(nso, 1, 0x100, f) != 0x100 || fwrite(e.code, 1, text, f) != text || fwrite(rodata, 1, ro_size, f) != ro_size ||
        fwrite(img + at[2], 1, size[2], f) != size[2] || fclose(f)) { perror(argv[2]); return 1; }
    printf("%s: %u words, %u of code, %u functions, %u not known (constants), %#x -> %#x bytes, image at %#x\n", argv[2], words, code,
           starts, e.n_fallback, size[0], text, base + K);
    return 0;
}
