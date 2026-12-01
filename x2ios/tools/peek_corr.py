"""Line up X2_PEEK_LOG's per-frame memory records with x2_perf.csv, and find 32-bit words whose values change with a per-frame quantity (the draw count by default)
that splits into two states.

Usage:
  py tools/peek_corr.py <bench directory> --spec "<the same string as X2_PEEK>" [--log x2_peek.bin]
        [--column draws] [--low 200:1450] [--high 1450:] [--after 60] [--top 40]

Each word's score: frames are labelled as two classes by the --low/--high ranges, and with this word's values (sorted as u32 and as f32)
the best single threshold separating the classes is found; the score is the balanced accuracy (the mean of each class's hit rate; 0.5 = unrelated, 1.0 = in step).
Words with few values (8 or fewer) also report how many frames of each class each value appears in, so pointers, enums and flags stand out at a glance.
A lag of a frame or two between the state change and the field change is normal (the game updates its state, and draws less the next frame).
"""
import argparse
import csv
import os
import struct
import sys

import numpy as np


def parse_spec(spec):
    lens = []
    for item in spec.split(","):
        item = item.strip()
        if not item:
            continue
        n = int(item.split(":", 1)[1], 16) if ":" in item else 8
        n = min(n, 0x10000) & ~3
        if n:
            lens.append((item, n))
    return lens


def load_log(path, entries):
    rec = 16 + sum(8 + n for _, n in entries)
    data = open(path, "rb").read()
    count = len(data) // rec
    frames = np.empty(count, np.uint64)
    ns = np.empty(count, np.int64)
    where = np.empty((count, len(entries)), np.uint64)
    blobs = [np.empty((count, n // 4), np.uint32) for _, n in entries]
    for r in range(count):
        o = r * rec
        frames[r], ns[r] = struct.unpack_from("<QQ", data, o)
        o += 16
        for k, (_, n) in enumerate(entries):
            where[r, k] = struct.unpack_from("<Q", data, o)[0]
            blobs[k][r] = np.frombuffer(data, np.uint32, n // 4, o + 8)
            o += 8 + n
    return frames, ns, where, blobs


def load_perf(path, column):
    t, v = [], []
    with open(path, newline="") as f:
        for row in csv.DictReader(f):
            t.append(int(row["present_ns"]))
            v.append(float(row[column]))
    return np.array(t, np.int64), np.array(v)


def band(text):
    lo, hi = text.split(":")
    return float(lo) if lo else -np.inf, float(hi) if hi else np.inf


def best_threshold(values, labels):
    """The single-threshold split with the highest balanced accuracy (value <= threshold is one class)."""
    order = np.argsort(values, kind="stable")
    v, y = values[order], labels[order]
    n1 = y.sum()
    n0 = len(y) - n1
    if n0 == 0 or n1 == 0:
        return 0.5, None
    c1 = np.cumsum(y)
    c0 = np.arange(1, len(y) + 1) - c1
    # cut only where the value changes
    cut = np.nonzero(v[1:] != v[:-1])[0]
    if len(cut) == 0:
        return 0.5, None
    a = (c0[cut] / n0 + (n1 - c1[cut]) / n1) / 2      # left side is class 0
    b = (c1[cut] / n1 + (n0 - c0[cut]) / n0) / 2      # left side is class 1
    i, j = int(np.argmax(a)), int(np.argmax(b))
    if a[i] >= b[j]:
        return float(a[i]), v[cut[i]]
    return float(b[j]), v[cut[j]]


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("run")
    ap.add_argument("--spec", required=True)
    ap.add_argument("--log", default="x2_peek.bin")
    ap.add_argument("--column", default="draws")
    ap.add_argument("--low", default="200:1450")
    ap.add_argument("--high", default="1450:")
    ap.add_argument("--after", type=float, default=60.0, help="use only frames this many seconds after the process starts")
    ap.add_argument("--before", type=float, default=1e9, help="use only frames before this many seconds (with --after, choose a span where the high and low states alternate, so a monotonic counter is not taken as correlated)")
    ap.add_argument("--max-distinct", type=int, default=0, help="only words with at most this many distinct values (pointers, enums, flags); 0 = no limit")
    ap.add_argument("--top", type=int, default=40)
    a = ap.parse_args()

    entries = parse_spec(a.spec)
    frames, ns, where, blobs = load_log(os.path.join(a.run, a.log), entries)
    pt, pv = load_perf(os.path.join(a.run, "x2_perf.csv"), a.column)
    print("[*] %d peek records, %d perf rows" % (len(ns), len(pt)))

    # match each record with the perf row nearest in time (the two clocks are read in the same Present and should be within 1 ms)
    idx = np.clip(np.searchsorted(pt, ns), 1, len(pt) - 1)
    left = idx - 1
    pick = np.where((ns - pt[left]) < (pt[idx] - ns), left, idx)
    gap = np.abs(pt[pick] - ns)
    t0 = pt[0]
    keep = (gap < 5_000_000) & ((ns - t0) / 1e9 > a.after) & ((ns - t0) / 1e9 < a.before)
    val = pv[pick]
    lo, hi = band(a.low), band(a.high)
    is_lo = keep & (val >= lo[0]) & (val < lo[1])
    is_hi = keep & (val >= hi[0]) & (val < hi[1])
    use = is_lo | is_hi
    y = is_hi[use].astype(np.int64)
    print("[*] used frames: low %d, high %d (matched %d of %d)" % (is_lo.sum(), is_hi.sum(), keep.sum(), len(ns)))
    if is_lo.sum() < 20 or is_hi.sum() < 20:
        sys.exit("[!] too few frames of one class; use a run with more low-state frames")

    results = []
    for k, (name, n) in enumerate(entries):
        moved = len(set(where[use, k].tolist()))
        print("[*] entry #%d %s: %d distinct resolved addresses" % (k, name, moved))
        block = blobs[k][use]
        for w in range(block.shape[1]):
            col = block[:, w]
            if col.min() == col.max():
                continue
            if a.max_distinct and len(np.unique(col)) > a.max_distinct:
                continue
            s_u, thr_u = best_threshold(col.astype(np.float64), y)
            with np.errstate(invalid="ignore"):
                f = col.view(np.float32).astype(np.float64)
            fin = np.isfinite(f)
            s_f, thr_f = (0.5, None)
            if fin.all():
                s_f, thr_f = best_threshold(f, y)
            if s_f > s_u:
                results.append((s_f, k, w * 4, "f32", thr_f, col))
            else:
                results.append((s_u, k, w * 4, "u32", thr_u, col))
    results.sort(key=lambda r: -r[0])
    for s, k, off, kind, thr, col in results[:a.top]:
        vals, cnt = np.unique(col, return_counts=True)
        line = "%.3f  #%d +0x%04x %s" % (s, k, off, kind)
        if len(vals) <= 8:
            parts = []
            for v in vals:
                m = col == v
                parts.append("%08x(L%d/H%d)" % (v, int((m & (y == 0)).sum()), int((m & (y == 1)).sum())))
            line += "  " + " ".join(parts)
        else:
            lo_v = col[y == 0]
            hi_v = col[y == 1]
            if kind == "f32":
                line += "  thr %.6g  L med %.6g  H med %.6g" % (
                    thr, np.median(lo_v.view(np.float32)), np.median(hi_v.view(np.float32)))
            else:
                line += "  thr %#x  distinct %d" % (int(thr), len(vals))
        print(line)


if __name__ == "__main__":
    main()
