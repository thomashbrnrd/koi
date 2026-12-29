"""Unpack a Switch game package (XCI / NSP, or compressed: XCZ / NSZ; base + update + DLC) into the layout the pipeline reads.

Usage: nxunpack.py <prod.keys> <out dir> <package> [<package> ...] [--keep-ncas] [--no-dlc]
       nxunpack.py <prod.keys> <out dir> <package> ... --add     the packages' DLC only, into a game already unpacked
  packages: the base XCI/NSP plus any update/DLC NSPs (an "all-in-one" XCI carries all three)
Output (<out>.part while working, renamed at the end; an existing <out> is never overwritten):
  exefs/{main,sdk,subsdkN,main.npdm}   the program, with the update applied
  romfs.bin                            the RomFS image (update layered over the base: BKTR)
  control/romfs.bin                    icon + control.nacp (the update's Control NCA when there is one)
  dlc/<title id>/romfs.bin             add-on content
  manifest.json                        what came from where: title ids, content types, NSO sha256s

How it decides, like d2r-mobile's extract_any.sh: NCAs are identified by their header (content type, title id,
whether the RomFS section is a BKTR patch), never by file name; title keys come from the package's tickets.

The BKTR fix (the same bug as hactool's, fixed in d2r-mobile's hactool_bktr_plaintext.patch, and present in
lasrecomp's tools/nca_patch.py this replaces): an AesCtrEx subsection entry is
    { s64 offset; u8 encryption; u8 reserved[3]; u32 generation }
and encryption == 1 means the subsection is stored in plaintext. Decrypting it anyway corrupts those ranges of
the patched RomFS (seen as periodic bad ranges in big archives). Plaintext subsections are copied as they are.
"""

import argparse
import bisect
import hashlib
import json
import os
import shutil
import struct
import sys
import time
from pathlib import Path

from Crypto.Cipher import AES

MEDIA = 0x200
EX_NOT_ENCRYPTED = 1


# ------------------------------------------------------------------------------------------------ packages


def hfs0(f, off):
    f.seek(off)
    h = f.read(16)
    if h[:4] != b"HFS0":
        raise ValueError(f"no HFS0 at {off:#x}")
    n, strsz = struct.unpack("<II", h[4:12])
    ents = [struct.unpack("<QQIIQ32s", f.read(0x40)) for _ in range(n)]
    strs = f.read(strsz)
    data = off + 16 + n * 0x40 + strsz
    return [
        (strs[no : strs.index(b"\0", no)].decode(), data + o, sz)
        for o, sz, no, _, _, _ in ents
    ]


def pfs0(f, off=0):
    f.seek(off)
    h = f.read(16)
    if h[:4] != b"PFS0":
        raise ValueError(f"no PFS0 at {off:#x}")
    n, strsz = struct.unpack("<II", h[4:12])
    ents = [struct.unpack("<QQII", f.read(0x18)) for _ in range(n)]
    strs = f.read(strsz)
    data = off + 16 + n * 0x18 + strsz
    return [
        (strs[no : strs.index(b"\0", no)].decode(), data + o, sz)
        for o, sz, no, _ in ents
    ]


def list_package(path):
    """[(name, offset, size)] of the files in an XCI's secure partition or an NSP."""
    with open(path, "rb") as f:
        magic = f.read(4)
        if magic == b"PFS0":
            return pfs0(f)
        f.seek(0x100)
        if f.read(4) == b"HEAD":
            f.seek(0x130)
            root = struct.unpack("<Q", f.read(8))[0]
            sec = [e for e in hfs0(f, root) if e[0] == "secure"]
            if not sec:
                raise ValueError("XCI without a secure partition")
            return hfs0(f, sec[0][1])
    raise ValueError(f"{path}: not an XCI or NSP")


