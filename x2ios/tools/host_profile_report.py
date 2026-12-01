"""Summarize Documents/x2_host_profile.txt (host/ios/x2_host_profile.c).

Symbolizes the locations inside the app binary with llvm-symbolizer (WSL,
LLVM 22) against the unstripped binary of the build and prints, for the
busiest threads:
  self      -- where the sampled pc was (system code by the symbol the device
               recorded, app code by function);
  inclusive -- app functions anywhere on the sampled stack;
  callers   -- for the top system leaves, the first app function on the stack.
Busy = samples not in a known wait (mach_msg, psynch, semaphores, ...).

Usage:
  py tools/host_profile_report.py <x2_host_profile.txt> <app binary> [--top 20] [--threads 6]
"""
import argparse
import bisect
import collections
import re
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import devenv  # noqa: E402

LOC = re.compile(r"(\S+)\+0x([0-9a-f]+) (\S+)")
IDLE = re.compile(r"mach_msg2_trap|__ulock_wait|__psynch_cvwait|semaphore_(timed)?wait_trap|__semwait_signal"
                  r"|__workq_kernreturn|kevent|__select|__psynch_mutexwait|__wait4|nanosleep")


def parse(path):
    threads = []
    for line in Path(path).read_text(encoding="utf-8", errors="replace").splitlines():
        if line.startswith("# thread"):
            m = re.match(r'# thread (\d+) "(.*)" samples=(\d+)', line)
            threads.append({"name": m.group(2), "samples": int(m.group(3)), "stacks": []})
        elif threads and line[:1].isdigit():
            count, rest = line.split(" ", 1)
            frames = [(img, int(off, 16), sym) for img, off, sym in LOC.findall(rest)]
            threads[-1]["stacks"].append((int(count), frames))
    return threads


def symbolize(binary, offsets):
    """Nearest preceding text symbol of the binary's symbol table (the app has
    no DWARF, where llvm-symbolizer answers ??)."""
    if not offsets:
        return {}
    script = (f"$X2_ENV/llvm22/usr/lib/llvm-22/bin/llvm-nm -n --defined-only "
              f"{devenv._sh_quote(devenv.win_to_wsl(binary))}")
    r = devenv.run_wsl(None, script=script, capture_output=True, text=True, encoding="utf-8", errors="replace")
    addrs, names = [], []
    for line in r.stdout.splitlines():
        parts = line.split()
        if len(parts) == 3 and parts[1] in "tT":
            addrs.append(int(parts[0], 16) - 0x100000000)
            names.append(parts[2][1:] if parts[2].startswith("_") else parts[2])
    out = {}
    for o in offsets:
        i = bisect.bisect_right(addrs, o) - 1
        out[o] = names[i] if i >= 0 else f"?+0x{o:x}"
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("profile")
    ap.add_argument("binary")
    ap.add_argument("--top", type=int, default=20)
    ap.add_argument("--threads", type=int, default=6)
    ap.add_argument("--image", help="app image name in the profile (default: the binary's file name)")
    a = ap.parse_args()
    threads = parse(a.profile)
    app = a.image or Path(a.binary).name
    # Return addresses point after the call; symbolize call sites (-4).
    offs = {off if d == 0 else off - 4 for t in threads for _, fr in t["stacks"]
            for d, (img, off, _) in enumerate(fr) if img == app}
    names = symbolize(a.binary, offs)

    def name(d, img, off, sym):
        return names.get(off if d == 0 else off - 4, f"?+0x{off:x}") if img == app else f"{img}:{sym}"

    for t in threads:
        t["busy"] = sum(c for c, fr in t["stacks"] if fr and not IDLE.search(fr[0][2]))
    for t in sorted(threads, key=lambda t: -t["busy"])[:a.threads]:
        total = t["samples"]
        selfc, incl, callers = collections.Counter(), collections.Counter(), collections.defaultdict(collections.Counter)
        for count, fr in t["stacks"]:
            if not fr or IDLE.search(fr[0][2]):
                continue
            leaf = name(0, *fr[0])
            selfc[leaf] += count
            seen = set()
            for d, f in enumerate(fr):
                if f[0] == app:
                    n = name(d, *f)
                    if n not in seen:
                        seen.add(n); incl[n] += count
            if fr[0][0] != app:
                first = next((name(d, *f) for d, f in enumerate(fr) if f[0] == app), "(no app frame)")
                callers[leaf][first] += count
        print(f"\n## {t['name']}  busy {100.0 * t['busy'] / total:.0f}% of {total} samples")
        print("  self:")
        for k, n in selfc.most_common(a.top):
            print(f"    {100.0 * n / total:5.1f}%  {k}")
        print("  inclusive (app):")
        for k, n in incl.most_common(a.top):
            print(f"    {100.0 * n / total:5.1f}%  {k}")
        for leaf, _ in [x for x in selfc.most_common(8) if x[0] in callers][:4]:
            print(f"  callers of {leaf}:")
            for k, n in callers[leaf].most_common(5):
                print(f"    {100.0 * n / total:5.1f}%  {k}")
        # Where the thread blocks: the first two app frames of each wait.
        waits = collections.Counter()
        for count, fr in t["stacks"]:
            if fr and IDLE.search(fr[0][2]):
                apps = [name(d, *f) for d, f in enumerate(fr) if f[0] == app][:3]
                waits[" <- ".join(apps) or fr[0][2]] += count
        print("  waiting in:")
        for k, n in waits.most_common(min(a.top, 8)):
            print(f"    {100.0 * n / total:5.1f}%  {k}")


if __name__ == "__main__":
    main()
