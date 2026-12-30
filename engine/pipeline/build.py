"""Generate and build a game (the steps behind `nx.py gen|build`).

  gen    games/<title>/game.toml -> build/<title>/gen/: IR chunks per module (nxgen.py), modules.c, game.cmake
  build  gen, then CMake/Ninja: the shared runtime nxrt (once for all games) + build/<title>/<title>.exe

Per game, everything lives in its own folders: games/<title>/ (profile, notes, per-game overrides: in git),
data/<title>/ (unpacked files), build/<title>/ (gen, exe, rundir with saves and logs).
"""

import concurrent.futures
import glob
import hashlib
import json
import os
import platform
import subprocess
import sys
import time
import tomllib
from pathlib import Path

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import config

BIG_INSNS = (
    8000,
    30000,
)  # a chunk whose largest function has more guest instructions: -O1, -O0
# a whole-C file (<module>_cNNN.c, -O1) whose largest function has more: -O0. Its C is several times the IR's size and
# -O1's time grows faster than it: SMP's 12377-instruction f_700105e81c took 19 minutes at -O1, 10 s at -O0.
BIG_C_INSNS = 6000
OPTS = ("O0", "O1", "O2", "O3")


def opt_path(g):
    return os.path.join(g["out"], "opt.txt")


def set_opt(title, opt):
    """nx.py build --opt: this game's -O from now on (None: back to game.toml's)."""
    p = opt_path(load_game(title))
    if opt:
        os.makedirs(os.path.dirname(p), exist_ok=True)
        with open(p, "w") as f:
            f.write(opt + "\n")
    elif os.path.exists(p):
        os.remove(p)


def opt_level(g):
    """The -O of the IR chunks: NX_OPT, else opt.txt in the game's build folder (nx.py build --opt O1: compiles faster, runs
    slower), else game.toml `opt`, else O2. Huge chunks and the whole-C files never go above what they get by size."""
    p = opt_path(g)
    o = (
        os.environ.get("NX_OPT")
        or (Path(p).read_text().strip() if os.path.exists(p) else "")
        or g.get("opt", "O2")
    )
    if o not in OPTS:
        sys.exit(f"opt {o}: one of {', '.join(OPTS)}")
    return o


# A game's working directory is build/game_<title>/ (config.game_dir): generated code, exe, rundir, logs, and its own CMake
# tree in cmake/ (two builds in one tree fight over ninja's log and lock). use_game_tree(title) points CMAKE_DIR at it.
CMAKE_DIR = os.path.join(
    config.BUILD, "hub", "cmake"
)  # (shared tools: nxhub, in build/hub/)
NX_GAME = ""


def use_game_tree(title):
    global CMAKE_DIR, NX_GAME
    CMAKE_DIR, NX_GAME = os.path.join(config.game_dir(title), "cmake"), title


CPU_BACKENDS = ("ir", "nce")


def titles():
    return sorted(
        d
        for d in os.listdir(config.GAMES)
        if os.path.exists(os.path.join(config.GAMES, d, "game.toml"))
    )


def load_game(title):
    path = os.path.join(config.GAMES, title, "game.toml")
    if not os.path.exists(path):
        sys.exit(
            f'no game "{title}" (games/{title}/game.toml); games: {", ".join(titles())}'
        )
    with open(path, "rb") as f:
        g = tomllib.load(f)
    g["title"] = title
    g["root"] = os.path.normpath(
        os.path.join(config.HOME, g.get("root", f"data/{title}"))
    )
    g["dir"] = os.path.dirname(path)
    g["out"] = config.game_dir(title)
    g["gen"] = os.path.join(g["out"], "gen")
    g["rundir"] = os.path.join(g["out"], "rundir")
    g["playdir"] = os.path.join(
        g["out"], "playdir"
    )  # (the player's exe runs here, the agent's in rundir: sync_playdir)
    # the CPU backend (docs/IOS.md): "ir" recompiled (every host), "nce" the game's own arm64 code run natively (Apple
    # arm64 only). NX_CPU (nx.py --cpu) overrides game.toml [cpu] backend; build / run / play follow it, the IR-only
    # tools (difftest, hwtest, hlekit) do not ask.
    g["cpu"] = os.environ.get("NX_CPU") or g.get("cpu", {}).get("backend", "ir")
    if g["cpu"] not in CPU_BACKENDS:
        sys.exit(
            f'{title}: cpu backend "{g["cpu"]}" (one of {", ".join(CPU_BACKENDS)})'
        )
    if g["cpu"] == "nce" and not (
        sys.platform == "darwin" and platform.machine() == "arm64"
    ):
        sys.exit(
            f"{title}: the nce backend runs on Apple arm64 hosts only (this is {sys.platform} {platform.machine()})"
        )
    g["exe"] = os.path.join(
        g["out"],
        title
        + ("_nce" if g["cpu"] == "nce" else "")
        + (".exe" if os.name == "nt" else ""),
    )
    # the agent's own binary (build/run/repro/frame) and the player's (play): neither locks the other's file
    g["priv"] = (
        g["exe"]
        if g["cpu"] == "nce"
        else os.path.join(
            g["out"], title + "_priv" + (".exe" if os.name == "nt" else "")
        )
    )
    g.setdefault("hle_title", title)
    return g


