"""Build steps every program shares: MSVC compilation, function catalog, pcrecomp lifting, host and iOS builds, IPA packaging.
Each program's driver script (tests/m*/build_*.py, profiles/*) describes only its inputs and differences."""
import os
import re
import json
import hashlib
import shutil
import struct
import subprocess
import sys
import tempfile
import time
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
import devenv  # noqa: E402

UP = ROOT / "build" / "upstream" / "pcrecomp"
LLVM = Path(r"C:\Program Files\LLVM\bin")
IOS_MIN = "26.0"
RT = UP / "runtime" / "recomp64_cpu"


def sh(cmd, cwd, msvc=True, check=True):
    print("+", " ".join(str(c) for c in cmd), flush=True)
    r = (devenv.run_msvc if msvc else subprocess.run)([str(c) for c in cmd], cwd=cwd,
                                                     capture_output=True, text=True, errors="replace")
    if check and r.returncode != 0:
        sys.stdout.write(r.stdout[-30000:] + r.stderr[-30000:])
        raise SystemExit(f"failed: {Path(str(cmd[0])).name} exit code {r.returncode}")
    return r.stdout


def imports(exe):
    """{dll: [name, ...]}, from llvm-objdump -p."""
    out, dll, res = sh([LLVM / "llvm-objdump.exe", "-p", exe], cwd=Path(exe).parent, msvc=False), None, {}
    for line in out.splitlines():
        m = re.match(r"\s*DLL Name: (\S+)", line)
        if m:
            dll = m.group(1).lower()
            res[dll] = []
        elif dll:
            m = re.match(r"\s+\d+\s+(\S+)$", line)
            if m:
                res[dll].append(m.group(1))
    return res


def image_layout(exe):
    """(ImageBase, {section number: section RVA}); PDB addresses have the section:offset form."""
    data = Path(exe).read_bytes()
    pe = int.from_bytes(data[0x3c:0x40], "little")
    nsec = int.from_bytes(data[pe + 6:pe + 8], "little")
    optsz = int.from_bytes(data[pe + 20:pe + 22], "little")
    base = int.from_bytes(data[pe + 24 + 24:pe + 24 + 32], "little")
    secs, off = {}, pe + 24 + optsz
    for i in range(nsec):
        secs[i + 1] = int.from_bytes(data[off + 40 * i + 12:off + 40 * i + 16], "little")
    return base, secs


def catalog(out, exe, pdb=None):
    """Function catalog = PDB procedures (ground truth, when present) | disasm64 (with EH funclets); names from the PDB."""
    exe = Path(exe)
    base, secs = image_layout(exe)
    funcs = {}
    if pdb and Path(pdb).exists():
        dump = sh([LLVM / "llvm-pdbutil.exe", "dump", "--symbols", pdb], cwd=out, msvc=False)
        rx = re.compile(r"S_[GL]PROC32 \[size = \d+\] `([^`]+)`\s+parent = \d+, end = \d+, "
                        r"addr = (\d+):(\d+), code size = (\d+)")
        for name, sec, off, size in rx.findall(dump):
            if int(sec) in secs:
                funcs[base + secs[int(sec)] + int(off)] = (int(size), re.sub(r"\W", "_", name)[:120])
    print(sh([sys.executable, "-B", "-X", "utf8", ROOT / "tools" / "catalog64.py", exe, "-o", "disasm64.json",
              "--funcs-txt", "funcs_disasm64.txt"], cwd=out, msvc=False).strip())
    dis = {}
    for line in open(Path(out) / "funcs_disasm64.txt"):
        if line.startswith("0x"):
            va, size, name = line.split()[:3]
            dis[int(va, 16)] = (int(size, 16), name)
    pdbset = set(funcs)
    print(f"[catalog] PDB {len(pdbset)}, disasm64 {len(dis)}, common {len(pdbset & set(dis))}, "
          f"PDB only {len(pdbset - set(dis))}, disasm64 only {len(set(dis) - pdbset)}")
    with open(Path(out) / "funcs.txt", "w") as f:
        for va in sorted(pdbset | set(dis)):
            size, name = funcs.get(va) or dis[va]
            f.write("0x%x 0x%x %s\n" % (va, size, name))


