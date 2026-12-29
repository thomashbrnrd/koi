"""Switch game files -> textures: Yaz0 (.szs), SARC, BFRES (its embedded BNTX) and BNTX, swizzled block-linear
surfaces and their BCn / ASTC / plain formats. Only mip 0 (and layer 0 of arrays / cubes) is read: the pipeline
makes its own mips after upscaling.

    iter_textures(path) -> (inner_path, Texture)   for every texture in a file, whatever the nesting

BNTX layout as read by LAS-Randomizer's bntx_editor (third_party/LAS-Randomizer, GPL-3.0); none of its code is used.
"""

import struct
from dataclasses import dataclass

try:
    import numpy as np  # (the texture formats; the containers alone don't need it: pipeline/shader_aot.py)
except ImportError:
    np = None

try:
    import oead  # fast Yaz0 (C++); optional
except ImportError:
    oead = None


# ------------------------------------------------------------------ containers

_yaz0 = None  # (yaz0.c's function; False: it can't be built here)


def _yaz0_native():
    """yaz0.c, built into build/texpipe on first use (as rthash.py's); None without a compiler."""
    global _yaz0
    if _yaz0 is None:
        import ctypes
        import os
        import subprocess

        here = os.path.dirname(os.path.abspath(__file__))
        store = os.environ.get("TEXPIPE_HOME") or os.path.join(
            os.path.dirname(os.path.dirname(here)), "build", "texpipe"
        )
        lib, src = os.path.join(store, "yaz0.dll"), os.path.join(here, "yaz0.c")
        try:
            if (
                not os.path.exists(lib)
                or os.path.exists(src)
                and os.path.getmtime(lib) < os.path.getmtime(src)
            ):  # (Koï has the library alone)
                os.makedirs(store, exist_ok=True)
                subprocess.run(
                    ["clang", "-O2", "-shared", "-o", lib, src],
                    check=True,
                    capture_output=True,
                )
            _yaz0 = ctypes.CDLL(lib).yaz0_unpack
            _yaz0.restype = ctypes.c_size_t
            _yaz0.argtypes = [
                ctypes.c_char_p,
                ctypes.c_size_t,
                ctypes.c_void_p,
                ctypes.c_size_t,
            ]
        except (OSError, subprocess.CalledProcessError):
            _yaz0 = False
    return _yaz0 or None


def yaz0_decompress(b):
    if oead is not None:
        return bytes(oead.yaz0.decompress(b))
    size = struct.unpack_from(">I", b, 4)[0]
    if _yaz0_native():
        import ctypes

        out = ctypes.create_string_buffer(size)
        if _yaz0(bytes(b), len(b), out, size) != size:
            raise ValueError("Yaz0: cut short or invalid")
        return out.raw
    out = bytearray(size)
    src, dst = 16, 0
    n = len(b)
    while dst < size and src < n:
        code = b[src]
        src += 1
        for bit in range(7, -1, -1):
            if dst >= size:
                break
            if code >> bit & 1:
                out[dst] = b[src]
                src += 1
                dst += 1
            else:
                b1, b2 = b[src], b[src + 1]
                src += 2
                dist = ((b1 & 0xF) << 8 | b2) + 1
                cnt = b1 >> 4
                if cnt == 0:
                    cnt = b[src] + 0x12
                    src += 1
                else:
                    cnt += 2
                s = dst - dist
                if dist >= cnt:
                    out[dst : dst + cnt] = out[s : s + cnt]
                else:  # overlapping run: byte by byte
                    for i in range(cnt):
                        out[dst + i] = out[s + i]
                dst += cnt
    return bytes(out)


