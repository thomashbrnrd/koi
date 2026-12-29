"""Shaders ahead of time, for every game: each graphics stage in the game's own files is found and translated before
the game first draws with it. Design: docs/SHADERS.md.

  python nx.py shaders <title> [--all] [--no-translate]   (nx.py build runs it when its inputs changed)
  --all: scan every RomFS file, not just games/<title>/game.toml [shaders] aot (globs of RomFS paths; default all)

A stage's pak key (runtime64/nvn/shaders.c nx_stage_key) is the content hash of its code - the
bytes the runtime hashes: SPH + instructions up to the compiler constants, then the constants (c1) - and the
component kinds of the attributes it loads (vertex) or the colour targets it writes (fragment). The rest of the draw
state is set at run time (tools/nxshader: specialization constants, the support buffer). So every key can be made from
the game's files:

  1. scan. Files are opened through the common compressions (Yaz0, zstd, LZ4 frames, gzip, zlib) and containers
     (SARC); the program's NSOs always. NVN code is a 0x100-aligned blob: 0x12345678, 44 zero bytes, then an SPH
     (word 0: type 1 or 2, version 3, stage 1-5, type 2 exactly for fragment). Its control section (0x98761234) gives
     +0x6F8 the instructions' length, +0x700 the constants' offset in the blob and +0x6FC their size. Which control
     section goes with which blob is the container's: the adapters (ADAPTERS: nn::gfx BNSH, agl SHAB) read it. A
     file no adapter knows gets every control section of the file that fits a blob (fits(): instructions up to the
     length, zero after them, constants inside the blob, the blob rounded to 0x100 ending at the next one); a spare
     fit only adds an entry no draw looks up.
  2. the manifest, games/<title>/shader_manifest.tsv: one row per stage the runtime was seen drawing with - its code
     hash, the kinds and texture types it was drawn with (the facts the code doesn't hold) and where in the game's
     files it is (no game bytes: it is committed). Rows come from the misses (record()), each located once.
  3. jobs. A stage in the manifest gets its rows' kinds; a stage never seen gets, for each attribute / target it
     uses, the kinds its container's seen stages had there (float when none) - at most 8 variants. A manifest row
     the scanner didn't find but whose location is known is cut from the game's file at that location: it is a
     scanner gap, reported by container (coverage()).
  4. pipeline/shaders.py translates and packs them as it does a miss (the jobs are marked "aot": not facts).

Compute stages are not scanned (their code has no SPH and their key adds the control section's work group); their
misses still go through the runtime's loop. Both backends (Metal, Vulkan) key the stages this way.
"""

import fnmatch
import glob
import gzip
import hashlib
import json
import os
import re
import struct
import sys
import threading
import time
import zlib
from pathlib import Path

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import config

for _d in ("texpipe", "unpack", ""):
    sys.path.insert(0, os.path.join(config.TOOLS, _d))

SCANNER_VERSION = 4  # (bump when what the scan finds changes: nx.py build scans again)
M64 = (1 << 64) - 1
CODE_MAGIC, CTRL_MAGIC = bytes.fromhex("78563412"), bytes.fromhex("34127698")
STAGE_VS, STAGE_FS = 0, 1
SPH_STAGE = {
    1: STAGE_VS,
    5: STAGE_FS,
}  # (SPH word 0 bits 10-13: Ryujinx ShaderStage; 2-4: tessellation, geometry)
NAME = {STAGE_VS: "vs", STAGE_FS: "fs"}
LOCATE_MAX_FILE = 2 << 30  # (locate() reads each RomFS file whole)
MANIFEST_HEAD = (
    "# Shader stages this game was seen drawing with (pipeline/shader_aot.py; rows added by misses, kept sorted).\n"
    "# code hash <TAB> vs|fs <TAB> kinds (JSON: vertex 32 attributes / fragment 8 targets, 0 float 1 sint 2 uint, only\n"
    "# what the stage uses) <TAB> texture types it was drawn with, other than 2D (JSON; Ryujinx asks only for texture\n"
    "# queries, buffers and bindless handles) <TAB> where: <file>[/<inner>...]@<blob\n"
    '# offset>+<constants offset>+<constants size> (hex), "-" not found in the game files\n'
)


# ------------------------------------------------------------------ keys (runtime64/nvn/shaders.c)


def nx_hash(h, b):
    n = len(b) // 8 * 8
    for (w,) in struct.iter_unpack("<Q", b[:n]):
        h ^= w
        h = (h * 0x100000001B3) & M64
        h ^= h >> 29
    for x in b[n:]:
        h ^= x
        h = (h * 0x100000001B3) & M64
    return h


def code_hash(stage, code, c1):
    """nx_code: code is the blob from the SPH on, up to the constants"""
    h = nx_hash(0xCBF29CE484222325 ^ stage, code)
    return nx_hash(h ^ 0xC1, c1) if c1 else h


