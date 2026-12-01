"""Operate the test device over USB or Wi-Fi: launch apps, read files in Documents. Never prints the UDID or pairing records.

Must run with the toolkit's pymobiledevice3 environment:
  <python of the pymobiledevice3 environment> tools/ipad.py <command>

  devices                                   list device models and connection types (USB/TCP)
  wifi [on|off|status]                      turn the Wi-Fi debugging connection on/off; run wifi on once over USB first
  launch <bundle_id>                       launch (ending a running instance first), print the pid
  install <signed ipa>                      install through InstallationProxy; kept alive automatically over Wi-Fi
  pull <bundle_id> <device path> [local path]     read a file under Documents; prints to stdout by default
  run <bundle_id> <device path> [--wait <seconds>]     launch, then poll the file until a line with PASS/FAIL appears or time runs out
The local usbmuxd does not advertise Wi-Fi devices, so the wireless path connects straight to the iPad's port 62078, using the cached USB pairing record
(%USERPROFILE%\\.pymobiledevice3\\<UDID>.plist) for StartSession, with no new pairing.
DVT goes through CoreDeviceProxy's user-space RSD tunnel, needing neither administrator rights nor tunneld; over TCP this file
replaces the tunnel's lockdown provider so the tunnel also uses the same wireless pairing session.
A Wi-Fi session must keep answering com.apple.mobile.heartbeat's Marco with Polo, or services are disconnected at once.
Device discovery: USB first; without USB, scan port 62078 on X2_WIFI_NET (must be set, e.g. 192.0.2.0/24), or
give it with --host / X2_IPAD_HOST; the address found is cached in build/ipad_host.txt.
From Git Bash, prefix with MSYS_NO_PATHCONV=1, or /Documents/... is rewritten as a Windows path.
"""
import argparse
import asyncio
import contextlib
import inspect
import ipaddress
import os
import plistlib
import sys
import time
from pathlib import Path

import pymobiledevice3.remote.userspace_tunnel as userspace_tunnel
from pymobiledevice3.lockdown import create_using_tcp, create_using_usbmux
from pymobiledevice3.pair_records import get_preferred_pair_record
from pymobiledevice3.remote import tunnel_service
from pymobiledevice3.services.dvt.instruments.dvt_provider import DvtProvider
from pymobiledevice3.services.dvt.instruments.process_control import ProcessControl
from pymobiledevice3.services.heartbeat import HeartbeatService
from pymobiledevice3.services.house_arrest import HouseArrestService
from pymobiledevice3.services.installation_proxy import InstallationProxyService
from pymobiledevice3.usbmux import list_devices

ROOT = Path(__file__).resolve().parents[1]
PAIR_HOME = Path(os.environ.get("USERPROFILE", str(Path.home()))) / ".pymobiledevice3"
# The classic lockdown pairing records (HostCertificate/HostPrivateKey/EscrowBag) are kept here by Apple's
# usbmuxd; pymobiledevice3's own directory may hold only RemotePairing records,
# which can read device information, but StartService fails with NotPairedError because paired=False.
LOCKDOWN_DIR = Path(os.environ.get("ALLUSERSPROFILE", r"C:\ProgramData")) / "Apple" / "Lockdown"
HOST_CACHE = ROOT / "build" / "ipad_host.txt"
WIFI_NET = os.environ.get("X2_WIFI_NET", "")
LOCKDOWN_PORT = 62078


async def _maybe(v):
    return await v if inspect.isawaitable(v) else v


async def start_keepalive(lockdown):
    """A Wi-Fi session must keep answering heartbeat's Marco, or DVT/AFC services are disconnected at once."""
    async def run():
        try:
            await HeartbeatService(lockdown).start()
        except asyncio.CancelledError:
            raise
        except Exception:
            pass  # recv raises when the connection closes; a normal end

    task = asyncio.create_task(run())
    await asyncio.sleep(0)
    return task


async def stop_keepalive(task):
    task.cancel()
    await asyncio.gather(task, return_exceptions=True)


# ---- Wi-Fi discovery (usbmuxd does not advertise Network devices on this machine) ---------------------

def pair_record_files():
    try:
        return sorted(PAIR_HOME.glob("*.plist"))
    except FileNotFoundError:
        return []


