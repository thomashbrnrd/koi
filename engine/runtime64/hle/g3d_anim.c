// Native nn::g3d animation curves (HLE, typed: tools/hle/hlekit.py wrap): see tools/hle/README.md.
//
// The first native subtree beside guest code (runtime64/hle/bridge.h): ResAnimCurve::EvaluateFloat wraps the frame
// into the curve's range and calls the curve's evaluator through nn::g3d's table of pointers to members (a guest
// global: GUEST_REF); the three cubic evaluators it reaches most are native too and, where their native versions are
// active (HLE_ACTIVE), are called directly (native to native, no registers in between); every other evaluator goes
// through the guest (GCALL). A cubic evaluator's frame search on a
// cache miss is still guest code, reached through a second table.
// Bit for bit the guest's arithmetic: each fmul / fadd / fdiv on its own, in the guest's order, through the runtime's
// AArch64 scalar FP (simd.h op_s: NaN results as AArch64 makes them, FPCR flush-to-zero and rounding modes as the
// lifted code honours them); every float read from guest memory flushed as an FP instruction would see it (fz_s);
// fcvtzs saturating (a64_fcvtzs_s32). tests/nativecheck.py runs these against the game's code.
#include "sdk_hle.h"
#include "../simd.h"

#pragma clang fp contract(off)  // (and never fused: each operation rounds on its own, as the guest's)

#define FADD(a, b) op_s(c, FOP_ADD, (a), (b), 0)
#define FSUB(a, b) op_s(c, FOP_SUB, (a), (b), 0)
#define FMUL(a, b) op_s(c, FOP_MUL, (a), (b), 0)
#define FNMUL(a, b) op_s(c, FOP_NMUL, (a), (b), 0)
#define FDIV(a, b) op_s(c, FOP_DIV, (a), (b), 0)

#define EVAL_FLOAT "_ZNK2nn3g3d12ResAnimCurve13EvaluateFloatEfPNS0_14AnimFrameCacheE"
#define CUBIC_F32 "_ZNK2nn3g3d12ResAnimCurve13EvaluateCubicIfEEffPNS0_14AnimFrameCacheE"
#define CUBIC_S16 "_ZNK2nn3g3d12ResAnimCurve13EvaluateCubicIsEEffPNS0_14AnimFrameCacheE"
#define CUBIC_S8 "_ZNK2nn3g3d12ResAnimCurve13EvaluateCubicIaEEffPNS0_14AnimFrameCacheE"

// nn::g3d::ResAnimCurveData, as these functions read it
enum { CURVE_KEYS = 0x08, CURVE_FLAGS = 0x10, CURVE_NUM_KEY = 0x12, CURVE_START = 0x18, CURVE_END = 0x1C,
       CURVE_SCALE = 0x20, CURVE_OFFSET = 0x24, CURVE_DELTA = 0x28 };
// nn::g3d::AnimFrameCache: the cached segment's start and end frame, its key index
enum { CACHE_START = 0, CACHE_END = 4, CACHE_KEY = 8 };
#define F32(a) fz_s(c, *G(float, (a)))  // (a float operand as FP instructions read it)

// The segment of a cubic curve holding `frame` and the curve parameter in it; the cache is the guest's (its frame
// search writes the segment's frames, this the key index). table_ref: where the frame searches' table pointer is
// (each evaluator's ADRP at +0x88 names it).
static int32_t cubic_segment(Cpu *c, uint64_t self, float frame, uint64_t cache, uint64_t table_ref, float *t) {
    frame = fz_s(c, frame);
    if (F32(cache + CACHE_START) > frame || F32(cache + CACHE_END) <= frame) {
        float start = F32(self + CURVE_START), end = F32(self + CURVE_END);
        float inv = FDIV(1.0f, FSUB(end, start));
        float pos = FMUL(FSUB(frame, start), inv);
        int32_t key = a64_fcvtzs_s32(FMUL(pos, (float)*G(uint16_t, self + CURVE_NUM_KEY)));
        *G(int32_t, cache + CACHE_KEY) = key;
        uint32_t nkey = *G(uint16_t, self + CURVE_NUM_KEY);
        if (!(nkey > (uint32_t)key))  // (cmp w8, w9 ; b.hi: unsigned)
            *G(int32_t, cache + CACHE_KEY) = (int32_t)(nkey - 1);
        // the frame search by frame type: {ptr, adj}, called without the virtual check (ldp x9, x8 ; blr x9)
        uint64_t e = *G(uint64_t, table_ref) + ((uint64_t)(*G(uint16_t, self + CURVE_FLAGS) & 3) << 4);
        c_set_s(c, 0, frame);
        GCALL(c, G(uint64_t, e)[0], self + (uint64_t)((int64_t)G(uint64_t, e)[1] >> 1), cache);
    }
    float f0 = F32(cache + CACHE_START), f1 = F32(cache + CACHE_END);
    float d = FSUB(frame, f0);
    float inv = FDIV(1.0f, FSUB(f1, f0));
    *t = FMUL(d, inv);
    return *G(int32_t, cache + CACHE_KEY);
}

