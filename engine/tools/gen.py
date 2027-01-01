"""Generate C for a whole NSO module.

Usage: gen.py <name> <nso> <base> <outdir> [--hle hle_symbols.txt] [--chunk N] [--simd asm|c]

--simd: FP/SIMD/CRC32 as AArch64 inline asm (default on arm64 hosts) or portable C (default elsewhere).
"""

import argparse
import array
import bisect
import os
import platform
import re
import struct
import sys
import time
from collections import Counter
from pathlib import Path

import unicorn as uc
from analyze import eh_frame_functions, eh_frame_ranges
from lifter import Insn, Lifter, Unsupported, bits, emit_asm_batch, hx, sext
from nso import R_AARCH64_JUMP_SLOT, R_AARCH64_RELATIVE, Nso
from unicorn import arm64_const as A

SCRATCH_MEM = 0x7300000000


def sext26(w):
    v = w & 0x03FFFFFF
    return v - 0x04000000 if v & 0x02000000 else v


# A chunk with calls to setjmp (Module.is_setjmp) gets these (runtime64/hle/setjmp64.c); in the chunk rather than
# cpu.h, which every generated file depends on.
SETJMP_PRELUDE = "#include <setjmp.h>\njmp_buf *rt_setjmp_slot(Cpu *c);\n#define RT_SETJMP(c) setjmp(*rt_setjmp_slot(c))\n"


# C++ exceptions (runtime64/hle/unwind64.c): a lifted function with landing pads (from the LSDA of its FDE) is
# emitted as a static body, which can start at any of its pads (labels; lp_resume), and a wrapper that calls it
# through RT_LANDING. libunwind's jumpto (resuming at a landing pad) finds the frame the pad belongs to (pc in the
# function, guest sp in its frame), loads the unwinder's registers, and that wrapper calls the body again, at the
# pad. Windows: the wrapper is a __try whose filter takes the host exception jumpto raises; elsewhere it records a
# frame (cpu.h RtLanding: _setjmp) in a per-thread chain, and jumpto _longjmps to it.
LANDING_PRELUDE = r"""static _Thread_local uint64_t lp_resume;  // (a wrapper -> its body: the landing pad to start at)
#ifdef _WIN32
#include <excpt.h>
int rt_lp_filter(void *ep, uint64_t lo, uint64_t hi, uint64_t sp0, int pad, volatile uint64_t *lp, Cpu *c);
#define RT_LANDING(body, lo_, hi_) do {                                                     \
    uint64_t sp0 = c->sp; volatile uint64_t lp = 0;                                         \
    for (;;) {  /* (a second exception for this frame finds the resumed body under __try again) */ \
        __try { lp_resume = lp; body(c); return; }                                         \
        __except (rt_lp_filter(_exception_info(), lo_, hi_, sp0, 0, &lp, c)) {}             \
    } } while (0)
#else
#define RT_LANDING(body, lo_, hi_) do {                                                     \
    RtLanding fr = {.lo = lo_, .hi = hi_, .sp0 = c->sp, .cpu = c};                          \
    RtLanding **top = rt_landing_top();                                                     \
    fr.prev = *top;                                                                         \
    _setjmp(fr.jb);  /* (back here at each landing: jumpto set fr.pad) */                  \
    *top = &fr;                                                                             \
    lp_resume = ((volatile RtLanding *)&fr)->pad;                                           \
    body(c);                                                                                \
    *top = fr.prev;                                                                         \
    } while (0)
#endif
"""


# --hle-check (runtime64/hle/sdk_check.c): a replaced function can run its emulated body (f_<addr>_chk, from
# <name>_chk.c) against the native one.
HLE_CHECK_DECL = (
    "extern volatile int g_hle_check;\n"
    "void rt_hle_check(Cpu *c, uint64_t addr, const char *name, GuestFn native, GuestFn emu);\n"
)

# <name>_chk.c: the checked copies, whose memory accesses go through the overlay and which leave (abandoning the
# check) where the emulated code would do something that can't be undone: an svc, code outside the copies.
CHK_PRELUDE = """// Checked copies of emulated functions (gen.py --hle-check; runtime64/hle/sdk_check.c): memory through an overlay.
uint64_t rt_chk_ld(uint64_t a, int n);
void rt_chk_st(uint64_t a, uint64_t v, int n);
__uint128_t rt_chk_ld128(uint64_t a);
void rt_chk_st128(uint64_t a, __uint128_t v);
uint64_t rt_chk_ldx(Cpu *c, uint64_t a, int n);
uint32_t rt_chk_stx(Cpu *c, uint64_t a, uint64_t v, int n);
void rt_chk_dispatch(Cpu *c);
void rt_chk_leave(Cpu *c, uint64_t addr, const char *why) __attribute__((noreturn));
void rt_chk_register(const uint64_t *addrs, const GuestFn *fns, uint64_t n);
#undef LD8
#undef LD16
#undef LD32
#undef LD64
#undef ST8
#undef ST16
#undef ST32
#undef ST64
#undef LD128
#undef ST128
#define LD8(a) ((uint8_t)rt_chk_ld((a), 1))
#define LD16(a) ((uint16_t)rt_chk_ld((a), 2))
#define LD32(a) ((uint32_t)rt_chk_ld((a), 4))
#define LD64(a) rt_chk_ld((a), 8)
#define ST8(a, v) rt_chk_st((a), (uint8_t)(v), 1)
#define ST16(a, v) rt_chk_st((a), (uint16_t)(v), 2)
#define ST32(a, v) rt_chk_st((a), (uint32_t)(v), 4)
#define ST64(a, v) rt_chk_st((a), (uint64_t)(v), 8)
#define LD128(a) rt_chk_ld128(a)
#define ST128(a, v) rt_chk_st128((a), (__uint128_t)(v))
#define ldx8(c, a) rt_chk_ldx((c), (a), 1)
#define ldx16(c, a) rt_chk_ldx((c), (a), 2)
#define ldx32(c, a) rt_chk_ldx((c), (a), 4)
#define ldx64(c, a) rt_chk_ldx((c), (a), 8)
#define stx8(c, a, v) rt_chk_stx((c), (a), (v), 1)
#define stx16(c, a, v) rt_chk_stx((c), (a), (v), 2)
#define stx32(c, a, v) rt_chk_stx((c), (a), (v), 4)
#define stx64(c, a, v) rt_chk_stx((c), (a), (v), 8)
#define lda8(a) rt_chk_ld((a), 1)
#define lda16(a) rt_chk_ld((a), 2)
#define lda32(a) rt_chk_ld((a), 4)
#define lda64(a) rt_chk_ld((a), 8)
#define stl8(a, v) rt_chk_st((a), (v), 1)
#define stl16(a, v) rt_chk_st((a), (v), 2)
#define stl32(a, v) rt_chk_st((a), (v), 4)
#define stl64(a, v) rt_chk_st((a), (v), 8)
#define rt_dispatch(c) rt_chk_dispatch(c)
#define rt_svc(c, imm, pc) rt_chk_leave((c), (pc), "an svc")
#define rt_udf(c, pc) rt_chk_leave((c), (pc), "an undefined instruction")
"""
CHK_LIMIT = (
    4000  # checked copies per module at most (the rest: a call to one leaves the check)
)
HLE_FWD_OVERLAP = {
    "memcpy"
}  # (native functions that run the game's own body for a forward overlapping copy: emit_function)


def write_chk(args, m, entries, scanned, hle):
    """<name>_chk.c: the checked copies of the --hle-check functions and of what they call in this module."""
    path = os.path.join(args.outdir, f"{args.name}_chk.c")
    if not m.hle_checked:
        if os.path.exists(path):
            os.remove(path)
        return
    todo, seen = sorted(m.hle_checked), set()
    while todo and len(seen) < CHK_LIMIT:
        a = todo.pop(0)
        if a in seen or a not in entries:
            continue
        seen.add(a)
        end = entries[a][0]
        todo += sorted(scanned[(a, end)][1] - seen)
    body = []
    rename = lambda line: re.sub(r"\bf_([0-9a-f]{6,})(?=\()", r"f_\1_chk", line)
    for a in sorted(seen):
        end, labels, tables = entries[a]
        lines = m.emit_function(
            a, end, labels, tables, {}
        )  # (the emulated body, also for replaced ones)
        m._refs = set()
        if any(
            "RT_LANDING" in l or "RT_SETJMP" in l for l in lines
        ):  # (exceptions, setjmp: not in a check)
            continue
        body += [rename(l) for l in lines]
    done = {
        int(x, 16)
        for x in re.findall(
            r"^void f_([0-9a-f]+)_chk\(Cpu \*c\) \{", "\n".join(body), re.MULTILINE
        )
    }
    used = {
        int(x, 16) for x in re.findall(r"\bf_([0-9a-f]{6,})_chk\(", "\n".join(body))
    } | set(m.hle_checked)
    text = [
        '#include "cpu.h"\n' + ('#include "simd.h"\n' if m.lifter.sc else ""),
        CHK_PRELUDE,
    ]
    text += [f"void {fname(a)}_chk(Cpu *c);\n" for a in sorted(used)]
    text += ["\n".join(body), "\n"]
    for a in sorted(used - done):  # (not copied: beyond the limit, or not checkable)
        text.append(
            f'void {fname(a)}_chk(Cpu *c) {{ rt_chk_leave(c, {hx(a)}, "a function without a checked copy"); }}\n'
        )
    order = sorted(done)
    text.append(
        f"static const uint64_t chk_addrs[] = {{{', '.join(hx(a) for a in order) or '0'}}};\n"
    )
    text.append(
        f"static const GuestFn chk_fns[] = {{{', '.join(fname(a) + '_chk' for a in order) or '0'}}};\n"
    )
    text.append(
        f"__attribute__((constructor)) static void chk_register(void) {{ "
        f"rt_chk_register(chk_addrs, chk_fns, {len(order)}); }}\n"
    )
    write_if_changed(path, "".join(text))
    print(
        f"{args.name}: {len(done)} checked copies for {len(m.hle_checked)} native functions",
        file=sys.stderr,
    )