def _classic_records(udid=None):
    """Classic lockdown records from Apple's usbmuxd store, keyed by UDID filename."""
    try:
        files = sorted(LOCKDOWN_DIR.glob("*.plist"))
    except FileNotFoundError:
        files = []
    out = []
    for f in files:
        if udid and f.stem.upper() != udid.upper():
            continue
        try:
            record = plistlib.loads(f.read_bytes())
        except Exception:
            continue
        if "HostCertificate" in record and "HostPrivateKey" in record and "HostID" in record:
            out.append((f.stem, record))
    return out


async def _load_records(udid=None):
    records = _classic_records(udid)
    if records:
        return records
    # Fallback: pymobiledevice3's cache (may only hold a RemotePairing record,
    # which can read values but cannot StartService).
    if udid:
        record = await get_preferred_pair_record(udid, PAIR_HOME)
        return [(udid, record)] if record else []
    out = []
    for f in pair_record_files():
        record = await get_preferred_pair_record(f.stem, PAIR_HOME)
        if record:
            out.append((f.stem, record))
    return out


async def _port_open(host, sem, out):
    async with sem:
        try:
            _, writer = await asyncio.wait_for(asyncio.open_connection(host, LOCKDOWN_PORT), 0.3)
            writer.close()
            out.append(host)
        except Exception:
            pass


async def scan_hosts():
    try:
        hosts = [str(ip) for ip in ipaddress.ip_network(WIFI_NET).hosts()]
    except ValueError:
        return []
    sem, out = asyncio.Semaphore(128), []
    await asyncio.gather(*(_port_open(h, sem, out) for h in hosts))
    return out


async def _identify(host, udid, record, timeout=20):
    try:
        client = await asyncio.wait_for(
            create_using_tcp(host, identifier=udid, pair_record=record, autopair=False, keep_alive=True),
            timeout)
    except Exception:
        return None
    try:
        kind = await asyncio.wait_for(client.get_value(key="ProductType"), 8)
        # Only a record whose StartSession actually succeeds can start services; a record for the wrong device can still read
        # ProductType, so paired must be checked.
        return kind if client.paired else None
    except Exception:
        return None
    finally:
        try:
            await client.close()
        except Exception:
            pass


async def find_wifi_ipad(udid=None):
    """Return (host, udid, pair_record) for the iPad reachable over TCP, or None."""
    records = await _load_records(udid)
    if not records:
        return None

    explicit = os.environ.get("X2_IPAD_HOST")
    candidate_lists = []
    if explicit:
        candidate_lists.append([explicit])
    else:
        if HOST_CACHE.exists():
            cached = HOST_CACHE.read_text(encoding="utf-8").strip()
            if cached:
                candidate_lists.append([cached])
        candidate_lists.append(await scan_hosts())

    seen = set()
    for hosts in candidate_lists:
        for host in hosts:
            if host in seen:
                continue
            seen.add(host)
            for record_udid, record in records:
                kind = await _identify(host, record_udid, record)
                if not kind:
                    continue
                print(f"device {kind} (TCP {host})", flush=True)
                if kind.startswith("iPad"):
                    HOST_CACHE.parent.mkdir(parents=True, exist_ok=True)
                    HOST_CACHE.write_text(host + "\n", encoding="utf-8")
                    return host, record_udid, record
    return None


async def _tcp_client(host, udid, record):
    return await create_using_tcp(host, identifier=udid, pair_record=record,
                                  autopair=False, keep_alive=True)


async def open_lockdown(t):
    """Open a lockdown for a resolved target, with a heartbeat on Wi-Fi paths."""
    if t["tcp"]:
        lockdown = await _tcp_client(t["tcp"], t["udid"], t["record"])
        return lockdown, await start_keepalive(lockdown)
    lockdown = await create_using_usbmux(serial=t["udid"], autopair=False)
    keep = await start_keepalive(lockdown) if await is_network(t["udid"]) else None
    return lockdown, keep


async def close_lockdown(lockdown, keep):
    if keep:
        await stop_keepalive(keep)
    await _maybe(lockdown.close())


