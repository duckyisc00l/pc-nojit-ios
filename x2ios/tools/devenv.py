"""Runs commands in the local development environments, MSVC (VsDevCmd) or WSL, instead of hand-built cmd/PowerShell lines.

Usage:
  python tools/devenv.py msvc [--include DIR ...] -- <command...>
  python tools/devenv.py wsl -- <command...>          # runs as the builder user in WSL, with LLVM 22's LD_LIBRARY_PATH set
"""
import argparse
import json
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

VSDEVCMD = Path(r"C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\Common7\Tools\VsDevCmd.bat")
# pc-nojit-ios: on GitHub's Windows runners Visual Studio lives elsewhere; find it with vswhere.
if not VSDEVCMD.exists():
    _vswhere = Path(r"C:\Program Files (x86)\Microsoft Visual Studio\Installer\vswhere.exe")
    if _vswhere.exists():
        _inst = subprocess.run([str(_vswhere), "-latest", "-products", "*", "-property", "installationPath"],
                               capture_output=True, text=True).stdout.strip().splitlines()
        if _inst:
            VSDEVCMD = Path(_inst[0]) / "Common7" / "Tools" / "VsDevCmd.bat"
WSL_DISTRO = "Ubuntu-24.04"
WSL_USER = "builder"
WSL_ENV_ROOT = "/home/builder/nxnative-builder-env"
CACHE = Path(tempfile.gettempdir()) / "x2ios_msvc_env.json"


def msvc_env(refresh=False):
    """The full environment after VsDevCmd x64 setup, cached by VsDevCmd's modification time."""
    stamp = VSDEVCMD.stat().st_mtime
    if not refresh and CACHE.exists():
        cached = json.loads(CACHE.read_text(encoding="utf-8"))
        if cached.get("stamp") == stamp:
            return cached["env"]
    out = subprocess.run(
        f'"{VSDEVCMD}" -arch=x64 -host_arch=x64 -no_logo >nul 2>&1 && set',
        shell=True, capture_output=True, text=True, encoding="mbcs", errors="replace",
    ).stdout
    env = dict(line.split("=", 1) for line in out.splitlines() if "=" in line and not line.startswith("="))
    if "INCLUDE" not in env:
        raise RuntimeError("VsDevCmd did not set INCLUDE; loading the MSVC environment failed")
    CACHE.write_text(json.dumps({"stamp": stamp, "env": env}), encoding="utf-8")
    return env


def run_msvc(cmd, include=(), **kw):
    env = dict(msvc_env())
    if include:
        env["INCLUDE"] = ";".join([env["INCLUDE"], *map(str, include)])
    env.setdefault("PYTHONUTF8", "1")
    # On Windows subprocess finds programs on the parent's PATH, so cl/ml64 must be resolved on MSVC's PATH first
    exe = shutil.which(cmd[0], path=env.get("PATH") or env.get("Path"))
    return subprocess.run([exe or cmd[0], *cmd[1:]], env=env, **kw)


def run_wsl(cmd, script=None, **kw):
    """Run the argument list cmd, or a bash script, in WSL; convert path arguments to the /mnt/... form first.
    The command is written to a temporary script file and run: quoting through wsl.exe across several layers is unreliable."""
    lib = f"{WSL_ENV_ROOT}/llvm22/usr/lib/x86_64-linux-gnu:{WSL_ENV_ROOT}/llvm22/usr/lib/llvm-22/lib"
    body = script if script is not None else " ".join(_sh_quote(a) for a in cmd)
    text = f"set -e\nexport X2_ENV={WSL_ENV_ROOT}\nexport LD_LIBRARY_PATH={lib}\n{body}\n"
    fd, path = tempfile.mkstemp(suffix=".sh", prefix="x2wsl_")
    try:
        with os.fdopen(fd, "w", encoding="utf-8", newline="\n") as f:
            f.write(text)
        return subprocess.run(["wsl", "-d", WSL_DISTRO, "-u", WSL_USER, "--", "bash", win_to_wsl(path)], **kw)
    finally:
        os.unlink(path)


def win_to_wsl(path):
    p = Path(path).resolve()
    return f"/mnt/{p.drive[0].lower()}{p.as_posix()[2:]}"


def _sh_quote(s):
    return "'" + str(s).replace("'", "'\\''") + "'"


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("target", choices=["msvc", "wsl"])
    ap.add_argument("--include", action="append", default=[], help="directory to add to MSVC's INCLUDE")
    ap.add_argument("--refresh", action="store_true", help="reload the VsDevCmd environment")
    argv = sys.argv[1:] if argv is None else argv
    # argparse's REMAINDER swallows --include, so split at -- by hand
    split = argv.index("--") if "--" in argv else len(argv)
    a = ap.parse_args(argv[:split])
    cmd = argv[split + 1:]
    if not cmd:
        ap.error("missing the command to run")
    if a.target == "msvc":
        if a.refresh:
            msvc_env(refresh=True)
        return run_msvc(cmd, include=a.include).returncode
    return run_wsl(cmd).returncode


if __name__ == "__main__":
    sys.exit(main())
