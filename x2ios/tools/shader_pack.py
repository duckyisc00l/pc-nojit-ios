"""Offline shader pack stages for X2IOS.

The build-time pipeline is DXBC -> SPIR-V (vkd3d-shader, in WSL) -> padded
SPIR-V (tools/spirv_pad_io.py; Metal needs identical vec4 stage I/O) -> MSL
(SPIRV-Cross with native texture buffers, in WSL) -> .metallib (Apple Metal
Developer Tools for Windows) plus an ABI 2 interface JSON per shader.

This tool covers the Windows-side stages that do not need a device:

  pad    widen stage I/O in every .spv under --dir, writing <hash>.spv
  msl    run SPIRV-Cross over the padded modules, writing <hash>.metal
  check  syntax-check every .metal with metal.exe
  air    compile every .metal to .air
  lib    link each .air into <hash>.metallib

Paths are relative to the project root.  WSL is used only for SPIRV-Cross;
override --spirv-cross if it lives elsewhere.
"""
import argparse
import concurrent.futures
import hashlib
import json
import struct
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
import spirv_pad_io  # noqa: E402

WSL_DISTRO = "Ubuntu-24.04"
WSL_USER = "builder"
SPIRV_CROSS = "/home/builder/x2_msl"
METAL = Path(r"C:/Program Files/Metal Developer Tools/bin/metal.exe")
METALLIB = Path(r"C:/Program Files/Metal Developer Tools/bin/metallib.exe")


def wsl_path(path):
    p = Path(path).resolve()
    drive = p.drive.rstrip(":").lower()
    return "/mnt/" + drive + "/" + str(p.relative_to(p.anchor)).replace("\\", "/")


def sh(cmd, **kw):
    return subprocess.run(cmd, capture_output=True, text=True, errors="replace", **kw)


def cmd_spv(args):
    src, out = Path(args.dump).resolve(), Path(args.out).resolve()
    out.mkdir(parents=True, exist_ok=True)
    helper = out / "spv_one.sh"
    helper.write_text(
        "#!/bin/bash\n"
        f"vkd={args.vkd3d}\n"
        f'od={wsl_path(out)}\n'
        'f="$1"; h=$(basename "$f" .dxbc); o="$od/$h.spv"; e="$od/$h.spverr"\n'
        '[ -s "$o" ] && exit 0\n'
        '"$vkd" -x dxbc-tpf -b spirv-binary -o "$o" "$f" 2>"$e" || '
        '{ rm -f "$o"; echo "FAIL $h"; exit 0; }\n'
        'rm -f "$e"\n',
        encoding="utf-8", newline="\n")
    helper.chmod(0o755)
    script = out / "spv_all.sh"
    script.write_text(
        "#!/bin/bash\n"
        f'find {wsl_path(src)} -maxdepth 1 -name "*.dxbc" -print0 | '
        f'xargs -0 -P {args.jobs} -n 1 bash {wsl_path(helper)}\n'
        'echo SPV_DONE\n',
        encoding="utf-8", newline="\n")
    r = subprocess.run(["wsl", "-d", WSL_DISTRO, "-u", WSL_USER, "--",
                        "bash", wsl_path(script)], capture_output=True, text=True, errors="replace")
    fails = r.stdout.count("FAIL ")
    print(f"spir-v: {len(list(out.glob('*.spv')))} modules, {fails} failures")
    return 0 if r.returncode == 0 else 1