def sarc_files(b):
    """(name, bytes) of every file in a SARC."""
    e = "<" if b[6:8] == b"\xff\xfe" else ">"
    hdr = struct.unpack_from(e + "H", b, 4)[0]
    data_off = struct.unpack_from(e + "I", b, 0xC)[0]
    sfat = hdr
    sfat_hdr, count = struct.unpack_from(e + "HH", b, sfat + 4)
    nodes = sfat + sfat_hdr
    sfnt = nodes + count * 16
    names = sfnt + struct.unpack_from(e + "H", b, sfnt + 4)[0]
    for i in range(count):
        _, attr, start, end = struct.unpack_from(e + "4I", b, nodes + i * 16)
        if attr >> 24:
            p = names + (attr & 0xFFFF) * 4
            name = b[p : b.index(b"\0", p)].decode("utf-8", "replace")
        else:
            name = f"_{i:04d}"
        yield name, b[data_off + start : data_off + end]


# ------------------------------------------------------------------ formats

# high byte of the BNTX format -> (name, block w, block h, bytes per block)
FORMATS = {
    0x02: ("R8", 1, 1, 1),
    0x07: ("R5G6B5", 1, 1, 2),
    0x09: ("R8G8", 1, 1, 2),
    0x03: ("R4G4B4A4", 1, 1, 2),
    0x05: ("R5G5B5A1", 1, 1, 2),
    0x0B: ("R8G8B8A8", 1, 1, 4),
    0x0C: ("B8G8R8A8", 1, 1, 4),
    0x1A: ("BC1", 4, 4, 8),
    0x1B: ("BC2", 4, 4, 16),
    0x1C: ("BC3", 4, 4, 16),
    0x1D: ("BC4", 4, 4, 8),
    0x1E: ("BC5", 4, 4, 16),
    0x1F: ("BC6H", 4, 4, 16),
    0x20: ("BC7", 4, 4, 16),
}
_ASTC = {
    0x2D: (4, 4),
    0x2E: (5, 4),
    0x2F: (5, 5),
    0x30: (6, 5),
    0x31: (6, 6),
    0x32: (8, 5),
    0x33: (8, 6),
    0x34: (8, 8),
    0x35: (10, 5),
    0x36: (10, 6),
    0x37: (10, 8),
    0x38: (10, 10),
    0x39: (12, 10),
    0x3A: (12, 12),
}
for _k, (_w, _h) in _ASTC.items():
    FORMATS[_k] = (f"ASTC_{_w}x{_h}", _w, _h, 16)
TYPES = {0x01: "UNORM", 0x02: "SNORM", 0x05: "FLOAT", 0x06: "SRGB", 0x0A: "UFLOAT"}


@dataclass
class Texture:
    name: str
    fmt: str  # e.g. 'BC7', 'ASTC_8x8', 'R8G8B8A8'
    ftype: str  # 'UNORM', 'SRGB', 'SNORM', ...
    width: int
    height: int
    layers: int  # array length (6 for a cube)
    mips: int
    comp_sel: tuple  # channel sources (BNTX order: R, G, B, A; 0 = zero, 1 = one, 2..5 = R..A)
    raw: bytes  # mip 0, layer 0, deswizzled (linear blocks)
    stored: bytes = b""  # the whole surface as the game hands it to the GPU (every mip and layer, block-linear):
    # what the runtime hashes on upload (rthash.py), tegra_total_size() bytes
    stored_sizes: tuple = ()  # the sizes it has if the game declares fewer levels (1 .. all): each its own hash
    usage: int = -1  # what the file says it is for (TXTG +0x13)

    @property
    def srgb(self):
        return self.ftype == "SRGB"


def _pow2_round_up(x):
    return 1 << (x - 1).bit_length() if x > 1 else 1


