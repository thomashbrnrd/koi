"""Function-body hashes and HLE marks: which native (HLE) implementation applies to which guest function.

A native function replaces a guest function only when both match: the name (the mangled symbol) and the body, by a
hash of its code that does not depend on where it was linked. SDK versions differ between games (the SDK and the
first-party libraries are linked into each), so the name alone says too little; the same code in two games, or in two
modules of one game, has the same hash, and a check passed on one holds for the other.

The hash (`body_hash`): the function's instruction words (symbol value .. value + size) with every operand that
depends on the link address cleared:
  - branches out of the function (B, BL, B.cond, CBZ/CBNZ, TBZ/TBNZ): the offset, replaced by the target's name
    (a named function, `name+off` inside one, the import's name for a PLT stub, `?` otherwise), so a call to strlen
    and a call to memcpy still differ. Branches inside the function keep their offsets (those don't move).
  - ADR / LDR (literal) to outside the function: the offset (the target's name when it is a function).
  - ADRP: the page; and the 12-bit offset of an ADD / load / store that uses an ADRP'd register within 16
    instructions (the low half of the same address).
No size (assembly functions without one): up to the next named function, when that is at most 4 KB away;
further than that, no hash, never replaced.

Marks (runtime64/hle/*.c, the comment line above `void hle_<mangled>(Cpu *c)`):

    // HLE: <mangled> #<hash>,<hash>        replaces the function wherever its body hash is one of these (each one
                                            passed `hlekit verify`: checked against the emulated version)
    // HLE: <mangled>                       written, not verified yet: a candidate, `hlekit verify` checks it
    // HLE[toad,fe3h]: <mangled> [#...]     only in these titles; without hashes (the old form) by name alone
    // HLE-TODO: <mangled>                  a draft: compiled, not used
"""

import bisect
import glob
import hashlib
import os
import re
import struct
from dataclasses import dataclass, field

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
RT_HLE = os.path.join(ROOT, "runtime64", "hle")
MARK = re.compile(r"^(\s*//\s*HLE(?:\[([\w,\s]+)\])?(-TODO)?:\s*)(\S+)(.*)$")
HASH = re.compile(r"#?([0-9a-f]{16})\b")


# ------------------------------------------------------------------ hashes


class Hasher:
    """Body hashes of one module's named functions (an Nso from tools/nso.py)."""

    def __init__(self, nso):
        self.nso = nso
        self.img = bytes(nso.image)
        t0, tl = nso.text
        self.text = (t0, t0 + tl)
        self.funcs = {}  # mangled -> (offset, size)
        for nm, info, shndx, value, size in nso.syms:
            if nm and shndx and (info & 0xF) == 2 and nm not in self.funcs:
                self.funcs[nm] = (value, size)
        by_off = {}
        for nm, (off, _) in self.funcs.items():
            by_off.setdefault(off, nm)
        self._by_off = by_off
        self._starts = sorted(by_off)
        self._got = None
        self._cache = {}

    def _got_names(self):
        if self._got is None:
            syms = self.nso.syms
            self._got = {
                r_off: syms[sym][0]
                for r_off, typ, sym, add in self.nso.relocs
                if 0 < sym < len(syms)
            }
        return self._got

    def target_name(self, t):
        """What a branch / address out of the function points at, by name."""
        i = bisect.bisect_right(self._starts, t) - 1
        if i >= 0:
            s = self._starts[i]
            nm = self._by_off[s]
            if t == s:
                return nm
            if t < s + self.funcs[nm][1]:
                return f"{nm}+{t - s:x}"
        if (
            self.text[0] <= t < self.text[1] - 12
        ):  # a PLT stub: adrp x16; ldr x17, [x16, #n]; add x16; br x17
            w = struct.unpack_from("<4I", self.img, t)
            if (
                w[0] & 0x9F00001F == 0x90000010
                and w[1] & 0xFFC003FF == 0xF9400211
                and w[3] == 0xD61F0220
            ):
                imm = ((w[0] >> 29) & 3) | (((w[0] >> 5) & 0x7FFFF) << 2)
                imm -= (1 << 21) if imm & (1 << 20) else 0
                got = (t & ~0xFFF) + (imm << 12) + ((w[1] >> 10) & 0xFFF) * 8
                return self._got_names().get(got, "?")
        return "?"

    def span(self, off):
        """An assembly function without a size (memcmp, strcmp): up to the next named function, at most 4 KB."""
        i = bisect.bisect_right(self._starts, off)
        end = min(
            self._starts[i] if i < len(self._starts) else self.text[1], self.text[1]
        )
        return end - off if 4 <= end - off <= 4096 else 0

    def body_hash(self, nm):
        """16 hex digits, or None (no such function, or no size)."""
        if nm in self._cache:
            return self._cache[nm]
        off, size = self.funcs.get(nm, (0, 0))
        if not size and nm in self.funcs:
            size = self.span(off)
        h = None
        if size >= 4:
            h = normalized_hash(self.img, off, size, self.target_name)
        self._cache[nm] = h
        return h


def _sext(v, bits):
    return v - (1 << bits) if v & (1 << (bits - 1)) else v


def normalized_hash(img, off, size, target_name):
    words, tokens = normalize(img, off, size, target_name)
    h = hashlib.blake2b(digest_size=8)
    h.update(struct.pack(f"<{len(words)}I", *words))
    h.update("\n".join(tokens).encode())
    return h.hexdigest()