// c0 + t*c1 + t*(t*(c2 + t*c3)), in the guest's order
static float cubic(Cpu *c, float t, float c0, float c1, float c2, float c3) {
    float hi = FADD(c2, FMUL(t, c3));
    hi = FMUL(t, hi);
    hi = FMUL(t, hi);
    float lo = FADD(c0, FMUL(t, c1));
    return FADD(lo, hi);
}

// float nn::g3d::ResAnimCurve::EvaluateCubic<float>(float, nn::g3d::AnimFrameCache*) const
// HLE: _ZNK2nn3g3d12ResAnimCurve13EvaluateCubicIfEEffPNS0_14AnimFrameCacheE #217e7b2fed427ae6
static float nat_ResAnimCurve_EvaluateCubic_float_(Cpu *c, uint64_t self, float a0, uint64_t a1);
void hle__ZNK2nn3g3d12ResAnimCurve13EvaluateCubicIfEEffPNS0_14AnimFrameCacheE(Cpu *c) {
    uint64_t self = c->x[0];  // this: nn::g3d::ResAnimCurve*
    float a0 = c_s(c, 0);  // float
    uint64_t a1 = c->x[1];  // nn::g3d::AnimFrameCache*
    c_set_s(c, 0, nat_ResAnimCurve_EvaluateCubic_float_(c, self, a0, a1));
}
static float nat_ResAnimCurve_EvaluateCubic_float_(Cpu *c, uint64_t self, float a0, uint64_t a1) {
    float t;
    int32_t key = cubic_segment(c, self, a0, a1, GUEST_REF(CUBIC_F32, 0x88), &t);
    uint64_t k = *G(uint64_t, self + CURVE_KEYS) + (uint64_t)(int64_t)key * 16;
    return cubic(c, t, F32(k), F32(k + 4), F32(k + 8), F32(k + 12));
}

// float nn::g3d::ResAnimCurve::EvaluateCubic<short>(float, nn::g3d::AnimFrameCache*) const
// HLE: _ZNK2nn3g3d12ResAnimCurve13EvaluateCubicIsEEffPNS0_14AnimFrameCacheE #04bdc1676daaf2e8
static float nat_ResAnimCurve_EvaluateCubic_short_(Cpu *c, uint64_t self, float a0, uint64_t a1);
void hle__ZNK2nn3g3d12ResAnimCurve13EvaluateCubicIsEEffPNS0_14AnimFrameCacheE(Cpu *c) {
    uint64_t self = c->x[0];  // this: nn::g3d::ResAnimCurve*
    float a0 = c_s(c, 0);  // float
    uint64_t a1 = c->x[1];  // nn::g3d::AnimFrameCache*
    c_set_s(c, 0, nat_ResAnimCurve_EvaluateCubic_short_(c, self, a0, a1));
}
static float nat_ResAnimCurve_EvaluateCubic_short_(Cpu *c, uint64_t self, float a0, uint64_t a1) {
    float t;
    int32_t key = cubic_segment(c, self, a0, a1, GUEST_REF(CUBIC_S16, 0x88), &t);
    const int16_t *k = G(int16_t, *G(uint64_t, self + CURVE_KEYS) + (uint64_t)(int64_t)key * 8);
    return cubic(c, t, (float)k[0], (float)k[1], (float)k[2], (float)k[3]);
}

// float nn::g3d::ResAnimCurve::EvaluateCubic<signed char>(float, nn::g3d::AnimFrameCache*) const
// HLE: _ZNK2nn3g3d12ResAnimCurve13EvaluateCubicIaEEffPNS0_14AnimFrameCacheE #8db5acef85088367
static float nat_ResAnimCurve_EvaluateCubic_signed_char_(Cpu *c, uint64_t self, float a0, uint64_t a1);
void hle__ZNK2nn3g3d12ResAnimCurve13EvaluateCubicIaEEffPNS0_14AnimFrameCacheE(Cpu *c) {
    uint64_t self = c->x[0];  // this: nn::g3d::ResAnimCurve*
    float a0 = c_s(c, 0);  // float
    uint64_t a1 = c->x[1];  // nn::g3d::AnimFrameCache*
    c_set_s(c, 0, nat_ResAnimCurve_EvaluateCubic_signed_char_(c, self, a0, a1));
}
static float nat_ResAnimCurve_EvaluateCubic_signed_char_(Cpu *c, uint64_t self, float a0, uint64_t a1) {
    float t;
    int32_t key = cubic_segment(c, self, a0, a1, GUEST_REF(CUBIC_S8, 0x88), &t);
    const int8_t *k = G(int8_t, *G(uint64_t, self + CURVE_KEYS) + (uint64_t)(int64_t)key * 4);
    return cubic(c, t, (float)k[0], (float)k[1], (float)k[2], (float)k[3]);
}