def lift(out, exe, split=400):
    """Lift the whole image into out/gen and embed the PE as data (read, not executed, on iOS). Returns recomp_meta."""
    import json
    gen = Path(out) / "gen"
    shutil.rmtree(gen, ignore_errors=True)
    sh([sys.executable, "-B", "-X", "utf8", ROOT / "tools" / "lift64.py", exe, "funcs.txt", gen,
        "--split", str(split)], cwd=out, msvc=False)
    data = Path(exe).read_bytes()
    rows = ",\n".join(",".join(str(b) for b in data[i:i + 32]) for i in range(0, len(data), 32))
    (gen / "guest_image.c").write_text(
        "#include <stddef.h>\nconst unsigned char x2_guest_image[] = {\n" + rows +
        "\n};\nconst size_t x2_guest_image_len = sizeof x2_guest_image;\n")
    meta = json.loads((gen / "recomp_meta.json").read_text())
    meta.update(source_size=len(data), source_sha256=hashlib.sha256(data).hexdigest())
    (gen / "recomp_meta.json").write_text(json.dumps(meta, indent=2) + "\n", encoding="utf-8")
    print("[lift]", {k: meta[k] for k in ("functions", "translation_units", "lift_errors", "recomp_todo_sites", "imports")})
    return meta


def verify_lift(out, exe):
    """Confirm an existing generated tree matches the current PE; old metadata registers its hash from the embedded bytes the first time."""
    gen = Path(out) / "gen"
    path = gen / "recomp_meta.json"
    meta = json.loads(path.read_text())
    expected = hashlib.sha256(Path(exe).read_bytes()).hexdigest()
    if "source_sha256" not in meta:
        text = (gen / "guest_image.c").read_text()
        body = text[text.index("{") + 1:text.index("}")]
        digest, size = hashlib.sha256(), 0
        for row in body.splitlines():
            if not row.strip():
                continue
            values = bytes(map(int, row.strip().rstrip(",").split(",")))
            digest.update(values)
            size += len(values)
        if digest.hexdigest() != expected:
            raise ValueError(f"the generated tree's embedded PE differs from the input; lift again: {exe}")
        meta.update(source_size=size, source_sha256=expected)
        path.write_text(json.dumps(meta, indent=2) + "\n", encoding="utf-8")
    if meta["source_sha256"] != expected:
        raise ValueError(f"input build changed; lift again: {exe}")
    return meta


def todo_report(out, top=15):
    """RECOMP_TODO counted by instruction mnemonic: which instructions are not lifted yet."""
    from collections import Counter
    c = Counter()
    for f in (Path(out) / "gen").glob("recomp_funcs_*.c"):
        for m in re.finditer(r'RECOMP_TODO\(0x[0-9A-Fa-f]+, "([^"]*)"\)', f.read_text(errors="replace")):
            c[m.group(1).replace("sse ", "").split()[0]] += 1
    return c.most_common(top)


def runtime_sources(gen, extra):
    """C sources and header directories of the host program (shared by host and iOS)."""
    gen = Path(gen)
    srcs = [*sorted(gen.glob("recomp_*.c")), gen / "guest_image.c", ROOT / "runtime/pcrecomp/x2_eh.c",
            ROOT / "runtime" / "src" / "pe64.c", ROOT / "runtime" / "pcrecomp" / "x2_pcrecomp.c",
            *sorted((ROOT / "os" / "win64").glob("*.c")), *sorted((ROOT / "graphics").glob("*.c")),
            *sorted((ROOT / "audio").glob("*.c")), *extra]
    incs = [gen, RT, ROOT / "runtime" / "pcrecomp", ROOT / "runtime" / "include", ROOT / "os" / "win64",
            ROOT / "graphics", ROOT / "audio"]
    return srcs, incs


def _response_file(path, args):
    """Write an MSVC @response file; 601 translation units exceed the Windows
    command-line limit when passed inline."""
    lines = []
    for a in args:
        a = str(a)
        if any(ch in a for ch in " \t"):
            a = '"%s"' % a
        lines.append(a)
    path = Path(path)
    path.write_text("\n".join(lines) + "\n", encoding="utf-8")
    return path


