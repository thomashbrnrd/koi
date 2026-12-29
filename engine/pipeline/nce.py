"""NCE backend build (Apple arm64): the game's modules rewritten offline and embedded in the executable as signed code.

  nce.gen(title)    games/<title>/game.toml -> build/<title>/nce/: each module through tools/nce/patch_nso.py
                    (<module>.patched.bin, layout.json, gates.tsv, sites.tsv), then for CMake:
                      embed.S         the images: code into __TEXT (Apple allows one executable segment), the rest into
                                      a writable segment of its own per module (copy on write when placed)
                      nce_images.c    their layout and gate tables (runtime64/cpu_nce/nce.h NceImage)
                      modules.c       the game's module list and identity (pipeline/build.py write_modules_c)
                      game.cmake      nx_game_nce(<title>_nce ...) (cmake/nxnative.cmake)
  nce.build(title)  gen + CMake: build/<title>/<title>_nce, sharing build/<title>/rundir with the IR build
  nce.engine()      one executable for every game, build/engine/koi_engine, with no game in it
  nce.pack(title)   the game for it (NX_GAME_PACK): build/<title>/pack/, made without a compiler
  nce.install(id, packages) a game's files -> ready to play, on a player's Mac
  nce.prepare(title) all a player's Mac needs for it, without a compiler: pack, every shader, macOS's cache filled
  nce.verify(title) tools/nce/equiv.py on every module (each rewritten site against the original instruction)
  nce.run(title)    the NCE build in a window (rundir/nce_run_<n>.log)

The modules keep their game.toml bases ("guest address = host address", as the IR backend). docs/IOS.md.
"""

import contextlib
import hashlib
import json
import os
import runpy
import select
import shutil
import subprocess
import sys
import threading
from pathlib import Path

import build
import config

PAGE = 0x4000
PATCHER = os.path.join(config.TOOLS, "nce", "patch_nso.py")
EQUIV = os.path.join(config.TOOLS, "nce", "equiv.py")
KINDS = {
    "svc": "NCE_SVC",
    "cntpct": "NCE_CNTPCT",
    "cntvct": "NCE_CNTVCT",
    "hle": "NCE_HLE",
}


def nce_dir(g):
    return os.path.join(g["out"], "nce")


def file_hash(*paths):
    h = hashlib.sha256()
    for p in paths:
        h.update(Path(p).read_bytes())
    return h.hexdigest()


def module_words(g, mods):
    """games/<title>/patches.py WORDS {guest address: (old, new instruction)}, by module: '<offset>:<old>:<new>,...'"""
    path, out = os.path.join(g["dir"], "patches.py"), {n: [] for n, _ in mods}
    words = runpy.run_path(path).get("WORDS", {}) if os.path.exists(path) else {}
    for a, (old, new) in sorted(words.items()):
        name, base = max((m for m in mods if m[1] <= a), key=lambda m: m[1])
        out[name].append(f"{a - base:x}:{old:x}:{new:x}")
    return {n: ",".join(w) for n, w in out.items()}


def patch_modules(g, mods, hle, quiet=False):
    """Rewrite each module whose NSO, HLE list, words or rewriter changed (a stamp per module)."""
    words = module_words(g, mods)
    out = nce_dir(g)
    os.makedirs(out, exist_ok=True)
    layouts = {}
    for name, _ in mods:
        nso = os.path.join(g["root"], "exefs", name)
        hle_list = os.path.join(out, f"hle_{name}.txt")
        build.write_if_changed(hle_list, "".join(n + "\n" for n in sorted(hle[name])))
        stamp_path = os.path.join(out, f"{name}.stamp")
        stamp = file_hash(nso, hle_list, PATCHER) + words[name]
        layout = os.path.join(out, f"{name}.layout.json")
        if not (
            os.path.exists(layout)
            and os.path.exists(stamp_path)
            and Path(stamp_path).read_text() == stamp
        ):
            r = subprocess.run(
                [
                    config.PYTHON,
                    "-E",
                    "-s",
                    PATCHER,
                    nso,
                    out,
                    name,
                    "--hle",
                    hle_list,
                    "--words",
                    words[name],
                ],
                capture_output=quiet,
                text=True,
                check=False,
            )
            if r.returncode:
                sys.exit(
                    f"{g['title']}: NCE rewrite of {name} failed\n{(r.stdout or '') + (r.stderr or '')}"
                )
            Path(stamp_path).write_text(stamp)
        layouts[name] = json.loads(Path(layout).read_text())
    return layouts


