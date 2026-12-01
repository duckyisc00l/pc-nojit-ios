"""Wait for a long background job for at most --max seconds, then print its
progress and return -- so an agent waiting on the job is woken at least that
often (AGENTS.md rule 13: the model's context cache expires after about an
hour; waking inside that window is cheap, after it the whole context is paid
again).

    py tools/progress_wait.py --log build/sekiro/build_t29.log \
        --count "build/sekiro/ios-obj-arm64-tso/*.o" --done "IPA|FAILED" [--max 2700]

Returns early when a --done pattern appears in the log or a --done-file
exists.  --count globs report how many files are newer than when the wait
started and in total (objects compiled, sources generated)."""
import argparse
import glob
import re
import sys
import time
from pathlib import Path


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--log", action="append", default=[], help="log file(s) to tail")
    ap.add_argument("--count", action="append", default=[], help="glob of output files to count")
    ap.add_argument("--done", help="regex that marks the job finished, searched in the logs")
    ap.add_argument("--done-file", help="file whose existence marks the job finished")
    ap.add_argument("--max", type=float, default=2700, help="seconds to wait at most (default 45 min)")
    ap.add_argument("--poll", type=float, default=30)
    ap.add_argument("--tail", type=int, default=8)
    a = ap.parse_args()
    start = time.time()
    done_re = re.compile(a.done) if a.done else None
    finished = False
    while time.time() - start < a.max:
        if a.done_file and Path(a.done_file).exists():
            finished = True
            break
        if done_re:
            for log in a.log:
                try:
                    if done_re.search(Path(log).read_text(encoding="utf-8", errors="replace")):
                        finished = True
                except OSError:
                    pass
            if finished:
                break
        time.sleep(min(a.poll, max(0.0, a.max - (time.time() - start))))
    print(f"[progress] waited {(time.time() - start) / 60:.1f} min; {'finished' if finished else 'still running'}")
    for pattern in a.count:
        files = glob.glob(pattern)
        newer = sum(1 for f in files if Path(f).stat().st_mtime >= start)
        print(f"[progress] {pattern}: {len(files)} files, {newer} written during this wait")
    for log in a.log:
        try:
            lines = Path(log).read_text(encoding="utf-8", errors="replace").splitlines()
        except OSError:
            print(f"[progress] {log}: missing")
            continue
        print(f"[progress] {log} ({len(lines)} lines), last {a.tail}:")
        for line in lines[-a.tail:]:
            print("   ", line[:300])
    return 0


if __name__ == "__main__":
    # Log tails can hold any bytes; a GBK console must not stop the report.
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    sys.exit(main())
