"""Compare x2_perf.csv (the per-frame records tools/ipad_bench.py fetches) by picture state.

With the same save and the same camera, a game's picture can still switch between a few states (distant objects
culled / reappearing, for example), and the per-frame draw count clusters with them. Averaging a fixed time window would take
"which state fell in the window" for a difference between versions. Here frames are clustered by draw count and the runs are compared cluster by cluster.

Usage:
  py tools/perf_states.py build/<game>/bench/<a> build/<game>/bench/<b> ... [--split 900] [--min-frames 200]

--split gives draw-count boundaries (may repeat); without it the largest gap in all runs' draw counts splits two clusters automatically.
Only frames with more than 0 draws count (loading screens and menus draw little and form their own cluster; drop them with --min-draws).
"""
import argparse
import csv
import os
import statistics

FIELDS = ["frame_ms", "replay_ms", "gpu_ms", "upload_ms", "skipped", "cpu_cores", "thermal"]


def load(run):
    path = os.path.join(run, "x2_perf.csv")
    with open(path, newline="") as f:
        rows = [r for r in csv.DictReader(f)]
    # thermal: iOS thermal state per frame (0 nominal .. 3 critical), -1 for
    # captures from before the column existed.  A throttled run is slower for
    # reasons unrelated to the build.
    for r in rows:
        r.setdefault("thermal", "-1")
    return rows


def auto_split(values):
    """Two clusters in one dimension: the boundary minimizing the summed within-cluster variance (Otsu). No split when the cluster means differ by less than 15%."""
    xs = sorted(values)
    n = len(xs)
    if n < 2:
        return []
    prefix = [0.0]
    for x in xs:
        prefix.append(prefix[-1] + x)
    best, at = None, None
    for i in range(max(1, n // 50), n - max(1, n // 50)):
        if xs[i] == xs[i - 1]:
            continue
        m1, m2 = prefix[i] / i, (prefix[n] - prefix[i]) / (n - i)
        score = i * (n - i) * (m1 - m2) ** 2   # between-class variance; its maximum is the within-class minimum
        if best is None or score > best:
            best, at = score, (xs[i - 1] + xs[i]) / 2
            means = (m1, m2)
    if at is None or means[1] < means[0] * 1.15:
        return []
    return [at]


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("runs", nargs="+")
    ap.add_argument("--split", type=float, action="append", default=[])
    ap.add_argument("--skip-split", type=float, action="append", default=[], help="boundary for the skipped-draw count; automatic when not given")
    ap.add_argument("--min-draws", type=float, default=300, help="frames below this draw count do not count (loading, menus)")
    ap.add_argument("--min-frames", type=int, default=200, help="clusters with fewer frames are not printed")
    a = ap.parse_args()
    try:
        import sys
        sys.stdout.reconfigure(encoding="utf-8")
    except (AttributeError, ValueError):
        pass

    data = {run: [r for r in load(run) if float(r["draws"]) >= a.min_draws] for run in a.runs}
    splits = sorted(a.split) or auto_split([float(r["draws"]) for rows in data.values() for r in rows])
    edges = [a.min_draws] + splits + [float("inf")]
    print("draw boundaries:", ", ".join(f"{e:g}" for e in splits) or "(one cluster)")
    # The skipped draw count (content the backend does not support) also switches as a whole, independently of the draw count; cluster it the same way.
    skip_splits = sorted(a.skip_split) or auto_split([float(r["skipped"]) for rows in data.values() for r in rows])
    skip_edges = [float("-inf")] + skip_splits + [float("inf")]
    print("skip boundaries:", ", ".join(f"{e:g}" for e in skip_splits) or "(one cluster)")
    for (lo, hi), (slo, shi) in ((d, s) for d in zip(edges, edges[1:]) for s in zip(skip_edges, skip_edges[1:])):
        print(f"\n== draws [{lo:g}, {hi:g})  skipped [{slo:g}, {shi:g})")
        print(f"{'run':24} {'frames':>6} {'draws':>7} " + " ".join(f"{k:>10}" for k in FIELDS) + f" {'p95 frame':>10}")
        for run, rows in data.items():
            v = [r for r in rows if lo <= float(r["draws"]) < hi and slo <= float(r["skipped"]) < shi]
            if len(v) < a.min_frames:
                continue
            mean = lambda k: statistics.fmean(float(r[k]) for r in v)
            frames = sorted(float(r["frame_ms"]) for r in v)
            p95 = frames[int(0.95 * (len(frames) - 1))]
            print(f"{os.path.basename(run.rstrip('/\\')):24} {len(v):6} {mean('draws'):7.0f} "
                  + " ".join(f"{mean(k):10.2f}" for k in FIELDS) + f" {p95:10.1f}")


if __name__ == "__main__":
    main()
