// nn::os fibers on host fibers.
//
// nn::os::SwitchToFiber ends in DispatchFiberContext(&from->context, &to->context): save the callee-saved registers
// on the current stack, store the stack pointer in *from, load *to's, restore, and return - into the other fiber.
// Recompiled code can't do that: its frames are host C frames, and after the guest stack switch the C function would
// still return to its own caller. So that one primitive runs on host fibers instead (os.h: Windows fibers, ucontext
// elsewhere; everything around it - fiber
// objects, the thread's current fiber, the start trampoline - stays the SDK's recompiled code):
//   - each guest context (the slot DispatchFiberContext is given) gets a host fiber with its own host stack, and
//     its own Cpu: worker threads can pick up a fiber another thread suspended, so a fiber's host frames must keep
//     using that fiber's guest registers, not those of the thread that first ran it;
//   - a thread's own context (switched away from when the thread first enters a fiber) is the thread converted to
//     a fiber, with the thread's Cpu;
//   - a new fiber starts from the frame FiberImplByHorizon::Initialize built on its stack (x0, x19-x30, d8-d15),
//     "returning" into its entry function;
//   - on every switch the per-thread registers (TLS pointers, the runtime thread) follow the host thread.
// Smash's job system (phx::Fiber) needs this.
#include "../rt64.h"

typedef struct FiberRec {
    uint64_t slot;  // guest address of the FiberContextForHorizon* the SDK passes
    OsFiber *host;  // host fiber (NULL until the context first runs)
    Cpu *cpu;       // the context's guest registers
    bool owned;     // (cpu allocated here; a thread's own context uses the Cpu in its KThread)
    struct FiberRec *next;
} FiberRec;

#define NBUCKET 1024
static FiberRec *buckets[NBUCKET];
static OsMutex recs_lock = OS_MUTEX_INIT;

static FiberRec *rec_of(uint64_t slot) {
    unsigned h = (unsigned)(slot >> 4) & (NBUCKET - 1);
    os_mutex_lock(&recs_lock);
    FiberRec *r = buckets[h];
    while (r && r->slot != slot) r = r->next;
    if (!r) {
        r = calloc(1, sizeof *r);
        r->slot = slot;
        r->next = buckets[h];
        buckets[h] = r;
    }
    os_mutex_unlock(&recs_lock);
    return r;
}

static void fiber_start(void *arg) {
    FiberRec *r = arg;
    RtLanding **top = rt_landing_top();  // (C++ exception frames outside Windows: a new fiber has none yet)
    if (top) *top = NULL;
    Cpu *c = r->cpu;
    uint64_t entry = c->x[30] & ~1ull;  // (SDK 22: bit 0 says a fresh frame; the SDK's dispatch clears it and returns there)
    c->pc = entry;
    guest_call(c, entry);  // (the SDK's fiber trampoline switches away for good; it never returns)
    FATAL("guest fiber %llx returned from its entry %llx\n", (unsigned long long)r->slot, (unsigned long long)entry);
}

static uint64_t marker(FiberRec *r) { return (uint64_t)(uintptr_t)r | 0x8000000000000001ull; }

// the thread-specific registers travel with the host thread, not with the fiber
static void adopt_thread(Cpu *to, const Cpu *from) {
    to->tpidr = from->tpidr;
    to->tpidrro = from->tpidrro;
    to->thread = from->thread;
    to->excl_addr = ~0ull;
}

// nn::os::detail::DispatchFiberContext(FiberContextForHorizon **from, FiberContextForHorizon **to)
#ifndef NX_CPU_NCE  // (NCE: the guest's own stack switch runs as it is)
HLE_FORCE("_ZN2nn2os6detail20DispatchFiberContextEPPNS1_22FiberContextForHorizonES4_", fiber_dispatch) {
    uint64_t from_slot = c->x[0], to_slot = c->x[1];
    FiberRec *from = rec_of(from_slot), *to = rec_of(to_slot);
    from->host = os_fiber_current();
    if (from->cpu != c) { if (from->owned) os_aligned_free(from->cpu); from->cpu = c; from->owned = false; }
    // (the hardware stores the stack pointer in *from; this marker - never dereferenced by the guest - tells a
    // suspended context from one InitializeFiber has set up afresh in the same FiberType)
    ST64(from_slot, marker(from));
    if (to->host && LD64(to_slot) != marker(to)) {  // re-initialized: the old host fiber is dead
        if (to->host != os_fiber_current()) os_fiber_delete(to->host);
        if (to->owned) os_aligned_free(to->cpu);
        to->host = NULL;
        to->cpu = NULL;
    }
    if (!to->host) {  // a new fiber: its first frame, as FiberImplByHorizon::Initialize laid it out
        uint64_t sp = LD64(to_slot);
        Cpu *n = os_aligned_alloc(sizeof(Cpu), 16);
        *n = *c;
        n->x[0] = LD64(sp);
        for (int i = 19; i <= 30; i++) n->x[i] = LD64(sp + 8 + 8 * (i - 19));
        for (int i = 8; i <= 15; i++) memcpy(&n->v[i], G2H(sp + 112 + 16 * (i - 8)), 16);
        n->sp = sp + 0xF0;
        to->cpu = n;
        to->owned = true;
        to->host = os_fiber_create(64ull << 20, fiber_start, to);
    }
    if (to == from) return;
    adopt_thread(to->cpu, c);
    RtLanding **top = rt_landing_top(), *mine = top ? *top : NULL;  // (this fiber's exception frames, unwind64.c)
    os_fiber_switch(to->host);
    if ((top = rt_landing_top())) *top = mine;  // (maybe on another host thread now)
    // back here when some thread switches to this context again; that thread has set our per-thread registers
}
#endif
