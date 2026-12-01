"""Sign an IPA, install it on the test device, then confirm the device has this package installed.

  py tools/ios_install.py <ipa> --device ipad|se3 [--timeout <seconds>]

iPad goes through <sideload-toolkit>/Drag-Sign-Install.ps1, SE3 through iloader-cli (target in
build/se3/target.txt, the bundle ID after signing in build/se3/bundle.txt). The install tools often miss the completion reply for larger packages,
while the device still finishes the install after the tool stops, so the tool's result is not trusted: on timeout the whole
process tree is ended, and the installed CFBundleVersion (the build time written at build) is polled through the installation service; only a match with the IPA's version
counts as installed. See "The iPad install tool never gets the completion reply" in docs/reference/ios.md.
"""
import argparse
import hashlib
import json
import plistlib
import subprocess
import sys
import time
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DPY = "<python of the pymobiledevice3 environment>"
ILOADER = "<sideload-toolkit>/iloader-cli/iloader-cli.mjs"
DRAG_SIGN = "<sideload-toolkit>/Drag-Sign-Install.ps1"


def run_tree(argv, limit):
    """Run with a timeout that also ends grandchildren holding the pipes."""
    p = subprocess.Popen(argv, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True,
                         encoding="utf-8", errors="replace")
    try:
        out, _ = p.communicate(timeout=limit)
        return p.returncode, out
    except subprocess.TimeoutExpired:
        subprocess.run(["taskkill", "/T", "/F", "/PID", str(p.pid)], capture_output=True, timeout=30)
        p.kill()
        return "timeout", ""


def installed_version(device, bundle):
    try:
        r = subprocess.run([DPY, "-B", "-X", "utf8", str(ROOT / "tools/ipad.py"), "--device", device, "version", bundle],
                           capture_output=True, text=True, timeout=90, cwd=ROOT)
    except subprocess.TimeoutExpired:
        return None
    lines = [l for l in r.stdout.splitlines() if l and not l.startswith("device ")]
    return lines[-1].strip() if r.returncode == 0 and lines else None


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("ipa", type=Path)
    ap.add_argument("--device", choices=("ipad", "se3"), required=True)
    ap.add_argument("--timeout", type=int, default=300, help="time limit for each step of the install tool")
    ap.add_argument("--wait", type=int, default=900, help="time limit for polling the installed version afterwards")
    a = ap.parse_args()
    ipa = a.ipa.resolve()
    with zipfile.ZipFile(ipa) as z:
        name = next(n for n in z.namelist() if n.count("/") == 2 and n.endswith(".app/Info.plist"))
        info = plistlib.loads(z.read(name))
    expected = info["CFBundleVersion"]
    digest = hashlib.sha256(ipa.read_bytes()).hexdigest()
    start = time.time()
    if a.device == "ipad":
        bundle = info["CFBundleIdentifier"]
        code, _ = run_tree(["powershell.exe", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", DRAG_SIGN, str(ipa)], a.timeout)
        print(f"Drag-Sign-Install: {code}", flush=True)
    else:
        bundle = (ROOT / "build/se3/bundle.txt").read_text().strip()
        serial = (ROOT / "build/se3/target.txt").read_text().strip()
        for step in (("login",), ("device", "--udid", serial), ("install", str(ipa))):
            code, out = run_tree(["node", ILOADER, *step], a.timeout)
            lines = out.splitlines()
            try:
                result = json.loads(lines[-1]) if lines else {}
            except ValueError:
                result = {}
            ok = code == 0 and result.get("event") == "result" and result.get("ok") is True
            print(f"iloader {step[0]}: {'ok' if ok else code}", flush=True)
            if not ok and step[0] != "install":
                return 1
    found, deadline = None, time.time() + a.wait
    while time.time() < deadline:
        found = installed_version(a.device, bundle)
        if found == expected:
            break
        time.sleep(15)
    if hashlib.sha256(ipa.read_bytes()).hexdigest() != digest:
        print("IPA changed during installation")
        return 1
    ok = found == expected
    print(f"installed {found}, expected {expected}: {'match' if ok else 'MISMATCH'} ({time.time() - start:.0f}s)")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
