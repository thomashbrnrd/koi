"""AArch64 -> LLVM IR (text) for one guest function.

ABI (the same as lasrecomp's runtime64, so its HLE runtime runs this code unchanged during P0):
    define void @f_<addr>(ptr noalias %c)        ; %c: struct Cpu (runtime64/cpu.h)

Guest registers live in allocas for the whole function (mem2reg/SROA turn them into SSA values, i.e. host
registers); NZCV is four i1 allocas. They are written back to the Cpu struct only where something else may look
at them: calls, tail calls, returns, and the instructions that still go through a C fallback (each syncs only the
registers its C text names). V registers (FP/SIMD) stay in the Cpu struct in this version.

Instructions not lifted natively here use lasrecomp's C for that one instruction (its Lifter, simd='c'), wrapped as
an always_inline thunk in <chunk>_t.c and linked into the chunk's IR before optimization
(clang -Xclang -mlink-builtin-bitcode), so they inline like native code. Native coverage grows by moving
instruction classes out of the fallback; tests/difftest.py checks every native lowering against lasrecomp's C.

Memory: guest address == host address. Cpu accesses and guest accesses carry disjoint !alias.scope metadata, so
LLVM may keep registers in host registers across guest loads and stores.

P2 (fast ABI, pipeline/abi.py): a function the analysis proves AAPCS64-clean is emitted as
    define <FAST_CC> {i64, i64} @g_<addr>(ptr noalias %c, i64 x0, .., i64 x8, i64 sp, i64 x29, i64 x30)
returning x0/x1, plus a stub f_<addr>(Cpu*) that unpacks Cpu for indirect calls and the runtime. Direct calls and
tail calls to a fast function pass registers (undef for the ones it never reads) with no Cpu sync; callee-saved
x19-x28 stay Cpu-canonical at call boundaries (abi.py's docstring has the whole contract).
"""

import platform
import re

from lifter import Unsupported, bits, decode_bit_masks, hx, ones, sext

OFF_SP, OFF_PC, OFF_NZCV = 256, 264, 272
CPU_MD = "!alias.scope !3, !noalias !4"
MEM_MD = "!alias.scope !4, !noalias !3"
MD_DEFS = (
    '!0 = distinct !{!0, !"nx.domain"}\n!1 = distinct !{!1, !0, !"nx.cpu"}\n'
    '!2 = distinct !{!2, !0, !"nx.guest"}\n!3 = !{!1}\n!4 = !{!2}\n'
)
ATTRS = (
    'attributes #0 = { uwtable "frame-pointer"="none" }\nattributes #1 = { noinline }\n'
)
HELPERS = ""  # (no module-level helpers in this version)
# Whole-state sync points (calls, returns, tail calls, runtime fallbacks) are emitted as placeholders and resolved
# when the function is complete (Fn.finalize): a save stores only the registers the function may have changed
# (the others still hold the right value in Cpu), a load reloads only those it uses.
SAVE = ";@SAVE"
LOAD = ";@LOAD"
# fast ABI placeholders: SAVEC stores the changed callee-saved x19-x28 (Cpu-canonical at a fast call); RETSAVE, at a
# fast function's exit, stores back the x19-x28 some sync wrote into Cpu on the way (their restored values); LOADX
# is the entry load of x19-x28. (sp, x29, x30 are not Cpu-canonical at a fast call: whoever enters fast code from
# the Cpu* ABI - the trampoline, a Cpu* function calling a fast one directly - puts them back in Cpu itself.)
SAVEC = ";@SAVEC"
RETSAVE = ";@RETSAVE"
LOADX = ";@LOADX"
SAVE_NR = ";@SAVE_NR"  # (SAVE before a noreturn trap: does not count for RETSAVE)
ALL_REGS = tuple(range(32))  # 0..30 and 31 = sp
# the fast ABI's convention: every argument in a host register (x86-64: regcall; AArch64: preserve_none, x20-x28,
# x0-x7, x9-x15). The IR is compiled for the machine that generates it (docs/PLATFORMS.md).
FAST_CC = (
    "preserve_nonecc"
    if platform.machine().lower() in ("arm64", "aarch64")
    else "x86_regcallcc"
)
FAST_RET = "{i64, i64}"
FAST_PARAMS = tuple(range(9)) + (31, 29, 30)  # (abi.PARAM_REGS)
FAST_DECL = ", ".join(["ptr"] + ["i64"] * len(FAST_PARAMS))
CREGS = tuple(range(19, 29))
KEEP = tuple(range(19, 32))

RE_X = re.compile(r"c->x\[(\d+)\]")
RE_FLAGS = re.compile(
    r"nzcv|FLAG_|COND_|\b(?:adds|subs|adcs|sbcs|logic|adc|sbc)(?:32|64)\("
)


def fallback_sync(code):
    """(registers, flags, full) a fallback instruction's C text reads or writes. full: it calls into the runtime
    (svc, dispatch, ticks, traps), which may look at anything."""
    if "rt_" in code:
        return ALL_REGS, True, True
    regs = {int(r) for r in RE_X.findall(code)}
    if "c->sp" in code:
        regs.add(31)
    return tuple(sorted(regs)), bool(RE_FLAGS.search(code)), False


def cst(v, nbits):
    v &= ones(nbits)
    return str(v - (1 << nbits) if v >> (nbits - 1) else v)


def ty(sf):
    return "i64" if sf else "i32"


class Thunks:
    """The C fallbacks of one chunk: one always_inline function per distinct C text."""

    def __init__(self, prefix):
        self.prefix = prefix
        self.by_code = {}

    def get(self, code):
        name = self.by_code.get(code)
        if name is None:
            name = f"nxt_{self.prefix}_{len(self.by_code)}"
            self.by_code[code] = name
        return name

    def c_source(self):
        out = [
            "// (generated by nxnative pipeline/nxgen.py) C fallbacks, inlined into the chunk's IR\n",
            '#include "cpu.h"\n#include "simd.h"\n',
        ]
        for code, name in self.by_code.items():
            out.append(
                f"__attribute__((always_inline)) void {name}(Cpu *c) {{ {code} }}\n"
            )
        return "".join(out)


