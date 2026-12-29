"""build/<title>/manifest.json: what nxhub (hub/nxhub.c) shows on a game's card, written next to the exe after a build.

Name, publisher and version come from the game's control.nacp, the icon from its icon_<language>.dat (a JPEG),
both in data/<title>/control/romfs.bin. Flat string fields only (nxhub reads them with a small scanner); paths are
relative to the manifest's folder.
"""

import json
import os
import sys
from pathlib import Path

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import config

sys.path.insert(0, os.path.join(config.TOOLS, "unpack"))
import romfs

# NACP title entries (0x300 each: name 0x200, publisher 0x100), in this language order
LANGS = [
    "AmericanEnglish",
    "BritishEnglish",
    "Japanese",
    "French",
    "German",
    "LatinAmericanSpanish",
    "Spanish",
    "Italian",
    "Dutch",
    "CanadianFrench",
    "Portuguese",
    "Russian",
    "Korean",
    "TraditionalChinese",
    "SimplifiedChinese",
    "BrazilianPortuguese",
]
PREFER = [
    "SimplifiedChinese",
    "TraditionalChinese",
    "AmericanEnglish",
    "BritishEnglish",
    "Japanese",
]


def _cstr(b):
    return b.split(b"\0", 1)[0].decode("utf-8", "replace").strip()


def read_control(root):
    """-> (names {language: (name, publisher)}, display version, {language: icon JPEG bytes}); empty without control."""
    img = os.path.join(root, "control", "romfs.bin")
    if not os.path.exists(img):
        return {}, "", {}
    files = {p: (off, size) for p, off, size in romfs.walk(img)}
    names, version, icons = {}, "", {}
    with open(img, "rb") as f:
        if "control.nacp" in files:
            off, size = files["control.nacp"]
            f.seek(off)
            nacp = f.read(size)
            for i, lang in enumerate(LANGS):
                e = nacp[i * 0x300 : (i + 1) * 0x300]
                if _cstr(e[:0x200]):
                    names[lang] = (_cstr(e[:0x200]), _cstr(e[0x200:]))
            version = _cstr(nacp[0x3060:0x3070])
        for p, (off, size) in files.items():
            if p.startswith("icon_") and p.endswith(".dat"):
                f.seek(off)
                icons[p[5:-4]] = f.read(size)
    return names, version, icons


def _pick(d):
    return next((d[l] for l in PREFER if l in d), next(iter(d.values()), None))


def _icon_4x(src, dst):
    """icon@4x.png next to icon.jpg (for 4K screens: nxhub's large tiles), made once with texpipe's venv and model
    (tools/texpipe/icon.py); False where there is none (that machine has no texpipe: nxhub shows the 256x256 one)."""
    if os.path.exists(dst) and os.path.getmtime(dst) >= os.path.getmtime(src):
        return True
    venv = os.path.join(
        config.ROOT,
        "build",
        "texpipe",
        "venv",
        "Scripts" if os.name == "nt" else "bin",
        "python.exe" if os.name == "nt" else "python",
    )
    model = os.path.join(
        config.ROOT, "build", "texpipe", "models", "4xHDcube3_500k.pth"
    )
    if not (os.path.exists(venv) and os.path.exists(model)):
        return False
    import subprocess

    r = subprocess.run(
        [venv, os.path.join(config.TOOLS, "texpipe", "icon.py"), src, dst],
        capture_output=True,
        text=True,
        check=False,
    )
    if r.returncode:
        print(f"icon@4x: {src}: failed\n{r.stderr[-2000:]}")
    return r.returncode == 0 and os.path.exists(dst)


def write(g):
    """Write build/<title>/manifest.json (and icon.jpg) for a built game; False if there is no exe yet."""
    if not os.path.exists(g["exe"]):
        return False
    names, version, icons = read_control(g["root"])
    name, publisher = _pick(names) or (g.get("name", g["title"]), "")
    en = names.get(
        "AmericanEnglish", names.get("BritishEnglish", (g.get("name", g["title"]), ""))
    )[0]
    m = {
        "title": g["title"],
        "name": name,
        "name_en": en,
        "publisher": publisher,
        "version": version,
        "title_id": g.get("title_id", ""),
        "exe": os.path.basename(g["exe"]),
        # (the player's working folder: build.sync_playdir; the exe enters it itself too, os_enter_rundir)
        "rundir": os.path.relpath(g["playdir"], g["out"]).replace("\\", "/"),
        # game.toml [env] as "NAME=value" lines: nxhub starts the game with them, as nx.py play does
        "env": "\n".join(f"{k}={v}" for k, v in (g.get("env") or {}).items()),
        # the player's save, as nx.py play (player_save): nxhub backs it up before each start and plays on it
        "save": os.path.abspath(os.path.join(config.SAVES, g["title"], "save")),
    }
    icon = _pick(icons)
    if icon:
        path = os.path.join(g["out"], "icon.jpg")
        if not (os.path.exists(path) and Path(path).read_bytes() == icon):
            Path(path).write_bytes(icon)
        m["icon"] = "icon.jpg"
        if _icon_4x(path, os.path.join(g["out"], "icon@4x.png")):
            m["icon_4x"] = "icon@4x.png"
    text = json.dumps(m, ensure_ascii=False, indent=1) + "\n"
    path = os.path.join(g["out"], "manifest.json")
    if not (os.path.exists(path) and Path(path).read_text(encoding="utf-8") == text):
        with open(path, "w", encoding="utf-8", newline="\n") as f:
            f.write(text)
    return True