def host_build(out, srcs, incs, exe_name="host.exe", opt="/O2", defines=(), link_objects=()):
    """Windows x86-64 host build; X2_PORTABLE_SEG makes gs/cpuid take the same implementation as iOS.

    Generated code uses /Od: a single large generated file can take several GB of memory under /O2 (a large main module reaches 1.7 GB of C).
    The runtime, OS, graphics, audio and host still use opt. Generated code compiles incrementally: recompiled only when the source, the compile options or
    the generator/CPU headers it includes change; the runtime sources are small and compile every time."""
    objdir = Path(out) / "obj"
    objdir.mkdir(exist_ok=True)
    base = ["/nologo", "/utf-8", "/std:c11", "/DX2_PORTABLE_SEG", "/MP8", "/wd4146", "/wd4244", "/wd4102",
            "/wd4101", *[f"/D{d}" for d in defines], *[f"/I{i}" for i in incs]]
    gen_flags = [("/Od" if f == opt else f) for f in base] + ["/Ob0"]
    rt_flags = [base[0], base[1], opt, "/std:c11", *base[3:]]
    gen_dirs = {Path(i).resolve() for i in incs if (Path(i) / "recomp_funcs.h").exists()}
    hdr_dirs = [*gen_dirs, RT, ROOT / "runtime" / "pcrecomp"]
    stamp = json.dumps([gen_flags, rt_flags, sorted((str(h), h.stat().st_mtime_ns)
                                                    for d in hdr_dirs for h in Path(d).glob("*.h"))])
    stamp_file = objdir / ".gen_stamp"
    full = not stamp_file.exists() or stamp_file.read_text(encoding="utf-8") != stamp

    def obj(s):
        return objdir / (Path(s).stem + ".obj")

    def is_gen(s):
        return Path(s).resolve().parent in gen_dirs

    def stale(s):
        if not is_gen(s) or full or not obj(s).exists():
            return True
        return Path(s).stat().st_mtime_ns > obj(s).stat().st_mtime_ns

    gen_srcs = [s for s in srcs if is_gen(s)]
    rt_srcs = [s for s in srcs if not is_gen(s)]
    todo_gen = [s for s in gen_srcs if stale(s)]
    print(f"[host] generated code {len(todo_gen)}/{len(gen_srcs)} source files (/Od)"
          + ("; full" if full else ""), flush=True)
    if todo_gen:
        rsp = _response_file(objdir / "compile_gen.rsp",
                             [*gen_flags, "/c", *todo_gen, "/Fo:" + str(objdir) + "\\"])
        sh(["cl", "@" + str(rsp)], cwd=out)
    print(f"[host] runtime {len(rt_srcs)} source files ({opt})", flush=True)
    if rt_srcs:
        rsp = _response_file(objdir / "compile_rt.rsp",
                             [*rt_flags, "/c", *rt_srcs, "/Fo:" + str(objdir) + "\\"])
        sh(["cl", "@" + str(rsp)], cwd=out)
    stamp_file.write_text(stamp, encoding="utf-8")
    rsp = _response_file(objdir / "link.rsp",
                         ["/nologo", *[obj(s) for s in srcs], *link_objects, f"/Fe:{exe_name}",
                          "/link", "/STACK:16777216", "/MAP"])
    sh(["cl", "@" + str(rsp)], cwd=out)
    return Path(out) / exe_name


def pe_range(data):
    """(ImageBase, SizeOfImage, whether there are DIR64 relocations)."""
    pe = struct.unpack_from("<I", data, 0x3c)[0]
    opt = pe + 24
    base, size = struct.unpack_from("<Q", data, opt + 24)[0], struct.unpack_from("<I", data, opt + 56)[0]
    reloc_rva, reloc_size = struct.unpack_from("<II", data, opt + 112 + 5 * 8)
    return base, size, bool(reloc_rva and reloc_size)


