"""M1 pipeline: test PE -> native oracle -> function catalog -> pcrecomp lifting -> host/iOS builds and comparison.

Usage: python tests/m1/build_m1.py [--guest a|b] [native|catalog|lift|host|ios|all]
  a: a C program without CRT (integers, SSE, jump tables, indirect calls, callbacks)
  b: C++ (TLS, FH3 exceptions, multithreading, memory order)
Products go to build/m1/<guest>/ (never committed).
"""
import argparse
import re
import shutil
import subprocess
import sys
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))
import devenv  # noqa: E402
import x2build  # noqa: E402

HERE = Path(__file__).resolve().parent
GUEST_DIR = HERE / "guest"
UP = ROOT / "build" / "upstream" / "pcrecomp"
LLVM = Path(r"C:\Program Files\LLVM\bin")
IMAGE_BASE, TEXT_RVA = 0x140000000, 0x1000
IOS_MIN = "26.0"

GUESTS = {
    "a": {"name": "m1_guest", "srcs": ["m1_guest.c"], "cflags": ["/Oi"], "libs": ["x2host.lib"],
          "app": "X2M1", "bundle": "dev.x2ios.m1"},
    "b": {"name": "m1b_guest", "srcs": ["m1b_guest.cpp", "tls_support.c"],
          "cflags": ["/Oi", "/EHsc", "/d2FH4-", "/MD", "/GR-"],
          "libs": ["x2host.lib", "kernel32.lib", "vcruntime.lib"], "ldflags": ["/INCLUDE:_tls_used"],
          "app": "X2M1B", "bundle": "dev.x2ios.m1b"},
}

G = OUT = GEN = None


def sh(cmd, cwd=None, msvc=True):
    print("+", " ".join(str(c) for c in cmd))
    r = (devenv.run_msvc if msvc else subprocess.run)([str(c) for c in cmd], cwd=cwd or OUT,
                                                     capture_output=True, text=True, errors="replace")
    if r.returncode != 0:
        sys.stdout.write(r.stdout[-4000:] + r.stderr[-4000:])
        raise SystemExit(f"failed: {cmd[0]} exit code {r.returncode}")
    return r.stdout


def native():
    """Compile x2host.dll and the guest, run natively for the expected output."""
    OUT.mkdir(parents=True, exist_ok=True)
    sh(["cl", "/nologo", "/utf-8", "/O2", "/LD", "/MD", GUEST_DIR / "x2host.c", "/Fe:x2host.dll"])
    sh(["cl", "/nologo", "/utf-8", "/O2", "/GS-", "/Gs1000000", "/Zi", *G["cflags"], "/c",
        *[GUEST_DIR / s for s in G["srcs"]]])
    objs = [Path(s).with_suffix(".obj").name for s in G["srcs"]]
    sh(["link", "/nologo", "/NODEFAULTLIB", "/ENTRY:x2_entry", "/SUBSYSTEM:CONSOLE", "/DEBUG",
        "/INCREMENTAL:NO", "/MAP", *G.get("ldflags", []), *objs, *G["libs"], f"/OUT:{G['name']}.exe"])
    out = sh([OUT / f"{G['name']}.exe"], msvc=False)
    (OUT / "expected.txt").write_text(out, encoding="utf-8")
    print(out)


def catalog():
    """The PDB gives the true function boundaries; disasm64's result is compared with it to confirm recovery without symbols."""
    dump = sh([LLVM / "llvm-pdbutil.exe", "dump", "--symbols", f"{G['name']}.pdb"], msvc=False)
    rx = re.compile(r"S_[GL]PROC32 \[size = \d+\] `([^`]+)`\s+parent = \d+, end = \d+, addr = 0001:(\d+), code size = (\d+)")
    funcs = {IMAGE_BASE + TEXT_RVA + int(off): (int(size), re.sub(r"\W", "_", name))
             for name, off, size in rx.findall(dump)}
    sh([sys.executable, UP / "tools" / "disasm" / "disasm64.py", f"{G['name']}.exe", "-o", "disasm64.json",
        "--funcs-txt", "funcs_disasm64.txt"], msvc=False)
    dis = {}
    for line in open(OUT / "funcs_disasm64.txt"):
        if line.startswith("0x"):
            va, size, name = line.split()[:3]
            dis[int(va, 16)] = (int(size, 16), name)
    pdb = set(funcs)
    print(f"PDB functions {len(pdb)}, disasm64 {len(dis)}, common {len(pdb & set(dis))}, "
          f"missed {sorted(hex(x) for x in pdb - set(dis))}, extra {sorted(hex(x) for x in set(dis) - pdb)}")
    # The PDB does not list C++ catch/unwind funclets, which disasm64 finds from the EH tables: take the union, with names from the PDB
    with open(OUT / "funcs.txt", "w") as f:
        for va in sorted(pdb | set(dis)):
            size, name = funcs.get(va) or dis[va]
            f.write("0x%x 0x%x %s\n" % (va, size, name))


