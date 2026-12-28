"""Stand-in for the console's Mii head models (system data 0100000000000802), so that a game needs no firmware dump.

Usage: blankmii.py <out dir>     writes 0100000000000802.romfs there

Mario Kart 8 Deluxe reads the archive at boot and aborts without it. Every texture here is one blank 8x4 image and every
shape one triangle with no area: a Mii's head draws nothing. The layout is seedds/nxnative's (dm/host/hle_mii.c, MIT).
"""
import os
import struct
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import romfs  # noqa: E402

ZEROS = b'\x78\x01\x01\x20\x00\xdf\xff' + bytes(0x20) + b'\x00\x20\x00\x01'  # zlib: 0x20 zero bytes, stored


def model_file(kinds, entries, stride, entry, data_at):
    """The largest size and the alignment of each kind of part, a page each; its entries, all alike; what they share."""
    head = bytes(0xc) + struct.pack('<I', 0x1000) * kinds * 2
    out = head + entry.ljust(stride, b'\0') * entries
    return out.ljust(data_at, b'\0') + ZEROS


def write(out_dir):
    at = 0x2430
    texture = model_file(11, 327, 0x1c, struct.pack('<3I8x2H4B', at, 0x20, len(ZEROS), 8, 4, 0, 1, 0, 0), at)
    at = 0x14de0  # (after the hair and face transforms, left at zero)
    shape = model_file(12, 857, 0x58, struct.pack('<3I24x I16x2I', at, 0x20, len(ZEROS), 8, 0x10, 6), at)
    files = {f'NXTexture{size}{kind}.dat': texture for size in ('Low', 'Mid') for kind in ('Linear', 'SRGB')}
    files |= {'ShapeMid.dat': shape, 'ShapeHigh.dat': shape}
    os.makedirs(out_dir, exist_ok=True)
    with tempfile.TemporaryDirectory() as tmp:
        for name, data in files.items():
            with open(os.path.join(tmp, name), 'wb') as f:
                f.write(data)
        romfs.build(tmp, os.path.join(out_dir, '0100000000000802.romfs'))


if __name__ == '__main__':
    write(sys.argv[1])
