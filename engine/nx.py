"""Koï's engine, from the command line (cut down from nxnative's nx.py: docs/PROVENANCE.md).

python nx.py install <title ID> <package>...   a game's packages -> NX_HOME/game, ready for koi_engine (NX_KEYS: prod.keys)
python nx.py add <game> [<package>...]         what a game already installed lacks: the packages' add-ons, the Mii heads
python nx.py engine                            builds build/engine/koi_engine and build/hub/nxshader/nxxlate
"""

import argparse
import os
import subprocess
import sys
from pathlib import Path

ROOT = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(ROOT, "pipeline"))
import config


def py(*args, **kw):
    return subprocess.run([config.PYTHON, "-E", "-s", *args], **kw, check=False)


def unpack(title, packages, *more):
    keys = config.KEYS
    if not keys or not os.path.exists(keys):
        sys.exit("NX_KEYS: no such file")
    out = os.path.join(config.DATA, title)
    r = py(
        os.path.join(ROOT, "tools", "unpack", "nxunpack.py"),
        keys,
        out,
        *packages,
        *more,
    )
    if r.returncode:
        sys.exit(r.returncode)
    if not more:
        import arm32

        arm32.convert(os.path.join(out, "exefs"), modules(os.path.join(out, "exefs")))
    return out


def modules(exefs):
    """Load order of the modules in exefs: main, subsdk0.., sdk (rtld is not loaded)"""
    subsdk = sorted(n for n in os.listdir(exefs) if n.startswith("subsdk"))
    return [
        n for n in ("main", *subsdk, "sdk") if os.path.exists(os.path.join(exefs, n))
    ]


def module_bases(exefs):
    """Their bases: 4 MB aligned from 0x7000000000 (the runtime64 window), or from a 32-bit game's"""
    import arm32
    from nso import Nso

    out, base = [], 0x7000000000
    if arm32.head(os.path.join(exefs, "main")):
        base = arm32.WINDOW + 0x200000
    for n in modules(exefs):
        out.append((n, base))
        base += arm32.step(Nso(os.path.join(exefs, n)).size)
    return out


def sdk_major(exefs):
    """The NintendoSDK a game was built with (0: not found)."""
    import re

    from nso import Nso

    m = re.search(rb"_nnSdk-(\d+)_", bytes(Nso(os.path.join(exefs, "sdk")).image))
    return int(m[1]) if m else 0


def cmd_new(a):
    gdir = os.path.join(config.GAMES, a.title)
    if os.path.exists(os.path.join(gdir, "game.toml")):
        sys.exit(f"games/{a.title} exists")
    root = os.path.join(config.DATA, a.title)
    if not os.path.exists(os.path.join(root, "exefs")):
        unpack(a.title, a.packages)
    import json

    man = (
        json.loads(Path(os.path.join(root, "manifest.json")).read_text())
        if os.path.exists(os.path.join(root, "manifest.json"))
        else {}
    )
    os.makedirs(gdir, exist_ok=True)
    lines = [
        f"# {a.name or a.title} (title {man.get('program', '?')})",
        f'title = "{a.title}"',
        f'name = "{a.name or a.title}"',
        f'title_id = "{man.get("program", "")}"',
        'save = "save"',
        "# runtime64/hle marks HLE[<hle_title>] that apply (default: the title itself)",
        f'hle_title = "{a.title}"',
        "",
    ]
    if (
        sdk_major(os.path.join(root, "exefs")) > 10
    ):  # (seedds/nxnative: later SDKs want 55.15, or the game makes no device)
        lines += ["[env]", 'NX_NVN_API = "55.15"', ""]
    for n, b in module_bases(os.path.join(root, "exefs")):
        lines += ["[[modules]]", f'name = "{n}"', f"base = {b:#x}"]
    Path(os.path.join(gdir, "game.toml")).write_text(
        "\n".join(lines) + "\n", newline="\n"
    )


def cmd_install(a):
    import nce

    def new(title, packages):
        if os.path.exists(
            os.path.join(config.GAMES, title, "game.toml")
        ):  # (a known game, or a second try)
            return (
                None
                if os.path.exists(os.path.join(config.DATA, title))
                else unpack(title, packages)
            )
        cmd_new(argparse.Namespace(title=title, packages=packages, name=None))

    nce.install(a.title_id, a.packages, new)


def cmd_add(a):
    if a.packages:
        unpack(os.path.join(a.game, "files"), a.packages, "--add")
    sys.path.insert(0, os.path.join(config.TOOLS, "unpack"))
    import mii

    mii.write(config.KEYS, os.path.join(a.game, "sysdata"))


def cmd_engine(a):
    import nce

    print(nce.engine())


def main():
    ap = argparse.ArgumentParser()
    sub = ap.add_subparsers(required=True)
    p = sub.add_parser("install")
    p.add_argument("title_id")
    p.add_argument("packages", nargs="+")
    p.set_defaults(fn=cmd_install)
    p = sub.add_parser("add")
    p.add_argument("game")
    p.add_argument("packages", nargs="*")
    p.set_defaults(fn=cmd_add)
    sub.add_parser("engine").set_defaults(fn=cmd_engine)
    a = ap.parse_args()
    a.fn(a)


if __name__ == "__main__":
    main()
