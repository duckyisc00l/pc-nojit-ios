"""Offscreen D3D11 triangle: native WARP oracle -> lift -> iPad Metal.

Usage: python tests/abi/d3d11_triangle/build.py [native|catalog|lift|ios|all]
Artifacts in build/abi/d3d11_triangle.
"""
import hashlib
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / "tools"))
import devenv  # noqa: E402
import x2build  # noqa: E402

HERE = Path(__file__).resolve().parent
OUT = ROOT / "build" / "abi" / "d3d11_triangle"
EXE = OUT / "d3d11_guest.exe"
FXC = Path(r"C:/Program Files (x86)/Windows Kits/10/bin/10.0.26100.0/x64/fxc.exe")

MSL_VS = """#include <metal_stdlib>
using namespace metal;
vertex float4 main0(uint vid [[vertex_id]])
{
    float2 p = vid == 0 ? float2(-1.0f, -1.0f)
             : vid == 1 ? float2( 3.0f, -1.0f)
                        : float2(-1.0f,  3.0f);
    return float4(p, 0.0f, 1.0f);
}
"""

MSL_PS = """#include <metal_stdlib>
using namespace metal;
fragment float4 main0()
{
    return float4(1.0f, 0.0f, 0.0f, 1.0f);
}
"""


def sh(cmd, cwd=OUT):
    print("+", " ".join(str(c) for c in cmd))
    r = devenv.run_msvc([str(c) for c in cmd], cwd=cwd, capture_output=True, text=True, errors="replace")
    if r.returncode != 0:
        sys.stdout.write(r.stdout[-4000:] + r.stderr[-4000:])
        raise SystemExit(f"failed: {cmd[0]} exit {r.returncode}")
    return r.stdout


def shaders():
    OUT.mkdir(parents=True, exist_ok=True)
    hlsl = HERE / "shader.hlsl"
    for stage, entry, out in (("vs_5_0", "VSMain", "vs.dxbc"), ("ps_5_0", "PSMain", "ps.dxbc")):
        r = subprocess.run([str(FXC), "/nologo", "/T", stage, "/E", entry, "/Fo", str(OUT / out), str(hlsl)],
                           capture_output=True, text=True, errors="replace")
        if r.returncode != 0:
            sys.stdout.write(r.stdout + r.stderr)
            raise SystemExit("fxc failed")
    vs = (OUT / "vs.dxbc").read_bytes()
    ps = (OUT / "ps.dxbc").read_bytes()
    def arr(name, data):
        return (f"static const unsigned char {name}[] = {{" + ",".join(str(b) for b in data) + "};\n"
                f"static const unsigned int {name}_len = {len(data)};\n")
    (OUT / "shader_dxbc.h").write_text(arr("vs_dxbc", vs) + arr("ps_dxbc", ps), encoding="utf-8")
    return vs, ps


def native():
    shaders()
    sh(["cl", "/nologo", "/utf-8", "/O2", "/MT", "/Zi", f"/I{OUT}", HERE / "guest.c",
        f"/Fe:{EXE}", f"/Fo:{OUT / 'guest.obj'}",
        "/link", "/DEBUG", "/INCREMENTAL:NO", "d3d11.lib", "dxgi.lib"])
    r = subprocess.run([str(EXE)], cwd=OUT, capture_output=True, text=True, errors="replace")
    (OUT / "expected.txt").write_text(r.stdout, encoding="utf-8")
    sys.stdout.write(r.stdout)
    if r.stderr.strip():
        sys.stderr.write(r.stderr[-2000:])
    if r.returncode != 0:
        raise SystemExit(f"native guest failed: {r.returncode:#x}")


def catalog():
    x2build.catalog(OUT, EXE, OUT / "d3d11_guest.pdb")


def lift():
    x2build.lift(OUT, EXE, split=400)
    print("[lift] RECOMP_TODO:", x2build.todo_report(OUT, top=20))


def ios():
    vs, ps = (OUT / "vs.dxbc").read_bytes(), (OUT / "ps.dxbc").read_bytes()
    resources = []
    for data, stage, msl in ((vs, "vs", MSL_VS), (ps, "ps", MSL_PS)):
        key = hashlib.sha256(data).hexdigest()
        d = OUT / "resources" / "shaders"
        d.mkdir(parents=True, exist_ok=True)
        (d / (key + ".metal")).write_text(msl, encoding="utf-8")
        interface = {"interface": {"abi_version": 2, "stage": stage, "inputs": [], "outputs": [],
                                   "bindings": [], "buffer_count": 0}}
        (d / (key + ".json")).write_text(__import__("json").dumps(interface), encoding="utf-8")
        resources += [(d / (key + ".metal"), "shaders/" + key + ".metal"),
                      (d / (key + ".json"), "shaders/" + key + ".json")]
    exp = (OUT / "expected.txt").read_text(encoding="utf-8").replace("\r", "")
    (OUT / "expected.c").write_text('const char x2_d3d11_expected[] = "' + exp.replace("\n", "\\n") + '";\n',
                                    encoding="utf-8")
    gen = OUT / "gen"
    srcs = [*sorted(gen.glob("recomp_*.c")), gen / "guest_image.c",
            ROOT / "runtime/pcrecomp/x2_eh.c", ROOT / "runtime/src/pe64.c",
            ROOT / "runtime/pcrecomp/x2_pcrecomp.c",
            *sorted((ROOT / "os/win64").glob("*.c")), *sorted((ROOT / "graphics").glob("*.c")),
            *sorted((ROOT / "audio").glob("*.c")),
            HERE / "host.c", HERE / "ios_entry.c", OUT / "expected.c",
            ROOT / "host/ios/x2_app.m"]
    incs = [gen, x2build.RT, ROOT / "runtime/pcrecomp", ROOT / "runtime/include",
            ROOT / "os/win64", ROOT / "graphics", ROOT / "audio"]
    x2build.ios_build(OUT, srcs, incs, "X2D3D11", "dev.x2ios.d3d11",
                      defines=["X2_D3D11_NO_MAIN"], resources=resources)


STAGES = {"native": native, "catalog": catalog, "lift": lift, "ios": ios}

if __name__ == "__main__":
    sys.stdout.reconfigure(encoding="utf-8")
    stage = sys.argv[1] if len(sys.argv) > 1 else "all"
    for name, fn in STAGES.items():
        if stage in (name, "all"):
            fn()