// float nn::g3d::ResAnimCurve::EvaluateFloat(float, nn::g3d::AnimFrameCache*) const
// HLE: _ZNK2nn3g3d12ResAnimCurve13EvaluateFloatEfPNS0_14AnimFrameCacheE #99072fbc336b2505
static float nat_ResAnimCurve_EvaluateFloat(Cpu *c, uint64_t self, float a0, uint64_t a1);
void hle__ZNK2nn3g3d12ResAnimCurve13EvaluateFloatEfPNS0_14AnimFrameCacheE(Cpu *c) {
    uint64_t self = c->x[0];  // this: nn::g3d::ResAnimCurve*
    float a0 = c_s(c, 0);  // float
    uint64_t a1 = c->x[1];  // nn::g3d::AnimFrameCache*
    c_set_s(c, 0, nat_ResAnimCurve_EvaluateFloat(c, self, a0, a1));
}
static float nat_ResAnimCurve_EvaluateFloat(Cpu *c, uint64_t self, float a0, uint64_t a1) {
    float start = F32(self + CURVE_START), end = F32(self + CURVE_END), offset = F32(self + CURVE_OFFSET);
    uint32_t flags = *G(uint16_t, self + CURVE_FLAGS);
    a0 = fz_s(c, a0);
    float frame = a0;
    if (!(start <= a0 && end >= a0)) {  // (fcmp ; fccmp ... ls ; b.ge: in range, ordered)
        float over;
        uint32_t mode, after;
        float before = FSUB(start, a0);
        if (!(before > 0.0f)) {  // (b.le: also unordered)
            if (!(flags & 0x3000)) { frame = end; goto evaluate; }
            over = FSUB(a0, end), mode = flags >> 12, after = 1;
        } else {
            if (!(flags & 0x300)) { frame = start; goto evaluate; }
            over = before, mode = flags >> 8, after = 0;
        }
        float len = FSUB(end, start);
        int32_t n = a64_fcvtzs_s32(FDIV(over, len));
        float rem = FSUB(over, FMUL(len, (float)n));
        uint32_t flip;
        mode &= 3;
        if (mode == 2) {  // mirror
            flip = (uint32_t)n & 1;
        } else {
            if (mode == 3) {  // repeat with an offset per period
                float dv = F32(self + CURVE_DELTA), k = (float)(int32_t)((uint32_t)n + 1);
                offset = FADD(offset, after ? FMUL(dv, k) : FNMUL(dv, k));
            }
            flip = 1;
        }
        frame = flip == after ? FADD(start, rem) : FSUB(end, rem);
    }
evaluate:;
    // the evaluator by curve type and frame type: nn::g3d's table of {ptr, adj}, 3 frame types a row
    uint64_t e = *G(uint64_t, GUEST_REF(EVAL_FLOAT, 0xE0)) + ((flags >> 4) & 7) * 0x30 + (((flags >> 2) & 3) << 4);
    uint64_t obj = self, fn = guest_pmf(&obj, G(uint64_t, e)[0], G(uint64_t, e)[1]);
    float r;
    // (a cubic whose native version is active here - verified for this game's code - is called directly)
    if (obj == self && fn == GUEST_SYM(CUBIC_F32) && HLE_ACTIVE(CUBIC_F32))
        r = nat_ResAnimCurve_EvaluateCubic_float_(c, self, frame, a1);
    else if (obj == self && fn == GUEST_SYM(CUBIC_S16) && HLE_ACTIVE(CUBIC_S16))
        r = nat_ResAnimCurve_EvaluateCubic_short_(c, self, frame, a1);
    else if (obj == self && fn == GUEST_SYM(CUBIC_S8) && HLE_ACTIVE(CUBIC_S8))
        r = nat_ResAnimCurve_EvaluateCubic_signed_char_(c, self, frame, a1);
    else {
        c_set_s(c, 0, frame);
        GCALL(c, fn, obj, a1);
        r = c_s(c, 0);
    }
    return FADD(offset, FMUL(r, F32(self + CURVE_SCALE)));
}