def share_gpu_caches(src, dst):
    """One working folder's GPU caches into the other's, keeping what each has: the program list (32-byte records) as a
    union; the pipeline cache, a driver blob, beside dst's as vk_pipelines.more.bin, which the game merges when it starts
    (device.c pcache_thread) and removes with its next save. Best effort: a running game keeps its files."""
    import shutil

    a, b = os.path.join(src, "vk_programs.bin"), os.path.join(dst, "vk_programs.bin")
    a2, b2 = (
        os.path.join(src, "vk_pipelines.bin"),
        os.path.join(dst, "vk_pipelines.bin"),
    )
    try:
        if os.path.exists(a):
            ra = Path(a).read_bytes()
            rb = Path(b).read_bytes() if os.path.exists(b) else b""
            have = {rb[i : i + 32] for i in range(0, len(rb), 32)}
            new = [
                r
                for r in (ra[i : i + 32] for i in range(0, len(ra), 32))
                if len(r) == 32 and r not in have
            ]
            if new:
                with open(b + ".new", "wb") as f:
                    f.write(rb + b"".join(new))
                os.replace(b + ".new", b)
        if os.path.exists(a2) and (
            not os.path.exists(b2) or os.path.getmtime(a2) > os.path.getmtime(b2)
        ):
            more = os.path.join(dst, "vk_pipelines.more.bin")
            shutil.copyfile(a2, more + ".new")
            os.replace(more + ".new", more)
    except OSError:
        pass


def sync_playdir(g):
    """The player's own working folder, playdir (runtime64 os_enter_rundir: <title>.exe runs there, <title>_priv.exe in
    rundir): its logs, caches and scratch files apart from the agent's, so nx.py run / ctl test while the player plays.
    The translated shaders come over from rundir (a hard link, a copy where that fails; a pak a running game maps is
    left as it is), and what rundir's GPU caches learned since (share_gpu_caches), so a session doesn't compile what a test
    run already did (a stale cache: 20 seconds more on Mario Kart World's first screen, hitches in every new scene)."""
    import shutil

    pd = g["playdir"]
    os.makedirs(os.path.join(pd, "cache"), exist_ok=True)
    src, dst = os.path.join(g["rundir"], "shaders.pak"), os.path.join(pd, "shaders.pak")
    if os.path.exists(src) and not (os.path.exists(dst) and os.path.samefile(src, dst)):
        tmp = dst + ".new"
        try:
            if os.path.exists(tmp):
                os.remove(tmp)
            try:
                os.link(src, tmp)
            except OSError:
                shutil.copyfile(src, tmp)
            os.replace(tmp, dst)
        except OSError:
            pass
    share_gpu_caches(os.path.join(g["rundir"], "cache"), os.path.join(pd, "cache"))
    # (the ranges a start reads, read ahead at the next one: fs64.c. The first session needn't learn them itself)
    hot_src, hot_dst = (
        os.path.join(g["rundir"], "romfs_hot.bin"),
        os.path.join(pd, "romfs_hot.bin"),
    )
    if os.path.exists(hot_src) and not os.path.exists(hot_dst):
        shutil.copyfile(hot_src, hot_dst)


def merge_play_findings(g):
    """What a play session found that a build needs (entry points it reached, shaders it lacked), from playdir into
    rundir's lists - nx.py after-play builds and translates from there, as for nx.py run."""
    import shutil

    pd, rd = g["playdir"], g["rundir"]
    share_gpu_caches(os.path.join(pd, "cache"), os.path.join(rd, "cache"))
    for name in ("missing_entries.txt", "shader_misses.jsonl"):
        src = os.path.join(pd, name)
        if not os.path.exists(src) or not os.path.getsize(src):
            continue
        dst = os.path.join(rd, name)
        have = (
            set(Path(dst).read_text(errors="replace").splitlines())
            if os.path.exists(dst)
            else set()
        )
        new = [
            l
            for l in Path(src).read_text(errors="replace").splitlines()
            if l.strip() and l not in have
        ]
        if new:
            with open(dst, "a") as f:
                f.write("\n".join(new) + "\n")
        os.remove(src)
    sin = os.path.join(pd, "shader_in")
    if os.path.isdir(
        sin
    ):  # (the code blobs the misses name, relative to the working folder)
        for root, _, files in os.walk(sin):
            for fn in files:
                rel = os.path.relpath(os.path.join(root, fn), pd)
                out = os.path.join(rd, rel)
                if not os.path.exists(out):
                    os.makedirs(os.path.dirname(out), exist_ok=True)
                    shutil.copyfile(os.path.join(root, fn), out)