class Ncz:
    """A compressed NCA (.ncz), read as the NCA it was made from: its first 0x4000 bytes as they are, then zstd data of
    its decrypted sections, in blocks or (solid) in one piece, which is only read forward."""

    def __init__(self, f, off):
        self.f, self.off, self.pos, self.cache = f, off, 0, {}
        f.seek(off + 0x4000)
        if f.read(8) != b"NCZSECTN":
            raise ValueError("not a compressed NCA")
        n = struct.unpack("<Q", f.read(8))[0]
        self.sections = [
            struct.unpack("<QQQ8x16s16s", f.read(0x40)) for _ in range(n)
        ]  # offset, size, crypto, key, counter
        self.data = f.tell()
        self.solid = f.read(8) != b"NCZBLOCK"
        if self.solid:
            self.size = max(s[0] + s[1] for s in self.sections)
            return
        exponent, count, size = struct.unpack("<3xBIQ", f.read(16))
        self.block, self.size = 1 << exponent, 0x4000 + size
        self.at = [f.tell() + 4 * count]
        for z in struct.unpack(f"<{count}I", f.read(4 * count)):
            self.at.append(self.at[-1] + z)

    def close(self):
        self.f.close()

    def seek(self, pos):
        self.pos = pos

    def _encrypt(self, pos, data):
        out = bytearray(data)
        for off, size, crypto, key, ctr in self.sections:
            a, b = max(pos, off), min(pos + len(data), off + size)
            if a < b and crypto in (3, 4):
                skip = a & 15
                aes = AES.new(key, AES.MODE_CTR, nonce=ctr[:8], initial_value=a >> 4)
                out[a - pos : b - pos] = aes.encrypt(
                    bytes(skip) + data[a - pos : b - pos]
                )[skip:]
        return bytes(out)

    def _block(self, i):
        import zstandard

        if i not in self.cache:
            while len(self.cache) > 3:
                del self.cache[next(iter(self.cache))]
            size = min(self.block, self.size - 0x4000 - i * self.block)
            self.f.seek(self.at[i])
            data = self.f.read(self.at[i + 1] - self.at[i])
            self.cache[i] = (
                data
                if len(data) == size
                else zstandard.ZstdDecompressor().decompress(data, max_output_size=size)
            )
        return self.cache[i]

    def read(self, size):
        out, end = b"", min(self.pos + size, self.size)
        if self.pos < 0x4000:
            self.f.seek(self.off + self.pos)
            out = self.f.read(min(end, 0x4000) - self.pos)
            self.pos += len(out)
        start, plain = self.pos, bytearray()
        while self.pos < end:
            i, at = divmod(self.pos - 0x4000, self.block)
            plain += self._block(i)[at : at + end - self.pos]
            self.pos = start + len(plain)
        return out + self._encrypt(start, bytes(plain))

    def unpack(self, dst):
        """The whole NCA, written to dst: a solid one cannot be read here and there."""
        import zstandard

        with open(dst, "wb") as o:
            self.f.seek(self.off)
            o.write(self.f.read(0x4000))
            self.f.seek(self.data)
            stream = zstandard.ZstdDecompressor().stream_reader(self.f)
            while o.tell() < self.size:
                data = stream.read(min(self.size - o.tell(), 16 << 20))
                if not data:
                    raise ValueError(f"{os.path.basename(dst)}: cut short")
                o.write(self._encrypt(o.tell(), data))


def unpacked_size(path, temporary=False):
    """The bytes of a package's files once decompressed; temporary: with the copies made while it is unpacked."""
    total = 0
    with open(path, "rb") as f:
        for name, off, size in list_package(path):
            z = Ncz(f, off) if name.endswith(".ncz") else None
            total += (z.size if z else size) * (2 if temporary and z and z.solid else 1)
    return total


IN_PACKAGE = {}  # sparse NCA copy -> (package, the NCA's offset in it, compressed): where Section reads


def sparse_nca(f, off, size, dst):
    """The NCA without the bulk of its largest section, which Section reads straight from the package: a second copy
    of the game needed twice its size in free space."""
    from nsz.nut import Keys, aes128

    f.seek(off)
    head = aes128.AESXTS(bytes.fromhex(Keys.get("header_key"))).decrypt(f.read(0xC00))
    if head[0x200:0x204] != b"NCA3":
        return False
    secs, tables = (
        [],
        [],
    )  # tables: a patch section's own, after its data (nsz parses them)
    for i, (a, b) in enumerate(struct.iter_unpack("<II8x", head[0x240:0x280])):
        if b:
            secs.append((a * 0x200, b * 0x200))
            fs = head[0x400 + 0x200 * i : 0x600 + 0x200 * i]
            if fs[0x110:0x114] == b"BKTR":
                at = min(
                    struct.unpack_from("<Q", fs, o)[0]
                    for o in (0x100, 0x120)
                    if struct.unpack_from("<Q", fs, o + 8)[0]
                )
                tables.append((a * 0x200 + at, b * 0x200))
    big = max(secs, key=lambda x: x[1] - x[0])
    if big[1] - big[0] < 64 << 20:
        return False
    with open(dst, "wb") as o:
        for a, b in (
            [(0, 0xC00), (big[0], big[0] + (1 << 20))]
            + tables
            + [x for x in secs if x != big]
        ):
            f.seek(off + a)
            o.seek(a)
            while a < b:
                a += o.write(f.read(min(b - a, 64 << 20)))
        o.truncate(size)
    return True


