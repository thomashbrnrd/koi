"""A game for a PC's processor (x86-64): its ARM64 code translated to LLVM's language, compiled, and linked as a library that
koi_engine loads (NX_GAME_PACK/game.dll). No Windows SDK on a player's PC: runtime64/cpu_ir has the few headers it takes.

  ir.exports()       build/engine/exports.def: what koi_engine gives to a game's code
  ir.library(title)  build/<title>/pack/game.dll
  ir.pack(title)     the game for koi_engine (NX_GAME_PACK): build/<title>/pack/
  ir.prepare(title)  all a player's PC needs for it: pack, every shader
"""

import concurrent.futures
import glob
import json
import os
import shutil
import subprocess
import sys
from pathlib import Path

import build
import config

CPU_IR = os.path.join(config.RT64, "cpu_ir")
# Called by the generated code (tools/gen.py, pipeline/a64ir.py), besides the native versions of the game's own functions
RUNTIME = [
    "hle_libunwind_jumpto",
    "rt_dispatch",
    "rt_svc",
    "rt_brk",
    "rt_udf",
    "rt_wfe",
    "rt_ticks",
    "rt_frame_vblanks",
    "rt_frame_ratio",
    "rt_fixed_frame_rate",
    "rt_frame_step_rate",
    "rt_sync_interval",
    "rt_lp_filter",
    "rt_setjmp_slot",
    "rt_hle_check",
    "fnprof_hit",
    "simd_d2s_slow@@16",
    "simd_fix_d@@40",
    "simd_fix_s@@40",
    "simd_fromint_slow_d@@40",
    "simd_fromint_slow_s@@40",
    "simd_fzop_d@@40",
    "simd_fzop_s@@40",
    "simd_nan1_d@@16",
    "simd_nan1_s@@16",
    "simd_nan2_d@@24",
    "simd_nan2_s@@24",
    "simd_vfzop_s@@64",
    "simd_vfzop_d@@64",
    "simd_vslow_s@@64",
    "simd_vslow_d@@64",
    "memcpy",
    "memmove",
    "memset",
    "memcmp",
    "strlen",
    "__chkstk",
    "__C_specific_handler",
    "_setjmp",
]


def exports():
    sys.path.insert(0, os.path.join(config.TOOLS, "hle"))
    import hlehash
    import nce

    out = os.path.join(config.BUILD, "engine")
    os.makedirs(out, exist_ok=True)
    names = RUNTIME + sorted({nce.c_hle_name(m.name) for m in hlehash.marks()})
    build.write_if_changed(
        os.path.join(out, "exports.def"),
        "EXPORTS\n" + "".join(f"    {n}\n" for n in names),
    )


def tool(name):
    return shutil.which(name) or os.path.join("C:/Program Files/LLVM/bin", name)


