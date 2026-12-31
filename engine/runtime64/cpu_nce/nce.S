// NCE backend: the guest's AArch64 code runs natively (Apple arm64). The way in and out of it:
//   _nce_call(Cpu *c, uint64_t addr)  host -> guest: load c, call addr, store c back when it returns
//   _nce_gate                          guest -> host from a rewritten site (svc, cntpct, HLE entry; tools/nce/patch_nso.py)
//   _nce_hle_stubs[i]                  guest -> host function i (hle_register's addresses: imports bound to the host)
// All guest state crosses in the thread's Cpu (cpu.h): the TSD slot g_nce_kcpu holds it. Host code runs on the host
// stack (c->host_sp: where the innermost _nce_call left it), never on the guest's. x18 is never loaded or stored:
// the guest's x18 lives in a TSD slot (nce.c syncs it with c->x[18]), the real one belongs to the system.
// Gate ideas from d2r-mobile dm/host/entry.S (MIT, (c) 2026 jhaizhou).

#define C_SP 256
#define C_NZCV 272
#define C_HOST_SP 336
#define C_V 512

// x16 = this thread's Cpu (clobbers x17)
.macro CPU_OF_THREAD
    adrp x16, _g_nce_kcpu@PAGE
    ldr x16, [x16, _g_nce_kcpu@PAGEOFF]
    mrs x17, tpidrro_el0
    ldr x16, [x17, x16, lsl #3]
.endm

// guest x0-x15, x19-x30, sp (the caller's, after the push of x16 / x17), nzcv, v0-v31 -> Cpu at x16; then x19 = Cpu
// and sp = the host stack. On entry [sp] = the guest's x16, x17.
.macro SAVE_GUEST
    stp x0, x1, [x16, #0]
    stp x2, x3, [x16, #16]
    stp x4, x5, [x16, #32]
    stp x6, x7, [x16, #48]
    stp x8, x9, [x16, #64]
    stp x10, x11, [x16, #80]
    stp x12, x13, [x16, #96]
    stp x14, x15, [x16, #112]
    ldp x0, x1, [sp], #16
    stp x0, x1, [x16, #128]
    str x19, [x16, #152]
    stp x20, x21, [x16, #160]
    stp x22, x23, [x16, #176]
    stp x24, x25, [x16, #192]
    stp x26, x27, [x16, #208]
    stp x28, x29, [x16, #224]
    str x30, [x16, #240]
    mov x0, sp
    str x0, [x16, #C_SP]
    mrs x0, nzcv
    str x0, [x16, #C_NZCV]
    add x0, x16, #C_V
    stp q0, q1, [x0, #0]
    stp q2, q3, [x0, #32]
    stp q4, q5, [x0, #64]
    stp q6, q7, [x0, #96]
    stp q8, q9, [x0, #128]
    stp q10, q11, [x0, #160]
    stp q12, q13, [x0, #192]
    stp q14, q15, [x0, #224]
    stp q16, q17, [x0, #256]
    stp q18, q19, [x0, #288]
    stp q20, q21, [x0, #320]
    stp q22, q23, [x0, #352]
    stp q24, q25, [x0, #384]
    stp q26, q27, [x0, #416]
    stp q28, q29, [x0, #448]
    stp q30, q31, [x0, #480]
    mov x19, x16
    ldr x0, [x19, #C_HOST_SP]
    mov sp, x0
.endm

// Cpu at x19 -> every register but x18 (sp too), then ret to x30: what the host left in the Cpu is the guest's
// state from here on (svc results, a longjmp's sp and lr).
.macro RESUME_GUEST
    add x0, x19, #C_V
    ldp q0, q1, [x0, #0]
    ldp q2, q3, [x0, #32]
    ldp q4, q5, [x0, #64]
    ldp q6, q7, [x0, #96]
    ldp q8, q9, [x0, #128]
    ldp q10, q11, [x0, #160]
    ldp q12, q13, [x0, #192]
    ldp q14, q15, [x0, #224]
    ldp q16, q17, [x0, #256]
    ldp q18, q19, [x0, #288]
    ldp q20, q21, [x0, #320]
    ldp q22, q23, [x0, #352]
    ldp q24, q25, [x0, #384]
    ldp q26, q27, [x0, #416]
    ldp q28, q29, [x0, #448]
    ldp q30, q31, [x0, #480]
    ldr x0, [x19, #C_NZCV]
    msr nzcv, x0
    ldr x0, [x19, #C_SP]
    mov sp, x0
    ldp x0, x1, [x19, #0]
    ldp x2, x3, [x19, #16]
    ldp x4, x5, [x19, #32]
    ldp x6, x7, [x19, #48]
    ldp x8, x9, [x19, #64]
    ldp x10, x11, [x19, #80]
    ldp x12, x13, [x19, #96]
    ldp x14, x15, [x19, #112]
    ldp x16, x17, [x19, #128]
    ldp x20, x21, [x19, #160]
    ldp x22, x23, [x19, #176]
    ldp x24, x25, [x19, #192]
    ldp x26, x27, [x19, #208]
    ldp x28, x29, [x19, #224]
    ldr x30, [x19, #240]
    ldr x19, [x19, #152]
    ret
.endm

    .text
// A rewritten site: blr from its block (x30 = the block's return point; the guest's x29 / x30 at [sp]).
    .globl _nce_gate
    .p2align 2
_nce_gate:
    stp x16, x17, [sp, #-16]!
    CPU_OF_THREAD
    SAVE_GUEST
    mov x0, x19
    mov x1, x30
    bl _nce_gate_c
    RESUME_GUEST

// Host function i: reached by the guest's bl / blr through a GOT entry, x17 = i (IP1: free at a call).
    .globl _nce_hle_entry
    .p2align 2
_nce_hle_entry:
    stp x16, x17, [sp, #-16]!
    CPU_OF_THREAD
    SAVE_GUEST
    mov x0, x19
    bl _nce_hle_c
    RESUME_GUEST

// hle_register's addresses: 16 bytes apart, as HLE_BASE's in the IR backend (dispatch64.c MAX_HLE)
    .globl _nce_hle_stubs
    .p2align 4
_nce_hle_stubs:
    .set k, 0
    .rept 4096
    movz x17, #k
    b _nce_hle_entry
    brk #0
    brk #0
    .set k, k + 1
    .endr

// void nce_call(Cpu *c, uint64_t addr): the guest function at addr with c's registers; c gets them back when it
// returns. The host's callee-saved registers (x19-x28, x29, x30, d8-d15) and the outer c->host_sp stay in this frame.
    .globl _nce_call
    .p2align 2
_nce_call:
    stp x29, x30, [sp, #-176]!
    mov x29, sp
    stp x19, x20, [sp, #16]
    stp x21, x22, [sp, #32]
    stp x23, x24, [sp, #48]
    stp x25, x26, [sp, #64]
    stp x27, x28, [sp, #80]
    stp d8, d9, [sp, #96]
    stp d10, d11, [sp, #112]
    stp d12, d13, [sp, #128]
    stp d14, d15, [sp, #144]
    ldr x9, [x0, #C_HOST_SP]
    str x9, [sp, #160]
    mov x9, sp
    str x9, [x0, #C_HOST_SP]
    mov x19, x0
    mov x16, x1                  // (x16: IP0, free at a call)
    add x0, x19, #C_V
    ldp q0, q1, [x0, #0]
    ldp q2, q3, [x0, #32]
    ldp q4, q5, [x0, #64]
    ldp q6, q7, [x0, #96]
    ldp q8, q9, [x0, #128]
    ldp q10, q11, [x0, #160]
    ldp q12, q13, [x0, #192]
    ldp q14, q15, [x0, #224]
    ldp q16, q17, [x0, #256]
    ldp q18, q19, [x0, #288]
    ldp q20, q21, [x0, #320]
    ldp q22, q23, [x0, #352]
    ldp q24, q25, [x0, #384]
    ldp q26, q27, [x0, #416]
    ldp q28, q29, [x0, #448]
    ldp q30, q31, [x0, #480]
    ldr x0, [x19, #C_NZCV]
    msr nzcv, x0
    ldr x0, [x19, #C_SP]
    mov sp, x0
    ldp x0, x1, [x19, #0]
    ldp x2, x3, [x19, #16]
    ldp x4, x5, [x19, #32]
    ldp x6, x7, [x19, #48]
    ldp x8, x9, [x19, #64]
    ldp x10, x11, [x19, #80]
    ldp x12, x13, [x19, #96]
    ldp x14, x15, [x19, #112]
    ldr x17, [x19, #136]
    ldp x20, x21, [x19, #160]
    ldp x22, x23, [x19, #176]
    ldp x24, x25, [x19, #192]
    ldp x26, x27, [x19, #208]
    ldp x28, x29, [x19, #224]
    adr x30, _nce_return
    ldr x19, [x19, #152]
    br x16

// The guest function returned here (x16 / x17: free after a call).
    .globl _nce_return
    .p2align 2
_nce_return:
    stp x16, x17, [sp, #-16]!
    CPU_OF_THREAD
    SAVE_GUEST                   // (sp = c->host_sp: this _nce_call's frame)
    ldr x9, [sp, #160]
    str x9, [x19, #C_HOST_SP]
    ldp x19, x20, [sp, #16]
    ldp x21, x22, [sp, #32]
    ldp x23, x24, [sp, #48]
    ldp x25, x26, [sp, #64]
    ldp x27, x28, [sp, #80]
    ldp d8, d9, [sp, #96]
    ldp d10, d11, [sp, #112]
    ldp d12, d13, [sp, #128]
    ldp d14, d15, [sp, #144]
    ldp x29, x30, [sp], #176
    ret
