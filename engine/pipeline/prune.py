"""Which guest functions still have to be recompiled once some are native (SDK HLE): the rest are dropped.

Every lifted function is in its module's address table (<module>_table.c), so the linker keeps all of them; a
function that only native (HLE) functions called stays in the binary forever. This finds the functions reachable
from what the game, the other modules and the runtime can still get to, and nxgen.py --prune lifts only those.

Roots (whatever is not reached from them is dropped):
  - functions whose address is in the module's data: relocations into text (vtables, function pointer tables,
    init_array, GOT entries and their lazy-binding PLT stubs)
  - exported functions another module imports, or whose name the runtime looks up (loader_find_symbol and the HLE
    slots: every name-like string literal in runtime64/), the C++ personality routines; every export when a module
    imports nn::ro (NROs link against them at run time). Given as keep names (keep_names)
  - the module's first instruction (its entry), DT_INIT / DT_FINI, libunwind's jumpto, entries.txt (indirect
    branch targets the runtime reported), the extra entry points
Edges, from each function that is lifted (an HLE-replaced one has none: its body is native):
  - direct branches and calls out of it, the next function when it falls through, jump table cases outside it
  - addresses it computes with ADR, or ADRP + ADD within ADRP_WINDOW instructions; for a PLT stub, the function of
    this module its GOT entry is bound to (calls through the PLT to the module's own exports)
A function dropped wrongly is not in the address table: the first indirect branch to it stops with
`FATAL: no function at X` and goes into missing_entries.txt, which the next build roots (nx.py run does that).
"""

import bisect
import os
import re
from pathlib import Path

R_AARCH64_ABS64, R_AARCH64_GLOB_DAT, R_AARCH64_JUMP_SLOT, R_AARCH64_RELATIVE = (
    257,
    1025,
    1026,
    1027,
)
DT_INIT, DT_FINI = 12, 13
VERSION = 3  # (part of the keep hash: a module is lifted again when this changes)
ADRP_WINDOW = 32  # (nxgen's function discovery looks 8 instructions ahead; wider here: a missed one is a FATAL)


def runtime_names(root):
    """Every string literal in runtime64/ that could be a symbol name (over-approximation: a name kept for nothing
    only keeps its function)."""
    names = set()
    for d, _, fs in os.walk(os.path.join(root, "runtime64")):
        for f in fs:
            if f.endswith((".c", ".h", ".cpp", ".inc")):
                src = Path(os.path.join(d, f)).read_text(
                    encoding="utf-8", errors="replace"
                )
                names.update(re.findall(r'"([A-Za-z_][A-Za-z0-9_.$]{2,})"', src))
    return names


def keep_names(root, nsos):
    """The names no module may drop: what any module of the game imports, and what the runtime looks up."""
    names = runtime_names(root)
    for n in nsos:
        names.update(s[0] for s in n.imports())
    # NROs (nn::ro) link against any export at run time: nothing exported may go
    if any(s[0].startswith("_ZN2nn2ro") for n in nsos for s in n.imports()):
        for n in nsos:
            names.update(s[0] for s in n.exports())
    # (the C++ personality routines: .eh_frame names them, through a pointer the relocations may not show)
    names.update(s[0] for n in nsos for s in n.exports() if "personality" in s[0])
    return names


def keep_hash(keep):
    """What a module was pruned with (stats.json `prune.keep_hash`): build.py lifts it again when this changes."""
    import hashlib

    text = "\n".join([f"v{VERSION}"] + sorted(keep))
    return hashlib.sha1(text.encode()).hexdigest()[:16]


def code_refs(m):
    """{instruction address: text address it computes} (ADR, ADRP + ADD)."""
    refs, adrp = {}, {}
    for i, w in enumerate(m.words):
        pc = m.lo + i * 4
        if (w & 0x9F000000) == 0x10000000:  # ADR
            imm = ((w >> 5) & 0x7FFFF) << 2 | ((w >> 29) & 3)
            imm -= (1 << 21) if imm & (1 << 20) else 0
            if m.in_text(pc + imm):
                refs[pc] = pc + imm
        elif (w & 0x9F000000) == 0x90000000:  # ADRP
            imm = ((w >> 5) & 0x7FFFF) << 2 | ((w >> 29) & 3)
            imm -= (1 << 21) if imm & (1 << 20) else 0
            adrp[w & 31] = ((pc & ~0xFFF) + (imm << 12), i)
        elif (w & 0xFFC00000) == 0x91000000:  # ADD (immediate, 64-bit)
            rn = (w >> 5) & 31
            if rn in adrp and i - adrp[rn][1] <= ADRP_WINDOW:
                t = adrp[rn][0] + ((w >> 10) & 0xFFF)
                if m.in_text(t):
                    refs[pc] = t
    return refs