# Guest code fixes that hold in --plain mode too: address -> (instruction word it replaces, C code). Applied only
# where the word matches, so other titles loaded at the same base are untouched.
WORD_PATCHES = {
    # Smash v13.0.4: the lookup wrapper `ldr x0, [x0]; b 0x70002b8180` (a manager reached through a handle). At the
    # start of a match the handle can still be empty when a fighter script asks (host threads are truly parallel;
    # on the Switch the setup wins), and 0x70002b8180 then reads 0x48b4. Its callers already treat 0 as "none".
    0x70002B38C0: (
        0xF9400000,
        "c->x[0] = LD64(c->x[0]); if (!c->x[0]) return;  /* empty handle: none */",
    ),
}


def _uleb(img, off):
    v = shift = 0
    while True:
        b = img[off]
        off += 1
        v |= (b & 0x7F) << shift
        shift += 7
        if not b & 0x80:
            return v, off


def _sleb(img, off):
    v = shift = 0
    while True:
        b = img[off]
        off += 1
        v |= (b & 0x7F) << shift
        shift += 7
        if not b & 0x80:
            return (v - (1 << shift) if b & 0x40 else v), off


def _enc(img, off, enc):
    """DW_EH_PE-encoded value at off -> (value, next offset). pcrel applied; indirect not followed."""
    fmt, app = enc & 0x0F, enc & 0x70
    if fmt == 0x01:
        v, nxt = _uleb(img, off)
    elif fmt == 0x09:
        v, nxt = _sleb(img, off)
    else:
        f, n = {
            0x00: ("<Q", 8),
            0x02: ("<H", 2),
            0x03: ("<I", 4),
            0x04: ("<Q", 8),
            0x0A: ("<h", 2),
            0x0B: ("<i", 4),
            0x0C: ("<q", 8),
        }[fmt]
        v, nxt = struct.unpack_from(f, img, off)[0], off + n
    if app == 0x10:
        v += off
    return v, nxt


def landing_pads(n):
    """[(fde start, fde end, sorted landing pads)] (module offsets) of the FDEs whose LSDA has landing pads."""
    img, hdr = n.image, n.eh_start
    out = []
    if not hdr or hdr + 8 > len(img):
        return out
    try:
        off, _ = _enc(img, hdr + 4, img[hdr + 1])
    except (KeyError, IndexError):
        return out
    cies = {}
    while off + 8 <= len(img):
        length = struct.unpack_from("<I", img, off)[0]
        if length == 0 or length == 0xFFFFFFFF:
            break
        rec, nxt_rec = off + 4, off + 4 + length
        cie_id = struct.unpack_from("<I", img, rec)[0]
        try:
            if cie_id == 0:
                p = rec + 5  # (id, version)
                aug_end = img.index(0, p)
                aug = bytes(img[p:aug_end]).decode("ascii", "replace")
                p = aug_end + 1
                _, p = _uleb(img, p)
                _, p = _sleb(img, p)
                _, p = _uleb(
                    img, p
                )  # return address register (version 3; version 1's byte reads the same)
                fde_enc, lsda_enc = 0x00, 0xFF
                if aug.startswith("z"):
                    _, p = _uleb(img, p)
                    for ch in aug[1:]:
                        if ch == "R":
                            fde_enc, p = img[p], p + 1
                        elif ch == "L":
                            lsda_enc, p = img[p], p + 1
                        elif ch == "P":
                            penc, p = img[p], p + 1
                            _, p = _enc(img, p, penc & 0x7F)
                cies[off] = (fde_enc, lsda_enc, aug.startswith("z"))
            else:
                info = cies.get(rec - cie_id)
                if info and info[1] != 0xFF:
                    fde_enc, lsda_enc, _ = info
                    lo, p = _enc(img, rec + 4, fde_enc)
                    rng, p = _enc(img, p, fde_enc & 0x0F)
                    _, p = _uleb(img, p)
                    lsda, _ = _enc(img, p, lsda_enc)
                    if lsda:
                        pads = _lsda_pads(img, lsda, lo)
                        if pads:
                            out.append((lo, lo + rng, sorted(pads)))
        except (KeyError, IndexError, ValueError, struct.error):
            pass
        off = nxt_rec
    return out


def _lsda_pads(img, off, func):
    lp_enc, off = img[off], off + 1
    lpstart = func
    if lp_enc != 0xFF:
        lpstart, off = _enc(img, off, lp_enc)
    tt_enc, off = img[off], off + 1
    if tt_enc != 0xFF:
        _, off = _uleb(img, off)
    cs_enc, off = img[off], off + 1
    cs_len, off = _uleb(img, off)
    end, pads = off + cs_len, set()
    while off < end:
        _, off = _enc(img, off, cs_enc & 0x0F)
        _, off = _enc(img, off, cs_enc & 0x0F)
        lp, off = _enc(img, off, cs_enc & 0x0F)
        _, off = _uleb(img, off)
        if lp:
            pads.add(lpstart + lp)
    return pads


def fname(a):
    return f"f_{a:x}"


def sanitize(sym):
    return "hle_" + re.sub(r"[^A-Za-z0-9_]", "_", sym)


CACHED = 200_000  # (instructions kept: a whole game's take gigabytes)


