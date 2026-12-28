// Kernel objects shared by kernel64.c and the IPC / service layer.
#pragma once
#include <setjmp.h>

#include "rt64.h"

typedef enum { KOBJ_THREAD = 1, KOBJ_EVENT, KOBJ_SESSION, KOBJ_SHMEM, KOBJ_TMEM } KType;
typedef enum { WAIT_NONE = 0, WAIT_MUTEX, WAIT_CONDVAR, WAIT_ARBITER } WaitKind;

typedef struct KObject {
    KType type;
    int refs;
    bool signaled;
} KObject;

typedef KObject KEvent;

struct KThread {
    Cpu cpu;      // (first: Cpu is 16-byte aligned)
    KObject obj;  // signaled when the thread exits
    OsThread host;
    uint64_t entry, tlr;
    uint32_t handle;
    uint64_t id;
    int prio, core;     // core: the core it runs on (GetCurrentProcessorNumber), from ideal and affinity
    int ideal;          // ideal core (-1: none), svcGetThreadCoreMask / svcSetThreadCoreMask
    uint64_t affinity;  // affinity mask
    int run_core;       // the core it owns while running guest code (-1: none) - kernel64.c per-core scheduling
    bool core_lost;     // host code gave the core up (os_block_hook): taken back at the next safe point
    bool parked;        // preempted (suspended) in guest code: resumed when its core is handed back
    int in_runtime;     // > 0: in runtime code (SVC, HLE, dispatch), where it holds host locks - never suspended
    KThread *rnext;     // its core's run queue
    int host_up;        // (NX_WATCH / NX_BREAK) its host thread runs: debug registers set before that can be lost
    int qcore;          // the core whose queue it waits in (another core can take it: core_steal)
    OsCond run_cond;    // signaled when the core is handed to it
    bool cancel, in_sync_wait, started, finished;
    WaitKind wait_kind;  // wait state (g_klock)
    uint64_t wait_addr, wait_mutex;
    uint32_t wait_tag, wait_result;
    uint64_t wait_since;   // (os_now_ns when its current wait began: NX_LOG_STALL)
    uint64_t stall_noted;  // (the wait_since NX_LOG_STALL last reported)
    KThread *wnext, *snext, *anext;
    OsCond cond;  // each thread sleeps on its own condition; wakers signal it directly
    jmp_buf unwind;  // svcExitThread: back to thread_main
    uint32_t last_svc;
    uint64_t last_svc_lr;  // (diagnostics: kernel_dump_threads)
    uint64_t last_fpcr;    // (NX_LOG_FPCR: the FPCR this thread had at its last system call; ~0: none yet)
};

typedef struct KSharedMem {
    KObject obj;
    uint64_t size, guest_addr;  // guest_addr: where the guest mapped it (0 if not mapped)
    void (*on_map)(struct KSharedMem *s);
    void *owner;
} KSharedMem;

typedef struct {
    KObject obj;
    uint64_t addr, size;
} KTransferMem;

extern OsMutex g_klock;

KObject *handle_get(uint32_t h);
uint32_t kernel_new_handle(KObject *o);
void kernel_signal(KObject *o);  // caller holds g_klock
KEvent *kernel_create_event_pair(uint32_t *writable, uint32_t *readable);
KSharedMem *kernel_create_shared_memory(uint64_t size, void (*on_map)(KSharedMem *), uint32_t *handle);
KThread *kernel_current_thread(void);