class Fn:
    """IR text builder for one function."""

    def __init__(self, decls):
        self.body = []
        self.n = 0
        self.cur = "entry"
        self.term = False
        self.decls = decls  # module-level: name -> declaration line
        self.used, self.dirty = set(), set()  # guest registers read / written (31 = sp)
        self.f_used = self.f_dirty = False  # NZCV
        self.params = ()  # fast ABI: registers that arrive as parameters (not in Cpu)
        self.unchanged = (
            set()
        )  # parameters the function has not written (a sync stores their entry value)
        self.cpu_written = set()  # registers stored to Cpu by explicit syncs
        self.pc = None  # the guest instruction being lowered
        self.volatile_pcs = (
            frozenset()
        )  # its guest loads are volatile there (spin_loop_pcs)

    # ---------------------------------------------------------------- basics

    def tmp(self):
        self.n += 1
        return f"%v{self.n}"

    def block(self, prefix):
        self.n += 1
        return f"{prefix}{self.n}"

    def e(self, s):
        if (
            self.term
        ):  # (code after a terminator that nothing branches to: a block of its own)
            self.start(self.block("dead"))
        self.body.append("  " + s)

    def op(self, s):
        t = self.tmp()
        self.e(f"{t} = {s}")
        return t

    def start(self, label):
        if not self.term:
            self.body.append(f"  br label %{label}")
        self.body.append(f"{label}:")
        self.cur = label
        self.term = False

    def end(self, s):
        self.e(s)
        self.term = True

    def declare(self, name, line):
        self.decls.setdefault(name, line)

    def intr(self, name, sig):
        self.declare(name, f"declare {sig.replace('@', '@' + name, 1)}")
        return f"@{name}"

    # ---------------------------------------------------------------- guest state

    @staticmethod
    def slot(r):
        return "%rsp" if r == 31 else f"%r{r}"

    def x(self, r, sp=False):
        if r == 31 and not sp:
            return "0"
        self.used.add(r)
        return self.op(f"load i64, ptr {self.slot(r)}")

    def w(self, r, sp=False):
        if r == 31 and not sp:
            return "0"
        return self.op(f"trunc i64 {self.x(r, sp)} to i32")

    def rd(self, sf, r, sp=False):
        return self.x(r, sp) if sf else self.w(r, sp)

    def setr(self, sf, r, val, sp=False):
        """Rd = val (i64 if sf else i32, zero-extended); register 31 is zr unless sp."""
        if r == 31 and not sp:
            return
        if not sf:
            val = self.op(f"zext i32 {val} to i64")
        self.dirty.add(r)
        self.unchanged.discard(r)
        self.e(f"store i64 {val}, ptr {self.slot(r)}")

    def flag(self, f):
        self.f_used = True
        return self.op(f"load i1, ptr %f{f}")

    def setflags(self, n, z, c, v):
        self.f_dirty = True
        for f, val in zip("nzcv", (n, z, c, v)):
            self.e(f"store i1 {val}, ptr %f{f}")

    def cpu_ptr(self, off):
        return self.op(f"getelementptr inbounds i8, ptr %c, i64 {off}")

    def cpu_ld(self, off):
        return self.op(f"load i64, ptr {self.cpu_ptr(off)}, align 8, {CPU_MD}")

    def cpu_st(self, off, val):
        self.e(f"store i64 {val}, ptr {self.cpu_ptr(off)}, align 8, {CPU_MD}")

    def store_state(self, regs=ALL_REGS, flags=True, explicit=False, noreturn=False):
        if regs == ALL_REGS and flags and not explicit:
            self.e(SAVE_NR if noreturn else SAVE)
            return
        self.used.update(regs)
        self.cpu_written.update(regs)
        for r in regs:
            self.cpu_st(
                OFF_SP if r == 31 else 8 * r, self.op(f"load i64, ptr {self.slot(r)}")
            )
        if flags:
            acc = None
            for f, sh in zip("nzcv", (31, 30, 29, 28)):
                b = self.op(f"zext i1 {self.flag(f)} to i64")
                b = self.op(f"shl i64 {b}, {sh}")
                acc = b if acc is None else self.op(f"or i64 {acc}, {b}")
            self.cpu_st(OFF_NZCV, acc)

    def load_state(self, regs=ALL_REGS, flags=True, explicit=False):
        if regs == ALL_REGS and flags and not explicit:
            self.e(LOAD)
            return
        self.used.update(regs)
        self.dirty.update(regs)
        self.unchanged.difference_update(regs)
        self.f_used |= flags
        self.f_dirty |= flags
        for r in regs:
            self.e(
                f"store i64 {self.cpu_ld(OFF_SP if r == 31 else 8 * r)}, ptr {self.slot(r)}"
            )
        if flags:
            nz = self.cpu_ld(OFF_NZCV)
            for f, sh in zip("nzcv", (31, 30, 29, 28)):
                b = self.op(f"lshr i64 {nz}, {sh}")
                self.e(f"store i1 {self.op(f'trunc i64 {b} to i1')}, ptr %f{f}")

    def finalize(self):
        """Resolve the placeholders: SAVE stores what the function may have changed, LOAD loads what it uses (LOADX:
        except the parameters), SAVEC the changed x19-x28, RETSAVE the x19-x30/sp some sync wrote to Cpu."""
        touched = tuple(sorted(self.used | self.dirty))
        dirty = tuple(sorted(self.dirty))
        f_touched = self.f_used or self.f_dirty
        body, self.body, term = self.body, [], self.term
        kinds = {line.strip() for line in body if line.startswith("  ;@")}
        written = set(self.cpu_written)
        if SAVE in kinds:
            written |= self.dirty
        if SAVEC in kinds:
            written |= self.dirty & set(CREGS)
        retsave = tuple(sorted(written & set(CREGS)))
        out = []
        for line in body:
            s = line.strip()
            if s in (SAVE, LOAD, SAVEC, RETSAVE, LOADX, SAVE_NR):
                self.body, self.term = [], False
                if s == SAVE or s == SAVE_NR:
                    self.store_state(dirty, self.f_dirty, explicit=True)
                elif s == LOAD:
                    self.load_state(touched, f_touched, explicit=True)
                elif s == SAVEC:
                    self.store_state(
                        tuple(r for r in dirty if r in CREGS), False, explicit=True
                    )
                elif s == RETSAVE:
                    self.store_state(retsave, False, explicit=True)
                else:  # (the rest is dead on entry: not live-in, abi.py)
                    self.load_state(
                        tuple(
                            r for r in touched if r in CREGS and r not in self.params
                        ),
                        False,
                        explicit=True,
                    )
                out += self.body
            else:
                out.append(line)
        self.body, self.term = out, term
        return out

    # ---------------------------------------------------------------- guest memory

    def ld(self, t, ea):
        p = self.op(f"inttoptr i64 {ea} to ptr")
        # (in a call-free loop: volatile, so LLVM keeps re-reading it - see spin_loop_pcs)
        vol = "volatile " if self.pc in self.volatile_pcs else ""
        return self.op(f"load {vol}{t}, ptr {p}, align 1, {MEM_MD}")

    def st(self, t, ea, val):
        p = self.op(f"inttoptr i64 {ea} to ptr")
        self.e(f"store {t} {val}, ptr {p}, align 1, {MEM_MD}")

    # ---------------------------------------------------------------- arithmetic helpers

    def ror(self, t, v, amt):
        return self.op(
            f"call {t} {self.intr(f'llvm.fshr.{t}', f'{t} @({t}, {t}, {t})')}({t} {v}, {t} {v}, {t} {amt})"
        )

    def nz(self, t, r):
        return self.op(f"icmp slt {t} {r}, 0"), self.op(f"icmp eq {t} {r}, 0")

    def add_flags(self, t, a, b, r, carry=None):
        n, z = self.nz(t, r)
        c = carry or self.op(f"icmp ult {t} {r}, {a}")
        v = self.op(
            f"icmp slt {t} {self.op(f'and {t} {self.op(f"xor {t} {a}, {r}")}, {self.op(f"xor {t} {b}, {r}")}')}, 0"
        )
        self.setflags(n, z, c, v)

    def sub_flags(self, t, a, b, r):
        n, z = self.nz(t, r)
        c = self.op(f"icmp uge {t} {a}, {b}")
        v = self.op(
            f"icmp slt {t} {self.op(f'and {t} {self.op(f"xor {t} {a}, {b}")}, {self.op(f"xor {t} {a}, {r}")}')}, 0"
        )
        self.setflags(n, z, c, v)

    def adds(self, t, a, b):
        r = self.op(f"add {t} {a}, {b}")
        self.add_flags(t, a, b, r)
        return r

    def subs(self, t, a, b):
        r = self.op(f"sub {t} {a}, {b}")
        self.sub_flags(t, a, b, r)
        return r

    def adc(self, t, a, b, setf):
        cin = self.flag("c")
        r = self.op(
            f"add {t} {self.op(f'add {t} {a}, {b}')}, {self.op(f'zext i1 {cin} to {t}')}"
        )
        if setf:
            carry = self.op(
                f"select i1 {cin}, i1 {self.op(f'icmp ule {t} {r}, {a}')}, i1 {self.op(f'icmp ult {t} {r}, {a}')}"
            )
            self.add_flags(t, a, b, r, carry)
        return r

    def logic_flags(self, t, r):
        n, z = self.nz(t, r)
        self.setflags(n, z, "false", "false")

    def cond(self, cc):
        if cc >= 14:
            return "true"
        base = cc >> 1
        if base < 4:
            r = self.flag("zcnv"[base])
        elif base == 4:  # hi
            r = self.op(
                f"and i1 {self.flag('c')}, {self.op(f'xor i1 {self.flag("z")}, true')}"
            )
        elif base == 5:  # ge
            r = self.op(f"icmp eq i1 {self.flag('n')}, {self.flag('v')}")
        else:  # gt
            ge = self.op(f"icmp eq i1 {self.flag('n')}, {self.flag('v')}")
            r = self.op(f"and i1 {self.op(f'xor i1 {self.flag("z")}, true')}, {ge}")
        return self.op(f"xor i1 {r}, true") if cc & 1 else r

    def shift(self, sf, v, typ, amt):
        t = ty(sf)
        if amt == 0 and typ != 3:
            return v
        if typ == 3:
            return self.ror(t, v, amt)
        return self.op(f"{('shl', 'lshr', 'ashr')[typ]} {t} {v}, {amt}")

    def extend(self, r, option, sh):
        """lasrecomp's extend_expr: 64-bit."""
        v = self.x(r)
        if option in (3, 7):
            e = v
        else:
            nb = (8, 16, 32)[option & 3]
            tr = self.op(f"trunc i64 {v} to i{nb}")
            e = self.op(f"{'sext' if option & 4 else 'zext'} i{nb} {tr} to i64")
        return self.op(f"shl i64 {e}, {sh}") if sh else e


