"""Build driver for Sekiro: main module + extra AOT modules -> Windows host / iOS IPA.

Usage: python profiles/sekiro/build.py [catalog|lift|host|run|ios|shaders|all] [--module NAME] [--split N]
Input is read only from the install directory in profile.toml; products go to build/sekiro/ (never committed).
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
OUT = ROOT / "build" / "sekiro"


def identity(name):
    return next(b for b in PROFILE["build"] if b["module"] == name)


def module_path(name):
    return Path(PROFILE["rom_dir"]) / name


def check_input(name=None):
    name = name or PROFILE["main_module"]
    p = module_path(name)
    ident = identity(name)
    if hashlib.sha256(p.read_bytes()).hexdigest() != ident["sha256"]:
        raise SystemExit(f"input build changed: {name}")


def placed_inputs():
    """Check the extra modules' builds and lay out the images by the host reservation / no-overlap rules."""
    mods = []
    for name in PROFILE.get("aot_modules", []):
        check_input(name)
        mods.append(module_path(name))
    return x2build.place_modules(OUT, module_path(PROFILE["main_module"]), mods)


def catalog(name=None):
    name = name or PROFILE["main_module"]
    check_input(name)
    if name == PROFILE["main_module"]:
        OUT.mkdir(parents=True, exist_ok=True)
        x2build.catalog(OUT, module_path(name))
    else:
        placed = placed_inputs()[name]
        d = OUT / "modules" / name
        d.mkdir(parents=True, exist_ok=True)
        x2build.catalog(d, placed)


def lift(name=None, split=600):
    name = name or PROFILE["main_module"]
    check_input(name)
    if name == PROFILE["main_module"]:
        meta = x2build.lift(OUT, module_path(name), split=split)
    else:
        placed = placed_inputs()[name]
        d = OUT / "modules" / name
        d.mkdir(parents=True, exist_ok=True)
        meta = x2build.lift(d, placed, split=split)
    print("[lift]", {k: meta.get(k) for k in ("functions", "translation_units", "lift_errors", "recomp_todo_sites", "imports")})
    print("[lift] RECOMP_TODO:", x2build.todo_report(OUT if name == PROFILE["main_module"] else OUT / "modules" / name, top=25))


def host():
    x2build.verify_lift(OUT, module_path(PROFILE["main_module"]))
    placed = placed_inputs()
    objects, tags = [], []
    for i, name in enumerate(PROFILE.get("aot_modules", [])):
        module = placed[name]
        d = OUT / "modules" / name
        if not (d / "gen" / "recomp_meta.json").exists():
            d.mkdir(parents=True, exist_ok=True)
            x2build.catalog(d, module)
            x2build.lift(d, module)
        x2build.verify_lift(d, module)
        objects.extend(x2build.host_module_objects(d, name, f"dependency{i + 1}"))
        tags.append(f"dependency{i + 1}")
    srcs, incs = x2build.runtime_sources(OUT / "gen", [ROOT / "host" / "console" / "x2_run.c"])
    if tags:
        srcs.append(x2build.module_manifest(OUT, tags))
    return x2build.host_build(OUT, srcs, incs,
                              defines=[f"X2_EXTRA_MODULES={len(tags)}"], link_objects=objects)


def run(timeout=180):
    work = OUT / "work"
    work.mkdir(exist_ok=True)
    env = dict(os.environ, X2_ASSET_ROOT=PROFILE["rom_dir"], X2_PERMISSIVE="1")
    try:
        r = subprocess.run([str(OUT / "host.exe"), str(work),
                            "C:\\x2\\work\\" + PROFILE["main_module"]],
                           cwd=OUT, env=env, capture_output=True, timeout=timeout)
        out, err, code = r.stdout, r.stderr, r.returncode
    except subprocess.TimeoutExpired as e:
        out, err, code = e.stdout or b"", e.stderr or b"", 124
        err += b"\nx2: host run reached the observation limit\n"
    (OUT / "host_stdout.txt").write_bytes(out)
    (OUT / "host_stderr.txt").write_bytes(err)
    sys.stdout.write(out.decode("utf-8", "replace"))
    sys.stderr.write(err.decode("utf-8", "replace"))
    print(f"[run] exit {code:#x}")
    return code


