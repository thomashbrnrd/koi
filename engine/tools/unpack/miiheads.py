"""Koï's own Mii heads, all computed, for a player without the console's (system data 0100000000000802).

Usage: miiheads.py <out dir>     writes 0100000000000802.romfs there

A Mii is built from a face, a mask over it (where the eyes, brows and mouth are drawn), hair and a nose. Each kind has a
range of entries, one for each look the Mii editor offers. An entry left out draws nothing.
"""

import math
import os
import struct
import sys
import tempfile
import zlib

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import romfs

# Entries of each kind, in the files' order
SHAPES = {
    "beard": 4,
    "face": 12,
    "mask": 12,
    "hat": 132,
    "hat_cap": 132,
    "forehead": 132,
    "forehead_cap": 132,
    "hair": 132,
    "hair_cap": 132,
    "glasses": 1,
    "nose": 18,
    "nose_line": 18,
}
TEXTURES = {
    "cap": 132,
    "eye": 62,
    "brow": 24,
    "beard": 2,
    "wrinkle": 12,
    "makeup": 12,
    "glasses": 20,
    "mole": 2,
    "mouth": 37,
    "mustache": 6,
    "nose_line": 18,
}
HEAD = (0, 27, 1), (27, 29, 25)  # centre and radii
MASK = (0, 30.5), (92, 101)  # what the mask's picture covers: centre and size
SIZE = 128  # of a picture

# The looks, each used by the entries whose place falls on it. The first ones of a console: hair 33 and 12, eye 2, brow 6, mouth 23, nose 1
FACES = [(1, 1), (0.95, 0.9), (1, 1.08), (1, 0.8)]  # width, width of the jaw
HAIR = [  # how low it falls (an angle from the top) in front, at the sides and behind; its thickness; strands of the fringe; buns
    (1.0, 1.75, 2.0, 0.07, 0, ()),  # short
    (0.95, 1.5, 1.8, 0.12, 9, ()),  # spiky
    (1.1, 2.3, 2.5, 0.1, 0, ()),  # bob
    (0.9, 1.7, 2.0, 0.07, 0, ((0, 62, -8, 10),)),  # bun
    (1.05, 2.9, 3.0, 0.09, 5, ()),  # long
    (1.05, 1.8, 2.1, 0.08, 5, ((-31, 38, -8, 10), (31, 38, -8, 10))),  # two buns
    (0.7, 1.45, 1.9, 0.04, 0, ()),  # very short
    (0.85, 1.8, 2.2, 0.2, 0, ()),  # thick
    (0.95, 1.75, 2.1, 0.08, 0, ((0, 30, -33, 11), (0, 15, -36, 8))),  # tail
]
NOSES = [(2.5, 2.2, 2.5), (3.5, 3, 3.5), (3, 4.5, 4), (5, 3.5, 4)]


def ellipsoid(
    centre, radii, across, down, nu=20, nv=14, uv=None, grow=None, straight=False
):
    """Points, normals, picture coordinates and triangles of a part of an ellipsoid: angles from the front, and from the top.
    grow(height from -1 to 1, share of the way down): the width there. straight: no narrower below its middle."""
    points, normals, uvs, triangles = [], [], [], []
    for j in range(nv + 1):
        for i in range(nu + 1):
            a = across[0] + (across[1] - across[0]) * i / nu
            low = down[1](a) if callable(down[1]) else down[1]
            t = down[0] + (low - down[0]) * j / nv
            side = 1 if straight and t > math.pi / 2 else math.sin(t)
            d = side * math.sin(a), math.cos(t), side * math.cos(a)
            wide = grow(d[1], j / nv) if grow else 1
            p = [c + r * x * wide for c, r, x in zip(centre, radii, d)]
            n = [x / r for x, r in zip(d, radii)]
            length = math.hypot(*n)
            points.append(p)
            normals.append([x / length for x in n])
            uvs.append(uv(p) if uv else (i / nu, j / nv))
    for j in range(nv):
        for i in range(nu):
            a = j * (nu + 1) + i
            b = a + nu + 1
            triangles += a, b, a + 1, a + 1, b, b + 1
    return points, normals, uvs, triangles


def together(parts):
    points, normals, uvs, triangles = [], [], [], []
    for p, n, u, t in parts:
        triangles += [k + len(points) for k in t]
        points, normals, uvs = points + p, normals + n, uvs + u
    return points, normals, uvs, triangles