def copy_out(pkg, entries, workdir):
    os.makedirs(workdir, exist_ok=True)
    out = []
    with open(pkg, "rb") as f:
        for name, off, size in entries:
            dst = os.path.join(workdir, name)
            z = None
            if name.endswith(".ncz"):
                z, dst = Ncz(f, off), dst[:-4] + ".nca"
                if z.solid:
                    z.unpack(dst)
                    out.append(dst)
                    continue
            if sparse_nca(z or f, 0 if z else off, z.size if z else size, dst):
                IN_PACKAGE[dst] = (pkg, off, bool(z))
                out.append(dst)
                continue
            if z:
                z.seek(0)
                with open(dst, "wb") as o:
                    while b := z.read(64 << 20):
                        o.write(b)
            elif not (os.path.exists(dst) and os.path.getsize(dst) == size):
                f.seek(off)
                with open(dst, "wb") as o:
                    left = size
                    while left:
                        b = f.read(min(left, 64 << 20))
                        o.write(b)
                        left -= len(b)
            out.append(dst)
    return out


# ------------------------------------------------------------------------------------------------ NCA sections


class Section:
    """A decrypted view of one NCA section (offsets relative to the section start)."""

    def __init__(self, path, nca, i):
        src, self.nca_off, compressed = IN_PACKAGE.get(path, (path, 0, False))
        self.f = open(src, "rb")  # noqa: SIM115 (close() does it)
        if compressed:
            self.f, self.nca_off = Ncz(self.f, self.nca_off), 0
        t = nca.header.sectionTables[i]
        self.start, self.size = t.offset, t.endOffset - t.offset
        self.hdr = bytes(nca.sectionFilesystems[i].buffer)
        self.crypt = self.hdr[0x4]  # 1 none, 2 XTS, 3 CTR, 4 CTR-EX (BKTR)
        self.key = bytes(nca.header.titleKeyDec) if self.crypt != 1 else None
        self.ctr = self.hdr[0x140:0x148][::-1] + bytes(
            8
        )  # (secure value, byte-reversed, then the block index)
        self.ex = None  # [(offset, generation, encrypted)] for AesCtrEx

    def counter(self, off, gen=None):
        c = bytearray(self.ctr)
        if gen is not None:
            c[4:8] = struct.pack(">I", gen)
        c[8:16] = struct.pack(">Q", off >> 4)
        return bytes(c)

    def _raw(self, off, size, gen, encrypted=True):
        a = off & ~15
        self.f.seek(self.nca_off + self.start + a)
        raw = self.f.read((off + size - a + 15) & ~15)
        if self.key is None or not encrypted:
            return raw[off - a : off - a + size]
        plain = AES.new(
            self.key,
            AES.MODE_CTR,
            nonce=b"",
            initial_value=self.counter(self.start + a, gen),
        ).decrypt(raw)
        return plain[off - a : off - a + size]

    def read(self, off, size):
        if self.ex is None:
            return self._raw(off, size, None)
        out = bytearray()
        starts = [e[0] for e in self.ex]
        while size > 0:
            i = bisect.bisect_right(starts, off) - 1
            end = self.ex[i + 1][0] if i + 1 < len(self.ex) else self.size
            n = min(size, end - off)
            _, gen, enc = self.ex[i]
            out += self._raw(off, n, gen, enc)
            off += n
            size -= n
        return bytes(out)


