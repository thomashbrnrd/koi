"""Shader translation ahead of time: every stage a game has (pipeline/shader_aot.py) and every one a run went without,
translated by tools/nxshader (eden's shader_recompiler; nxxlate) and packed into rundir/shaders.pak.

The runtime translates too, with the same translator: a stage the pak lacks is translated on a worker thread while
the game runs (runtime64/nvn/shaders.c nx_shader_fallback) and draws from the next frame or so. It still logs a job -
the code, its compiler constants and what shapes the translation - to rundir/shader_misses.jsonl, with the code blobs
in rundir/shader_in/, so the next pak has it. update() then:

  1. merges the new jobs into build/<title>/shaders/jobs.jsonl and their blobs into build/<title>/shaders/in/,
  2. translates the jobs that have no output yet with nxxlate: xlate/<key>.entry (the pak entry, the same bytes the
     runtime's fallback makes), or xlate/<key>.fail (not retried until the translator changes),
  3. packs every entry into build/<title>/shaders/shaders.pak and copies it into the rundir.

nx.py run calls it after a round that logged misses and runs again (with the fallback off: NX_SHADER_XLATE=0, so a
run reproduces its misses), as it does for missing entry points. Each miss also becomes a row of
games/<title>/shader_manifest.tsv (pipeline/shader_aot.py record): the next pak is made with it ahead of time.

shaders.pak (little-endian; runtime64/nvn/shaders.c reads it):
  header   'NXSP', u32 version (PAK_VERSION = runtime64/nvn/xlate.h NXS_PAK_VERSION), u32 count, u32 0
  index    count x {u64 key, u64 offset, u32 size, u32 0}, sorted by key (a big game's pak is past 4 GB)
  entries  8-byte aligned, as nxxlate writes them (the format: tools/nxshader/nxshader.cpp)

The pak's graphics entries are single stages (jobs of kind "vs" / "fs", keyed by runtime64/nvn/shaders.c
nx_stage_key), linked into pipelines at run time. Program jobs ("gfx": both stages and the draw state, what the
runtime logged before it keyed stages) are not translated; their stages' facts still feed the manifest.

The entries are for the Vulkan backend (runtime64/nvn/vulkan). On macOS the backend is Metal (runtime64/nvn/metal):
metal_update() makes each entry again with the stage's metallib in place of the SPIR-V and Metal slots for the
bindings (pipeline/shaders_msl.py: xlate/<key>.entry -> xlate_mtl/<key>.entry, or .fail), and those are packed. The
runtime's fallback is Vulkan's alone (NX_NO_XLATE on Apple, CMakeLists.txt): it would need the same at run time.
"""

import glob
import hashlib
import json
import os
import shutil
import struct
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import config

PAK_VERSION = 4
STAGES = {"vs": 0, "fs": 1, "gs": 2, "ts": 3, "ms": 4, "cs": 5}
METAL = sys.platform == "darwin"  # (the runtime's backend there: shaders as metallibs)
SDK = "macosx"  # (what they are compiled for; as_text: 'source')
# NVN texture targets, by the names a job's textures carry (runtime64/nvn/vulkan/exec.c bound_textures_json; xlate.h)
TEX_TYPES = {
    "1d": 0,
    "2d": 1,
    "3d": 2,
    "1darray": 3,
    "2darray": 4,
    "2dms": 5,
    "2dmsarray": 6,
    "rect": 7,
    "cube": 8,
    "cubearray": 9,
    "buffer": 10,
}
XLATE = "xlate"  # (build/<title>/shaders/xlate/: nxxlate's outputs)
XLATE_MTL = "xlate_mtl"  # (macOS: the entries for Metal, pipeline/shaders_msl.py)
OLD = "old"  # (xlate/old/: entries an earlier translator made, packed until this one has redone them)
BG_LOCK, BG_LOG = (
    "background.pid",
    "background.log",
)  # (build/<title>/shaders/: the background translation's)
BG_CHUNK = 2000  # (stages per nxxlate run in the background: it checks between them whether to go on)


