"""Content-addressed cache for the game's compiles (as ccache): an object whose inputs were compiled before is copied
back instead of compiled again. cmake/nxnative.cmake puts it in front of the two compiles of a game:

    objcache.py <command...>

- an IR chunk (<chunk>.ll with its fallbacks' bitcode linked in, -Xclang -mlink-builtin-bitcode): the key is the
  command and the bytes of the .ll and the bitcode. The bitcode is optimized, so helpers a chunk doesn't use aren't in
  it: a change to one SIMD helper in simd.h recompiles the chunks that call it, and the rest come back from the cache.
- a whole-function C file (the C_COMPILER_LAUNCHER): the key is the command and the preprocessed source (clang -E,
  which writes the depfile too).

Either way the key also names the compiler (path, size, time). Undoing a change, switching an experiment off again or
another session building the same code costs a copy. The cache is build/objcache (shared by every game and session):
written atomically, trimmed to NX_OBJCACHE_GB (default 40) least recently used after each build (build.py).
NX_OBJCACHE=0: compile everything as before.

A new launcher changes every compile's command, and ninja rebuilds what its command changed for: adopt() (build.py,
before ninja) marks the objects built by the same command without the launcher as built by the new one - in
.ninja_log, whose command hashes it recomputes (MurmurHash64A, log v6) - so introducing the cache rebuilds nothing.
"""

import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CACHE = os.path.join(ROOT, "build", "objcache")


def _arg_after(argv, flag):
    return argv[argv.index(flag) + 1] if flag in argv[:-1] else None


def _compiler_id(argv):
    for a in argv:
        if os.path.basename(a).lower().startswith("clang"):
            try:
                st = os.stat(a)
                return f"{a}|{st.st_size}|{st.st_mtime_ns}"
            except OSError:
                return a
    return ""


def _key(argv, drop, blobs):
    """argv without the values of `drop` flags (output and depfile paths), the compiler, and the input bytes"""
    h = hashlib.blake2b(digest_size=20)
    skip = False
    for a in argv:
        if skip:
            skip = False
            continue
        if a in drop:
            skip = True
            continue
        h.update(a.encode("utf-8", "surrogateescape") + b"\0")
    h.update(_compiler_id(argv).encode("utf-8", "surrogateescape") + b"\0")
    for b in blobs:
        h.update(len(b).to_bytes(8, "little"))
        h.update(b)
    return h.hexdigest()


def _stats_path(
    build_dir,
):  # (per build tree: the compiles run in it, and builds of other games go on meanwhile)
    return os.path.join(
        CACHE,
        "stats_"
        + hashlib.md5(
            os.path.normcase(os.path.abspath(build_dir)).encode()
        ).hexdigest()[:12],
    )


def _note(
    c,
):  # (hits 'h' / compiles 'm', one byte each: build.py reports and resets them)
    try:
        os.makedirs(CACHE, exist_ok=True)
        fd = os.open(_stats_path(os.getcwd()), os.O_WRONLY | os.O_APPEND | os.O_CREAT)
        os.write(fd, c)
        os.close(fd)
    except OSError:
        pass


def _store(path, key):
    dst = os.path.join(CACHE, key[:2], key + ".o")
    try:
        os.makedirs(os.path.dirname(dst), exist_ok=True)
        tmp = f"{dst}.{os.getpid()}.tmp"
        shutil.copyfile(path, tmp)
        os.replace(tmp, dst)
    except OSError:
        pass


def _fetch(key, out):
    src = os.path.join(CACHE, key[:2], key + ".o")
    if not os.path.exists(src):
        return False
    try:
        tmp = f"{out}.{os.getpid()}.tmp"  # (renamed in: a stopped build never leaves half an object, newer than its inputs)
        shutil.copyfile(src, tmp)
        os.replace(tmp, out)
        os.utime(src)  # (recently used: kept by trim)
        return True
    except OSError:
        return False


def compile_cached(argv):
    out = _arg_after(argv, "-o")
    if os.environ.get("NX_OBJCACHE") == "0" or not out:
        return subprocess.run(argv, check=False).returncode
    lls = [a for a in argv if a.endswith(".ll")]
    if lls:  # IR chunk
        bcs = [
            argv[i + 3]
            for i in range(len(argv) - 3)
            if argv[i : i + 3] == ["-Xclang", "-mlink-builtin-bitcode", "-Xclang"]
        ]
        try:
            blobs = [Path(p).read_bytes() for p in lls + bcs]
        except OSError:
            return subprocess.run(argv, check=False).returncode
        key = _key(argv, {"-o"}, blobs)
    elif "-c" in argv and any(
        a.endswith(".c") for a in argv
    ):  # C file: its preprocessed source (and the depfile)
        pre = [a for a in argv if a != "-c"]
        i = pre.index("-o")
        pre = pre[:i] + pre[i + 2 :] + ["-E"]
        r = subprocess.run(pre, capture_output=True, check=False)
        if r.returncode:
            return subprocess.run(
                argv, check=False
            ).returncode  # (the compile reports the error)
        key = _key(argv, {"-o", "-MF", "-MT", "-MQ"}, [r.stdout])
    else:
        return subprocess.run(argv, check=False).returncode
    if _fetch(key, out):
        _note(b"h")
        return 0
    rc = subprocess.run(argv, check=False).returncode
    if rc == 0 and os.path.exists(out):
        _store(out, key)
        _note(b"m")
    return rc


