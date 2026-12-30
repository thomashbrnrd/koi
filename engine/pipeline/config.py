"""Paths shared by the pipeline scripts. Everything lives inside the project; machine-specific settings (key file,
vcpkg) come from nx.local.toml at the project root (not in git), then environment variables."""

import glob
import os
import sys
import tomllib

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
# (numpy reserves 30 MB for each thread of the processor as it loads, for matrices never used here)
os.environ.setdefault("OPENBLAS_NUM_THREADS", "1")
_local = {}
if os.path.exists(os.path.join(ROOT, "nx.local.toml")):
    with open(os.path.join(ROOT, "nx.local.toml"), "rb") as _f:
        _local = tomllib.load(_f)


def setting(key, env, default=None):
    return os.environ.get(env) or _local.get(key) or default


# The recompiler front end (tools/: NSO loading, function partitioning, jump tables, per-instruction C = the
# fallback and the reference semantics) and the runtime (runtime64/: kernel, IPC, services,
# NVN -> Vulkan, SDL3 window). Origin: docs/PROVENANCE.md.
TOOLS = os.path.join(ROOT, "tools")
RT_COMMON = os.path.join(
    ROOT, "runtime64"
)  # (cpu.h / simd.h, which the generated code includes)
RT64 = os.path.join(ROOT, "runtime64")
_venv_py = os.path.join(
    ROOT,
    ".venv",
    "Scripts" if os.name == "nt" else "bin",
    "python.exe" if os.name == "nt" else "python",
)
PYTHON = setting(
    "python", "NX_PYTHON", _venv_py if os.path.exists(_venv_py) else sys.executable
)
VCPKG_ROOT = setting("vcpkg_root", "VCPKG_ROOT", "D:/Programs/vcpkg")
VCPKG_TRIPLET = setting("vcpkg_triplet", "VCPKG_TRIPLET", "x64-windows")
VCPKG = os.path.join(VCPKG_ROOT, "installed", VCPKG_TRIPLET)
# host ISA level for the game code and the runtime (CMakeLists.txt NX_MARCH has the same default)
HOST_ARM64 = __import__("platform").machine().lower() in ("arm64", "aarch64")
MARCH = setting("march", "NX_MARCH", "armv8.4-a" if HOST_ARM64 else "x86-64-v3")
KEYS = setting("keys", "NX_KEYS")  # prod.keys (only nxunpack reads it)


def workers(mb):
    """How many programs of `mb` MB to run side by side: two threads in three (at one each, a clang takes twice as long,
    and the PC is no longer usable), fewer on a PC short of memory."""
    n = max(2, (os.cpu_count() or 4) * 2 // 3)
    if os.name != "nt":
        return n
    import ctypes

    # (MEMORYSTATUSEX: its size, then what is free)
    status = (ctypes.c_ulonglong * 8)(64)
    ctypes.windll.kernel32.GlobalMemoryStatusEx(status)
    return max(1, min(n, (status[2] >> 20) // mb))


def game_dir(title):
    """A game's working directory: build/game_<title>/ (gen, exe, rundir, logs, and its CMake tree in cmake/)."""
    return os.path.join(HOME, "build", "game_" + title)


PLAYER = (
    "NX_HOME" in os.environ
)  # a game installed on a player's Mac (nx.py install): nothing is built or written here
HOME = os.environ.get("NX_HOME", ROOT)
GAMES = os.path.join(HOME, "games")  # per-game profiles (in git)
DATA = os.path.join(HOME, "data")  # unpacked game files (not in git)
BUILD = os.path.join(
    ROOT, "build"
)  # generated code, objects, executables, run folders (not in git)


def _main_checkout():
    """The main checkout's root, also from a git worktree (.claude/worktrees/<name>): what all of them share."""
    import subprocess

    try:
        common = subprocess.run(
            [
                "git",
                "-C",
                ROOT,
                "rev-parse",
                "--path-format=absolute",
                "--git-common-dir",
            ],
            capture_output=True,
            text=True,
            timeout=10,
            check=False,
        ).stdout.strip()
    except (OSError, subprocess.SubprocessError):
        common = ""
    return os.path.dirname(common) if common else ROOT


# The player's saves: saves/<title>/save (progress) and saves/<title>/backups/<time> (one per `nx.py play`), in the main
# checkout so every worktree plays on the same save, outside build/ so no clean or rebuild touches them (not in git).
# Only `nx.py play` uses them; every other run gets build/<title>/rundir/save, a scratch save.
SAVES = setting(
    "saves", "NX_SAVES", os.path.join(ROOT if PLAYER else _main_checkout(), "saves")
)  # (no git on a player's Mac)
# analysis tools (tools/setup_tools.py builds them into build/tools/bin)
HACTOOL = setting(
    "hactool",
    "NX_HACTOOL",
    os.path.join(
        BUILD, "tools", "bin", "hactool.exe" if os.name == "nt" else "hactool"
    ),
)
GHIDRA = setting(
    "ghidra",
    "GHIDRA_INSTALL_DIR",
    next(iter(sorted(glob.glob("D:/Programs/ghidra_*"))[-1:]), None),
)

if TOOLS not in sys.path:
    sys.path.insert(0, TOOLS)