def translator_sources():
    root = config.ROOT
    if config.PLAYER:  # (Koï has the translator alone)
        import build

        return [build.NXXLATE]
    srcs = []
    for pat in (
        "tools/nxshader/**/*",
        "third_party/eden/src/**/*",
        "third_party/sirit/include/**/*",
        "third_party/sirit/src/**/*",
    ):
        srcs += [
            p
            for p in glob.glob(os.path.join(root, pat), recursive=True)
            if os.path.isfile(p)
        ]
    srcs.append(os.path.join(root, "runtime64", "nvn", "xlate.h"))
    return sorted(srcs)


def translator_stamp():
    """A hash of the translator's sources: outputs made by another translator are translated again
    (xlate/translator.txt holds the stamp they were made with)."""
    h = hashlib.sha256()
    for f in translator_sources():
        h.update(os.path.relpath(f, config.ROOT).replace(os.sep, "/").encode())
        h.update(Path(f).read_bytes().replace(b"\r\n", b"\n"))
    return h.hexdigest()[:16]


def batch_line(j):
    """A job as nxxlate's batch line (tools/nxshader/nxxlate.cpp)"""
    k = j["kind"]
    st = j[k]
    state = j.get("state") or {}
    kinds = (
        state.get({"vs": "attr", "ms": "attr", "fs": "fout", "gs": "topo"}.get(k, ""))
        or []
    )  # (gs: the input primitive)
    kd = "".join(str(int(x)) for x in (list(kinds) + [0] * 32)[:32])
    tex = []
    for loc, v in list((st.get("tex") or {}).items()) + list(
        (st.get("img") or {}).items()
    ):
        cb, off = loc.split(":")
        tex.append(
            f"{int(cb)}:{int(off)}:{TEX_TYPES.get(v.get('type', '2d'), 1)}:{int(v.get('int', 0))}"
        )
    local = j.get("local") or [1, 1, 1]
    # (vs2 / fs2 / cs2: Switch 2 SM86 code)
    return (
        "\t".join(
            [
                j["key"],
                k + ("2" if st.get("native") else ""),
                st["code"],
                st.get("c1") or "-",
                kd,
                ",".join(str(int(x)) for x in local),
                str(int(j.get("shared", 0))),
                ",".join(tex) or "-",
            ]
        )
        + "\n"
    )


def xlate_env(g):
    """The environment nxxlate runs in: game.toml's EDEN_* switches are the translator's, offline as in the game (without
    EDEN_NX2_TENSOR Ocarina of Time's compute programs failed here, and the game skipped their dispatches)."""
    return {
        **{k: str(v) for k, v in (g.get("env") or {}).items() if k.startswith("EDEN_")},
        **os.environ,
    }


def translate(
    sdir, todo, quiet=False, threads=None, batch_name="batch.tsv", flags=0, env=None
):
    """nxxlate over these jobs (xlate/<key>.entry or .fail). Returns (translated, failure lines). threads: nxxlate's
    (default: every core); flags: its process creation flags (Windows: the background's idle priority); env: xlate_env."""
    import build

    exe = build.tools()  # (the translator, built once in the shared tools' tree)
    out = os.path.join(sdir, XLATE)
    os.makedirs(out, exist_ok=True)
    batch = os.path.join(sdir, batch_name)
    with open(batch, "w", newline="\n") as f:
        f.write("".join(batch_line(j) for j in todo))
    t0 = time.time()
    cmd = [exe, batch, out, sdir] + (["-j", str(threads)] if threads else [])
    r = subprocess.run(
        cmd,
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        creationflags=flags,
        env=env,
        check=False,
    )
    fails = [ln for ln in r.stderr.splitlines() if ln.startswith("FAIL ")]
    if not quiet or fails:
        print(
            f"shaders: {len(todo)} stages translated in {time.time() - t0:.0f} s: {r.stdout.strip()}",
            flush=True,
        )
        for ln in fails[:20]:
            print("  " + ln, flush=True)
    return len(todo) - len(fails), fails


def retire(xdir):
    """The translator changed: its outputs into xlate/old/ (an entry there: packed until this translator has made the
    stage again; failures and notes go, to be tried again)."""
    old = os.path.join(xdir, OLD)
    os.makedirs(old, exist_ok=True)
    for e in os.scandir(xdir):
        if not e.is_file() or e.name == "translator.txt":
            continue
        if e.name.endswith(".entry"):
            os.replace(
                e.path, os.path.join(old, e.name)
            )  # (over an older translator's)
        else:
            os.remove(e.path)