def normalize(img, off, size, target_name):
    """(instruction words with link-dependent operands cleared, ['index:target name' of those that point out])."""
    n = size // 4
    words = list(struct.unpack_from(f"<{n}I", img, off))
    end = off + 4 * n
    tokens = []
    adrp = {}  # register -> index of the ADRP that set it

    def ext(i, t, keep_mask):
        # a pc-relative target: inside the function, as it is; outside, the offset cleared and the target named
        if off <= t < end:
            return
        words[i] &= keep_mask
        tokens.append(f"{i}:{target_name(t)}")

    for i, w in enumerate(words):
        pc = off + 4 * i
        if w >> 26 in (0x05, 0x25):  # B, BL
            ext(i, pc + _sext(w & 0x3FFFFFF, 26) * 4, 0xFC000000)
        elif (
            w & 0xFF000010 == 0x54000000 or w & 0x7E000000 == 0x34000000
        ):  # B.cond, CBZ/CBNZ
            ext(i, pc + _sext((w >> 5) & 0x7FFFF, 19) * 4, 0xFF00001F)
        elif w & 0x7E000000 == 0x36000000:  # TBZ/TBNZ
            ext(i, pc + _sext((w >> 5) & 0x3FFF, 14) * 4, 0xFFF8001F)
        elif w & 0x9F000000 == 0x10000000:  # ADR
            ext(
                i, pc + _sext(((w >> 5) & 0x7FFFF) << 2 | (w >> 29) & 3, 21), 0x9F00001F
            )
        elif w & 0x9F000000 == 0x90000000:  # ADRP
            words[i] = w & 0x9F00001F
            adrp[w & 31] = i
        elif w & 0x3B000000 == 0x18000000:  # LDR (literal)
            ext(i, pc + _sext((w >> 5) & 0x7FFFF, 19) * 4, 0xFF00001F)
        elif (
            w & 0x7F800000 == 0x11000000 or w & 0x3B000000 == 0x39000000
        ):  # ADD (imm), LDR/STR (unsigned imm)
            rn = (w >> 5) & 31
            if rn in adrp and i - adrp[rn] <= 16:
                words[i] = w & 0xFFC003FF
    return words, tokens


# ------------------------------------------------------------------ marks


@dataclass
class Mark:
    name: str
    titles: set | None  # None: every title
    todo: bool
    hashes: set = field(default_factory=set)  # verified body hashes
    file: str = ""
    line: int = 0

    def applies_to(self, title):
        return not self.todo and (self.titles is None or title in self.titles)


def marks():
    """Every HLE mark in runtime64/hle/*.c."""
    out = []
    for p in sorted(glob.glob(os.path.join(RT_HLE, "*.c"))):
        with open(p, encoding="utf-8") as f:
            for i, line in enumerate(f, 1):
                m = MARK.match(line.rstrip("\n"))
                if m:
                    titles = (
                        {t.strip() for t in m.group(2).split(",")}
                        if m.group(2)
                        else None
                    )
                    out.append(
                        Mark(
                            m.group(4),
                            titles,
                            bool(m.group(3)),
                            set(HASH.findall(m.group(5))),
                            os.path.relpath(p, ROOT),
                            i,
                        )
                    )
    return out


QUERY = re.compile(r"^\s*//\s*HLE-HASH:\s*(\S+)")


def queries():
    """Names whose body hashes the runtime asks for (`// HLE-HASH: <mangled>` anywhere in runtime64/): a host path
    that holds only for some versions of a guest function, chosen at run time (rt64.h rt_guest_fn_hash)."""
    out = set()
    for p in glob.glob(os.path.join(ROOT, "runtime64", "**", "*.[ch]"), recursive=True):
        with open(p, encoding="utf-8", errors="replace") as f:
            out |= {m.group(1) for line in f if (m := QUERY.match(line))}
    return out


def select(title, hasher, ms=None, trial=()):
    """For one module of a title: ({name: hash} replaced, [(name, hash, why)] candidates: marked, not used).
    trial: names used whatever their hash (`hlekit verify` builds with them to check them)."""
    used, cand = {}, []
    for mk in ms if ms is not None else marks():
        if not mk.applies_to(title) or mk.name not in hasher.funcs:
            continue
        h = hasher.body_hash(mk.name)
        by_name = not mk.hashes and mk.titles is not None  # (the old form: HLE[title])
        if mk.name in trial or (h and h in mk.hashes) or by_name:
            used[mk.name] = h
        else:
            why = (
                "no size: no hash"
                if not h
                else "not verified yet"
                if not mk.hashes
                else "different code: not verified for this hash"
            )
            cand.append((mk.name, h, why))
    return used, cand


def add_hash(mark, h):
    """Record a verified hash in a mark's line (its file in runtime64/hle)."""
    p = os.path.join(ROOT, mark.file)
    with open(p, encoding="utf-8") as f:
        lines = f.read().split("\n")
    m = MARK.match(lines[mark.line - 1])
    if not m or m.group(4) != mark.name:
        raise SystemExit(f"{mark.file}:{mark.line}: the mark moved; run again")
    hs = list(dict.fromkeys(HASH.findall(m.group(5)) + [h]))
    lines[mark.line - 1] = m.group(1) + mark.name + " " + ",".join("#" + x for x in hs)
    with open(p, "w", encoding="utf-8", newline="\n") as f:
        f.write("\n".join(lines))
    mark.hashes.add(h)
