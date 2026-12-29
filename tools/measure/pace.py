# pace.py <pace.times>: frame rate, P50 to P99, and the long images with their moment (a regular rhythm tells more than a P99)
import itertools
import sys

with open(sys.argv[1], encoding="utf-8-sig") as f:
    t = [float(line) for line in f if line.strip()]
gaps = [b - a for a, b in itertools.pairwise(t)]
if len(gaps) < 60:
    sys.exit(f"only {len(t)} images: did the game run?")
s = sorted(gaps)
p50, p95, p99 = (s[int(len(s) * q)] for q in (0.5, 0.95, 0.99))
print(
    f"{len(gaps)} images, mean {1000 * len(gaps) / (t[-1] - t[0]):.1f} fps, P50 {p50:.1f}, P95 {p95:.1f}, P99 {p99:.1f}, longest {s[-1]:.1f} ms, over 25 ms: {sum(g > 25 for g in s)}"
)
print(
    "over 22 ms (second, ms):",
    [
        (round((b - t[0]) / 1000, 1), round(b - a))
        for a, b in itertools.pairwise(t)
        if b - a > 22
    ],
)