def sync_play_exe(g):
    """Copy the agent's binary to the player's name (best effort: a running game keeps its file). On Windows its PDB goes
    along under the player's name, and the copy's debug record names that one: the agent rebuilding its own binary
    while the player plays (it did) must not leave the player's crash without the matching symbols."""
    import shutil

    sync_playdir(g)
    if (
        g["priv"] != g["exe"]
        and os.path.exists(g["priv"])
        and (
            not os.path.exists(g["exe"])
            or os.path.getmtime(g["priv"]) > os.path.getmtime(g["exe"])
        )
    ):
        try:
            shutil.copy2(g["priv"], g["exe"])
        except OSError:
            return
        pdb, play_pdb = (
            os.path.splitext(g["priv"])[0] + ".pdb",
            os.path.splitext(g["exe"])[0] + ".pdb",
        )
        if os.name == "nt" and os.path.exists(pdb):
            try:
                shutil.copy2(pdb, play_pdb)
                with open(
                    g["exe"], "r+b"
                ) as f:  # (the CodeView record: 'RSDS', GUID, age, the PDB's path)
                    head = f.read(1 << 20)
                    data = head if b"RSDS" in head else head + f.read()
                    at = data.rfind(b"RSDS")
                    end = data.index(b"\0", at + 24) if at >= 0 else -1
                    new = os.path.abspath(play_pdb).encode()
                    if (
                        at >= 0
                        and data[at + 24 : end]
                        .lower()
                        .endswith(os.path.basename(pdb).lower().encode())
                        and len(new) <= end - at - 24
                    ):
                        f.seek(at + 24)
                        f.write(new + b"\0" * (end - at - 24 - len(new)))
            except OSError:
                pass


def module_path(g, name):
    """A module's file: exefs/<name>, or for an NRO (game.toml `nro = "<build id>"`: one the game loads through nn::ro,
    written to <root>/nro/ by runtime64/services/ro64.c the first time) <root>/nro/<build id>.nro. An NRO is linked in
    like the others; ro64 maps it at its base when the game loads one with that build ID."""
    m = next((m for m in g["modules"] if m["name"] == name), {})
    if m.get("nro"):
        return os.path.join(g["root"], "nro", m["nro"] + ".nro")
    return os.path.join(g["root"], "exefs", name)


def hle_select(g, mods, trial=()):
    """SDK functions with a native version, per module: the HLE marks in runtime64/hle that apply to the game
    (hle_title) and whose body hash in this module is one they were verified for (tools/hle/hlehash.py). The rest
    of the marked functions stay emulated and go into the report as candidates (`hlekit verify` checks them).
    trial: names used whatever their hash (the verification build).
    -> {module: {name: hash}}, [report lines], {module: its function names}, {queried name: hash}"""
    sys.path.insert(0, os.path.join(config.TOOLS, "hle"))
    import hlehash
    from nso import Nso

    ms = hlehash.marks()
    qs = hlehash.queries()
    sel, report, funcs, fn_hashes = {}, [], {}, {}
    for name, _ in mods:
        hs = hlehash.Hasher(Nso(module_path(g, name)))
        used, cand = hlehash.select(g["hle_title"], hs, ms, trial)
        off = {
            n for n in os.environ.get("NX_NO_HLE", "").split(",") if n
        }  # (A/B: these natives off, or "all": the game's own code runs)
        if off:
            for n in list(used):
                if n in off or "all" in off:
                    cand.append((n, used.pop(n), "off (NX_NO_HLE)"))
        sel[name] = used
        funcs[name] = set(hs.funcs)
        for q in sorted(
            qs & funcs[name]
        ):  # (the runtime's own questions: rt_guest_fn_hash; first module wins)
            if q not in fn_hashes and hs.body_hash(q):
                fn_hashes[q] = hs.body_hash(q)
        report += [
            f"{name} native {n} #{h}" + (" (trial)" if n in trial else "")
            for n, h in sorted(used.items())
        ]
        report += [f"{name} candidate {n} #{h}: {why}" for n, h, why in sorted(cand)]
    return sel, report, funcs, fn_hashes


