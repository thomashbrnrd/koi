"""Plays an installed game without a window or sound, and says how it went: for automated tests.

python3 tools/play.py <title ID> [--seconds 60] [--press 800:L:20,800:R:20,1000:A] [--shots 600,1200] [--name trial] [NX_VAR=value ...]

  --press   <frame>:<button>[:<frames held>], the names of engine/runtime64/hle/input64.c (A, PLUS, STICK_RIGHT...)
  --shots   the frames to save as pictures
  --engine  another koi_engine than this repository's build, or the installed one
  --game    another folder than the installed game's (files, pack, run)
  --pc      on the Windows PC where Koï and the game are installed, over SSH (KOI_PC=me@my-pc), no session open there

Everything goes to build/play/<name>: pictures, log, and the run's own copy of the saves (the player's are only read).
While it plays, build/play/<name>/ctl takes orders (engine/runtime64/ctl64.c): pad.txt, shot.req, quit.req.
Exits with 1 when the game stopped by itself.
"""

import argparse
import os
import re
import shutil
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
EXE = "koi_engine.exe" if os.name == "nt" else "koi_engine"
if os.name == "nt":
    DATA = Path(os.environ["LOCALAPPDATA"], "Koi")
    APP = Path(os.environ["LOCALAPPDATA"], "Programs/Koi")
elif sys.platform == "darwin":
    DATA = Path.home() / "Library/Application Support/Koi"
    APP = Path("/Applications/Koi.app/Contents/Resources")
else:
    DATA = Path(os.environ.get("XDG_DATA_HOME") or Path.home() / ".local/share", "Koi")
    APP = Path("/app")


def link_pack(src, dst):
    """The shaders, 100 MB and only read: not copied."""
    if src.endswith(".pak"):
        try:
            return os.link(src, dst)
        except OSError:  # (another disk)
            pass
    return shutil.copy2(src, dst)


def start(a, out):
    game = Path(a.game) if a.game else DATA / "games" / a.title
    engines = [ROOT / "engine/build/engine" / EXE, APP / "engine/build/engine" / EXE]
    engine = a.engine or next((e for e in engines if e.exists()), None)
    if not engine or not (game / "files").exists():
        sys.exit(f"not found: {game / 'files' if engine else 'koi_engine'}")
    shutil.rmtree(out, ignore_errors=True)
    shutil.copytree(
        game / "run",
        out / "run",
        copy_function=link_pack,
        ignore=shutil.ignore_patterns("log*", "build", "shader_*"),
    )
    saves = DATA / "saves" / a.title
    if saves.exists():
        shutil.copytree(saves, out / "saves")
    for d in ("saves", "ctl", "run/build/frames"):
        (out / d).mkdir(parents=True, exist_ok=True)
    env = {
        **os.environ,
        "NX_HIDDEN": "1",
        "NX_NO_AUDIO": "1",
        "NX_GAME_PACK": str(game / "pack"),
        "NX_SAVE_DIR": str(out / "saves"),
        "NX_CTL_DIR": str(out / "ctl"),
        "NX_LANGUAGE": "en-US",
        "NX_INPUT": a.press,
        "NX_SHOT_AT": a.shots,
        **dict(v.split("=", 1) for v in a.env),
    }
    with open(out / "log", "wb") as log:
        return subprocess.Popen(
            [str(engine), str(game / "files")],
            cwd=out / "run",
            env=env,
            stdout=log,
            stderr=subprocess.STDOUT,
        )


def report(out, stopped):
    log = (out / "log").read_text(errors="replace")
    # (what the engine says every 2 seconds)
    ticks = re.findall(
        r"frame (\d+) ([\d.]+) fps max (\d+)ms.*?\(\d+ draws(?:, (\d+) skipped)?", log
    )
    for p in sorted((out / "run/build/frames").glob("*.png")):
        p.replace(out / p.name)
    print(f"{out.name}: {'STOPPED BY ITSELF' if stopped else 'played to the end'}")
    if ticks:
        fps = sorted(float(t[1]) for t in ticks)
        print(
            f"  {ticks[-1][0]} frames, {fps[len(fps) // 2]} fps (median), longest frame "
            f"{max(int(t[2]) for t in ticks)} ms, {sum(int(t[3] or 0) for t in ticks)} draws skipped, "
            f"{log.count('not in shaders.pak')} shaders missing"
        )
    for line in re.findall(r".*(?:FATAL|DEVICE_LOST).*", log)[:3]:
        print(f"  {line}")
    print(f"  {len(list(out.glob('*.png')))} pictures in {out}")


def on_pc(out):
    """The same command there, in KOI_DIR; its pictures and log come back."""
    pc, folder = os.environ["KOI_PC"], os.environ.get("KOI_DIR", "C:/koi-measure")
    ssh = ["ssh", "-o", "BatchMode=yes", pc]
    there = f"{folder}/tools".replace("/", "\\")
    subprocess.run([*ssh, f'if not exist "{there}" mkdir "{there}"'], check=True)
    subprocess.run(["scp", "-q", __file__, f"{pc}:{folder}/tools/"], check=True)
    python = r'"%LOCALAPPDATA%\Programs\Koi\engine\bin\python.exe"'
    args = subprocess.list2cmdline([x for x in sys.argv[1:] if x != "--pc"])
    code = subprocess.run(
        [*ssh, f'set PYTHONUTF8=1& {python} "{folder}/tools/play.py" {args}'],
        check=False,
    ).returncode
    shutil.rmtree(out, ignore_errors=True)
    out.mkdir(parents=True)
    got = f"{pc}:{folder}/build/play/{out.name}"
    subprocess.run(["scp", "-q", f"{got}/*.png", f"{got}/log", str(out)], check=False)
    print(f"  copied to {out}")
    sys.exit(code)


def main():
    ap = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    ap.add_argument("title", type=str.lower)
    ap.add_argument("env", nargs="*", metavar="NX_VAR=value")
    ap.add_argument("--seconds", type=int, default=60)
    ap.add_argument("--press", default="")
    ap.add_argument("--shots", default="600,1200,1800,2400,3000")
    ap.add_argument("--name", default="trial")
    ap.add_argument("--engine")
    ap.add_argument("--game")
    ap.add_argument("--pc", action="store_true")
    a = ap.parse_args()
    out = ROOT / "build/play" / a.name
    if a.pc:
        on_pc(out)
    p = start(a, out)
    try:
        p.wait(a.seconds)
        stopped = True
    except subprocess.TimeoutExpired:
        stopped = False
        (out / "ctl/quit.req").touch()
        try:
            p.wait(5)
        except subprocess.TimeoutExpired:
            p.kill()
            p.wait()
    time.sleep(0.2)
    report(out, stopped)
    sys.exit(stopped)


if __name__ == "__main__":
    main()
