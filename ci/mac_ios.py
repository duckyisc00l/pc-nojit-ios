"""Build an x2ios payload (lifted on Windows) into an iOS app on a GitHub macOS runner.

Usage: python ci/mac_ios.py <out dir> <sim|device> <app name> <bundle id> <test dir>
  <out dir>  holds gen/ (lifted C) and expected.txt from the Windows job
  <test dir> holds host/m1_host.c and host/m1_ios_entry.c (tests/m1 or tests/m2 style)

Uses Xcode's own clang (no WSL, no ld64.lld). The Simulator build follows X2_SIM_ARCH (arm64 or x86_64 on Intel Macs).
"""
import os
import shutil
import subprocess
import sys
import zipfile
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
ROOT = REPO / "x2ios"
sys.path.insert(0, str(ROOT / "tools"))
IOS_MIN = "17.0"

out, kind, app_name, bundle, test_dir = Path(sys.argv[1]).resolve(), sys.argv[2], sys.argv[3], sys.argv[4], Path(sys.argv[5]).resolve()
gen = out / "gen"
sdk = "iphonesimulator" if kind == "sim" else "iphoneos"
arch = os.environ.get("X2_SIM_ARCH", "arm64") if kind == "sim" else "arm64"
target = f"{arch}-apple-ios{IOS_MIN}" + ("-simulator" if kind == "sim" else "")
sysroot = subprocess.run(["xcrun", "--sdk", sdk, "--show-sdk-path"], capture_output=True, text=True, check=True).stdout.strip()
clang = subprocess.run(["xcrun", "--sdk", sdk, "-f", "clang"], capture_output=True, text=True, check=True).stdout.strip()

# expected output as a C string (same as tests/m1/build_m1.py ios())
exp = (out / "expected.txt").read_text().replace("\r", "")
(gen / "expected.c").write_text('const char x2_m1_expected[] = "' + exp.replace("\\", "\\\\").replace('"', '\\"').replace("\n", "\\n") + '";\n')

up = ROOT / "build" / "upstream" / "pcrecomp"
os_dir = ROOT / "os" / "win64"
host = ROOT / "host" / "ios"
srcs = [*sorted(gen.glob("recomp_*.c")), gen / "guest_image.c", gen / "expected.c",
        ROOT / "runtime" / "pcrecomp" / "x2_eh.c", ROOT / "runtime" / "src" / "pe64.c",
        ROOT / "runtime" / "pcrecomp" / "x2_pcrecomp.c",
        *sorted(os_dir.glob("*.c")), *sorted((ROOT / "graphics").glob("*.c")), *sorted((ROOT / "audio").glob("*.c")),
        test_dir / "host" / "m1_host.c", test_dir / "host" / "m1_ios_entry.c",
        host / "x2_app.m", host / "x2_perf_overlay.m", host / "x2_launcher.m", host / "x2_host_profile.c",
        ROOT / "graphics" / "x2_metal.m"]
extra = os.environ.get("X2_EXTRA_SRCS", "").split()
srcs += [Path(e).resolve() for e in extra]
incs = [*[Path(e).resolve() for e in os.environ.get("X2_EXTRA_INCS", "").split()], gen, up / "runtime" / "recomp64_cpu", ROOT / "runtime" / "pcrecomp", ROOT / "runtime" / "include", os_dir,
        ROOT / "graphics", ROOT / "audio", host]
defines = ["X2_M1_NO_MAIN", "X2_PORTABLE_SEG", *os.environ.get("X2_DEFINES", "").split()]

objdir = out / f"obj-{kind}"
objdir.mkdir(exist_ok=True)
base = [clang, "-target", target, "-isysroot", sysroot, "-fno-fast-math", "-fobjc-arc", "-fdeclspec",
        "-Wno-unused-label", "-Wno-unused-variable", "-Wno-deprecated-declarations", "-Wno-unused-but-set-variable",
        "-Wno-incompatible-pointer-types", "-Wno-int-conversion",
        *[f"-D{d}" for d in defines], *[f"-I{i}" for i in incs]]


