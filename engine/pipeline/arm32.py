"""A 32-bit game: its code made ARM64 as soon as it is unpacked (tools/a32). From then on it is prepared as any other."""

import os
import struct
import subprocess
from pathlib import Path

import config

WINDOW = 0x7100000000  # (runtime64/rt64.h ARM32_WINDOW: its 4 GB of addresses)
MAGIC = 0x3436332A


def tool():
    exe = os.path.join(config.BUILD, "a32.exe" if os.name == "nt" else "a32")
    src = os.path.join(config.TOOLS, "a32", "a32.c")
    if os.path.exists(src) and (
        not os.path.exists(exe) or os.path.getmtime(exe) < os.path.getmtime(src)
    ):  # (Koï has the program alone)
        os.makedirs(config.BUILD, exist_ok=True)
        subprocess.run(["clang", "-O2", "-o", exe, src], check=True)
    return exe


def head(path):
    """What a converted module's code starts with: nop, MOD0, MAGIC, its 32-bit image, the table, its words. None: not one"""
    with open(path, "rb") as f:
        if f.read(4) != b"NSO0":
            return None
        f.seek(0x10)
        f.seek(struct.unpack("<I", f.read(4))[0])
        h = struct.unpack("<6I", f.read(24))
    return h if h[2] == MAGIC else None


def convert(exefs, order):
    """The modules in place, one after the other from the window's start. Nothing to do for a 64-bit game."""
    if Path(os.path.join(exefs, "main.npdm")).read_bytes()[0xC] & 1 or head(
        os.path.join(exefs, "main")
    ):
        return
    from nso import Nso

    base = WINDOW + 0x200000
    for name in order:
        path = os.path.join(exefs, name)
        subprocess.run([tool(), path, path + ".new", f"{base:x}"], check=True)
        os.replace(path + ".new", path)
        base += step(Nso(path).size)
    if os.path.exists(os.path.join(exefs, "rtld")):  # (32-bit, never loaded)
        os.unlink(os.path.join(exefs, "rtld"))


def step(size):
    """From a module's address to the next one's: the rewritten image (tools/nce) is larger"""
    return (size + 0x3FFFFF) & ~0x3FFFFF