def shape(points, normals, uvs, triangles, hair=False):
    """An entry (but for where its data is) and its data. Hair takes its sheen's direction and strength in place of a picture."""

    def packed(vector, w=0):
        return struct.pack(
            "<I",
            sum((round(x * 511) & 0x3FF) << 10 * k for k, x in enumerate(vector))
            | w << 30,
        )

    streams = {
        0: b"".join(struct.pack("<4e", *p, 1) for p in points),
        1: b"".join(map(packed, normals)),
    }
    if hair:
        streams[3] = b"".join(packed((n[2], 0, -n[0]), 1) for n in normals)
        streams[4] = bytes((0, 255, 0, 255)) * len(points)
    else:
        streams[2] = b"".join(struct.pack("<2e", *uv) for uv in uvs)
    data, at, size = b"", [0] * 5, [0] * 5
    for k, stream in sorted(streams.items()):
        at[k], size[k] = len(data), len(stream)
        data += stream.ljust(-len(stream) % 8 + len(stream), b"\0")
    index = len(data)
    data += struct.pack(f"<{len(triangles)}H", *triangles)
    box = [f(p[k] for p in points) for f in (min, max) for k in range(3)]
    return struct.pack("<12I6f", *at, *size, index, 2 * len(triangles), *box), data


def picture(colour):
    """An entry and its data: a square picture from colour(x, y), both from -1 to 1, y down, in the console's order of blocks."""
    data = bytearray(4 * SIZE * SIZE)
    for y in range(SIZE):
        for x in range(SIZE):
            rgba = colour((2 * x + 1) / SIZE - 1, (2 * y + 1) / SIZE - 1)
            if rgba:
                b, ly = x * 4, y & 7
                at = (
                    (b >> 6) * SIZE // 8 * 512
                    + (y >> 3) * 512
                    + (
                        b & 15
                        | (ly & 1) << 4
                        | (b & 16) << 1
                        | (ly & 6) << 5
                        | (b & 32) << 3
                    )
                )
                data[at : at + 4] = bytes(round(255 * min(1, max(0, v))) for v in rgba)
    return struct.pack("<2I2H4B", 0, 512, SIZE, SIZE, 2, 1, 0, 0), bytes(data)


def inside(distance):
    """How much of a pixel a shape covers, from its distance in the picture's units."""
    return min(1, max(0, 0.5 - distance * SIZE / 2))


def oval(x, y, rx, ry):
    return (math.hypot(x / rx, y / ry) - 1) * min(rx, ry)


def eye(rx, ry, white, lid):
    """white: the share of it around the iris. lid: where the eye is cut, from -1 (open) to 1."""

    def colour(
        x, y
    ):  # green: the white, blue: the color chosen for the eyes, none: black
        edge = lid * ry - y
        a = inside(max(oval(x, y, rx, ry), edge))
        if not a:
            return None
        open_part = (
            inside(max(oval(x, y, rx - 0.07, ry - 0.07), edge + 0.07)) if white else 0
        )
        iris, pupil = (
            inside(oval(x, y, rx * (1 - white), ry * (1 - white * 0.8))),
            inside(oval(x, y, rx * 0.4, ry * 0.4)),
        )
        light = inside(oval(x - rx * 0.25, y + ry * 0.28, rx * 0.2, ry * 0.18))
        return (
            0,
            max(open_part - iris, light),
            max(0, iris - pupil - light) if white else 0,
            a,
        )

    return colour


def smiling(x, y):  # an eye closed by a smile
    a = inside(max(abs(y + 0.1 - 0.8 * x * x) - 0.09, abs(x) - 0.5))
    return (0, 0, 0, a) if a else None


def brow(bend, slope, thick):
    def colour(x, y):
        a = inside(
            max(
                abs(y - bend * x * x - slope * x) - thick * (1 - 0.4 * x * x),
                abs(x) - 0.8,
            )
        )
        return (a,) * 4 if a else None

    return colour


def line(bend, wide, slope=0):  # a closed mouth
    def colour(x, y):
        a = inside(max(abs(y - 0.25 + bend * x * x - slope * x) - 0.07, abs(x) - wide))
        return (a, 0, 0, a) if a else None

    return colour


def laugh(wide, deep):  # an open one, and its teeth
    def colour(x, y):
        a = inside(max(oval(x, y, wide, deep), -y))
        teeth = (
            inside(max(oval(x, y, wide - 0.07, deep - 0.07), 0.06 - y, y - deep * 0.4))
            if a
            else 0
        )
        return (a - teeth, 0, teeth, a) if a else None

    return colour


EYES = [
    eye(0.4, 0.6, 0.3, -1),
    eye(0.24, 0.45, 0, -1),
    eye(0.42, 0.72, 0.36, -1),
    eye(0.45, 0.6, 0.3, -0.25),
    smiling,
    eye(0.3, 0.6, 0, -1),
    eye(0.5, 0.55, 0.4, -0.45),
]
BROWS = [
    brow(0.3, -0.2, 0.1),
    brow(0.5, 0, 0.15),
    brow(0.2, -0.3, 0.12),
    brow(0.15, 0.15, 0.16),
    brow(0.4, -0.1, 0.22),
]
MOUTHS = [
    line(0.1, 0.5),
    laugh(0.6, 0.6),
    line(0.8, 0.45),
    line(0.35, 0.6, 0.2),
    line(-0.4, 0.5),
    line(0.5, 0.7),
    laugh(0.4, 0.45),
]