def sph_mask(stage, code):
    """nx_code: vertex: the attributes the SPH loads; fragment: the targets it writes"""
    w = struct.unpack_from("<20I", code, 0)
    if stage == STAGE_VS:
        return sum(1 << i for i in range(32) if (w[6 + i // 8] >> (i % 8 * 4)) & 0xF)
    return sum(1 << i for i in range(8) if (w[18] >> (i * 4)) & 0xF)


def stage_key(chash, stage, kinds, mask):
    """nx_stage_key"""
    n = 32 if stage == STAGE_VS else 8
    k = bytes(kinds[i] if (mask >> i) & 1 else 0 for i in range(n))
    return nx_hash(((chash * 0x9E3779B97F4A7C15) & M64) ^ (stage + 1), k) or 1


# ------------------------------------------------------------------ 1. scan


def is_code(b, d, align=0x100):
    """An NVN graphics code blob at d: magic, a zero header, a version 3 SPH whose type matches its stage."""
    if (
        d % align
        or d + 0x80 > len(b)
        or b[d : d + 4] != CODE_MAGIC
        or any(b[d + 4 : d + 0x30])
    ):
        return False
    w0 = struct.unpack_from("<I", b, d + 0x30)[0]
    t, ver, st = w0 & 0x1F, (w0 >> 5) & 0x1F, (w0 >> 10) & 0xF
    return t in (1, 2) and ver == 3 and 1 <= st <= 5 and (t == 2) == (st == 5)


def adapter_bnsh(b, ctrls, codes):
    """nn::gfx BNSH (.bfsha, .bnsh, the effect library's .ptcl, ui2d's per-layout __ArchiveShader.bnsh): its
    ResShaderCode holds {u64 pControl, u64 pData}, offsets from the BNSH's start."""
    import numpy as np

    out = set()
    cs, ds = (np.array(sorted(x), dtype=np.uint64) for x in (ctrls, codes))
    for bn in (m.start() for m in re.finditer(b"BNSH", b)):
        if bn % 8:
            continue
        q = np.frombuffer(
            b, dtype="<u8", offset=bn, count=(len(b) - bn) // 8
        )  # (a view)
        at = np.flatnonzero(np.isin(q[:-1], cs[cs >= bn] - np.uint64(bn)))
        for i in at[np.isin(q[at + 1], ds[ds >= bn] - np.uint64(bn))]:
            out.add((bn + int(q[i]), bn + int(q[i + 1])))
    return out


def adapter_shab(b, ctrls, codes):
    """agl SHAB (.sharcb, sead/agl engines): a record {u32 code offset from the header's +0x1C, u32 0, u32 control
    size (0x848 / 0x850), s32 the control section's offset from the record}."""
    if b[:4] != b"BAHS":
        return set()
    out = set()
    base = struct.unpack_from("<I", b, 0x1C)[0]
    w = struct.unpack_from(f"<{len(b) // 4}I", b)
    for i in range(len(w) - 3):
        if w[i + 2] in (0x848, 0x850):
            c = 4 * i + (w[i + 3] ^ 0x80000000) - 0x80000000
            if c in ctrls and base + w[i] in codes:
                out.add((c, base + w[i]))
    return out


def adapter_nxl(b, ctrls, codes):
    """Darksiders' shader library (darksiders2.nsl, 'NXL\\x02'): each program is its control section, at most 0x100 bytes
    later (zeros, or a small record) its code blob, then the compiler's disassembly listing. 'fit' cannot pair these:
    the listing makes a blob longer than its constants. Blobs are 4-byte aligned, so `codes` misses some."""
    if b[:4] != b"NXL\x02":
        return set()
    out = set()
    for c in ctrls:
        d = b.find(CODE_MAGIC, c + 0x800, c + 0x904)
        while d >= 0 and d % 4:
            d = b.find(CODE_MAGIC, d + 1, c + 0x904)
        if d >= 0 and is_code(b, d, 4):
            out.add((c, d))
    return out


ADAPTERS = {
    "bnsh": adapter_bnsh,
    "shab": adapter_shab,
    "nxl": adapter_nxl,
}  # (per engine / container; every game)


def ctrl_shape(b, c):
    length, csize, coff = struct.unpack_from("<III", b, c + 0x6F8)
    return length, coff, csize


def fits(b, d, nxt, length, coff, csize, align=0x100):
    """A control section's shape fits the blob at d (the next blob, or the file's end, at nxt)."""
    end = coff + csize
    if not length or coff < 0x30 + length or d + end > nxt:
        return False
    if nxt < len(b) and (
        nxt - d < end if align < 0x100 else -(-end // 0x100) * 0x100 != nxt - d
    ):
        return False  # (a packed container, loose align: the blob only has to fit before the next)
    return any(b[d + 0x30 + length - 8 : d + 0x30 + length]) and not any(
        b[d + 0x30 + length : d + coff]
    )


def stages_in(b):
    """[(stage, blob offset, constants offset, constants size, adapter)] of the graphics stages in one file's bytes."""
    ctrls = {
        m.start()
        for m in re.finditer(re.escape(CTRL_MAGIC), b)
        if m.start() % 4 == 0 and m.start() + 0x800 <= len(b)
    }
    if not ctrls:
        return []
    codes = sorted(
        m.start()
        for m in re.finditer(re.escape(CODE_MAGIC), b)
        if is_code(b, m.start())
    )
    align = 0x100
    # a container that packs its blobs tighter than 0x100 (Smash's shader archives: 8): the blobs a strict scan drops
    loose = sorted(
        m.start()
        for m in re.finditer(re.escape(CODE_MAGIC), b)
        if is_code(b, m.start(), 8)
    )
    if len(loose) > len(codes):
        codes, align = loose, 8
    cset = set(codes)
    nxt = {
        d: (codes[i + 1] if i + 1 < len(codes) else len(b)) for i, d in enumerate(codes)
    }
    pairs = []
    for name, fn in ADAPTERS.items():
        pairs += [(c, d, name) for c, d in sorted(fn(b, ctrls, cset))]
    if not pairs:
        pairs = [(c, d, "fit") for c in sorted(ctrls) for d in codes]
    out, done = [], set()
    for c, d, how in pairs:
        length, coff, csize = ctrl_shape(b, c)
        stage = SPH_STAGE.get((struct.unpack_from("<I", b, d + 0x30)[0] >> 10) & 0xF)
        if (
            stage is None
            or (d, coff, csize) in done
            or not length
            or coff < 0x30 + length
            or d + coff + csize > len(b)
        ):
            continue
        if how == "fit" and not fits(b, d, nxt[d], length, coff, csize, align):
            continue
        # (an adapter's pair too: the instructions end at the length, zeros up to the constants - agl SHAB records also
        # pair a blob with another stage's control section, whose shorter length cut the code mid-program: Labo's
        # agl_technique_pfx / _lght fragment stages, which Ryujinx's decoder then read past)
        if not any(b[d + 0x30 + length - 8 : d + 0x30 + length]) or any(
            b[d + 0x30 + length : d + coff]
        ):
            continue
        done.add((d, coff, csize))
        out.append((stage, d, coff, csize, how))
    return out


ZSTD_DICTS = {}  # dictionary id -> zstandard.ZstdCompressionDict (the game's own: load_zstd_dicts)


def load_zstd_dicts(rpath):
    """The zstd dictionaries a game ships (totk: Pack/ZsDic.pack.zs, a SARC of *.zsdic; its .zs files name one by id -
    the shaders' .bfsha.zs dictionary 1), into ZSTD_DICTS, once per RomFS image."""
    if ZSTD_DICTS.get("_from") == rpath or not os.path.exists(rpath):
        return
    import nxfmt
    import romfs
    import zstandard

    ZSTD_DICTS["_from"] = rpath
    with open(rpath, "rb") as f:
        for path, off, size in romfs.walk(rpath):
            if not (
                path.endswith(".zsdic")
                or fnmatch.fnmatch(path.lower(), "*zsdic*.pack*")
            ):
                continue
            f.seek(off)
            b = unpack(f.read(size))
            for n, d in nxfmt.sarc_files(b) if b[:4] == b"SARC" else [(path, b)]:
                if n.endswith(".zsdic") and d[:4] == bytes.fromhex("37a430ec"):
                    ZSTD_DICTS[struct.unpack_from("<I", d, 4)[0]] = (
                        zstandard.ZstdCompressionDict(d)
                    )


def unpack(b):
    """b through the common compressions (one level; containers are files_in's)."""
    import nxfmt

    try:
        if b[:4] == b"Yaz0":
            return nxfmt.yaz0_decompress(b)
        if b[:4] == bytes.fromhex("28b52ffd"):
            import zstandard

            did = zstandard.get_frame_parameters(b).dict_id
            if did and did in ZSTD_DICTS:
                return zstandard.ZstdDecompressor(dict_data=ZSTD_DICTS[did]).decompress(
                    b, max_output_size=1 << 31
                )
            return zstandard.ZstdDecompressor().decompress(b, max_output_size=1 << 31)
        if b[:4] == bytes.fromhex("04224d18"):
            import lz4.frame

            return lz4.frame.decompress(b)
        if b[:2] == b"\x1f\x8b":
            return gzip.decompress(b)
        if len(b) > 2 and b[0] == 0x78 and (b[0] << 8 | b[1]) % 31 == 0:
            return zlib.decompress(b)
    except Exception:  # noqa: BLE001, S110 (not that compression after all: the bytes as they are)
        pass
    return b


def scne_files(b):
    """(entry number, bytes) of an NDcube 'SCNE' archive (Super Mario Party's Archive/*.bea): a header with the entry count
    (u64 at 0x20) and a table of record offsets (u64 array at the offset in 0x28); each record is 'ASST', then at +0x10 the
    flags (low 16 bits 2: a zstd frame), +0x14 the stored size, +0x18 the size unpacked, +0x20 the data's file offset.
    Every stage the game draws with lives in these (zstd frames inside, BNSH / code blocks in them), none of it in the clear."""
    if len(b) < 0x48:
        return
    n, tab = struct.unpack_from("<QQ", b, 0x20)
    if n > 1 << 20 or tab + 8 * n > len(b):
        return
    import zstandard

    dec = zstandard.ZstdDecompressor()
    for i, rec in enumerate(struct.unpack_from(f"<{n}Q", b, tab)):
        if rec + 0x28 > len(b) or b[rec : rec + 4] != b"ASST":
            continue
        csz, usz, off = struct.unpack_from("<IQQ", b, rec + 0x14)
        raw = b[off : off + csz]
        try:
            yield (
                i,
                dec.decompress(raw, max_output_size=usz + 16)
                if raw[:4] == ZSTD_MAGIC
                else raw,
            )
        except zstandard.ZstdError:
            continue


def files_in(name, b):
    """(path, bytes) of a file and, through compressions, SARC and SCNE, what it holds - those with NVN code."""
    import nxfmt

    b = unpack(b)
    if b[:4] == b"SARC":
        for n, d in nxfmt.sarc_files(b):
            yield from files_in(f"{name}/{n}", d)
    elif b[:4] == b"SCNE":
        for n, d in scne_files(b):
            yield from files_in(f"{name}/{n}", d)
    elif CODE_MAGIC in b:
        yield name, b


ARC_MIN = (
    2 << 30
)  # a RomFS file this big (Smash's data.arc) is read as zstd frames, in parallel, not whole
ARC_CHUNK = 64 << 20
ZSTD_MAGIC = b"\x28\xb5\x2f\xfd"


def zstd_content_size(buf, i):
    """A zstd frame header's Frame_Content_Size (None: not stored)."""
    if i + 18 > len(buf):
        return None
    fhd = buf[i + 4]
    fcs_flag, single, did = fhd >> 6, (fhd >> 5) & 1, fhd & 3
    p = i + 5 + (0 if single else 1) + (0, 1, 2, 4)[did]
    n = (1 if single else 0, 2, 4, 8)[fcs_flag]
    if not n:
        return None
    v = int.from_bytes(buf[p : p + n], "little")
    return v + 256 if n == 2 else v


_tls = threading.local()


def read_frame(path, at):
    """The decompressed bytes of the zstd frame at file offset `at` (None: not a frame that decodes). Streamed: the
    compressed bytes are read a block at a time until the frame ends, never more than it has."""
    import zstandard

    if getattr(_tls, "path", None) != path:
        _tls.f, _tls.path = open(path, "rb"), path  # noqa: SIM115 (one per thread, for all its frames)
    f = _tls.f
    f.seek(at)
    d = zstandard.ZstdDecompressor().decompressobj()
    out, total = [], 0
    try:
        while not d.eof:
            blk = f.read(1 << 20)
            if not blk:
                return None
            piece = d.decompress(blk)
            total += len(piece)
            if total > (1 << 30):
                return None
            out.append(piece)
    except zstandard.ZstdError:
        return None
    return b"".join(out)


def arc_frames(rpath, off, size, label, workers=None, note=None):
    """(label#<frame offset in the entry>, bytes) for every zstd frame of a big RomFS file (the entry at off, size bytes)
    whose output holds NVN code, in file order. Frames decode on `workers` threads (zstd releases the GIL); `note`
    gets (done bytes, total bytes, frames, hits) about every two seconds."""
    import collections
    import concurrent.futures

    workers = workers or os.cpu_count() or 4

    def task(at):
        data = read_frame(rpath, at)
        return at, (data if data is not None and CODE_MAGIC in data else None)

    last = time.time()
    frames = hits = 0
    pending = collections.deque()

    def drain(limit):
        nonlocal hits, last
        while len(pending) > limit:
            at, data = pending.popleft().result()
            if data is not None:
                hits += 1
                yield f"{label}#{at - off:x}", data
            if note and time.time() - last > 2:
                last = time.time()
                note(at - off, size, frames, hits)

    with concurrent.futures.ThreadPoolExecutor(workers) as ex, open(rpath, "rb") as f:
        pos = 0
        while pos < size:
            f.seek(off + pos)
            buf = f.read(min(ARC_CHUNK, size - pos) + 4)
            i = buf.find(ZSTD_MAGIC)
            while 0 <= i < min(ARC_CHUNK, size - pos):
                frames += 1
                pending.append(ex.submit(task, off + pos + i))
                yield from drain(workers * 2)
                i = buf.find(ZSTD_MAGIC, i + 4)
            pos += ARC_CHUNK
        yield from drain(0)
    if note:
        note(size, size, frames, hits)


def sources(g, scan_all=False, only=None):
    """(name, bytes) of the game's files to scan: RomFS files (game.toml [shaders] aot, or all), then the NSOs.
    only: just these ("romfs:<path>" / "exefs:<name>")."""
    import romfs
    from nso import Nso

    pats = (
        ["*"]
        if scan_all or only is not None
        else g.get("shaders", {}).get("aot", ["*"])
    )
    rpath = os.path.join(g["root"], "romfs.bin")
    load_zstd_dicts(rpath)
    if os.path.exists(rpath):
        ents = [
            e
            for e in romfs.walk(rpath)
            if any(fnmatch.fnmatch(e[0], p) for p in pats)
            and (only is None or "romfs:" + e[0] in only)
        ]
        with open(rpath, "rb") as f:
            for path, off, size in ents:
                if size >= ARC_MIN:

                    def note(done, total, frames, hits, path=path):
                        print(
                            f"  {path}: {done * 100 // total}% ({done >> 20} of {total >> 20} MB, {frames} frames, "
                            f"{hits} with shader code)",
                            flush=True,
                        )

                    print(
                        f"{g['title']}: reading {path} ({size >> 30} GB) as zstd frames on "
                        f"{os.cpu_count()} threads",
                        flush=True,
                    )
                    yield from arc_frames(rpath, off, size, "romfs:" + path, note=note)
                    continue
                f.seek(off)
                yield "romfs:" + path, f.read(size)
    for p in sorted(glob.glob(os.path.join(g["root"], "exefs", "*"))):
        if not p.endswith(".npdm") and (
            only is None or "exefs:" + os.path.basename(p) in only
        ):
            try:
                yield "exefs:" + os.path.basename(p), bytes(Nso(p).image)
            except (AssertionError, struct.error, ValueError):
                pass


def where(path, d, coff, csize):
    return f"{path}@{d:x}+{coff:x}+{csize:x}"


def scan(g, scan_all=False):
    """{(code hash, stage): {"sph", "where": [location...], "how"}}, the blobs saved to build/<title>/shaders/in/."""
    in_dir = os.path.join(g["out"], "shaders", "in")
    os.makedirs(in_dir, exist_ok=True)
    found = {}
    for src, data in sources(g, scan_all):
        for path, b in files_in(src, data):
            for stage, d, coff, csize, how in stages_in(b):
                code, c1 = b[d + 0x30 : d + coff], b[d + coff : d + coff + csize]
                h = f"{code_hash(stage, code, c1):016x}"
                rec = found.get((h, stage))
                if rec is None:
                    rec = found[(h, stage)] = {
                        "sph": sph_mask(stage, code),
                        "where": [],
                        "how": how,
                    }
                    save_blob(in_dir, h, code, c1)
                rec["where"].append(where(path, d, coff, csize))
    return found


def save_blob(in_dir, h, code, c1):
    for ext, blob in ((".bin", code), (".c1", c1)):
        p = os.path.join(in_dir, h + ext)
        if blob and not (os.path.exists(p) and os.path.getsize(p) == len(blob)):
            with open(p, "wb") as f:
                f.write(blob)


def cut(g, locs):
    """{key: (code, c1)} at manifest locations ({key: location}), from the game's files, in one pass."""
    want = {}
    for k, loc in locs.items():
        path, at = loc.rsplit("@", 1)
        want.setdefault(path, []).append((k, *(int(x, 16) for x in at.split("+"))))
    tops = {p.split("/")[0] if p.startswith("exefs:") else p for p in want}
    load_zstd_dicts(os.path.join(g["root"], "romfs.bin"))
    import romfs

    rnames = (
        {"romfs:" + e[0] for e in romfs.walk(os.path.join(g["root"], "romfs.bin"))}
        if os.path.exists(os.path.join(g["root"], "romfs.bin"))
        else set()
    )
    only = {
        next((t[:i] for i in range(len(t), 0, -1) if t[:i] in rnames), t) for t in tops
    }
    out = {}
    # a stage in a frame of a big RomFS file (Smash's data.arc: 'romfs:data.arc#<frame offset>'): decode that one frame
    import romfs as _romfs

    rp = os.path.join(g["root"], "romfs.bin")
    if os.path.exists(rp):
        offs = {"romfs:" + e[0]: e[1] for e in _romfs.walk(rp)}
        for path in [p for p in want if "#" in p and p.split("#")[0] in offs]:
            base, fo = path.rsplit("#", 1)
            data = read_frame(rp, offs[base] + int(fo, 16))
            for k, d, coff, csize in want.pop(path):
                if (
                    data is not None
                    and d + coff + csize <= len(data)
                    and data[d : d + 4] == CODE_MAGIC
                ):
                    out[k] = (
                        data[d + 0x30 : d + coff],
                        data[d + coff : d + coff + csize],
                    )
    # a stage in a RomFS file stored as it is (Smash's 14 GB data.arc): read its few KB where it is, not the whole file
    rpath = os.path.join(g["root"], "romfs.bin")
    if os.path.exists(rpath):
        where = {"romfs:" + e[0]: e[1] for e in romfs.walk(rpath)}
        with open(rpath, "rb") as f:
            for path in [p for p in want if p in where]:
                for k, d, coff, csize in list(want[path]):
                    f.seek(where[path] + d)
                    b = f.read(coff + csize)
                    if len(b) == coff + csize and b[:4] == CODE_MAGIC:
                        out[k] = (b[0x30:coff], b[coff : coff + csize])
                        want[path].remove((k, d, coff, csize))
                if not want[path]:
                    del want[path]
        tops = {p.split("/")[0] if p.startswith("exefs:") else p for p in want}
        only = {
            next((t[:i] for i in range(len(t), 0, -1) if t[:i] in rnames), t)
            for t in tops
        }
        if not want:
            return out
    for src, data in sources(g, only=only):
        for p, b in files_in(src, data):
            for k, d, coff, csize in want.get(p, []):
                if d + coff + csize <= len(b) and b[d : d + 4] == CODE_MAGIC:
                    out[k] = (b[d + 0x30 : d + coff], b[d + coff : d + coff + csize])
    return out


# ------------------------------------------------------------------ 2. the manifest


def manifest_path(g):
    return os.path.join(g["dir"], "shader_manifest.tsv")


def load_manifest(g):
    """{(code hash, stage): [{"kinds", "tex", "where"}]}"""
    rows = {}
    path = manifest_path(g)
    if os.path.exists(path):
        for line in Path(path).read_text().splitlines():
            if line.strip() and not line.startswith("#"):
                h, st, kinds, tex, loc = line.rstrip("\n").split("\t")
                rows.setdefault((h, STAGE_VS if st == "vs" else STAGE_FS), []).append(
                    {"kinds": json.loads(kinds), "tex": json.loads(tex), "where": loc}
                )
    return rows


def save_manifest(g, rows):
    lines = set()
    for (h, st), rl in rows.items():
        for r in rl:
            lines.add(
                "\t".join(
                    (
                        h,
                        NAME[st],
                        json.dumps(r["kinds"], separators=(",", ":")),
                        json.dumps(r["tex"], sort_keys=True, separators=(",", ":")),
                        r["where"],
                    )
                )
                + "\n"
            )
    with open(manifest_path(g), "w") as f:
        f.write(MANIFEST_HEAD + "".join(sorted(lines)))


def seen_stages(sdir, jobs):
    """{(code hash, stage): [{"kinds", "tex"}]} of what runs drew with: stage jobs (Metal misses) and both stages of
    program jobs (Vulkan misses); not the jobs made here."""
    seen = {}
    for j in jobs:
        if j.get("aot"):
            continue
        st = j.get("state") or {}
        for name, stage, kk in (("vs", STAGE_VS, "attr"), ("fs", STAGE_FS, "fout")):
            s = j.get(name)
            if not isinstance(s, dict) or j["kind"] not in ("gfx", name):
                continue
            p = os.path.join(sdir, s["code"])
            if not os.path.exists(p):
                continue
            with open(p, "rb") as f:
                mask = sph_mask(stage, f.read(0x50))
            n = 32 if stage == STAGE_VS else 8
            kinds = [
                k if (mask >> i) & 1 else 0
                for i, k in enumerate((st.get(kk) or [0] * n)[:n])
            ]
            tex = {
                k: v
                for k, v in (s.get("tex") or {}).items()
                if v.get("type", "2d") != "2d" or "norm" in v or v.get("int")
            }
            seen.setdefault((os.path.basename(s["code"])[:16], stage), []).append(
                {"kinds": kinds, "tex": tex}
            )
    return seen


def locate(g, wanted):
    """{(code hash, stage): location} of stages found by content anywhere in the game's files (every RomFS file):
    for misses the scanner missed. wanted: {(code hash, stage): code bytes}."""
    heads = {k: v[:0x80] for k, v in wanted.items()}
    out = {}
    rpath = os.path.join(g["root"], "romfs.bin")
    big = (
        max((e[2] for e in __import__("romfs").walk(rpath)), default=0)
        if os.path.exists(rpath)
        else 0
    )
    if (
        big > LOCATE_MAX_FILE
    ):  # (Smash's data.arc: 14 GB of zstd frames; reading it whole finds nothing a search can see)
        print(
            f"{g['title']}: shaders: not locating: a RomFS file of {big >> 30} GB (limit {LOCATE_MAX_FILE >> 30} GB); "
            "the rows keep their facts, with no location",
            flush=True,
        )
        return out
    for src, data in sources(g, True):
        for path, b in files_in(src, data):
            for k, head in heads.items():
                if k in out:
                    continue
                x = b.find(head)
                while x >= 0:
                    d = x - 0x30
                    code = wanted[k]
                    if d >= 0 and b[x : x + len(code)] == code:
                        c1p = os.path.join(g["out"], "shaders", "in", k[0] + ".c1")
                        c1 = Path(c1p).read_bytes() if os.path.exists(c1p) else b""
                        coff = 0x30 + len(code)
                        if b[d + coff : d + coff + len(c1)] == c1:
                            out[k] = where(path, d, coff, len(c1))
                            break
                    x = b.find(head, x + 1)
            if len(out) == len(heads):
                return out
    return out


def record(g, jobs, found=None):
    """Manifest rows for the stages runs drew with (jobs: the merged job list): their facts, and where they are in
    the game's files (located once: the scan's record, else a search of every file). Returns the rows."""
    sdir = os.path.join(g["out"], "shaders")
    rows = load_manifest(g)
    seen = seen_stages(sdir, jobs)
    if found is None:
        found = load_scan(g)
    new_locs = {}
    for k, facts in seen.items():
        cur = rows.setdefault(k, [])
        loc = next((r["where"] for r in cur if r["where"] != "-"), None)
        if loc is None and k in found:
            loc = found[k]["where"][0]
        if loc is None:
            new_locs[k] = None
        for f in facts:
            same = next((r for r in cur if r["kinds"] == f["kinds"]), None)
            if same is None:
                cur.append(
                    {"kinds": f["kinds"], "tex": dict(f["tex"]), "where": loc or "-"}
                )
            else:
                same["tex"].update(f["tex"])
                if loc and same["where"] == "-":
                    same["where"] = loc
    want = {
        k: Path(os.path.join(sdir, "in", k[0] + ".bin")).read_bytes()
        for k in new_locs
        if os.path.exists(os.path.join(sdir, "in", k[0] + ".bin"))
        and not any(r["where"] != "-" for r in rows[k])
    }
    if want and not os.environ.get(
        "NX_NO_LOCATE"
    ):  # (a search of every file: 2 minutes on a 23 GB game; the rows do without)
        print(
            f"{g['title']}: shaders: locating {len(want)} stages the scan did not find in the game files",
            flush=True,
        )
        for k, loc in locate(g, want).items():
            for r in rows[k]:
                if r["where"] == "-":
                    r["where"] = loc
    save_manifest(g, rows)
    return rows


# ------------------------------------------------------------------ 3. jobs, coverage


def guesses(stage, mask, kinds_at):
    """Kinds lists for a stage never seen: per used location, the kinds its container's stages were seen with."""
    n = 32 if stage == STAGE_VS else 8
    combos = [[0] * n]
    for i in range(n):
        if (mask >> i) & 1:
            combos = [
                c[:i] + [k] + c[i + 1 :]
                for c in combos
                for k in sorted(kinds_at.get(i, {0}))
            ][:8]
    return combos


def container(loc):
    """A location's container file (for grouping): its innermost file name's extension and archive."""
    path = loc.rsplit("@", 1)[0]
    return path.split("/")[-1]


def coverage(found, rows):
    """(report lines, numbers): stages runs drew with vs stages the scan found; the gaps by container."""
    seen = set(rows)
    got = seen & set(found)
    gaps = {}
    for k in sorted(seen - got):
        loc = next((r["where"] for r in rows[k] if r["where"] != "-"), "-")
        gaps.setdefault(
            container(loc) if loc != "-" else "(not in the game files)", []
        ).append(f"{k[0]}.{NAME[k[1]]} {loc}")
    lines = [
        (
            f"stages seen at run time: {len(seen)}; found by the scan: {len(got)} ({100 * len(got) / max(1, len(seen)):.1f}%); "
            f"scanned: {len(found)}"
        )
    ]
    for c, ks in sorted(gaps.items(), key=lambda x: -len(x[1])):
        lines.append(f"  scanner gap: {len(ks)} in {c}")
        lines += [f"    {k}" for k in ks[:10]]
    return lines, {
        "seen": len(seen),
        "found": len(got),
        "scanned": len(found),
        "gaps": sum(len(v) for v in gaps.values()),
    }


def load_scan(g):
    p = os.path.join(g["out"], "shaders", "aot.json")
    if not os.path.exists(p):
        return {}
    d = json.loads(Path(p).read_text())
    return {
        (k.split(".")[0], STAGE_VS if k.endswith(".vs") else STAGE_FS): v
        for k, v in d.get("stages", {}).items()
    }


def inputs_stamp(g):
    """What the scan depends on: the game's files, its scan globs, the scanner."""
    h = hashlib.sha256(
        f"{SCANNER_VERSION} {json.dumps(g.get('shaders', {}), sort_keys=True)}".encode()
    )
    for p in [os.path.join(g["root"], "romfs.bin")] + sorted(
        glob.glob(os.path.join(g["root"], "exefs", "*"))
    ):
        if os.path.exists(p):
            st = os.stat(p)
            h.update(f"{p} {st.st_size} {int(st.st_mtime)}".encode())
    return h.hexdigest()[:16]


def update(g, scan_all=False, translate=True, quiet=False):
    """Scan (unless the last scan is current), merge the manifest, write the jobs, translate and pack."""
    import shaders

    sdir = os.path.join(g["out"], "shaders")
    os.makedirs(os.path.join(sdir, "in"), exist_ok=True)
    spath = os.path.join(sdir, "aot.json")
    stamp = inputs_stamp(g) + ("-all" if scan_all else "")
    cached = json.loads(Path(spath).read_text()) if os.path.exists(spath) else {}
    if cached.get("stamp") == stamp and all(
        os.path.exists(os.path.join(sdir, "in", k.split(".")[0] + ".bin"))
        for k in cached.get("stages", {})
    ):
        found = load_scan(g)
    else:
        found = scan(g, scan_all)
        with open(spath, "w") as f:
            json.dump(
                {
                    "stamp": stamp,
                    "stages": {
                        f"{h}.{NAME[s]}": r for (h, s), r in sorted(found.items())
                    },
                },
                f,
            )
    jpath = os.path.join(sdir, "jobs.jsonl")
    jobs = (
        [json.loads(l) for l in Path(jpath).read_text().splitlines() if l.strip()]
        if os.path.exists(jpath)
        else []
    )
    rows = record(g, jobs, found)

    # stages the manifest knows and the scan didn't find: cut from the game's files at their location
    gap = {
        k: next((r["where"] for r in rl if r["where"] != "-"), None)
        for k, rl in rows.items()
        if k not in found
    }
    gap = {k: loc for k, loc in gap.items() if loc}
    need = {
        k: loc
        for k, loc in gap.items()
        if not os.path.exists(os.path.join(sdir, "in", k[0] + ".bin"))
    }
    for k, got in (cut(g, need) if need else {}).items():
        save_blob(os.path.join(sdir, "in"), k[0], *got)
    for k, loc in gap.items():
        p = os.path.join(sdir, "in", k[0] + ".bin")
        if os.path.exists(p):
            with open(p, "rb") as f:
                found[k] = {
                    "sph": sph_mask(k[1], f.read(0x50)),
                    "where": [loc],
                    "how": "manifest",
                }

    # aot jobs of stages this scan no longer finds (a scanner fix: SCANNER_VERSION) go; the runtime's misses stay
    def scanned(j):
        return (
            os.path.basename(j[j["kind"]]["code"])[:-4],
            STAGE_VS if j["kind"] == "vs" else STAGE_FS,
        ) in found

    kept = [j for j in jobs if not j.get("aot") or scanned(j)]
    if len(kept) < len(jobs):
        with open(jpath, "w") as f:
            f.write("".join(json.dumps(j) + "\n" for j in kept))
        if not quiet:
            print(
                f"{g['title']}: shaders: {len(jobs) - len(kept)} jobs of stages the scan no longer finds dropped",
                flush=True,
            )
        jobs = kept

    kinds_at = {}  # (container, stage) -> {location: {kinds}}
    for k, rl in rows.items():
        for loc in found.get(k, {}).get("where", []):
            for r in rl:
                for i, x in enumerate(r["kinds"]):
                    if x:
                        kinds_at.setdefault((container(loc), k[1]), {}).setdefault(
                            i, {0}
                        ).add(x)
    known = {j["key"] for j in jobs}
    new = []
    ran = [bool(j[j["kind"]].get("native")) for j in jobs if not j.get("aot")]
    native = 2 * sum(ran) > len(
        ran
    )  # (most of what ran: one misread stage is not a Switch 2 title)
    for (h, stage), rec in sorted(found.items()):
        facts = rows.get((h, stage))
        if not facts:
            ka = {}
            for loc in rec["where"]:
                for i, ks in kinds_at.get((container(loc), stage), {}).items():
                    ka.setdefault(i, set()).update(ks)
            facts = [{"kinds": kd, "tex": {}} for kd in guesses(stage, rec["sph"], ka)]
        for f in facts:
            key = f"{stage_key(int(h, 16), stage, f['kinds'], rec['sph']):016x}"
            if key in known:
                continue
            known.add(key)
            name = NAME[stage]
            st = {"code": f"in/{h}.bin", "tex": f["tex"], "img": {}}
            if (
                native
            ):  # (a Switch 2 title: without it its SM86 code was decoded as Maxwell)
                st["native"] = 1
            if os.path.exists(os.path.join(sdir, "in", h + ".c1")):
                st["c1"] = f"in/{h}.c1"
            new.append(
                {
                    "key": key,
                    "kind": name,
                    name: st,
                    "aot": True,
                    "state": {"attr" if stage == STAGE_VS else "fout": f["kinds"]},
                }
            )
    if new:
        with open(jpath, "a") as f:
            f.write("".join(json.dumps(j) + "\n" for j in new))
    lines, nums = coverage(found, rows)
    with open(os.path.join(sdir, "coverage.txt"), "w") as f:
        f.write("\n".join(lines) + "\n")
    if not quiet:
        nvs = sum(1 for s in found if s[1] == STAGE_VS)
        print(
            f"{g['title']}: shaders: {len(found)} stages in the game files ({nvs} vertex, {len(found) - nvs} "
            f"fragment), {len(new)} new jobs",
            flush=True,
        )
        print(
            "\n".join(
                f"{g['title']}: shaders: {l}" if i == 0 else l
                for i, l in enumerate(lines[:30])
            ),
            flush=True,
        )
    if translate:
        shaders.update(g, quiet=quiet)
    with open(
        os.path.join(sdir, "aot.stamp"), "w"
    ) as f:  # (after the pack: a build stopped or failed before it is not current)
        f.write(f"{stamp} {manifest_stamp(g)}\n")
    return nums


def manifest_stamp(g):
    p = manifest_path(g)
    return (
        hashlib.sha256(Path(p).read_bytes()).hexdigest()[:16]
        if os.path.exists(p)
        else "-"
    )


def current(g):
    """The pak was made from these game files, this manifest and this translator (nx.py build: nothing to do)."""
    import shaders

    sdir = os.path.join(g["out"], "shaders")
    sp = os.path.join(sdir, "aot.stamp")
    if not shaders.METAL and not all(
        os.path.exists(p) for p in (sp, os.path.join(sdir, "shaders.pak"))
    ):
        return False
    return (
        os.path.exists(sp)
        and Path(sp).read_text().split()[:2] == [inputs_stamp(g), manifest_stamp(g)]
        and shaders.current(sdir)
    )
