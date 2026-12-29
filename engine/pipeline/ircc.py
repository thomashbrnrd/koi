"""The IR step's compiler call (cmake/nxnative.cmake): `ircc.py <clang> <args...>`.

If clang crashes (an LLVM bug, not an error in the chunk), the chunk is compiled again once with the basic register
allocator. LLVM 18's greedy allocator dies with an access violation on lm3's f_7000046030 (main_004: 15976 guest
instructions, 7245 calls) at -O1 whatever its region budget or spill mode; -regalloc=basic compiles it in the same time.
"""

import subprocess
import sys

CRASH = "PLEASE submit a bug report"


def main():
    cmd = sys.argv[1:]
    r = subprocess.run(
        cmd, capture_output=True, text=True, errors="replace", check=False
    )
    if r.returncode and CRASH in r.stderr:
        where = next(
            (
                ln.strip()
                for ln in r.stderr.splitlines()
                if "Running pass '" in ln and " on function " in ln
            ),
            "",
        )
        print(
            f"ircc: clang crashed ({where or 'see below'}); again with -regalloc=basic",
            flush=True,
        )
        r = subprocess.run(
            cmd + ["-mllvm", "-regalloc=basic"],
            capture_output=True,
            text=True,
            errors="replace",
            check=False,
        )
    sys.stdout.write(r.stdout)
    sys.stderr.write(r.stderr)
    return r.returncode


if __name__ == "__main__":
    sys.exit(main())
