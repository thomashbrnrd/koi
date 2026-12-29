"""P2 ABI recovery: which guest functions provably follow AAPCS64, so a64ir.py can give them a register ABI.

Every function still has the Cpu* entry `void f_<addr>(Cpu *c)` (indirect calls, the runtime, C functions). A
function that qualifies here also gets a fast version

    {i64 x0, i64 x1} <FAST_CC> g_<addr>(ptr %c, i64 x0, .., i64 x8, i64 sp, i64 x29, i64 x30)

and direct calls (bl, and tail calls b) between IR functions go to it with no Cpu sync. The contract (a64ir.py
emits it, this module proves the guest code keeps it):

- Arguments: x0-x8, sp, x29, x30 in host registers; a caller passes undef for the ones the callee never reads.
  Callee-saved x19-x28 stay in the Cpu struct: at every call boundary Cpu.x19..x28 hold the current guest values
  (a caller stores the ones it changed before the call; a callee that wrote Cpu.x19..x28 at its own sync points
  stores the restored values back before it returns). sp, x29, x30 in Cpu mean nothing at a fast boundary: the
  code that enters fast code from the Cpu* ABI (the module's trampoline behind every f_<addr> stub, or a Cpu*
  function calling g_<addr> directly) puts them back itself. V registers live in Cpu everywhere for now (P1.5).
- Results: x0 and x1. x2-x18 and NZCV are dead after the call (AAPCS64 caller-saved), x19-x30 and sp are what
  they were before it (the callee restores them; proved below).

A function F qualifies when (all on its guest code; summaries of its direct callees are used at call sites):
1. Preservation: on every path to `ret` (and to a tail call, combined with the callee's summary) sp equals the
   entry sp and x19-x30 hold their entry values. Proved by a forward symbolic pass: values are E(r) (entry value of
   r), SP+k, or unknown; stores at known stack offsets record which E(r) a slot holds, loads give it back.
2. Inputs: nothing it reads before writing is outside x0-x8, x19-x30, sp (x9-x18 and NZCV are not passed).
   Backward liveness with the callee summaries (what a direct callee reads is read at the call).
3. No computed branch to "any instruction" ('all' tables).
4. No reads of x2-x18 or NZCV after any call, in F or at a direct call site of F anywhere (they are garbage under
   the fast ABI, so the caller must not depend on them).

Assumptions (stated in docs/ARCHITECTURE.md P2): an indirect call, a call or tail call out of the module (PLT),
a jump-table miss and an HLE'd function all follow AAPCS64; stores through pointers that are not a known stack
offset never hit a callee-saved save slot (only buggy code overwrites its own frame's register save area); a
caller of an indirectly-called function does not read caller-saved registers after the call.
"""

import re

from lifter import bits

SP, FLAGS = 31, 32
M = lambda *rs: sum(1 << r for r in rs)
XR = lambda lo, hi: sum(1 << r for r in range(lo, hi + 1))
CREGS = XR(19, 28)  # callee-saved, Cpu-canonical under the fast ABI
KEEP = XR(19, 30) | M(SP)  # what a qualifying function returns unchanged
PARAM_REGS = tuple(range(9)) + (SP, 29, 30)  # the fast signature, in order
PARAM_SET = M(*PARAM_REGS)
FORBID = XR(9, 18) | M(FLAGS)  # may not be read before written (not passed)
GARB = XR(2, 18) | M(FLAGS)  # dead after a call
CALL_KILL = XR(0, 18) | M(FLAGS, 30)
ARG_USES = XR(0, 8) | XR(19, 30) | M(SP)  # what an AAPCS64 callee may read
STRICT_USES = XR(19, 30) | M(
    SP
)  # ... and what it reads for sure: arguments only if the caller set them
RET_USES = M(0, 1)
SVC_REGS = XR(0, 7)
ALL = (1 << 33) - 1

RE_XREF = re.compile(r"c->x\[(\d+)\](\s*(?:[-+|&^*/]|<<|>>)?=(?!=))?")
RE_SPREF = re.compile(r"c->sp(\s*(?:[-+|&^*/]|<<|>>)?=(?!=))?")
RE_FL_R = re.compile(r"COND_|\b(?:adc|sbc|adcs|sbcs)(?:32|64)\(|c->nzcv(?!\s*=[^=])")
RE_FL_W = re.compile(r"c->nzcv\s*=[^=]|\b(?:adds|subs|adcs|sbcs|logic)(?:32|64)\(")