class Lowering(Fn):
    """Native lowering of the instructions lasrecomp's Lifter calls 'op': returns False for the ones left to the
    C fallback. Semantics follow lasrecomp's lifter.py exactly (the reference tests/difftest.py checks against)."""

    def native(self, w, pc):
        op0 = bits(w, 25, 4)
        try:
            if (op0 & 0b1110) == 0b1000:
                return self.dp_imm(w, pc)
            if (op0 & 0b0101) == 0b0100:
                return self.ldst(w, pc)
            if (op0 & 0b0111) == 0b0101:
                return self.dp_reg(w)
        except Unsupported:
            return False
        return False

    # ------------------------------------------------------------ data processing (imm)

    def dp_imm(self, w, pc):
        op, sf = bits(w, 23, 3), bits(w, 31, 1)
        rd, rn = bits(w, 0, 5), bits(w, 5, 5)
        t, size = ty(sf), 64 if sf else 32
        if op in (0, 1):
            imm = sext((bits(w, 5, 19) << 2) | bits(w, 29, 2), 21)
            val = (pc & ~0xFFF) + (imm << 12) if bits(w, 31, 1) else pc + imm
            self.setr(1, rd, cst(val, 64))
            return True
        if op == 2:
            opc, S, sh = bits(w, 30, 1), bits(w, 29, 1), bits(w, 22, 1)
            imm = cst(bits(w, 10, 12) << (12 if sh else 0), size)
            a = self.rd(sf, rn, sp=True)
            if S:
                self.setr(sf, rd, self.subs(t, a, imm) if opc else self.adds(t, a, imm))
            else:
                self.setr(
                    sf,
                    rd,
                    self.op(f"{'sub' if opc else 'add'} {t} {a}, {imm}"),
                    sp=True,
                )
            return True
        if op == 4:
            opc, N = bits(w, 29, 2), bits(w, 22, 1)
            if not sf and N:
                return False
            imm, _ = decode_bit_masks(N, bits(w, 10, 6), bits(w, 16, 6), size, True)
            a = self.rd(sf, rn)
            r = self.op(f"{('and', 'or', 'xor', 'and')[opc]} {t} {a}, {cst(imm, size)}")
            if opc == 3:
                self.logic_flags(t, r)
                self.setr(sf, rd, r)
            else:
                self.setr(sf, rd, r, sp=True)
            return True
        if op == 5:
            opc, hw = bits(w, 29, 2), bits(w, 21, 2)
            if not sf and hw > 1:
                return False
            imm = bits(w, 5, 16) << (hw * 16)
            if opc == 0:
                self.setr(sf, rd, cst(~imm, size))
            elif opc == 2:
                self.setr(sf, rd, cst(imm, size))
            elif opc == 3:
                v = self.op(f"and i64 {self.x(rd)}, {cst(~(0xFFFF << (hw * 16)), 64)}")
                v = self.op(f"or i64 {v}, {cst(imm, 64)}")
                self.setr(sf, rd, v if sf else self.op(f"trunc i64 {v} to i32"))
            else:
                return False
            return True
        if op == 6:
            opc, N = bits(w, 29, 2), bits(w, 22, 1)
            immr, imms = bits(w, 16, 6), bits(w, 10, 6)
            if N != sf or opc == 3:
                return False
            wmask, tmask = decode_bit_masks(N, imms, immr, size, False)
            src = self.rd(sf, rn)
            rot = self.ror(t, src, immr) if immr else src
            if opc == 2:  # UBFM
                self.setr(sf, rd, self.op(f"and {t} {rot}, {cst(wmask & tmask, size)}"))
            elif opc == 0:  # SBFM
                bit = self.op(f"and {t} {self.op(f'lshr {t} {src}, {imms}')}, 1")
                top = self.op(f"sub {t} 0, {bit}")
                lo = self.op(f"and {t} {top}, {cst(~tmask, size)}")
                hi = self.op(f"and {t} {rot}, {cst(wmask & tmask, size)}")
                self.setr(sf, rd, self.op(f"or {t} {lo}, {hi}"))
            else:  # BFM
                dst = self.rd(sf, rd)
                bot = self.op(
                    f"or {t} {self.op(f'and {t} {dst}, {cst(~wmask, size)}')}, "
                    f"{self.op(f'and {t} {rot}, {cst(wmask, size)}')}"
                )
                r = self.op(
                    f"or {t} {self.op(f'and {t} {dst}, {cst(~tmask, size)}')}, "
                    f"{self.op(f'and {t} {bot}, {cst(tmask, size)}')}"
                )
                self.setr(sf, rd, r)
            return True
        if op == 7:  # EXTR
            rm, lsb = bits(w, 16, 5), bits(w, 10, 6)
            if lsb == 0:
                self.setr(sf, rd, self.rd(sf, rm))
                return True
            if lsb >= size:
                return False
            lo = self.op(f"lshr {t} {self.rd(sf, rm)}, {lsb}")
            hi = self.op(f"shl {t} {self.rd(sf, rn)}, {size - lsb}")
            self.setr(sf, rd, self.op(f"or {t} {lo}, {hi}"))
            return True
        return False

    # ------------------------------------------------------------ loads / stores (integer)

    def ldst(self, w, pc):
        if (
            bits(w, 26, 1) or bits(w, 24, 6) == 0b001000
        ):  # FP/SIMD, exclusives: fallback
            return False
        if bits(w, 27, 3) == 0b011 and bits(w, 24, 2) == 0:  # literal
            opc, rt = bits(w, 30, 2), bits(w, 0, 5)
            addr = cst(pc + sext(bits(w, 5, 19), 19) * 4, 64)
            if opc == 0:
                self.setr(0, rt, self.ld("i32", addr))
            elif opc == 1:
                self.setr(1, rt, self.ld("i64", addr))
            elif opc == 2:
                self.setr(1, rt, self.op(f"sext i32 {self.ld('i32', addr)} to i64"))
            return True  # (opc 3: prfm)
        if bits(w, 27, 3) == 0b101:
            return self.ldst_pair(w)
        if bits(w, 27, 3) == 0b111:
            return self.ldst_reg(w)
        return False

    def ldst_pair(self, w):
        opc, mode, L = bits(w, 30, 2), bits(w, 23, 2), bits(w, 22, 1)
        imm7, rt2, rn, rt = (
            sext(bits(w, 15, 7), 7),
            bits(w, 10, 5),
            bits(w, 5, 5),
            bits(w, 0, 5),
        )
        if opc == 3:
            return False
        scale = 3 if opc == 2 else 2
        off = imm7 << scale
        base = self.x(rn, sp=True)
        post, wb = mode == 1, mode in (1, 3)
        ea = base if post else self.op(f"add i64 {base}, {off}")
        step = 8 if opc == 2 else 4
        ea2 = self.op(f"add i64 {ea}, {step}")
        if L:
            if opc == 2:
                a, b = self.ld("i64", ea), self.ld("i64", ea2)
            else:
                ext = "sext" if opc == 1 else "zext"
                a = self.op(f"{ext} i32 {self.ld('i32', ea)} to i64")
                b = self.op(f"{ext} i32 {self.ld('i32', ea2)} to i64")
        else:
            if opc == 2:
                va, vb = self.x(rt), self.x(rt2)
                self.st("i64", ea, va)
                self.st("i64", ea2, vb)
            else:
                va, vb = self.w(rt), self.w(rt2)
                self.st("i32", ea, va)
                self.st("i32", ea2, vb)
        if wb:
            self.setr(
                1, rn, ea if not post else self.op(f"add i64 {ea}, {off}"), sp=True
            )
        if L:
            self.setr(1, rt, a)
            self.setr(1, rt2, b)
        return True

    def ldst_reg(self, w):
        size, opc, rn, rt = bits(w, 30, 2), bits(w, 22, 2), bits(w, 5, 5), bits(w, 0, 5)
        if (
            bits(w, 24, 2) == 0 and bits(w, 21, 1) and bits(w, 10, 2) != 2
        ):  # LSE atomics, LDRAA / LDRAB: fallback
            return False  # (before the prfm test: their 64-bit acquire / B-key forms have size 3, opc >= 2)
        if opc >= 2 and size == 3:
            return True  # prfm (lasrecomp: no writeback either)
        if size == 2 and opc == 3:
            return False
        base = self.x(rn, sp=True)
        wb = None
        if bits(w, 24, 2) == 1:
            ea = self.op(f"add i64 {base}, {bits(w, 10, 12) << size}")
        else:
            kind = bits(w, 10, 2)
            if bits(w, 21, 1):
                if kind != 2:
                    return False
                rm, option, S = bits(w, 16, 5), bits(w, 13, 3), bits(w, 12, 1)
                if option not in (2, 3, 6, 7):
                    return False
                ea = self.op(
                    f"add i64 {base}, {self.extend(rm, option, size if S else 0)}"
                )
            else:
                imm9 = sext(bits(w, 12, 9), 9)
                if kind in (0, 2):
                    ea = self.op(f"add i64 {base}, {imm9}")
                elif kind == 1:
                    ea, wb = base, self.op(f"add i64 {base}, {imm9}")
                else:
                    ea = self.op(f"add i64 {base}, {imm9}")
                    wb = ea
        nb = 8 << size
        t = f"i{nb}"
        load = None
        if opc == 0:
            v = self.x(rt)
            self.st(t, ea, v if nb == 64 else self.op(f"trunc i64 {v} to {t}"))
        elif opc == 1:
            v = self.ld(t, ea)
            load = (1, v if nb == 64 else self.op(f"zext {t} {v} to i64"))
        else:
            v = self.ld(t, ea)
            v = self.op(f"sext {t} {v} to i64")
            load = (1, v) if opc == 2 else (0, self.op(f"trunc i64 {v} to i32"))
        if wb:  # (before the load's register write: a load into rn wins)
            self.setr(1, rn, wb, sp=True)
        if load:
            self.setr(load[0], rt, load[1])
        return True

    # ------------------------------------------------------------ data processing (reg)

    def dp_reg(self, w):
        sf = bits(w, 31, 1)
        rd, rn, rm = bits(w, 0, 5), bits(w, 5, 5), bits(w, 16, 5)
        t, size = ty(sf), 64 if sf else 32
        if not bits(w, 28, 1):
            if bits(w, 24, 4) == 0b1010:  # logical (shifted register)
                opc, sh, N, amt = (
                    bits(w, 29, 2),
                    bits(w, 22, 2),
                    bits(w, 21, 1),
                    bits(w, 10, 6),
                )
                if not sf and amt >= 32:
                    return False
                b = self.shift(sf, self.rd(sf, rm), sh, amt)
                if N:
                    b = self.op(f"xor {t} {b}, -1")
                a = self.rd(sf, rn)
                r = self.op(f"{('and', 'or', 'xor', 'and')[opc]} {t} {a}, {b}")
                if opc == 3:
                    self.logic_flags(t, r)
                self.setr(sf, rd, r)
                return True
            if bits(w, 24, 4) == 0b1011:  # add/sub (shifted / extended register)
                op, S = bits(w, 30, 1), bits(w, 29, 1)
                if bits(w, 21, 1) == 0:
                    sh, amt = bits(w, 22, 2), bits(w, 10, 6)
                    if sh == 3 or (not sf and amt >= 32):
                        return False
                    a = self.rd(sf, rn)
                    b = self.shift(sf, self.rd(sf, rm), sh, amt)
                    sp_ok = False
                else:
                    if bits(w, 22, 2):
                        return False
                    option, amt = bits(w, 13, 3), bits(w, 10, 3)
                    a = self.rd(sf, rn, sp=True)
                    b = self.extend(rm, option, amt)
                    if not sf:
                        b = self.op(f"trunc i64 {b} to i32")
                    sp_ok = not S
                if S:
                    self.setr(sf, rd, self.subs(t, a, b) if op else self.adds(t, a, b))
                else:
                    self.setr(
                        sf,
                        rd,
                        self.op(f"{'sub' if op else 'add'} {t} {a}, {b}"),
                        sp=sp_ok,
                    )
                return True
            return False
        if bits(w, 24, 4) == 0b1011:  # 3-source
            op54, op31, o0, ra = (
                bits(w, 29, 2),
                bits(w, 21, 3),
                bits(w, 15, 1),
                bits(w, 10, 5),
            )
            if op54:
                return False
            arith = "sub" if o0 else "add"
            if op31 == 0:
                p = self.op(f"mul {t} {self.rd(sf, rn)}, {self.rd(sf, rm)}")
                self.setr(sf, rd, self.op(f"{arith} {t} {self.rd(sf, ra)}, {p}"))
            elif op31 in (1, 5):
                ext = "sext" if op31 == 1 else "zext"
                a = self.op(f"{ext} i32 {self.w(rn)} to i64")
                b = self.op(f"{ext} i32 {self.w(rm)} to i64")
                self.setr(
                    1,
                    rd,
                    self.op(
                        f"{arith} i64 {self.x(ra)}, {self.op(f'mul i64 {a}, {b}')}"
                    ),
                )
            elif op31 in (2, 6):
                ext = "sext" if op31 == 2 else "zext"
                a = self.op(f"{ext} i64 {self.x(rn)} to i128")
                b = self.op(f"{ext} i64 {self.x(rm)} to i128")
                hi = self.op(f"lshr i128 {self.op(f'mul i128 {a}, {b}')}, 64")
                self.setr(1, rd, self.op(f"trunc i128 {hi} to i64"))
            else:
                return False
            return True
        op2 = bits(w, 21, 4)
        if op2 == 0:  # add/sub with carry
            op, S = bits(w, 30, 1), bits(w, 29, 1)
            a, b = self.rd(sf, rn), self.rd(sf, rm)
            if op:
                b = self.op(f"xor {t} {b}, -1")
            self.setr(sf, rd, self.adc(t, a, b, S))
            return True
        if op2 == 2:  # conditional compare
            op, imm_form, cc, nzcv = (
                bits(w, 30, 1),
                bits(w, 11, 1),
                bits(w, 12, 4),
                bits(w, 0, 4),
            )
            c = self.cond(cc)
            a = self.rd(sf, rn)
            b = str(rm) if imm_form else self.rd(sf, rm)
            yes, no, join = self.block("ccy"), self.block("ccn"), self.block("ccj")
            self.end(f"br i1 {c}, label %{yes}, label %{no}")
            self.start(yes)
            if op:
                self.subs(t, a, b)
            else:
                self.adds(t, a, b)
            self.end(f"br label %{join}")
            self.start(no)
            self.setflags(
                *("true" if nzcv >> (3 - i) & 1 else "false" for i in range(4))
            )
            self.end(f"br label %{join}")
            self.start(join)
            return True
        if op2 == 4:  # conditional select
            op, o2, cc = bits(w, 30, 1), bits(w, 10, 2), bits(w, 12, 4)
            if (op, o2) not in ((0, 0), (0, 1), (1, 0), (1, 1)):
                return False
            c = self.cond(cc)
            a, b = self.rd(sf, rn), self.rd(sf, rm)
            alt = {(0, 0): b, (0, 1): None, (1, 0): None, (1, 1): None}[(op, o2)]
            if (op, o2) == (0, 1):
                alt = self.op(f"add {t} {b}, 1")
            elif (op, o2) == (1, 0):
                alt = self.op(f"xor {t} {b}, -1")
            elif (op, o2) == (1, 1):
                alt = self.op(f"sub {t} 0, {b}")
            self.setr(sf, rd, self.op(f"select i1 {c}, {t} {a}, {t} {alt}"))
            return True
        if op2 == 6:
            opcode = bits(w, 10, 6)
            if bits(w, 30, 1):  # 1-source
                if bits(w, 16, 5):
                    return False
                a = self.rd(sf, rn)
                if opcode == 0:
                    r = self.op(
                        f"call {t} {self.intr(f'llvm.bitreverse.{t}', f'{t} @({t})')}({t} {a})"
                    )
                elif opcode == 1:  # rev16
                    m = cst(0x00FF00FF00FF00FF, size)
                    lo = self.op(f"shl {t} {self.op(f'and {t} {a}, {m}')}, 8")
                    hi = self.op(f"and {t} {self.op(f'lshr {t} {a}, 8')}, {m}")
                    r = self.op(f"or {t} {lo}, {hi}")
                elif opcode == 2:  # rev32 (sf=0: rev)
                    bs = self.op(
                        f"call {t} {self.intr(f'llvm.bswap.{t}', f'{t} @({t})')}({t} {a})"
                    )
                    r = self.ror(t, bs, 32) if sf else bs
                elif opcode == 3 and sf:
                    r = self.op(
                        f"call i64 {self.intr('llvm.bswap.i64', 'i64 @(i64)')}(i64 {a})"
                    )
                elif opcode == 4:
                    r = self.op(
                        f"call {t} {self.intr(f'llvm.ctlz.{t}', f'{t} @({t}, i1)')}({t} {a}, i1 false)"
                    )
                elif opcode == 5:
                    s = self.op(f"xor {t} {a}, {self.op(f'ashr {t} {a}, 1')}")
                    z = self.op(
                        f"call {t} {self.intr(f'llvm.ctlz.{t}', f'{t} @({t}, i1)')}({t} {s}, i1 false)"
                    )
                    r = self.op(f"sub {t} {z}, 1")
                else:
                    return False
                self.setr(sf, rd, r)
                return True
            a, b = self.rd(sf, rn), self.rd(sf, rm)
            if opcode == 2 or opcode == 3:
                zero = self.op(f"icmp eq {t} {b}, 0")
                if opcode == 2:
                    d = self.op(f"select i1 {zero}, {t} 1, {t} {b}")
                    q = self.op(f"udiv {t} {a}, {d}")
                    r = self.op(f"select i1 {zero}, {t} 0, {t} {q}")
                else:
                    mn = cst(1 << (size - 1), size)
                    ovf = self.op(
                        f"and i1 {self.op(f'icmp eq {t} {a}, {mn}')}, {self.op(f'icmp eq {t} {b}, -1')}"
                    )
                    bad = self.op(f"or i1 {zero}, {ovf}")
                    d = self.op(f"select i1 {bad}, {t} 1, {t} {b}")
                    q = self.op(f"sdiv {t} {a}, {d}")
                    q = self.op(f"select i1 {ovf}, {t} {a}, {t} {q}")
                    r = self.op(f"select i1 {zero}, {t} 0, {t} {q}")
            elif 8 <= opcode <= 11:
                amt = self.op(f"and {t} {b}, {size - 1}")
                if opcode == 11:
                    r = self.ror(t, a, amt)
                else:
                    r = self.op(f"{('shl', 'lshr', 'ashr')[opcode - 8]} {t} {a}, {amt}")
            else:
                return False  # (CRC32 and the rest)
            self.setr(sf, rd, r)
            return True
        return False