# ---- the background translation: after a translator change, the stages no run has used yet (pipeline/shader_aot.py's,
# made by an earlier translator) - in a process of its own at idle priority on half the cores, so neither the build nor
# a game being played waits for it. One per game (BG_LOCK holds its pid); stopped any time, it goes on from what is
# translated (each stage a file of its own); the build starts it again while xlate/old/ has stages to redo.


def _alive(pid):
    if sys.platform == "win32":
        import ctypes

        k = ctypes.windll.kernel32
        h = k.OpenProcess(0x1000, False, pid)  # (PROCESS_QUERY_LIMITED_INFORMATION)
        if not h:
            return False
        code = ctypes.c_ulong()
        ok = k.GetExitCodeProcess(h, ctypes.byref(code))
        k.CloseHandle(h)
        return bool(ok) and code.value == 259  # (STILL_ACTIVE)
    try:
        os.kill(pid, 0)
        return True
    except OSError:
        return False


def _bg_pid(g):
    try:
        return int(
            Path(os.path.join(g["out"], "shaders", BG_LOCK)).read_text().split()[0]
        )
    except (OSError, ValueError, IndexError):
        return 0


def background_running(g):
    pid = _bg_pid(g)
    return pid > 0 and pid != os.getpid() and _alive(pid)


def stop_background(g):
    """End the background translation (and its nxxlate), if one runs."""
    pid = _bg_pid(g)
    if pid <= 0 or pid == os.getpid() or not _alive(pid):
        return
    if sys.platform == "win32":
        subprocess.run(
            ["taskkill", "/T", "/F", "/PID", str(pid)], capture_output=True, check=False
        )
    else:
        import signal

        try:
            os.killpg(pid, signal.SIGTERM)  # (its own session: nxxlate with it)
        except OSError:
            pass
    for _ in range(50):
        if not _alive(pid):
            break
        time.sleep(0.1)
    try:
        os.remove(os.path.join(g["out"], "shaders", BG_LOCK))
    except OSError:
        pass


def start_background(g):
    """The background translation for this game, unless it runs already. Returns whether one runs now."""
    if background_running(g):
        return True
    sdir = os.path.join(g["out"], "shaders")
    cmd = [config.PYTHON, "-I", os.path.abspath(__file__), g["title"], "--background"]
    kw = {}
    if (
        sys.platform == "win32"
    ):  # (CREATE_NEW_PROCESS_GROUP | CREATE_NO_WINDOW | IDLE_PRIORITY_CLASS: outlives the build)
        kw["creationflags"] = 0x200 | 0x08000000 | 0x40
    else:
        kw["start_new_session"] = True
        kw["preexec_fn"] = lambda: os.nice(19)
    with open(os.path.join(sdir, BG_LOG), "a") as log:
        p = subprocess.Popen(
            cmd,
            cwd=config.ROOT,
            stdin=subprocess.DEVNULL,
            stdout=log,
            stderr=subprocess.STDOUT,
            **kw,
        )
    with open(os.path.join(sdir, BG_LOCK), "w") as f:
        f.write(f"{p.pid}\n")
    return True


def resume_background(g):
    """(nx.py build) start the background translation again if it has stages left and isn't running: stopped, or
    the machine restarted."""
    old = os.path.join(g["out"], "shaders", XLATE, OLD)
    if (
        not METAL
        and os.path.isdir(old)
        and any(os.scandir(old))
        and not background_running(g)
    ):
        start_background(g)