def c_use_def(code):
    """(use, def) masks of a fallback instruction's C text."""
    use = dfn = 0
    for m in RE_XREF.finditer(code):
        r = 1 << int(m.group(1))
        op = m.group(2)
        if op is None:
            use |= r
        elif op.strip() == "=":
            dfn |= r
        else:
            use |= r
            dfn |= r
    for m in RE_SPREF.finditer(code):
        op = m.group(1)
        if op is None:
            use |= 1 << SP
        elif op.strip() == "=":
            dfn |= 1 << SP
        else:
            use |= 1 << SP
            dfn |= 1 << SP
    if "rt_svc" in code:
        use |= SVC_REGS
        dfn |= SVC_REGS
    if RE_FL_R.search(code):
        use |= 1 << FLAGS
    if RE_FL_W.search(code):
        dfn |= 1 << FLAGS
    return use, dfn


class _Rec:
    """Records the registers a native lowering reads and writes (a64ir.Lowering with the IR text discarded)."""


def native_use_def(lowering_cls, w, pc):
    f = lowering_cls({})
    if not f.native(w, pc):
        return None
    use = sum(1 << r for r in f.used)
    dfn = sum(1 << r for r in f.dirty)
    if f.f_used:
        use |= 1 << FLAGS
    if f.f_dirty:
        dfn |= 1 << FLAGS
    return use, dfn


# ---------------------------------------------------------------- symbolic transfer (preservation)

SBASE = 1 << 40  # SP+k is encoded as SBASE + k; E(r) as r; unknown as None


def sem_of(w):
    """Precise transfer for the instructions that move callee-saved values and the stack pointer, else None.
    ('add', rd, rn, delta) rd = rn + delta (64-bit, 31 = sp) | ('mov', rd, rm) |
    ('pair', L, size, rt, rt2, rn, off, wb, post, gpr64) | ('one', L, size, rt, rn, off, wb, post, gpr64)"""
    if (w & 0x1F000000) == 0x11000000:  # add/sub immediate
        sf, op, S = w >> 31, (w >> 30) & 1, (w >> 29) & 1
        if sf and not S:
            imm = ((w >> 10) & 0xFFF) << (12 if (w >> 22) & 1 else 0)
            return ("add", w & 31, (w >> 5) & 31, -imm if op else imm)
        return None
    if (w & 0xFFE0FFE0) == 0xAA0003E0:  # orr xd, xzr, xm (mov)
        rd, rm = w & 31, (w >> 16) & 31
        return ("mov", rd, rm) if rd != 31 else None
    if (w >> 25) & 1:
        return None  # (not a load or store)
    if ((w >> 27) & 7) == 0b101:  # load/store pair
        opc, V, mode, L = w >> 30, (w >> 26) & 1, (w >> 23) & 3, (w >> 22) & 1
        if V:
            size = 4 << opc
            if opc == 3:
                return None
        else:
            if opc == 3 or (opc == 1 and not L):
                return None
            size = 8 if opc == 2 else 4
        scale = size if V else (8 if opc == 2 else 4)
        imm7 = (w >> 15) & 0x7F
        imm7 -= 128 if imm7 & 64 else 0
        return (
            "pair",
            L,
            size,
            w & 31,
            (w >> 10) & 31,
            (w >> 5) & 31,
            imm7 * scale,
            mode in (1, 3),
            mode == 1,
            not V and opc == 2,
        )
    if ((w >> 27) & 7) == 0b111:  # load/store register
        size, V, opc = w >> 30, (w >> 26) & 1, (w >> 22) & 3
        rt, rn = w & 31, (w >> 5) & 31
        nb = 1 << size
        if V and opc >= 2:
            if size:
                return None
            nb = 16
        L = opc != 0 if not V else opc & 1
        if not V and opc >= 2 and size == 3:
            return None  # prfm
        gpr64 = not V and size == 3 and opc < 2
        if (w >> 24) & 3 == 1:  # unsigned offset
            return ("one", L, nb, rt, rn, ((w >> 10) & 0xFFF) * nb, False, False, gpr64)
        if (w >> 24) & 3 == 0 and not (w >> 21) & 1:
            kind = (w >> 10) & 3
            imm9 = (w >> 12) & 0x1FF
            imm9 -= 512 if imm9 & 256 else 0
            return ("one", L, nb, rt, rn, imm9, kind in (1, 3), kind == 1, gpr64)
        return None
    return None