def bucket_tree(sec, table_off, table_size, entry_size):
    """Entries of a BKTR bucket tree: an L1 node (entry-set offsets), then 0x4000-byte entry sets."""
    data = sec.read(table_off, table_size)
    _idx, nsets, end = struct.unpack_from("<iiq", data, 0)
    entries = []
    for s in range(nsets):
        base = 0x4000 * (s + 1)
        _i, count, _end = struct.unpack_from("<iiq", data, base)
        for k in range(count):
            entries.append(
                data[base + 0x10 + k * entry_size : base + 0x10 + (k + 1) * entry_size]
            )
    return entries, end


def ivfc_level(hdr):
    """(offset, size) of an IVFC section's data level: the RomFS."""
    assert hdr[0x8:0xC] == b"IVFC", "section is not IVFC"
    layers = struct.unpack_from("<I", hdr, 0x14)[0]
    return struct.unpack_from("<qq", hdr, 0x18 + (layers - 2) * 0x18)


def copy_range(read, pos, end, out, label):
    done, total = 0, end - pos
    while pos < end:
        n = min(end - pos, 8 << 20)
        out.write(read(pos, n))
        pos += n
        done += n
        if done % (512 << 20) < n:
            print(f"  {label}: {done >> 20}/{total >> 20} MB", flush=True)


def write_romfs(path, nca, i, dst):
    s = Section(path, nca, i)
    off, size = ivfc_level(s.hdr)
    with open(dst, "wb") as o:
        copy_range(s.read, off, off + size, o, os.path.basename(dst))
    return size


def write_patched_romfs(base_path, base, upd_path, upd, i, dst):
    """The update's BKTR RomFS section layered over the base's RomFS section."""
    b = Section(base_path, base, i)
    p = Section(upd_path, upd, i)
    ind_off, ind_size = struct.unpack_from("<QQ", p.hdr, 0x100)
    ex_off, ex_size = struct.unpack_from("<QQ", p.hdr, 0x120)
    assert p.hdr[0x110:0x114] == b"BKTR" and p.hdr[0x130:0x134] == b"BKTR", (
        "not a patch section"
    )
    # AesCtrEx subsections. (The tables themselves sit after the data and use the section header's own counter,
    # generation included. It is not always 0: Captain Toad v1.4.1's is not, and gen=0 read its tables as garbage.)
    # (An update that changes no file has no such table: New Super Mario Bros. U Deluxe v1.0.2.)
    ex_entries, ex_end = (
        bucket_tree(Section(upd_path, upd, i), ex_off, ex_size, 0x10)
        if ex_size
        else ([], 0)
    )
    p.ex = []
    plain = plain_bytes = 0
    for k, e in enumerate(ex_entries):
        off, enc, gen = struct.unpack_from("<qB3xI", e, 0)
        p.ex.append((off, gen, enc != EX_NOT_ENCRYPTED))
    p.ex.sort(key=lambda e: e[0])
    for k, (off, _, enc) in enumerate(p.ex):
        if not enc:
            plain += 1
            plain_bytes += (p.ex[k + 1][0] if k + 1 < len(p.ex) else ex_end) - off
    p.ex = p.ex + [(ex_end, None, True)] if ex_size else None
    print(
        f"  BKTR: {len(ex_entries)} AesCtrEx subsections, {plain} plaintext ({plain_bytes} bytes) copied as is"
    )
    ind, virt_end = bucket_tree(p, ind_off, ind_size, 0x14)
    ind = [
        struct.unpack("<qqi", e) for e in ind
    ]  # (virtual offset, physical offset, storage: 0 base / 1 patch)
    starts = [e[0] for e in ind]
    lv_off, lv_size = ivfc_level(p.hdr)

    # In the order of the packages, 1 GB at a time: an update takes from everywhere in its game, and each jump in a
    # compressed one unpacks 16 MB
    with open(dst, "wb") as o:
        for start in range(0, lv_size, 1 << 30):
            pos, end, pieces = (
                lv_off + start,
                lv_off + min(start + (1 << 30), lv_size),
                [],
            )
            while pos < end:
                k = bisect.bisect_right(starts, pos) - 1
                v, phys, storage = ind[k]
                m = min(end, ind[k + 1][0] if k + 1 < len(ind) else virt_end) - pos
                pieces.append((storage, phys + pos - v, pos - lv_off, m))
                pos += m
            for storage, at, to, m in sorted(pieces):
                o.seek(to)
                o.writelines(
                    (p if storage == 1 else b).read(at + done, min(m - done, 8 << 20))
                    for done in range(0, m, 8 << 20)
                )
            print(f"  romfs.bin: {end - lv_off >> 20}/{lv_size >> 20} MB", flush=True)
    return lv_size


