"""Function discovery and instruction census for an NSO module."""

import struct
import sys
from collections import Counter

import capstone
from nso import R_AARCH64_RELATIVE, Nso


def read_encoded(img, off, enc, pc_base):
    fmt = enc & 0x0F
    app = enc & 0x70
    if fmt == 0x0B:  # sdata4
        v, size = struct.unpack_from("<i", img, off)[0], 4
    elif fmt == 0x03:  # udata4
        v, size = struct.unpack_from("<I", img, off)[0], 4
    elif fmt in (0x0C, 0x04):
        v, size = struct.unpack_from("<q" if fmt == 0x0C else "<Q", img, off)[0], 8
    else:
        raise ValueError(f"unsupported encoding {enc:#x}")
    if app == 0x10:
        v += off
    elif app == 0x30:
        v += pc_base
    return v, size


def eh_frame_functions(n):
    """Function start addresses from .eh_frame_hdr's binary search table."""
    img, hdr = n.image, n.eh_start
    if not hdr or hdr >= len(img):
        return []
    _ver, ptr_enc, cnt_enc, tbl_enc = img[hdr : hdr + 4]
    off = hdr + 4
    _, sz = read_encoded(img, off, ptr_enc, hdr)
    off += sz
    count, sz = read_encoded(img, off, cnt_enc, hdr)
    off += sz
    starts = []
    for _ in range(count):
        loc, sz = read_encoded(img, off, tbl_enc, hdr)
        off += sz
        _, sz = read_encoded(img, off, tbl_enc, hdr)
        off += sz
        starts.append(loc)
    return starts


def eh_frame_ranges(n):
    """(start, end) of every FDE listed in .eh_frame_hdr: the start from the table, the length (pc_range) from the
    FDE itself, its encoding from the CIE's 'R' augmentation (the end matters past the last FDE, where the next
    FDE start would be none)."""
    img, hdr = n.image, n.eh_start
    if not hdr or hdr >= len(img):
        return []
    _ver, ptr_enc, cnt_enc, tbl_enc = img[hdr : hdr + 4]
    off = hdr + 4
    _, sz = read_encoded(img, off, ptr_enc, hdr)
    off += sz
    count, sz = read_encoded(img, off, cnt_enc, hdr)
    off += sz
    cie_enc = {}
    out = []
    for _ in range(count):
        loc, sz = read_encoded(img, off, tbl_enc, hdr)
        off += sz
        fde, sz = read_encoded(img, off, tbl_enc, hdr)
        off += sz
        try:
            cie = fde + 4 - struct.unpack_from("<I", img, fde + 4)[0]
            if cie not in cie_enc:
                aug_at = cie + 9
                aug = bytes(img[aug_at : img.index(0, aug_at)])
                enc = 0x00  # (absptr when there is no 'R')
                if aug.startswith(b"z") and b"R" in aug:
                    q = aug_at + len(aug) + 1
                    for _i in range(
                        3
                    ):  # code align (uleb), data align (sleb), return register (uleb)
                        while img[q] & 0x80:
                            q += 1
                        q += 1
                    while img[q] & 0x80:  # augmentation length (uleb)
                        q += 1
                    q += 1
                    for ch in aug[1:]:
                        if ch == ord("R"):
                            enc = img[q]
                            break
                        q += {ord("L"): 1, ord("P"): 1 + 8}.get(ch, 0)
                cie_enc[cie] = enc
            enc = cie_enc[cie]
            _, sz = read_encoded(
                img, fde + 8, enc if enc & 0x0F else 0x04 | (enc & 0x70), 0
            )
            rng, _ = read_encoded(img, fde + 8 + sz, (enc & 0x0F) or 0x04, 0)
        except (ValueError, struct.error, IndexError):
            rng = 0
        out.append((loc, loc + max(rng, 0)))
    return out


def discover(n):
    text_lo, text_hi = n.text[0], n.text[0] + n.text[1]
    in_text = lambda a: text_lo <= a < text_hi and a % 4 == 0
    funcs = {}
    for a in eh_frame_functions(n):
        if in_text(a):
            funcs[a] = "eh"
    for name, info, shndx, value, size in n.syms:
        if shndx and in_text(value) and (info & 0xF) == 2:
            funcs.setdefault(value, "sym")
    # Code pointers stored in data (vtables, callbacks)
    ptr_targets = set()
    for off, typ, sym, add in n.relocs:
        if typ == R_AARCH64_RELATIVE and in_text(add):
            ptr_targets.add(add)
    for a in ptr_targets:
        funcs.setdefault(a, "ptr")
    # BL targets
    code = bytes(n.image[text_lo:text_hi])
    words = struct.unpack(f"<{len(code) // 4}I", code)
    for i, w in enumerate(words):
        if (w & 0xFC000000) == 0x94000000:
            imm = w & 0x03FFFFFF
            if imm & 0x02000000:
                imm -= 0x04000000
            t = text_lo + i * 4 + imm * 4
            if in_text(t):
                funcs.setdefault(t, "bl")
    return funcs, words


def census(n, words):
    md = capstone.Cs(capstone.CS_ARCH_ARM64, capstone.CS_MODE_ARM)
    c = Counter()
    bad = 0
    code = struct.pack(f"<{len(words)}I", *words)
    off = 0
    while off < len(code):
        for ins in md.disasm_lite(code[off:], n.text[0] + off):
            c[ins[2]] += 1
            off += 4
        if off < len(code):  # undecodable word: skip it
            bad += 1
            off += 4
    return c, bad


if __name__ == "__main__":
    n = Nso(sys.argv[1])
    funcs, words = discover(n)
    print(f"functions: {len(funcs)}  by source: {dict(Counter(funcs.values()))}")
    if "--census" in sys.argv:
        c, bad = census(n, words)
        print(
            f"instructions: {sum(c.values())}  undecodable words: {bad}  distinct mnemonics: {len(c)}"
        )
        print(" ".join(f"{m}:{k}" for m, k in c.most_common()))