def branch_cond(f, w):
    """The i1 condition of a B.cond / CBZ / CBNZ / TBZ / TBNZ."""
    if bits(w, 25, 7) == 0b0101010:
        return f.cond(bits(w, 0, 4))
    if bits(w, 25, 6) == 0b011010:
        sf, nz, rt = bits(w, 31, 1), bits(w, 24, 1), bits(w, 0, 5)
        return f.op(f"icmp {'ne' if nz else 'eq'} {ty(sf)} {f.rd(sf, rt)}, 0")
    if bits(w, 25, 6) == 0b011011:
        b = (bits(w, 31, 1) << 5) | bits(w, 19, 5)
        nz, rt = bits(w, 24, 1), bits(w, 0, 5)
        bit = f.op(f"and i64 {f.op(f'lshr i64 {f.x(rt)}, {b}')}, 1")
        return f.op(f"icmp {'ne' if nz else 'eq'} i64 {bit}, 0")
    raise Unsupported(f"bcond {w:08x}")


def insn_class(w):
    """A coarse name for an instruction's encoding group (stats: what the fallback still handles)."""
    op0 = bits(w, 25, 4)
    if (op0 & 0b0101) == 0b0100:
        if bits(w, 26, 1):
            if bits(w, 31, 1) == 0 and bits(w, 24, 6) in (0b001100, 0b001101):
                return "simd_ldst_struct"
            return "fp_ldst"
        if bits(w, 24, 6) == 0b001000:
            return "exclusive"
        if bits(w, 27, 3) == 0b111 and bits(w, 21, 1) and bits(w, 10, 2) == 0:
            return "atomic"
        return "ldst_other"
    if (op0 & 0b0111) == 0b0111:
        if (w & 0x5F200000) == 0x1E200000:
            return "fp_scalar"
        if bits(w, 28, 1):
            return "simd_scalar"
        return "simd_vector"
    if (op0 & 0b1110) == 0b1010:
        return "system"
    if (op0 & 0b0111) == 0b0101:
        return "crc" if 16 <= bits(w, 10, 6) <= 23 else "dp_reg_other"
    return "other"