def cmd_pad(args):
    src, out = Path(args.dir), Path(args.out)
    out.mkdir(parents=True, exist_ok=True)
    files = sorted(src.glob("*.spv"))
    print(f"padding {len(files)} SPIR-V modules -> {out}", flush=True)
    issues = []

    def one(path):
        data = path.read_bytes()
        if len(data) < 20 or struct.unpack_from("<I", data, 0)[0] != 0x07230203:
            return path.stem, [("not-spirv", "")]
        header = list(struct.unpack_from("<5I", data, 0))
        words = list(struct.unpack("<%dI" % (len(data) // 4), data))
        mod = spirv_pad_io.Module(words)
        padder = spirv_pad_io.Padder(mod)
        problems = padder.run()
        (out / (path.stem + ".spv")).write_bytes(
            struct.pack("<%dI" % len(padder.final_words(header)), *padder.final_words(header)))
        return path.stem, problems

    done = 0
    with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as ex:
        for stem, problems in ex.map(one, files):
            done += 1
            if problems:
                issues.append((stem, problems))
            if done % 1000 == 0:
                print(f"  {done}/{len(files)} issues={len(issues)}", flush=True)
    report = out / "pad_issues.txt"
    report.write_text("\n".join(f"{s}\t{','.join(f'{k}:{n}' for k, n in p)}" for s, p in issues),
                      encoding="utf-8")
    print(f"done: {len(files)} padded, {len(issues)} reported -> {report}")
    return 0


def dxbc_chunks(d):
    if len(d) < 32 or d[:4] != b"DXBC":
        return None
    count = struct.unpack_from("<I", d, 28)[0]
    if count == 0 or count > 64 or 32 + count * 4 > len(d):
        return None
    out = {}
    for off in struct.unpack_from("<%dI" % count, d, 32):
        if off + 8 > len(d):
            continue
        tag = d[off:off + 4]
        size = struct.unpack_from("<I", d, off + 4)[0]
        if off + 8 + size > len(d):
            continue
        out.setdefault(tag, d[off + 8:off + 8 + size])
    return out


def dxbc_stage(chunks):
    payload = chunks.get(b"SHDR") or chunks.get(b"SHEX")
    if not payload or len(payload) < 4:
        return None
    return struct.unpack_from("<I", payload, 0)[0] >> 16


def dxbc_cb_decls(chunks):
    """{slot: bytes}, from dcl_constantbuffer cbN[size] in the shader bytecode (the size counts 16-byte vectors).

    Shaders whose reflection chunk (RDEF) was stripped have no constant buffer names or sizes, but the declarations remain. Only the SM4/5.0
    two-dimensional operand form (two 32-bit immediate indices) is recognized.
    """
    payload = chunks.get(b"SHDR") or chunks.get(b"SHEX")
    out = {}
    if not payload or len(payload) < 8:
        return out
    total = min(struct.unpack_from("<I", payload, 4)[0] * 4, len(payload))
    at = 8
    while at + 4 <= total:
        token = struct.unpack_from("<I", payload, at)[0]
        opcode = token & 0x7FF
        if opcode == 0x35:                      # customdata: the length is in the next token
            if at + 8 > total:
                break
            length = struct.unpack_from("<I", payload, at + 4)[0]
        else:
            length = (token >> 24) & 0x7F
        if length == 0:
            break
        if opcode == 0x59 and length == 4 and at + 16 <= total:
            operand, slot, vectors = struct.unpack_from("<3I", payload, at + 4)
            # operand type 8 = constant buffer, index dimension 2, both indices 32-bit immediates
            if (operand >> 12) & 0xFF == 8 and (operand >> 20) & 3 == 2 and (operand >> 22) & 0x3F == 0:
                out[slot] = vectors * 16
        at += length * 4
    return out


def dxbc_signature(payload):
    if not payload or len(payload) < 8:
        return []
    n = struct.unpack_from("<I", payload, 0)[0]
    if 8 + n * 24 > len(payload):
        return []
    out = []
    for k in range(n):
        e = payload[8 + k * 24:8 + (k + 1) * 24]
        name_off, semidx, sysval, comp, reg = struct.unpack_from("<5I", e, 0)
        if name_off >= len(payload):
            continue
        end = payload.find(b"\0", name_off)
        name = payload[name_off:end].decode("latin1") if end >= 0 else ""
        out.append({"semantic": name, "index": semidx, "sysval": sysval,
                    "register": reg, "mask": e[20], "rw": e[21]})
    return out


def dxbc_rdef(payload):
    cb, res = [], []
    if not payload or len(payload) < 20:
        return cb, res
    cbc, cbo, resn, reso = struct.unpack_from("<4I", payload, 0)

    def s(off):
        if off >= len(payload):
            return ""
        end = payload.find(b"\0", off)
        return payload[off:end].decode("latin1", "replace") if end >= 0 else ""

    if cbo + cbc * 24 <= len(payload):
        for i in range(cbc):
            name_off, var_cnt, var_off, size, flags, ctype = struct.unpack_from(
                "<6I", payload, cbo + i * 24)
            cb.append({"name": s(name_off), "size": size, "type": ctype})
    if reso + resn * 32 <= len(payload):
        for i in range(resn):
            name_off, rtype, ret, dim, samp, bp, bc, flags = struct.unpack_from(
                "<8I", payload, reso + i * 32)
            res.append({"name": s(name_off), "type": rtype, "dimension": dim,
                        "bind_point": bp, "bind_count": bc})
    return cb, res


def build_interface(dxbc, reflect):
    import re
    chunks = dxbc_chunks(dxbc)
    if not chunks:
        return None, "not dxbc"
    stage = dxbc_stage(chunks)
    want = "vs" if stage == 1 else "ps" if stage == 0 else "cs" if stage == 5 else None
    if not want:
        return None, f"stage {stage}"
    if reflect.get("stage") != want:
        return None, "stage mismatch"
    cb, res = dxbc_rdef(chunks.get(b"RDEF") or b"")
    size_by_slot = {}
    for r in res:
        if r["type"] == 0:
            for c in cb:
                if c["name"] == r["name"]:
                    size_by_slot[r["bind_point"]] = c["size"]
    for slot, size in dxbc_cb_decls(chunks).items():
        size_by_slot.setdefault(slot, size)       # the declared size when RDEF is missing
    bindings, unsupported = [], []
    for b in reflect.get("bindings", []):
        kind, name, metal = b["kind"], b["name"], int(b["metal_slot"])
        if kind == "cbv":
            m = re.match(r"cb(\d+)_", name)
            if not m:
                unsupported.append(name)
                continue
            slot = int(m.group(1))
            size = size_by_slot.get(slot)
            if size is None:
                unsupported.append(name + ":size")
                continue
            bindings.append({"kind": "cbv", "d3d_slot": slot, "metal_slot": metal, "size": size})
        elif kind == "texture":
            m = re.match(r"t(\d+)", name)
            if not m:
                unsupported.append(name)
                continue
            dims = {"1d": (2, 3), "2d": (4, 5), "3d": (8, 8), "cube": (9, 10)}
            dim = b.get("dim")
            if dim not in dims:
                unsupported.append(name + ":dim")
                continue
            code = dims[dim][1 if b.get("arrayed") else 0]
            if b.get("ms"):
                code = 7 if b.get("arrayed") else 6
            bindings.append({"kind": "srv_texture", "d3d_slot": int(m.group(1)),
                             "metal_slot": metal, "dimension": code,
                             "depth": bool(b.get("depth")),
                             "sampled": b.get("sampled") or "float"})
        elif kind == "buffer":
            m = re.match(r"t(\d+)", name)
            if not m:
                unsupported.append(name)
                continue
            bindings.append({"kind": "srv_buffer", "d3d_slot": int(m.group(1)),
                             "metal_slot": metal, "sampled": b.get("sampled") or "uint"})
        elif kind == "uav":
            m = re.match(r"u(\d+)", name)
            if not m:
                unsupported.append(name)
                continue
            dim = b.get("dim")
            if dim == "buffer":
                entry = {"kind": "uav_buffer", "d3d_slot": int(m.group(1)),
                         "metal_slot": metal, "sampled": b.get("sampled") or "uint"}
                # Atomics on the texture buffer: the device buffer that aliases
                # it (tools/x2_msl.cpp); the runtime binds the backing buffer.
                if "atomic_slot" in b:
                    entry["atomic_slot"] = int(b["atomic_slot"])
                bindings.append(entry)
                continue
            if "atomic_slot" in b:
                unsupported.append(name + ":texture-atomic")
                continue
            dims = {"1d": (2, 3), "2d": (4, 5), "3d": (8, 8)}
            if dim not in dims:
                unsupported.append(name + ":dim")
                continue
            bindings.append({"kind": "uav_texture", "d3d_slot": int(m.group(1)), "metal_slot": metal,
                             "dimension": dims[dim][1 if b.get("arrayed") else 0],
                             "sampled": b.get("sampled") or "float"})
        elif kind == "sampler":
            m = re.match(r"s(\d+)", name)
            if not m:
                unsupported.append(name)
                continue
            bindings.append({"kind": "sampler", "d3d_slot": int(m.group(1)), "metal_slot": metal})
        else:
            unsupported.append(name or kind)
    if unsupported:
        return None, "unsupported " + ",".join(unsupported[:4])
    iface = {"abi_version": 2, "stage": want, "inputs": [], "outputs": [],
             "bindings": bindings,
             "buffer_count": max([b["metal_slot"] + 1 for b in bindings
                                  if b["kind"] == "cbv"] +
                                 [b["atomic_slot"] + 1 for b in bindings if "atomic_slot" in b] + [0])}
    if want == "cs":
        wg = reflect.get("workgroup")
        if not (isinstance(wg, list) and len(wg) == 3 and all(int(v) > 0 for v in wg)):
            return None, "cs without workgroup size"
        iface["threadgroup"] = [int(v) for v in wg]
        return {"interface": iface}, None
    isgn = dxbc_signature(chunks.get(b"ISGN") or b"")
    osgn = dxbc_signature(chunks.get(b"OSGN") or b"")
    if want == "ps":
        for e in isgn:
            if e["sysval"]:
                continue
            iface["inputs"].append({"location": e["register"], "index": e["index"],
                                    "semantic": e["semantic"], "mask": e["mask"]})
        iface["writes_coverage"] = any(e["semantic"].upper() == "SV_COVERAGE" for e in osgn)
        iface["early_fragment_tests"] = False
    else:
        for e in osgn:
            if e["sysval"]:
                continue
            iface["outputs"].append({"location": e["register"], "index": e["index"],
                                     "semantic": e["semantic"], "mask": e["mask"]})
        iface["vertex_inputs"] = []
        for e in isgn:
            if e["sysval"]:
                continue
            iface["vertex_inputs"].append({"attribute": e["register"], "semantic": e["semantic"],
                                           "index": e["index"]})
            iface["inputs"].append({"location": e["register"], "index": e["index"],
                                    "semantic": e["semantic"], "mask": e["mask"]})
    return {"interface": iface}, None


def cmd_keys(args):
    dump, out = Path(args.dump), Path(args.out)
    rows, seen = [], {}
    for f in sorted(dump.glob("*.dxbc")):
        data = f.read_bytes()
        key = hashlib.sha256(data).hexdigest()
        st = dxbc_stage(dxbc_chunks(data) or {})
        if key in seen:
            rows.append(f"{f.stem}\t{key}\t{st}\tdup-of {seen[key]}")
        else:
            seen[key] = f.stem
            rows.append(f"{f.stem}\t{key}\t{st}")
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text("\n".join(rows) + "\n", encoding="utf-8")
    print(f"{len(rows)} dxbc, {len(seen)} unique sha256 -> {out}")
    return 0


def cmd_meta(args):
    d, dump, out = Path(args.dir), Path(args.dump), Path(args.out)
    out.mkdir(parents=True, exist_ok=True)
    reasons = {}
    ok = 0
    for f in sorted(dump.glob("*.dxbc")):
        rj = d / (f.stem + ".reflect.json")
        if not rj.exists():
            reasons["no-msl"] = reasons.get("no-msl", 0) + 1
            continue
        try:
            reflect = json.loads(rj.read_text(encoding="utf-8"))
        except Exception:
            reasons["bad-reflect"] = reasons.get("bad-reflect", 0) + 1
            continue
        iface, err = build_interface(f.read_bytes(), reflect)
        if not iface:
            reasons[err] = reasons.get(err, 0) + 1
            continue
        (out / (f.stem + ".json")).write_text(
            json.dumps(iface, separators=(",", ":")), encoding="utf-8")
        ok += 1
    (out / "meta_report.txt").write_text(
        "\n".join(f"{k}\t{v}" for k, v in sorted(reasons.items(), key=lambda kv: -kv[1])),
        encoding="utf-8")
    print(f"metadata: {ok} written, {sum(reasons.values())} skipped")
    for k, v in sorted(reasons.items(), key=lambda kv: -kv[1])[:8]:
        print(f"  {v}\t{k}")
    return 0


def cmd_pack(args):
    d, meta, out = Path(args.dir), Path(args.meta), Path(args.out)
    keys = {}
    for line in Path(args.keys).read_text(encoding="utf-8").splitlines():
        parts = line.split("\t")
        if len(parts) >= 2 and len(parts[1]) == 64:
            keys[parts[0]] = parts[1]
    items, seen = [], {}
    missing_lib = missing_key = duplicate = 0
    for jf in sorted(meta.glob("*.json")):
        h = jf.stem
        lib = d / (h + ".metallib")
        if not lib.exists():
            missing_lib += 1
            continue
        key = keys.get(h)
        if not key:
            missing_key += 1
            continue
        if key in seen:
            duplicate += 1
            continue
        seen[key] = h
        items.append((key, lib.read_bytes(), jf.read_bytes()))
    items.sort()
    entry = 88
    header = bytearray(b"X2SP" + struct.pack("<II", 1, len(items)))
    body = bytearray()
    offsets = []
    pos = 12 + entry * len(items)
    for key, lib, js in items:
        while pos % 8:
            body += b"\0"
            pos += 1
        lo = pos
        body += lib
        pos += len(lib)
        while pos % 8:
            body += b"\0"
            pos += 1
        jo = pos
        body += js
        pos += len(js)
        offsets.append((key, lo, len(lib), jo, len(js)))
    for key, lo, ls, jo, js in offsets:
        header += key.encode("ascii")
        header += struct.pack("<QIQI", lo, ls, jo, js)
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_bytes(bytes(header + body))
    print(f"pack: {len(items)} shaders, {out.stat().st_size/1e6:.1f} MB -> {out}")
    if missing_lib or missing_key or duplicate:
        print(f"  missing metallib={missing_lib} missing key={missing_key} duplicate key={duplicate}")
    return 0


def cmd_msl(args):
    src = Path(args.dir).resolve()
    out = Path(args.out).resolve() if args.out else src
    out.mkdir(parents=True, exist_ok=True)
    helper = out / "msl_one.sh"
    helper.write_text(
        "#!/bin/bash\n"
        f"sc={args.spirv_cross}\n"
        f'od={wsl_path(out)}\n'
        'f="$1"; h=$(basename "$f" .spv); out="$od/$h.metal"; js="$od/$h.reflect.json"; '
        'err="$od/$h.mslerr"\n'
        '[ -s "$out" ] && [ -s "$js" ] && exit 0\n'
        f'"$sc" "$f" "$out" "$js" --msl-version {args.msl_version} 2>"$err" || '
        '{ rm -f "$out" "$js"; echo "FAIL $h"; exit 0; }\n'
        'rm -f "$err"\n',
        encoding="utf-8", newline="\n")
    helper.chmod(0o755)
    script = out / "msl_all.sh"
    script.write_text(
        "#!/bin/bash\n"
        f'find {wsl_path(src)} -maxdepth 1 -name "*.spv" -print0 | '
        f'xargs -0 -P {args.jobs} -n 1 bash {wsl_path(helper)}\n'
        'echo MSL_DONE\n',
        encoding="utf-8", newline="\n")
    r = subprocess.run(["wsl", "-d", WSL_DISTRO, "-u", WSL_USER, "--",
                        "bash", wsl_path(script)], capture_output=True, text=True, errors="replace")
    sys.stdout.write(r.stdout[-4000:])
    sys.stderr.write(r.stderr[-2000:])
    fails = len(list(out.glob("*.mslerr")))
    print(f"msl done, failure logs: {fails}")
    return 0 if r.returncode == 0 else 1


def packable(path):
    """Vertex, pixel and compute shaders have a runtime stage in the D3D11 backend."""
    rj = Path(path).with_suffix(".reflect.json")
    try:
        return json.loads(rj.read_text(encoding="utf-8")).get("stage") in ("vs", "ps", "cs")
    except Exception:
        return False


# Floating-point mode of the Metal compiler.  "safe" (-fno-fast-math) keeps
# IEEE NaN/Inf semantics; "fast" is Metal's default and corresponds to what D3D
# drivers do with shaders that are not marked precise (contraction,
# reciprocal approximations, no NaN/Inf guarantees).
MATH_FLAGS = {"safe": ["-fno-fast-math"], "fast": ["-ffast-math"]}
# "mixed": vertex shaders safe, fragment and compute fast.  Positions (and so
# depth) stay exactly as before, which matters when a game compares depths
# produced by different shaders (depth prepass vs. later passes, occlusion
# boxes vs. the scene); the per-pixel work, where the GPU time goes, is fast.
MATH_MODES = ("safe", "fast", "mixed")


def math_flags(args, path):
    mode = getattr(args, "math", "safe")
    if mode == "mixed":
        text = path.read_text(encoding="utf-8", errors="replace")
        mode = "safe" if "\nvertex " in text or text.startswith("vertex ") else "fast"
    return MATH_FLAGS[mode]


def run_metal(args, files, extra, ext, incremental=True):
    d = Path(args.dir)
    if getattr(args, "stages", True):
        files = [f for f in files if packable(f)]
    fails = []

    def one(path):
        out = path.with_suffix(ext)
        if incremental and out.exists() and out.stat().st_mtime_ns >= path.stat().st_mtime_ns:
            return None
        r = sh([str(METAL), "-std=metal3.1", "-mios-version-min=17.0",
                *math_flags(args, path), *extra, str(path), "-o", str(out)])
        if r.returncode != 0:
            (d / (path.stem + ".metalc.txt")).write_text(r.stdout + r.stderr, encoding="utf-8",
                                                         errors="replace")
            return path.stem, (r.stdout + r.stderr).strip().splitlines()[:1]
        return None

    with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as ex:
        for res in ex.map(one, files):
            if res:
                fails.append(res)
    (d / f"metalc_{ext.lstrip('.')}_failures.txt").write_text(
        "\n".join(f"{h}\t{m}" for h, m in fails), encoding="utf-8")
    print(f"{len(files)} checked, {len(fails)} failed")
    for h, m in fails[:10]:
        print(f"  {h}: {m}")
    return 0 if not fails else 1


def cmd_check(args):
    files = sorted(Path(args.dir).glob("*.metal"))
    print(f"syntax-checking {len(files)} MSL files", flush=True)
    return run_metal(args, files, ["-fsyntax-only"], ".air", incremental=False)


def cmd_air(args):
    files = sorted(Path(args.dir).glob("*.metal"))
    # The math mode is not visible in file times: a change rebuilds everything.
    stamp = Path(args.dir) / "air_math.txt"
    previous = stamp.read_text(encoding="utf-8").strip() if stamp.exists() else "safe"
    print(f"compiling {len(files)} MSL files to AIR (math {args.math})", flush=True)
    rc = run_metal(args, files, ["-c"], ".air", incremental=previous == args.math)
    stamp.write_text(args.math, encoding="utf-8")
    return rc


def cmd_lib(args):
    files = sorted(Path(args.dir).glob("*.air"))
    print(f"linking {len(files)} AIR files", flush=True)
    fails = []

    def one(path):
        out = path.with_suffix(".metallib")
        if out.exists() and out.stat().st_mtime_ns >= path.stat().st_mtime_ns:
            return None
        r = sh([str(METALLIB), str(path), "-o", str(out)])
        if r.returncode != 0:
            return path.stem, (r.stdout + r.stderr).strip().splitlines()[:1]
        return None

    with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as ex:
        for res in ex.map(one, files):
            if res:
                fails.append(res)
    (Path(args.dir) / "metallib_failures.txt").write_text(
        "\n".join(f"{h}\t{m}" for h, m in fails), encoding="utf-8")
    print(f"{len(files)} linked, {len(fails)} failed")
    return 0 if not fails else 1


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("spv"); p.add_argument("--dump", required=True); p.add_argument("--out", required=True)
    p.add_argument("--vkd3d", default="/home/builder/x2vkd3d/vkd3d-compiler")
    p.add_argument("--jobs", type=int, default=10); p.set_defaults(fn=cmd_spv)
    p = sub.add_parser("pad"); p.add_argument("--dir", required=True); p.add_argument("--out", required=True)
    p.add_argument("--jobs", type=int, default=8); p.set_defaults(fn=cmd_pad)
    p = sub.add_parser("keys"); p.add_argument("--dump", required=True); p.add_argument("--out", required=True)
    p.set_defaults(fn=cmd_keys)
    p = sub.add_parser("meta"); p.add_argument("--dir", required=True)
    p.add_argument("--dump", required=True); p.add_argument("--out", required=True)
    p.set_defaults(fn=cmd_meta)
    p = sub.add_parser("pack"); p.add_argument("--dir", required=True)
    p.add_argument("--meta", required=True); p.add_argument("--keys", required=True)
    p.add_argument("--out", required=True); p.set_defaults(fn=cmd_pack)
    p = sub.add_parser("msl"); p.add_argument("--dir", required=True); p.add_argument("--out")
    p.add_argument("--spirv-cross", default=SPIRV_CROSS); p.add_argument("--msl-version", default="20100")
    p.add_argument("--jobs", type=int, default=10); p.set_defaults(fn=cmd_msl)
    for name, fn in (("check", cmd_check), ("air", cmd_air), ("lib", cmd_lib)):
        p = sub.add_parser(name); p.add_argument("--dir", required=True)
        p.add_argument("--jobs", type=int, default=8)
        p.add_argument("--all-stages", dest="stages", action="store_false",
                       help="include geometry/tessellation/compute outputs (Metal rejects most)")
        if name == "air":
            p.add_argument("--math", choices=MATH_MODES, default="safe")
        p.set_defaults(fn=fn, stages=True)
    a = ap.parse_args()
    sys.stdout.reconfigure(encoding="utf-8")
    return a.fn(a)


if __name__ == "__main__":
    sys.exit(main())