def compile_all(jobs, progress):
    """jobs: (size, [commands]) - the largest first, or they end alone."""
    jobs.sort(key=lambda j: -j[0])
    total, done = sum(j[0] for j in jobs) or 1, 0

    def one(job):
        for cmd in job[1]:
            r = subprocess.run(
                cmd, capture_output=True, text=True, errors="replace", check=False
            )
            if r.returncode:
                return f"{' '.join(cmd)}\n{(r.stdout + r.stderr)[-3000:]}"

    # (two threads in three: at one each, a clang takes twice as long, and the PC is no longer usable)
    with concurrent.futures.ThreadPoolExecutor(
        max(2, (os.cpu_count() or 4) * 2 // 3)
    ) as pool:
        todo = {pool.submit(one, j): j[0] for j in jobs}
        for f in concurrent.futures.as_completed(todo):
            if f.result():
                pool.shutdown(cancel_futures=True)
                sys.exit(f.result())
            done += todo[f]
            progress(done / total)


def library(title, progress=lambda done: None):
    g = build.load_game(title)
    os.makedirs(g["gen"], exist_ok=True)
    build.gen(title)
    progress(0.1)
    obj = os.path.join(g["out"], "obj")
    os.makedirs(
        obj, exist_ok=True
    )  # (still there: a try that stopped, whose objects are good)
    mods = sorted(
        ((m["name"], int(m["base"])) for m in g["modules"]), key=lambda m: m[1]
    )
    clang = tool("clang")
    include = ["-nostdlibinc", "-I", os.path.join(CPU_IR, "include"), "-I", config.RT64]
    c = [
        clang,
        "-c",
        f"-march={config.MARCH}",
        "-fno-strict-aliasing",
        "-w",
        "-Wno-return-type",
        "-DSIMD_OUTLINE",
        *include,
    ]
    objects, jobs = [], []

    def add(src, name, commands):
        objects.append(os.path.join(obj, name + ".o"))
        if not (
            os.path.exists(objects[-1])
            and os.path.getmtime(objects[-1]) > os.path.getmtime(src)
        ):
            jobs.append(
                (
                    os.path.getsize(src),
                    [[*cmd, "-o", out] for cmd, out in commands(objects[-1])],
                )
            )

    add(
        os.path.join(CPU_IR, "game.c"),
        "game",
        lambda o: [([*c, "-O2", os.path.join(CPU_IR, "game.c")], o)],
    )
    for name, _ in mods:
        folder = os.path.join(g["gen"], name)
        sizes = json.loads(Path(os.path.join(folder, "chunks.json")).read_text())
        for ll in glob.glob(os.path.join(folder, "*.ll")):
            stem = os.path.basename(ll)[:-3]
            big = sizes.get(stem, 0)
            opt = (
                "-O0"
                if big > build.BIG_INSNS[1]
                else "-O1"
                if big > build.BIG_INSNS[0]
                else "-O2"
            )
            helpers = os.path.join(obj, f"{name}_{stem}.bc")
            retry = (
                []
                if opt == "-O2"
                else [
                    config.PYTHON,
                    "-E",
                    "-s",
                    os.path.join(config.ROOT, "pipeline", "ircc.py"),
                ]
            )
            add(
                ll,
                f"{name}_{stem}",
                lambda o, ll=ll, opt=opt, helpers=helpers, retry=retry: [
                    ([*c, "-emit-llvm", "-O2", ll[:-3] + "_t.c"], helpers),
                    (
                        [
                            *retry,
                            clang,
                            "-c",
                            opt,
                            f"-march={config.MARCH}",
                            "-Wno-override-module",
                            "-mllvm",
                            "-grow-region-complexity-budget=1000",
                            ll,
                            "-Xclang",
                            "-mlink-builtin-bitcode",
                            "-Xclang",
                            helpers,
                        ],
                        o,
                    ),
                ],
            )
        for src in glob.glob(os.path.join(folder, "*.c")):
            stem = os.path.basename(src)[:-2]
            if not stem.endswith("_t"):
                opt = "-O0" if sizes.get(stem, 0) > build.BIG_C_INSNS else "-O1"
                add(
                    src,
                    f"{name}_{stem}",
                    lambda o, src=src, opt=opt: [([*c, opt, src], o)],
                )
    compile_all(jobs, lambda done: progress(0.1 + 0.88 * done))
    out = os.path.join(g["out"], "pack")
    os.makedirs(out, exist_ok=True)
    tables = [
        f"{name}_{t}" for name, _ in mods for t in ("fn_addrs", "fn_ptrs", "fn_count")
    ]
    engine = os.path.join(config.BUILD, "engine")
    answers = os.path.join(obj, "link.txt")  # (more objects than a command line takes)
    with open(answers, "w", encoding="utf-8") as f:
        f.writelines(f'"{o}"\n' for o in objects)
        f.writelines(f"/export:{t},DATA\n" for t in tables)
    subprocess.run(
        [
            tool("lld-link"),
            "/dll",
            "/noentry",
            "/nodefaultlib",
            f"/out:{os.path.join(out, 'game.dll')}",
            "/opt:noref",
            f"@{answers}",
            os.path.join(engine, "koi_engine.lib"),
        ],
        check=True,
    )
    os.remove(os.path.join(out, "game.lib"))
    shutil.rmtree(obj)
    progress(1)


def pack(title, progress=lambda done: None):
    import nce

    library(title, progress)
    g = build.load_game(title)
    mods = sorted(
        ((m["name"], int(m["base"])) for m in g["modules"]), key=lambda m: m[1]
    )
    hle, _, _, fn_hashes = build.hle_select(g, mods)
    text = nce.describe(g, fn_hashes) + [
        f"active {n}" for n in sorted({n for m in hle.values() for n in m})
    ]
    text += [f"module {name} {base:x}" for name, base in mods]
    build.write_if_changed(
        os.path.join(g["out"], "pack", "game.txt"), "\n".join(text) + "\n"
    )


def prepare(title, progress=lambda step, done: None):
    import nce
    import shader_aot
    import shaders

    g = build.load_game(title)
    os.makedirs(g["rundir"], exist_ok=True)
    sdir = os.path.join(g["out"], "shaders")
    made = lambda: (
        len(os.listdir(os.path.join(sdir, shaders.XLATE)))
        / sum(
            1 for _ in Path(os.path.join(sdir, "jobs.jsonl")).read_text().splitlines()
        )
    )
    with nce.watch(progress, "translate", made):
        shader_aot.update(g, scan_all=True)
    shaders.install(g)
    pack(title, lambda done: progress("compile", done))
    print(f"{title}: ready", flush=True)


if __name__ == "__main__":
    pack(sys.argv[1], lambda done: print(f"{done:.3f}", flush=True)) if len(
        sys.argv
    ) > 1 else exports()
