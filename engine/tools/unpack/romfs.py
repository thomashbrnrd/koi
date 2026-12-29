"""List or extract the files of a RomFS image (data/<title>/romfs.bin).

Usage: romfs.py <romfs.bin> --list [--match GLOB]
       romfs.py <romfs.bin> --extract <out dir> [--match GLOB]
       romfs.py --build <dir> <romfs.bin>   (the reverse: an image of an extracted RomFS)
GLOB matches the path inside the RomFS (e.g. 'data/*.bin', '*.ktsl2stbin'); default: everything.

Layout (switchbrew RomFS): a 0x50-byte header of u64 (header size, then offset/size of the directory hash table,
directory entries, file hash table, file entries, then the file data offset). Directory entry: parent, sibling,
first child dir, first file, hash, name length (u32 each), name. File entry: parent, sibling (u32), data offset,
size (u64), hash, name length (u32), name. 0xFFFFFFFF: none.
"""

import argparse
import fnmatch
import os
import struct
import sys

NONE = 0xFFFFFFFF


def walk(path):
    """[(romfs path, absolute data offset, size)] of every file."""
    with open(path, "rb") as f:
        h = struct.unpack("<10Q", f.read(0x50))
        dir_meta = (h[3], h[4])
        file_meta = (h[7], h[8])
        data_off = h[9]
        f.seek(dir_meta[0])
        dirs = f.read(dir_meta[1])
        f.seek(file_meta[0])
        files = f.read(file_meta[1])
    out = []

    def dname(o):
        ln = struct.unpack_from("<I", dirs, o + 20)[0]
        return dirs[o + 24 : o + 24 + ln].decode("utf-8", "replace")

    def visit(o, prefix):
        _, _, child, fil, _, _ = struct.unpack_from("<6I", dirs, o)
        while fil != NONE:
            _, sib, doff, size, _, ln = struct.unpack_from("<IIQQII", files, fil)
            name = files[fil + 32 : fil + 32 + ln].decode("utf-8", "replace")
            out.append((prefix + name, data_off + doff, size))
            fil = sib
        while child != NONE:
            visit(child, prefix + dname(child) + "/")
            child = struct.unpack_from("<I", dirs, child + 4)[0]

    visit(0, "")
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("romfs")
    ap.add_argument("--list", action="store_true")
    ap.add_argument("--extract")
    ap.add_argument("--match", default="*")
    a = ap.parse_args()
    ents = [e for e in walk(a.romfs) if fnmatch.fnmatch(e[0], a.match)]
    if a.list or not a.extract:
        for p, _, size in ents:
            print(f"{size:12d}  {p}")
        print(
            f"{len(ents)} files, {sum(e[2] for e in ents) / 2**20:.1f} MB",
            file=sys.stderr,
        )
        return
    done = 0
    with open(a.romfs, "rb") as f:
        for i, (p, off, size) in enumerate(ents):
            dst = os.path.join(a.extract, *p.split("/"))
            if os.path.exists(dst) and os.path.getsize(dst) == size:
                continue
            os.makedirs(os.path.dirname(dst), exist_ok=True)
            f.seek(off)
            with open(dst, "wb") as o:
                left = size
                while left:
                    b = f.read(min(left, 16 << 20))
                    o.write(b)
                    left -= len(b)
            done += size
            if (i + 1) % 2000 == 0:
                print(f"  {i + 1}/{len(ents)} files", file=sys.stderr, flush=True)
    print(
        f"extracted {len(ents)} files ({done / 2**20:.1f} MB written) to {a.extract}",
        file=sys.stderr,
    )


def path_hash(parent, name):
    h = parent ^ 123456789
    for c in name:
        h = ((h >> 5) | (h << 27)) & 0xFFFFFFFF
        h ^= c
    return h


def table_count(n):
    if n < 3:
        return 3
    if n < 19:
        return n | 1
    while any(n % p == 0 for p in (2, 3, 5, 7, 11, 13, 17)):
        n += 1
    return n


