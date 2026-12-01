"""One unattended benchmark run on the test iPad.

  [install + confirm CFBundleVersion] -> kill -> write Documents/x2_env.txt ->
  launch -> screenshots on schedule -> pull logs and x2_perf.csv -> kill ->
  summarize the last frames window

The game-specific part (environment lines, the input script that walks from
launch into a level, timings) lives in a profile JSON given with --config:

    {
      "bundle": "dev.example.app",
      "seconds": 360,              # total observation time after launch
      "window": 30,                # seconds of frame samples summarized at the end
      "shots": [120, 300, 350],    # screenshot times (seconds after launch)
      "env": ["X2_PERF_CAPTURE=1"],
      "script": ["5 pad start 0.2"],
      "repeat": [{"start": 60, "stop": 250, "every": 3, "step": "pad a 0.15"}]
    }

`script` entries are X2_INPUT_SCRIPT steps; `repeat` expands to one step every
`every` seconds in [start, stop).  Keys starting with "_" are comments.

Command-line --env lines are appended after the config's (later lines win only
where the app reads them in order; keep keys unique).

Example:
  <venv python> tools/ipad_bench.py --config profiles/<game>/bench.json --out build/<game>/bench/<name> \
      --install build/<game>/<signed IPA>
"""
import argparse
import asyncio
import csv
import os
import plistlib
import re
import statistics
import sys
import time
import json
import zipfile
from pathlib import Path

import ipad
from pymobiledevice3.services.house_arrest import HouseArrestService
from pymobiledevice3.services.installation_proxy import InstallationProxyService

LOGS = ("/Documents/x2_stdout.txt", "/Documents/x2_stderr.txt", "/Documents/x2_log.txt",
        "/Documents/x2_perf.csv")


def ipa_version(ipa):
    with zipfile.ZipFile(ipa) as z:
        name = next(n for n in z.namelist() if re.match(r"Payload/[^/]+\.app/Info\.plist$", n))
        return plistlib.loads(z.read(name)).get("CFBundleVersion")


async def installed_version(bundle):
    t = await ipad.target()
    lockdown, keep = await ipad.open_lockdown(t)
    try:
        async with InstallationProxyService(lockdown) as proxy:
            apps = await proxy.get_apps(bundle_identifiers=[bundle])
        return (apps.get(bundle) or {}).get("CFBundleVersion")
    finally:
        await ipad.close_lockdown(lockdown, keep)


async def install(ipa, bundle, timeout):
    want = ipa_version(ipa)
    print(f"installing {Path(ipa).name} (CFBundleVersion {want})", flush=True)
    try:
        await asyncio.wait_for(ipad.install(ipa), timeout)
    except Exception as exc:  # the install service often never answers; check the version instead
        print(f"install returned {exc.__class__.__name__}; checking version", flush=True)
    deadline = time.monotonic() + 300
    while time.monotonic() < deadline:
        try:
            have = await installed_version(bundle)
        except Exception:
            have = None
        if have == want:
            print(f"installed version {have}", flush=True)
            return
        await asyncio.sleep(10)
    raise SystemExit(f"install not confirmed: device has {have}, wanted {want}")


async def write_docs(bundle, remote, data):
    t = await ipad.target()
    lockdown, keep = await ipad.open_lockdown(t)
    try:
        async with await HouseArrestService.create(lockdown, bundle, documents_only=True) as afc:
            await afc.set_file_contents(remote, data)
    finally:
        await ipad.close_lockdown(lockdown, keep)


def build_script(cfg):
    steps = list(cfg.get("script", []))
    for r in cfg.get("repeat", []):
        t = float(r["start"])
        while t < float(r["stop"]):
            steps.append(f"{t:g} {r['step']}")
            t += float(r["every"])
    return "; ".join(steps)


def pct(values, p):
    s = sorted(values)
    return s[min(len(s) - 1, int(round(p / 100 * (len(s) - 1))))] if s else 0.0