class Analysis:
    """Summaries of every function of a module and the set that qualifies for the fast ABI."""

    def __init__(self, m, entries, candidates, hle, lowering_cls, forced_generic=()):
        self.m = m
        self.entries = entries  # addr -> (end, labels, tables)
        self.hle = set(hle)
        self.cand = set(candidates) - set(forced_generic)
        self.low = lowering_cls
        self.ud_cache = {}
        self.sem_cache = {}
        self.fns = {}
        self.livein = {}
        self.strict = {}
        self.pres = {}
        self.callers = {}  # callee -> set of functions that call or tail-call it
        self.bad_after = (
            set()
        )  # functions with a read of a garbage register after one of their calls
        self.bad_callee = set()  # functions some caller reads garbage after
        self.reasons = {}

    # ------------------------------------------------------------ per instruction

    def use_def(self, a):
        w = self.m.word(a)
        r = self.ud_cache.get(w)
        if r is None:
            ins = self.m.lift(a)
            r = native_use_def(self.low, w, a)
            if r is None:
                r = c_use_def(ins.code)
            self.ud_cache[w] = r
        return r

    def sem(self, w):
        r = self.sem_cache.get(w, 0)
        if r == 0:
            r = self.sem_cache[w] = sem_of(w)
        return r

    # ------------------------------------------------------------ CFG

    def build(self, F):
        """Blocks of F: (start, stop, kind of the last instruction, call, exits, successor indices). A call (bl/blr)
        ends its block, so the dataflow meets it at a block boundary: call is None, ('bl', target) or ('blr', rn).
        exits: ('ret',), ('tail', t) (b to another function, or falling off the end), ('out',) (out of the module or
        through an unresolved br), ('miss',) (a jump table's default), ('trap',)."""
        m = self.m
        end, labels, tables = self.entries[F]
        if any(t == "all" for t in tables.values()):
            return None
        leaders = set(labels) | {F}
        kinds = {}
        for a in range(F, end, 4):
            k = m.lift(a).kind
            if k != "op":
                kinds[a] = k
                if a + 4 < end:
                    leaders.add(a + 4)
        order = sorted(x for x in leaders if F <= x < end)
        index = {s: i for i, s in enumerate(order)}
        off_end = ("tail", end) if end < m.hi else ("trap",)
        blocks = []
        for i, s in enumerate(order):
            stop = order[i + 1] if i + 1 < len(order) else end
            last = stop - 4
            k = kinds.get(last)
            ins = m.lift(last) if k else None
            succ, exits, call = [], [], None

            def go(t, exits=exits, succ=succ):
                if F <= t < end:
                    succ.append(index[t])
                else:
                    exits.append(("tail", t) if m.in_text(t) else ("out",))

            def fall(stop=stop, exits=exits, succ=succ):
                if stop < end:
                    succ.append(index[stop])
                else:
                    exits.append(off_end)

            if k is None or k == "op":
                fall()
            elif k == "b":
                go(ins.target)
            elif k == "bcond":
                go(ins.target)
                fall()
            elif k in ("bl", "blr"):
                call = (
                    ("bl", ins.target)
                    if k == "bl"
                    else ("blr", bits(m.word(last), 5, 5))
                )
                if stop < end:
                    succ.append(index[stop])
                else:  # (a call to a noreturn function, last in F: what follows is another function. If it
                    exits.append(
                        ("trap",)
                    )  # really is F's continuation it fails preservation on its own, so
                    # F's fall-through into it takes the exact generic path in a64ir.)
            elif k == "br":
                jt = tables.get(last)
                if jt:
                    succ += [index[t] for t in sorted(set(jt))]
                    exits.append(("miss",))
                else:
                    exits.append(("out",))
            elif k == "ret":
                exits.append(("ret",))
            else:
                exits.append(("trap",))
            blocks.append((s, stop, k, call, exits, succ))
        return blocks

    # ------------------------------------------------------------ liveness (backward)

    def callee_livein(self, t, strict=False):
        if t is None or not self.m.in_text(t) or t in self.hle or t not in self.entries:
            return STRICT_USES if strict else ARG_USES
        return (self.strict if strict else self.livein).get(t, 0)

    def exit_uses(self, e, strict=False):
        kind = e[0]
        if kind == "ret":
            return RET_USES
        if kind == "tail":
            return self.callee_livein(e[1], strict)
        if kind in ("out", "miss"):
            return STRICT_USES if strict else ARG_USES
        return 0  # trap

    def liveness(self, F, fn, strict=False):
        """(livein of F, {call address: live after the call}). strict: a register counts as read only where some
        instruction really reads it (an AAPCS64 callee reads an argument register only if the caller wrote it) - the
        garbage check; the default over-approximates (what must be passed)."""
        blocks, gk = fn["blocks"], fn["sgk" if strict else "gk"]
        n = len(blocks)
        live_in = [0] * n
        changed = True
        after_calls = {}
        while changed:
            changed = False
            for i in range(n - 1, -1, -1):
                _s, stop, _k, call, exits, succ = blocks[i]
                out = 0
                for j in succ:
                    out |= live_in[j]
                for e in exits:
                    out |= self.exit_uses(e, strict)
                if call:
                    after_calls[stop - 4] = out
                    if call[0] == "bl":
                        out = (
                            (out & ~CALL_KILL) | self.callee_livein(call[1], strict)
                        ) & ~(1 << 30)
                    else:
                        out = (
                            (out & ~CALL_KILL) | (STRICT_USES if strict else ARG_USES)
                        ) & ~(1 << 30) | (1 << call[1])
                gen, kill = gk[i]
                v = (out & ~kill) | gen
                if v != live_in[i]:
                    live_in[i] = v
                    changed = True
        return live_in[0], after_calls

    def strict_use_def(self, a):
        """use_def, except that the data registers of a plain store do not count as read: a variadic function
        spills x0-x7 into its va_list save area whether or not they hold arguments."""
        u, d = self.use_def(a)
        s = self.sem(self.m.word(a))
        if (
            s
            and s[0] in ("pair", "one")
            and not s[1]
            and not (self.m.word(a) >> 26) & 1
        ):
            data = (1 << s[3]) | ((1 << s[4]) if s[0] == "pair" else 0)
            base = 1 << s[5] if s[0] == "pair" else 1 << s[4]
            u &= ~(data & ~base)
        return u, d

    def block_gen_kill(self, blocks, strict=False):
        """Per block, the (gen, kill) of its instructions other than a final call (whose effect depends on the
        callee) - a bcond's / br's register reads included."""
        ud = self.strict_use_def if strict else self.use_def
        out = []
        for s, stop, k, call, exits, succ in blocks:
            gen = kill = 0
            last = stop - 4
            hi = last if call else stop
            for a in range(hi - 4, s - 4, -4):
                kk = self.m.lift(a).kind
                if kk == "op":
                    u, d = ud(a)
                elif kk == "bcond":
                    u, d = self.bcond_use(a), 0
                elif kk == "br":
                    u, d = 1 << bits(self.m.word(a), 5, 5), 0
                elif kk == "ret":
                    u, d = 0, 0
                else:
                    u, d = 0, 0
                gen = (gen & ~d) | u
                kill |= d
            out.append((gen, kill))
        return out

    def bcond_use(self, a):
        w = self.m.word(a)
        if bits(w, 25, 7) == 0b0101010:
            return 1 << FLAGS if bits(w, 0, 4) < 14 else 0
        return 1 << bits(w, 0, 5)  # cbz/tbz (31 = xzr reads nothing, harmless)

    # ------------------------------------------------------------ preservation (forward, symbolic)

    def callee_pres(self, t):
        if t is None or not self.m.in_text(t) or t in self.hle or t not in self.entries:
            return KEEP
        return self.pres.get(t, KEEP)

    def preservation(self, F, fn):
        blocks = fn["blocks"]
        n = len(blocks)
        init = [None] * 32
        for r in range(19, 31):
            init[r] = r
        init[SP] = SBASE
        states = [None] * n
        states[0] = (init, {})
        work = [0]
        queued = {0}
        result = KEEP
        visits = [0] * n
        while work:
            i = min(work)  # (program order: loops converge faster)
            work.remove(i)
            queued.discard(i)
            visits[i] += 1
            if visits[i] > 50:
                return 0  # (no fixpoint in sight: give up on F)
            regs, slots = states[i]
            regs, slots = list(regs), dict(slots)
            s, stop, _k, call, exits, succ = blocks[i]
            for a in range(s, stop - 4 if call else stop, 4):
                if self.m.lift(a).kind == "op":
                    self.step(a, regs, slots)
            ok = 0
            for r in range(19, 31):
                if regs[r] == r:
                    ok |= 1 << r
            if regs[SP] == SBASE:
                ok |= 1 << SP
            for e in exits if not call else ():
                if e[0] == "tail":
                    result &= ok & self.callee_pres(e[1])
                elif e[0] in (
                    "ret",
                    "out",
                ):  # (a jump table's default: a split-off part of F, see a64ir)
                    result &= ok
            if call:
                keep = self.callee_pres(call[1] if call[0] == "bl" else None)
                for r in range(32):
                    if not keep >> r & 1:
                        regs[r] = None
                regs[30] = None
                ok = 0  # (an exit right after a call: falling off the end into the next function)
                for r in range(19, 31):
                    if regs[r] == r:
                        ok |= 1 << r
                if regs[SP] == SBASE:
                    ok |= 1 << SP
                for e in exits:
                    if e[0] == "tail":
                        result &= ok & self.callee_pres(e[1])
                    elif e[0] in ("ret", "out"):
                        result &= ok
            for j in succ:
                st = states[j]
                if st is None:
                    states[j] = (regs, slots)
                    nst = True
                else:
                    oregs, oslots = st
                    nregs = [x if x == y else None for x, y in zip(oregs, regs)]
                    nslots = {
                        kk: v
                        for kk, v in oslots.items()
                        if slots.get(kk, 0) == v and v is not None
                    }
                    nst = nregs != oregs or nslots != oslots
                    if nst:
                        states[j] = (nregs, nslots)
                if nst and j not in queued:
                    work.append(j)
                    queued.add(j)
        return result

    def step(self, a, regs, slots):
        w = self.m.word(a)
        s = self.sem(w)
        if s is None:
            _u, d = self.use_def(a)
            if d:
                for r in range(32):
                    if d >> r & 1:
                        regs[r] = None
            return
        op = s[0]
        if op == "add":
            _, rd, rn, delta = s
            v = regs[rn]
            if v is not None and v >= SBASE - (1 << 30):
                regs[rd] = v + delta
            elif delta == 0 and (rd == SP or rn == SP):
                regs[rd] = v
            else:
                regs[rd] = None
            return
        if op == "mov":
            regs[s[1]] = regs[s[2]] if s[2] != 31 else None
            return
        if op == "pair":
            _, L, size, rt, rt2, rn, off, wb, post, g64 = s
            base = regs[rn]
            stack = base is not None and base >= SBASE - (1 << 30)
            ea = (base if post else base + off) if stack else None
            if L:
                a_v = b_v = None
                if stack and g64:
                    a_v, b_v = slots.get(ea), slots.get(ea + 8)
            else:
                if stack:
                    _clobber(slots, ea, 2 * size)
                    if g64:
                        slots[ea] = regs[rt] if rt != 31 else None
                        slots[ea + 8] = regs[rt2] if rt2 != 31 else None
            if wb:
                regs[rn] = (base + off) if stack else None
            if L and not (w >> 26) & 1:
                regs[rt] = a_v
                regs[rt2] = b_v
            return
        _, L, size, rt, rn, off, wb, post, g64 = s
        base = regs[rn]
        stack = base is not None and base >= SBASE - (1 << 30)
        ea = (base if post else base + off) if stack else None
        val = None
        if L:
            if stack and g64:
                val = slots.get(ea)
        elif stack:
            _clobber(slots, ea, size)
            if g64:
                slots[ea] = regs[rt] if rt != 31 else None
        if wb:
            regs[rn] = (base + off) if stack else None
        if L and not (w >> 26) & 1 and rt != 31:
            regs[rt] = val
        elif L and not (w >> 26) & 1:
            pass

    # ------------------------------------------------------------ driver

    def run(self):
        m = self.m
        for F in self.entries:
            blocks = self.build(F)
            calls = set()
            if blocks is not None:
                for s_, stop, k, call, exits, succ in blocks:
                    for e in exits:
                        if e[0] == "tail":
                            calls.add(e[1])
                    if call and call[0] == "bl" and m.in_text(call[1]):
                        calls.add(call[1])
                for t in calls:
                    self.callers.setdefault(t, set()).add(F)
                self.fns[F] = {
                    "blocks": blocks,
                    "gk": self.block_gen_kill(blocks),
                    "sgk": self.block_gen_kill(blocks, True),
                }
            else:
                self.fns[F] = None
        # liveness summaries: least fixpoint
        for F in self.entries:
            self.livein[F] = (
                ARG_USES if self.fns[F] is None else 0
            )  # ('all' tables: assumed AAPCS64)
        work = [F for F in self.entries if self.fns[F] is not None]
        inq = set(work)
        while work:
            F = work.pop()
            inq.discard(F)
            li, _ = self.liveness(F, self.fns[F])
            if F in self.hle:
                li = ARG_USES
            if li | self.livein[F] != self.livein[F]:
                self.livein[F] |= li
                for c in self.callers.get(F, ()):
                    if self.fns.get(c) is not None and c not in inq:
                        work.append(c)
                        inq.add(c)
        self.strict = {
            F: STRICT_USES if self.fns[F] is None else 0 for F in self.entries
        }
        work = [F for F in self.entries if self.fns[F] is not None]
        inq = set(work)
        while work:
            F = work.pop()
            inq.discard(F)
            li, _ = self.liveness(F, self.fns[F], True)
            if F in self.hle:
                li = STRICT_USES
            if li | self.strict[F] != self.strict[F]:
                self.strict[F] |= li
                for c in self.callers.get(F, ()):
                    if self.fns.get(c) is not None and c not in inq:
                        work.append(c)
                        inq.add(c)
        for F, fn in self.fns.items():
            if fn is None:
                continue
            _, after = self.liveness(F, fn, True)
            for a, live in after.items():
                if live & GARB:
                    self.bad_after.add(F)
                    ins = m.lift(a)
                    if ins.kind == "bl" and m.in_text(ins.target):
                        self.bad_callee.add(ins.target)
        # preservation summaries: greatest fixpoint
        for F in self.entries:
            self.pres[F] = KEEP
        work = sorted(F for F in self.entries if self.fns[F] is not None)
        inq = set(work)
        while work:
            F = work.pop()
            inq.discard(F)
            p = self.preservation(F, self.fns[F]) if F not in self.hle else KEEP
            p &= self.pres[F]
            if p != self.pres[F]:
                self.pres[F] = p
                for c in self.callers.get(F, ()):
                    if self.fns.get(c) is not None and c not in inq:
                        work.append(c)
                        inq.add(c)
        # qualification
        self.fast = {}
        for F in sorted(self.cand):
            why = None
            if self.fns.get(F) is None:
                why = "computed branch"
            elif self.pres[F] & KEEP != KEEP:
                why = "preservation"
            elif self.livein[F] & FORBID:
                why = "reads x9-x18/nzcv"
            elif F in self.bad_after:
                why = "reads garbage after a call"
            elif F in self.bad_callee:
                why = "a caller reads garbage after it"
            if why:
                self.reasons[why] = self.reasons.get(why, 0) + 1
            else:
                self.fast[F] = tuple(r for r in PARAM_REGS if self.livein[F] >> r & 1)
        return self


def _clobber(slots, ea, n):
    for k in [k for k in slots if k < ea + n and k + 8 > ea]:
        del slots[k]


def nargs(params):
    return sum(1 for r in params if r < 8)