def build(src, out, tree=None, chunks=None):
    """A RomFS image of the directory src (for dumps that come as an extracted romfs/): the layout hacbrewpack writes -
    file data from 0x200, each 16-aligned, then the directory / file hash tables and entries. The game's nn::fs walks
    the hash tables, so they follow the format exactly (path_hash, table_count). From a container instead of a
    directory: tree is the list below, and chunks(file) reads a file's data (its second item is chunks' own)."""
    dirs = (
        tree or []
    )  # [host path, name bytes, parent index, [child indices], [(name bytes, host path, size)]]

    def scan(host, name, parent):
        i = len(dirs)
        dirs.append([host, name, parent, [], []])
        with os.scandir(host) as it:
            ents = sorted(it, key=lambda e: e.name.encode("utf-8"))
        for e in ents:
            if e.is_file():
                dirs[i][4].append((e.name.encode("utf-8"), e.path, e.stat().st_size))
        for e in ents:
            if e.is_dir():
                dirs[i][3].append(scan(e.path, e.name.encode("utf-8"), i))
        return i

    if not tree:
        scan(src, b"", 0)
    a4 = lambda n: (n + 3) & ~3
    doff, off = [], 0
    for d in dirs:
        doff.append(off)
        off += 0x18 + a4(len(d[1]))
    dir_meta_size = off
    foff, off = {}, 0  # (dir index, file index) -> entry offset
    for di, d in enumerate(dirs):
        for fi, f in enumerate(d[4]):
            foff[di, fi] = off
            off += 0x20 + a4(len(f[0]))
    file_meta_size = off
    data, pos = {}, 0  # file data offsets (from 0x200)
    for di, d in enumerate(dirs):
        for fi, f in enumerate(d[4]):
            data[di, fi] = pos
            pos = (pos + f[2] + 0xF) & ~0xF
    nfiles = len(foff)
    dir_tab, file_tab = [NONE] * table_count(len(dirs)), [NONE] * table_count(nfiles)
    dir_meta, file_meta = bytearray(dir_meta_size), bytearray(file_meta_size)
    for di, d in enumerate(dirs):
        p = doff[d[2]]
        b = path_hash(p, d[1]) % len(dir_tab)
        sib = NONE
        if di:
            kids = dirs[d[2]][3]
            k = kids.index(di)
            sib = doff[kids[k + 1]] if k + 1 < len(kids) else NONE
        struct.pack_into(
            "<6I",
            dir_meta,
            doff[di],
            p,
            sib,
            doff[d[3][0]] if d[3] else NONE,
            foff[di, 0] if d[4] else NONE,
            dir_tab[b],
            len(d[1]),
        )
        dir_meta[doff[di] + 0x18 : doff[di] + 0x18 + len(d[1])] = d[1]
        dir_tab[b] = doff[di]
        for fi, f in enumerate(d[4]):
            o = foff[di, fi]
            fb = path_hash(doff[di], f[0]) % len(file_tab)
            struct.pack_into(
                "<IIQQII",
                file_meta,
                o,
                doff[di],
                foff[di, fi + 1] if fi + 1 < len(d[4]) else NONE,
                data[di, fi],
                f[2],
                file_tab[fb],
                len(f[0]),
            )
            file_meta[o + 0x20 : o + 0x20 + len(f[0])] = f[0]
            file_tab[fb] = o
    meta = (0x200 + pos + 3) & ~3
    dir_tab_b = struct.pack(f"<{len(dir_tab)}I", *dir_tab)
    file_tab_b = struct.pack(f"<{len(file_tab)}I", *file_tab)
    o_dt = meta
    o_dm = o_dt + len(dir_tab_b)
    o_ft = o_dm + len(dir_meta)
    o_fm = o_ft + len(file_tab_b)
    hdr = struct.pack(
        "<10Q",
        0x50,
        o_dt,
        len(dir_tab_b),
        o_dm,
        len(dir_meta),
        o_ft,
        len(file_tab_b),
        o_fm,
        len(file_meta),
        0x200,
    )
    tmp = out + ".tmp"
    # (an interrupted build resumes: the layout is the same every time, so files that end before what is already
    # written stay. Small files are read ahead on a thread pool: dumps hold 100k+ of them (Switch 2 Fire Emblem's
    # Sound/: 216k), and opening each one costs more than reading it.)
    have = os.path.getsize(tmp) if os.path.exists(tmp) else 0
    todo = [
        (0x200 + data[di, fi], f)
        for di, d in enumerate(dirs)
        for fi, f in enumerate(d[4])
        if 0x200 + data[di, fi] + f[2] > have
    ]
    if have:
        print(
            f"  resuming: {nfiles - len(todo)} files already written", file=sys.stderr
        )
    import collections
    from concurrent.futures import ThreadPoolExecutor

    def from_disk(f):
        with open(f[1], "rb") as i:
            while b := i.read(16 << 20):
                yield b

    chunks = chunks or from_disk
    small = lambda f: b"".join(chunks(f)) if f[2] <= 4 << 20 else None

    def ahead(pool):  # (a window of 512 reads in flight)
        q = collections.deque()
        for t in todo:
            q.append((t, pool.submit(small, t[1])))
            if len(q) >= 512:
                t0, fu = q.popleft()
                yield t0[0], t0[1], fu.result()
        for t0, fu in q:
            yield t0[0], t0[1], fu.result()

    with open(tmp, "r+b" if have else "wb") as o, ThreadPoolExecutor(16) as pool:
        o.write(hdr.ljust(0x200, b"\0"))
        for k, (pos, f, blob) in enumerate(ahead(pool)):
            o.seek(pos)
            if blob is not None:
                o.write(blob)
            else:
                for b in chunks(f):
                    o.write(b)
            if (k + 1) % 5000 == 0:
                print(f"  {k + 1}/{len(todo)} files", file=sys.stderr, flush=True)
        o.seek(meta)
        o.write(dir_tab_b + dir_meta + file_tab_b + file_meta)
    os.replace(tmp, out)
    print(
        f"romfs: {len(dirs)} dirs, {nfiles} files, {os.path.getsize(out) / 2**30:.2f} GB -> {out}",
        file=sys.stderr,
    )


if __name__ == "__main__":
    if (
        len(sys.argv) == 4 and sys.argv[1] == "--build"
    ):  # romfs.py --build <dir> <romfs.bin>
        build(sys.argv[2], sys.argv[3])
        sys.exit()
    main()