def write_if_changed(path, text):
    if os.path.exists(path) and Path(path).read_text(encoding="utf-8") == text:
        return
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        f.write(text)


def c_str(s):
    return '"' + s.replace("\\", "/").replace('"', '\\"') + '"'


def display_version(g):
    """The version the game shows (am GetDisplayVersion): control.nacp's, the update's when there is one."""
    import manifest

    return manifest.read_control(g["root"])[1] or "1.0.0"


def write_modules_c(g, mods, fn_hashes, path=None, recompiled=True, hle_active=()):
    """The game's module list and identity for the runtime (runtime64/rt64.h GameModule, g_game_*), the body
    hashes the runtime asks for (rt_guest_fn_hash) and the functions whose native version replaces the game's in this
    build (rt_hle_active). recompiled=False (the NCE backend, pipeline/nce.py): no recompiled function tables."""
    lines = ["// (generated by nxnative pipeline/build.py)", '#include "rt64.h"']
    for name, _ in mods:
        if recompiled:
            lines.append(
                f"extern const uint64_t {name}_fn_addrs[], {name}_fn_count; extern const GuestFn {name}_fn_ptrs[];"
            )
    lines.append("const GameModule g_game_modules[] = {")
    for name, base in mods:
        tabs = (
            f"{name}_fn_addrs, {name}_fn_ptrs, &{name}_fn_count"
            if recompiled
            else "NULL, NULL, NULL"
        )
        bid = next((m.get("nro") for m in g["modules"] if m["name"] == name), None)
        lines.append(
            f'    {{"{name}", {base:#x}ull, {tabs}, {c_str(bid) if bid else "NULL"}}},'
        )
    title = f"nxnative — {g.get('name', g['title'])}"
    # [video] (game.toml): output resolution and texture pack, off unless the game asks (runtime64/rt64.h g_game_*)
    video = g.get("video", {})
    rs = video.get("render_scale", 0)
    rs = {"match": -1, "dynamic": -2}.get(rs, rs) if isinstance(rs, str) else float(rs)
    pack = video.get("texture_pack", "")
    pack = os.path.normpath(os.path.join(g["out"], pack)) if pack else ""
    native = video.get(
        "native", [1920, 1080]
    )  # (what the game renders its frame at, docked: SMO 1600x900)
    lines += [
        "};",
        f"const double g_game_render_scale = {rs};",
        f"const char g_game_texture_pack[] = {c_str(pack)};",
        f"const int g_game_native_w = {int(native[0])}, g_game_native_h = {int(native[1])};",
    ]
    if video.get(
        "scale_min_width"
    ):  # (render targets narrower than this keep the game's size: textures.c)
        lines.append(
            f"const int g_game_scale_min_width = {int(video['scale_min_width'])};"
        )
    lines += [
        f"const int g_game_nmodules = {len(mods)};",
        f"const char g_game_default_root[] = {c_str(g['root'])};",
        f"const char g_game_save_dir[] = {c_str(g.get('save', 'save'))};",
        f"const char g_game_title[] = {c_str(title)};",
        f"const char g_game_display_version[] = {c_str(display_version(g))};",
        "static const char *const fn_hashes[][2] = {",
    ]
    lines += [f'    {{{c_str(n)}, "{h}"}},' for n, h in sorted(fn_hashes.items())]
    lines += [
        "    {0, 0}};",
        "#include <string.h>",
        "const char *rt_guest_fn_hash(const char *mangled) {",
        "    for (int i = 0; fn_hashes[i][0]; i++)",
        "        if (!strcmp(fn_hashes[i][0], mangled)) return fn_hashes[i][1];",
        "    return NULL;",
        "}",
    ]
    # (a native function calls another native one directly only where that one is native here, verified for this
    # game's code: runtime64/hle/bridge.h HLE_ACTIVE, sdk_check.c rt_hle_active)
    lines += ["const char *const g_hle_active[] = {"] + [
        f"    {c_str(n)}," for n in sorted(set(hle_active))
    ]
    lines += ["    0};", ""]
    write_if_changed(path or os.path.join(g["gen"], "modules.c"), "\n".join(lines))