def check_bases(mods, layouts):
    """The rewritten images are larger (key page, patch area): each must still end below the next module's base."""
    for (name, base), nxt in zip(mods, mods[1:] + [(None, None)]):
        end = base + layouts[name]["size"]
        if base % PAGE:
            sys.exit(f"{name}: base {base:#x} is not 16 KB aligned (Apple pages)")
        if nxt[1] is not None and end > nxt[1]:
            sys.exit(
                f"{name}: the rewritten image ends at {end:#x}, past {nxt[0]} at {nxt[1]:#x}: move the bases in "
                f"game.toml (python nx.py new spaces them 4 MB apart)"
            )


def c_hle_name(n):
    import re

    return "hle_" + re.sub(
        r"[^A-Za-z0-9_]", "_", n
    )  # (tools/gen.py sanitize: the IR backend links the same symbol)


def write_images_c(g, mods, layouts):
    out = nce_dir(g)
    lines = ["// (generated by nxnative pipeline/nce.py)", '#include "cpu_nce/nce.h"']
    hle_fns = set()
    for i, (name, _) in enumerate(mods):
        L = layouts[name]
        lines.append(
            f"extern const uint8_t nce_{name}_x0[], nce_{name}_w[], nce_{name}_x1[];"
        )
        gates = []
        for line in (
            Path(os.path.join(out, f"{name}.gates.tsv")).read_text().splitlines()
        ):
            ret, kind, arg, orig = line.split("\t")
            orig = int(orig, 16)
            if kind == "hle":
                hle_fns.add(arg)
                gates.append(
                    f'    {{{ret}, {orig:#x}, NCE_HLE, 0, "{arg}", {c_hle_name(arg)}}},'
                )
            else:
                gates.append(
                    f"    {{{ret}, {orig:#x}, {KINDS[kind]}, {int(arg)}, 0, 0}},"
                )
        for n in sorted(hle_fns):
            lines.append(f"void {c_hle_name(n)}(Cpu *c);")
        hle_fns = set()  # (declared once per module: duplicates are harmless C anyway)
        lines.append(f"static const NceGate gates_{name}[] = {{")
        lines += sorted(gates, key=lambda s: int(s.split(",")[0].strip(" {"), 16)) or [
            "    {0}"
        ]
        lines.append("};")
    lines.append("const NceImage g_nce_images[] = {")
    for name, _ in mods:
        L = layouts[name]
        w_off = (L["text_end"] + PAGE - 1) & ~(PAGE - 1)
        ngates = sum(
            1
            for _ in Path(os.path.join(out, f"{name}.gates.tsv"))
            .read_text()
            .splitlines()
        )
        lines.append(
            f'    {{"{name}", nce_{name}_x0, nce_{name}_w, nce_{name}_x1, {w_off:#x}, {L["patch_off"]:#x}, '
            f"{L['size']:#x}, {L['text_end']:#x}, {L['ro_off']:#x}, {L['data_off'] - L['ro_off']:#x}, "
            f"{L['data_off']:#x}, {L['key_page_off'] - L['data_off']:#x}, {L['key_page_off']:#x}, gates_{name}, {ngates}}},"
        )
    lines += ["};", f"const int g_nce_nimages = {len(mods)};", ""]
    build.write_if_changed(os.path.join(out, "nce_images.c"), "\n".join(lines))


