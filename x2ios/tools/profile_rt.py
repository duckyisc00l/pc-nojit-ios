"""Build LLVM's profile runtime (compiler-rt/lib/profile) for iOS arm64.

The pinned llvm22 toolchain ships clang and llvm-profdata but no
libclang_rt.profile_ios.a, which an instrumented (-fprofile-generate) build
needs to count and write .profraw.  The sources come from llvm-project at the
tag matching the compiler (sparse checkout of compiler-rt/lib/profile and
compiler-rt/include/profile, Apache-2.0 WITH LLVM-exception); the library is
linked only into instrumented test builds, never into a shipped app.

    py tools/profile_rt.py            # -> build/toolchain/libclang_rt.profile_ios.a
"""
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import devenv  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
SRC = "/home/builder/build/llvm-profile-src/compiler-rt"   # sparse checkout, tag llvmorg-22.1.8
OUT = ROOT / "build" / "toolchain" / "libclang_rt.profile_ios.a"
SOURCES = ["InstrProfiling.c", "InstrProfilingInternal.c", "InstrProfilingValue.c", "InstrProfilingBuffer.c",
           "InstrProfilingFile.c", "InstrProfilingMerge.c", "InstrProfilingMergeFile.c",
           "InstrProfilingNameVar.c", "InstrProfilingVersionVar.c", "InstrProfilingWriter.c",
           "InstrProfilingPlatformDarwin.c", "InstrProfilingUtil.c", "InstrProfilingRuntime.cpp"]


def main():
    OUT.parent.mkdir(parents=True, exist_ok=True)
    out = devenv.win_to_wsl(OUT)
    cc = ("$X2_ENV/llvm22/usr/lib/llvm-22/bin/clang -target arm64-apple-ios17.0 -mcpu=apple-a15 "
          "-isysroot $X2_ENV/sdks/source/iPhoneOS26.0.sdk -O2 -fPIC -fno-profile-instr-generate "
          "-DCOMPILER_RT_HAS_ATOMICS=1 -DCOMPILER_RT_HAS_FCNTL_LCK=1 -DCOMPILER_RT_HAS_FLOCK=1 "
          f"-DCOMPILER_RT_HAS_UNAME=1 -I{SRC}/include -I{SRC}/lib/profile")
    lines = ["set -e", "tmp=$(mktemp -d)"]
    for s in SOURCES:
        extra = " -x c++ -std=c++17 -nostdinc++ -fno-exceptions -fno-rtti" if s.endswith(".cpp") else ""
        lines.append(f"{cc}{extra} -c {SRC}/lib/profile/{s} -o $tmp/{Path(s).stem}.o")
    lines.append(f"rm -f '{out}'; $X2_ENV/llvm22/usr/lib/llvm-22/bin/llvm-ar rcs '{out}' $tmp/*.o; rm -rf $tmp")
    r = devenv.run_wsl(None, script="\n".join(lines), capture_output=True, text=True, errors="replace")
    if r.returncode != 0:
        print(r.stdout[-3000:], "\n".join(l for l in r.stderr.splitlines() if "localhost" not in l)[-4000:])
        return 1
    print(f"[profile_rt] {OUT} {OUT.stat().st_size} bytes")
    return 0


if __name__ == "__main__":
    sys.exit(main())