def gen(title, force=False, quiet=False, trial=()):
    """Recompile the game's modules (those not generated yet, or with new missing entry points; all with force)."""
    g = load_game(title)
    for d in (g["gen"], g["rundir"]):
        os.makedirs(d, exist_ok=True)
    t0 = time.time()
    mods = sorted(
        ((m["name"], int(m["base"])) for m in g["modules"]), key=lambda m: m[1]
    )
    hle, report, funcs, fn_hashes = hle_select(g, mods, trial)
    report_path = os.path.join(g["gen"], "hle_report.txt")
    write_if_changed(
        report_path,
        f"# HLE for {title}: native = the native version is used (name and body hash "
        "match a verified mark); candidate = marked, still emulated (tools/hle/README.md)\n"
        + "".join(l + "\n" for l in report),
    )
    n_cand = sum(" candidate " in l for l in report)
    if n_cand or not quiet:
        print(
            f"{title}: HLE {sum(map(len, hle.values()))} native, {n_cand} candidates to verify "
            f"({os.path.relpath(report_path, config.ROOT)})"
        )
    old_stamp = os.path.join(
        g["gen"], "hle.stamp"
    )  # (before per-module lists: one list for every module)
    old_names = (
        set(Path(old_stamp).read_text().split()) if os.path.exists(old_stamp) else None
    )
    entries = os.path.join(g["gen"], "entries.txt")
    missing = os.path.join(g["rundir"], "missing_entries.txt")
    relift = set()
    if os.path.exists(missing):
        have = (
            set(Path(entries).read_text().split()) if os.path.exists(entries) else set()
        )
        new = {
            l.strip() for l in Path(missing).read_text().splitlines() if l.strip()
        } - have
        if new:
            with open(entries, "a") as f:
                f.write("".join(a + "\n" for a in sorted(new)))
            for a in new:
                owner = [n for n, b in mods if b <= int(a, 16)]
                if owner:
                    relift.add(owner[-1])
            print(f"{len(new)} new entry points: relifting {', '.join(sorted(relift))}")
        os.remove(missing)

    # pipeline/prune.py: lift only the functions still reachable with the native ones in place. Opt-in (game.toml
    # `prune = true`, or NX_PRUNE=1) until it has been played through on each game.
    prune_on = os.environ.get("NX_PRUNE", "") == "1" or g.get("prune", False)
    keep_path = os.path.join(g["gen"], "prune_keep.txt")
    keep_hash = None
    if prune_on:
        import prune
        from nso import Nso

        keep = sorted(
            prune.keep_names(config.ROOT, [Nso(module_path(g, n)) for n, _ in mods])
        )
        os.makedirs(g["gen"], exist_ok=True)
        write_if_changed(keep_path, "".join(k + "\n" for k in keep))
        keep_hash = prune.keep_hash(keep)

    # games/<title>/patches.py: the modules its PATCHES addresses are in (each the module with the highest base at or
    # below the address) - only those are lifted again when the file changes (a smash patch in main relifted every NRO
    # too: 7 minutes of gen for one instruction)
    patches = os.path.join(g["dir"], "patches.py")
    patched = set()
    if os.path.exists(patches):
        import importlib.util

        spec = importlib.util.spec_from_file_location("game_patches_" + title, patches)
        pm = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(pm)
        for a in getattr(pm, "PATCHES", {}):
            owner = [n for n, b in sorted(mods, key=lambda nb: nb[1]) if b <= a]
            if owner:
                patched.add(owner[-1])

    def gen_module(m):
        name, base = m
        mdir = os.path.join(g["gen"], name)
        # its native functions: lifted again when they change (the list it was lifted with: <module>/hle.stamp)
        hle_list = os.path.join(g["gen"], f"hle_{name}.txt")
        write_if_changed(hle_list, "".join(n + "\n" for n in sorted(hle[name])))
        stamp = os.path.join(mdir, "hle.stamp")
        if os.path.exists(stamp):
            was = Path(stamp).read_text()
        elif (
            old_names is not None
        ):  # (lifted with the old list: the names of it that are this module's)
            was = "".join(n + "\n" for n in sorted(old_names & funcs[name]))
        else:
            was = None
        # P2 fast ABI is opt-in until fe3h, toad and botw all pass with it: game.toml `abi = true`, or NX_ABI=1 for
        # every game (regression runs). Off: every function on the Cpu* ABI. Turn the default back on after that.
        abi = os.environ.get("NX_ABI", "") == "1" or g.get("abi", False)
        # lifted again when the setting changes (what it was lifted with: stats.json `abi`, null when P2 was off)
        sj = os.path.join(mdir, "stats.json")
        abi_was = (
            (json.loads(Path(sj).read_text()).get("abi") is not None)
            if os.path.exists(sj)
            else None
        )
        prune_was = (
            ((json.loads(Path(sj).read_text()).get("prune") or {}).get("keep_hash"))
            if os.path.exists(sj)
            else None
        )
        # entry points added while an earlier gen was stopped before it relifted this module: the entries it was lifted
        # with (<module>/entries.stamp; a module with no stamp yet is taken as current)
        own = sorted(
            e
            for e in (
                Path(entries).read_text().split() if os.path.exists(entries) else []
            )
            if base <= int(e, 16) < next((b for _, b in mods if b > base), 1 << 48)
        )
        est = os.path.join(mdir, "entries.stamp")
        if os.path.exists(est) and Path(est).read_text() != "\n".join(own):
            relift.add(name)
        elif not os.path.exists(est) and os.path.isdir(mdir):
            write_if_changed(est, "\n".join(own))
        # games/<title>/patches.py (single instructions replaced by C): a module with one of its addresses is lifted
        # again when the file changes; the others don't depend on it
        pst = os.path.join(mdir, "patches.stamp")
        p_now = (
            hashlib.sha1(Path(patches).read_bytes()).hexdigest()
            if name in patched
            else ""
        )
        p_was = Path(pst).read_text() if os.path.exists(pst) else ""
        if not (
            force
            or name in relift
            or was != Path(hle_list).read_text()
            or abi_was != abi
            or prune_was != keep_hash
            or p_now != p_was
            or not os.path.exists(os.path.join(mdir, f"{name}_table.c"))
        ):
            write_if_changed(stamp, was)
            return None
        cmd = [
            config.PYTHON,
            "-E",
            "-s",
            os.path.join(config.ROOT, "pipeline", "nxgen.py"),
            name,
            module_path(g, name),
            hex(base),
            mdir,
            "--hle",
            hle_list,
            "--entries",
            entries,
            "--c-functions",
            os.path.join(g["dir"], "c_functions.txt"),
            "--abi-generic",
            os.path.join(g["dir"], "abi_generic.txt"),
        ]
        if p_now:
            cmd += ["--patches", patches]
        if not abi:
            cmd.append("--no-abi")
        if prune_on:
            cmd += ["--prune", keep_path]
        r = subprocess.run(cmd, capture_output=True, text=True, check=False)
        out = (r.stdout + r.stderr).strip()
        if r.returncode:
            return f"{name} failed:\n{out[-3000:]}\nerror"
        write_if_changed(stamp, Path(hle_list).read_text())
        write_if_changed(est, "\n".join(own))
        write_if_changed(pst, p_now)
        return out.splitlines()[-1] if out else name

    with concurrent.futures.ThreadPoolExecutor(config.workers(700)) as ex:
        for msg in ex.map(gen_module, mods):
            if msg:
                if not quiet or msg.endswith("error"):
                    print(msg)
                if msg.endswith("error"):
                    sys.exit(1)
    for old in (
        old_stamp,
        os.path.join(g["gen"], "hle.txt"),
    ):  # (one list for every module: before hle_<module>)
        if os.path.exists(old):
            os.remove(old)
    write_modules_c(g, mods, fn_hashes, hle_active=[n for m in hle.values() for n in m])
    # game.cmake: the chunk list for CMake (cmake/nxnative.cmake nx_game)
    ll, cs = [], []
    # (the slowest chunks first - the last build's seconds from ninja's log, else about 1.5 MB of IR a second: in botw
    # main_233/234 started 600 s into a 940 s build and were its tail)
    took, cost = ninja_seconds(title), {}
    top = opt_level(g)
    low = lambda *os_: min(os_, key=OPTS.index)
    for name, _ in mods:
        mdir = os.path.join(g["gen"], name)
        cj = os.path.join(mdir, "chunks.json")
        sizes = json.loads(Path(cj).read_text()) if os.path.exists(cj) else {}
        for p in sorted(glob.glob(os.path.join(mdir, "*.ll"))):
            stem = os.path.basename(p)[:-3]
            big = sizes.get(stem, 0)
            opt = low(
                top,
                "O0" if big > BIG_INSNS[1] else "O1" if big > BIG_INSNS[0] else "O3",
            )
            ll.append(f"{name}/{stem}.ll@{opt}")
            cost[ll[-1]] = (
                took.get(f"games/{title}/{name}_{stem}.o") or os.path.getsize(p) / 1.5e6
            )
        for p in sorted(glob.glob(os.path.join(mdir, "*.c"))):
            if not p.endswith("_t.c"):
                stem = os.path.basename(p)[:-2]
                cs.append(
                    f"{name}/{stem}.c@{low(top, 'O0' if sizes.get(stem, 0) > BIG_C_INSNS else 'O1')}"
                )
    ll.sort(key=lambda x: -cost[x])
    q = lambda p: '"' + p.replace("\\", "/") + '"'
    text = [
        f"# (generated by nxnative pipeline/build.py for games/{title})",
        f"nx_game({title}",
        f"    GEN {q(g['gen'])}",
        f"    OUT {q(g['out'])}",
        f"    RUNDIR {q(g['rundir'])}",
        f"    MODULES_C {q(os.path.join(g['gen'], 'modules.c'))}",
        "    LL",
    ]
    text += (
        [f"        {x}" for x in ll]
        + ["    C"]
        + [f"        {x}" for x in cs]
        + [")", ""]
    )
    write_if_changed(os.path.join(g["gen"], "game.cmake"), "\n".join(text))
    if not quiet:
        print(
            f"{title}: generated in {time.time() - t0:.0f}s ({len(ll)} IR chunks, {len(cs)} C files, -{top})"
        )
    return g


