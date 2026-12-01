"""Link the generic console host with M2's lifted xxhsum and compare bytes with the native output.

Prerequisite: python tests/m2/build_m2.py host (needs the existing generated code and test data in build/m2).
"""
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))
import x2build

m2 = ROOT / "build/m2"
sources, incs = x2build.runtime_sources(m2 / "gen", [])
with tempfile.TemporaryDirectory(prefix="x2ios_console_") as scratch:
    out = Path(scratch)
    x2build.sh(["cl", "/nologo", "/utf-8", "/O2", "/std:c11", "/DX2_PORTABLE_SEG", "/c",
                *[f"/I{p}" for p in incs], ROOT / "host/console/x2_run.c", "/Fo:" + str(out) + "\\"], cwd=out)
    objects = [m2 / "obj" / (p.stem + ".obj") for p in sources]
    if not all(p.exists() for p in objects):
        raise SystemExit("run the M2 host build first")
    x2build.sh(["cl", "/nologo", *objects, out / "x2_run.obj", "/Fe:host.exe", "/link", "/STACK:16777216"], cwd=out)
    args = ["-H1", *[f"f{i:02d}.bin" for i in range(16)]]
    work = m2 / "native_work"
    native = subprocess.run(["xxhsum.exe", *args], executable=str(m2 / "xxhsum.exe"),
                            cwd=work, capture_output=True, stdin=subprocess.PIPE, timeout=30)
    lifted = subprocess.run([str(out / "host.exe"), str(work), "C:\\x2\\work\\xxhsum.exe", *args],
                            cwd=out, capture_output=True, stdin=subprocess.PIPE, timeout=30)
    ok = native.returncode == lifted.returncode == 0 and native.stdout == lifted.stdout
    print(f"{'PASS' if ok else 'FAIL'} console stdout: native {len(native.stdout)}B, AOT {len(lifted.stdout)}B; "
          f"exit {native.returncode}/{lifted.returncode}")
    if not ok:
        print(repr(native.stdout[:120]))
        print(repr(lifted.stdout[:120]))
        print(lifted.stderr.decode("utf-8", errors="replace"))
    sys.exit(0 if ok else 1)
