"""Compare the per-window function call counts recorded by X2_CALL_HIST between two states.

At run time (runtime/pcrecomp/x2_pcrecomp.c; X2_PROBE must also be set so every call takes dispatch's slow path)
the call counts of each guest function are written every n frames to X2_CALL_HIST_LOG (default Documents/x2_calls.bin):
  u64 frame, u32 count, count x { u64 target address, u32 calls }
Each window (F-n, F] is matched with the value of one column of x2_perf.csv (the draw count by default) over the same frames, and with --low/--high
the windows that stay in one state throughout are split into two classes; then each function's mean calls per window are compared between the classes.

Two tables are printed:
  1. functions that appear in one class only (fewer than --rare per window on average in the other): the most likely "code that switches the state";
  2. functions present in both whose ratio departs most from the median ratio of all functions.
Functions affected only as a consequence of the switch (called less because less is drawn) have ratios close to one value; the function holding the cause usually departs from it.

Usage:
  py tools/call_hist.py <bench directory> [--every 30] [--low 200:1450] [--high 1450:] [--after 60] [--top 40]
"""
import argparse
import csv
import math
import os
import struct
from collections import defaultdict


def band(text):
    lo, hi = text.split(":")
    return float(lo) if lo else float("-inf"), float(hi) if hi else float("inf")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("run")
    ap.add_argument("--log", default="x2_calls.bin")
    ap.add_argument("--every", type=int, default=30)
    ap.add_argument("--column", default="draws")
    ap.add_argument("--low", default="200:1450")
    ap.add_argument("--high", default="1450:")
    ap.add_argument("--after", type=float, default=60.0)
    ap.add_argument("--before", type=float, default=1e9)
    ap.add_argument("--rare", type=float, default=0.5, help="fewer calls than this per window on average count as absent")
    ap.add_argument("--min", type=float, default=5.0, help="the ratio table only looks at functions reaching this many calls per window in at least one class")
    ap.add_argument("--top", type=int, default=40)
    a = ap.parse_args()

    with open(os.path.join(a.run, "x2_perf.csv"), newline="") as f:
        rows = list(csv.DictReader(f))
    t0 = int(rows[0]["present_ns"])
    times = [(int(r["present_ns"]) - t0) / 1e9 for r in rows]
    vals = [float(r[a.column]) for r in rows]

    data = open(os.path.join(a.run, a.log), "rb").read()
    windows = []
    o = 0
    while o + 12 <= len(data):
        frame, n = struct.unpack_from("<QI", data, o)
        o += 12
        if o + 12 * n > len(data):
            break
        counts = {}
        for _ in range(n):
            t, c = struct.unpack_from("<QI", data, o)
            o += 12
            if t:
                counts[t] = counts.get(t, 0) + c
        windows.append((frame, counts))

    lo, hi = band(a.low), band(a.high)
    groups = {"L": [], "H": []}
    for frame, counts in windows:
        first, last = frame - a.every, frame - 1
        if first < 0 or last >= len(rows):
            continue
        if not (a.after < times[first] and times[last] < a.before):
            continue
        seg = vals[first:last + 1]
        if all(lo[0] <= v < lo[1] for v in seg):
            groups["L"].append(counts)
        elif all(hi[0] <= v < hi[1] for v in seg):
            groups["H"].append(counts)
    print("[*] windows: low %d, high %d (of %d)" % (len(groups["L"]), len(groups["H"]), len(windows)))
    if not groups["L"] or not groups["H"]:
        raise SystemExit("[!] one of the two window classes is empty")

    def mean(group):
        acc = defaultdict(float)
        for counts in group:
            for t, c in counts.items():
                acc[t] += c
        return {t: v / len(group) for t, v in acc.items()}

    ml, mh = mean(groups["L"]), mean(groups["H"])
    funcs = set(ml) | set(mh)

    only = [(t, ml.get(t, 0), mh.get(t, 0)) for t in funcs
            if (ml.get(t, 0) < a.rare) != (mh.get(t, 0) < a.rare)]
    only.sort(key=lambda r: -max(r[1], r[2]))
    print("\n== Functions called in one class of windows only (low/win, high/win) ==")
    for t, l, h in only[:a.top]:
        print("%-14x %10.1f %10.1f  %s" % (t, l, h, "low only" if l > h else "high only"))

    ratios = []
    for t in funcs:
        l, h = ml.get(t, 0), mh.get(t, 0)
        if l >= a.rare and h >= a.rare and max(l, h) >= a.min:
            ratios.append((math.log2(h / l), t, l, h))
    ratios.sort()
    med = ratios[len(ratios) // 2][0] if ratios else 0.0
    print("\n== Functions whose ratio departs most from the median (median log2(high/low) = %.3f) ==" % med)
    ratios.sort(key=lambda r: -abs(r[0] - med))
    for r, t, l, h in ratios[:a.top]:
        print("%-14x %10.1f %10.1f  log2 %+.2f" % (t, l, h, r))


if __name__ == "__main__":
    main()
