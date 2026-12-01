"""M2: full AOT of xxhsum (xxHash v0.8.4, static CRT /MT), with the native Windows output byte for byte as the oracle.

Usage: python tests/m2/build_m2.py [native|catalog|lift|host|ios|all]
Products go to build/m2/ (never committed; xxhsum is GPLv2 and generated code derives from it).
"""
import argparse
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))
import x2build  # noqa: E402

HERE = Path(__file__).resolve().parent
OUT = ROOT / "build" / "m2"
XX = ROOT / "build" / "upstream" / "xxhash"
EXE = OUT / "xxhsum.exe"
SRCS = ["xxhash.c", "cli/xxhsum.c", "cli/xsum_arch.c", "cli/xsum_bench.c", "cli/xsum_os_specific.c",
        "cli/xsum_output.c", "cli/xsum_sanity_check.c"]

# File sizes cover XXH32/64's 4/8/16/32-byte branches and XXH3's 0/1-3/4-8/9-16/17-128/129-240/long-input paths
SIZES = [0, 1, 3, 4, 8, 9, 16, 17, 128, 129, 240, 241, 1023, 4096, 65543, 1048589]
NAMES = [f"f{i:02d}.bin" for i in range(len(SIZES))]
CMDS = [
    ["-V"],
    ["-H0", *NAMES],
    ["-H1", *NAMES],
    ["-H2", *NAMES],
    ["-H3", *NAMES],
    ["--tag", "-H3", *NAMES[:4]],
    ["-c", "sums_h1.xxh"],
    ["missing.bin"],
]
SUMS_FROM = 2   # the checksum file for -c = the native output of command 2 (-H1)


def gen_bytes(i, n):
    """The same xorshift64 as gen_file in tests/m2/host/m2_run.c."""
    x = (0x9E3779B97F4A7C15 * (i + 1)) & 0xFFFFFFFFFFFFFFFF
    out = bytearray(n)
    for k in range(n):
        x ^= (x << 13) & 0xFFFFFFFFFFFFFFFF
        x ^= x >> 7
        x ^= (x << 17) & 0xFFFFFFFFFFFFFFFF
        out[k] = x >> 56
    return bytes(out)


def native():
    """Compile xxhsum with MSVC /MT and run every command natively on the generated test files."""
    OUT.mkdir(parents=True, exist_ok=True)
    x2build.sh(["cl", "/nologo", "/O2", "/MT", "/Zi", f"/I{XX}", *[XX / s for s in SRCS], "/Fe:xxhsum.exe",
                "/link", "/DEBUG", "/INCREMENTAL:NO", "/MAP"], cwd=OUT)
    work = OUT / "native_work"
    work.mkdir(exist_ok=True)
    for i, (name, n) in enumerate(zip(NAMES, SIZES)):
        (work / name).write_bytes(gen_bytes(i, n))
    results = []
    for k, args in enumerate(CMDS):
        if k > SUMS_FROM and args[0] == "-c":
            (work / "sums_h1.xxh").write_bytes(results[SUMS_FROM][0])
        r = subprocess.run(["xxhsum.exe", *args], executable=str(EXE), cwd=work, capture_output=True,
                           stdin=subprocess.PIPE)
        results.append((r.stdout, r.stderr, r.returncode))
        print(f"[native] #{k} exit {r.returncode}  stdout {len(r.stdout)}B  stderr {len(r.stderr)}B")
    write_spec(results)


def c_bytes(b):
    return '"' + "".join(f"\\x{x:02x}" for x in b) + '"'


def write_spec(results):
    """Write the commands, test file sizes and native output as C, shared by the test harness on the host and on the device."""
    gen = OUT / "spec"
    gen.mkdir(exist_ok=True)
    lines = ["#include <stddef.h>", "#include <stdint.h>", '#include "m2_spec.h"', ""]
    lines.append(f"const int x2_m2_nfiles = {len(SIZES)};")
    lines.append("const uint32_t x2_m2_sizes[] = {" + ", ".join(map(str, SIZES)) + "};")
    lines.append("const char *const x2_m2_names[] = {" + ", ".join(f'"{n}"' for n in NAMES) + "};")
    for k, args in enumerate(CMDS):
        lines.append(f"static const char *const argv{k}[] = {{" + ", ".join(f'"{a}"' for a in ["xxhsum.exe", *args]) + "};")
    lines.append(f"const int x2_m2_ncmds = {len(CMDS)};")
    lines.append(f"const int x2_m2_sums_from = {SUMS_FROM};")
    lines.append("const m2_cmd x2_m2_cmds[] = {")
    for k, (args, (out, err, code)) in enumerate(zip(CMDS, results)):
        lines.append(f"  {{ {len(args) + 1}, argv{k}, (const unsigned char *){c_bytes(out)}, {len(out)},"
                     f" (const unsigned char *){c_bytes(err)}, {len(err)}, {code} }},")
    lines.append("};")
    (gen / "m2_spec.c").write_text("\n".join(lines) + "\n")
    (gen / "m2_spec.h").write_text(
        "#pragma once\n#include <stddef.h>\n#include <stdint.h>\n"
        "typedef struct { int argc; const char *const *argv; const unsigned char *out; size_t out_len;\n"
        "                 const unsigned char *err; size_t err_len; int code; } m2_cmd;\n"
        "extern const int x2_m2_nfiles, x2_m2_ncmds, x2_m2_sums_from;\n"
        "extern const uint32_t x2_m2_sizes[];\nextern const char *const x2_m2_names[];\n"
        "extern const m2_cmd x2_m2_cmds[];\n")


def catalog():
    x2build.catalog(OUT, EXE, OUT / "xxhsum.pdb")


def lift():
    x2build.lift(OUT, EXE)
    print("[lift] RECOMP_TODO:", x2build.todo_report(OUT))


def sources():
    return x2build.runtime_sources(OUT / "gen", [OUT / "spec" / "m2_spec.c", HERE / "host" / "m2_run.c"])


def host():
    srcs, incs = sources()
    exe = x2build.host_build(OUT, srcs, [*incs, OUT / "spec"])
    r = subprocess.run([str(exe)], cwd=OUT, capture_output=True, text=True, errors="replace")
    sys.stdout.write(r.stdout[-6000:])
    if r.stderr.strip():
        print(r.stderr[-3000:])
    if r.returncode != 0:
        raise SystemExit(f"host failed, exit code {r.returncode}")


def ios():
    srcs, incs = sources()
    srcs += [HERE / "host" / "m2_ios_entry.c", ROOT / "host" / "ios" / "x2_app.m"]
    x2build.ios_build(OUT, srcs, [*incs, OUT / "spec"], "X2M2", "dev.x2ios.m2", defines=["X2_M2_NO_MAIN"])


STAGES = {"native": native, "catalog": catalog, "lift": lift, "host": host, "ios": ios}

if __name__ == "__main__":
    sys.stdout.reconfigure(encoding="utf-8")
    sys.stderr.reconfigure(encoding="utf-8")
    ap = argparse.ArgumentParser()
    ap.add_argument("stage", nargs="?", default="all", choices=[*STAGES, "all"])
    a = ap.parse_args()
    for name, fn in STAGES.items():
        if a.stage in (name, "all"):
            fn()