def ninja_seconds(title):
    """{output: seconds} of the last time ninja built each output of this game's tree (.ninja_log v5/v6 lines:
    start ms, end ms, mtime, output, command hash)."""
    out = {}
    try:
        with open(os.path.join(config.game_dir(title), "cmake", ".ninja_log")) as f:
            for line in f:
                p = line.rstrip("\n").split("\t")
                if len(p) == 5 and p[0].isdigit():
                    out[p[3]] = (int(p[1]) - int(p[0])) / 1000
    except OSError:
        pass
    return out


def cmake_configure(log=None):
    if not os.path.exists(os.path.join(CMAKE_DIR, "build.ninja")):
        # (the preset names the Windows venv's Python; this machine's, and its ISA level, override it)
        cmd = [
            "cmake",
            "--preset",
            "default",
            "-B",
            CMAKE_DIR,
            f"-DPython3_EXECUTABLE={config.PYTHON}",
            f"-DNX_MARCH={config.MARCH}",
            f"-DNX_GAME={NX_GAME}",
        ]
        if log:
            rc, _ = run_logged(cmd, log, cwd=config.ROOT)
        else:
            rc = subprocess.run(cmd, cwd=config.ROOT, check=False).returncode
        if rc:
            sys.exit("cmake configure failed")


HUB_DIR = os.path.join(config.BUILD, "hub", "cmake")
SHADER_DIR = os.path.join(
    config.BUILD, "hub", "nxshader"
)  # (tools/nxshader: the translator library and nxxlate)
NXXLATE = os.path.join(
    SHADER_DIR, "nxxlate" + (".exe" if sys.platform == "win32" else "")
)