def plt_targets(m):
    """{PLT stub: the function of this module its GOT entry is bound to} (adrp x16; ldr x17, [x16, #n]; add x16;
    br x17, the GOT entry a JUMP_SLOT relocation of a symbol this module defines)."""
    n, b = m.nso, m.base
    got = {}
    for off, typ, sym, add in n.relocs:
        if (
            typ in (R_AARCH64_JUMP_SLOT, R_AARCH64_GLOB_DAT)
            and 0 < sym < len(n.syms)
            and n.syms[sym][2]
        ):
            got[b + off] = b + n.syms[sym][3]
    out, w = {}, m.words
    for i in range(len(w) - 3):
        if (
            w[i] & 0x9F00001F == 0x90000010
            and w[i + 1] & 0xFFC003FF == 0xF9400211
            and w[i + 3] == 0xD61F0220
        ):
            pc = m.lo + 4 * i
            imm = ((w[i] >> 29) & 3) | (((w[i] >> 5) & 0x7FFFF) << 2)
            imm -= (1 << 21) if imm & (1 << 20) else 0
            slot = (pc & ~0xFFF) + (imm << 12) + ((w[i + 1] >> 10) & 0xFFF) * 8
            if slot in got and m.in_text(got[slot]):
                out[pc] = got[slot]
    return out


def data_roots(m):
    """Text addresses the module's relocations put in memory."""
    n, b = m.nso, m.base
    out = set()
    for off, typ, sym, add in n.relocs:
        if typ == R_AARCH64_RELATIVE:
            out.add(b + add)
        elif (
            typ in (R_AARCH64_ABS64, R_AARCH64_GLOB_DAT)
            and 0 < sym < len(n.syms)
            and n.syms[sym][2]
        ):
            out.add(b + n.syms[sym][3] + add)
        elif typ == R_AARCH64_JUMP_SLOT and off + 8 <= len(n.image):
            out.add(b + int.from_bytes(n.image[off : off + 8], "little"))
    return {a for a in out if m.in_text(a)}


def live_functions(m, entries, scanned, extras, hle, keep, entry_points=()):
    """-> (the function starts to lift, {why: count} of the roots). entries: {start: (end, labels, tables)};
    scanned: {(start, end): (labels, ext, tables)}; extras: the extra entry points (always kept); hle: {start: name}
    of the replaced functions (no edges); keep: names that stay; entry_points: entries.txt addresses."""
    starts = sorted(entries)
    refs = code_refs(m)
    for stub, t in plt_targets(
        m
    ).items():  # (a PLT stub "computes" the function it jumps to)
        refs.setdefault(stub + 12, t)
    ref_at = sorted(refs)

    def owner(
        a,
    ):  # (the function an address falls in: a branch into the middle of one keeps the whole of it)
        k = bisect.bisect_right(starts, a) - 1
        return starts[k] if k >= 0 and a < entries[starts[k]][0] else None

    roots = {}

    def root(a, why):
        f = owner(a)
        if f is not None and f not in roots:
            roots[f] = why

    for a in data_roots(m):
        root(a, "data")
    for name, info, shndx, value, size in m.nso.syms:
        if shndx and (info & 0xF) == 2 and name in keep:
            root(m.base + value, "name")
    root(m.lo, "entry")
    for tag in (
        DT_INIT,
        DT_FINI,
    ):  # (the loader calls them; the dynamic section holds them, not a relocation)
        if tag in m.nso.dyn:
            root(m.base + m.nso.dyn[tag], "init/fini")
    for a in m.find_jumpto():
        root(a, "jumpto")
    for a in entry_points:
        root(a, "entries.txt")
    for x, (
        end,
        labels,
        tables,
    ) in extras.items():  # (lifted whatever happens; what they reach stays)
        for t in m.scan(x, end)[1]:
            root(t, "extra")

    live, todo = set(), list(roots)
    while todo:
        f = todo.pop()
        if f in live:
            continue
        live.add(f)
        if f in hle:
            continue
        end = entries[f][0]
        out = set(scanned[(f, end)][1])
        out.update(
            refs[r]
            for r in ref_at[
                bisect.bisect_left(ref_at, f) : bisect.bisect_left(ref_at, end)
            ]
        )
        for t in out:
            g = owner(t)
            if g is not None and g not in live:
                todo.append(g)
    why = {}
    for w in roots.values():
        why[w] = why.get(w, 0) + 1
    return live, why