def write_embed_s(g, mods, layouts):
    """The images as three sections each, 16 KB aligned (the loader vm_remaps whole pages back into place)."""
    out = nce_dir(g)
    asm, flags = (
        [
            "// (generated by nxnative pipeline/nce.py: the rewritten modules, runtime64/cpu_nce/nce.c places them)"
        ],
        [],
    )
    for i, (name, _) in enumerate(mods):
        L = layouts[name]
        img = os.path.join(out, f"{name}.patched.bin").replace("\\", "/")
        w_off = (L["text_end"] + PAGE - 1) & ~(PAGE - 1)
        for sym, sect, lo, hi in (
            (f"nce_{name}_x0", f"__TEXT,__nce{i}x0", 0, w_off),
            (f"nce_{name}_w", f"__NCE{i}W,__img", w_off, L["patch_off"]),
            (f"nce_{name}_x1", f"__TEXT,__nce{i}x1", L["patch_off"], L["size"]),
        ):
            asm += [
                f"    .section {sect}",
                "    .p2align 14",
                f"    .globl _{sym}",
                f"_{sym}:",
                f'    .incbin "{img}", {lo:#x}, {hi - lo:#x}',
                "    .p2align 14",
            ]
        flags.append(f"-Wl,-segprot,__NCE{i}W,rw,rw")
    build.write_if_changed(os.path.join(out, "embed.S"), "\n".join(asm) + "\n")
    return flags


def gen(title, quiet=False):
    g = build.load_game(title)
    os.makedirs(g["rundir"], exist_ok=True)
    mods = sorted(
        ((m["name"], int(m["base"])) for m in g["modules"] if not m.get("nro")),
        key=lambda m: m[1],
    )
    hle, _report, _, fn_hashes = build.hle_select(g, mods)
    layouts = patch_modules(g, mods, hle, quiet)
    check_bases(mods, layouts)
    write_images_c(g, mods, layouts)
    flags = write_embed_s(g, mods, layouts)
    out = nce_dir(g)
    build.write_modules_c(
        g, mods, fn_hashes, os.path.join(out, "modules.c"), recompiled=False
    )
    q = lambda p: '"' + p.replace("\\", "/") + '"'
    deps = [os.path.join(out, f"{n}.patched.bin") for n, _ in mods]
    text = [
        f"# (generated by nxnative pipeline/nce.py for games/{title})",
        f"nx_game_nce({title}_nce",
        f"    OUT {q(g['out'])}",
        f"    RUNDIR {q(g['rundir'])}",
        f"    SOURCES {q(os.path.join(out, 'modules.c'))} {q(os.path.join(out, 'nce_images.c'))} {q(os.path.join(out, 'embed.S'))}",
        f"    IMAGES {' '.join(q(d) for d in deps)}",
        f"    LINK_FLAGS {' '.join(flags)})",
        "",
    ]
    build.write_if_changed(os.path.join(out, "game.cmake"), "\n".join(text))
    if not quiet:
        for name, _ in mods:
            L = layouts[name]
            print(
                f"{title}: {name:7} {L['stats']} -> {L['size']:#x} bytes, {L['gates']} gates"
            )
    return g


def build_exe(title, jobs=None):
    g = gen(title)
    build.use_game_tree(title)
    build.cmake_configure()
    # (a configured tree from before this game had an NCE build: CMake picks up the new game.cmake on reconfigure)
    subprocess.run(
        ["cmake", build.CMAKE_DIR], cwd=config.ROOT, capture_output=True, check=False
    )
    cmd = ["cmake", "--build", build.CMAKE_DIR, "--target", f"{title}_nce"] + (
        ["-j", str(jobs)] if jobs else []
    )
    if subprocess.run(cmd, cwd=config.ROOT, check=False).returncode:
        sys.exit(f"{title}: NCE build failed")
    import shaders

    shaders.install(g)
    import manifest

    exe = os.path.join(g["out"], f"{title}_nce")
    if g["exe"] == exe:
        manifest.write(
            g
        )  # (build/<title>/manifest.json: the game's card in nxhub, this backend's executable)
    print(f"{title}: built {exe}")
    return g, exe