def rebase_image(data, new_base):
    """Move the whole image to new_base by the PE relocation table (only DIR64 and padding entries accepted); returns the new file bytes."""
    out = bytearray(data)
    pe = struct.unpack_from("<I", data, 0x3c)[0]
    nsec = struct.unpack_from("<H", data, pe + 6)[0]
    opt_size = struct.unpack_from("<H", data, pe + 20)[0]
    opt = pe + 24
    old_base = struct.unpack_from("<Q", data, opt + 24)[0]
    secs = [struct.unpack_from("<IIII", data, opt + opt_size + 40 * i + 8) for i in range(nsec)]

    def offset(rva):
        for vsize, va, rsize, raw in secs:
            if va <= rva < va + max(vsize, rsize):
                return raw + rva - va
        raise ValueError(f"RVA {rva:#x} is in no section")

    delta = (new_base - old_base) & (2 ** 64 - 1)
    reloc_rva, reloc_size = struct.unpack_from("<II", data, opt + 112 + 5 * 8)
    p, end = offset(reloc_rva), offset(reloc_rva) + reloc_size
    while p + 8 <= end:
        page, block = struct.unpack_from("<II", data, p)
        if block < 8:
            break
        for i in range((block - 8) // 2):
            entry = struct.unpack_from("<H", data, p + 8 + 2 * i)[0]
            kind, off = entry >> 12, entry & 0xfff
            if kind == 0:
                continue
            if kind != 10:
                raise ValueError(f"unsupported relocation type {kind}")
            at = offset(page + off)
            v = struct.unpack_from("<Q", out, at)[0]
            struct.pack_into("<Q", out, at, (v + delta) & (2 ** 64 - 1))
        p += block
    struct.pack_into("<Q", out, opt + 24, new_base)
    return bytes(out)


# Address ranges (start, length) the host process uses itself, unavailable to guest images. Every host shares one layout,
# so one copy of generated code is enough. iOS arm64's dyld shared region starts at 0x180000000 (measured: a DLL with preferred base
# 0x180000000 failed to map on iPad); on iPad M5 [0x2f2000000, 0xfc0000000) is an anonymous reservation present when the process
# starts (measured: a module placed at 0x300000000 failed to map and reported that region). The span between the two has not
# been tested and is treated as reserved as a whole.
HOST_RESERVED = ((0x180000000, 0xfc0000000 - 0x180000000),)
MODULE_ALIGN = 0x1000000   # extra modules are placed after the main module one by one on 16 MB boundaries, staying below the reservation


def place_modules(out, main_exe, modules, reserved=HOST_RESERVED):
    """Lay out non-overlapping image ranges for extra AOT modules. Lifted code needs guest addresses equal to the preferred addresses,
    so when a preferred range overlaps ranges already laid out (the main module, earlier modules, host reservations), a module with relocations
    is moved as a whole at build time to the lowest free MODULE_ALIGN boundary above the laid-out ranges, and the moved image becomes
    the input of catalog / lift / embedding. Returns {module name: actual input path}."""
    used = [pe_range(Path(main_exe).read_bytes())[:2]]
    if any(ub < rb + rs and rb < ub + us for ub, us in used for rb, rs in reserved):
        raise SystemExit(f"the preferred range of {Path(main_exe).name} falls in a host reservation, and the main module cannot be rebased")
    placed = {}
    for module in modules:
        module = Path(module)
        data = module.read_bytes()
        base, size, relocatable = pe_range(data)
        overlaps = lambda b: any(b < ub + us and ub < b + size for ub, us in [*used, *reserved])
        if not overlaps(base):
            used.append((base, size))
            placed[module.name] = module
            continue
        if not relocatable:
            raise SystemExit(f"the preferred range of {module.name} overlaps another module or a host reservation, and it has no relocation table")
        new = (max(ub + us for ub, us in used) + MODULE_ALIGN - 1) & ~(MODULE_ALIGN - 1)
        while overlaps(new):
            new += MODULE_ALIGN
        target = Path(out) / "modules" / module.name / "rebased" / module.name
        target.parent.mkdir(parents=True, exist_ok=True)
        image = rebase_image(data, new)
        if not target.exists() or target.read_bytes() != image:
            target.write_bytes(image)
        used.append((new, size))
        placed[module.name] = target
    return placed


def host_module_objects(out, name, tag):
    """Extra modules compile separately; metadata and the link symbols of embedded images are isolated per module.

    Instruction entry names come from guest VAs, so for now the images' preferred ranges must not overlap.
    The CPU / OS adaptation layers are linked once.
    """
    if not re.fullmatch(r"[A-Za-z_][A-Za-z_0-9]*", tag):
        raise ValueError("the module tag must be a C identifier")
    out = Path(out)
    gen, obj = out / "gen", out / "obj-module"
    obj.mkdir(exist_ok=True)
    prefix = f"x2_module_{tag}"
    meta = json.loads((gen / "recomp_meta.json").read_text())
    bridge = gen / "x2_module_descriptor.c"
    # Same-layout structs are not cast across generated directories, avoiding C strict-aliasing problems.
    bridge.write_text('''#include "recomp_dispatch.h"
#include "x2_pcrecomp.h"
extern const unsigned char x2_guest_image[];
static x2_hle_fn module_lookup(uint64_t va)
{
    uint32_t lo = 0, hi = recomp_dispatch_count;
    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2;
        if (recomp_dispatch_table[mid].va < va) lo = mid + 1;
        else hi = mid;
    }
    return lo < recomp_dispatch_count && recomp_dispatch_table[lo].va == va ? recomp_dispatch_table[lo].fn : NULL;
}
static void module_import(uint32_t i, x2_guest_import *out)
{
    out->slot = recomp_imports[i].slot;
    out->dll = recomp_imports[i].dll;
    out->name = recomp_imports[i].name;
}
const x2_aot_module ''' + prefix + " = {\n    " + json.dumps(name) + ", x2_guest_image, " +
                      str(meta.get("source_size") or _embedded_image_size(gen)) + ", module_lookup, HLE_COUNT, module_import\n};\n",
                      encoding="utf-8")
    symbols = ("recomp_dispatch_table", "recomp_dispatch_count", "recomp_imports", "x2_guest_image", "x2_guest_image_len")
    defines = [f"{symbol}={prefix}_{symbol}" for symbol in symbols]
    srcs = [*sorted(gen.glob("recomp_*.c")), gen / "guest_image.c", bridge]
    incs = [gen, RT, ROOT / "runtime/pcrecomp", ROOT / "runtime/include"]
    sh(["cl", "/nologo", "/utf-8", "/Od", "/Ob0", "/std:c11", "/DX2_PORTABLE_SEG", "/MP8", "/c",
        "/wd4146", "/wd4244", "/wd4102", "/wd4101", *[f"/D{d}" for d in defines],
        *[f"/I{i}" for i in incs], *srcs, "/Fo:" + str(obj) + "\\"], cwd=out)
    return [obj / (s.stem + ".obj") for s in srcs]


def _embedded_image_size(gen):
    # guest_image.c is generated by lift and its elements are decimal bytes only; generated content is never executed or eval'd.
    text = (Path(gen) / "guest_image.c").read_text()
    return len(re.findall(r"\d+", text[text.index("{") + 1:text.index("}")]))


def _write_text_if_changed(path, text):
    """Avoid refreshing mtime on every build; the incremental compile stamps depend on source times."""
    path = Path(path)
    try:
        if path.read_text(encoding="utf-8") == text:
            return
    except FileNotFoundError:
        pass
    path.write_text(text, encoding="utf-8")


def ios_module_sources(out, name, tag, gen_dir):
    """An iOS extra AOT module: one unity C file + descriptor.

    The iOS build passes the same compiler arguments to every source file and has no way to pass -D per module, so
    the generated sources are wrapped into one TU whose start renames the module-level symbols with macros (the same isolation
    as the MSVC module objects)."""
    if not re.fullmatch(r"[A-Za-z_][A-Za-z_0-9]*", tag):
        raise ValueError("the module tag must be a C identifier")
    gen = Path(gen_dir)
    d = Path(out) / "ios-modules" / tag
    d.mkdir(parents=True, exist_ok=True)
    prefix = f"x2_module_{tag}"
    symbols = ("recomp_dispatch_table", "recomp_dispatch_count", "recomp_imports",
               "x2_guest_image", "x2_guest_image_len")
    defs = "".join(f"#define {s} {prefix}_{s}\n" for s in symbols)
    meta = json.loads((gen / "recomp_meta.json").read_text())
    size = meta.get("source_size") or _embedded_image_size(gen)
    rel = os.path.relpath(gen, d).replace("\\", "/")   # the iOS compiler runs under WSL
    files = [*sorted(gen.glob("recomp_*.c")), gen / "guest_image.c"]
    # Object files are named after the source file name (without directory), so file names across modules must differ.
    unity = d / f"module_{tag}.c"
    # The iOS incremental check looks only at this unity file itself; the included files' times and sizes go into a comment,
    # so after a module is lifted again the unity content changes and the object recompiles (otherwise code of the old layout would be linked).
    sig = hashlib.sha256("".join(f"{f.name}:{f.stat().st_mtime_ns}:{f.stat().st_size};"
                                 for f in files).encode()).hexdigest()
    defs = f"/* generated sources {sig} */\n" + defs
    _write_text_if_changed(unity, defs + "".join(f'#include "{rel}/{f.name}"\n' for f in files))
    desc = d / f"descriptor_{tag}.c"
    # The module's own recomp_dispatch.h defines its HLE_COUNT; the main
    # image's header has the same name, so include this one explicitly.
    _write_text_if_changed(desc, defs + f'#include "{rel}/recomp_dispatch.h"\n' + '''#include "x2_pcrecomp.h"
extern const unsigned char x2_guest_image[];
static x2_hle_fn module_lookup(uint64_t va)
{
    uint32_t lo = 0, hi = recomp_dispatch_count;
    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2;
        if (recomp_dispatch_table[mid].va < va) lo = mid + 1;
        else hi = mid;
    }
    return lo < recomp_dispatch_count && recomp_dispatch_table[lo].va == va ? recomp_dispatch_table[lo].fn : NULL;
}
static void module_import(uint32_t i, x2_guest_import *out)
{
    out->slot = recomp_imports[i].slot;
    out->dll = recomp_imports[i].dll;
    out->name = recomp_imports[i].name;
}
const x2_aot_module ''' + prefix + " = {\n    " + json.dumps(name) + ", x2_guest_image, " +
                      str(size) + ", module_lookup, HLE_COUNT, module_import\n};\n")
    return [unity, desc]


def module_manifest(out, tags):
    """The host's list of extra modules, holding only pointers to host metadata."""
    path = Path(out) / "module_manifest.c"
    text = '#include "x2_pcrecomp.h"\n'
    for tag in tags:
        text += f"extern const x2_aot_module x2_module_{tag};\n"
    text += "const x2_aot_module *const x2_extra_modules[] = {\n"
    text += "".join(f"    &x2_module_{tag},\n" for tag in tags)
    _write_text_if_changed(path, text + "};\n")
    return path


def ios_builtin_metal(out):
    """Build the fixed Metal backend shaders together for the IPA."""
    from shader_pack import METAL, METALLIB

    sources = [ROOT / "graphics" / f"x2_{name}.metal" for name in ("present", "depth_only", "clear_uav")]
    library = Path(out) / "x2_builtin.metallib"
    inputs = [*sources, METAL, METALLIB, Path(__file__)]
    if library.exists() and library.stat().st_mtime_ns >= max(p.stat().st_mtime_ns for p in inputs):
        return library
    with tempfile.TemporaryDirectory(prefix="x2-metal-") as scratch:
        objects = []
        for source in sources:
            obj = source.with_suffix(".air").name
            sh([METAL, "-std=metal3.1", "-mios-version-min=17.0", "-fno-fast-math", "-c",
                source, "-o", obj], cwd=scratch, msvc=False)
            objects.append(obj)
        sh([METALLIB, *objects, "-o", library.name], cwd=scratch, msvc=False)
        shutil.copyfile(Path(scratch) / library.name, library)
    return library


def ios_build(out, srcs, incs, app_name, bundle_id, archs=("arm64", "arm64e"), defines=(), resources=(),
              optimize_aot=False, obj_tag="", pgo=None, profile=None):
    """Cross-compile to iOS and package an unsigned IPA. arm64e is skipped when it meets signed-pointer relocations ld64.lld does not support.

    profile: the game's profile.toml; the shell settings screen's list (x2/launcher.json) is generated from host/settings.tsv
    plus its [shell] table (tools/shell_settings.py). Without it only the generic settings appear.

    pgo: None; "generate" for instrumentation (links the iOS profile runtime built by tools/profile_rt.py; at run time
    X2_PGO_DUMP=<seconds> writes Documents/x2.profraw); or a .profdata path to optimize with (-fprofile-use).
    Both PGO builds use their own object directories and do not overwrite the normal build's objects."""
    pgo_flags, pgo_stamp, pgo_link = "", "", ""
    if pgo == "generate":
        rt = ROOT / "build" / "toolchain" / "libclang_rt.profile_ios.a"
        if not rt.exists():
            raise SystemExit("missing the iOS profile runtime: run py tools/profile_rt.py first")
        # Counter promotion (hoisting counter updates out of loops) ran for
        # more than 40 minutes on one lifted unit that compiles in 15 s
        # without it; value profiling has no use here (one indirect call
        # site, in dispatch).
        pgo_flags = " -fprofile-generate -mllvm -do-counter-promotion=false -mllvm -disable-vp"
        pgo_link = f" '{devenv.win_to_wsl(rt)}' -Wl,-u,___llvm_profile_runtime"
        obj_tag = (obj_tag + "-" if obj_tag else "") + "pgogen"
    elif pgo:
        prof = Path(pgo).resolve()
        if not prof.exists():
            raise SystemExit(f"profile not found: {prof}")
        pgo_flags = (f" -fprofile-use='{devenv.win_to_wsl(prof)}' -Wno-profile-instr-unprofiled"
                     " -Wno-profile-instr-out-of-date -Wno-profile-instr-missing")
        pgo_stamp = f"\n{prof.stat().st_mtime_ns}:{prof.stat().st_size}"
        obj_tag = (obj_tag + "-" if obj_tag else "") + "pgouse"
    w, ipas = devenv.win_to_wsl, []
    # The UIKit host references the Metal presenter even when a build uses the
    # null graphics backend, so every iOS link includes it.
    metal = ROOT / "graphics" / "x2_metal.m"
    linked = {Path(s).resolve() for s in srcs}
    if metal.exists():
        if metal.resolve() not in linked:
            srcs = [*srcs, metal]
        resources = [*resources, (ios_builtin_metal(out), "shaders/x2_builtin.metallib")]
    import shell_settings
    resources = [*resources, (shell_settings.write(Path(out) / "launcher.json", profile), "x2/launcher.json")]
    host = ROOT / "host" / "ios"
    overlay = host / "x2_perf_overlay.m"
    if (host / "x2_app.m").resolve() in linked and overlay.resolve() not in linked:
        srcs = [*srcs, overlay]
    launcher = host / "x2_launcher.m"
    if (host / "x2_app.m").resolve() in linked and launcher.resolve() not in linked:
        srcs = [*srcs, launcher]
    host_profile = host / "x2_host_profile.c"
    if (host / "x2_app.m").resolve() in linked and host_profile.resolve() not in linked:
        srcs = [*srcs, host_profile]
    for arch in archs:
        app = Path(out) / f"ios-{arch}" / "Payload" / f"{app_name}.app"
        shutil.rmtree(app.parents[1], ignore_errors=True)
        app.mkdir(parents=True)
        # obj_tag keeps object sets apart that differ in a whole-program define
        # (e.g. the guest memory model), so switching back needs no full rebuild.
        objdir = Path(out) / (f"ios-obj-{arch}" + (f"-{obj_tag}" if obj_tag else ""))
        objdir.mkdir(exist_ok=True)
        cc = (f"$X2_ENV/llvm22/usr/lib/llvm-22/bin/clang -target {arch}-apple-ios{IOS_MIN} -mcpu=apple-a15 "
              f"-isysroot $X2_ENV/sdks/source/iPhoneOS26.0.sdk -fno-fast-math -fobjc-arc -fdeclspec -DX2_PORTABLE_SEG "
              + " ".join(f"-D{d}" for d in defines) +
              " -Wno-unused-label -Wno-unused-variable -Wno-deprecated-declarations -Wno-unused-but-set-variable "
              + " ".join(f"-I'{w(i)}'" for i in incs))
        # Optimizing large embedded PE arrays costs time and memory without
        # improving guest execution. Optimize only the lifted function units.
        jobs = 8 if optimize_aot else 16
        # Generated code inlines the CPU/memory/EH headers; a change there must
        # rebuild every object even though no .c file changed.
        hdr_sig = hashlib.sha256("".join(
            f"{h}:{h.stat().st_mtime_ns}:{h.stat().st_size};"
            for d in (RT, ROOT / "runtime" / "pcrecomp") for h in sorted(Path(d).glob("*.h"))).encode()).hexdigest()
        # Host sources (graphics, OS layer, app) include each other's headers;
        # a changed struct or enum there must rebuild all of them.  Generated
        # units do not include these, so they keep hdr_sig only.
        host_sig = hashlib.sha256("".join(
            f"{h}:{h.stat().st_mtime_ns}:{h.stat().st_size};"
            for d in ("graphics", "os", "host", "audio", "runtime/include")
            for h in sorted((ROOT / d).rglob("*.h"))).encode()).hexdigest()
        objs, lines = [], ["running=0"]
        for s in srcs:
            o = objdir / (Path(s).stem + ".o")
            objs.append(o)
            generated = (Path(s).parent / "recomp_funcs.h").exists()
            opt = "-O0" if generated else "-O2"
            if optimize_aot and generated and Path(s).name.startswith("recomp_funcs_"):
                # Inline only what is marked inline: the cpu64.h helpers (guest
                # memory access, flags, push/pop) must inline, while lifted
                # functions calling each other must not (code size, compile
                # memory).  -fno-inline-functions left every rd64/flags_sub as
                # a real call.
                opt = "-O2 -finline-hint-functions"
            # Host sources of an instrumented build call the profile runtime
            # directly (its entry points are hidden, dlsym cannot find them).
            host_pgo = " -DX2_PGO_GENERATE" if pgo == "generate" and not generated else ""
            cmd = f"{cc} {opt}{pgo_flags}{host_pgo} -c '{w(s)}' -o '{w(o)}'"
            # skipped when the command line (with macros and header paths) is unchanged and the object is newer than the source, so changing
            # one or two runtime files does not recompile 600 generated TUs.
            stamp = objdir / (Path(s).stem + ".stamp")
            src_stat = Path(s).stat()
            stamp_text = f"{cmd}\n{src_stat.st_mtime_ns}\n{src_stat.st_size}\n{hdr_sig}{pgo_stamp}"
            if not generated:
                stamp_text += f"\n{host_sig}"
            digest = hashlib.sha256(stamp_text.encode("utf-8")).hexdigest()
            stamp_value = stamp.read_text(encoding="utf-8").strip() if stamp.exists() else ""
            fresh = o.exists() and src_stat.st_mtime_ns <= o.stat().st_mtime_ns
            if fresh and stamp_value == digest:
                continue
            # wait -n: any finished job frees a slot.  Waiting for the oldest
            # one let a single slow unit (minutes when instrumented) stall
            # every other slot behind it.
            lines.append(f"{cmd} && printf '%s' '{digest}' > '{w(stamp)}' & running=$((running+1))")
            lines.append(f'if [ $running -ge {jobs} ]; then wait -n || exit 1; running=$((running-1)); fi')
        lines.append("while [ $running -gt 0 ]; do wait -n || exit 1; running=$((running-1)); done")
        lines.append(f"$X2_ENV/llvm22/usr/lib/llvm-22/bin/clang -target {arch}-apple-ios{IOS_MIN} "
                     f"-isysroot $X2_ENV/sdks/source/iPhoneOS26.0.sdk -fuse-ld=lld "
                     + " ".join(f"'{w(o)}'" for o in objs) + pgo_link +
                     f" -framework UIKit -framework Foundation -framework Metal -framework QuartzCore"
                     f" -framework AudioToolbox -framework AVFAudio -framework GameController"
                     f" -framework CoreGraphics -o '{w(app / app_name)}'")
        r = devenv.run_wsl(None, script="\n".join(lines), capture_output=True, text=True, errors="replace")
        if r.returncode != 0:
            (Path(out) / f"ios-{arch}-build.stdout.txt").write_text(r.stdout, encoding="utf-8")
            (Path(out) / f"ios-{arch}-build.stderr.txt").write_text(r.stderr, encoding="utf-8")
            err = [l for l in r.stderr.splitlines() if "localhost" not in l]
            if arch == "arm64e" and any("INVALID relocation" in l for l in err):
                print("[ios] arm64e skipped: ld64.lld does not support signed-pointer relocations")
                shutil.rmtree(app.parents[1], ignore_errors=True)
                continue
            print(r.stdout[-3000:] + "\n".join(err)[-6000:])
            raise SystemExit(f"iOS {arch} build failed")
        plist = (ROOT / "host" / "ios" / "Info.plist.in").read_text(encoding="utf-8")
        # CFBundleVersion carries the build time, so an installed payload can be
        # identified through the installation service even if install never reports back.
        build_version = time.strftime("%Y%m%d.%H%M%S")
        for k, v in {"EXECUTABLE": app_name, "BUNDLE_ID": bundle_id, "NAME": app_name,
                     "MIN_OS": IOS_MIN, "BUILD": build_version}.items():
            plist = plist.replace(f"@{k}@", v)
        (app / "Info.plist").write_text(plist, encoding="utf-8")
        for src, dst in resources:
            target = app / dst
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(src, target)
        ipa = Path(out) / f"{app_name}-{arch}.ipa"
        with zipfile.ZipFile(ipa, "w", zipfile.ZIP_DEFLATED) as z:
            for f in sorted(app.rglob("*")):
                if not f.is_file():
                    continue
                info = zipfile.ZipInfo(str(f.relative_to(app.parents[1])).replace("\\", "/"))
                info.external_attr = (0o755 if f.name == app_name else 0o644) << 16
                info.compress_type = zipfile.ZIP_DEFLATED
                z.writestr(info, f.read_bytes())
        print(f"[ios] {ipa.name}  {ipa.stat().st_size} bytes")
        ipas.append(ipa)
    return ipas
