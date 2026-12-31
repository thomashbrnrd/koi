"""NCE rewriter: a Switch AArch64 module (NSO) -> an image that runs natively on Apple arm64 (macOS, iOS).

Ported from d2r-mobile dm/tools/patch_nso.py (MIT, (c) 2026 jhaizhou; docs/PROVENANCE.md): the generic part -
the site kinds, the key page, the exclusive windows, the x18 jump tables. Its game-specific tables (cuts,
observation gates, parameter slots) stay there; per-game changes here come from games/<title>/ (--hle).

Only the instructions the Apple kernel does not let run as they are are rewritten, once, offline:
  x18 (any use)          -> thread slot K18           (Apple keeps x18 for itself)
  mrs/msr tpidr_el0      -> thread slot KTLS          (the guest's TLS pointer; Apple's libc owns the register)
  mrs tpidrro_el0        -> thread slot KTLR          (Horizon's thread local region; on Apple it is the TSD base)
  svc #n, mrs cntpct/cntvct_el0 -> host gate          (no Horizon kernel; the 19.2 MHz counter is the host's answer)
  mrs cntfrq_el0, ctr_el0, dczid_el0 -> movz/movk     (inline constants: the Switch's 19.2 MHz, its cache line
                                                      sizes; Apple traps ctr_el0 at EL0. A 64-byte line stride is
                                                      safe on Apple's 128-byte lines: every line still gets visited)
  entry of an HLE'd function the module defines (--hle) -> host gate, then ret
Every site becomes `b <block>` into a patch area after the image; a block saves what it borrows, does the work,
and branches back. Thread slots are pthread TSD slots: tpidrro_el0 + 8 * key, where the key numbers are read from
a key page the loader fills in (any key the host's pthread_key_create gives). Nothing is written to code at run
time, so the image can be embedded in a signed executable (iOS).

Usage: patch_nso.py <nso> <out dir> <module name> [--hle <names file>]
Writes <out>/<name>.patched.bin (image + key page + patch area), <name>.layout.json, <name>.gates.tsv
(return point, kind, arg, original offset), <name>.sites.tsv.
"""

import argparse
import bisect
import json
import os
import re
import struct
import sys
from itertools import combinations
from pathlib import Path

import lz4.block
from capstone import CS_ARCH_ARM64, CS_MODE_ARM, Cs

ARM32 = 0x3436332A  # (tools/a32/a32.c)
PAGE = 0x4000  # (Apple's page: the key page and the patch area start on one)
CONSTS = {
    "cntfrq": 19200000,
    "ctr": 0x8444C004,
    "dczid": 4,
}  # (the Switch's: Tegra X1, Cortex-A57)
KEYS = (
    "K18",
    "KTLS",
    "KTLR",
    "KGATE",
)  # key page slots 0..3: "pthread key number * 8", written by the loader
KEY_INDEX = {k: i for i, k in enumerate(KEYS)}


# ---- encoders
def B(frm, to):
    off = to - frm
    assert -(1 << 27) <= off < (1 << 27) and off % 4 == 0, (hex(frm), hex(to))
    return 0x14000000 | ((off >> 2) & 0x3FFFFFF)