def compile_one(s):
    o = objdir / (s.stem + ".o")
    opt = "-O0" if (s.parent / "recomp_funcs.h").exists() else "-O2"
    r = subprocess.run([*base, opt, "-c", str(s), "-o", str(o)], capture_output=True, text=True)
    return s, o, r


objs, failed = [], []
with ThreadPoolExecutor(os.cpu_count() or 4) as ex:
    for s, o, r in ex.map(compile_one, srcs):
        objs.append(o)
        if r.returncode != 0:
            failed.append(s)
            print(f"--- compile failed: {s.name}\n{r.stderr[-4000:]}")
if failed:
    raise SystemExit(f"{len(failed)} files failed to compile")

app = out / f"{kind}" / "Payload" / f"{app_name}.app"
shutil.rmtree(app.parents[1], ignore_errors=True)
app.mkdir(parents=True)
link = [clang, "-target", target, "-isysroot", sysroot, *map(str, objs),
        "-framework", "UIKit", "-framework", "Foundation", "-framework", "Metal", "-framework", "QuartzCore",
        "-framework", "AudioToolbox", "-framework", "AVFAudio", "-framework", "GameController",
        "-framework", "CoreGraphics", "-o", str(app / app_name)]
r = subprocess.run(link, capture_output=True, text=True)
if r.returncode != 0:
    print(r.stdout[-3000:], r.stderr[-8000:])
    raise SystemExit("link failed")

# built-in Metal shaders and the launcher settings list, as x2build.ios_build does
metal_srcs = [ROOT / "graphics" / f"x2_{n}.metal" for n in ("present", "depth_only", "clear_uav")]
airs = []
for m in metal_srcs:
    air = objdir / (m.stem + ".air")
    subprocess.run(["xcrun", "-sdk", sdk, "metal", "-std=metal3.1", f"-m{'ios-simulator' if kind == 'sim' else 'ios'}-version-min={IOS_MIN}",
                    "-fno-fast-math", "-c", str(m), "-o", str(air)], check=True)
    airs.append(str(air))
(app / "shaders").mkdir()
subprocess.run(["xcrun", "-sdk", sdk, "metallib", *airs, "-o", str(app / "shaders" / "x2_builtin.metallib")], check=True)
import shell_settings  # noqa: E402
(app / "x2").mkdir()
shell_settings.write(app / "x2" / "launcher.json", None)

plist = (host / "Info.plist.in").read_text()
for k, v in {"EXECUTABLE": app_name, "BUNDLE_ID": bundle, "NAME": app_name, "MIN_OS": IOS_MIN, "BUILD": os.environ.get("GITHUB_RUN_NUMBER", "1")}.items():
    plist = plist.replace(f"@{k}@", v)
if kind == "sim":
    plist = plist.replace("<string>iPhoneOS</string>", "<string>iPhoneSimulator</string>").replace(
        "<string>iphoneos</string>", "<string>iphonesimulator</string>")
(app / "Info.plist").write_text(plist)

if kind == "sim":
    subprocess.run(["codesign", "--force", "--sign", "-", "--timestamp=none", str(app)], check=True)
    print(f"[sim] {app}")
else:
    ipa = out / f"{app_name}.ipa"
    with zipfile.ZipFile(ipa, "w", zipfile.ZIP_DEFLATED) as z:
        for f in sorted(app.rglob("*")):
            if f.is_file():
                info = zipfile.ZipInfo(str(f.relative_to(app.parents[1])))
                info.external_attr = (0o755 if f.name == app_name else 0o644) << 16
                info.compress_type = zipfile.ZIP_DEFLATED
                z.writestr(info, f.read_bytes())
    print(f"[device] {ipa} {ipa.stat().st_size} bytes")
