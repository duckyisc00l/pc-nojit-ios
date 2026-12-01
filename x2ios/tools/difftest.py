"""Differential test of the upstream lifter instruction by instruction: from the same initial register state, the local x86-64 hardware runs the original bytes,
and the result is compared with running the translated C (flags, general-purpose registers, XMM).

Upstream's `difftest64.py` (the patched copy in `build/upstream`, with `tools/lift_fixes.py` applied) does the sampling and generates the harness and assembly stubs; it
hard-codes the path of VS2022 Community in its build step, while this machine has BuildTools, so its functions are reused here
and only the build is replaced with the MSVC environment of `tools/devenv.py` (the upstream tree is not edited).

Usage:
  py tools/difftest.py <exe> <funcs.txt> [--count N] [--mnemonics a,b,c] [--out DIR]

--mnemonics keeps only samples of these mnemonics (for example, only SSE compares and rounding).
The output is the test program's report: for each mismatching sample, the instruction bytes, the disassembly and the differences.
"""
import argparse
import os
import random
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
LIFT = ROOT / "build" / "upstream" / "pcrecomp" / "tools" / "lift"   # the copy with upstream/patches applied, as lift64.py uses
sys.path.insert(0, str(LIFT))
sys.path.insert(0, str(ROOT / "tools"))

import difftest64 as dt          # noqa: E402  (upstream)
import lift64_cpu                 # noqa: E402
import lift_fixes                 # noqa: E402

lift_fixes.apply(lift64_cpu)
from devenv import msvc_env      # noqa: E402


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("exe")
    ap.add_argument("funcs")
    ap.add_argument("--count", type=int, default=4000)
    ap.add_argument("--mnemonics", default="")
    ap.add_argument("--exclude", default="", help="drop these mnemonics (shifts, for example: OF is undefined for counts other than 1, which upstream's table misses)")
    ap.add_argument("--index-align", action="store_true",
                    help="index registers take (k&7)*16 instead of k&7, so SSE accesses that need alignment (movaps and others) with an index no longer fault natively and get skipped")
    ap.add_argument("--skipped", default="", help="write samples skipped for lifting failures / RECOMP_TODO to this file")
    ap.add_argument("--out", default=os.path.join(tempfile.gettempdir(), "x2_difftest"))
    a = ap.parse_args()

    rng = random.Random(1234567)
    base, soi, read_va, cases = dt.collect_corpus(a.exe, a.funcs, a.count)
    if a.mnemonics:
        keep = set(a.mnemonics.split(","))
        cases = [c for c in cases if c[1][0] in keep]      # (bytes, (mnemonic, op_str, ...))
    if a.exclude:
        drop = set(a.exclude.split(","))
        cases = [c for c in cases if c[1][0] not in drop]
    print("[*] %d distinct encodings" % len(cases))
    lifter = dt.Lifter(image_size=soi, read_va=None, image_base=base)

    out = a.out
    shutil.rmtree(out, ignore_errors=True)
    os.makedirs(out)
    shutil.copy(os.path.normpath(dt.CPU64_H), out)
    shutil.copy(os.path.join(dt.HERE, "difftest64.asm"), out)
    dt.emit_seeds(out, 64, 8, rng)
    path, ntab, skipped = dt.build_harness(out, cases, lifter)
    print("[*] harness: %d testable cases, %d skipped" % (ntab, len(skipped)))
    if a.skipped:
        with open(a.skipped, "w", encoding="utf-8") as f:
            for idx, mn, ops, why in skipped:
                f.write("%s %s\t%s\n" % (mn, ops, why.replace("\n", " ")[:300]))
    body = Path(path).read_text()
    body = body.replace("#include <windows.h>", '#include <windows.h>\n#include "dtseeds.h"')
    if a.index_align:
        old = "in.gpr[k] = (uint64_t)(k & 7);"
        assert old in body, "upstream harness changed: index seeding not found"
        body = body.replace(old, "in.gpr[k] = (uint64_t)((k & 7) << 4);")
    Path(path).write_text(body)

    env = msvc_env()
    for cmd in (["ml64", "/nologo", "/c", "difftest64.asm"],
                ["cl", "/nologo", "/Od", "/W3", "/I", os.path.dirname(os.path.normpath(dt.CPU64_H)), "dtmain.c", "difftest64.obj", "/Fe:difftest64.exe"]):
        # CreateProcess searches the caller's PATH, not the one in env.
        exe = shutil.which(cmd[0], path=env.get("PATH") or env.get("Path"))
        r = subprocess.run([exe] + cmd[1:], cwd=out, env=env, capture_output=True, text=True, errors="replace")
        if r.returncode:
            print("[!] build failed:", " ".join(cmd))
            print((r.stdout + r.stderr)[-4000:])
            raise SystemExit(1)
    r = subprocess.run([os.path.join(out, "difftest64.exe")], cwd=out, capture_output=True, text=True, errors="replace")
    sys.stdout.write(r.stdout)
    sys.stderr.write(r.stderr)
    raise SystemExit(r.returncode)


if __name__ == "__main__":
    main()