async def target(udid=None):
    """Resolve the device: prefer USB, otherwise discover the iPad over Wi-Fi."""
    udid = udid or os.environ.get("X2_UDID")
    devs = []
    by_serial = {}
    for d in await list_devices():
        prior = by_serial.get(d.serial)
        if prior is None or (prior.connection_type != "USB" and d.connection_type == "USB"):
            by_serial[d.serial] = d
    devs = list(by_serial.values())
    if devs:
        if udid:
            return {"udid": udid, "tcp": None}
        if len(devs) == 1:
            return {"udid": devs[0].serial, "tcp": None}
        for d in devs:
            lockdown = await create_using_usbmux(serial=d.serial, autopair=False,
                                                 connection_type=d.connection_type)
            try:
                kind = (await _maybe(lockdown.get_value(key="ProductType"))) or ""
            finally:
                await _maybe(lockdown.close())
            if kind.startswith("iPad"):
                print(f"device {kind} ({d.connection_type})", flush=True)
                return {"udid": d.serial, "tcp": None}
        raise SystemExit("several devices connected and none is an iPad: choose one with --udid")
    found = await find_wifi_ipad(udid)
    if not found:
        raise SystemExit("no device (USB not connected and no iPad found over Wi-Fi; --host can give the IP)")
    host, wifi_udid, record = found
    return {"udid": wifi_udid, "tcp": host, "record": record}


async def pick_udid(udid=None):
    return (await target(udid))["udid"]


async def is_network(serial):
    """usbmux's Network entries (usually none on this machine); USB first."""
    network = False
    for d in await list_devices():
        if d.serial != serial:
            continue
        if d.connection_type == "USB":
            return False
        network = True
    return network


# ---- Commands ---------------------------------------------------------------

async def devices():
    """List models and connection paths without printing the UDID."""
    devs = await list_devices()
    if devs:
        for d in devs:
            kind, wifi = "?", "?"
            try:
                lockdown = await create_using_usbmux(serial=d.serial, autopair=False,
                                                     connection_type=d.connection_type)
                try:
                    kind = (await _maybe(lockdown.get_value(key="ProductType"))) or "?"
                    wifi = await _maybe(lockdown.get_enable_wifi_connections())
                finally:
                    await _maybe(lockdown.close())
            except Exception as exc:
                kind = f"? ({exc.__class__.__name__})"
            print(f"{kind}\t{d.connection_type}\twifi-connections={wifi}")
        return 0
    found = await find_wifi_ipad(os.environ.get("X2_UDID"))
    if found:
        host, _, _ = found
        print(f"iPad\tTCP\t{host}")
        return 0
    print("no device (USB not connected and no iPad found over Wi-Fi)")
    return 1


async def wifi(state, udid=None):
    """Query or toggle this host's Wi-Fi debugging flag (USB or TCP)."""
    t = await target(udid)
    if t["tcp"]:
        lockdown = await _tcp_client(t["tcp"], t["udid"], t["record"])
    else:
        lockdown = await create_using_usbmux(serial=t["udid"], autopair=False)
    try:
        if state == "status":
            print(f"wifi-connections={await _maybe(lockdown.get_enable_wifi_connections())}")
            return 0
        await _maybe(lockdown.set_enable_wifi_connections(state == "on"))
        print(f"wifi-connections={await _maybe(lockdown.get_enable_wifi_connections())}")
        return 0
    finally:
        await _maybe(lockdown.close())


@contextlib.asynccontextmanager
async def tcp_rsd(t):
    """RSD over CoreDeviceProxy on the direct TCP pairing session (Wi-Fi path)."""
    host, udid, record = t["tcp"], t["udid"], t["record"]
    keep_lockdown = await _tcp_client(host, udid, record)
    keep = await start_keepalive(keep_lockdown)
    provider_keeps = []
    original = userspace_tunnel._create_no_root_tunnel_provider

    async def provider(serial, autopair, remotepairing_fallback=True):
        lockdown = await _tcp_client(host, udid, record)
        try:
            proxy = await tunnel_service.CoreDeviceTunnelProxy.create(lockdown)
        except BaseException:
            await lockdown.close()
            raise
        provider_keeps.append(await start_keepalive(lockdown))
        return proxy, lockdown

    userspace_tunnel._create_no_root_tunnel_provider = provider
    try:
        async with userspace_tunnel.UserspaceRsdTunnel(serial=udid, autopair=False) as rsd:
            yield rsd
    finally:
        userspace_tunnel._create_no_root_tunnel_provider = original
        for task in provider_keeps:
            await stop_keepalive(task)
        await stop_keepalive(keep)
        await _maybe(keep_lockdown.close())