def fname(a):
    return f"f_{a:x}"


class Stats:
    def __init__(self):
        self.native = 0
        self.fallback = 0
        self.by_class = {}
        self.fast_calls = (
            0  # direct calls / tail calls to a fast function (no Cpu sync)
        )
        self.generic_calls = 0  # direct calls / tail calls through f_<addr>


def gname(a):
    return f"g_{a:x}"


def trampoline_name(module):
    return f"nx_fast_enter_{module}"


def fast_trampoline(module):
    """The module's one way from the Cpu* ABI into a fast function: Cpu in, g(...) through a pointer, x0/x1 back
    to Cpu. (Everything else stays as it was: the callee restores x19-x30/sp, also in Cpu; x2-x18 and NZCV are dead
    after a call.) Each f_<addr> of a fast function is `lea g_<addr>; jmp` to it."""
    f = Fn({})
    head = [
        f"define void @{trampoline_name(module)}(ptr noalias %c, ptr %g) #0 {{",
        "entry:",
    ]
    args = ", ".join(
        f"i64 {f.cpu_ld(OFF_SP if r == 31 else 8 * r)}" for r in FAST_PARAMS
    )
    res = f.op(f"call {FAST_CC} {FAST_RET} %g(ptr %c, {args})")
    for i in range(2):
        f.cpu_st(8 * i, f.op(f"extractvalue {FAST_RET} {res}, {i}"))
    for r in (
        31,
        29,
        30,
    ):  # (preserved by the callee, but its callees' syncs may have left other values in Cpu)
        f.cpu_st(
            OFF_SP if r == 31 else 8 * r,
            args.split(", ")[FAST_PARAMS.index(r)].split()[1],
        )
    f.end("ret void")
    return head + f.body + ["}"]


