// Native SDK functions (SDK HLE): each `void hle_<mangled>(Cpu *c)` in runtime64/hle/sdk_*.c replaces the recompiled
// function its `// HLE: <mangled>` mark names (gen.py --hle, list from tools/hle/hlekit.py). See tools/hle/README.md.
//
// Calling convention: as the guest's (AAPCS64). Arguments in c->x[0..7] / c->v[0..7], the result in c->x[0] /
// c->v[0]; callee-saved registers (x19-x29, sp, d8-d15) left as they were. Guest addresses are host addresses.
// Guest code (callbacks) is called with guest_call(c, addr) after setting its arguments.
#pragma once
#include <string.h>

#include "../rt64.h"

#define G(T, addr) ((T *)(uintptr_t)(addr))  // a guest address as a host pointer
#include "bridge.h"  // (calls, objects, globals and the game's allocator from native code)

void rt_hle_unimplemented(Cpu *c, const char *mangled) __attribute__((noreturn));