class Module:
    def __init__(self, name, path, base, simd="asm"):
        self.name = name
        self.nso = Nso(path)
        self.base = base
        n = self.nso
        self.lo = base + n.text[0]
        self.hi = base + n.text[0] + n.text[1]
        # (4 bytes a word: a tuple of Python ints was ~1 GB for a 177 MB text - Pikmin 4 - in each gen worker)
        self.words = array.array("I", bytes(n.image[n.text[0] : n.text[0] + n.text[1]]))
        if sys.byteorder != "little":
            self.words.byteswap()
        if n.arm32:
            self.read_arm32()
        self.lifter = Lifter(base, simd)
        self.cache = {}
        self.stats = Counter()
        self.mu = None

    def read_arm32(self):
        """A 32-bit game's module: where its functions start and its jump tables lead is written in it (a32/a32.c)."""
        n, b = self.nso, self.base
        _, _, _, _, at, words, size = struct.unpack_from("<7I", n.image)
        table = struct.unpack_from(f"<{words}I", n.image, at)
        self.arm32_starts = [b + (t & ~3) for t in table if t & 1]
        places = [t & ~3 for t in table] + [n.text[1]]
        for i, t in enumerate(table):
            if not t & 2:  # (a constant: never run)
                for k in range(places[i] // 4, places[i + 1] // 4):
                    self.words[k] = 0xD4200000
        jumps = struct.unpack_from(f"<{size}I", n.image, at + 4 * words)
        self.arm32_jumps, i = {}, 0
        while i < size:
            end = i + 2 + jumps[i + 1]
            self.arm32_jumps[b + jumps[i]] = [b + t for t in jumps[i + 2 : end]]
            i = end

    def in_text(self, a):
        return self.lo <= a < self.hi and a % 4 == 0

    SETJMP_NAMES = ("setjmp", "_setjmp", "__setjmp")

    def is_setjmp(self, t):
        """t: the module's own setjmp, or a PLT stub (adrp x16; ldr x17, [x16, #o]) through setjmp's GOT slot.
        A call to it gets a host setjmp in the calling function (longjmp comes back there: runtime64 RT_SETJMP)."""
        if not hasattr(self, "_setjmp"):
            n, b = self.nso, self.base
            self._setjmp = {
                b + s[3] for s in n.syms if s[0] in self.SETJMP_NAMES and s[2]
            }
            self._setjmp_got = {
                b + off
                for off, typ, sym, add in n.relocs
                if typ == R_AARCH64_JUMP_SLOT
                and sym < len(n.syms)
                and n.syms[sym][0] in self.SETJMP_NAMES
            }
        if t in self._setjmp:
            return True
        if not self._setjmp_got or not self.in_text(t) or not self.in_text(t + 4):
            return False
        w0, w1 = self.word(t), self.word(t + 4)
        if (w0 & 0x9F00001F) != 0x90000010 or (
            w1 & 0xFFC003FF
        ) != 0xF9400211:  # adrp x16 / ldr x17, [x16, #imm]
            return False
        imm = ((w0 >> 29) & 3) | (((w0 >> 5) & 0x7FFFF) << 2)
        if imm & (1 << 20):
            imm -= 1 << 21
        got = (t & ~0xFFF) + (imm << 12) + ((w1 >> 10) & 0xFFF) * 8
        return got in self._setjmp_got

    def word(self, a):
        return self.words[(a - self.lo) // 4]

    def lift(self, a):
        ins = self.cache.get(a)
        if ins is None:
            try:
                ins = self.lifter.lift(self.word(a), a)
            except Unsupported as e:
                self.stats["unsupported"] += 1
                ins = Insn("trap", f"rt_udf(c, {hx(a)}); /* {e} */")
            if len(self.cache) >= CACHED:
                self.cache.clear()
            self.cache[a] = ins
        return ins

    def fde_starts(self):
        """The module's .eh_frame function starts (guest addresses), sorted. Cached: every classification of an
        address-taken target asks for them."""
        if not hasattr(self, "_fde_starts"):
            self._fde_starts = sorted(
                {
                    self.base + a
                    for a in eh_frame_functions(self.nso)
                    if self.in_text(self.base + a)
                }
            )
        return self._fde_starts

    def inside_fde(self, a):
        """True for an address inside an .eh_frame function but not at its start: a label (a switch case, a computed
        goto target, a landing pad), not a function. The range is the FDE's own [start, start + pc_range): an address
        past its end (a function with no FDE after the last one, or in a gap) is not inside."""
        if not hasattr(self, "_fde_ranges"):
            rs = sorted(
                (self.base + lo, self.base + hi)
                for lo, hi in eh_frame_ranges(self.nso)
                if self.in_text(self.base + lo)
            )
            self._fde_ranges = rs
            self._fde_los = [lo for lo, _ in rs]
        i = bisect.bisect_right(self._fde_los, a) - 1
        return i >= 0 and self._fde_ranges[i][0] < a < self._fde_ranges[i][1]

    def boundaries(self):
        n, b = self.nso, self.base
        if n.arm32:
            return self.arm32_starts
        starts = set(self.fde_starts())
        for name, info, shndx, value, size in n.syms:
            # (type 0: hand-written assembly names its functions without a type; at 0 is the module's header)
            if shndx and value and (info & 0xF) in (0, 2):
                starts.add(b + value)
        for off, typ, sym, add in n.relocs:
            if typ == R_AARCH64_RELATIVE:
                # A relocated pointer into text is address-taken, but not necessarily a function: Lua's computed
                # goto table, C++ thunks and switch tables all point at labels inside an .eh_frame function. Only
                # an address outside every FDE range is a function candidate; one inside is a label of the
                # containing function, found by scan() when its table or branch is resolved.
                t = b + add
                if self.in_text(t) and not self.inside_fde(t):
                    starts.add(t)
            elif typ == R_AARCH64_JUMP_SLOT and off + 8 <= len(n.image):
                # lazy binding (nn::ro loads NROs that way): until resolved, a GOT entry holds its PLT stub's
                # offset, which leads to PLT0 and the resolver - code nothing else points at
                starts.add(b + int.from_bytes(n.image[off : off + 8], "little"))
        starts.update(self.find_jumpto())
        starts = sorted(a for a in starts if self.in_text(a))
        return starts

    def landing(self):
        """[(fde lo, fde hi, landing pads)] (addresses), sorted: the functions that catch or clean up."""
        if not hasattr(self, "_lp"):
            b = self.base
            self._lp = sorted(
                (b + lo, b + hi, [b + p for p in pads])
                for lo, hi, pads in landing_pads(self.nso)
            )
            self._lp_pads = sorted({p for e in self._lp for p in e[2]})
        return self._lp

    def pads_in(self, entry, end):
        """The landing pads in [entry, end): a lifted function's own (labels it resumes at, LANDING_PRELUDE)."""
        import bisect

        self.landing()
        p = self._lp_pads
        return p[bisect.bisect_left(p, entry) : bisect.bisect_left(p, end)]

    def find_jumpto(self):
        """libunwind's Registers_arm64::jumpto (a local symbol): ldp x2, x3, [x0, #0x10]; ldp x4, x5, [x0, #0x20] ...
        ldr x30, [x0, #0x100]. Replaced by hle_libunwind_jumpto (runtime64/hle/unwind64.c)."""
        w = self.words
        return [
            self.lo + 4 * i
            for i in range(len(w) - 20)
            if w[i] == 0xA9410C02
            and w[i + 1] == 0xA9421404
            and 0xF940801E in w[i : i + 20]
        ]

    # ------------------------------------------------------------ jump tables

    def emu(self):
        if self.mu is None:
            mu = uc.Uc(uc.UC_ARCH_ARM64, uc.UC_MODE_ARM)
            n = self.nso
            mu.mem_map(self.base, len(n.image))
            mu.mem_write(self.base, bytes(n.image))
            mu.mem_map(SCRATCH_MEM, 0x100000)
            mu.reg_write(A.UC_ARM64_REG_CPACR_EL1, 0x300000)
            self.mu = mu
        # (the scratch memory the emulated registers point into starts zeroed on every use: what an earlier emulation
        # stored there leaked into the next one's loads, so a table whose lookup recomputes the index from a loaded
        # value got a different target depending on what was scanned before - Darksiders II 0x70015b532c: one target
        # outside the function in a build's partition, so no labels and `FATAL: no function at 70015b53bc` every run,
        # nine in a fresh scan)
        self.mu.mem_write(SCRATCH_MEM, bytes(0x100000))
        return self.mu

    def _branch_preds(self):
        """(dst, src) of every direct B / B.cond / CBZ / TBZ in the text, sorted by dst: who can jump to an address."""
        if not hasattr(self, "_bpreds"):
            import numpy as np

            t0, tn = self.nso.text
            w = np.frombuffer(bytes(self.nso.image[t0 : t0 + tn]), dtype="<u4").astype(
                np.int64
            )
            pc = self.lo + 4 * np.arange(len(w), dtype=np.int64)
            dst = np.full(len(w), -1, dtype=np.int64)
            b = (w & 0xFC000000) == 0x14000000
            imm = w & 0x3FFFFFF
            dst[b] = pc[b] + 4 * np.where(imm >= 1 << 25, imm - (1 << 26), imm)[b]
            c19 = ((w & 0xFF000010) == 0x54000000) | ((w & 0x7E000000) == 0x34000000)
            imm = (w >> 5) & 0x7FFFF
            dst[c19] = pc[c19] + 4 * np.where(imm >= 1 << 18, imm - (1 << 19), imm)[c19]
            t14 = (w & 0x7E000000) == 0x36000000
            imm = (w >> 5) & 0x3FFF
            dst[t14] = pc[t14] + 4 * np.where(imm >= 1 << 13, imm - (1 << 14), imm)[t14]
            keep = dst >= 0
            order = np.argsort(dst[keep], kind="stable")
            self._bpreds = (dst[keep][order], pc[keep][order])
        return self._bpreds

    def _cfg_preds(self, cur):
        """The instructions control can come to `cur` from: the one before it unless that one never falls through,
        and every direct branch to it (each as (address, taken))."""
        import numpy as np

        dsts, srcs = self._branch_preds()
        preds = []
        if self.in_text(cur - 4) and self.lift(cur - 4).kind not in (
            "b",
            "br",
            "ret",
            "trap",
        ):
            preds.append((cur - 4, False))
        i = int(np.searchsorted(dsts, cur))
        while i < len(dsts) and dsts[i] == cur:
            preds.append((int(srcs[i]), True))
            i += 1
        return preds

    @staticmethod
    def _writes_x(x, reg):
        """Whether instruction word x can write general register `reg` (coarse: its Rd/Rt field is reg, minus what
        leaves the general registers alone - stores, branches, SIMD/FP data processing)."""
        if (x & 31) != reg:
            return False
        if (x & 0x0A000000) == 0x08000000 and not bits(
            x, 22, 1
        ):  # (a store: its Rt is read)
            return False
        if (
            (x & 0x1C000000) == 0x14000000
        ):  # (branches, exception, system: B/BL imm, B.cond, CBZ/TBZ, BR/RET)
            return False
        # (SIMD/FP data processing, but FMOV / UMOV to a general register)
        return not (
            (x & 0x0E000000) == 0x0E000000
            and (x & 0x9F20FC00) != 0x1E260000
            and (x & 0xFFE0FC00) != 0x0E003C00
        )

    def _reg_const_back(self, at, reg, reach=0x10000, budget=8192, many=0):
        """The ADRP / ADR (+ ADD #imm) value xREG holds at `at`, following the control flow back from it (every path's nearest
        definition, through ADD xR, xS, #imm and MOV xR, xS), or None: no path defines it so, or two paths with
        different values. A path ends where the register is set any other way, at a ret, at a call when it is
        caller-saved (x0-x18: nothing lives across one), at a function entry, or `reach` bytes away.
        many=N: the sorted values of up to N such definitions instead (None past that)."""
        found = set()
        seen = set()
        todo = [(at, reg, None)]
        while todo and budget > 0:
            cur, r, add_imm = todo.pop()
            for a, _ in self._cfg_preds(cur):
                if (a, r, add_imm) in seen or abs(a - at) > reach:
                    continue
                seen.add((a, r, add_imm))
                budget -= 1
                x = self.word(a)
                kind = self.lift(a).kind
                r_now, imm_now = r, add_imm
                if kind in ("bl", "blr"):
                    if r <= 18:
                        continue
                elif kind == "ret":
                    continue
                elif kind in ("b", "bcond", "br", "trap"):
                    pass
                elif (
                    imm_now is None and (x & 0xFFC00000) == 0x91000000 and (x & 31) == r
                ):
                    imm_now, r_now = bits(x, 10, 12), bits(x, 5, 5)  # ADD xR, xS, #imm
                    if r_now == 31:
                        continue
                elif (x & 0xFFE0FFE0) == 0xAA0003E0 and (x & 31) == r:  # MOV xR, xS
                    r_now = bits(x, 16, 5)
                elif (x & 0x1F000000) == 0x10000000 and (x & 31) == r:  # ADRP / ADR xR
                    imm = bits(x, 5, 19) << 2 | bits(x, 29, 2)
                    imm -= (1 << 21) if imm & (1 << 20) else 0
                    found.add(
                        ((a & ~0xFFF) + (imm << 12) if x >> 31 else a + imm)
                        + (imm_now or 0)
                    )
                    if len(found) > max(many, 1):
                        return None
                    continue
                elif self._writes_x(x, r):
                    continue
                todo.append((a, r_now, imm_now))
        if many:
            return sorted(found) or None
        return found.pop() if len(found) == 1 else None

    @staticmethod
    def _cmp_bound(x):
        """For a jump table's bounds check: N of CMP wI, #N or CCMP wI, #N, #nzcv, cond (the in-range way is the one
        where it compared); -1 for any other flag setter (ADDS / SUBS / ANDS / CCMP / FCMP); None: flags untouched."""
        # CMP #imm (SUBS xzr, xI, #imm), or a SUBS that keeps the difference (chickenrun main 0x7002cd3e54:
        # subs w9, w8, #0xd6 ; b.hi ; ... ldrh w11, [x9, x8, lsl #1] - the table indexed by the compared register)
        if (x & 0x7F800000) == 0x71000000 and not bits(x, 22, 1):
            return bits(x, 10, 12)
        if (x & 0x7FE00C10) == 0x7A400800:  # CCMP #imm5
            return bits(x, 16, 5)
        if (
            (x & 0x3F000000) in (0x31000000, 0x2B000000)
            or (x & 0x7F800000) == 0x72000000
            or (x & 0x7F000000) == 0x6A000000
            or (x & 0x3FE00000) == 0x3A400000
            or (x & 0xFF20FC07) == 0x1E202000
        ):
            return -1
        return None

    def _cmp_back(self, guard, budget=256):
        """The bound of the comparison whose flags `guard` tests, following the control flow back (the nearest flag
        setter on every path, all the same CMP / CCMP #N), or None."""
        found, seen, todo = set(), set(), [guard]
        while todo and budget > 0:
            cur = todo.pop()
            for a, _ in self._cfg_preds(cur):
                if a in seen or guard - a > 0x1000 or a - guard > 0x1000:
                    continue
                seen.add(a)
                budget -= 1
                x = self.word(a)
                n = self._cmp_bound(x)
                if n is not None:
                    if n < 0:
                        return None
                    found.add(n)
                    if len(found) > 1:
                        return None
                    continue
                if self.lift(a).kind in ("bl", "blr", "ret", "br", "trap"):
                    return None
                todo.append(a)
        return found.pop() if len(found) == 1 else None

    def _guard_back(self, at, budget=256):
        """The bounds check of a table read at `at` when it is not on the straight line back: the nearest conditional
        branch on every path back whose way here is 'in range' - falling through b.hi / b.hs, or taking b.ls / b.lo.
        (address, its index count adjustment) or None."""
        seen, todo = set(), [at]
        while todo and budget > 0:
            cur = todo.pop(0)
            for a, taken in self._cfg_preds(cur):
                if a in seen or at - a > 0x4000 or a - at > 0x4000:
                    continue
                seen.add(a)
                budget -= 1
                x = self.word(a)
                if (x & 0xFF000010) == 0x54000000:
                    c = bits(x, 0, 4)
                    if not taken and c in (8, 2):
                        return a, 1 if c == 8 else 0
                    if taken and c in (9, 3):
                        return a, 1 if c == 9 else 0
                    return None  # (another test decides the way here)
                if self.lift(a).kind in ("bl", "blr", "ret", "br", "trap"):
                    continue
                todo.append(a)
        return None

    def jump_table(self, br_pc, entry, end):
        """Resolve `br xN` targets from a bounds-checked jump table, or None."""
        if self.nso.arm32:
            return self.arm32_jumps.get(br_pc)
        r = self._jump_table_static(br_pc, entry, end)
        if r is None:
            r = self._jump_table_fallthrough(br_pc, entry, end)
        if r is None:
            r = self._jump_table_taken(br_pc, entry, end)
        if (
            r is None
            and entry > self.lo
            and not self.inside_fde(br_pc)
            and self.lift(entry - 4).kind not in ("b", "br", "ret", "trap")
        ):
            # (no .eh_frame entry: the piece starts at a branch target - chickenrun main 0x700050e074, the table's own
            # `adr x8, .` - and the guard falls through into it from the code before: cmp w26, #0x10 ; b.hi ; <piece>)
            r = self._jump_table_fallthrough(br_pc, max(self.lo, entry - 4 * 32), end)
        if r is None:
            r = self._jump_table_unguarded(br_pc, entry, end, far=True)
        elif self._jump_table_static(br_pc, entry, end) is None:
            # The emulation replays the guard's index range, but a lookup that recomputes the index from another register
            # after the cmp (Smash's libunwind: cmp w8,#5 ; ... ubfx x8, x19, #4, #3) sees one value for every index: one
            # target, the rest of the table never labelled (FATAL: no function at <a case>). The table as the image holds
            # it is the truth: when it has the emulated targets and more, take it (a stray entry is only an extra label).
            u = self._jump_table_unguarded(br_pc, entry, end)
            if u and set(r) < set(u):
                r = u
        if r is None:
            # no table: a register set to code addresses by ADR on the paths back - hand-written asm's local return
            # address (totk's decompressor: adr x19, 0x700003c44c / adr x19, 0x700003c548 ; ... ; br x19 from three
            # copy loops). A value it doesn't list still goes through the dispatch (a64ir's jtmiss)
            ts = self._reg_const_back(
                br_pc, bits(self.word(br_pc), 5, 5), reach=0x1000, budget=1024, many=8
            )
            if ts and all(entry <= t < end and not t & 3 for t in ts):
                r = ts
        return r

    def _jump_table_static(self, br_pc, entry, end):
        """Clang's compact table, read from the image instead of emulated:
             cmp wI, #N ; b.hi default ; ... adrp xT, page ; add xT, xT, #off ; adr xA, base ;
             ldrb/ldrh wE, [xT, xJ(, lsl #1)] ; add xR, xA, xE(, uxt?) lsl #2 ; br xR
        Where the index comes from doesn't matter (it can be reloaded from a stack spill after the cmp, which the
        emulation can't follow): the count is the guard's, each entry an unsigned offset in instructions from A."""
        rn = bits(self.word(br_pc), 5, 5)
        # the ADD that makes xR, at most 4 instructions before the br (the scheduler can put others in between that
        # leave xR alone - Pikmin 4: add x14, x14, x15, lsl #2 ; sxtw x12, w9 ; br x14)
        add_at = br_pc - 4
        while True:
            w = self.word(add_at)
            if self._writes_x(w, rn):
                break
            # (chickenrun main 0x7003073768, a bytecode interpreter's dispatch: two ADRP+ADD pairs for the handlers
            # scheduled between the ADD and the br; 0x700052c75c: 40 SIMD instructions of the case-0 path in between)
            if (
                br_pc - add_at >= 4 * 64
                or not self.in_text(add_at - 4)
                or self.lift(add_at).kind not in ("op", "asm")
            ):
                return None
            add_at -= 4
            if add_at < entry and self.lift(add_at).kind in ("b", "br", "ret", "trap"):
                return None  # (the piece starts at a branch target between the ADD and the br: the ADD falls into it)
        shifted = (
            (w & 0xFF200000) == 0x8B000000
            and bits(w, 22, 2) == 0
            and bits(w, 10, 6) == 2
        )  # ADD xR, xA, xE, lsl #2
        extended = (
            (w & 0xFFE00000) == 0x8B200000
            and bits(w, 10, 3) == 2
            and bits(w, 13, 3) in (0, 1, 2, 3)
        )  # uxt? #2
        if not (shifted or extended):
            return None
        a_reg, e_reg = bits(w, 5, 5), bits(w, 16, 5)
        adr_t = load = None
        a = add_at - 4
        while (
            self.in_text(a) and add_at - a <= 4 * 8 and (adr_t is None or load is None)
        ):
            x = self.word(a)
            if a < entry and self.lift(a).kind in ("b", "br", "ret", "trap"):
                return None
            if (
                adr_t is None and (x & 0x9F000000) == 0x10000000 and (x & 31) == a_reg
            ):  # ADR xA
                imm = bits(x, 5, 19) << 2 | bits(x, 29, 2)
                adr_t = a + (imm - (1 << 21) if imm & (1 << 20) else imm)
            elif (
                load is None and (x & 31) == e_reg and (x & 0xBFE00C00) == 0x38600800
            ):  # LDRB / LDRH (register)
                size = 2 if bits(x, 30, 1) else 1
                if size == 2 and not bits(x, 12, 1):  # (ldrh: the index scaled by 2)
                    return None
                load = (a, size, bits(x, 5, 5))
            elif (x & 31) in (a_reg, e_reg) and self.lift(a).kind not in ("op", "asm"):
                return None
            a -= 4
        if adr_t is None or load is None:
            return None
        ld_at, size, t_reg = load
        base = None  # ADRP xT + ADD xT, xT, #imm before the load
        a = ld_at - 4
        add_imm = None
        # (a callee-saved table register is loop-invariant: set once at the start of the .eh_frame function, e.g. an
        # interpreter's dispatch loop - which `bl` targets may have split into pieces: the nearest definition back to
        # that start is its ADRP+ADD)
        floor, reach = entry, 4 * 64
        if t_reg >= 19:
            self.inside_fde(br_pc)
            i = bisect.bisect_right(self._fde_los, br_pc) - 1
            if i >= 0 and self._fde_ranges[i][0] < br_pc < self._fde_ranges[i][1]:
                floor, reach = min(entry, self._fde_los[i]), 1 << 30
            else:  # (no .eh_frame entry: every branch target is a start, the piece can be tiny - look back 32 KB)
                floor, reach = min(entry, br_pc - 0x8000), 0x8000
        while a >= floor and ld_at - a <= reach:
            x = self.word(a)
            if (
                add_imm is None
                and (x & 0xFFC00000) == 0x91000000
                and (x & 31) == t_reg
                and bits(x, 5, 5) == t_reg
            ):
                add_imm = bits(x, 10, 12)
            elif (
                add_imm is not None
                and (x & 0x9F000000) == 0x90000000
                and (x & 31) == t_reg
            ):
                imm = bits(x, 5, 19) << 2 | bits(x, 29, 2)
                imm -= (1 << 21) if imm & (1 << 20) else 0
                base = (a & ~0xFFF) + (imm << 12) + add_imm
                break
            elif (x & 31) == t_reg:
                break
            a -= 4
        if base is None:
            # (the table's ADRP+ADD is not on the straight line back: clang hoists it out of a loop, into a block laid
            # out after the br or on another path, and code without an .eh_frame entry is cut into pieces at every
            # branch target - Pikmin 4's inlined small memcpys. Follow the control flow back instead.)
            base = self._reg_const_back(ld_at, t_reg)
        if base is None:
            return None
        count = self._guard_count(ld_at, entry)
        if count is None:
            count = self._index_width_count(ld_at, entry, bits(self.word(ld_at), 16, 5))
        if count is None:
            return None
        lo = base - self.base
        if lo < 0 or lo + count * size > len(self.nso.image):
            return None
        targets = set()
        for i in range(count):
            v = int.from_bytes(
                self.nso.image[lo + i * size : lo + (i + 1) * size], "little"
            )
            t = adr_t + (v << 2)
            # (a target outside [entry, end) is fine: in a function without an .eh_frame entry every branch target is
            # a start, so the piece holding the br can be a few instructions; scan() makes the outside ones entries)
            if not (entry <= t < end) and not (
                self.in_text(t) and abs(t - br_pc) < 0x100000
            ):
                return None
            targets.add(t)
        return sorted(targets)

    def _index_width_count(self, ld_at, entry, j_reg):
        """A table with no bounds check because its index is a bit field (zlib's inflate in chickenrun main:
        `ubfx w9, w25, #1, #2 ; ... ldrb w12, [x10, x9]` - the block type, 4 entries): the count is 1 << the field's
        width, from the UBFX / LSR that last wrote the index on the straight line back."""
        a = ld_at - 4
        while a >= entry and ld_at - a <= 4 * 16:
            x = self.word(a)
            if self._writes_x(x, j_reg):
                if (
                    x & 0x7F800000
                ) == 0x53000000:  # UBFM: UBFX (imms >= immr) or LSR (imms = 31 / 63)
                    immr, imms = bits(x, 16, 6), bits(x, 10, 6)
                    if imms >= immr and imms - immr + 1 <= 8:
                        return 1 << (imms - immr + 1)
                # AND (imm) with a mask of the low k bits (N=1, or a 32-bit element: imms < 32; immr = 0) - chickenrun's
                # bytecode interpreter: and w16, w16, #0x7 ; ... ldrb w1, [x17, x16]
                if (x & 0x7F800000) == 0x12000000 and bits(x, 16, 6) == 0:
                    imms = bits(x, 10, 6)
                    # (up to 6 bits: a byte mask is usually not the bound - `cmp w0, #7 ; csel w9, w28, w8, hi ;
                    # and x8, x9, #0xff`, 0x70002dc024 - and 256 table bytes read past the table make stray labels)
                    if (bits(x, 22, 1) or imms < 31) and imms + 1 <= 6:
                        return 1 << (imms + 1)
                return None
            if self.lift(a).kind not in ("op", "asm"):
                return None
            a -= 4
        return None

    def _guard_count(self, ld_at, entry):
        """The entry count of the bounds check guarding a jump table load at ld_at: the nearest b.hi / b.hs before it
        (else, through the control flow, the guard of a block that branches to it) and the CMP / CCMP #N it tests, or
        None."""
        # the guard: the nearest b.hi / b.hs before the table code, its cmp #N a few instructions before it
        a = ld_at - 4
        guard = None
        while a >= entry and ld_at - a <= 4 * 32:
            x = self.word(a)
            if (x & 0xFF000010) == 0x54000000 and bits(x, 0, 4) in (8, 2):
                guard, plus = a, 1 if bits(x, 0, 4) == 8 else 0
                break
            if self.lift(a).kind in (
                "b",
                "bl",
                "blr",
                "br",
                "ret",
                "trap",
                "bcond",
                "cbz",
                "tbz",
            ):
                break
            a -= 4
        if guard is None:
            # (the check is in a block that branches here: b.ls / b.lo to the table, or a b.hi falling through to a b)
            g = self._guard_back(ld_at)
            if g is None:
                return None
            guard, plus = g
        count = None
        a = guard - 4
        while (
            guard - a <= 4 * 16
        ):  # (stores, a cbz can sit between the cmp and its b.hi)
            x = self.word(a)
            n = self._cmp_bound(x)
            if n is not None:
                count = n + plus if n >= 0 else None
                break
            if (
                self.lift(a).kind not in ("op", "asm")
                and (x & 0x7C000000) != 0x34000000
            ):  # (CBZ / TBZ: no flags)
                break
            a -= 4
        if count is None:
            # (the cmp is further back, or on the way into a guard that is itself a branch target)
            n = self._cmp_back(guard)
            count = n + plus if n is not None else None
        return count if count and count <= 4096 else None

    def _jump_table_unguarded(self, br_pc, entry, end, far=False):
        """A table with no bounds check (the compiler knew the index range - Smash has these):
             adrp xB, page ; add xB, xB, #off ; ... ldrsw xT, [xB, xI, lsl #2] ; add xR, xT, xB ; ... br xR
        The int32 entries are read from the image for as long as they land on instructions inside the function: a
        stray one past the real end is only an extra label."""
        rn = bits(self.word(br_pc), 5, 5)
        add_at = None
        a = br_pc - 4
        while a >= entry and br_pc - a <= 4 * 48:
            w = self.word(a)
            if self.lift(a).kind not in ("op", "asm"):
                return None
            if (w & 0xFFE0FC00) == 0x8B000000 and (
                w & 31
            ) == rn:  # ADD xR, xT, xB (no shift)
                add_at = a
                break
            a -= 4
        if add_at is None:
            return None
        w = self.word(add_at)
        t_reg, b_reg = bits(w, 5, 5), bits(w, 16, 5)
        ld_at = None
        a = add_at - 4
        while a >= entry and add_at - a <= 4 * 48:
            w = self.word(a)
            if self.lift(a).kind not in ("op", "asm"):
                return None
            if (w & 0xFFE00C00) == 0xB8A00800 and (
                w & 31
            ) == t_reg:  # LDRSW xT, [xB, xI / wI (, lsl #2)]
                if bits(w, 5, 5) not in (b_reg,) and bits(w, 16, 5) != b_reg:
                    return None
                if bits(w, 5, 5) != b_reg:  # (add xR, xB, xT order)
                    t_reg, b_reg = b_reg, t_reg
                ld_at = a
                break
            a -= 4
        if ld_at is None or not bits(self.word(ld_at), 12, 1):  # (scaled by 4)
            return None
        base = None  # ADRP xB + ADD xB, xB, #imm before the load
        a = ld_at - 4
        while a >= entry and ld_at - a <= 4 * 64:
            w = self.word(a)
            if (
                base is None
                and (w & 0xFFC00000) == 0x91000000
                and (w & 31) == b_reg
                and bits(w, 5, 5) == b_reg
            ):
                add_imm = bits(w, 10, 12)
                base = ("add", add_imm)
            elif (
                base is not None
                and (w & 0x9F000000) == 0x90000000
                and (w & 31) == b_reg
            ):
                imm = bits(w, 5, 19) << 2 | bits(w, 29, 2)
                if imm & (1 << 20):
                    imm -= 1 << 21
                base = (a & ~0xFFF) + (imm << 12) + base[1]
                break
            elif (w & 31) == b_reg and base is None:
                break
            a -= 4
        count = None
        if not isinstance(base, int) and far:
            # (only as the last resort - far=True, no other form resolved it: the control flow back can reach another
            # switch's guard, and then a table some other form got right would gain the next table's entries.
            # The table register is set far back, not on the straight line: a callee-saved one, loop-invariant in an
            # interpreter-like loop - botw 0x70012156b4: ldrsw x9, [x27, x9, lsl #2] ; add x9, x9, x27 ; br x9, x27 set
            # thousands of instructions earlier, the index bounded by `ccmp w9, #5 ; b.hi`. Unresolved, it made every
            # instruction of the function a dispatch target. Follow the control flow back to the ADRP+ADD; read as many
            # entries as the guard allows, all of which must land in the function.)
            base = self._reg_const_back(ld_at, b_reg)
            count = self._guard_count(ld_at, entry) if base is not None else None
            if count is None:
                return None
        if not isinstance(base, int) or not (
            self.base <= base < self.base + len(self.nso.image) - 4
        ):
            return None
        targets = []
        for i in range(count or 1024):
            o = base - self.base + 4 * i
            if o + 4 > len(self.nso.image):
                if count:
                    return None
                break
            t = base + int.from_bytes(self.nso.image[o : o + 4], "little", signed=True)
            if not (entry <= t < end) or t % 4:
                if count:
                    return None
                break
            targets.append(t)
        return sorted(set(targets)) if len(targets) >= 2 else None

    def _index_regs(self, start, at, idx):
        """The index register plus registers holding the same value in start..at: sources it was
        copied/masked from, and copies of those (the table lookup sometimes recomputes the index
        from another copy after the bounds check)."""

        def copy_src(w):
            if (w & 0x7F800000) == 0x12000000:  # AND (imm)
                return bits(w, 5, 5)
            if (w & 0x7FE0FFE0) == 0x2A0003E0:  # MOV (ORR with zr)
                return bits(w, 16, 5)
            if (w & 0x7F800000) in (
                0x53000000,
                0x13000000,
            ):  # UBFM/SBFM (uxtb, uxth, sxtw...)
                return bits(w, 5, 5)
            return None

        regs = {idx}
        changed = True
        while changed:
            changed = False
            for a in range(start, at, 4):
                w = self.word(a)
                rd, src = w & 31, copy_src(w)
                if src is None or src >= 31 or rd >= 31:
                    continue
                for x, y in ((rd, src), (src, rd)):
                    if x in regs and y not in regs:
                        regs.add(y)
                        changed = True
        return sorted(regs)

    def _set_index(self, mu, regs, i):
        for r in regs:
            mu.reg_write(A.UC_ARM64_REG_X0 + r if r < 29 else A.UC_ARM64_REG_X29, i)

    def _emulate_table(self, br_pc, entry, end, start, idx, count, set_at):
        """Run start..br for each index value (set at address set_at), collect targets."""
        mu = self.emu()
        rn = bits(self.word(br_pc), 5, 5)

        def step_to(frm, to):
            pc = frm
            for _ in range(64):
                if pc == to:
                    return True
                mu.emu_start(pc, 0, count=1)
                pc = mu.reg_read(A.UC_ARM64_REG_PC)
            return False

        targets = []
        try:
            for i in range(count):
                for r in range(29):
                    mu.reg_write(A.UC_ARM64_REG_X0 + r, SCRATCH_MEM + 0x80000)
                mu.reg_write(A.UC_ARM64_REG_SP, SCRATCH_MEM + 0x80000)
                a2 = entry
                while a2 < start:
                    w2 = self.word(a2)
                    if (w2 & 0x1F000000) == 0x10000000 or (
                        w2 & 0xFF800000
                    ) == 0x91000000:
                        mu.emu_start(a2, 0, count=1)
                    a2 += 4
                if set_at != start and not step_to(start, set_at):
                    return None
                self._set_index(mu, [idx], i)
                if not step_to(set_at, br_pc):
                    return None
                t = mu.reg_read(
                    A.UC_ARM64_REG_X0 + rn
                    if rn < 29
                    else (A.UC_ARM64_REG_X29 if rn == 29 else A.UC_ARM64_REG_X30)
                )
                if not self.in_text(
                    t
                ):  # (outside the function: scan makes it an entry of its own)
                    return None
                targets.append(t)
        except uc.UcError:
            return None
        return sorted(set(targets))

    def _jump_table_taken(self, br_pc, entry, end):
        """Form: cmp idx, #N ; b.ls/b.lo table ... table: <address math> ; br"""
        # start of the block holding the br
        s = br_pc
        while (
            s - 4 >= entry
            and br_pc - (s - 4) <= 4 * 12
            and self.lift(s - 4).kind in ("op", "asm")
        ):
            s -= 4
        for g in range(entry, end, 4):
            w = self.word(g)
            if (w & 0xFF000010) != 0x54000000 or bits(w, 0, 4) not in (9, 3):
                continue
            t = g + sext(bits(w, 5, 19), 19) * 4
            if t != s:
                continue
            cw = self.word(g - 4) if g - 4 >= entry else 0
            if (cw & 0x7F80001F) != 0x7100001F or bits(cw, 22, 1):
                continue
            limit = bits(cw, 10, 12)
            count = limit + 1 if bits(w, 0, 4) == 9 else limit
            if count <= 0 or count > 4096:
                continue
            return self._emulate_table(br_pc, entry, end, s, bits(cw, 5, 5), count, s)
        return None

    def _jump_table_fallthrough(self, br_pc, entry, end):
        rn = bits(self.word(br_pc), 5, 5)
        # find the guarding b.hi / b.hs and its cmp, scanning backwards
        a = br_pc - 4
        guard = cmp = None
        while (
            a >= entry and br_pc - a <= 4 * 32
        ):  # (Smash: 18 back, float setup in between)
            w = self.word(a)
            if (w & 0xFF000010) == 0x54000000 and bits(w, 0, 4) in (8, 2):
                guard = a
                break
            if self.lift(a).kind in ("b", "bl", "blr", "br", "ret", "trap"):
                return None
            a -= 4
        if guard is None:
            return None
        a = guard - 4
        while a >= entry and guard - a <= 4 * 8:
            w = self.word(a)
            # SUBS (imm) with Rd = zr, i.e. CMP #imm
            if (w & 0x7F80001F) == 0x7100001F:
                cmp = a
                break
            if self.lift(a).kind != "op":
                return None
            a -= 4
        if cmp is None:
            return None
        w = self.word(cmp)
        if bits(w, 22, 1):
            return None
        limit = bits(w, 10, 12)
        count = limit + 1 if bits(self.word(guard), 0, 4) == 8 else limit
        if count <= 0 or count > 4096:
            return None
        idx = bits(w, 5, 5)
        # window start: back from cmp to the first control-flow instruction
        start = cmp
        while (
            start - 4 >= entry
            and cmp - (start - 4) <= 4 * 12
            and self.lift(start - 4).kind in ("op", "asm")
        ):
            start -= 4
        idx_regs = self._index_regs(start, cmp, idx)
        r = self._fallthrough_emulate(br_pc, entry, start, cmp, idx_regs, count, rn)
        if r is None and start != cmp:
            # the window ahead of the cmp can load through pointers the emulation doesn't have (Lua's llex: ldr x8,[x0,#8];
            # ldrb w8,[x8] before the index is computed): the index registers are set at the cmp anyway, so start there -
            # with the copies found in the whole window (the lookup can recompute the index from one: and x10, x24, #0xff)
            r = self._fallthrough_emulate(br_pc, entry, cmp, cmp, idx_regs, count, rn)
        return r

    def _fallthrough_emulate(self, br_pc, entry, start, cmp, idx_regs, count, rn):
        mu = self.emu()
        targets = []

        def step_to(frm, to):
            # single-step: Unicorn's `until` is unreliable mid translation-block
            pc = frm
            for _ in range(64):
                if pc == to:
                    return True
                mu.emu_start(pc, 0, count=1)
                pc = mu.reg_read(A.UC_ARM64_REG_PC)
            return False

        try:
            for i in range(count):
                for r in range(29):
                    mu.reg_write(A.UC_ARM64_REG_X0 + r, SCRATCH_MEM + 0x80000)
                mu.reg_write(A.UC_ARM64_REG_SP, SCRATCH_MEM + 0x80000)
                # replay address materialization (ADRP/ADR/ADD-imm) from the function entry, so table
                # bases computed before loops or branches are known
                a2 = entry
                while a2 < start:
                    w2 = self.word(a2)
                    if (w2 & 0x1F000000) == 0x10000000 or (
                        w2 & 0xFF800000
                    ) == 0x91000000:
                        mu.emu_start(a2, 0, count=1)
                    a2 += 4
                if not step_to(start, cmp):
                    return None
                self._set_index(mu, idx_regs, i)
                if not step_to(cmp, br_pc):
                    return None
                t = mu.reg_read(
                    A.UC_ARM64_REG_X0 + rn
                    if rn < 29
                    else (A.UC_ARM64_REG_X29 if rn == 29 else A.UC_ARM64_REG_X30)
                )
                if not self.in_text(
                    t
                ):  # (outside the function: scan makes it an entry of its own)
                    return None
                targets.append(t)
        except uc.UcError:
            return None
        return sorted(set(targets))

    # ------------------------------------------------------------ functions

    def computed_target(self, br_pc, entry):
        """True if the br register comes from address arithmetic (a table) rather than a load."""
        rn = bits(self.word(br_pc), 5, 5)
        a = br_pc - 4
        while (
            a >= entry and br_pc - a <= 4 * 32
        ):  # (Smash: 18 back, float setup in between)
            w = self.word(a)
            if self.lift(a).kind not in ("op", "asm"):
                return False
            if (w & 31) == rn:
                if (
                    w & 0x1F000000
                ) == 0x0B000000:  # ADD/SUB (shifted or extended register)
                    return True
                return (w & 0x9F000000) == 0x10000000  # ADR
            a -= 4
        return False

    def scan(self, entry, end):
        """Collect labels and external entries referenced by a function."""
        labels, ext, tables = {entry}, set(), {}
        terminated = False
        for a in range(entry, end, 4):
            ins = self.lift(a)
            if ins.kind in ("b", "bcond"):
                t = ins.target
                if entry <= t < end:
                    labels.add(t)
                elif self.in_text(t):
                    ext.add(t)
            elif ins.kind == "bl":
                if self.in_text(ins.target):
                    ext.add(ins.target)
            elif ins.kind == "br":
                jt = self.jump_table(a, entry, end)
                if jt:
                    # (cases outside the function - a big one the partition split - are entries of their own)
                    tables[a] = [t for t in jt if entry <= t < end]
                    labels.update(tables[a])
                    ext.update(t for t in jt if not entry <= t < end)
                    self.stats["jumptables"] += 1
                elif self.computed_target(a, entry):
                    # unresolved table jump: allow jumping to any instruction of the function
                    tables[a] = "all"
                    self.stats["br_all_labels"] += 1
                else:
                    self.stats["br_dispatch"] += 1
            terminated = ins.kind in ("b", "br", "ret", "trap")
        if not terminated and end < self.hi:
            ext.add(end)
        return labels, ext, tables

    def render_single(self, ins, a, jump, refs):
        """C for one lifted instruction (no batching); used for patch variants."""
        k = ins.kind
        if k == "asm":
            return [emit_asm_batch([ins.asm])]
        if k in ("op", "trap"):
            return [ins.code]
        if k == "b":
            return [jump(ins.target)]
        if k == "bcond":
            return [f"if ({ins.cond}) {{ {jump(ins.target)} }}"]
        if k == "bl":
            t = ins.target
            if self.in_text(t):
                refs.add(t)
                return [f"c->x[30] = {hx(a + 4)}; {fname(t)}(c);"]
            return [f"c->x[30] = {hx(a + 4)}; c->pc = {hx(t)}; rt_dispatch(c);"]
        if k == "blr":
            return [f"c->pc = {ins.target}; c->x[30] = {hx(a + 4)}; rt_dispatch(c);"]
        if k == "br":
            return [
                f"c->pc = {ins.target}; __attribute__((musttail)) return rt_dispatch(c);"
            ]
        if k == "ret":
            return ["return;"]
        raise Unsupported(k)

    def emit_function(self, entry, end, labels, tables, hle):
        if (
            entry in hle
            and hle[entry] in HLE_FWD_OVERLAP
            and not getattr(self, "_fwd_stub", False)
        ):
            # memcpy(dst, src, n) with dst > src and dst - src < n (overlapping, forward) is undefined in C but not on the
            # console: the game's own copy goes forward block by block, so what it already wrote is read again (a
            # pattern repeated - the idiom for filling an array from its first element, and LZ matches), where the
            # native version (memmove) shifts. Those calls run the game's own body; the rest stay native.
            emu = self.emit_function(
                entry, end, labels, tables, {k: v for k, v in hle.items() if k != entry}
            )
            emu[0] = emu[0].replace(
                f"void {fname(entry)}(", f"void {fname(entry)}_emu(", 1
            )
            self._fwd_stub = True
            try:
                stub = self.emit_function(
                    entry, end, labels, tables, hle
                )  # (the usual stub, with its --hle-check line)
            finally:
                self._fwd_stub = False
            return (
                [
                    f"void {fname(entry)}_emu(Cpu *c);",
                    stub[0],
                    f"    if (__builtin_expect(c->x[0] > c->x[1] && c->x[0] - c->x[1] < c->x[2], 0)) return {fname(entry)}_emu(c);",
                ]
                + stub[1:]
                + emu
            )
        out = [f"void {fname(entry)}(Cpu *c) {{"]
        if entry in hle:
            if entry in getattr(
                self, "hle_checked", ()
            ):  # (gen.py --hle-check: runtime64/hle/sdk_check.c)
                out.append(
                    f"    if (__builtin_expect(g_hle_check, 0)) {{ rt_hle_check(c, {hx(entry)}, "
                    f'"{hle[entry]}", {sanitize(hle[entry])}, {fname(entry)}_chk); return; }}'
                )
            out.append(f"    {sanitize(hle[entry])}(c);")
            out.append("}")
            return out
        out.append(f"    FN_ENTER({hx(entry)});")
        batch = []
        refs = set()

        def flush():
            if batch:
                out.append("    " + emit_asm_batch(batch))
                batch.clear()

        def jump(t):
            if entry <= t < end:
                return f"goto L_{t:x};"
            if not self.in_text(t):
                return (
                    f"c->pc = {hx(t)}; __attribute__((musttail)) return rt_dispatch(c);"
                )
            refs.add(t)
            return f"__attribute__((musttail)) return {fname(t)}(c);"

        # Functions with jump tables also get the all-instruction fallback: a table whose emulation
        # missed some cases then still reaches the right instruction instead of aborting.
        all_labels = bool(tables)
        if all_labels:
            labels = set(range(entry, end, 4))
        pads = self.pads_in(entry, end)
        if pads:
            labels = set(labels) | set(pads)
        rando_here = [a for a in range(entry, end, 4) if a - self.base in RANDO_CODE]
        if rando_here:
            labels = set(labels)
            for a in rando_here:
                for w in RANDO_CODE[a - self.base]:
                    v = self.lifter.lift(w, a)
                    if (
                        v.kind in ("b", "bcond")
                        and isinstance(v.target, int)
                        and entry <= v.target < end
                    ):
                        labels.add(v.target)
        last = None
        for a in range(entry, end, 4):
            ins = self.lift(a)
            if a in labels:
                flush()
                out.append(f"L_{a:x}:;")
            if (
                a - self.base in RANDO_CODE
            ):  # randomizer patch site: the active seed picks the instruction
                flush()
                out.append(
                    f"    {{ extern uint32_t rando_word(uint64_t); uint32_t rw = rando_word({hx(a)});"
                )
                first = True
                for w in RANDO_CODE[a - self.base]:
                    v = self.lifter.lift(w, a)
                    out.append(
                        f"    {'if' if first else 'else if'} (rw == {hx(w)}) {{ "
                        + " ".join(self.render_single(v, a, jump, refs))
                        + " }"
                    )
                    first = False
                out.append(
                    "    else { "
                    + " ".join(self.render_single(ins, a, jump, refs))
                    + " } }"
                )
                last = "op"
                continue
            if (
                a in PATCHES
            ):  # hand-written replacement for one instruction (tools/patches.py)
                flush()
                out.append("    " + PATCHES[a](self, a))
                last = "op"
                continue
            fix = WORD_PATCHES.get(a)
            if (
                fix and self.word(a) == fix[0]
            ):  # (only in the binary it was written for: the word must match)
                flush()
                out.append("    " + fix[1])
                last = "op"
                continue
            k = ins.kind
            if k == "asm":
                if len(batch) >= 24:
                    flush()
                batch.append(ins.asm)
                try:
                    emit_asm_batch(batch)
                except Unsupported:
                    batch.pop()
                    flush()
                    batch.append(ins.asm)
                last = k
                continue
            flush()
            if k == "op" or k == "trap":
                out.append("    " + ins.code)
            elif k == "b":
                out.append("    " + jump(ins.target))
            elif k == "bcond":
                out.append(f"    if ({ins.cond}) {{ {jump(ins.target)} }}")
            elif k == "bl":
                t = ins.target
                if self.in_text(t) and self.is_setjmp(
                    t
                ):  # (a longjmp resumes here with x0 != 0)
                    refs.add(t)
                    out.append(
                        f"    c->x[30] = {hx(a + 4)}; if (!RT_SETJMP(c)) {fname(t)}(c);"
                    )
                elif self.in_text(t):
                    refs.add(t)
                    out.append(f"    c->x[30] = {hx(a + 4)}; {fname(t)}(c);")
                else:
                    out.append(
                        f"    c->x[30] = {hx(a + 4)}; c->pc = {hx(t)}; rt_dispatch(c);"
                    )
            elif k == "blr":
                out.append(
                    f"    c->pc = {ins.target}; c->x[30] = {hx(a + 4)}; rt_dispatch(c);"
                )
            elif k == "br":
                jt = tables.get(a)
                if jt == "all":
                    out.append(f"    c->pc = {ins.target}; goto L_dispatch;")
                    continue
                if jt:
                    cases = " ".join(f"case {hx(t)}: goto L_{t:x};" for t in jt)
                    out.append(
                        f"    switch ({ins.target}) {{ {cases} default: break; }}"
                    )
                    out.append(f"    c->pc = {ins.target}; goto L_dispatch;")
                    continue
                out.append(
                    f"    c->pc = {ins.target}; __attribute__((musttail)) return rt_dispatch(c);"
                )
            elif k == "ret":
                out.append("    return;")
            last = k
        flush()
        if last not in ("b", "br", "ret", "trap"):
            out.append(
                "    " + jump(end) if end < self.hi else f"    rt_udf(c, {hx(end)});"
            )
        if all_labels:
            out.append("L_dispatch:")
            cases = " ".join(
                f"case {hx(t)}: goto L_{t:x};" for t in range(entry, end, 4)
            )
            out.append(f"    switch (c->pc) {{ {cases} default: break; }}")
            out.append("    __attribute__((musttail)) return rt_dispatch(c);")
        out.append("}")
        if (
            pads
        ):  # the body, resumable at its landing pads, and its wrapper (LANDING_PRELUDE)
            out[0] = f"static void fb_{entry:x}(Cpu *c) {{"
            cases = " ".join(f"case {hx(p)}: goto L_{p:x};" for p in pads)
            out.insert(
                2,
                "    if (__builtin_expect(lp_resume != 0, 0)) { uint64_t r = lp_resume; lp_resume = 0; "
                f"switch (r) {{ {cases} default: break; }} }}",
            )
            # (a second exception for this frame - a cleanup pad's _Unwind_Resume reaching a catch here - finds the
            # resumed body's frame again)
            out += [
                f"void {fname(entry)}(Cpu *c) {{ RT_LANDING(fb_{entry:x}, {hx(entry)}, {hx(end)}); }}"
            ]
        self._refs = refs
        return out


import json as _json
import os as _os

from patches import PATCHES

_rv = _os.path.join(
    _os.path.dirname(_os.path.abspath(__file__)), "rando", "patch_variants.json"
)
RANDO_CODE = {}
if _os.path.exists(_rv):
    for _a, _ws in _json.loads(Path(_rv).read_text())["code"].items():
        RANDO_CODE[int(_a, 16)] = [int(_w, 16) for _w in _ws]


def write_if_changed(path, text):
    """Leaves unchanged chunks untouched so make only recompiles what a patch affected."""
    try:
        with open(path) as f:
            if f.read() == text:
                return
    except FileNotFoundError:
        pass
    with open(path, "w") as f:
        f.write(text)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("name")
    ap.add_argument("nso")
    ap.add_argument("base", type=lambda s: int(s, 0))
    ap.add_argument("outdir")
    ap.add_argument("--hle")
    ap.add_argument("--chunk", type=int, default=1500)  # functions per file at most
    ap.add_argument(
        "--chunk-bytes", type=int, default=1500000
    )  # and about this much C (even compile times)
    ap.add_argument(
        "--big-fn", type=int, default=100000
    )  # bytes of C from which a function gets its own file
    ap.add_argument("--limit", type=int, default=0)
    ap.add_argument(
        "--simd",
        choices=("asm", "c"),
        default="asm" if platform.machine().lower() in ("arm64", "aarch64") else "c",
    )
    # another game: none of Link's Awakening's instruction patches (tools/patches.py) or randomizer variants,
    # which are keyed by its addresses
    ap.add_argument("--plain", action="store_true")
    # Extra entry points (hex addresses, one per line; the runtime writes the ones it missed to missing_entries.txt):
    # indirect branches into the middle of a function the lifter took for tail calls. Each is lifted as a function
    # of its own, from there to the end of the function containing it, in <name>_extra.c - the other files stay as
    # they are, so adding entries recompiles little.
    ap.add_argument("--entries")
    # SDK HLE checks (runtime64/hle/sdk_check.c, tools/hle/README.md): each function replaced from the --hle list can
    # also run its emulated body against the native one; that body and everything it calls in this module are
    # emitted a second time, with memory accesses into an overlay, in <name>_chk.c.
    ap.add_argument("--hle-check", action="store_true")
    args = ap.parse_args()
    if args.plain:
        PATCHES.clear()
        RANDO_CODE.clear()

    t0 = time.time()
    m = Module(args.name, args.nso, args.base, args.simd)
    starts = m.boundaries()
    hle = {}
    if args.hle and os.path.exists(args.hle):
        want = {
            l.strip()
            for l in Path(args.hle).read_text().splitlines()
            if l.strip() and not l.startswith("#")
        }
        for name, info, shndx, value, size in m.nso.syms:
            if shndx and name in want:
                hle[args.base + value] = name
    m.hle_checked = (
        set(hle) if args.hle_check else set()
    )  # (the --hle list's functions, not the runtime's own)
    for a in m.find_jumpto():
        hle[a] = "libunwind_jumpto"

    # Partition text into functions; any branch/call target outside its function becomes a new
    # boundary (splitting the containing function) until a fixpoint is reached.
    start_set = set(starts)
    for i, w in enumerate(m.words):
        if (w & 0xFC000000) == 0x94000000:
            t = m.lo + i * 4 + sext26(w) * 4
            if m.in_text(t):
                start_set.add(t)
    # Code addresses materialized in registers (callbacks, vtables built at runtime): ADR, or
    # ADRP followed shortly by ADD on the same register.
    adrp_regs = {}
    for i, w in enumerate(m.words):
        pc = m.lo + i * 4
        if (w & 0x9F000000) == 0x10000000:  # ADR
            imm = ((w >> 5) & 0x7FFFF) << 2 | ((w >> 29) & 3)
            if imm & (1 << 20):
                imm -= 1 << 21
            if m.in_text(pc + imm):
                start_set.add(pc + imm)
        elif (w & 0x9F000000) == 0x90000000:  # ADRP
            imm = ((w >> 5) & 0x7FFFF) << 2 | ((w >> 29) & 3)
            if imm & (1 << 20):
                imm -= 1 << 21
            adrp_regs[w & 31] = ((pc & ~0xFFF) + (imm << 12), i)
        elif (w & 0xFFC00000) == 0x91000000:  # ADD (imm, 64-bit, no shift)
            rn = (w >> 5) & 31
            if rn in adrp_regs and i - adrp_regs[rn][1] <= 8:
                t = adrp_regs[rn][0] + ((w >> 10) & 0xFFF)
                if m.in_text(t):
                    start_set.add(t)
    scanned = {}
    rounds = 0
    while True:
        rounds += 1
        order = sorted(start_set)
        new = set()
        for i, a in enumerate(order):
            end = order[i + 1] if i + 1 < len(order) else m.hi
            key = (a, end)
            if key not in scanned:
                scanned[key] = m.scan(a, end)
            new |= scanned[key][1] - start_set
        if not new:
            break
        start_set |= new
    entries = {}
    for i, a in enumerate(order):
        end = order[i + 1] if i + 1 < len(order) else m.hi
        labels, ext, tables = scanned[(a, end)]
        entries[a] = (end, labels, tables)
    print(
        f"{args.name}: {len(starts)} boundaries, {len(entries)} functions, {rounds} rounds, {dict(m.stats)}, "
        f"{time.time() - t0:.0f}s",
        file=sys.stderr,
    )

    os.makedirs(args.outdir, exist_ok=True)
    order = sorted(entries)
    if args.limit:
        order = order[: args.limit]
    nchunks = 0
    ci = 0
    pending = None  # (address, lines, refs) of a big function that starts the next file
    while ci < len(order) or pending:
        body, refs, size, fns = [], set(), 0, []
        while (
            (pending or ci < len(order))
            and len(fns) < args.chunk
            and size < args.chunk_bytes
        ):
            if pending:
                a, lines, r = pending
                pending = None
            else:
                a = order[ci]
                ci += 1
                end, labels, tables = entries[a]
                lines = m.emit_function(a, end, labels, tables, hle)
                r = getattr(m, "_refs", set())
                m._refs = set()
            n = sum(len(l) + 1 for l in lines)
            if (
                n > args.big_fn and fns
            ):  # (a big function gets a file of its own: they compile in parallel)
                pending = (a, lines, r)
                break
            body += lines
            size += n
            fns.append(a)
            refs |= r
            if n > args.big_fn:
                break
        path = os.path.join(args.outdir, f"{args.name}_{nchunks:03d}.c")
        text = ['#include "cpu.h"\n' + ('#include "simd.h"\n' if m.lifter.sc else "")]
        text += [f"void {fname(r)}(Cpu *c);\n" for r in sorted(refs)]
        text += [
            f"void {sanitize(hle[a])}(Cpu *c);\n" for a in sorted(set(hle) & set(fns))
        ]
        checked = sorted(set(m.hle_checked) & set(fns))
        if checked:
            text += [HLE_CHECK_DECL] + [
                f"void {fname(a)}_chk(Cpu *c);\n" for a in checked
            ]
        text += [SETJMP_PRELUDE if any("RT_SETJMP" in l for l in body) else ""]
        text += [LANDING_PRELUDE if any("RT_LANDING" in l for l in body) else ""]
        text += ["\n".join(body), "\n"]
        write_if_changed(path, "".join(text))
        nchunks += 1
        # (the start screen's setup reads these for its progress bar: runtime/gamebuild.c)
        print(
            f"{args.name}: progress {ci}/{len(order)} files {nchunks}",
            file=sys.stderr,
            flush=True,
        )
    for fn in os.listdir(args.outdir):  # an earlier run's extra chunks
        mm = re.fullmatch(re.escape(args.name) + r"_(\d{3})\.c", fn)
        if mm and int(mm.group(1)) >= nchunks:
            os.remove(os.path.join(args.outdir, fn))
    extra_path = os.path.join(args.outdir, f"{args.name}_extra.c")
    extras = {}  # address -> (end, labels, tables)
    if args.entries and os.path.exists(args.entries):
        import bisect

        todo = sorted(
            {
                int(l.split()[0], 16)
                for l in Path(args.entries).read_text().splitlines()
                if l.strip() and not l.startswith("#")
            }
        )
        while todo:
            x = todo.pop()
            if not m.in_text(x) or x in entries or x in extras:
                continue
            k = bisect.bisect_right(order, x) - 1
            if k < 0:
                continue
            end = entries[order[k]][0]
            labels, ext, tables = m.scan(x, end)
            extras[x] = (end, labels, tables)
            todo += [
                t for t in ext if t not in entries and t not in extras
            ]  # (branches back before x)
    text = ['#include "cpu.h"\n' + ('#include "simd.h"\n' if m.lifter.sc else "")]
    body, refs = [], set()
    for x in sorted(extras):
        end, labels, tables = extras[x]
        body += m.emit_function(x, end, labels, tables, hle)
        refs |= getattr(m, "_refs", set())
        m._refs = set()
    text += [f"void {fname(r)}(Cpu *c);\n" for r in sorted(refs)]
    text += [SETJMP_PRELUDE if any("RT_SETJMP" in l for l in body) else ""]
    text += [LANDING_PRELUDE if any("RT_LANDING" in l for l in body) else ""]
    text += ["\n".join(body), "\n"]
    write_if_changed(extra_path, "".join(text))
    if extras:
        print(f"{args.name}: {len(extras)} extra entry points", file=sys.stderr)
    order = sorted(order + list(extras))
    import io

    with io.StringIO() as f:
        f.write('#include "cpu.h"\n')
        for a in order:
            f.write(f"void {fname(a)}(Cpu *c);\n")
        f.write(f"const uint64_t {args.name}_fn_addrs[] = {{\n")
        f.write(",\n".join(hx(a) for a in order))
        f.write("};\n")
        f.write(f"const GuestFn {args.name}_fn_ptrs[] = {{\n")
        f.write(",\n".join(fname(a) for a in order))
        f.write("};\n")
        f.write(f"const uint64_t {args.name}_fn_count = {len(order)};\n")
        write_if_changed(
            os.path.join(args.outdir, f"{args.name}_table.c"), f.getvalue()
        )
    write_chk(args, m, entries, scanned, hle)
    print(
        f"{args.name}: wrote {nchunks} chunks, {time.time() - t0:.0f}s total",
        file=sys.stderr,
    )


if __name__ == "__main__":
    main()
