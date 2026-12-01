"""Build driver for The Witness: function catalog (no PDB, disasm64 only) -> pcrecomp lifting -> gap statistics.

Usage: python profiles/witness/build.py [catalog|lift|host|run|all]
Input is read only from the Steam install directory in profile.toml; products go to build/witness/ (never committed).
"""
import argparse
import hashlib
import os
import subprocess
import sys
import tomllib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))
import x2build  # noqa: E402

HERE = Path(__file__).resolve().parent
PROFILE = tomllib.loads((HERE / "profile.toml").read_text(encoding="utf-8"))
EXE = Path(PROFILE["rom_dir"]) / PROFILE["main_module"]
OUT = ROOT / "build" / "witness"


def check_input():
    """Products of a fixed build may only use that build's input."""
    identity = next(b for b in PROFILE["build"] if b["module"] == EXE.name)
    if hashlib.sha256(EXE.read_bytes()).hexdigest() != identity["sha256"]:
        raise SystemExit("input build changed: survey again and update the profile first; old directories and addresses must not be reused")


def catalog():
    OUT.mkdir(parents=True, exist_ok=True)
    x2build.catalog(OUT, EXE)   # no PDB: disasm64 only


def lift():
    meta = x2build.lift(OUT, EXE, split=600)
    print("[lift] RECOMP_TODO:", x2build.todo_report(OUT, top=25))
    return meta


def aot_inputs():
    """Check the extra modules' builds and lay out non-overlapping image ranges (rebasing at build time when needed)."""
    modules = []
    for name in PROFILE.get("aot_modules", []):
        module = Path(PROFILE["rom_dir"]) / name
        identity = next(b for b in PROFILE["build"] if b["module"] == name)
        if hashlib.sha256(module.read_bytes()).hexdigest() != identity["sha256"]:
            raise SystemExit(f"input build changed: {name}")
        modules.append(module)
    return x2build.place_modules(ROOT / "build" / "witness", Path(PROFILE["rom_dir"]) / PROFILE["main_module"], modules)


def host():
    x2build.verify_lift(OUT, EXE)
    objects, tags = [], []
    placed = aot_inputs()
    for i, name in enumerate(PROFILE.get("aot_modules", [])):
        module = placed[name]
        module_out = OUT / "modules" / name
        if not (module_out / "gen/recomp_meta.json").exists():
            module_out.mkdir(parents=True, exist_ok=True)
            x2build.catalog(module_out, module)
            x2build.lift(module_out, module)
        x2build.verify_lift(module_out, module)
        tag = f"dependency{i + 1}"
        objects.extend(x2build.host_module_objects(module_out, name, tag))
        tags.append(tag)
    srcs, incs = x2build.runtime_sources(OUT / "gen", [ROOT / "host" / "console" / "x2_run.c"])
    if tags:
        srcs.append(x2build.module_manifest(OUT, tags))
    return x2build.host_build(OUT, srcs, incs, defines=[f"X2_EXTRA_MODULES={len(tags)}"], link_objects=objects)


def run():
    work = OUT / "work"
    work.mkdir(exist_ok=True)
    env = dict(os.environ, X2_ASSET_ROOT=PROFILE["rom_dir"])
    try:
        result = subprocess.run([str(OUT / "host.exe"), str(work),
                                 "C:\\x2\\work\\" + PROFILE["main_module"]],
                                cwd=OUT, env=env, capture_output=True, timeout=60)
        stdout, stderr, code = result.stdout, result.stderr, result.returncode
    except subprocess.TimeoutExpired as exc:
        stdout, stderr, code = exc.stdout or b"", exc.stderr or b"", 124
        stderr += b"\nx2: host run reached the 60-second observation limit\n"
    (OUT / "host_stdout.txt").write_bytes(stdout)
    (OUT / "host_stderr.txt").write_bytes(stderr)
    print(stdout.decode("utf-8", errors="replace"), end="")
    print(stderr.decode("utf-8", errors="replace"), end="", file=sys.stderr)
    print(f"[run] exit {code:#x}")
    return code


STAGES = {"catalog": catalog, "lift": lift, "host": host}

if __name__ == "__main__":
    sys.stdout.reconfigure(encoding="utf-8")
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("stage", nargs="?", default="all", choices=[*STAGES, "run", "all"])
    ap.add_argument("--module", default=PROFILE["main_module"], choices=[b["module"] for b in PROFILE["build"]])
    args = ap.parse_args()
    stage = args.stage
    if args.module != PROFILE["main_module"]:
        if stage not in ("catalog", "lift"):
            ap.error("extra modules currently support catalog / lift; multi-module host linking is being added")
        EXE = Path(PROFILE["rom_dir"]) / args.module
        OUT = ROOT / "build" / "witness" / "modules" / args.module
    check_input()
    if args.module != PROFILE["main_module"] and args.module in PROFILE.get("aot_modules", []):
        EXE = aot_inputs()[args.module]
    if stage == "run":
        sys.exit(run())
    for name, fn in STAGES.items():
        if stage in (name, "all"):
            fn()
