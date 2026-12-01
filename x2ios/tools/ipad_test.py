"""Deploy and observe the game on the test iPad in one step.

  install (optional) -> launch -> wait -> pull the three log files -> summarize

The device may be USB or Wi-Fi; Wi-Fi sessions keep the heartbeat alive through
the helpers in tools/ipad.py.  The UDID is never printed.

Examples:
  <venv python> tools/ipad_test.py --bundle <bundle id> --out build/<game>/device_run --install <signed IPA>
  <venv python> tools/ipad_test.py --seconds 120
"""
import argparse
import asyncio
import os
import re
import sys
from pathlib import Path

import ipad

LOGS = ("/Documents/x2_stdout.txt", "/Documents/x2_stderr.txt", "/Documents/x2_log.txt")


def summarize(out: Path):
    print("== summary ==")
    stdout = (out / "x2_stdout.txt").read_text(encoding="utf-8", errors="replace") if (out / "x2_stdout.txt").exists() else ""
    stderr = (out / "x2_stderr.txt").read_text(encoding="utf-8", errors="replace") if (out / "x2_stderr.txt").exists() else ""
    applog = (out / "x2_log.txt").read_text(encoding="utf-8", errors="replace") if (out / "x2_log.txt").exists() else ""
    frames = [int(m.group(1)) for m in re.finditer(r"Present frame (\d+)", stdout + stderr + applog)]
    print(f"present frames: {max(frames) if frames else 0}")
    skipped = len(re.findall(r"x2 GPU draw skipped:", stderr))
    print(f"draw-skipped lines: {skipped}")
    seen = []
    for line in stderr.splitlines():
        if line.startswith("x2 GPU draw skipped:") or line.startswith("x2 GPU:") or line.startswith("x2 Metal:"):
            if line not in seen and len(seen) < 12:
                seen.append(line)
    for line in seen:
        print("  " + line[:240])
    for marker in ("terminate", "abort", "x2 crash", "x2_app_entry returned"):
        if marker in stdout or marker in stderr or marker in applog:
            print(f"marker: {marker}")
    print(f"logs in {out}")


async def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--udid")
    ap.add_argument("--host", help="give the iPad's IP directly over Wi-Fi")
    ap.add_argument("--bundle", required=True, help="the app's bundle id (given in the profile's build script)")
    ap.add_argument("--install", help="signed IPA path; when given, install it first")
    ap.add_argument("--seconds", type=float, default=90)
    ap.add_argument("--out", required=True, help="output directory for logs and screenshots, under build/<game>/")
    a = ap.parse_args()
    if a.host:
        os.environ["X2_IPAD_HOST"] = a.host
    out = Path(a.out)
    out.mkdir(parents=True, exist_ok=True)
    udid = await ipad.pick_udid(a.udid)
    if a.install:
        print(f"installing {a.install}")
        await ipad.install(a.install, udid)
    pid = await ipad.launch(a.bundle, udid)
    print(f"launched pid={pid}; waiting {a.seconds:.0f}s")
    await asyncio.sleep(a.seconds)
    for remote in LOGS:
        name = remote.rsplit("/", 1)[-1]
        try:
            data = await ipad.pull(a.bundle, remote, udid)
        except Exception as exc:
            print(f"{name}: pull failed ({exc.__class__.__name__})")
            continue
        (out / name).write_bytes(data)
        print(f"{name}: {len(data)} bytes")
    summarize(out)
    return 0


if __name__ == "__main__":
    sys.exit(asyncio.run(main()))