def engine():
    """build/engine/koi_engine (runtime64/cpu_nce/pack/pack.c): built in the shared tools' tree."""
    sys.path.insert(0, os.path.join(config.TOOLS, "hle"))
    import hlehash

    names = sorted({m.name for m in hlehash.marks()})
    out = os.path.join(config.BUILD, "engine")
    os.makedirs(out, exist_ok=True)
    build.tools()
    text = [
        "// (generated by nxnative pipeline/nce.py: the native versions of functions a game defines itself)",
        '#include "rt64.h"',
    ]
    text += [f"void {c_hle_name(n)}(Cpu *c);" for n in names] + [
        "const HleImplEntry g_hle_marked[] = {"
    ]
    text += [f'    {{"{n}", {c_hle_name(n)}}},' for n in names] + ["    {0}};", ""]
    build.write_if_changed(os.path.join(out, "marked.c"), "\n".join(text))
    subprocess.run(
        ["cmake", build.HUB_DIR], cwd=config.ROOT, capture_output=True, check=False
    )  # (marked.c new: the target appears)
    if subprocess.run(
        ["cmake", "--build", build.HUB_DIR, "--target", "koi_engine"],
        cwd=config.ROOT,
        check=False,
    ).returncode:
        sys.exit("koi_engine: build failed")
    return os.path.join(out, "koi_engine")


# One more when the engine can no longer play the games installed before: Koï then asks to install them again (app/main.cpp)
RECIPE = Path(os.path.join(config.ROOT, "pipeline", "recipe")).read_text().strip()


def describe(g, fn_hashes):
    """game.txt's lines on the game itself (its code: pack, ir.pack)"""
    video = g.get("video", {})
    scale = video.get("render_scale", 0)
    textures = video.get("texture_pack", "")
    text = [
        f"title {g.get('name', g['title'])}",
        f"root {g['root']}",
        f"save {g.get('save', 'save')}",
        f"version {build.display_version(g)}",
        f"recipe {RECIPE}",
        f"scale { ({'match': -1, 'dynamic': -2}.get(scale, scale)) }",
        "native {} {}".format(*video.get("native", [1920, 1080])),
        f"min_width {int(video.get('scale_min_width', 0))}",
        "textures "
        + (os.path.normpath(os.path.join(g["out"], textures)) if textures else ""),
    ]
    text += [
        f"env {k} {v}" for k, v in (g.get("env") or {}).items() if k != "NX_LANGUAGE"
    ]
    return text + [f"hash {n} {h}" for n, h in sorted(fn_hashes.items())]


def pack(title, quiet=False):
    g = build.load_game(title)
    os.makedirs(g["rundir"], exist_ok=True)
    mods = sorted(
        ((m["name"], int(m["base"])) for m in g["modules"] if not m.get("nro")),
        key=lambda m: m[1],
    )
    hle, _, _, fn_hashes = build.hle_select(g, mods)
    layouts = patch_modules(g, mods, hle, quiet)
    check_bases(mods, layouts)
    src, out = nce_dir(g), os.path.join(g["out"], "pack")
    os.makedirs(out, exist_ok=True)
    text = describe(g, fn_hashes)
    for name, base in mods:
        L = layouts[name]
        w_off = (L["text_end"] + PAGE - 1) & ~(PAGE - 1)
        n = (
            base,
            w_off,
            L["patch_off"],
            L["size"],
            L["text_end"],
            L["ro_off"],
            L["data_off"] - L["ro_off"],
            L["data_off"],
            L["key_page_off"] - L["data_off"],
            L["key_page_off"],
        )
        text.append(f"module {name} " + " ".join(f"{v:x}" for v in n))
        gates = [
            line.rstrip("\n").split("\t")
            for line in Path(os.path.join(src, f"{name}.gates.tsv"))
            .read_text()
            .splitlines()
        ]
        for ret, kind, arg, orig in sorted(gates, key=lambda t: int(t[0], 16)):
            text.append(
                f"gate {int(ret, 16):x} {int(orig, 16):x} {list(KINDS).index(kind)} "
                + (f"0 {arg}" if kind == "hle" else str(int(arg)))
            )
        dst = os.path.join(out, f"{name}.patched.bin")
        if os.path.exists(dst):
            os.unlink(dst)
        os.link(os.path.join(src, f"{name}.patched.bin"), dst)
    build.write_if_changed(os.path.join(out, "game.txt"), "\n".join(text) + "\n")
    return out