def summarize(out, window):
    lines = []
    text = ""
    for name in ("x2_stderr.txt", "x2_stdout.txt", "x2_log.txt"):
        p = out / name
        if p.exists():
            text += p.read_text(encoding="utf-8", errors="replace")
    m = re.search(r"device ok.*?\(t=([\d.]+)s\)", text)
    if m:
        lines.append(f"device ok at t={m.group(1)}s")
    frames = [(int(a), float(b)) for a, b in re.findall(r"Present frame (\d+).*?\(t=([\d.]+)s\)", text)]
    if frames:
        lines.append(f"last present line: frame {frames[-1][0]} at t={frames[-1][1]}s")
    for marker in ("x2 crash", "abort", "terminate", "x2_app_entry returned", "Assertion", "failed assertion"):
        if marker in text:
            lines.append(f"marker: {marker}")
    perf = out / "x2_perf.csv"
    if perf.exists():
        with perf.open(newline="") as f:
            rows = list(csv.DictReader(f))
        if rows:
            end = int(rows[-1]["present_ns"])
            win = [r for r in rows if end - int(r["present_ns"]) <= window * 1e9]
            ms = [float(r["frame_ms"]) for r in win]
            span = (end - int(win[0]["present_ns"])) / 1e9 if len(win) > 1 else 0

            def avg(k):
                return statistics.fmean(float(r[k]) for r in win)
            lines.append(f"frames total {len(rows)}; window {len(win)} frames over {span:.1f}s")
            if span:
                lines.append(f"  fps {(len(win) - 1) / span:.2f}  p50 {pct(ms, 50):.1f} ms  p95 {pct(ms, 95):.1f} ms")
            for k in ("draws", "skipped", "replay_ms", "upload_ms", "gpu_ms", "cpu_cores"):
                if k in win[0]:
                    lines.append(f"  {k} {avg(k):.2f}")
            waits = [k for k in win[0] if k.endswith("_wait_ms")]
            lines.append("  waits " + " ".join(f"{k[:-8]}={avg(k):.2f}" for k in waits))
    report = "\n".join(lines)
    (out / "summary.txt").write_text(report + "\n", encoding="utf-8")
    print("== summary ==\n" + report)


async def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--config", required=True, help="the bench JSON in the profile")
    ap.add_argument("--out", required=True, help="output directory, under build/<game>/")
    ap.add_argument("--install", help="signed IPA; when given, install it first and confirm by CFBundleVersion")
    ap.add_argument("--install-timeout", type=float, default=600)
    ap.add_argument("--env", action="append", default=[], help="an extra KEY=VALUE")
    ap.add_argument("--pull", action="append", default=[], help="an extra device file to fetch at the end (such as /Documents/x2_peek.bin)")
    ap.add_argument("--seconds", type=float, help="override the observation time in the configuration")
    ap.add_argument("--keep-running", action="store_true")
    ap.add_argument("--host", help="give the iPad's IP directly over Wi-Fi")
    a = ap.parse_args()
    if a.host:
        os.environ["X2_IPAD_HOST"] = a.host
    cfg = json.loads(Path(a.config).read_text(encoding="utf-8"))
    bundle = cfg["bundle"]
    seconds = a.seconds or float(cfg.get("seconds", 300))
    out = Path(a.out)
    out.mkdir(parents=True, exist_ok=True)

    if a.install:
        await install(a.install, bundle, a.install_timeout)
    await ipad.kill(bundle)
    env = list(cfg.get("env", [])) + a.env
    script = build_script(cfg)
    if script:
        env.append("X2_INPUT_SCRIPT=" + script)
    await write_docs(bundle, "/Documents/x2_env.txt", ("\n".join(env) + "\n").encode())
    (out / "x2_env.txt").write_text("\n".join(env) + "\n", encoding="utf-8")

    pid = await ipad.launch(bundle)
    t0 = time.monotonic()
    print(f"launched pid={pid}; observing {seconds:.0f}s", flush=True)
    for at in sorted(float(s) for s in cfg.get("shots", [])):
        if at >= seconds:
            break
        await asyncio.sleep(max(0.0, at - (time.monotonic() - t0)))
        try:
            await ipad.screenshot(str(out / f"shot_{int(at)}.png"))
        except Exception as exc:
            print(f"screenshot at {at:g}s failed ({exc.__class__.__name__})", flush=True)
    await asyncio.sleep(max(0.0, seconds - (time.monotonic() - t0)))

    # The host sampling profile (X2_HOST_PROFILE=1) only when this run wrote it.
    logs = LOGS + (("/Documents/x2_host_profile.txt",) if "X2_HOST_PROFILE=1" in env else ())
    logs += tuple(a.pull)
    for remote in logs:
        name = remote.rsplit("/", 1)[-1]
        try:
            data = await ipad.pull(bundle, remote)
        except Exception as exc:
            print(f"{name}: pull failed ({exc.__class__.__name__})")
            continue
        (out / name).write_bytes(data)
        print(f"{name}: {len(data)} bytes")
    if not a.keep_running:
        pid = await ipad.kill(bundle)
        print("app killed" if pid else "app was not running (exited or crashed)")
        # A later launch from the home screen reads the same file: leave no
        # input script or profiler behind for someone playing by hand.
        try:
            await write_docs(bundle, "/Documents/x2_env.txt", b"")
            print("x2_env.txt cleared")
        except Exception as exc:
            print(f"x2_env.txt not cleared ({exc.__class__.__name__}); clear it before playing by hand")
    summarize(out, float(cfg.get("window", 30)))
    return 0


if __name__ == "__main__":
    sys.stdout.reconfigure(encoding="utf-8")
    sys.exit(asyncio.run(main()))