def ios(optimize_aot=True, memory_model=None, pgo=None, stack_ordered=False):
    """iPad shell: main module + extra AOT modules + the generic iOS entry; game data is pushed through Documents/assets."""
    x2build.verify_lift(OUT, module_path(PROFILE["main_module"]))
    placed = placed_inputs()
    srcs, incs = x2build.runtime_sources(
        OUT / "gen",
        [ROOT / "host" / "console" / "x2_run.c",
         ROOT / "host" / "ios" / "x2_console_entry.c",
         ROOT / "host" / "ios" / "x2_app.m"])
    tags, module_srcs, module_incs = [], [], []
    for i, mod_name in enumerate(PROFILE.get("aot_modules", [])):
        d = OUT / "modules" / mod_name
        if not (d / "gen" / "recomp_meta.json").exists():
            d.mkdir(parents=True, exist_ok=True)
            x2build.catalog(d, placed[mod_name])
            x2build.lift(d, placed[mod_name])
        x2build.verify_lift(d, placed[mod_name])
        tag = f"dependency{i + 1}"
        module_srcs += x2build.ios_module_sources(OUT, mod_name, tag, d / "gen")
        module_incs.append(d / "gen")
        tags.append(tag)
    srcs += module_srcs
    if tags:
        srcs.append(x2build.module_manifest(OUT, tags))
        incs += module_incs
    name = PROFILE["main_module"]
    resources = []
    pack = OUT / "x2_shaders.pack"
    if pack.exists():
        resources.append((pack, "shaders/x2_shaders.pack"))
    else:
        print("[ios] x2_shaders.pack is missing: run the offline shader pipeline of tools/shader_pack.py first")
    # Guest memory ordering (runtime/pcrecomp/x2_memory.h): "ordered" fences
    # every access, "tso" uses load-acquire/store-release (x86's order without
    # fences), "relaxed" leaves ordinary accesses unordered (breaks this game).
    memory_model = memory_model or PROFILE.get("memory_model", "ordered")
    if memory_model not in ("ordered", "tso", "relaxed"):
        raise SystemExit(f"memory_model must be ordered, tso or relaxed: {memory_model}")
    print(f"[ios] guest memory model: {memory_model}")
    return x2build.ios_build(
        OUT, srcs, incs, "X2Sekiro", "dev.x2ios.sekiro",
        archs=("arm64",),
        defines=[f'X2_GUEST_MODULE="{name}"', "X2_NO_MAIN",
                 *({"relaxed": ["X2_MEMORY_RELAXED"], "tso": ["X2_MEMORY_TSO"]}.get(memory_model, [])),
                 *(["X2_STACK_ORDERED"] if stack_ordered else []),
                 "X2_PERMISSIVE_DEFAULT",   # imports are not complete yet: an unimplemented import returns 0 and is logged (unresolved; see the notes)
                 f"X2_EXTRA_MODULES={len(tags)}"],
        resources=resources, optimize_aot=optimize_aot,
        obj_tag=("" if memory_model == "ordered" else memory_model) + ("-stack" if stack_ordered else ""), pgo=pgo,
        profile=Path(__file__).with_name("profile.toml"))


def shaders():
    """Offline shader pipeline: DXBC -> SPIR-V -> MSL/AIR -> metallib -> ABI 2 -> pack.

    Needs shader_dump (exported by running the game with X2_DUMP_SHADERS=<dir>), and in WSL
    vkd3d-compiler and x2_msl, plus Apple's Metal Developer Tools for Windows.
    Each stage skips what already exists, so it can run again.
    """
    dump = OUT / "shader_dump"
    if not dump.exists() or not any(dump.glob("*.dxbc")):
        raise SystemExit(f"no DXBC export: {dump} (run the game once with X2_DUMP_SHADERS first)")
    py, tool = sys.executable, ROOT / "tools" / "shader_pack.py"
    spv, final, meta = OUT / "shader_msl", OUT / "shader_final", OUT / "shader_meta"
    keys = OUT / "shader_keys.tsv"
    steps = [
        [py, str(tool), "spv", "--dump", str(dump), "--out", str(spv)],
        [py, str(tool), "msl", "--dir", str(spv), "--out", str(final)],
        [py, str(tool), "check", "--dir", str(final)],
        # pixel/compute shaders use fast math, vertex shaders stay strict (measurements in docs/reference/graphics.md)
        [py, str(tool), "air", "--dir", str(final), "--math", "mixed"],
        [py, str(tool), "lib", "--dir", str(final)],
        [py, str(tool), "keys", "--dump", str(dump), "--out", str(keys)],
        [py, str(tool), "meta", "--dir", str(final), "--dump", str(dump), "--out", str(meta)],
        [py, str(tool), "pack", "--dir", str(final), "--meta", str(meta), "--keys", str(keys),
         "--out", str(OUT / "x2_shaders.pack")],
    ]
    for cmd in steps:
        print(f"[shaders] {cmd[2]}", flush=True)
        if subprocess.run(cmd).returncode:
            raise SystemExit(f"shader stage failed: {cmd[2]}")


STAGES = {"catalog": catalog, "lift": lift, "host": host, "ios": ios, "shaders": shaders}

if __name__ == "__main__":
    sys.stdout.reconfigure(encoding="utf-8")
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("stage", nargs="?", default="all", choices=[*STAGES, "run", "all"])
    ap.add_argument("--module", default=None, help="the main module or a name from aot_modules")
    ap.add_argument("--split", type=int, default=600)
    ap.add_argument("--optimize-aot", action=argparse.BooleanOptionalAction, default=True,
                    help="optimize iOS compile units of generated functions (on by default)")
    ap.add_argument("--memory-model", choices=("ordered", "tso", "relaxed"),
                    help="override profile.toml's memory_model (whether ordinary guest memory accesses each carry ordering)")
    ap.add_argument("--stack-ordered", action="store_true",
                    help="ios: stack accesses (rsp-relative, push/pop) also follow the guest memory order (-DX2_STACK_ORDERED, for comparison)")
    ap.add_argument("--pgo", default=None,
                    help="ios: generate builds the instrumented version; or a .profdata path to optimize with (see ios_build in tools/x2build.py)")
    a = ap.parse_args()
    if a.module:
        if a.module != PROFILE["main_module"] and a.module not in PROFILE.get("aot_modules", []):
            ap.error(f"{a.module} is not in the profile's module list")
        if a.stage == "host":
            ap.error("host links the main module and every AOT module at once; --module is only for catalog/lift")
        if a.stage == "run":
            ap.error("run uses host.exe and takes no --module")
    if a.stage == "run":
        sys.exit(run())
    for name, fn in STAGES.items():
        if a.stage in (name, "all"):
            if name == "lift":
                fn(a.module, a.split)
            elif name == "catalog":
                fn(a.module)
            elif name == "ios":
                fn(a.optimize_aot, a.memory_model, a.pgo, a.stack_ordered)
            else:
                fn()
