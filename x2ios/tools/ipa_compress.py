"""Recompress a signed IPA with deflate without changing any payload bytes.

zsign writes the IPA with stored entries, so a 704 MB archive uploads slowly
over Wi-Fi.  The code signature covers file contents, not zip metadata, so
re-zipping the same files keeps the signature valid.  Entry modes are copied
from the input; the main executable is forced to 0755.

Usage: python tools/ipa_compress.py <signed.ipa> <out.ipa>
"""
import plistlib
import sys
import zipfile
from pathlib import Path


def main():
    src, dst = Path(sys.argv[1]), Path(sys.argv[2])
    with zipfile.ZipFile(src) as zin, zipfile.ZipFile(
            dst, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=9) as zout:
        plists = [n for n in zin.namelist()
                  if n.startswith("Payload/") and n.endswith(".app/Info.plist") and n.count("/") == 2]
        if len(plists) != 1:
            raise SystemExit(f"the IPA should have exactly one Payload/*.app/Info.plist, found {len(plists)}")
        app_dir = plists[0][:-len("Info.plist")]
        executable = app_dir + plistlib.loads(zin.read(plists[0]))["CFBundleExecutable"]
        for info in zin.infolist():
            data = zin.read(info.filename)
            out = zipfile.ZipInfo(info.filename, date_time=info.date_time)
            out.compress_type = zipfile.ZIP_DEFLATED
            mode = (info.external_attr >> 16) & 0xFFFF
            if info.filename == executable:
                mode = 0o100755
            elif not mode:
                mode = 0o100644
            out.external_attr = (mode & 0xFFFF) << 16
            out.create_system = 3
            zout.writestr(out, data)
    print(f"{src.stat().st_size/1e6:.1f} MB -> {dst.stat().st_size/1e6:.1f} MB")


if __name__ == "__main__":
    main()