def fast_stub(entry, module, decls):
    t = trampoline_name(module)
    decls.setdefault(t, f"declare void @{t}(ptr, ptr)")
    return [
        f"define void @{fname(entry)}(ptr noalias %c) #0 {{",
        "entry:",
        f"  tail call void @{t}(ptr %c, ptr @{gname(entry)})",
        "  ret void",
        "}",
    ]


SPIN_LOOP_MAX = 64  # (guest instructions: spin-waits are a handful)


def spin_loop_pcs(m, entry, end):
    """The instructions of call-free loops: a backward branch whose range [target, branch] has only plain
    instructions and conditional/direct branches in it. Their guest loads must stay loads: another guest thread
    writes that memory (a spinlock's `ldr w8, [x]; cmp w8, #1; b.eq`), but to LLVM a plain load in a loop with no
    store or call is invariant - it hoists it, and the loop becomes `jmp .` (BotW hung at boot in a job queue's
    spinlock). A loop with a call re-reads memory anyway."""
    kinds = {a: m.lift(a) for a in range(entry, end, 4)}
    out = set()
    for a, ins in kinds.items():
        t = getattr(ins, "target", None)
        if (
            ins.kind not in ("b", "bcond")
            or t is None
            or not entry <= t <= a
            or (a - t) // 4 >= SPIN_LOOP_MAX
        ):
            continue
        body = range(t, a + 4, 4)
        if all(kinds[x].kind in ("op", "b", "bcond") for x in body):
            out.update(body)
    return frozenset(out)


