"""Compile every offline MSL shader with the Apple Metal toolchain to catch
translation errors before packing.

Usage: python tools/shader_validate.py [--msl DIR] [--jobs N] [--limit N]

The Metal Developer Tools for Windows package provides metal.exe; it accepts
-fsyntax-only so validation does not write .air files.  Failures are written to
<msl dir>/validate_failures.txt and their diagnostics to validate/<hash>.txt.
"""
import argparse
import concurrent.futures
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
METAL = Path(r"C:/Program Files/Metal Developer Tools/bin/metal.exe")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--msl", required=True, help="MSL directory, such as build/<game>/shader_msl")
    ap.add_argument("--out", required=True, help="output directory, such as build/<game>/shader_validate")
    ap.add_argument("--jobs", type=int, default=8)
    ap.add_argument("--limit", type=int, default=0)
    ap.add_argument("--metal", default=str(METAL))
    args = ap.parse_args()
    msl = Path(args.msl)
    out = Path(args.out)
    out.mkdir(parents=True, exist_ok=True)
    files = sorted(msl.glob("*.metal"))
    if args.limit:
        files = files[: args.limit]
    print(f"validating {len(files)} MSL files with {args.metal}", flush=True)
    fails = []

    def one(path):
        r = subprocess.run(
            [args.metal, "-std=metal3.1", "-mios-version-min=17.0", "-fno-fast-math",
             "-fsyntax-only", str(path)],
            capture_output=True, text=True, errors="replace")
        if r.returncode != 0:
            (out / (path.stem + ".txt")).write_text(r.stdout + r.stderr,
                                                    encoding="utf-8", errors="replace")
            return path.stem, (r.stdout + r.stderr).strip().splitlines()[:1]
        return None

    done = 0
    with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as ex:
        for res in ex.map(one, files):
            done += 1
            if res:
                fails.append(res)
            if done % 500 == 0:
                print(f"  {done}/{len(files)} failures={len(fails)}", flush=True)
    report = out / "validate_failures.txt"
    report.write_text("\n".join(f"{h}\t{msg}" for h, msg in fails), encoding="utf-8")
    print(f"done: {len(files)} checked, {len(fails)} failed -> {report}")
    for h, msg in fails[:15]:
        print(f"  {h}: {msg}")


if __name__ == "__main__":
    sys.stdout.reconfigure(encoding="utf-8")
    main()
