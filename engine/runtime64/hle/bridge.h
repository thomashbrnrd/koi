// The bridge between recompiled guest code and native code (tools/hle/README.md, "Native code beside guest code").
//
// A native function (hle_<mangled>, its typed body nat_<name>: `hlekit wrap` writes both) works on the guest's own
// memory and objects: guest addresses are host addresses (G). What it must not do is mix up the two worlds' owners:
//
//   memory     the game's allocator owns what guest code may free or what native code frees for it: guest_malloc /
//              guest_free / guest_new / guest_delete call the game's own malloc / operator new (the definitions its
//              PLT calls are bound to: loader_find_symbol, the dynamic linker's order). Host malloc only for memory
//              that never leaves native code.
//   objects    a guest object's vtable holds guest code: call it with guest_vfn + GCALL (or guest_pmf for a pointer to
//              member), never as a host function pointer. Destroy one through its own destructor and operator delete.
//   globals    a guest global is the game's copy: GUEST_GLOBAL by name, or GUEST_REF(fn, off) - the address the ADRP
//              (+ ADD / LDR / STR) at that offset of a guest function refers to. The body hash an HLE mark is verified
//              for fixes the code but not its pages, so the native side never hard-codes a guest address.
//   calls      GCALL / guest_call run guest code on the same Cpu: it clobbers x0-x18, x30 is kept, v0-v7 and the flags
//              are scratch, x19-x29 / sp / d8-d15 survive (AAPCS64). Read the arguments out of c first (the generated
//              wrappers do).
#pragma once
#include <stdint.h>
#include <string.h>

#include "../rt64.h"

#ifndef G
#define G(T, addr) ((T *)(uintptr_t)(addr))  // a guest address as a host pointer
#endif

// ---- registers: the scalar float views of v[i] (a scalar write zeroes the rest of the register, as on AArch64)
static inline float c_s(const Cpu *c, int i) { float f; memcpy(&f, &c->v[i], 4); return f; }
static inline double c_d(const Cpu *c, int i) { double d; memcpy(&d, &c->v[i], 8); return d; }
static inline void c_set_s(Cpu *c, int i, float f) { c->v[i] = 0; memcpy(&c->v[i], &f, 4); }
static inline void c_set_d(Cpu *c, int i, double d) { c->v[i] = 0; memcpy(&c->v[i], &d, 8); }
// homogeneous float aggregates (sead::Vector2/3/4f, Quatf): one s register per member
typedef struct { float v[2]; } GF2;
typedef struct { float v[3]; } GF3;
typedef struct { float v[4]; } GF4;

// ---- symbols and globals
uint64_t guest_sym_opt(const char *name);          // address of a guest symbol, 0 when no module defines it
uint64_t guest_insn_ref(uint64_t fn, uint32_t off);  // what the ADRP at fn+off (and the ADD / LDR / STR on it) addresses
// (cached per use site: the value is the same every time, a racing first use stores the same thing twice)
#define GUEST_SYM(name) ({ static uint64_t s_; if (!s_) s_ = guest_sym(name); s_; })
#define GUEST_REF(mangled, off) ({ static uint64_t r_; if (!r_) r_ = guest_insn_ref(GUEST_SYM(mangled), (off)); r_; })
#define GUEST_GLOBAL(T, name) G(T, GUEST_SYM(name))
// whether a native function may call another one's nat_ body directly (its native version is active here; else
// through the guest: GCALL)
#define HLE_ACTIVE(mangled) ({ static int a_ = -1; if (a_ < 0) a_ = rt_hle_active(mangled); a_; })

// ---- calls into guest code (integer / pointer arguments; set c->v[] first for float ones)
uint64_t guest_callv(Cpu *c, uint64_t fn, int n, const uint64_t *args);
#define GCALL(c, fn, ...) ({ const uint64_t a_[] = {0, ##__VA_ARGS__}; \
                             guest_callv((c), (fn), (int)(sizeof a_ / sizeof a_[0]) - 1, a_ + 1); })

// ---- C++ objects (Itanium ABI)
static inline uint64_t guest_vtable(uint64_t obj) { return *G(uint64_t, obj); }
static inline uint64_t guest_vfn(uint64_t obj, unsigned slot) { return G(uint64_t, guest_vtable(obj))[slot]; }
#define GVCALL(c, obj, slot, ...) GCALL((c), guest_vfn((obj), (slot)), (obj), ##__VA_ARGS__)
// A pointer to member function {ptr, adj} (the ARM variant: adj = this adjustment << 1 | virtual, ptr the vtable
// offset when virtual): adjusts *self, returns the code address.
static inline uint64_t guest_pmf(uint64_t *self, uint64_t ptr, uint64_t adj) {
    *self += (uint64_t)((int64_t)adj >> 1);
    return (adj & 1) ? *G(uint64_t, guest_vtable(*self) + ptr) : ptr;
}

// ---- the game's allocator
uint64_t guest_malloc(Cpu *c, uint64_t size);
void guest_free(Cpu *c, uint64_t p);
uint64_t guest_new(Cpu *c, uint64_t size);  // operator new(unsigned long)
void guest_delete(Cpu *c, uint64_t p);      // operator delete(void *)
// delete obj; for a class whose deleting destructor (D0) is in vtable slot `slot` (Itanium: the first virtual
// function's slots hold D1, D0 when the destructor is the first virtual one declared - check the class)
static inline void guest_delete_object(Cpu *c, uint64_t obj, unsigned slot) { if (obj) GVCALL(c, obj, slot); }

// ---- conversions the way AArch64 does them (saturating, NaN -> 0), where C's casts are undefined or x86's differ
static inline int32_t a64_fcvtzs_s32(float f) {
    if (f != f) return 0;
    if (f >= 2147483648.0f) return INT32_MAX;
    if (f <= -2147483648.0f) return INT32_MIN;
    return (int32_t)f;
}