STALLED = 120  # seconds without one more shader: macOS's compilers hang, the installation stops


def prepare(title, progress=lambda step, done: None):
    """The game ready to play with koi_engine: its code (pack), every shader in its files as MSL text, then what macOS
    makes of them, kept in its own cache - so a level's first frame doesn't wait (runtime64/nvn/metal/exec.m)."""
    import shader_aot
    import shaders

    exe = os.path.join(config.BUILD, "engine", "koi_engine")
    env = dict(os.environ, NX_GAME_PACK=pack(title, True))
    g = build.load_game(title)
    shaders.as_text()
    sdir = os.path.join(g["out"], "shaders")
    count = lambda d: (
        len(os.listdir(os.path.join(sdir, d)))
        if os.path.isdir(os.path.join(sdir, d))
        else 0
    )
    jobs = lambda: sum(
        1 for _ in Path(os.path.join(sdir, "jobs.jsonl")).read_text().splitlines()
    )  # (there once the files are scanned)
    with watch(
        progress,
        "translate",
        lambda: (count(shaders.XLATE) + count(shaders.XLATE_MTL)) / 2 / jobs(),
    ):
        shader_aot.update(g, scan_all=True)
    shaders.install(g)
    total, done = count(shaders.XLATE_MTL), 0
    n = max(
        2, min(4, (os.cpu_count() or 4) - 2)
    )  # (at 8, a Mac froze during this step)
    for parts in (
        [f"{i}/{n}" for i in range(n)],
        ["1"],
    ):  # (the text side by side, then the known pipelines)
        r, w = os.pipe()  # (a dot for each shader made)
        ps = [
            subprocess.Popen(
                [exe], cwd=g["rundir"], env=dict(env, NX_PREPARE=p), stdout=w
            )
            for p in parts
        ]
        os.close(w)
        while True:
            if (
                len(parts) > 1 and not select.select([r], [], [], STALLED)[0]
            ):  # (the known pipelines print no dot)
                for p in ps:
                    p.kill()
                sys.exit(f"{title}: preparing the graphics stalled")
            if not (dots := os.read(r, 4096)):
                break
            done += len(dots)
            progress("compile", done / total)
        os.close(r)
        if any(p.wait() for p in ps):
            sys.exit(f"{title}: preparing the graphics failed")
    print(f"{title}: ready", flush=True)


@contextlib.contextmanager
def watch(progress, step, share):
    """progress(step, share()) twice a second while the block runs."""
    stop = threading.Event()

    def look():
        while not stop.wait(0.5):
            try:
                progress(step, share())
            except (OSError, ZeroDivisionError):  # (not started yet)
                pass

    t = threading.Thread(target=look)
    t.start()
    try:
        yield
    finally:
        stop.set()
        t.join()


# When each step of an installation starts and ends, of the whole (Mario Kart 8 Deluxe on an M-series Mac, on a 6-core PC)
STEPS = {"unpack": (0, 0.35), "translate": (0.35, 0.52), "compile": (0.52, 1)}
if os.name == "nt":
    STEPS = {"unpack": (0, 0.1), "translate": (0.1, 0.2), "compile": (0.2, 1)}


