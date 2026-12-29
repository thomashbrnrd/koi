# cores.py <trace> [main thread]: who holds the three cores when an image is late. The trace is made by an engine with cores.patch.
import itertools
import sys
from collections import Counter

import numpy as np

EVENT = [
    ("t", "<u8"),
    ("id", "<u2"),
    ("core", "u1"),
    ("what", "u1"),
    ("prio", "u1"),
    ("pad", "u1", 3),
]
# what: g given a core, r resumed on it, e entered, q queued for it, p put aside, l left (prio is then its last system call), P an image
main = int(sys.argv[2]) if len(sys.argv) > 2 else 80
a = np.fromfile(sys.argv[1], dtype=EVENT)
a = a[a["t"] > 0]
a = a[np.argsort(a["t"], kind="stable")]
t, what, ids = (a["t"] - a["t"][0]) / 1e6, [chr(w) for w in a["what"]], a["id"]
images = t[a["what"] == ord("P")]
print(
    f"{len(a)} events over {t[-1] / 1000:.0f} s, {len(images)} images; the last 20 s:"
)

start, since, runs = t[-1] - 20000, {}, []
for x, i, c, w in zip(t, ids, a["core"], what):
    if w in "er":
        since[i] = (x, c)
    elif w in "lp" and i in since:
        runs.append((*since.pop(i), x, i))
S, C, E, I = (np.array(v) for v in zip(*runs))
frames = [(p, q) for p, q in itertools.pairwise(images) if p > start]
late = [f for f in frames if f[1] - f[0] > 22]
normal = [f for f in frames if 15.5 < f[1] - f[0] < 18][:300]
if not late:
    sys.exit("no late image")


def work(
    some,
):  # ms an image, by core and thread, from one image before (the game works ahead)
    total = Counter()
    for p, q in some:
        m = (E > p - 17) & (S < q)
        for s, c, e, i in zip(S[m], C[m], E[m], I[m]):
            total[int(c), int(i)] += min(e, q) - max(s, p - 17)
    return {k: v / max(1, len(some)) for k, v in total.items()}


n, l = work(normal), work(late)
print(
    f"{len(late)} late of {len(frames)}, at (s):",
    [round(float(q - start) / 1000, 1) for _, q in late],
)
print("what grows in them:")
for k in sorted(l, key=lambda k: n.get(k, 0) - l[k])[:8]:
    print(f"  core {k[0]} thread {k[1]}: {n.get(k, 0):.1f} -> {l[k]:.1f} ms")
print(
    f"the longest pause of thread {main} in each, what came before it and what ended it:"
)
show = lambda k: f"{what[k]}{ids[k]}@{a['core'][k]}"
for p, q in late[:8]:
    k = np.where((ids == main) & (t > p - 3) & (t < q))[0]
    if len(k) > 1:
        i, j = max(itertools.pairwise(k), key=lambda z: t[z[1]] - t[z[0]])
        print(
            f"  {t[j] - t[i]:.1f} ms:",
            *map(show, range(max(0, i - 3), i + 5)),
            "…",
            *map(show, range(j - 5, j + 1)),
        )