def lift():
    """Patched pcrecomp lifts the whole image, and the guest PE is embedded as data (iOS cannot execute it, only read it)."""
    shutil.rmtree(GEN, ignore_errors=True)
    print(sh([sys.executable, "-X", "utf8", UP / "tools" / "lift" / "generate64.py", f"{G['name']}.exe",
              "funcs.txt", GEN, "--split", "400"], msvc=False).strip().splitlines()[-1])
    data = (OUT / f"{G['name']}.exe").read_bytes()
    rows = ",\n".join(",".join(str(b) for b in data[i:i + 32]) for i in range(0, len(data), 32))
    (GEN / "guest_image.c").write_text(
        "#include <stddef.h>\nconst unsigned char x2_guest_image[] = {\n" + rows +
        "\n};\nconst size_t x2_guest_image_len = sizeof x2_guest_image;\n")
    print((GEN / "recomp_meta.json").read_text())


def sources():
    """C sources of the host program: all of os/win64 + graphics + audio (the iOS app shell refers to these layers too)."""
    rt = UP / "runtime" / "recomp64_cpu"
    os_dir = ROOT / "os" / "win64"
    return ([*sorted(GEN.glob("recomp_*.c")), GEN / "guest_image.c",
             ROOT / "runtime" / "pcrecomp" / "x2_eh.c",
             ROOT / "runtime" / "src" / "pe64.c", ROOT / "runtime" / "pcrecomp" / "x2_pcrecomp.c",
             *sorted(os_dir.glob("*.c")), *sorted((ROOT / "graphics").glob("*.c")),
             *sorted((ROOT / "audio").glob("*.c")), HERE / "host" / "m1_host.c"],
            [GEN, rt, ROOT / "runtime" / "pcrecomp", ROOT / "runtime" / "include", os_dir,
             ROOT / "graphics", ROOT / "audio"])


def compare(actual, label):
    exp = (OUT / "expected.txt").read_text().split()
    act = actual.split()
    bad = [(e, a) for e, a in zip(exp, act) if e != a]
    if len(exp) != len(act) or bad:
        print(f"[{label}] mismatch: expected {len(exp)} lines, got {len(act)}")
        for e, a in bad:
            print(f"  expected {e}\n  actual   {a}")
        for extra in act[len(exp):]:
            print(f"  extra {extra}")
        return False
    print(f"[{label}] all {len(exp)} items match the native oracle")
    return True


def host():
    """Compile and run the recompiled code on Windows x86-64; X2_PORTABLE_SEG makes gs/cpuid take the same portable implementation as iOS."""
    srcs, incs = sources()
    sh(["cl", "/nologo", "/utf-8", "/O2", "/std:c11", "/DX2_PORTABLE_SEG", "/wd4146", "/wd4244", "/wd4102",
        *[f"/I{i}" for i in incs], *srcs, "/Fe:host.exe", "/Fo:" + str(OUT) + "\\"])
    r = subprocess.run([str(OUT / "host.exe")], cwd=OUT, capture_output=True, text=True, errors="replace")
    (OUT / "host_actual.txt").write_text(r.stdout, encoding="utf-8")
    if r.stderr.strip():
        print(r.stderr[-3000:])
    if not compare(r.stdout, "host") or r.returncode != 0:
        raise SystemExit(f"host failed, exit code {r.returncode}")


def ios():
    """Cross-compile to iOS and package an unsigned IPA (sharing x2build's frameworks and Metal linking)."""
    exp = (OUT / "expected.txt").read_text().replace("\r", "")
    (GEN / "expected.c").write_text('const char x2_m1_expected[] = "' + exp.replace("\n", "\\n") + '";\n')
    srcs, incs = sources()
    srcs += [GEN / "expected.c", HERE / "host" / "m1_ios_entry.c", ROOT / "host" / "ios" / "x2_app.m"]
    x2build.ios_build(OUT, srcs, incs, G["app"], G["bundle"], defines=["X2_M1_NO_MAIN"])


STAGES = {"native": native, "catalog": catalog, "lift": lift, "host": host, "ios": ios}

if __name__ == "__main__":
    sys.stdout.reconfigure(encoding="utf-8")
    sys.stderr.reconfigure(encoding="utf-8")
    ap = argparse.ArgumentParser()
    ap.add_argument("--guest", choices=GUESTS, default="a")
    ap.add_argument("stage", nargs="?", default="all", choices=[*STAGES, "all"])
    a = ap.parse_args()
    G, OUT = GUESTS[a.guest], ROOT / "build" / "m1" / a.guest
    GEN = OUT / "gen"
    for name, fn in STAGES.items():
        if a.stage in (name, "all"):
            fn()