def emit_function(m, entry, end, labels, tables, thunks, decls, stats, fast=None):
    """IR lines for one function of lasrecomp gen.Module m (labels/tables from m.scan). decls: the chunk's
    declarations (name -> line), extended with what this function calls. fast: {address: parameter registers} of
    the module's fast-ABI functions (pipeline/abi.py), or None (P2 off). A fast function is emitted as g_<addr>
    plus its f_<addr> stub."""
    fast = fast or {}
    f = Lowering(decls)
    is_fast = entry in fast
    # Only an unresolved computed branch ('all') makes every instruction a possible target. (lasrecomp also does
    # this for resolved tables, as a guard against missed cases; here a missed case leaves through rt_dispatch,
    # the runtime records it in missing_entries.txt and the next build adds it as an extra entry point. Every
    # instruction a block, all reachable from one dispatch, costs LLVM superlinear time.)
    all_labels = any(t == "all" for t in tables.values())
    assert not (is_fast and all_labels)
    if all_labels:
        labels = set(range(entry, end, 4))
    allocas = [f"  %r{r} = alloca i64" for r in range(31)] + ["  %rsp = alloca i64"]
    allocas += [f"  %f{x} = alloca i1" for x in "nzcv"]
    if is_fast:
        f.params = fast[entry]
        sig = ", ".join(["ptr noalias %c"] + [f"i64 %a{r}" for r in FAST_PARAMS])
        head = [
            f"define {FAST_CC} {FAST_RET} @{gname(entry)}({sig}) #0 {{",
            "entry:",
        ] + allocas
        f.e(LOADX)
        for r in f.params:  # (dirty: Cpu does not hold them, a sync must store them)
            f.e(f"store i64 %a{r}, ptr {f.slot(r)}")
            f.used.add(r)
            f.dirty.add(r)
        f.unchanged = set(f.params)
    else:
        head = [
            f"define void @{fname(entry)}(ptr noalias %c) #0 {{",
            "entry:",
        ] + allocas
        f.load_state()
    f.end(f"br label %L_{entry:x}")
    dispatch_in = []  # (value, block) into L_dispatch

    def fast_args(t):
        ps = fast[t]
        return ", ".join(
            f"i64 {f.x(r, sp=True)}" if r in ps else "i64 undef" for r in FAST_PARAMS
        )

    def declare_fast(t):
        f.declare(gname(t), f"declare {FAST_CC} {FAST_RET} @{gname(t)}({FAST_DECL})")

    def fast_return(x0, x1):
        r = f.op(f"insertvalue {FAST_RET} undef, i64 {x0}, 0")
        r = f.op(f"insertvalue {FAST_RET} {r}, i64 {x1}, 1")
        f.end(f"ret {FAST_RET} {r}")

    def ret_from_cpu():
        """(fast function) a generic tail call has run: its results are in Cpu, so are x19-x30/sp."""
        fast_return(f.cpu_ld(0), f.cpu_ld(8))

    def tail(sym):
        f.declare(sym, f"declare void @{sym}(ptr)")
        f.store_state()
        if is_fast:  # (not a host tail call: a fast function returns {x0, x1})
            f.e(f"call void @{sym}(ptr %c)")
            ret_from_cpu()
            return
        f.e(f"musttail call void @{sym}(ptr %c)")
        f.end("ret void")

    def tail_dispatch(pc_val):
        f.cpu_st(OFF_PC, pc_val)
        tail("rt_dispatch")

    def jump(t):
        """Branch to guest address t from the current block (ends it)."""
        if entry <= t < end:
            f.end(f"br label %L_{t:x}")
        elif m.in_text(t):
            if is_fast and t in fast:
                stats.fast_calls += 1
                declare_fast(t)
                f.e(RETSAVE)
                r = f.op(
                    f"musttail call {FAST_CC} {FAST_RET} @{gname(t)}(ptr %c, {fast_args(t)})"
                )
                f.end(f"ret {FAST_RET} {r}")
            else:
                stats.generic_calls += 1
                tail(fname(t))
        else:
            tail_dispatch(cst(t, 64))

    def call_c(code, noreturn=False):
        regs, flags, _full = fallback_sync(code)
        name = thunks.get(code)
        f.declare(name, f"declare void @{name}(ptr)")
        if noreturn:
            regs, flags = ALL_REGS, True
        f.store_state(regs, flags, noreturn=noreturn)
        f.e(f"call void @{name}(ptr %c)")
        if noreturn:
            f.end("unreachable")
            return
        f.load_state(regs, flags)

    def call_guest(t):
        if t in fast:
            stats.fast_calls += 1
            declare_fast(t)
            f.e(SAVEC)
            res = f.op(f"call {FAST_CC} {FAST_RET} @{gname(t)}(ptr %c, {fast_args(t)})")
            f.setr(1, 0, f.op(f"extractvalue {FAST_RET} {res}, 0"))
            f.setr(1, 1, f.op(f"extractvalue {FAST_RET} {res}, 1"))
            for r in range(
                2, 19
            ):  # (dead after a call: abi.py checked nothing reads them before writing)
                f.e(f"store i64 undef, ptr {f.slot(r)}")
            for x in "nzcv":
                f.e(f"store i1 undef, ptr %f{x}")
            if (
                not is_fast
            ):  # (Cpu* function: Cpu must hold its sp/x29/x30 again at its next sync)
                f.dirty.update((29, 30, 31))
            return
        stats.generic_calls += 1
        sym = fname(t)
        f.declare(sym, f"declare void @{sym}(ptr)")
        f.store_state()
        f.e(f"call void @{sym}(ptr %c)")
        f.load_state()

    last = None
    f.volatile_pcs = spin_loop_pcs(m, entry, end)
    for a in range(entry, end, 4):
        f.pc = a
        ins = m.lift(a)
        if a in labels:
            f.start(f"L_{a:x}")
        k = ins.kind
        w = m.word(a)
        if k == "op":
            if f.native(w, a):
                stats.native += 1
            else:
                stats.fallback += 1
                cls = insn_class(w)
                stats.by_class[cls] = stats.by_class.get(cls, 0) + 1
                call_c(ins.code)
        elif k == "trap":
            call_c(ins.code, noreturn=True)
        elif k == "b":
            jump(ins.target)
        elif k == "bcond":
            c = branch_cond(f, w)
            t = ins.target
            yes, no = (f"L_{t:x}" if entry <= t < end else f.block("x")), f.block("n")
            f.end(f"br i1 {c}, label %{yes}, label %{no}")
            if not entry <= t < end:
                f.start(yes)
                jump(t)
            f.start(no)
        elif k == "bl":
            t = ins.target
            f.setr(1, 30, cst(a + 4, 64))
            if m.in_text(t):
                call_guest(t)
            else:
                f.store_state()
                f.cpu_st(OFF_PC, cst(t, 64))
                f.declare("rt_dispatch", "declare void @rt_dispatch(ptr)")
                f.e("call void @rt_dispatch(ptr %c)")
                f.load_state()
        elif k == "blr":
            tv = f.x(bits(w, 5, 5))
            f.setr(1, 30, cst(a + 4, 64))
            f.store_state()
            f.cpu_st(OFF_PC, tv)
            f.declare("rt_dispatch", "declare void @rt_dispatch(ptr)")
            f.e("call void @rt_dispatch(ptr %c)")
            f.load_state()
        elif k == "br":
            tv = f.x(bits(w, 5, 5))
            jt = tables.get(a)
            if jt == "all":
                dispatch_in.append((tv, f.cur))
                f.end("br label %L_dispatch")
            elif jt:
                miss = f.block("jtmiss")
                cases = " ".join(
                    f"i64 {cst(t, 64)}, label %L_{t:x}" for t in sorted(set(jt))
                )
                f.end(f"switch i64 {tv}, label %{miss} [ {cases} ]")
                f.start(miss)
                tail_dispatch(tv)
            elif (
                bits(w, 5, 5) == 30
            ):  # BR X30 that no table resolves: a return (Fire Emblem Fortune's Weave's hand-written
                # call thunk, main 0x263bf0: through the dispatch it went to the middle of its caller; clang's own
                # `adr x30 ; ... ; br x30` tables resolve above)
                if is_fast:
                    f.e(RETSAVE)
                    fast_return(f.x(0), f.x(1))
                else:
                    f.store_state()
                    f.end("ret void")
            else:
                tail_dispatch(tv)
        elif k == "ret":
            if is_fast:
                f.e(RETSAVE)
                fast_return(f.x(0), f.x(1))
            else:
                f.store_state()
                f.end("ret void")
        else:
            raise Unsupported(f"kind {k} at {a:#x}")
        last = k
    if last not in ("b", "br", "ret", "trap"):
        if end < m.hi:
            jump(end)
        else:
            call_c(f"rt_udf(c, {hx(end)});", noreturn=True)
    if all_labels:
        if not f.term:
            f.end("unreachable")
        f.body.append("L_dispatch:")
        f.term = False
        if dispatch_in:
            phi = ", ".join(f"[ {v}, %{b} ]" for v, b in dispatch_in)
            f.e(f"%dpc = phi i64 {phi}")
            cases = " ".join(
                f"i64 {cst(t, 64)}, label %L_{t:x}" for t in range(entry, end, 4)
            )
            f.end(f"switch i64 %dpc, label %L_nodispatch [ {cases} ]")
            f.body.append("L_nodispatch:")
            f.term = False
            tail_dispatch("%dpc")
        else:
            f.end("unreachable")
    if not f.term:
        f.end("unreachable")
    out = head + f.finalize() + ["}"]
    if is_fast:  # (stub first: runtime64's host pc -> guest function lookup takes the nearest f_ below the pc)
        out = fast_stub(entry, m.name, decls) + [""] + out
    return out