async def _launch_tcp(bundle, t):
    async with tcp_rsd(t) as rsd:
        async with DvtProvider(rsd) as dvt:
            async with ProcessControl(dvt) as pc:
                return await pc.launch(bundle, kill_existing=True)


async def _kill_with(pc, bundle):
    pid = await _maybe(pc.process_identifier_for_bundle_identifier(bundle))
    if not pid:
        return 0
    await _maybe(pc.kill(pid))
    return pid


async def kill(bundle, udid=None):
    """End the app's process (closed after observing, so the device does not keep draining power); returns 0 if not running."""
    t = await target(udid)
    if t["tcp"]:
        async with tcp_rsd(t) as rsd:
            async with DvtProvider(rsd) as dvt:
                async with ProcessControl(dvt) as pc:
                    return await _kill_with(pc, bundle)
    udid = t["udid"]
    network = await is_network(udid)
    lockdown = await create_using_usbmux(serial=udid, autopair=False) if network else None
    keep = await start_keepalive(lockdown) if lockdown else None
    try:
        async with userspace_tunnel.UserspaceRsdTunnel(serial=udid, autopair=False) as rsd:
            async with DvtProvider(rsd) as dvt:
                async with ProcessControl(dvt) as pc:
                    return await _kill_with(pc, bundle)
    finally:
        if keep:
            await stop_keepalive(keep)
        if lockdown:
            await _maybe(lockdown.close())


async def launch(bundle, udid=None):
    t = await target(udid)
    if t["tcp"]:
        return await _launch_tcp(bundle, t)
    udid = t["udid"]
    network = await is_network(udid)
    lockdown = await create_using_usbmux(serial=udid, autopair=False) if network else None
    keep = await start_keepalive(lockdown) if lockdown else None
    try:
        async with userspace_tunnel.UserspaceRsdTunnel(serial=udid, autopair=False) as rsd:
            async with DvtProvider(rsd) as dvt:
                async with ProcessControl(dvt) as pc:
                    return await pc.launch(bundle, kill_existing=True)
    finally:
        if keep:
            await stop_keepalive(keep)
        if lockdown:
            await _maybe(lockdown.close())


async def pull(bundle, path, udid=None):
    t = await target(udid)
    if t["tcp"]:
        lockdown = await _tcp_client(t["tcp"], t["udid"], t["record"])
        keep = await start_keepalive(lockdown)
        try:
            async with await HouseArrestService.create(lockdown, bundle, documents_only=True) as docs:
                return await _maybe(docs.get_file_contents(path))
        finally:
            await stop_keepalive(keep)
            await _maybe(lockdown.close())
    udid = t["udid"]
    network = await is_network(udid)
    lockdown = await create_using_usbmux(serial=udid, autopair=False)
    keep = await start_keepalive(lockdown) if network else None
    try:
        async with await HouseArrestService.create(lockdown, bundle, documents_only=True) as docs:
            return await _maybe(docs.get_file_contents(path))
    finally:
        if keep:
            await stop_keepalive(keep)
        await _maybe(lockdown.close())


async def crashes(match, out, udid=None):
    """Copy the device's crash reports whose names contain match into out."""
    from pymobiledevice3.services.crash_reports import CrashReportsManager
    t = await target(udid)
    lockdown, keep = await open_lockdown(t)
    try:
        crm = CrashReportsManager(lockdown)
        names = [n for n in await _maybe(crm.ls("/", depth=1)) if match in n]
        for n in names:
            print(n)
        Path(out).mkdir(parents=True, exist_ok=True)
        if names:
            await _maybe(crm.pull(out, "/", match=match, progress_bar=False))
        return 0
    finally:
        await close_lockdown(lockdown, keep)