def deswizzle(data, w, h, bw, bh, bpp, tile_mode, bh_log2):
    """Tegra X1 block-linear (or pitch-linear, tile_mode 1) -> rows of blocks."""
    wb, hb = -(-w // bw), -(-h // bh)
    if tile_mode == 1:
        pitch = -(-wb * bpp // 32) * 32
        buf = np.frombuffer(data, np.uint8)
        need = pitch * hb
        if buf.size < need:
            buf = np.pad(buf, (0, need - buf.size))
        return buf[:need].reshape(hb, pitch)[:, : wb * bpp].tobytes()
    if (
        _pow2_round_up(hb) < (1 << bh_log2) * 8
    ):  # small mip 0: the block height shrinks once (as bntx_editor reads it)
        bh_log2 = max(0, bh_log2 - 1)
    gh = 1 << bh_log2
    width_gobs = -(-wb * bpp // 64)
    x = np.arange(wb * bpp, dtype=np.int64)[None, :]
    y = np.arange(hb, dtype=np.int64)[:, None]
    addr = (
        (y // (8 * gh)) * 512 * gh * width_gobs
        + (x // 64) * 512 * gh
        + (y % (8 * gh) // 8) * 512
        + ((x % 64) // 32) * 256
        + ((y % 8) // 2) * 64
        + ((x % 32) // 16) * 32
        + (y % 2) * 16
        + (x % 16)
    )
    buf = np.frombuffer(data, np.uint8)
    top = int(addr.max()) + 1
    if buf.size < top:
        buf = np.pad(buf, (0, top - buf.size))
    return buf[addr].tobytes()


def view(t, img):
    """The texture as its shaders sample it: the channel selectors applied (UI luminance+alpha in BC5 as R,R,R,G,
    one-channel masks as 1,1,1,R, ...). Upscaled and replaced in this form, so a replacement samples with an identity
    swizzle."""
    if not t.comp_sel or tuple(t.comp_sel) == (2, 3, 4, 5):
        return img
    h, w, _ = img.shape
    src = [np.zeros((h, w), np.uint8), np.full((h, w), 255, np.uint8)] + [
        img[..., c] for c in range(4)
    ]
    return np.dstack([src[s] if s < 6 else src[0] for s in t.comp_sel])


def _bc4_signed(raw, w, h, stride, off):
    """Signed BC4 channel (BC4_SNORM, or one half of BC5_SNORM: blocks of `stride` bytes, this channel at `off`) ->
    uint8 (h, w), -1..1 mapped to 0..255 (128 = 0)."""
    wb, hb = -(-w // 4), -(-h // 4)
    blk = np.frombuffer(raw, np.uint8)[: wb * hb * stride].reshape(-1, stride)[
        :, off : off + 8
    ]
    e0 = blk[:, 0].view(np.int8).astype(np.float32).clip(-127, 127)
    e1 = blk[:, 1].view(np.int8).astype(np.float32).clip(-127, 127)
    bits = np.zeros(len(blk), np.uint64)
    for k in range(6):
        bits |= blk[:, 2 + k].astype(np.uint64) << np.uint64(8 * k)
    idx = np.stack(
        [(bits >> np.uint64(3 * i)) & np.uint64(7) for i in range(16)], 1
    ).astype(np.int64)
    pal = np.empty((len(blk), 8), np.float32)
    pal[:, 0], pal[:, 1] = e0, e1
    big = e0 > e1
    for i in range(1, 7):
        pal[:, 1 + i] = np.where(big, ((7 - i) * e0 + i * e1) / 7, 0)
    for i in range(1, 5):
        pal[:, 1 + i] = np.where(big, pal[:, 1 + i], ((5 - i) * e0 + i * e1) / 5)
    pal[:, 6] = np.where(big, pal[:, 6], -127)
    pal[:, 7] = np.where(big, pal[:, 7], 127)
    v = (
        np.take_along_axis(pal, idx, 1)
        .reshape(hb, wb, 4, 4)
        .transpose(0, 2, 1, 3)
        .reshape(hb * 4, wb * 4)
    )
    return ((v / 127 * 0.5 + 0.5) * 255 + 0.5).clip(0, 255).astype(np.uint8)[:h, :w]


def _bc1_punch(raw, w, h):
    """(h, w) bool: the BC1 texels a GPU reads as transparent black - index 3 of a block whose colour0 <= colour1
    (3-colour mode). texture2ddecoder decodes them opaque: cut-out textures (Mario Kart 8 Deluxe's crowds) lost their
    holes, and the upscaled pack drew them as dark squares."""
    nbx, nby = (w + 3) // 4, (h + 3) // 4
    b = np.frombuffer(raw, np.uint8, nbx * nby * 8).reshape(nby, nbx, 8)
    c0 = b[..., 0].astype(np.uint16) | (b[..., 1].astype(np.uint16) << 8)
    c1 = b[..., 2].astype(np.uint16) | (b[..., 3].astype(np.uint16) << 8)
    bits = b[..., 4:8].copy().view("<u4")[..., 0]  # (nby, nbx): 16 two-bit indices
    idx = (
        bits[..., None] >> (2 * np.arange(16, dtype=np.uint32))
    ) & 3  # (nby, nbx, 16), texel i of the block
    m = (idx == 3) & (c0 <= c1)[..., None]
    m = m.reshape(nby, nbx, 4, 4).transpose(0, 2, 1, 3).reshape(nby * 4, nbx * 4)
    return m[:h, :w]


def decode(t):
    """RGBA uint8 array (h, w, 4) of a texture's mip 0 (its stored channels), or None for a format this doesn't
    read."""
    import texture2ddecoder as td

    w, h, f = t.width, t.height, t.fmt
    a = None
    if t.ftype == "SNORM" and f in ("BC4", "BC5"):
        r = _bc4_signed(t.raw, w, h, 8 if f == "BC4" else 16, 0)
        g = _bc4_signed(t.raw, w, h, 16, 8) if f == "BC5" else r
        return np.dstack(
            [r, g, np.zeros_like(r) if f == "BC5" else r, np.full_like(r, 255)]
        )
    if f.startswith("ASTC_"):
        bw, bh = map(int, f[5:].split("x"))
        a = td.decode_astc(t.raw, w, h, bw, bh)
    elif f in ("BC1", "BC3", "BC4", "BC5", "BC6H", "BC7"):
        fn = {
            "BC1": td.decode_bc1,
            "BC3": td.decode_bc3,
            "BC4": td.decode_bc4,
            "BC5": td.decode_bc5,
            "BC6H": td.decode_bc6,
            "BC7": td.decode_bc7,
        }[f]
        a = fn(t.raw, w, h)
    if a is not None:  # texture2ddecoder: BGRA
        bgra = np.frombuffer(a, np.uint8).reshape(h, w, 4)
        img = bgra[..., [2, 1, 0, 3]].copy()
        if f == "BC4":
            img[..., 1] = img[..., 2] = img[..., 0]
            img[..., 3] = 255
        if f == "BC1":
            img[_bc1_punch(t.raw, w, h)] = 0
        return img
    p = np.frombuffer(t.raw, np.uint8)
    n = w * h
    if f == "R8G8B8A8":
        return p[: n * 4].reshape(h, w, 4).copy()
    if f == "B8G8R8A8":
        return p[: n * 4].reshape(h, w, 4)[..., [2, 1, 0, 3]].copy()
    if f == "R8":
        r = p[:n].reshape(h, w)
        return np.dstack([r, r, r, np.full_like(r, 255)])
    if f == "R8G8":
        rg = p[: n * 2].reshape(h, w, 2)
        return np.dstack(
            [
                rg[..., 0],
                rg[..., 1],
                np.zeros_like(rg[..., 0]),
                np.full_like(rg[..., 0], 255),
            ]
        )
    if f == "R5G6B5":
        v = p[: n * 2].view("<u2").reshape(h, w).astype(np.uint32)
        r, g, b = (v & 31) * 255 // 31, (v >> 5 & 63) * 255 // 63, (v >> 11) * 255 // 31
        return np.dstack([r, g, b, np.full_like(r, 255)]).astype(np.uint8)
    if f == "R4G4B4A4":
        v = p[: n * 2].view("<u2").reshape(h, w).astype(np.uint32)
        return np.dstack([(v >> s & 15) * 17 for s in (0, 4, 8, 12)]).astype(np.uint8)
    if f == "R5G5B5A1":
        v = p[: n * 2].view("<u2").reshape(h, w).astype(np.uint32)
        r, g, b = ((v >> s & 31) * 255 // 31 for s in (0, 5, 10))
        return np.dstack([r, g, b, (v >> 15) * 255]).astype(np.uint8)
    return None


# ------------------------------------------------------------------ BNTX

_TEXINFO = struct.Struct("<2B4H2x2I3i3I20x3IB3x8q")


def bntx_textures(b):
    count = struct.unpack_from("<I", b, 0x24)[0]
    info_ptrs = struct.unpack_from("<q", b, 0x28)[0]
    for i in range(count):
        brti = struct.unpack_from("<q", b, info_ptrs + 8 * i)[0]
        if b[brti : brti + 4] != b"BRTI":
            continue
        (
            _flags,
            dim,
            tile_mode,
            _swz,
            mips,
            _samples,
            fmt,
            _access,
            w,
            h,
            _depth,
            layers,
            layout,
            _layout2,
            image_size,
            _align,
            comp_sel,
            _img_dim,
            name_addr,
            _parent,
            ptrs,
            *_rest,
        ) = _TEXINFO.unpack_from(b, brti + 0x10)
        n = struct.unpack_from("<H", b, name_addr)[0]
        name = b[name_addr + 2 : name_addr + 2 + n].decode("utf-8", "replace")
        hi, lo = fmt >> 8, fmt & 0xFF
        if hi not in FORMATS:
            yield Texture(
                name, f"0x{fmt:04x}", TYPES.get(lo, "?"), w, h, layers, mips, (), b""
            )
            continue
        fname, bw, bh, bpp = FORMATS[hi]
        first = struct.unpack_from("<q", b, ptrs)[0]
        data = b[first : first + image_size]
        if (
            layers > 1
        ):  # layers follow each other, each with its own mips: keep the first
            data = data[: image_size // layers]
        raw = deswizzle(data, w, h, bw, bh, bpp, tile_mode, layout & 7)
        d3 = _depth if dim == 3 else 1
        sizes = tuple(
            tegra_total_size(w, h, d3, lv, max(1, layers), bw, bh, bpp)
            for lv in range(1, max(1, mips) + 1)
        )
        total = sizes[-1]
        stored = b[first : first + total]
        if len(stored) < total:
            stored += bytes(total - len(stored))
        yield Texture(
            name,
            fname,
            TYPES.get(lo, "?"),
            w,
            h,
            max(1, layers),
            mips,
            tuple(comp_sel >> (8 * k) & 0xFF for k in range(4)),
            raw,
            stored,
            sizes,
        )


# ------------------------------------------------------------------ the runtime's storage size


def _div_up(a, b):
    return (a + b - 1) // b


def tegra_total_size(w, h, d, levels, layers, bw, bh, bpb):
    """Bytes of a block-linear texture with every level and layer, as runtime64/nvn/tegra.c tegra_total_size() counts
    them (default block height for the height, levels shrinking theirs, layers aligned to a level-0 block)."""
    hb0 = _div_up(h, bh)
    gobs = _div_up(hb0, 8)
    bh_log2 = 0
    while (1 << bh_log2) < gobs and bh_log2 < 4:
        bh_log2 += 1
    bd_log2 = 0
    if d > 1:
        while (1 << bd_log2) < d and bd_log2 < 5:
            bd_log2 += 1
        if hb0 <= 16:
            bh_log2 = 0
    size = 0
    for lv in range(max(1, levels)):
        lw, lh, ld = max(1, w >> lv), max(1, h >> lv), max(1, d >> lv)
        wb, hb = _div_up(lw, bw), _div_up(lh, bh)
        b = bh_log2
        while b > 0 and (8 << (b - 1)) >= hb:
            b -= 1
        z = bd_log2
        while z > 0 and (1 << (z - 1)) >= ld:
            z -= 1
        size += (
            _div_up(wb * bpb, 64)
            * 512
            * (1 << b)
            * (1 << z)
            * _div_up(hb, 8 << b)
            * _div_up(ld, 1 << z)
        )
    if layers > 1:
        blk = 512 << bh_log2
        size = _div_up(size, blk) * blk
    return size * layers


# ------------------------------------------------------------------ NUTEXB (Smash Ultimate's textures, in data.arc)
# [surface: every mip and layer, block-linear][mip sizes: 0x40 per layer][footer 0x70: ' XNT', name (0x40), width,
# height, depth, format (u32), 4, mips, alignment, layers, surface size, ' XET', version 1.2]. The surface is what the
# game hands the GPU, laid out with the default block height (tegra_total_size).

NUTEXB_FORMATS = {
    0x0100: ("R8", "UNORM"),
    0x0400: ("R8G8B8A8", "UNORM"),
    0x0405: ("R8G8B8A8", "SRGB"),
    0x0450: ("B8G8R8A8", "UNORM"),
    0x0455: ("B8G8R8A8", "SRGB"),
    0x0480: ("BC1", "UNORM"),
    0x0485: ("BC1", "SRGB"),
    0x0490: ("BC2", "UNORM"),
    0x0495: ("BC2", "SRGB"),
    0x04A0: ("BC3", "UNORM"),
    0x04A5: ("BC3", "SRGB"),
    0x0180: ("BC4", "UNORM"),
    0x0185: ("BC4", "SNORM"),
    0x0280: ("BC5", "UNORM"),
    0x0285: ("BC5", "SNORM"),
    0x04D7: ("BC6H", "UFLOAT"),
    0x04E0: ("BC7", "UNORM"),
    0x04E5: ("BC7", "SRGB"),
    0x0434: ("R32G32B32A32", "FLOAT"),
}
_BLOCKS = {
    "R8": (1, 1, 1),
    "R8G8B8A8": (1, 1, 4),
    "B8G8R8A8": (1, 1, 4),
    "R32G32B32A32": (1, 1, 16),
    "BC1": (4, 4, 8),
    "BC4": (4, 4, 8),
    "BC2": (4, 4, 16),
    "BC3": (4, 4, 16),
    "BC5": (4, 4, 16),
    "BC6H": (4, 4, 16),
    "BC7": (4, 4, 16),
}
NUTEXB_TAIL = b" XET\x01\x00\x02\x00"


def is_nutexb(b):
    return len(b) >= 0xB0 and b[-8:] == NUTEXB_TAIL and b[-0x70:-0x6C] == b" XNT"


def nutexb_texture(b):
    ft = len(b) - 0x70
    name = b[ft + 4 : ft + 0x44].split(b"\0")[0].decode("utf-8", "replace")
    w, h, d, fmt, _, mips, _align, layers, size = struct.unpack_from(
        "<9I", b, ft + 0x44
    )
    if fmt not in NUTEXB_FORMATS:
        return Texture(name, f"nutexb_0x{fmt:04x}", "?", w, h, layers, mips, (), b"")
    fname, ftype = NUTEXB_FORMATS[fmt]
    bw, bh, bpb = _BLOCKS[fname]
    surface = b[:size]
    sizes = tuple(
        tegra_total_size(w, h, d, lv, max(1, layers), bw, bh, bpb)
        for lv in range(1, max(1, mips) + 1)
    )
    stored = surface[: sizes[-1]]
    if len(stored) < sizes[-1]:
        stored += bytes(sizes[-1] - len(stored))
    raw = b""
    if d <= 1 and fname not in (
        "BC6H",
        "R32G32B32A32",
        "BC2",
    ):  # (HDR stays: no 8-bit image to upscale)
        gobs = _div_up(_div_up(h, bh), 8)
        bh_log2 = 0
        while (1 << bh_log2) < gobs and bh_log2 < 4:
            bh_log2 += 1
        raw = deswizzle(surface, w, h, bw, bh, bpb, 0, bh_log2)
    return Texture(
        name, fname, ftype, w, h, max(1, layers), mips, (2, 3, 4, 5), raw, stored, sizes
    )


def _bntx_size(b, at):
    if b[at + 4 : at + 8] != b"\0\0\0\0" or b[at + 0xC : at + 0xE] != b"\xff\xfe":
        return 0
    return struct.unpack_from("<I", b, at + 0x1C)[0]


# ------------------------------------------------------------------ walking

# ------------------------------------------------------------------ TXTG (Tears of the Kingdom's TexToGo/*.txtg)
# A 0x50-byte header ("6PK0" at +4): width, height, layers at +8, levels at +0xE, what it is for at +0x13 (1 colour, 4 and
# 10 normal maps, 0 / 3 / 6 data), the channel selectors at +0x14, the format at +0x3C. Then one (layer u16, level u8, 1)
# per surface, one (size u32, 6) per surface, and the surfaces: a zstd frame each, block-linear, largest first.
_TXTG_FORMATS = {2: "BC1", 5: "BC3", 6: "BC4", 7: "BC5"}
_TXTG_SEL = {
    0: 2,
    1: 3,
    2: 4,
    3: 5,
    4: 0,
    5: 1,
    8: 2,
    9: 3,
    10: 4,
}  # (to BNTX's; 8..10: R, G, B read as sRGB)


def is_txtg(b):
    return b[4:8] == b"6PK0"


def _block_height_log2(hb):
    """The block height NVN picks for a surface hb blocks tall: the GOBs it spans, a power of two, 16 at most."""
    g = 0
    while g < 4 and (8 << g) < hb:
        g += 1
    return g


def txtg_texture(b, name, level=0):
    """The texture of a TXTG file, its `level` as mip 0 (tools/texpipe/srbench.py: a lower level is the same picture
    at a fraction of the size, with the same block compression)."""
    import zstandard

    hsize = struct.unpack_from("<H", b, 0)[0]
    w, h, layers = struct.unpack_from("<HHH", b, 8)
    mips = b[0xE]
    fmt = _TXTG_FORMATS.get(b[0x3C])
    if fmt is None:
        return None
    n = mips * layers
    sizes = [struct.unpack_from("<I", b, hsize + n * 4 + i * 8)[0] for i in range(n)]
    at = hsize + n * 12 + sum(sizes[:level])
    surface = (
        zstandard.ZstdDecompressor()
        .decompressobj()
        .decompress(b[at : at + sizes[level]])
    )
    w, h = max(w >> level, 1), max(h >> level, 1)
    bpb = 8 if fmt in ("BC1", "BC4") else 16
    raw = deswizzle(surface, w, h, 4, 4, bpb, 0, _block_height_log2(-(-h // 4)))
    sel = tuple(_TXTG_SEL.get(c, 2 + i) for i, c in enumerate(b[0x14:0x18]))
    # (stored: level 0 alone, what the runtime hashes under NX_TEXPACK_LEVEL0)
    return Texture(
        name,
        fmt,
        "SRGB" if b[0x14] >= 8 else "UNORM",
        w,
        h,
        layers,
        mips - level,
        sel,
        raw,
        surface,
        (len(surface),),
        usage=b[0x13],
    )


def iter_blob(b, path):
    if b[:4] == b"Yaz0":
        b = yaz0_decompress(b)
    if is_txtg(b):
        t = txtg_texture(b, path.rsplit("/", 1)[-1].rsplit(".txtg", 1)[0])
        if t:
            yield path, t
        return
    if is_nutexb(b):
        yield path, nutexb_texture(b)
        return
    if b[:4] == b"SARC":
        for name, sub in sarc_files(b):
            yield from iter_blob(sub, f"{path}/{name}")
        return
    if b[:4] == b"BNTX":
        n = _bntx_size(b, 0)
        if n:
            for t in bntx_textures(b[:n]):
                yield path, t
        return
    if (
        b[:4] == b"FRES"
    ):  # Switch BFRES: textures sit in an embedded BNTX (its external files)
        at = b.find(b"BNTX\0\0\0\0")
        while at >= 0:
            n = _bntx_size(b, at)
            if n:
                for t in bntx_textures(b[at : at + n]):
                    yield path, t
                at = b.find(b"BNTX\0\0\0\0", at + n)
            else:
                at = b.find(b"BNTX\0\0\0\0", at + 4)


def iter_textures(file_path, rel):
    with open(file_path, "rb") as f:
        b = f.read()
    yield from iter_blob(b, rel)
