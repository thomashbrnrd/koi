// The out-of-line FP paths for one precision (simd_fp.h declares them, with SO): NaN results, FPCR.FZ / RMode
// arithmetic, integer -> FP in another rounding mode. Included at the end of simd_fp.h - except into the game's
// generated code (SIMD_OUTLINE), which calls the runtime's one copy (simd_slow.c): a change here rebuilds that file,
// not every chunk of every game. No include guard.

// FPProcessNaN(s): first signalling NaN (quietened), else first quiet NaN, else (invalid op) default NaN
SO T FN(simd_nan1)(Cpu *c, T a) {
    U x = FN(fb)(a);
    if (!(c->fpcr & FPCR_DN) && FN(isnan)(x)) return FN(fv)(x | QB);
    return FN(fv)(DNAN);
}
SO T FN(simd_nan2)(Cpu *c, T a, T b) {
    U x = FN(fb)(a), y = FN(fb)(b);
    if (!(c->fpcr & FPCR_DN)) {
        if (FN(issnan)(x)) return FN(fv)(x | QB);
        if (FN(issnan)(y)) return FN(fv)(y | QB);
        if (FN(isnan)(x)) return a;
        if (FN(isnan)(y)) return b;
    }
    return FN(fv)(DNAN);
}
SO T FN(simd_nan3)(Cpu *c, T a, T b, T d) {
    U x = FN(fb)(a), y = FN(fb)(b), z = FN(fb)(d);
    if (!(c->fpcr & FPCR_DN)) {
        if (FN(issnan)(x)) return FN(fv)(x | QB);
        if (FN(issnan)(y)) return FN(fv)(y | QB);
        if (FN(issnan)(z)) return FN(fv)(z | QB);
        if (FN(isnan)(x)) return a;
        if (FN(isnan)(y)) return b;
        if (FN(isnan)(z)) return d;
    }
    return FN(fv)(DNAN);
}

// (3 + a*b) / 2 with one rounding (a already negated): halve a normal operand first, so a product beyond
// the format's range (which the fast path rounds to inf, or to the largest normal when rounding down) is exact.
SO T FN(simd_rsqrts)(T a, T b) {
    if (__builtin_elementwise_abs(a) >= FN(fv)(2 * MINN)) return __builtin_elementwise_fma(a * K(0.5), b, K(1.5));
    if (__builtin_elementwise_abs(b) >= FN(fv)(2 * MINN)) return __builtin_elementwise_fma(a, b * K(0.5), K(1.5));
    return __builtin_elementwise_fma(a, b, K(3)) * K(0.5);
}

// ARM result for a lane flagged by FBAD (operands already flushed).
SO T FN(simd_fix)(Cpu *c, int op, T a, T b, T d) {
    U x = FN(fb)(a), y = FN(fb)(b), z = FN(fb)(d);
    int nan = FN(isnan)(x) || FN(isnan)(y);
    switch (op) {
    case FOP_SQRT: return FN(simd_nan1)(c, a); // NaN in, or negative -> default NaN
    case FOP_MADD:
        if (FN(isnan)(x) || FN(isnan)(y) || FN(isnan)(z)) {
            if (FN(isqnan)(x) && ((FN(isinf)(y) && FN(iszero)(z)) || (FN(iszero)(y) && FN(isinf)(z))))
                return FN(fv)(DNAN);
            return FN(simd_nan3)(c, a, b, d);
        }
        return FN(fv)(DNAN);
    case FOP_MULX:
        if (!nan) return FN(fv)(((x ^ y) & SGN) | FN(fb)(K(2)));
        break;
    case FOP_RECPS:
        if (!nan) return K(2);
        break;
    case FOP_RSQRTS:
        if (!nan) {
            if ((FN(isinf)(x) && FN(iszero)(y)) || (FN(iszero)(x) && FN(isinf)(y))) return K(1.5);
            return FN(simd_rsqrts)(a, b);
        }
        break;
    case FOP_NMUL: return FN(neg)(FN(simd_nan2)(c, a, b));
    case FOP_ABD: return FN(fv)(FN(fb)(FN(simd_nan2)(c, a, b)) & ~SGN);
    }
    return FN(simd_nan2)(c, a, b);
}

// FPCR.FZ / RMode path: flush inputs, round in the FPCR mode, flush tiny results (tininess is detected
// before rounding on ARM: a result rounded up to the smallest normal is recomputed toward zero).
SO T FN(simd_slow)(Cpu *c, int op, T a, T b, T d) {
#pragma STDC FENV_ACCESS ON
    uint64_t fpcr = c->fpcr;
    if (fpcr & FPCR_FZ) a = FN(flush)(a), b = FN(flush)(b), d = FN(flush)(d);
    if (FMINMAX(op)) return FN(minmax)(c, op, a, b);
    int old = fegetround();
    fesetround(simd_fe_mode(fpcr));
    volatile T va = a, vb = b, vd = d;
    volatile T vr = op == FOP_RSQRTS ? FN(simd_rsqrts)(va, vb) : FCALC(op, va, vb, vd, K);
    T r = vr;
    if (FBAD(op, r)) vr = FN(simd_fix)(c, op, a, b, d), r = vr;
    if ((fpcr & FPCR_FZ) && (FN(fb)(r) & ~SGN) <= MINN && !FN(iszero)(FN(fb)(r))) {
        if ((FN(fb)(r) & ~SGN) == MINN) {
            fesetround(FE_TOWARDZERO);
            volatile T vz = FCALC(op, va, vb, vd, K);
            if ((FN(fb)(vz) & ~SGN) < MINN) r = FN(fv)(FN(fb)(r) & SGN);
        } else {
            r = FN(fv)(FN(fb)(r) & SGN);
        }
    }
    fesetround(old);
    return r;
}

