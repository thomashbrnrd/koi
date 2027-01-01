"""NSO loader: decompress segments, build the memory image, parse MOD0/dynamic info."""

import struct
import sys
from pathlib import Path

import lz4.block

DT_NULL, DT_NEEDED, DT_PLTRELSZ, DT_HASH, DT_STRTAB, DT_SYMTAB, DT_RELA, DT_RELASZ = (
    0,
    1,
    2,
    4,
    5,
    6,
    7,
    8,
)
DT_STRSZ, DT_JMPREL, DT_RELACOUNT = 10, 23, 0x6FFFFFF9
DT_RELRSZ, DT_RELR, DT_GNU_HASH = 35, 36, 0x6FFFFEF5
R_AARCH64_ABS64, R_AARCH64_GLOB_DAT, R_AARCH64_JUMP_SLOT, R_AARCH64_RELATIVE = (
    257,
    1025,
    1026,
    1027,
)


ARM32 = 0x3436332A  # (a 32-bit game's module made ARM64: a32/a32.c)


class Nso:
    def __init__(self, path):
        raw = Path(path).read_bytes()
        if (
            raw[0x10:0x14] == b"NRO0"
        ):  # an NRO (loaded at run time through nn::ro): uncompressed, segments in place
            self._load_nro(raw)
            return
        assert raw[:4] == b"NSO0", path
        flags = struct.unpack_from("<I", raw, 0xC)[0]
        self.build_id = raw[0x40:0x60].rstrip(b"\0").hex()
        segs = []
        for i in range(3):
            file_off, mem_off, dec_size = struct.unpack_from(
                "<III", raw, 0x10 + i * 0x10
            )
            comp_size = struct.unpack_from("<I", raw, 0x60 + i * 4)[0]
            data = raw[file_off : file_off + comp_size]
            if flags & (1 << i):
                data = lz4.block.decompress(data, uncompressed_size=dec_size)
            segs.append((mem_off, data))
        self.bss_size = struct.unpack_from("<I", raw, 0x3C)[0]
        self.text = (segs[0][0], len(segs[0][1]))
        self.rodata = (segs[1][0], len(segs[1][1]))
        self.data = (segs[2][0], len(segs[2][1]))
        end = segs[2][0] + len(segs[2][1]) + self.bss_size
        self.size = (end + 0xFFF) & ~0xFFF
        img = bytearray(self.size)
        for off, d in segs:
            img[off : off + len(d)] = d
        self.image = img
        self.arm32 = self.u32(8) == ARM32
        if self.arm32:
            self._parse_arm32()
        else:
            self._parse_mod0()

    def _load_nro(self, raw):
        # header at 0x10: magic, version, size, flags, text / ro / data (offset, size), bss size, build ID at 0x40
        (size,) = struct.unpack_from("<I", raw, 0x18)
        seg = [struct.unpack_from("<II", raw, 0x20 + 8 * i) for i in range(3)]
        self.bss_size = struct.unpack_from("<I", raw, 0x38)[0]
        self.build_id = raw[0x40:0x60].rstrip(b"\0").hex()
        self.text, self.rodata, self.data = seg
        self.size = (size + self.bss_size + 0xFFF) & ~0xFFF
        img = bytearray(self.size)
        img[:size] = raw[:size]
        self.image = img
        self.arm32 = False
        self._parse_mod0()

    def u32(self, off):
        return struct.unpack_from("<I", self.image, off)[0]

    def u64(self, off):
        return struct.unpack_from("<Q", self.image, off)[0]

    def _parse_mod0(self):
        mod0 = self.u32(4)
        assert self.image[mod0 : mod0 + 4] == b"MOD0"
        rel = lambda i: mod0 + struct.unpack_from("<i", self.image, mod0 + 4 + i * 4)[0]
        self.dynamic, self.bss_start, self.bss_end = rel(0), rel(1), rel(2)
        self.eh_start, self.eh_end, self.module_obj = rel(3), rel(4), rel(5)
        dyn = {}
        needed = []
        off = self.dynamic
        while True:
            tag, val = self.u64(off), self.u64(off + 8)
            off += 16
            if tag == DT_NULL:
                break
            if tag == DT_NEEDED:
                needed.append(val)
            dyn.setdefault(tag, val)
        self.dyn = dyn
        strtab = dyn.get(DT_STRTAB, 0)
        self.strtab = strtab
        self.needed = [self.cstr(strtab + n) for n in needed]
        # dynsym count from DT_HASH nchain, or from where DT_GNU_HASH's last chain ends (newer SDKs: totk's sdk)
        self.syms = []
        nchain = None
        if DT_HASH in dyn:
            nchain = self.u32(dyn[DT_HASH] + 4)
        elif DT_GNU_HASH in dyn:
            gh = dyn[DT_GNU_HASH]
            nb, symoff, bloom = self.u32(gh), self.u32(gh + 4), self.u32(gh + 8)
            bucket = gh + 16 + bloom * 8
            chain = bucket + 4 * nb
            last = max((self.u32(bucket + 4 * i) for i in range(nb)), default=0)
            if last < symoff:
                nchain = symoff
            else:
                while not self.u32(chain + 4 * (last - symoff)) & 1:
                    last += 1
                nchain = last + 1
        if nchain is not None and DT_SYMTAB in dyn:
            st = dyn[DT_SYMTAB]
            for i in range(nchain):
                o = st + i * 24
                name, info, _other, shndx = struct.unpack_from("<IBBH", self.image, o)
                value, size = struct.unpack_from("<QQ", self.image, o + 8)
                self.syms.append((self.cstr(strtab + name), info, shndx, value, size))
        self.relocs = []
        for base_tag, size_tag in ((DT_RELA, DT_RELASZ), (DT_JMPREL, DT_PLTRELSZ)):
            if base_tag in dyn:
                b, n = dyn[base_tag], dyn[size_tag] // 24
                for i in range(n):
                    r_off, r_info, r_add = struct.unpack_from(
                        "<QQq", self.image, b + i * 24
                    )
                    self.relocs.append(
                        (r_off, r_info & 0xFFFFFFFF, r_info >> 32, r_add)
                    )
        # DT_RELR: packed R_RELATIVEs with the addend in place (even entry: an address; odd: a bitmap of the next 63 words)
        if DT_RELR in dyn:
            nxt = 0
            for i in range(dyn.get(DT_RELRSZ, 0) // 8):
                e = self.u64(dyn[DT_RELR] + i * 8)
                if not e & 1:
                    self.relocs.append((e, R_AARCH64_RELATIVE, 0, self.u64(e)))
                    nxt = e + 8
                else:
                    for b in range(1, 64):
                        if e >> b & 1:
                            o = nxt + (b - 1) * 8
                            self.relocs.append((o, R_AARCH64_RELATIVE, 0, self.u64(o)))
                    nxt += 63 * 8

    def _parse_arm32(self):
        """Its dynamic section is a 32-bit one, in the 32-bit image at K; a function is where its ARM64 code is."""
        _, mod0, _, K, table, words = struct.unpack_from("<6I", self.image)
        self.dynamic, self.bss_start, self.bss_end = (
            mod0 + struct.unpack_from("<i", self.image, mod0 + 4 + i * 4)[0]
            for i in range(3)
        )
        self.eh_start = self.eh_end = self.module_obj = 0
        self.dyn, self.needed, self.syms, self.relocs = {}, [], [], []
        off = self.dynamic
        while (tag := self.u32(off)) != DT_NULL:
            self.dyn.setdefault(tag, self.u32(off + 4))
            off += 8
        self.strtab = K + self.dyn[DT_STRTAB]
        for i in range(self.u32(K + self.dyn[DT_HASH] + 4)):
            name, value, size, info, _other, shndx = struct.unpack_from(
                "<IIIBBH", self.image, K + self.dyn[DT_SYMTAB] + 16 * i
            )
            if shndx and info & 0xF == 2 and value // 4 < words:
                value = self.u32(table + value // 4 * 4) & ~3
            elif shndx:
                value += K
            self.syms.append((self.cstr(self.strtab + name), info, shndx, value, size))

    def cstr(self, off):
        end = self.image.index(b"\0", off)
        return self.image[off:end].decode("utf-8", "replace")

    def imports(self):
        return [s for s in self.syms if s[0] and s[2] == 0]

    def exports(self):
        return [s for s in self.syms if s[0] and s[2] != 0]


if __name__ == "__main__":
    from collections import Counter

    for p in sys.argv[1:]:
        n = Nso(p)
        print(f"== {p}  build {n.build_id[:16]}  image 0x{n.size:x}")
        print(
            f"  text 0x{n.text[0]:x}+0x{n.text[1]:x}  ro 0x{n.rodata[0]:x}+0x{n.rodata[1]:x}  "
            f"data 0x{n.data[0]:x}+0x{n.data[1]:x}  bss 0x{n.bss_size:x}"
        )
        print(
            f"  needed {n.needed}  syms {len(n.syms)}  imports {len(n.imports())}  exports {len(n.exports())}"
        )
        print(f"  relocs {dict(Counter(r[1] for r in n.relocs))}")
