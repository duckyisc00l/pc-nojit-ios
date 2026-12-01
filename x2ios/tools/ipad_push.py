"""Push local files/directories into the Documents of an installed app.

Run with the toolkit's pymobiledevice3 environment:

  <python of the pymobiledevice3 environment> \
      tools/ipad_push.py --bundle <the profile's bundle id> --dest assets \
      <files from the game's install directory> ...

USB and Wi-Fi both work; without --udid the environment variable X2_UDID is used, otherwise the only device / the iPad among them.
Directories are copied recursively; files already on the device with the same size are skipped, so an interrupted push can resume.
"""
import argparse
import asyncio
import os
import posixpath
import sys

from pymobiledevice3.services.house_arrest import HouseArrestService

from ipad import close_lockdown, open_lockdown, target


async def ensure_dir(afc, path):
    if not path:
        return
    try:
        if await afc.isdir(path):
            return
    except Exception:
        pass
    try:
        await afc.makedirs(path)
    except Exception:
        if not await afc.isdir(path):
            raise


async def push_one(afc, src, dst, force=False):
    if os.path.isdir(src):
        await ensure_dir(afc, dst)
        for name in sorted(os.listdir(src)):
            await push_one(afc, os.path.join(src, name), posixpath.join(dst, name), force)
        return
    size = os.path.getsize(src)
    await ensure_dir(afc, posixpath.dirname(dst))
    if force:
        await afc.rm_single(dst, force=True)
    else:
        try:
            st = await afc.stat(dst)
            if int(st.get("st_size", -1)) == size:
                print(f"skip {dst}", flush=True)
                return
        except Exception:
            pass
    print(f"push {dst} {size / 1e6:.1f} MB", flush=True)
    await afc.push(src, dst, progress_bar=False)
    st = await afc.stat(dst)
    if int(st.get("st_size", -1)) != size:
        raise RuntimeError(f"size mismatch after push: {dst} {st.get('st_size')} != {size}")


async def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--udid", help="defaults to the environment variable X2_UDID or automatic choice")
    ap.add_argument("--bundle", required=True, help="the app's bundle id (given in the profile's build script)")
    ap.add_argument("--dest", required=True, help="target subdirectory under Documents, such as assets or work")
    ap.add_argument("--force", action="store_true", help="overwrite existing files (otherwise skipped when the size matches)")
    ap.add_argument("paths", nargs="+")
    a = ap.parse_args()
    t = await target(a.udid or os.environ.get("X2_UDID"))
    lockdown, keep = await open_lockdown(t)
    try:
        async with await HouseArrestService.create(lockdown, a.bundle, documents_only=True) as afc:
            await ensure_dir(afc, a.dest)
            for path in a.paths:
                await push_one(afc, path, posixpath.join(a.dest, os.path.basename(path)), a.force)
    finally:
        await close_lockdown(lockdown, keep)
    return 0


if __name__ == "__main__":
    try:
        sys.exit(asyncio.run(main()))
    except KeyboardInterrupt:
        sys.exit(130)