async def install(ipa, udid=None):
    t = await target(udid)
    if t["tcp"]:
        lockdown = await _tcp_client(t["tcp"], t["udid"], t["record"])
        keep = await start_keepalive(lockdown)
        try:
            async with InstallationProxyService(lockdown) as proxy:
                await proxy.install_from_local(ipa)
        finally:
            await stop_keepalive(keep)
            await _maybe(lockdown.close())
    else:
        lockdown = await create_using_usbmux(serial=t["udid"], autopair=False)
        try:
            async with InstallationProxyService(lockdown) as proxy:
                await proxy.install_from_local(ipa)
        finally:
            await _maybe(lockdown.close())
    print("installed")
    return 0


async def screenshot(path, udid=None):
    from pymobiledevice3.services.dvt.instruments.screenshot import Screenshot
    t = await target(udid)
    if t["tcp"]:
        async with tcp_rsd(t) as rsd:
            async with DvtProvider(rsd) as dvt:
                async with Screenshot(dvt) as shot:
                    data = await shot.get_screenshot()
    else:
        async with userspace_tunnel.UserspaceRsdTunnel(serial=t["udid"], autopair=False) as rsd:
            async with DvtProvider(rsd) as dvt:
                async with Screenshot(dvt) as shot:
                    data = await shot.get_screenshot()
    Path(path).write_bytes(data)
    print(f"screenshot {len(data)} bytes -> {path}")
    return 0


async def run(bundle, path, wait, udid=None):
    udid = await pick_udid(udid)
    pid = await launch(bundle, udid)
    print(f"launched pid={pid}", flush=True)
    deadline, text = time.monotonic() + wait, b""
    while time.monotonic() < deadline:
        await asyncio.sleep(2)
        try:
            text = await pull(bundle, path, udid)
        except Exception:  # the file has not been written yet
            continue
        if b" PASS" in text or b" FAIL" in text or b"x2_app_entry returned" in text:
            break
    sys.stdout.write(text.decode("utf-8", "replace"))
    return 0 if b" PASS" in text else 1


def main():
    sys.stdout.reconfigure(encoding="utf-8")
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--udid", help="choose when several devices are connected; by default the only device, or the one that is an iPad")
    ap.add_argument("--host", help="give the iPad's IP directly over Wi-Fi (no scan)")
    sub = ap.add_subparsers(dest="cmd", required=True)
    sub.add_parser("devices")
    p = sub.add_parser("wifi"); p.add_argument("state", nargs="?", choices=("on", "off", "status"), default="status")
    p = sub.add_parser("launch"); p.add_argument("bundle")
    p = sub.add_parser("kill"); p.add_argument("bundle")
    p = sub.add_parser("install"); p.add_argument("ipa")
    p = sub.add_parser("pull"); p.add_argument("bundle"); p.add_argument("path"); p.add_argument("out", nargs="?")
    p = sub.add_parser("run"); p.add_argument("bundle"); p.add_argument("path"); p.add_argument("--wait", type=float, default=30)
    p = sub.add_parser("screenshot"); p.add_argument("out")
    p = sub.add_parser("crashes", help="pull crash reports whose name contains MATCH into OUT")
    p.add_argument("match"); p.add_argument("out")
    a = ap.parse_args()
    if a.host:
        os.environ["X2_IPAD_HOST"] = a.host
    if a.cmd == "devices":
        return asyncio.run(devices())
    if a.cmd == "wifi":
        return asyncio.run(wifi(a.state, a.udid))
    if a.cmd == "install":
        return asyncio.run(install(a.ipa, a.udid))
    if a.cmd == "launch":
        print(f"pid={asyncio.run(launch(a.bundle, a.udid))}")
        return 0
    if a.cmd == "kill":
        pid = asyncio.run(kill(a.bundle, a.udid))
        print(f"killed pid={pid}" if pid else "not running")
        return 0
    if a.cmd == "screenshot":
        return asyncio.run(screenshot(a.out, a.udid))
    if a.cmd == "crashes":
        return asyncio.run(crashes(a.match, a.out, a.udid))
    if a.cmd == "pull":
        data = asyncio.run(pull(a.bundle, a.path, a.udid))
        if a.out:
            open(a.out, "wb").write(data)
        else:
            sys.stdout.write(data.decode("utf-8", "replace"))
        return 0
    return asyncio.run(run(a.bundle, a.path, a.wait, a.udid))


if __name__ == "__main__":
    sys.exit(main())