def install(title_id, packages, new):
    """A game's packages -> NX_HOME/game, all that koi_engine needs: files (its own), sysdata, pack, run (where it runs). Prints
    the progress, {"frac": 0..1} a line; everything else goes to the error output. new(title, packages, name): nx.py's."""
    out, last = os.fdopen(os.dup(1), "w"), 0
    os.dup2(2, 1)

    def progress(step, done):
        nonlocal last
        a, b = STEPS[step]
        at = a + (b - a) * min(1, done)
        if at - last >= 0.001:
            last = at
            print(json.dumps({"frac": round(at, 3)}), file=out, flush=True)

    title = title_id.lower()
    profile, known = (
        os.path.join(config.GAMES, title),
        os.path.join(config.ROOT, "games"),
    )
    for t in os.listdir(known):
        toml = os.path.join(known, t, "game.toml")
        if os.path.exists(toml) and f'title_id = "{title_id.upper()}"' in Path(
            toml
        ).read_text(encoding="utf-8"):
            shutil.copytree(os.path.join(known, t), profile, dirs_exist_ok=True)
    files = os.path.join(config.DATA, title)
    sys.path.insert(0, os.path.join(config.TOOLS, "unpack"))
    import nxunpack

    size = sum(nxunpack.unpacked_size(p) for p in packages)
    with watch(
        progress,
        "unpack",
        lambda: os.path.getsize(os.path.join(files + ".part", "romfs.bin")) / size,
    ):
        new(title, packages)
    if os.name == "nt":
        import ir

        ir.prepare(title, progress)
    else:
        prepare(title, progress)
    g, game = build.load_game(title), os.path.join(config.HOME, "game")
    shutil.rmtree(game, ignore_errors=True)
    os.makedirs(game)
    for src, name in (
        (g["root"], "files"),
        (os.path.join(g["out"], "pack"), "pack"),
        (g["rundir"], "run"),
    ):
        os.rename(src, os.path.join(game, name))
    sys.path.insert(0, os.path.join(config.TOOLS, "unpack"))
    import mii

    mii.write(config.KEYS, os.path.join(game, "sysdata"))


def verify(title, jobs=None):
    g = build.load_game(title)
    ok = True
    for m in g["modules"]:
        if m.get("nro"):
            continue
        cmd = [
            config.PYTHON,
            "-E",
            "-s",
            EQUIV,
            nce_dir(g),
            m["name"],
            os.path.join(g["root"], "exefs", m["name"]),
        ]
        r = subprocess.run(
            cmd + (["--jobs", str(jobs)] if jobs else []),
            capture_output=True,
            text=True,
            check=False,
        )
        tail = [
            l
            for l in r.stdout.splitlines()
            if l.startswith(("EQUIV", "DIFF", "NOEFF", "MUTMISS"))
        ]
        print("\n".join(tail[-20:]) or r.stderr[-2000:])
        ok &= r.returncode == 0
    stamp = os.path.join(nce_dir(g), "equiv.ok")  # (nx.py ios check reads it)
    if ok:
        Path(stamp).write_text("ok\n")
    elif os.path.exists(stamp):
        os.remove(stamp)
    return ok


def run(title, seconds=60, shots="300,600,1200,1800", rest=()):
    """The NCE build in a window, as nx.py run does for the IR one (its log: rundir/nce_run_<n>.log)."""
    import glob

    g = build.load_game(title)
    exe = os.path.join(g["out"], f"{title}_nce")
    if not os.path.exists(exe):
        build_exe(title)
    n = len(glob.glob(os.path.join(g["rundir"], "nce_run_*.log"))) + 1
    log = os.path.join(g["rundir"], f"nce_run_{n}.log")
    env = dict(os.environ, NX_SHOT_AT=shots)
    env.setdefault("NX_NO_AUDIO", "1")  # (automated runs are silent)
    os.makedirs(os.path.join(g["rundir"], "build", "frames"), exist_ok=True)
    with open(log, "w") as f:
        try:
            rc = subprocess.run(
                [exe, g["root"], *rest],
                cwd=g["rundir"],
                env=env,
                stdout=f,
                stderr=subprocess.STDOUT,
                timeout=seconds,
                check=False,
            ).returncode
        except subprocess.TimeoutExpired:
            rc = None
    fatal = [
        l
        for l in Path(log).read_text(errors="replace").splitlines()
        if l.startswith(("FATAL", "*** signal"))
    ]
    print(
        f"{title} (NCE): {f'ran {seconds}s' if rc is None else f'exit {rc}'}"
        f"{'; ' + fatal[0].strip() if fatal else ''}  ({os.path.relpath(log, config.ROOT)})"
    )
    return 0 if rc in (None, 0) else 1
