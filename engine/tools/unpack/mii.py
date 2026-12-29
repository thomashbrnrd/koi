"""The Mii head models (system data 0100000000000802), from the player's own console system when an emulator holds it, else Koï's own.

Usage: mii.py <prod.keys> <out dir>     writes 0100000000000802.romfs there
"""

import glob
import os
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import miiheads
import nxunpack

TITLE, META = 0x0100000000000802, 1
DONE = "heads-1"  # a game installed before has no such file: app/main.cpp then asks for its heads (count on when they change)
APPS = ("Library/Application Support", "AppData/Roaming", ".config", ".local/share")
SYSTEMS = ("Ryujinx/bis/system", "eden/nand/system")


def archive(header_key):
    """The archive's file: each is <id>.nca, or a folder of that name with the file 00."""
    from nsz.nut.aes128 import AESXTSN

    for app in APPS:
        for system in SYSTEMS:
            for path in glob.glob(
                os.path.join(
                    os.path.expanduser("~"), app, system, "Contents/registered/*.nca"
                )
            ):
                path = os.path.join(path, "00") if os.path.isdir(path) else path
                with open(path, "rb") as f:
                    head = AESXTSN((header_key[:16], header_key[16:])).decrypt(
                        f.read(0x400)
                    )
                if (
                    int.from_bytes(head[0x210:0x218], "little") == TITLE
                    and head[0x205] != META
                ):
                    return path


def write(keys, out_dir):
    miiheads.write(out_dir)
    Path(os.path.join(out_dir, DONE)).write_text("")
    out = os.path.join(out_dir, f"{TITLE:016X}.romfs")
    try:
        with tempfile.TemporaryDirectory() as tmp:
            from nsz.nut import Keys

            Keys.load(nxunpack.sanitized_keys(keys, tmp))
            path = archive(bytes.fromhex(Keys.get("header_key")))
            if not path:
                return
            from nsz.Fs.Nca import Nca

            nca = Nca(path, "rb")
            nxunpack.write_romfs(path, nca, 0, out + ".part")
            nca.close()
        os.replace(out + ".part", out)
    except Exception as problem:  # noqa: BLE001 (a game plays without them)
        print(f"Mii heads: {problem!r}", file=sys.stderr)


if __name__ == "__main__":
    write(*sys.argv[1:])
