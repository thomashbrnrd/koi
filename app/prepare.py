"""Installs a game: prepare.py <Koï's engine> <Koï's data folder> <title ID> <prod.keys> <file of the game>...
Once a game is installed: prepare.py ... <prod.keys> --add [<file>...] adds what it lacks: the add-ons of these files, the Mii heads.
Prints the progress, {"frac": 0 to 1} a line. Exit code of its own: 11 disk full."""

import os
import shutil
import subprocess
import sys

engine, data, title, keys, *files = sys.argv[1:]
work, games = os.path.join(data, "work", title), os.path.join(data, "games")
adding = files[0] == "--add"
os.makedirs(work, exist_ok=True)
os.makedirs(games, exist_ok=True)
os.dup2(
    os.open(os.path.join(work, "errors.log"), os.O_WRONLY | os.O_CREAT | os.O_TRUNC), 2
)
# The computer stays awake until the end
if sys.platform == "darwin":
    subprocess.Popen(["caffeinate", "-i", "-w", str(os.getpid())])
elif os.name == "nt":
    import ctypes

    ctypes.windll.kernel32.SetThreadExecutionState(0x80000001)
if not adding and not os.path.isdir(
    os.path.join(work, "data", title)
):  # else a second try, with the files already there
    shutil.rmtree(os.path.join(work, "data"), ignore_errors=True)
    room = 8 if os.name == "nt" else 3  # (GB besides the game's files)
    sys.path.insert(0, os.path.join(engine, "tools", "unpack"))
    from nxunpack import unpacked_size

    if (
        shutil.disk_usage(data).free
        < sum(unpacked_size(file, temporary=True) for file in files) * 1.05 + room * 1e9
    ):
        sys.exit(11)
programs = os.path.join(engine, "bin")
env = dict(
    os.environ,
    NX_HOME=work,
    NX_KEYS=keys,
    NX_PYTHON=sys.executable,
    PYTHONNOUSERSITE="1",
    PYTHONUTF8="1",
    PATH=os.pathsep.join(
        [programs, os.environ["PATH"] if os.name == "nt" else "/usr/bin:/bin"]
    ),
)
step = (
    ["add", os.path.join(games, title), *files[1:]]
    if adding
    else ["install", title, *files]
)
code = subprocess.run(
    [sys.executable, os.path.join(engine, "nx.py"), *step], env=env, check=False
).returncode
if code or adding:
    sys.exit(code)
ready = os.path.join(games, title)
shutil.rmtree(ready, ignore_errors=True)
os.rename(os.path.join(work, "game"), ready)
