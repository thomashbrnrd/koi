// C++ exceptions across recompiled code (Smash's fighter scripts end their coroutines by throwing).
// The guest's own unwinder does the work: __cxa_throw -> _Unwind_RaiseException walks the guest stack (recompiled
// code keeps it as the original does: frames, saved x29 / x30) with the module's .eh_frame, runs the personality
// routines and picks a landing pad. Only its last step can't work as is: Registers_arm64::jumpto loads the registers
// and returns into the middle of a function, whose host frame is somewhere up the host stack.
// gen.py replaces jumpto with hle_libunwind_jumpto, which raises a host exception carrying the unwinder's register
// context. Every function with landing pads is wrapped in __try (gen.py LANDING_PRELUDE); rt_lp_filter picks the
// frame the pad belongs to, loads the registers, and the wrapper dispatches to the pad (an entry point of its own),
// on that frame's host stack. When the pad's code returns, the guest function has returned.
// Outside Windows there is no __try: each wrapper records a frame (cpu.h RtLanding, with a _setjmp) in a per-thread
// chain, and jumpto picks the frame by the same rule as the filter and _longjmps to it (the end of this file).
#include "../rt64.h"

#ifdef _WIN32
#include <windows.h>

#define RT_GUEST_UNWIND 0xE0475557u  // ('GUW')

// Registers_arm64 (libunwind): x0-x28, fp, lr, sp at 0xf8, pc at 0x100, then d0-d31 from 0x110
void hle_libunwind_jumpto(Cpu *c) {
    ULONG_PTR ctx = (ULONG_PTR)c->x[0];
    RaiseException(RT_GUEST_UNWIND, 0, 1, &ctx);
    LOG("FATAL: C++ exception: no recompiled frame takes the landing pad %llx (sp %llx)\n",
        (unsigned long long)LD64(c->x[0] + 0x100), (unsigned long long)LD64(c->x[0] + 0xf8));
    abort();
}

// The __except filter of a wrapped function [lo, hi) entered with guest sp sp0. Its frame is the one whose sp the
// pad expects: below sp0 for the function's own entry (a deeper recursion of it was entered at or below that sp), at
// or below sp0 for a landing pad's entry (the pad runs on the frame it lands in).
int rt_lp_filter(void *ep, uint64_t lo, uint64_t hi, uint64_t sp0, int pad, volatile uint64_t *lp, Cpu *c) {
    EXCEPTION_RECORD *r = ((EXCEPTION_POINTERS *)ep)->ExceptionRecord;
    if (r->ExceptionCode != RT_GUEST_UNWIND || r->NumberParameters < 1) return EXCEPTION_CONTINUE_SEARCH;
    uint64_t ctx = r->ExceptionInformation[0];
    uint64_t pc = LD64(ctx + 0x100), sp = LD64(ctx + 0xf8);
    if (pc < lo || pc >= hi || (pad ? sp > sp0 : sp >= sp0)) return EXCEPTION_CONTINUE_SEARCH;
    for (int i = 0; i < 30; i++) c->x[i] = LD64(ctx + 8 * i);
    c->x[30] = pc;
    c->sp = sp;
    for (int i = 0; i < 32; i++) c->v[i] = LD64(ctx + 0x110 + 8 * i);
    *lp = pc;
    return EXCEPTION_EXECUTE_HANDLER;
}
RtLanding **rt_landing_top(void) { return NULL; }  // (SEH instead)
#else
static __thread RtLanding *g_landing_top;
RtLanding **rt_landing_top(void) { return &g_landing_top; }

void hle_libunwind_jumpto(Cpu *c) {
    uint64_t ctx = c->x[0];
    uint64_t pc = LD64(ctx + 0x100), sp = LD64(ctx + 0xf8);
    // innermost first; frames entered below the target's are dropped with it (the pad's sp: below the function's
    // entry sp, as rt_lp_filter's rule for a function's own entry)
    for (RtLanding *f = g_landing_top; f; f = f->prev) {
        if (pc < f->lo || pc >= f->hi || sp >= f->sp0) continue;
        Cpu *t = f->cpu;
        for (int i = 0; i < 30; i++) t->x[i] = LD64(ctx + 8 * i);
        t->x[30] = pc;
        t->sp = sp;
        for (int i = 0; i < 32; i++) t->v[i] = LD64(ctx + 0x110 + 8 * i);
        f->pad = pc;
        g_landing_top = f;
        _longjmp(f->jb, 1);
    }
    LOG("FATAL: C++ exception: no recompiled frame takes the landing pad %llx (sp %llx)\n", (unsigned long long)pc,
        (unsigned long long)sp);
    abort();
}
#endif
