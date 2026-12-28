// Recompiled NROs as DLLs (Smash: ~95 fighter modules, over 2 GB of code with main - more than one Windows image
// takes). build64.py links each NRO's code with a shim (<gen>/<name>/<name>_dll.c) into <exe>_nro/<name>.dll;
// services/ro64.c loads it when ldr:ro maps that NRO. The shim defines the runtime functions the generated code
// calls (cpu.h, gen.py's preludes) as forwards through this table, so a DLL needs nothing exported from the exe.
#pragma once
#include <stdint.h>

#include "cpu.h"

typedef struct RtImports {
    uint32_t version;  // NRO_DLL_VERSION
    void (*dispatch)(Cpu *c);
    void (*svc)(Cpu *c, uint32_t imm, uint64_t pc);
    void (*brk)(Cpu *c, uint32_t imm, uint64_t pc);
    void (*udf)(Cpu *c, uint64_t pc);
    uint64_t (*ticks)(void);
    void (*fnprof_hit)(uint64_t addr, uint64_t lr, uint64_t x0);
    int (*lp_filter)(void *ep, uint64_t lo, uint64_t hi, uint64_t sp0, int pad, volatile uint64_t *lp, Cpu *c);
    void *(*setjmp_slot)(Cpu *c);
} RtImports;

#define NRO_DLL_VERSION 1

// exported by each NRO DLL: takes the runtime's functions, gives back the code's lookup table
typedef void (*NroDllInit)(const RtImports *rt, const uint64_t **addrs, const GuestFn **fns, uint64_t *count);