class _ToolsLock:
    """Builds of the shared tools' tree one at a time (sessions build their games at once; ninja keeps one log)."""

    def __enter__(self):
        os.makedirs(os.path.dirname(HUB_DIR), exist_ok=True)
        self.f = open(os.path.join(os.path.dirname(HUB_DIR), "tools.lock"), "a+")
        if sys.platform == "win32":
            import msvcrt

            while True:
                try:
                    self.f.seek(0)
                    msvcrt.locking(self.f.fileno(), msvcrt.LK_LOCK, 1)
                    break
                except OSError:  # (LK_LOCK gives up after 10 s)
                    pass
        else:
            import fcntl

            fcntl.flock(self.f, fcntl.LOCK_EX)
        return self

    def __exit__(self, *exc):
        if sys.platform == "win32":
            import msvcrt

            self.f.seek(0)
            msvcrt.locking(self.f.fileno(), msvcrt.LK_UNLCK, 1)
        self.f.close()


def tools(log=None, quiet=True):
    """The shared tools' tree (build/hub/cmake): the shader translator (tools/nxshader: the library every game's
    runtime links - the fallback - and nxxlate, which pipeline/shaders.py translates the pak with), compiled once for
    every game. Up to date: a ninja no-op."""
    if config.PLAYER:
        return NXXLATE
    with _ToolsLock():
        if not os.path.exists(os.path.join(HUB_DIR, "build.ninja")):
            cmd = [
                "cmake",
                "--preset",
                "default",
                "-B",
                HUB_DIR,
                f"-DPython3_EXECUTABLE={config.PYTHON}",
                f"-DNX_MARCH={config.MARCH}",
                "-DNX_GAME=",
            ]
            p = subprocess.run(
                cmd,
                cwd=config.ROOT,
                capture_output=True,
                text=True,
                errors="replace",
                check=False,
            )
            if p.returncode:
                sys.exit(
                    f"tools: cmake configure failed:\n{(p.stdout + p.stderr)[-3000:]}"
                )
        cmd = ["cmake", "--build", HUB_DIR, "--target", "nxshader", "nxxlate"]
        if log:
            rc, tail = run_logged(cmd, log, quiet, cwd=config.ROOT)
        else:
            p = subprocess.run(
                cmd,
                cwd=config.ROOT,
                capture_output=True,
                text=True,
                errors="replace",
                check=False,
            )
            rc, tail = p.returncode, (p.stdout + p.stderr)[-6000:]
        if rc:
            sys.exit(
                f"tools: the shader translator (tools/nxshader) failed to build:\n{tail}"
            )
    return NXXLATE