def write_pfs(path, nca, i, outdir):
    os.makedirs(outdir, exist_ok=True)
    names = []
    for f in nca.sectionFilesystems[i].files:
        f.seek(0)
        with open(os.path.join(outdir, f._path), "wb") as o:
            o.write(f.read())
        names.append(f._path)
    return names


def romfs_sane(path):
    """A RomFS image starts with its 0x50-byte header (header size, then four table offset/size pairs)."""
    with open(path, "rb") as f:
        h = f.read(0x50)
    if len(h) < 0x50 or struct.unpack_from("<Q", h, 0)[0] != 0x50:
        return False
    size = os.path.getsize(path)
    return all(struct.unpack_from("<Q", h, 8 + 16 * k)[0] < size for k in range(4))


# ------------------------------------------------------------------------------------------------ main


def sanitized_keys(path, workdir):
    """A copy of prod.keys without lines whose value is not whole 16-byte blocks (one bad line makes some tools
    reject the whole file)."""
    out = os.path.join(workdir, "prod.keys")
    with open(path, encoding="utf-8", errors="replace") as f, open(out, "w") as o:
        for line in f:
            if "=" not in line:
                continue
            k, v = (x.strip() for x in line.split("=", 1))
            if v and len(v) % 32 == 0 and all(c in "0123456789abcdefABCDEF" for c in v):
                o.write(f"{k} = {v}\n")
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("keys")
    ap.add_argument("out")
    ap.add_argument("packages", nargs="+")
    ap.add_argument("--keep-ncas", action="store_true")
    ap.add_argument("--no-dlc", action="store_true")
    ap.add_argument("--add", action="store_true")
    args = ap.parse_args()
    out = os.path.abspath(args.out)
    if args.add:
        with open(os.path.join(out, "manifest.json")) as f:
            program = json.load(f)["program"]
    elif os.path.exists(out):
        sys.exit(f"{out} exists: not overwriting")
    part = os.path.join(out, "dlc.part") if args.add else out + ".part"
    work = os.path.join(part, ".work")
    os.makedirs(work, exist_ok=True)
    need = sum(unpacked_size(p, temporary=True) for p in args.packages) * 21 // 20
    free = shutil.disk_usage(os.path.dirname(out)).free
    if free < need:
        sys.exit(f"need about {need >> 30} GB free next to {out}, have {free >> 30} GB")

    from nsz.nut import Keys, Titles

    Keys.load(sanitized_keys(args.keys, work))

    class _T:
        pass

    ncas, pkg_of = [], {}
    for pkg in args.packages:
        ents = list_package(pkg)
        for name, off, size in ents:
            if name.endswith(".tik"):
                with open(pkg, "rb") as f:
                    f.seek(off)
                    b = f.read(size)
                t = _T()
                t.key = b[0x180:0x190].hex()
                Titles.set(b[0x2A0:0x2A8].hex().upper(), t)
        want = [
            e
            for e in ents
            if e[0].endswith((".nca", ".ncz")) and not e[0].endswith(".cnmt.nca")
        ]
        print(f"{os.path.basename(pkg)}: {len(want)} NCAs", flush=True)
        got = copy_out(pkg, want, os.path.join(work, "nca"))
        pkg_of.update((p, pkg) for p in got)
        ncas += got

    from nsz.Fs.Nca import Nca
    from nsz.Fs.Type import Content

    info = []
    for path in ncas:
        n = Nca(path, "rb")
        h = n.header
        bktr = False
        for i, fs in enumerate(n.sectionFilesystems):
            buf = bytes(fs.buffer)
            if buf[0x110:0x114] == b"BKTR":
                bktr = True
        info.append(
            {
                "path": path,
                "pkg": pkg_of.get(path),
                "nca": n,
                "type": h.contentType,
                "title": h.titleId,
                "rights": h.rightsId,
                "bktr": bktr,
                "size": os.path.getsize(path),
                "card": bool(h.isGameCard),
            }
        )
        print(
            f"  {os.path.basename(path)}: {h.contentType} {h.titleId}{' BKTR' if bktr else ''}"
        )

    def add_ons(program):
        return [
            x
            for x in info
            if x["type"] in (Content.PUBLICDATA, Content.DATA)
            and x["title"] != program
            and x["title"].startswith(program[:12])
        ]

    def write_add_on(x):
        d = os.path.join(part, "dlc", x["title"].lower())
        os.makedirs(d, exist_ok=True)
        return write_romfs(x["path"], x["nca"], 0, os.path.join(d, "romfs.bin"))

    if args.add:
        os.makedirs(os.path.join(out, "dlc"), exist_ok=True)
        for x in add_ons(program):
            write_add_on(x)
            ready = os.path.join(out, "dlc", x["title"].lower())
            shutil.rmtree(ready, ignore_errors=True)
            os.rename(os.path.join(part, "dlc", x["title"].lower()), ready)
            print(f"added {x['title']}")
        for x in info:
            x["nca"].close()
        shutil.rmtree(part, ignore_errors=True)
        return

    programs = [x for x in info if x["type"] == Content.PROGRAM]
    base = max(
        (x for x in programs if not x["bktr"]), key=lambda x: x["size"], default=None
    )
    upd = max((x for x in programs if x["bktr"]), key=lambda x: x["size"], default=None)
    if not base:
        sys.exit("no base program NCA (an update alone has no RomFS to patch)")
    man = {
        "program": base["title"],
        "base": os.path.basename(base["path"]),
        "update": os.path.basename(upd["path"]) if upd else None,
        "dlc": {},
    }
    exe_src = upd or base
    names = write_pfs(exe_src["path"], exe_src["nca"], 0, os.path.join(part, "exefs"))
    man["exefs"] = {
        nm: hashlib.sha256(
            Path(os.path.join(part, "exefs", nm)).read_bytes()
        ).hexdigest()
        for nm in names
    }
    print(f"exefs: {', '.join(names)}")
    romfs = os.path.join(part, "romfs.bin")
    if upd:
        man["romfs_size"] = write_patched_romfs(
            base["path"], base["nca"], upd["path"], upd["nca"], 1, romfs
        )
    else:
        man["romfs_size"] = write_romfs(base["path"], base["nca"], 1, romfs)
    if not romfs_sane(romfs):
        sys.exit(
            "romfs.bin does not look like a RomFS image: wrong keys, or a broken patch section"
        )
    controls = [x for x in info if x["type"] == Content.CONTROL]
    if controls:
        # The update's Control NCA wins (its version and icon): the one in the update program's package (an all-in-one
        # XCI has both in one package: the one distributed by download there); NSPs aren't card NCAs, so card alone
        # left the base's control for an NSP base + update.
        c = min(
            controls,
            key=lambda x: (
                not (upd and x["pkg"] == upd["pkg"] and not x["card"]),
                x["card"],
            ),
        )
        os.makedirs(os.path.join(part, "control"), exist_ok=True)
        write_romfs(c["path"], c["nca"], 0, os.path.join(part, "control", "romfs.bin"))
    if not args.no_dlc:
        for x in add_ons(base["title"]):
            man["dlc"][x["title"]] = write_add_on(x)
    with open(os.path.join(part, "manifest.json"), "w") as f:
        json.dump(man, f, indent=1)
    # (Windows: the NCAs stay open in nsz's objects and our Sections until collected)
    for x in info:
        try:
            x["nca"].close()
        except Exception:  # noqa: BLE001, S110 (closed or not, it is done with)
            pass
    info.clear()
    import gc

    gc.collect()
    os.remove(os.path.join(work, "prod.keys"))
    if not args.keep_ncas:
        shutil.rmtree(work, ignore_errors=True)
        if os.path.exists(work):
            print(f"note: could not remove {work} (files in use); delete it by hand")
    # (Windows: a scanner or the indexer can hold a just-written file for a moment: retry rather than fail at the end)
    for i in range(20):
        try:
            os.rename(part, out)
            break
        except PermissionError:
            if i == 19:
                raise
            time.sleep(0.5)
    print(f"unpacked to {out}")


if __name__ == "__main__":
    main()
