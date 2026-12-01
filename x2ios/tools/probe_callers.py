"""Compare X2_PROBE_CALLERS' per-window caller counts between two states.

The runtime (runtime/pcrecomp/x2_pcrecomp.c) counts calls by return address on every guest function X2_PROBE lists,
and every n frames writes a line to x2_stderr.txt:
  x2 callers: frame <F> target <T>: <return address>=<calls> ...
Here each window (F-n, F] is matched with the mean of one column of x2_perf.csv (the draw count by default) over the same frames,
the windows are split into two classes by the --low/--high ranges, and the call sites whose mean calls per window differ most between the classes are listed.
A call path that stops entirely in one state comes out on top; follow its return address and probe one level up.
The low byte of rax at return is counted separately (the "al" column), which shows how often a boolean test passes or fails in each state.

Usage:
  py tools/probe_callers.py <bench directory> [--every 30] [--low 200:1450] [--high 1450:] [--after 60] [--top 25]
"""
import argparse
import csv
import os
import re
from collections import defaultdict

LINE = re.compile(r"x2 callers: frame (\d+) target (0x[0-9a-f]+):(.*)")


def band(text):
    lo, hi = text.split(":")
    return float(lo) if lo else float("-inf"), float(hi) if hi else float("inf")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("run")
    ap.add_argument("--every", type=int, default=30)
    ap.add_argument("--column", default="draws")
    ap.add_argument("--low", default="200:1450")
    ap.add_argument("--high", default="1450:")
    ap.add_argument("--after", type=float, default=60.0, help="use only windows this many seconds after the start of x2_perf.csv")
    ap.add_argument("--before", type=float, default=1e9)
    ap.add_argument("--top", type=int, default=25)
    a = ap.parse_args()

    with open(os.path.join(a.run, "x2_perf.csv"), newline="") as f:
        rows = list(csv.DictReader(f))
    t0 = int(rows[0]["present_ns"])
    # x2_perf.csv has one row per Present; row i (from 0) is frame i+1.
    times = [(int(r["present_ns"]) - t0) / 1e9 for r in rows]
    vals = [float(r[a.column]) for r in rows]

    windows = defaultdict(dict)                       # frame -> target -> {ret: count}
    with open(os.path.join(a.run, "x2_stderr.txt"), encoding="utf-8", errors="replace") as f:
        for line in f:
            m = LINE.search(line)
            if not m:
                continue
            counts = {}
            for item in m.group(3).split():
                key, n = item.split("=")
                ret, _, val = key.partition("/v")      # "<ret>/v<al>": counts by the low byte of rax at return
                counts[(int(ret, 16), int(val, 16) if val else None)] = int(n)
            windows[int(m.group(1))][int(m.group(2), 16)] = counts

    lo, hi = band(a.low), band(a.high)
    groups = {"L": [], "H": []}
    for frame, per_target in sorted(windows.items()):
        first, last = frame - a.every, frame - 1       # row numbers
        if first < 0 or last >= len(rows):
            continue
        if not (a.after < times[first] and times[last] < a.before):
            continue
        seg = vals[first:last + 1]
        if all(lo[0] <= v < lo[1] for v in seg):
            groups["L"].append(per_target)
        elif all(hi[0] <= v < hi[1] for v in seg):
            groups["H"].append(per_target)
    print("[*] windows: low %d, high %d (of %d)" % (len(groups["L"]), len(groups["H"]), len(windows)))
    if not groups["L"] or not groups["H"]:
        raise SystemExit("[!] one of the two window classes is empty")

    def mean(group):
        acc = defaultdict(float)
        for per_target in group:
            for target, counts in per_target.items():
                for ret, n in counts.items():
                    acc[(target, ret)] += n
        return {k: v / len(group) for k, v in acc.items()}

    ml, mh = mean(groups["L"]), mean(groups["H"])
    keys = set(ml) | set(mh)
    rows_out = sorted(keys, key=lambda k: -abs(mh.get(k, 0) - ml.get(k, 0)))
    print("%-14s %-14s %-6s %10s %10s %10s" % ("target", "return", "al", "low/win", "high/win", "high-low"))
    for k in rows_out[:a.top]:
        ret, val = k[1]
        print("%-14x %-14x %-6s %10.1f %10.1f %10.1f" % (k[0], ret, "call" if val is None else "%02x" % val,
                                                       ml.get(k, 0), mh.get(k, 0), mh.get(k, 0) - ml.get(k, 0)))
    for target in sorted({k[0] for k in keys}):
        tl = sum(v for k, v in ml.items() if k[0] == target and k[1][1] is None)
        th = sum(v for k, v in mh.items() if k[0] == target and k[1][1] is None)
        print("[*] target %x: total per window low %.1f high %.1f" % (target, tl, th))


if __name__ == "__main__":
    main()