def _ninja():
    """the ninja the CMake tree builds with (CMAKE_MAKE_PROGRAM in its cache)"""
    try:
        for ln in (
            Path(os.path.join(CMAKE_DIR, "CMakeCache.txt"))
            .read_text(encoding="utf-8", errors="replace")
            .splitlines()
        ):
            if ln.startswith("CMAKE_MAKE_PROGRAM:"):
                return ln.split("=", 1)[1].strip()
    except OSError:
        pass
    return "ninja"


class _Tee:
    """Writes to the console and to the build log."""

    def __init__(self, console, log):
        self.console, self.log = console, log

    def write(self, text):
        self.console.write(text)
        self.log.write(text)
        return len(text)

    def flush(self):
        self.console.flush()
        self.log.flush()

    def __getattr__(self, name):
        return getattr(self.console, name)


def run_logged(cmd, log, quiet=False, **kw):
    """subprocess.run with stdout+stderr line by line to the console (unless quiet) and to `log`; returns (rc, output tail)."""
    p = subprocess.Popen(
        cmd,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        errors="replace",
        **kw,
    )
    tail = []
    for line in p.stdout:
        log.write(line)
        log.flush()
        if not quiet:
            sys.stdout.write(line)
            sys.stdout.flush()
        tail.append(line)
        del tail[:-200]
    return p.wait(), "".join(tail)[-6000:]


def build(title, force=False, jobs=None, quiet=False, trial=()):
    """Always logs to build/<title>/build.log (overwritten each run): gen messages, cmake/ninja output, errors."""
    d = config.game_dir(title)
    os.makedirs(d, exist_ok=True)
    use_game_tree(title)
    with open(
        os.path.join(d, "build.log"), "w", encoding="utf-8", errors="replace"
    ) as log:
        out, err = sys.stdout, sys.stderr
        sys.stdout, sys.stderr = _Tee(out, log), _Tee(err, log)
        try:
            return _build(title, force, jobs, quiet, trial, log)
        except SystemExit as e:
            if isinstance(e.code, str):
                log.write(e.code + "\n")
            raise
        finally:
            sys.stdout, sys.stderr = out, err


def _build(title, force, jobs, quiet, trial, log):
    if (
        load_game(title)["cpu"] == "nce"
    ):  # (pipeline/nce.py: rewrite, embed, link nxrt_nce)
        import nce

        return nce.build_exe(title, jobs)[0]
    g = gen(title, force, quiet, trial)
    t0 = time.time()
    tools(
        log
    )  # (the shader translator the runtime links: built once for every game, build/hub)
    cmake_configure(log)
    import objcache

    # (the compiles go through pipeline/objcache.py: objects built by the same command without it count as built by
    # it - the manifest regenerated first, then .ninja_log - so a new launcher rebuilds nothing)
    run_logged(
        ["cmake", "--build", CMAKE_DIR, "--target", "build.ninja"],
        log,
        True,
        cwd=config.ROOT,
    )
    adopted = objcache.adopt(CMAKE_DIR, _ninja())
    if adopted and not quiet:
        print(f"objcache: {adopted} objects built before the cache kept")
    cmd = ["cmake", "--build", CMAKE_DIR, "--target", title]
    # (default 8. More is no faster on a 6P+4E/16-thread CPU: botw's full build at -j 16 did the same work per slot as at
    # -j 8 - each clang ran about twice as slow - and its longest chunk, main_126, went from 560 s to 1014 s, the whole build)
    cmd += ["-j", str(jobs or 8)]
    rc, tail = run_logged(cmd, log, quiet, cwd=config.ROOT)
    hits, made = objcache.take_stats(CMAKE_DIR)
    if (hits or made) and not quiet:
        print(f"objcache: {hits} compiles copied from the cache, {made} compiled")
    objcache.trim()
    if rc:
        if quiet:
            print(tail)
        sys.exit(f"{title}: build failed (full log: build/{title}/build.log)")
    sync_play_exe(g)
    import manifest

    manifest.write(g)  # (build/<title>/manifest.json: the game's card in nxhub)
    import shader_aot
    import shaders

    if not shader_aot.current(
        g
    ):  # (every stage in the game's files, pipeline/shader_aot.py)
        shader_aot.update(g, quiet=quiet)
    shaders.resume_background(
        g
    )  # (after a translator change: the stages left to translate again, if it stopped)
    shaders.install(
        g
    )  # (rundir/shaders.pak: the game's translated shaders, pipeline/shaders.py)
    if not quiet:
        print(f"{title}: built {g['priv']} ({time.time() - t0:.0f}s)")
    return g