def background(g):
    """The background translation itself (python pipeline/shaders.py <title> --background, started by
    start_background): the stages an earlier translator made, a chunk at a time, then pack and install."""
    sdir = os.path.join(g["out"], "shaders")
    xdir, lock = os.path.join(sdir, XLATE), os.path.join(sdir, BG_LOCK)
    old = os.path.join(xdir, OLD)
    with open(lock, "w") as f:  # (ours: also when started by hand)
        f.write(f"{os.getpid()}\n")
    stamp = translator_stamp()
    threads = max(1, (os.cpu_count() or 2) // 2)
    flags = (
        0x40 if sys.platform == "win32" else 0
    )  # (IDLE_PRIORITY_CLASS; elsewhere nice 19 is inherited)
    jpath = os.path.join(sdir, "jobs.jsonl")
    jobs = (
        [json.loads(l) for l in Path(jpath).read_text().splitlines() if l.strip()]
        if os.path.exists(jpath)
        else []
    )
    todo = [
        j
        for j in jobs
        if j["kind"] in STAGES
        and os.path.exists(os.path.join(old, j["key"] + ".entry"))
        and not os.path.exists(os.path.join(xdir, j["key"] + ".entry"))
        and not os.path.exists(os.path.join(xdir, j["key"] + ".fail"))
    ]
    print(
        f"{time.strftime('%Y-%m-%d %H:%M:%S')} {g['title']}: {len(todo)} stages to translate again, "
        f"{threads} threads at idle priority",
        flush=True,
    )
    t0, done = time.time(), 0
    try:
        for i in range(0, len(todo), BG_CHUNK):
            spath = os.path.join(xdir, "translator.txt")
            if (
                not os.path.exists(spath)
                or Path(spath).read_text().strip() != stamp
                or translator_stamp() != stamp
            ):
                print(
                    "the translator changed again: stopping (the next build starts over)",
                    flush=True,
                )
                return
            chunk = todo[i : i + BG_CHUNK]
            translate(
                sdir,
                chunk,
                quiet=True,
                threads=threads,
                batch_name="batch_background.tsv",
                flags=flags,
                env=xlate_env(g),
            )
            done += len(chunk)
            print(
                f"{time.strftime('%H:%M:%S')} {done}/{len(todo)} ({done / max(1, time.time() - t0):.0f}/s)",
                flush=True,
            )
        path, n = pack(sdir)
        _put(path, os.path.join(g["rundir"], "shaders.pak"), g)
        shutil.rmtree(
            old, ignore_errors=True
        )  # (every stage redone: the pak has this translator's alone)
        print(
            f"{time.strftime('%H:%M:%S')} done in {time.time() - t0:.0f} s: shaders.pak {n} stages",
            flush=True,
        )
    finally:
        if _bg_pid(g) == os.getpid():
            os.remove(lock)


def pack(sdir, mtl=None, name="shaders.pak"):
    """build/<title>/shaders/shaders.pak from every translated job. Returns (path, count). mtl: the directory of the
    entries when they are Metal's (another platform's: iOS's, pipeline/ios.py); name: the pak's."""
    xdir = os.path.join(sdir, mtl or (XLATE_MTL if METAL else XLATE))
    jobs = {}
    jpath = os.path.join(sdir, "jobs.jsonl")
    if os.path.exists(jpath):
        for line in Path(jpath).read_text().splitlines():
            if line.strip():
                j = json.loads(line)
                jobs[j["key"]] = j
    old = (
        os.path.join(xdir, OLD) if not mtl and not METAL else None
    )  # (an earlier translator's, until redone)
    entries = []
    for key, job in jobs.items():
        if job["kind"] not in STAGES:
            continue  # (stages, not programs)
        p = os.path.join(xdir, key + ".entry")
        if not os.path.exists(p) and old:
            p = os.path.join(old, key + ".entry")
        if os.path.exists(p):
            entries.append((int(key, 16), p))
    entries.sort()
    head = struct.pack("<4sIII", b"NXSP", PAK_VERSION, len(entries), 0)
    path = os.path.join(sdir, name)
    tmp = f"{path}.{os.getpid()}.tmp"  # (the build and the background translation can pack at once)
    with open(
        tmp, "wb"
    ) as f:  # (index first, then the entries as they are read: a pak is hundreds of MB)
        off = len(head) + 24 * len(entries)
        index, places = bytearray(), []
        for key, p in entries:
            off += -off % 8
            size = os.path.getsize(p)
            index += struct.pack("<QQII", key, off, size, 0)
            places.append((off, p))
            off += size
        f.write(head + index)
        at = len(head) + len(index)
        for o, p in places:
            f.write(b"\0" * (o - at))
            data = Path(p).read_bytes()
            f.write(data)
            at = o + len(data)
    for i in range(
        20
    ):  # (Windows: a game that just exited can keep its mapping of the pak open for a moment)
        try:
            os.replace(tmp, path)
            break
        except PermissionError:
            if i == 19:
                raise
            time.sleep(0.5)
    return path, len(entries)


def _rebase(stage):
    """A job stage's file paths (relative to the rundir) moved into in/ under their content names."""
    for k in ("code", "c1"):
        if stage.get(k):
            stage[k] = "in/" + os.path.basename(stage[k])


def update(g, quiet=False):
    """Merge the rundir's misses, translate what is new, pack, install. Returns the number of new jobs."""
    sdir = os.path.join(g["out"], "shaders")
    os.makedirs(os.path.join(sdir, "in"), exist_ok=True)
    jpath = os.path.join(sdir, "jobs.jsonl")
    known = set()
    if os.path.exists(jpath):
        known = {
            json.loads(l)["key"]
            for l in Path(jpath).read_text().splitlines()
            if l.strip()
        }
    misses = os.path.join(g["rundir"], "shader_misses.jsonl")
    new = []
    if os.path.exists(misses):
        for line in Path(misses).read_text(errors="replace").splitlines():
            try:
                j = json.loads(line)
            except ValueError:
                continue  # (a line cut off by a kill)
            if j["key"] in known:
                continue
            for s in ("vs", "fs", "gs", "ts", "ms", "cs"):
                if isinstance(j.get(s), dict):
                    for k in ("code", "c1"):
                        p = j[s].get(k)
                        if p and os.path.exists(os.path.join(g["rundir"], p)):
                            dst = os.path.join(sdir, "in", os.path.basename(p))
                            if not os.path.exists(dst):
                                shutil.copyfile(os.path.join(g["rundir"], p), dst)
                    _rebase(j[s])
            known.add(j["key"])
            new.append(j)
        if new:
            with open(jpath, "a") as f:
                f.write("".join(json.dumps(j) + "\n" for j in new))
        os.remove(misses)
    if new:  # (each stage a run went without: a row in games/<title>/shader_manifest.tsv, located in the game files)
        import shader_aot

        shader_aot.record(
            g,
            [json.loads(l) for l in Path(jpath).read_text().splitlines() if l.strip()],
        )
    xdir = os.path.join(sdir, XLATE)
    os.makedirs(xdir, exist_ok=True)
    todo = (
        [json.loads(l) for l in Path(jpath).read_text().splitlines() if l.strip()]
        if os.path.exists(jpath)
        else []
    )
    todo = [j for j in todo if j["kind"] in STAGES]
    stamp, spath = translator_stamp(), os.path.join(xdir, "translator.txt")
    same = os.path.exists(spath) and Path(spath).read_text().strip() == stamp
    changed = not same and todo
    if changed:
        stop_background(g)  # (it translates with the translator before this one)
        if METAL:  # (the Metal entries are made from these: all again, now)
            for p in glob.glob(os.path.join(xdir, "*")):
                if os.path.isfile(p) and not p.endswith("translator.txt"):
                    os.remove(p)
        else:
            retire(xdir)
    # what has no output by this translator yet (failures stay failed until it changes)
    todo = [
        j
        for j in todo
        if not os.path.exists(os.path.join(xdir, j["key"] + ".entry"))
        and not os.path.exists(os.path.join(xdir, j["key"] + ".fail"))
    ]
    # now: the stages runs used (their misses, and the manifest's: every stage a run went without) and the ones never
    # translated; later, in the background: the others an earlier translator made (the pak keeps those until then)
    old = os.path.join(xdir, OLD)
    import shader_aot

    used = {(h, shader_aot.NAME[st]) for h, st in shader_aot.load_manifest(g)}

    def deferred(j):
        return (
            j.get("aot")
            and (os.path.basename(j[j["kind"]]["code"])[:16], j["kind"]) not in used
            and os.path.exists(os.path.join(old, j["key"] + ".entry"))
        )

    later = [j for j in todo if deferred(j)]
    todo = [j for j in todo if not deferred(j)]
    if changed and not quiet:
        print(
            f"{g['title']}: shaders: the translator changed: translating {len(todo)} stages now"
            + (
                f", {len(later)} more in the background ({os.path.join(sdir, BG_LOG)})"
                if later
                else ""
            ),
            flush=True,
        )
    if todo:
        translate(sdir, todo, quiet, env=xlate_env(g))
    with open(
        spath, "w"
    ) as f:  # (after the translation: a build stopped in it is not current)
        f.write(stamp + "\n")
    if later:
        start_background(g)
    elif os.path.isdir(old) and not background_running(g):
        shutil.rmtree(old, ignore_errors=True)  # (every stage redone)
    if METAL:
        metal_update(sdir, quiet)
    path, n = pack(sdir)
    _put(path, os.path.join(g["rundir"], "shaders.pak"), g)
    if not quiet:
        print(f"{g['title']}: shaders.pak: {n} stages ({len(new)} new)", flush=True)
    return len(new)


def metal_stamp(sdk):
    """What makes the Metal entries: this translator, pipeline/shaders_msl.py, the SDK they are compiled for and the
    compilers (<mtl dir>/compiler.txt holds the stamp of the entries there)."""
    h = hashlib.sha256(translator_stamp().encode())
    h.update(
        Path(os.path.join(os.path.dirname(os.path.abspath(__file__)), "shaders_msl.py"))
        .read_bytes()
        .replace(b"\r\n", b"\n")
    )
    h.update(sdk.encode())
    for cmd in (
        [] if sdk == "source" else [["xcrun", "-sdk", sdk, "metal", "--version"]]
    ) + [["spirv-cross", "--revision"]]:
        try:
            h.update(
                subprocess.run(
                    cmd, capture_output=True, text=True, errors="replace", check=False
                ).stdout.encode()
            )
        except OSError:
            pass  # (not installed: each stage's .fail says so)
    return h.hexdigest()[:16]


def _metal_one(arg):
    """metal_update's worker: one entry made for Metal -> None, or the failure line."""
    import shaders_msl

    key, xdir, mdir, sdk = arg
    try:
        data = shaders_msl.translate(
            Path(os.path.join(xdir, key + ".entry")).read_bytes(),
            os.path.join(mdir, "tmp", key),
            sdk=sdk,
        )
        with open(os.path.join(mdir, key + ".entry.tmp"), "wb") as f:
            f.write(data)
        os.replace(
            os.path.join(mdir, key + ".entry.tmp"), os.path.join(mdir, key + ".entry")
        )  # (whole or not there)
        return None
    except Exception as e:  # noqa: BLE001 (any failure: that stage's, not retried until the stamp changes)
        with open(os.path.join(mdir, key + ".fail"), "w") as f:
            f.write(f"{e}\n")
        return f"{key}: {(str(e).splitlines() or [type(e).__name__])[0][:200]}"


def as_text():
    """The Metal entries as MSL text, which macOS compiles itself: no Xcode needed (pipeline/nce.py prepare)."""
    global SDK, XLATE_MTL
    SDK, XLATE_MTL = "source", "xlate_msl"


def metal_update(sdir, quiet, sdk=None, mtl_name=None):
    """xlate/<key>.entry -> <mtl_name>/<key>.entry for every stage translated and not made for Metal yet
    (pipeline/shaders_msl.py; a failure is <mtl_name>/<key>.fail). sdk / mtl_name: iOS's (pipeline/ios.py)."""
    import concurrent.futures

    sdk, mtl_name = sdk or SDK, mtl_name or XLATE_MTL
    xdir, mdir = os.path.join(sdir, XLATE), os.path.join(sdir, mtl_name)
    os.makedirs(os.path.join(mdir, "tmp"), exist_ok=True)
    stamp, spath = metal_stamp(sdk), os.path.join(mdir, "compiler.txt")
    if not (os.path.exists(spath) and Path(spath).read_text().strip() == stamp):
        for p in glob.glob(os.path.join(mdir, "*.entry")) + glob.glob(
            os.path.join(mdir, "*.fail")
        ):
            os.remove(p)
        with open(
            spath, "w"
        ) as f:  # (the maker of what is there: a build stopped halfway goes on from it)
            f.write(stamp + "\n")
    keys = [os.path.basename(p)[:-6] for p in glob.glob(os.path.join(xdir, "*.entry"))]
    todo = [
        k
        for k in keys
        if not os.path.exists(os.path.join(mdir, k + ".entry"))
        and not os.path.exists(os.path.join(mdir, k + ".fail"))
    ]
    if not todo:
        return
    t0 = last = time.time()
    done, fails, tty = 0, [], sys.stdout.isatty()
    with concurrent.futures.ThreadPoolExecutor(
        os.cpu_count() or 4
    ) as ex:  # (the work is spirv-cross' and metal's)
        for m in ex.map(_metal_one, [(k, xdir, mdir, sdk) for k in todo]):
            done += 1
            if m:
                fails.append(m)
            if not quiet and time.time() - last >= (0.5 if tty else 10):
                last = time.time()
                msg = f"shaders: compiling for Metal {done}/{len(todo)} ({done / (last - t0):.0f}/s)"
                print("\r" + msg if tty else msg, end="" if tty else "\n", flush=True)
    if not quiet and tty and last > t0:
        print(flush=True)
    if not quiet or fails:
        print(
            f"shaders: {len(todo)} stages compiled for Metal in {time.time() - t0:.0f} s, {len(fails)} failed",
            flush=True,
        )
        for m in fails[:10]:
            print("  " + m, flush=True)


def current(sdir):
    """The stages were translated by this translator (on macOS: and made for Metal by this maker) and packed in this
    pak format (shader_aot.current)."""
    if METAL:
        p = os.path.join(sdir, XLATE_MTL, "compiler.txt")
        pak = os.path.join(sdir, "shaders.pak")
        if (
            not os.path.exists(p)
            or Path(p).read_text().strip() != metal_stamp(SDK)
            or not os.path.exists(pak)
            or os.path.getmtime(pak) < os.path.getmtime(p)
        ):  # (packed after them: not a build stopped halfway)
            return False
    p, pak = (
        os.path.join(sdir, XLATE, "translator.txt"),
        os.path.join(sdir, "shaders.pak"),
    )
    if (
        not os.path.exists(p)
        or Path(p).read_text().strip() != translator_stamp()
        or not os.path.exists(pak)
    ):
        return False
    with open(pak, "rb") as f:
        head = f.read(8)
    return (
        len(head) == 8
        and head[:4] == b"NXSP"
        and struct.unpack("<I", head[4:])[0] == PAK_VERSION
    )


def _put(path, dst, g):
    """The pak into the rundir as a new file (a copy, then a rename): the old one may be mapped by a running game, or
    linked elsewhere - written over in place it would change under them."""
    tmp = dst + ".new"
    try:
        shutil.copyfile(path, tmp)
        os.replace(tmp, dst)
    except OSError as e:  # (Windows: a running game has the pak mapped - it keeps its own; the next build installs it)
        print(
            f"{g['title']}: shaders.pak not installed ({e.strerror}): a game is running with it",
            flush=True,
        )
        if os.path.exists(tmp):
            os.remove(tmp)


def install(g):
    """The packed shaders into the rundir (after a build): what update() last packed, if anything; and the list of the
    pipelines to make ahead on Metal (runtime64/nvn/metal/exec.m: stage keys and draw state, no game bytes)."""
    known = os.path.join(g["dir"], "mtl_pipelines.bin")
    if os.path.exists(known):
        os.makedirs(g["rundir"], exist_ok=True)
        shutil.copyfile(known, os.path.join(g["rundir"], "mtl_pipelines.bin"))
    path = os.path.join(g["out"], "shaders", "shaders.pak")
    if os.path.exists(path):
        os.makedirs(g["rundir"], exist_ok=True)
        dst = os.path.join(g["rundir"], "shaders.pak")
        if (
            os.path.exists(dst)
            and os.path.getsize(dst) == os.path.getsize(path)
            and os.path.getmtime(dst) >= os.path.getmtime(path)
        ):
            return  # (the same pak: a big game's is GBs)
        _put(path, dst, g)


if (
    __name__ == "__main__"
):  # python pipeline/shaders.py <title> [--background]: merge, translate and pack now
    import build

    if "--background" in sys.argv[2:]:
        background(build.load_game(sys.argv[1]))
    else:
        update(build.load_game(sys.argv[1]))