def STP(t, t2, n, off):
    return 0xA9000000 | (((off // 8) & 0x7F) << 15) | (t2 << 10) | (n << 5) | t


def LDP(t, t2, n, off):
    return 0xA9400000 | (((off // 8) & 0x7F) << 15) | (t2 << 10) | (n << 5) | t


def STP_PRE(t, t2, n, off):
    return 0xA9800000 | (((off // 8) & 0x7F) << 15) | (t2 << 10) | (n << 5) | t


def LDP_POST(t, t2, n, off):
    return 0xA8C00000 | (((off // 8) & 0x7F) << 15) | (t2 << 10) | (n << 5) | t


def STUR(t, n, off):
    return 0xF8000000 | ((off & 0x1FF) << 12) | (n << 5) | t


def LDUR(t, n, off):
    return 0xF8400000 | ((off & 0x1FF) << 12) | (n << 5) | t


def LDRX(t, n, imm12=0):
    return 0xF9400000 | (imm12 << 10) | (n << 5) | t


def STRX(t, n, imm12=0):
    return 0xF9000000 | (imm12 << 10) | (n << 5) | t


def MRS_TPIDRRO(t):
    return 0xD53BD060 | t


def ADRP(d, pc, target):
    imm = ((target & ~0xFFF) - (pc & ~0xFFF)) >> 12
    assert -(1 << 20) <= imm < (1 << 20)
    return 0x90000000 | ((imm & 3) << 29) | (((imm >> 2) & 0x7FFFF) << 5) | d


def ADDI(d, n, imm12, sh=0):
    return 0x91000000 | (sh << 22) | (imm12 << 10) | (n << 5) | d


def ADDR(d, n, m):
    return 0x8B000000 | (m << 16) | (n << 5) | d


def SUBI(d, n, imm12, sh=0):
    return 0xD1000000 | (sh << 22) | (imm12 << 10) | (n << 5) | d


def BR(n):
    return 0xD61F0000 | (n << 5)


def BLR(n):
    return 0xD63F0000 | (n << 5)


def MOVZ(d, imm16, hw=0):
    return 0xD2800000 | (hw << 21) | (imm16 << 5) | d


def MOVK(d, imm16, hw=0):
    return 0xF2800000 | (hw << 21) | (imm16 << 5) | d


RET = 0xD65F03C0
NOP = 0xD503201F

EXCL_LD = ("ldxr", "ldaxr", "ldxp", "ldaxp", "ldxrb", "ldaxrb", "ldxrh", "ldaxrh")
EXCL_ST = ("stxr", "stlxr", "stxp", "stlxp", "stxrb", "stlxrb", "stxrh", "stlxrh")


def load_nso(path):
    d = Path(path).read_bytes()
    assert d[:4] == b"NSO0", path
    flags = struct.unpack_from("<I", d, 0xC)[0]
    segs = [struct.unpack_from("<III", d, 0x10 + i * 0x10) for i in range(3)]
    bss = struct.unpack_from("<I", d, 0x3C)[0]
    csz = struct.unpack_from("<III", d, 0x60)
    img = bytearray(segs[2][1] + segs[2][2] + bss)
    for i, (fo, mo, sz) in enumerate(segs):
        raw = d[fo : fo + csz[i]]
        if flags >> i & 1:
            raw = lz4.block.decompress(raw, uncompressed_size=sz)
        img[mo : mo + sz] = raw
    return img, segs, d[0x40:0x60].rstrip(b"\0").hex()


class Patcher:
    def __init__(self, img, segs):
        self.IMG = img
        self.TEXT_END = segs[0][2]
        self.RO_OFF, self.DATA_OFF = segs[1][1], segs[2][1]
        self.KEY_PAGE_OFF = (len(img) + PAGE - 1) & ~(PAGE - 1)
        img.extend(bytes(self.KEY_PAGE_OFF + PAGE - len(img)))
        self.PATCH_OFF = len(img)
        self.md = Cs(CS_ARCH_ARM64, CS_MODE_ARM)
        self.md.detail = True
        self.patch = bytearray()
        self.gates = []
        self.stats = {}

    # ---- emission
    def stat(self, k):
        self.stats[k] = self.stats.get(k, 0) + 1

    def here(self):
        return self.PATCH_OFF + len(self.patch)

    def emit(self, w):
        self.patch.extend(struct.pack("<I", w & 0xFFFFFFFF))

    def emit_slot_addr(self, base, key_reg, kind):
        """base = tpidrro_el0 (already in it) + the key page's "key * 8" for kind; key_reg is clobbered."""
        self.emit(ADRP(key_reg, self.here(), self.KEY_PAGE_OFF))
        self.emit(LDRX(key_reg, key_reg, KEY_INDEX[kind]))
        self.emit(ADDR(base, base, key_reg))

    # ---- decoding helpers
    def dis(self, w, addr):
        l = list(self.md.disasm(struct.pack("<I", w), addr))
        assert len(l) == 1, hex(w)
        return l[0]

    @staticmethod
    def num(name):
        m = re.fullmatch(r"[xw](\d+)", name or "")
        return int(m.group(1)) if m else None

    @staticmethod
    def has18(ins):
        return re.search(r"\b[xw]18\b", ins.op_str) is not None

    def regs_in(self, ins):
        s = {int(n) for n in re.findall(r"\b[xw](\d+)\b", ins.op_str)}
        try:
            r, w = ins.regs_access()
            s |= {self.num(ins.reg_name(x)) for x in list(r) + list(w)} - {None}
        except Exception:  # noqa: BLE001, S110 (capstone knows no registers for it)
            pass
        return s

    @staticmethod
    def pick(avoid, n=2):
        out = [r for r in range(16) if r not in avoid and r != 18][:n]
        assert len(out) == n
        return out

    def subst(self, ins, S):
        """x18/w18 -> xS/wS: only the register fields that hold 18 change; checked against the disassembly."""
        w = struct.unpack("<I", ins.bytes)[0]
        want = re.sub(r"\b([xw])18\b", lambda m: f"{m.group(1)}{S}", ins.op_str)
        pos = [p for p in (0, 5, 10, 16) if (w >> p) & 31 == 18]
        for k in range(len(pos), 0, -1):
            for c in combinations(pos, k):
                nw = w
                for p in c:
                    nw = (nw & ~(31 << p)) | (S << p)
                try:
                    dd = self.dis(nw, ins.address)
                except AssertionError:
                    continue
                if dd.mnemonic == ins.mnemonic and dd.op_str == want:
                    return nw
        raise RuntimeError(f"subst fail {ins.address:x} {ins.mnemonic} {ins.op_str}")

    # ---- site blocks
    @staticmethod
    def sp_delta(ins):
        """What an instruction writes back to sp (pre-index [sp, #i]! / post-index [sp], #i); 0: none."""
        m = re.search(r"\[sp, #(-?(?:0x)?[0-9a-f]+)\]!", ins.op_str)
        if m:
            return int(m.group(1), 0)
        m = re.search(r"\[sp\], #(-?(?:0x)?[0-9a-f]+)$", ins.op_str)
        if m:
            return int(m.group(1), 0)
        assert not re.match(r"(sp|wsp),", ins.op_str), (
            f"writes sp: {ins.address:x} {ins.op_str}"
        )
        return 0

    def site_plain(self, ins):
        S, T = self.pick(self.regs_in(ins))
        dlt = self.sp_delta(ins)
        save = (
            -16 if dlt == 0 else -112
        )  # (one that moves sp stores below it: the scratch goes deeper)
        assert dlt == 0 or dlt >= -96, f"sp delta {dlt} at {ins.address:x}"
        start = self.here()
        self.emit(STP(S, T, 31, save))
        self.emit(MRS_TPIDRRO(T))
        self.emit_slot_addr(T, S, "K18")
        self.emit(LDRX(S, T))
        self.emit(self.subst(ins, S))
        self.emit(
            STRX(S, T)
        )  # (always written back: capstone misses some writes, e.g. adds w18)
        self.emit(LDP(S, T, 31, save - dlt))
        self.emit(B(self.here(), ins.address + 4))
        return start

    def site_cond(self, ins):
        w = struct.unpack("<I", ins.bytes)[0]
        S, T = self.pick(self.regs_in(ins))
        tgt = ins.operands[-1].imm
        start = self.here()
        self.emit(STP(S, T, 31, -16))
        self.emit(MRS_TPIDRRO(T))
        self.emit_slot_addr(T, S, "K18")
        self.emit(LDRX(S, T))
        m = ins.mnemonic
        taken = self.here() + 4 * 3
        off = (taken - self.here()) >> 2
        nw = (
            ((w & 0xFF000000) | ((off & 0x7FFFF) << 5) | S)
            if m in ("cbz", "cbnz")
            else ((w & 0xFFF80000) | ((off & 0x3FFF) << 5) | S)
        )
        pc = self.here()
        self.emit(nw)
        dd = self.dis(nw, pc)
        assert dd.mnemonic == m and dd.operands[-1].imm == taken
        self.emit(LDP(S, T, 31, -16))
        self.emit(B(self.here(), ins.address + 4))
        assert self.here() == taken
        self.emit(LDP(S, T, 31, -16))
        self.emit(B(self.here(), tgt))
        return start

    def site_pcrel(self, ins):
        tgt = ins.operands[1].imm
        S, T = self.pick(set())
        start = self.here()
        self.emit(STP(S, T, 31, -16))
        self.emit(MRS_TPIDRRO(T))
        self.emit_slot_addr(T, S, "K18")
        self.emit(ADRP(S, self.here(), tgt))
        if ins.mnemonic == "adr":
            self.emit(ADDI(S, S, tgt & 0xFFF))
        self.emit(STRX(S, T))
        self.emit(LDP(S, T, 31, -16))
        self.emit(B(self.here(), ins.address + 4))
        return start

    def site_br(self, ins, base, count):
        """Jump table br x18 (target = base + 4i): x16 / x17 kept in the red zone, equally spaced landing pads."""
        start = self.here()
        self.emit(STUR(16, 31, -16))
        self.emit(STUR(17, 31, -24))
        self.emit(MRS_TPIDRRO(16))
        self.emit_slot_addr(16, 17, "K18")
        self.emit(LDRX(16, 16))
        self.emit(LDUR(17, 31, -24))
        padbase = start + 4 * 24
        delta = padbase - base
        op = ADDI if delta >= 0 else SUBI
        dl = abs(delta)
        ops, hi, lo = [], dl >> 12, dl & 0xFFF
        while hi:
            h = min(hi, 0xFFF)
            ops.append(op(16, 16, h, 1))
            hi -= h
        if lo:
            ops.append(op(16, 16, lo, 0))
        assert len(ops) <= 12
        for o in ops:
            self.emit(o)
        self.emit(BR(16))
        while self.here() < padbase:
            self.emit(NOP)
        tails = padbase + 4 * count
        for i in range(count):
            self.emit(B(self.here(), tails + 8 * i))
        for i in range(count):
            self.emit(LDUR(16, 31, -16))
            self.emit(B(self.here(), base + 4 * i))
        return start

    def rel_table(self, pre):
        """clang's relative jump table (adrp/add xR = table; ldrsw x18, [xR, xI, lsl #2]; add x18, x18, xR; br x18):
        every target by index, or None when it is not one. The count comes from the cmp #n + b.hi bound."""
        IMG, TEXT_END = self.IMG, self.TEXT_END
        ctx = pre[-16:]
        R = ld = None
        for k in range(len(ctx) - 1, -1, -1):
            p = ctx[k]
            if (
                R is None
                and p.mnemonic == "add"
                and re.fullmatch(r"x18, x18, x(\d+)", p.op_str)
            ):
                R = int(p.op_str.split("x")[-1])
                continue
            if (
                R is not None
                and p.mnemonic == "ldrsw"
                and re.fullmatch(
                    rf"x18, \[x{R}, [xw]\d+(, (lsl|sxtw|uxtw) #2)\]", p.op_str
                )
            ):
                ld = k
                break
        if ld is None:
            return None
        T = None  # (the table base: the latest write to xR in the function, through whole-register moves)
        for k in range(len(pre) - len(ctx) + ld - 1, -1, -1):
            p = pre[k]
            mv = (
                re.fullmatch(rf"x{R}, x(\d+)", p.op_str)
                if p.mnemonic == "mov"
                else None
            )
            if mv:
                R = int(mv.group(1))
                continue
            if (
                p.mnemonic == "add"
                and re.fullmatch(rf"x{R}, x{R}, #(0x)?[0-9a-f]+", p.op_str)
                and k
                and pre[k - 1].mnemonic == "adrp"
                and pre[k - 1].op_str.startswith(f"x{R},")
            ):
                T = pre[k - 1].operands[1].imm + p.operands[2].imm
                break
            if p.mnemonic == "adr" and p.op_str.startswith(f"x{R},"):
                T = p.operands[1].imm
                break
            if (
                R in self.regs_in(p)
                and re.match(rf"[xw]{R}\b", p.op_str)
                and p.mnemonic
                not in (
                    "str",
                    "stur",
                    "stp",
                    "strb",
                    "strh",
                    "cmp",
                    "cmn",
                    "tst",
                    "cbz",
                    "cbnz",
                    "tbz",
                    "tbnz",
                )
            ):
                return None
        n = None
        for k in range(len(ctx) - 1):
            p = ctx[k]
            if not (
                p.mnemonic == "cmp"
                and re.fullmatch(r"[wx]\d+, #(0x)?[0-9a-f]+", p.op_str)
            ):
                continue
            for q in ctx[k + 1 :]:
                if q.mnemonic in ("b.hi", "b.hs", "b.cs"):
                    n = p.operands[1].imm + (1 if q.mnemonic == "b.hi" else 0)
                    break
                if (
                    q.mnemonic.startswith("b")
                    or q.mnemonic
                    in ("cmp", "cmn", "tst", "ccmp", "ccmn", "fcmp", "fccmp")
                    or q.mnemonic.endswith("s")
                    and q.mnemonic
                    not in (
                        "ldrs",
                        "ldrsw",
                        "ldrsb",
                        "ldrsh",
                        "ldurs",
                        "ldursw",
                        "ldursb",
                        "ldursh",
                        "ldpsw",
                        "movs",
                    )
                ):
                    break
        if T is None or not n or n > 4096 or T + 4 * n > len(IMG):
            return None
        tg = [T + struct.unpack_from("<i", IMG, T + 4 * i)[0] for i in range(n)]
        return tg if all(0 <= t < TEXT_END and t % 4 == 0 for t in tg) else None

    def site_br_targets(self, ins, targets):
        """br x18 with targets known offline: compare against each (sub + cbz: flags untouched); none = brk."""
        uniq = sorted(set(targets))
        start = self.here()
        self.emit(STUR(16, 31, -16))
        self.emit(STUR(17, 31, -24))
        self.emit(MRS_TPIDRRO(16))
        self.emit_slot_addr(16, 17, "K18")
        self.emit(LDRX(16, 16))
        tails = self.here() + 16 * len(uniq) + 4
        for i, t in enumerate(uniq):
            self.emit(ADRP(17, self.here(), t))
            self.emit(ADDI(17, 17, t & 0xFFF))
            self.emit(0xCB000000 | (17 << 16) | (16 << 5) | 17)  # sub x17, x16, x17
            off = (tails + 12 * i - self.here()) >> 2
            self.emit(0xB4000000 | ((off & 0x7FFFF) << 5) | 17)  # cbz x17, pad i
        self.emit(0xD4200000 | (0x18 << 5))  # brk #0x18: not one of the targets
        for t in uniq:
            self.emit(LDUR(16, 31, -16))
            self.emit(LDUR(17, 31, -24))
            self.emit(B(self.here(), t))
        return start

    def site_br_tail(self, ins):
        """Indirect tail call br x18: x16 / x17 (IP0 / IP1, not kept across a call) borrowed, not restored."""
        start = self.here()
        self.emit(MRS_TPIDRRO(16))
        self.emit_slot_addr(16, 17, "K18")
        self.emit(LDRX(16, 16))
        self.emit(BR(16))
        return start

    def site_blr(self, ins):
        """Indirect call blr x18 (Breath of the Wild): the return address, then as site_br_tail."""
        start = self.here()
        ret = ins.address + 4
        self.emit(ADRP(30, self.here(), ret))
        self.emit(ADDI(30, 30, ret & 0xFFF))
        self.site_br_tail(ins)
        return start

    def site_mov_sp(self, ins):
        """mov sp, x18 (GRID Autosport's alloca): the scratch registers go under the new sp, and come back from there."""
        start = self.here()
        S, T = 0, 1
        self.emit(STP(S, T, 31, -16))
        self.emit(MRS_TPIDRRO(T))
        self.emit_slot_addr(T, S, "K18")
        self.emit(LDRX(S, T))
        self.emit(LDUR(T, 31, -16))
        self.emit(STUR(T, S, -16))
        self.emit(LDUR(T, 31, -8))
        self.emit(ADDI(31, S, 0))
        self.emit(LDUR(S, 31, -16))
        self.emit(B(self.here(), ins.address + 4))
        return start

    def site_sysreg_read(self, ins, kind):
        N = ins.bytes[0] & 31
        tmp = 16 if N != 16 else 17
        start = self.here()
        self.emit(STUR(tmp, 31, -16))
        self.emit(MRS_TPIDRRO(N))
        self.emit_slot_addr(N, tmp, kind)
        self.emit(LDRX(N, N))
        self.emit(LDUR(tmp, 31, -16))
        self.emit(B(self.here(), ins.address + 4))
        return start

    def site_tpidr_write(self, ins):
        N = struct.unpack("<I", ins.bytes)[0] & 31
        (T,) = self.pick({N}, 1)
        tmp = next(x for x in (16, 17) if x not in (N, T))
        start = self.here()
        self.emit(STUR(T, 31, -16))
        self.emit(STUR(tmp, 31, -24))
        self.emit(MRS_TPIDRRO(T))
        self.emit_slot_addr(T, tmp, "KTLS")
        self.emit(STRX(N, T))
        self.emit(LDUR(tmp, 31, -24))
        self.emit(LDUR(T, 31, -16))
        self.emit(B(self.here(), ins.address + 4))
        return start

    def site_const(self, ins, value):
        N = ins.bytes[0] & 31
        start = self.here()
        if N != 31:
            self.emit(MOVZ(N, value & 0xFFFF))
            self.emit(MOVK(N, value >> 16, 1))
        self.emit(B(self.here(), ins.address + 4))
        return start

    def emit_gate_call(self):
        """After stp x29, x30, [sp, #-16]!: x30 = the gate (thread slot KGATE); x29 borrowed for the key and put
        back from the stack, so the gate sees the guest's x29 (frame chain for backtraces)."""
        self.emit(MRS_TPIDRRO(30))
        self.emit_slot_addr(30, 29, "KGATE")
        self.emit(LDRX(30, 30))
        self.emit(LDRX(29, 31))

    def site_gate(self, ins, kind, arg):
        """svc / mrs cntpct -> host gate; the gate finds the site by its return point (gates.tsv)."""
        start = self.here()
        self.emit(STP_PRE(29, 30, 31, -16))
        self.emit_gate_call()
        self.emit(BLR(30))
        ret = self.here()
        self.emit(LDP_POST(29, 30, 31, 16))
        self.emit(B(self.here(), ins.address + 4))
        self.gates.append((ret, kind, arg, ins.address))
        return start

    def site_hle(self, off, name):
        """The entry of a function the host implements: gate (x30 = the guest caller, at [sp + 8]), then ret."""
        start = self.here()
        self.emit(STP_PRE(29, 30, 31, -16))
        self.emit_gate_call()
        self.emit(BLR(30))
        ret = self.here()
        self.emit(LDP_POST(29, 30, 31, 16))
        self.emit(RET)
        self.gates.append((ret, "hle", name, off))
        return start

    # ---- exclusive windows: a site between ldxr and stxr would clear the monitor; the window is copied whole
    def find_windows(self, insl):
        out = []
        for i, ins in enumerate(insl):
            if ins.mnemonic not in EXCL_LD:
                continue
            j = i
            while j < len(insl) and insl[j].mnemonic not in EXCL_ST:
                j += 1
            if j >= len(insl) or j - i >= 16:
                continue
            if j + 1 < len(insl) and insl[j + 1].mnemonic in ("cbz", "cbnz"):
                j += 1
            seg = insl[i : j + 1]
            if any(self.has18(x) for x in seg):
                out.append(seg)
        return out

    def site_window(self, seg):
        used = set()
        for x in seg:
            used |= self.regs_in(x)
        S, T = self.pick(used)
        lo, hi = seg[0].address, seg[-1].address + 4
        start = self.here()
        self.emit(STP(S, T, 31, -16))
        self.emit(MRS_TPIDRRO(T))
        self.emit_slot_addr(T, S, "K18")
        self.emit(LDRX(S, T))
        copy0 = self.here()
        exits = copy0 + 4 * len(seg)
        ex_targets, words = [], []
        for k, x in enumerate(seg):
            w = struct.unpack("<I", x.bytes)[0]
            if self.has18(x):
                w = self.subst(x, S)
            m = x.mnemonic
            if m in ("cbz", "cbnz", "tbz", "tbnz") or m.startswith("b."):
                tgt = x.operands[-1].imm
                if lo <= tgt < hi:
                    newt = copy0 + (tgt - lo)
                else:  # (exit stub 0 is the fall-through back to hi; targets outside the window from stub 1)
                    ex_targets.append(tgt)
                    newt = exits + 16 * len(ex_targets)
                pc = copy0 + 4 * k
                off = (newt - pc) >> 2
                if m in ("tbz", "tbnz"):
                    w = (w & 0xFFF8001F) | ((off & 0x3FFF) << 5)
                else:
                    w = (w & 0xFF00001F) | ((off & 0x7FFFF) << 5)
                dd = self.dis(w, pc)
                assert dd.operands[-1].imm == newt and dd.mnemonic == m
            else:
                assert m not in ("adr", "adrp", "b", "bl", "br", "blr", "ret") and not (
                    m == "ldr" and "[" not in x.op_str
                ), hex(x.address)
            words.append(w)
        for w in words:
            self.emit(w)
        for t in [hi] + ex_targets:
            self.emit(STRX(S, T))
            self.emit(LDP(S, T, 31, -16))
            self.emit(B(self.here(), t))
            self.emit(NOP)
        return start, lo, hi

    # ---- function boundaries (eh_frame_hdr)
    def func_starts(self):
        IMG = self.IMG
        if struct.unpack_from("<I", IMG, 8)[0] == ARM32:
            return []  # (only asked where x18 is used, which a32.c never does)
        m0 = struct.unpack_from("<I", IMG, 4)[0]
        assert IMG[m0 : m0 + 4] == b"MOD0"
        ehs = m0 + struct.unpack_from("<i", IMG, m0 + 16)[0]

        def rd(o, enc):
            fmt, app = enc & 0xF, enc & 0x70
            v, sz = {
                0x3: (struct.unpack_from("<I", IMG, o)[0], 4),
                0xB: (struct.unpack_from("<i", IMG, o)[0], 4),
                0x4: (struct.unpack_from("<Q", IMG, o)[0], 8),
            }[fmt]
            if app == 0x10:
                v += o
            if app == 0x30:
                v += ehs
            return v, sz

        _, penc, cenc, tenc = IMG[ehs : ehs + 4]
        o = ehs + 4
        _, s = rd(o, penc)
        o += s
        nfde, s = rd(o, cenc)
        o += s
        starts = set()
        for _ in range(nfde):
            a, s = rd(o, tenc)
            o += s
            _, s = rd(o, tenc)
            o += s
            starts.add(a)
        return sorted(x for x in starts if x < self.TEXT_END)

    def scan(self):
        """Every site, by a linear scan of the text (register fields, not capstone's access reports)."""
        kinds = {}
        IMG = self.IMG
        for o in range(0, self.TEXT_END, 4):
            w = struct.unpack_from("<I", IMG, o)[0]
            if w & 0xFFE0001F == 0xD4000001:
                kinds[o] = ("svc", (w >> 5) & 0xFFFF)
                continue
            if w & 0xFFFFFFE0 == 0xD53BD040:
                kinds[o] = ("tpidr_r", None)
                continue
            if w & 0xFFFFFFE0 == 0xD51BD040:
                kinds[o] = ("tpidr_w", None)
                continue
            if w & 0xFFFFFFE0 == 0xD53BD060:
                kinds[o] = ("tpidrro_r", None)
                continue
            if w & 0xFFFFFFE0 == 0xD53BE020:
                kinds[o] = ("cntpct", w & 31)
                continue
            if w & 0xFFFFFFE0 == 0xD53BE040:
                kinds[o] = ("cntvct", w & 31)
                continue
            if w & 0xFFFFFFE0 == 0xD53BE000:
                kinds[o] = ("cntfrq", w & 31)
                continue
            if w & 0xFFFFFFE0 == 0xD53B0020:
                kinds[o] = ("ctr", w & 31)
                continue
            if w & 0xFFFFFFE0 == 0xD53B00E0:
                kinds[o] = ("dczid", w & 31)
                continue
            if not any((w >> p) & 31 == 18 for p in (0, 5, 10, 16)):
                continue  # (x18 is always in one of these fields)
            for ins in self.md.disasm(IMG[o : o + 4], o):
                if self.has18(ins):
                    kinds[o] = ("x18", None)
        return kinds

    def run(self, hle_entries=()):
        IMG = self.IMG
        kinds = self.scan()
        starts = self.func_starts()

        def func_of(a):
            i = bisect.bisect_right(starts, a) - 1
            return (
                (starts[i], starts[i + 1] if i + 1 < len(starts) else self.TEXT_END)
                if i >= 0
                else (a, a + 4)
            )

        done, windows, jumps = set(), [], {}
        for fa, fb in sorted({func_of(a) for a, (k, _) in kinds.items() if k == "x18"}):
            insl = list(self.md.disasm(bytes(IMG[fa:fb]), fa))
            ws = self.find_windows(insl)
            for wseg in ws:
                windows.append(wseg)
                done |= {x.address for x in wseg}
            for j, ins in enumerate(insl):
                if not (ins.mnemonic == "br" and ins.op_str == "x18"):
                    continue
                base = width = None
                ctx = insl[max(0, j - 8) : j]
                for p in reversed(ctx):
                    if p.mnemonic == "adr" and p.op_str.startswith("x18,"):
                        base = p.operands[1].imm
                        break
                for p in reversed(ctx):
                    if (
                        p.mnemonic == "add"
                        and p.op_str.startswith("x18, x18,")
                        and "lsl #2" in p.op_str
                    ):
                        idx = self.num(p.reg_name(p.operands[2].reg))
                        for q in reversed(ctx):
                            if (
                                q.mnemonic in ("ldrb", "ldrsb")
                                and self.num(q.reg_name(q.operands[0].reg)) == idx
                            ):
                                width = 256
                            if (
                                q.mnemonic in ("ldrh", "ldrsh")
                                and self.num(q.reg_name(q.operands[0].reg)) == idx
                            ):
                                width = 65536
                            if width:
                                break
                        break
                if not (base and width):
                    tab = self.rel_table(insl[:j])
                    jumps[ins.address] = ("targets", tab) if tab else ("tail", None)
                    continue
                jumps[ins.address] = (base, width)
            inwin = {x.address for wseg in ws for x in wseg}
            heads = {wseg[0].address for wseg in ws}
            for x in insl:  # (nothing may branch into the middle of a window)
                if x.mnemonic in (
                    "b",
                    "bl",
                    "cbz",
                    "cbnz",
                    "tbz",
                    "tbnz",
                ) or x.mnemonic.startswith("b."):
                    t = x.operands[-1].imm
                    assert not (t in inwin and t not in heads), (
                        f"branch into window {x.address:x}"
                    )

        def put_branch(at, to):
            struct.pack_into("<I", IMG, at, B(at, to))

        for wseg in windows:
            st, lo, _hi = self.site_window(wseg)
            self.stat("window")
            put_branch(lo, st)
        for a in sorted(kinds):
            if a in done:
                continue
            k, arg = kinds[a]
            ins = self.dis(struct.unpack_from("<I", IMG, a)[0], a)
            if k == "x18":
                m = ins.mnemonic
                if m == "br" and jumps[a][0] == "targets":
                    st = self.site_br_targets(ins, jumps[a][1])
                    self.stat("br_tab")
                elif m == "br" and jumps[a][0] == "tail":
                    st = self.site_br_tail(ins)
                    self.stat("br_tail")
                elif m == "br":
                    st = self.site_br(ins, *jumps[a])
                    self.stat("br")
                elif m in ("cbz", "cbnz", "tbz", "tbnz"):
                    st = self.site_cond(ins)
                    self.stat("cond")
                elif m in ("adr", "adrp"):
                    st = self.site_pcrel(ins)
                    self.stat("pcrel")
                elif m == "blr":
                    st = self.site_blr(ins)
                    self.stat("blr")
                elif m == "mov" and ins.op_str == "sp, x18":
                    st = self.site_mov_sp(ins)
                    self.stat("mov_sp")
                elif m in ("ret", "b", "bl") or (m == "ldr" and "[" not in ins.op_str):
                    raise RuntimeError(
                        f"{a:x} {m} {ins.op_str}: x18 site kind not handled"
                    )
                else:
                    st = self.site_plain(ins)
                    self.stat("plain")
            elif k == "tpidr_r":
                st = self.site_sysreg_read(ins, "KTLS")
                self.stat(k)
            elif k == "tpidrro_r":
                st = self.site_sysreg_read(ins, "KTLR")
                self.stat(k)
            elif k == "tpidr_w":
                st = self.site_tpidr_write(ins)
                self.stat(k)
            elif k in CONSTS:
                st = self.site_const(ins, CONSTS[k])
                self.stat(k)
            else:
                st = self.site_gate(ins, k, arg)
                self.stat(k)  # svc, cntpct, cntvct
            put_branch(a, st)
        for off, name in hle_entries:
            assert off not in kinds and not any(
                w[0].address <= off < w[-1].address + 4 for w in windows
            ), f"HLE entry {name} at {off:#x} is itself a rewrite site"
            put_branch(off, self.site_hle(off, name))
            self.stat("hle")
        self.kinds, self.windows, self.jumps, self.done = kinds, windows, jumps, done
        return self


def module_symbols(img):
    """name -> offset of the functions a module defines (its dynamic symbol table)."""
    m0 = struct.unpack_from("<I", img, 4)[0]
    dyn = m0 + struct.unpack_from("<i", img, m0 + 4)[0]
    tags = {}
    o = dyn
    while True:
        t, v = struct.unpack_from("<QQ", img, o)
        if t == 0:
            break
        tags[t] = v
        o += 16
    symtab, strtab = tags[6], tags[5]
    nsyms = (
        struct.unpack_from("<I", img, tags[4] + 4)[0]
        if 4 in tags
        else (strtab - symtab) // 24
    )
    out = {}
    for i in range(1, nsyms):
        name_off, info, _, shndx, value, _ = struct.unpack_from(
            "<IBBHQQ", img, symtab + 24 * i
        )
        if shndx and (info & 0xF) == 2:
            e = img.index(0, strtab + name_off)
            out[img[strtab + name_off : e].decode()] = value
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("nso")
    ap.add_argument("out")
    ap.add_argument("name")
    ap.add_argument(
        "--hle",
        help="file: the module-defined functions the host implements, one mangled name a line",
    )
    ap.add_argument(
        "--words",
        default="",
        help="offset:old:new,... (hex): instructions the game's fixes replace",
    )
    a = ap.parse_args()
    img, segs, build_id = load_nso(a.nso)
    words = [tuple(int(v, 16) for v in w.split(":")) for w in a.words.split(",") if w]
    if all(struct.unpack_from("<I", img, off)[0] == old for off, old, _ in words):
        for off, _, new in words:
            struct.pack_into("<I", img, off, new)
    else:
        print(
            f"{a.name}: another version than the one its fixes are for: played without them"
        )
    hle = []
    if a.hle and os.path.exists(a.hle):
        names = Path(a.hle).read_text().split()
        syms = module_symbols(img) if names else {}
        for n in names:
            if n in syms:
                hle.append((syms[n], n))
    p = Patcher(img, segs).run(hle)
    os.makedirs(a.out, exist_ok=True)
    P = lambda ext: os.path.join(a.out, f"{a.name}.{ext}")
    image = p.IMG + p.patch
    image.extend(bytes(((len(image) + PAGE - 1) & ~(PAGE - 1)) - len(image)))
    Path(P("patched.bin")).write_bytes(image)
    layout = {
        "name": a.name,
        "build_id": build_id,
        "text_end": p.TEXT_END,
        "ro_off": p.RO_OFF,
        "data_off": p.DATA_OFF,
        "key_page_off": p.KEY_PAGE_OFF,
        "key_page_size": PAGE,
        "patch_off": p.PATCH_OFF,
        "size": len(image),
        "keys": list(KEYS),
        "stats": p.stats,
        "gates": len(p.gates),
    }
    Path(P("layout.json")).write_text(json.dumps(layout, indent=1))
    with open(P("gates.tsv"), "w") as f:
        f.writelines(
            f"{ret:#x}\t{k}\t{arg}\t{orig:#x}\n" for ret, k, arg, orig in p.gates
        )
    with open(P("sites.tsv"), "w") as f:
        for x in sorted(p.kinds):
            if x not in p.done:
                f.write(f"{x:#x}\t{p.kinds[x][0]}\n")
        f.writelines(
            f"{wseg[0].address:#x}\tW\t{wseg[-1].address + 4:#x}\n"
            for wseg in p.windows
        )
        for x, (b, c) in p.jumps.items():
            if b == "tail":
                f.write(f"{x:#x}\tJTAIL\n")
            elif b == "targets":
                f.write(
                    f"{x:#x}\tJT\t{len(set(c))}\t{','.join(f'{t:#x}' for t in sorted(set(c)))}\n"
                )
            else:
                f.write(f"{x:#x}\tJ\t{b:#x}\t{c}\n")
    print(
        f"{a.name}: {p.stats} patch {len(p.patch):#x} bytes, gates {len(p.gates)}, image {len(image):#x}"
    )


if __name__ == "__main__":
    sys.exit(main())