def file(magic, kinds, stride, made, head, extra=b""):
    """The largest size and the alignment of each kind, an entry for each look, `extra`, then the data."""
    first = 0xC + 8 * len(kinds)
    at = first + stride * sum(kinds.values()) + len(extra)
    at += -at % 16
    entries, data, largest = b"", b"", dict.fromkeys(kinds, 0x1000)
    for kind, count in kinds.items():
        looks = []
        for fields, raw in made[kind]:
            z = zlib.compress(raw, 9)
            looks.append(
                (
                    struct.pack("<3I", at + len(data), len(raw), len(z)) + head + fields
                ).ljust(stride, b"\0")
            )
            data += z.ljust(len(z) + -len(z) % 16, b"\0")
            largest[kind] = max(largest[kind], len(raw) + 0xFFF & ~0xFFF)
        entries += b"".join(looks[i % len(looks)] for i in range(count))
    sizes = struct.pack(
        f"<{2 * len(kinds)}I", *largest.values(), *[0x1000] * len(kinds)
    )
    return (struct.pack("<4s2I", magic, 1, 0) + sizes + entries + extra).ljust(
        at, b"\0"
    ) + data


def hair(front, side, back, thick, strands, buns, cap=False):
    def low(a):  # down to the brow in front, to the neck behind
        at = (
            side
            + (front - side) * max(0, math.cos(a)) ** 1.5
            + (back - side) * max(0, -math.cos(a))
        )
        return (
            at + 0.14 * math.cos(strands * a) * max(0, math.cos(a)) if strands else at
        )

    def grow(height, share):  # the edge of short hair goes into the head
        return (
            0.97
            if share == 1 and side <= 2
            else 1.04
            if cap
            else 1.05 + thick * (1 - share**4)
        )

    around = (-math.pi, math.pi)
    parts = [ellipsoid(*HEAD, around, (0, low), nu=48, grow=grow, straight=side > 2)]
    if not cap:
        parts += [
            ellipsoid(bun[:3], [bun[3]] * 3, around, (0, math.pi), 12, 8)
            for bun in buns
        ]
    return shape(*together(parts), hair=True)


def write(out_dir):
    around = (-math.pi, math.pi)

    def on_mask(p):
        return tuple(
            0.5 + s * (x - c) / size for s, x, c, size in zip((1, -1), p, *MASK)
        )

    def face(wide, jaw, out, *rest, **more):
        return shape(
            *ellipsoid(
                HEAD[0],
                [r * out for r in HEAD[1]],
                *rest,
                grow=lambda height, _: wide * (1 + (jaw - 1) * max(0, -height)),
                **more,
            )
        )

    nothing = [shape([(0, 0, 0)] * 3, [(0, 0, 1)] * 3, [(0, 0)] * 3, [0, 1, 2])]
    made = {kind: nothing for kind in SHAPES}
    made["face"] = [face(*look, 1, around, (0, math.pi)) for look in FACES]
    made["mask"] = [
        face(*look, 1.01, (-1.35, 1.35), (0.5, 2.7), uv=on_mask) for look in FACES
    ]
    made["hair"], made["hair_cap"] = (
        [hair(*look) for look in HAIR],
        [hair(*look, cap=True) for look in HAIR],
    )
    made["nose"] = [
        shape(*ellipsoid((0, 0, 0), radii, around, (0, math.pi), 12, 8))
        for radii in NOSES
    ]
    blank = [picture(lambda x, y: None)]
    pictures = {kind: blank for kind in TEXTURES}
    pictures |= {
        kind: [picture(look) for look in looks]
        for kind, looks in (("eye", EYES), ("brow", BROWS), ("mouth", MOUTHS))
    }
    places = struct.pack("<9f", 0, 0, 0, 0, 24, 25, 0, 0, 0)  # hair, nose, beard
    texture = file(b"NFTR", TEXTURES, 0x1C, pictures, b"")
    shapes = file(b"NFSR", SHAPES, 0x58, made, bytes(4), bytes(132 * 72) + places * 12)
    files = {
        f"NXTexture{size}{kind}.dat": texture
        for size in ("Low", "Mid")
        for kind in ("Linear", "SRGB")
    }
    files |= {"ShapeMid.dat": shapes, "ShapeHigh.dat": shapes}
    os.makedirs(out_dir, exist_ok=True)
    with tempfile.TemporaryDirectory() as tmp:
        for name, data in files.items():
            with open(os.path.join(tmp, name), "wb") as f:
                f.write(data)
        romfs.build(tmp, os.path.join(out_dir, "0100000000000802.romfs"))


if __name__ == "__main__":
    write(sys.argv[1])
