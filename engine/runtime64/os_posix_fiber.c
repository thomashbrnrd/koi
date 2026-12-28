// Host fibers of os.h on POSIX, by ucontext (a file of its own: macOS only declares the ucontext functions with
// _XOPEN_SOURCE, which hides much of the rest of the system's headers). Only nn::os fibers use them (hle/fiber64.c),
// so the cost of swapcontext (it also saves the signal mask: a system call) doesn't matter.
#ifndef _WIN32
#define _XOPEN_SOURCE 700
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#endif
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <ucontext.h>

#include "os.h"

#pragma clang diagnostic ignored "-Wdeprecated-declarations"  // (ucontext: deprecated on macOS, still works)

struct OsFiber {
    ucontext_t ctx;
    void (*fn)(void *);
    void *arg;
    void *stack;
    size_t stack_size;
};

static __thread OsFiber *g_current;  // (NULL: the thread hasn't become a fiber yet)

OsFiber *os_fiber_current(void) {
    if (!g_current) g_current = calloc(1, sizeof(OsFiber));  // (the thread itself: its context is saved on switch)
    return g_current;
}

static void fiber_entry(void) {
    OsFiber *f = os_fiber_current();
    f->fn(f->arg);
    fprintf(stderr, "FATAL: a host fiber returned\n");
    abort();
}

OsFiber *os_fiber_create(uint64_t stack_size, void (*fn)(void *), void *arg) {
    OsFiber *f = calloc(1, sizeof *f);
    f->fn = fn;
    f->arg = arg;
    f->stack_size = (size_t)stack_size;
    f->stack = mmap(NULL, f->stack_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (f->stack == MAP_FAILED) {
        fprintf(stderr, "FATAL: no memory for a %llu-byte fiber stack\n", (unsigned long long)stack_size);
        abort();
    }
    getcontext(&f->ctx);
    f->ctx.uc_stack.ss_sp = f->stack;
    f->ctx.uc_stack.ss_size = f->stack_size;
    f->ctx.uc_link = NULL;
    makecontext(&f->ctx, fiber_entry, 0);
    return f;
}

void os_fiber_switch(OsFiber *to) {
    OsFiber *from = os_fiber_current();
    if (to == from) return;
    g_current = to;  // (set before the switch: the new fiber reads it in fiber_entry)
    swapcontext(&from->ctx, &to->ctx);
    // back on this fiber, maybe on another host thread: that thread's g_current was set to us by its switch
}

void os_fiber_delete(OsFiber *f) {
    if (f->stack) munmap(f->stack, f->stack_size);
    free(f);
}
#endif