# ---------------------------------------------------------------- build.py: adopt, stats, trim
def _murmur64a(
    data, seed=0xDECAFBADDECAFBAD
):  # (ninja's command hash in a v6 .ninja_log)
    m, r, M = 0xC6A4A7935BD1E995, 47, (1 << 64) - 1
    h = (seed ^ (len(data) * m)) & M
    n = len(data) // 8
    for i in range(n):
        k = int.from_bytes(data[i * 8 : i * 8 + 8], "little")
        k = (k * m) & M
        k ^= k >> r
        k = (k * m) & M
        h ^= k
        h = (h * m) & M
    t = data[n * 8 :]
    if t:
        h ^= int.from_bytes(t, "little")
        h = (h * m) & M
    h ^= h >> r
    h = (h * m) & M
    h ^= h >> r
    return h


LAUNCHER = re.compile(
    r'("[^"]*python[^"]*"|\S*python\S*)\s+(?:-\S+\s+)*("[^"]*objcache\.py"|\S*objcache\.py)\s+',
    re.IGNORECASE,
)


def _without_launcher(cmd):
    """the command as it was before the launcher, both ways CMake may have written the program after it: as it is now,
    and with native separators (on Windows a custom command's first word is made native, an argument is not)"""
    plain, native, pos = [], [], 0
    for m in LAUNCHER.finditer(cmd):
        plain.append(cmd[pos : m.start()])
        native.append(cmd[pos : m.start()])
        rest = cmd[m.end() :]
        tok = re.match(r'"[^"]*"|\S+', rest)
        t = tok.group(0) if tok else ""
        plain.append(t)
        native.append(t.replace("/", "\\"))
        pos = m.end() + len(t)
    plain.append(cmd[pos:])
    native.append(cmd[pos:])
    return {"".join(plain), "".join(native)}


def _norm(base, path):
    return os.path.normcase(os.path.normpath(os.path.join(base, path)))


def adopt(cmake_dir, ninja="ninja"):
    """Objects ninja built with a command that differs from today's only by this launcher: recorded as built by today's
    (their .ninja_log hash), so adding the cache doesn't rebuild them. Returns how many."""
    path = os.path.join(cmake_dir, ".ninja_log")
    if not os.path.exists(path):
        return 0
    lines = Path(path).read_text(encoding="utf-8", errors="surrogateescape").split("\n")
    if not lines or lines[0].strip() != "# ninja log v6":
        return 0
    r = subprocess.run(
        [ninja, "-C", cmake_dir, "-t", "compdb"],
        capture_output=True,
        text=True,
        errors="surrogateescape",
        check=False,
    )
    if r.returncode:
        return 0
    want = {}
    for e in json.loads(r.stdout):
        cmd = e.get("command", "")
        if "objcache.py" not in cmd:
            continue
        olds = {
            f"{_murmur64a(o.encode('utf-8', 'surrogateescape')):x}"
            for o in _without_launcher(cmd)
        }
        want[_norm(cmake_dir, e["output"])] = (
            olds,
            f"{_murmur64a(cmd.encode('utf-8', 'surrogateescape')):x}",
        )
    n = 0
    for i, ln in enumerate(
        lines
    ):  # (an output can be logged both relative and absolute: CMake's custom commands)
        f = ln.split("\t")
        k = _norm(cmake_dir, f[3]) if len(f) == 5 else None
        if k in want and f[4] in want[k][0]:
            f[4] = want[k][1]
            lines[i] = "\t".join(f)
            n += 1
    if n:
        tmp = path + ".tmp"
        Path(tmp).write_text(
            "\n".join(lines), encoding="utf-8", errors="surrogateescape", newline="\n"
        )
        os.replace(tmp, path)
    return n


def take_stats(build_dir):
    """(hits, compiles) in that build tree since the last call"""
    p = _stats_path(build_dir)
    try:
        s = Path(p).read_bytes()
        os.remove(p)
    except OSError:
        return 0, 0
    return s.count(b"h"), s.count(b"m")


def trim(max_gb=None):
    max_bytes = int(float(max_gb or os.environ.get("NX_OBJCACHE_GB", "40")) * (1 << 30))
    files = []
    for d, _, names in os.walk(CACHE):
        for nm in names:
            if nm.endswith(".o"):
                p = os.path.join(d, nm)
                try:
                    st = os.stat(p)
                except OSError:
                    continue
                files.append((st.st_mtime, st.st_size, p))
    total = sum(f[1] for f in files)
    for _, size, p in sorted(files):
        if total <= max_bytes:
            break
        try:
            os.remove(p)
            total -= size
        except OSError:
            pass
    return total


if __name__ == "__main__":
    sys.exit(compile_cached(sys.argv[1:]))