// FPCR.FZ / RMode set. FZ in round-to-nearest (the host's own mode) needs no fenv switch: flush the inputs, compute
// natively, flush a tiny result. Only a result of exactly the smallest normal can have been tiny before rounding
// (ARM's tininess detection with FZ): it, and NaNs, take the exact path. BotW runs every thread with FZ set: the fenv
// switch around each FP instruction was 11% of all its CPU time (fesetround / fegetround in nx.py run --prof).
// Out of line: inlined into every FP instruction it doubled the build of vector-heavy code.
SO T FN(simd_fzop)(Cpu *c, int op, T a, T b, T d) {
    if (c->fpcr & FPCR_RM) return FN(simd_slow)(c, op, a, b, d);
#ifdef SIMD_HOST_FZ
    if (simd_host_fz(c)) return FN(op)(c, op, a, b, d);
#endif
    a = FN(flush)(a), b = FN(flush)(b), d = FN(flush)(d);
    if (FMINMAX(op)) return FN(minmax)(c, op, a, b);
    T r = FCALC(op, a, b, d, K);
    if (__builtin_expect(FBAD(op, r), 0)) return FN(simd_slow)(c, op, a, b, d);
    U m = FN(fb)(r) & ~SGN;
    if (__builtin_expect(m <= MINN, 0) && m) {
        if (m == MINN) return FN(simd_slow)(c, op, a, b, d);
        r = FN(fv)(FN(fb)(r) & SGN);
    }
    return r;
}

SO VT FN(simd_vslow)(Cpu *c, int op, VT a, VT b, VT d) {
    VT r;
    for (int i = 0; i < NL; i++) r[i] = FN(op)(c, op, a[i], b[i], d[i]);
    return r;
}

// FPCR.FZ / RMode set (FN(simd_fzop)), all lanes at once: any NaN, or a result of exactly the smallest normal, reruns
// the lanes through the scalar path
SO VT FN(simd_vfzop)(Cpu *c, int op, VT a, VT b, VT d) {
    if (c->fpcr & FPCR_RM) return FN(simd_vslow)(c, op, a, b, d);
#ifdef SIMD_HOST_FZ
    if (simd_host_fz(c)) return FN(vop)(c, op, a, b, d);
#endif
    a = FN(vflush)(a), b = FN(vflush)(b), d = FN(vflush)(d);
    VT r;
    if (FMINMAX(op)) {
        if (__builtin_expect(__builtin_reduce_or((a != a) | (b != b)) != 0, 0)) return FN(simd_vslow)(c, op, a, b, d);
        VTU x = (VTU)a, y = (VTU)b;
        if (op == FOP_MAX || op == FOP_MAXNM)
            return (VT)FN(vsel)(a > b, x, FN(vsel)(a == b, x & y, y));
        return (VT)FN(vsel)(a < b, x, FN(vsel)(a == b, x | y, y));
    }
    r = FCALC(op, a, b, d, VK);
    if (__builtin_expect(__builtin_reduce_or(FBAD(op, r)) != 0, 0)) return FN(simd_vslow)(c, op, a, b, d);
    VTU u = (VTU)r, mag = u & ~((VTU){} + SGN);
    VTS tiny = (mag < ((VTU){} + MINN)) & (mag != 0);
    if (__builtin_expect(__builtin_reduce_or((VTU)(mag == ((VTU){} + MINN)) | (VTU)tiny) != 0, 0)) {
        if (__builtin_reduce_or(mag == ((VTU){} + MINN)) != 0) return FN(simd_vslow)(c, op, a, b, d);
        r = (VT)FN(vsel)(tiny, u & SGN, u);
    }
    return r;
}

// integer -> FP (SCVTF/UCVTF, fixed point) in the FPCR rounding mode
SO T FN(simd_fromint_slow)(Cpu *c, uint64_t v, int ib, int uns, int fbits) {
#pragma STDC FENV_ACCESS ON
    int old = fegetround();
    fesetround(simd_fe_mode(c->fpcr));
    volatile uint64_t vv = v;
    volatile T r;
    if (uns) r = ib == 32 ? (T)(uint32_t)vv : (T)vv;
    else r = ib == 32 ? (T)(int32_t)vv : (T)(int64_t)vv;
    fesetround(old);
    T x = r;
    if (fbits) x = x / (T)(1ull << (fbits - 1)) / K(2);
    return x;
}

#if NB == 64
// double -> float (FCVT) in the FPCR rounding mode (once: with the double instance)
SO float simd_d2s_slow(Cpu *c, double x) {
#pragma STDC FENV_ACCESS ON
    int old = fegetround();
    fesetround(simd_fe_mode(c->fpcr));
    volatile double vx = x;
    volatile float r = (float)vx;
    fesetround(old);
    return r;
}
#endif
