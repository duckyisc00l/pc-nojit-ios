"""Exports the public tree: documentation and this project's own source, no game files.

  py tools/export_public.py sync <public tree> [--rules <local rules file>]
  py tools/export_public.py diff <path>            # what changed in a source since its translation
  py tools/export_public.py done <public tree> <path>...   # after translating those files

The working tree is written in Chinese; the public tree is English and keeps its own translation.
`sync` first stages a scrubbed copy into build/export_stage:
  - INCLUDE below: docs, tools, runtime, os, graphics, host, audio, tests, profiles (notes, profile.toml,
    build and bench scripts), upstream lock file and our patches to upstream;
  - files under publish/ (written in English) replace or add files at the same path: README, DISCLAIMER,
    the public AGENTS.md, LICENSE.
Never staged: rom/, build/, upstream source trees (fetched by tools/upstream_sync.py at the pinned commit),
game binaries, generated C, objects, IPAs (EXCLUDE_SUFFIXES).
The rules file (TOML, default build/export_rules.toml, not exported) lists text replacements for
machine-specific strings, e.g. a local interpreter path or a LAN prefix:
  [[replace]]
  from = "C:\\Users\\me\\python.exe"
  to = "python"
Every staged text file is checked for what a public tree must not carry: drive paths other than C:,
WSL drive paths, user profile paths, private IPv4 addresses and email addresses; a hit stops the export.

Then the public tree is brought up to the stage.  A staged file without CJK text is copied as it is.  A
file with CJK text keeps its English version until its staged source changes; new and changed ones are
listed (build/export_state/pending.txt) for translation, and `done` records a translated file against
the staged source it was made from (build/export_state/base/).  Files no longer staged are removed.  The
public tree's .git directory is never touched.
"""
import argparse
import re
import shutil
import sys
import tomllib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
INCLUDE = ["docs", "tools", "runtime", "os", "graphics", "host", "audio", "cmake", "tests", "scripts",
           "profiles", "titles", "upstream/upstream.lock.toml", "upstream/patches",
           "CMakeLists.txt", "CMakePresets.json", "pyproject.toml", ".gitignore"]
EXCLUDE_DIRS = {"__pycache__", ".venv", "generated", "build", "rom"}
# Working-tree records about project administration rather than technique (where a test's input files came
# from, before the inputs were settled); they explain nothing a reader needs to reproduce the work.
EXCLUDE_FILES = {"docs/failures/2026-10-30-input-provenance-steam.md"}
EXCLUDE_SUFFIXES = {".exe", ".dll", ".pdb", ".ipa", ".o", ".obj", ".a", ".lib", ".so", ".dylib", ".metallib",
                    ".air", ".pack", ".profraw", ".profdata", ".bin", ".pyc"}
TEXT_SUFFIXES = {".md", ".py", ".c", ".h", ".m", ".mm", ".metal", ".toml", ".json", ".tsv", ".txt", ".cmake",
                 ".in", ".plist", ".ps1", ".sh", ".cpp", ".hpp", ".yml", ".yaml", ".gitignore", ".patch", ".hlsl",
                 ".glsl", ".s", ".cfg", ".ini", ".csv", ".bat", ".cmd", ""}
CHECKS = [
    # C: paths are system install locations or the guest's emulated drive; other drives are this machine's.
    ("local drive path", re.compile(r"(?<![A-Za-z0-9])[D-Zd-z]:[\\/](?![\\/])")),
    ("WSL drive path", re.compile(r"/mnt/[d-z]/")),
    ("user profile path", re.compile(r"(?i)\b(?:Users|home)[\\/](?!<|\$|%|builder\b|runner\b)[A-Za-z0-9._-]+[\\/]")),
    ("private IPv4 address", re.compile(r"\b(?:10|172\.(?:1[6-9]|2\d|3[01])|192\.168)\.\d{1,3}\.\d{1,3}\b")),
    ("email address", re.compile(r"\b[A-Za-z0-9._%+-]+@[A-Za-z0-9.-]+\.[A-Za-z]{2,}\b")),
]
# A check may name a line it is wrong about (an example in prose); such lines carry this marker.
ALLOW_MARK = "export-public: allow"


def wanted(path: Path) -> bool:
    rel = path.relative_to(ROOT)
    return not (set(rel.parts) & EXCLUDE_DIRS) and path.suffix.lower() not in EXCLUDE_SUFFIXES         and rel.as_posix() not in EXCLUDE_FILES


def copy_tree(dest: Path):
    for entry in INCLUDE:
        src = ROOT / entry
        if not src.exists():
            continue
        files = [src] if src.is_file() else sorted(p for p in src.rglob("*") if p.is_file())
        for f in files:
            if wanted(f):
                target = dest / f.relative_to(ROOT)
                target.parent.mkdir(parents=True, exist_ok=True)
                shutil.copy2(f, target)
    overlay = ROOT / "publish"
    for f in sorted(p for p in overlay.rglob("*") if p.is_file()):
        target = dest / f.relative_to(overlay)
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(f, target)


def is_text(path: Path) -> bool:
    return path.suffix.lower() in TEXT_SUFFIXES or path.name in ("LICENSE", "AGENTS.md")


def rewrite(dest: Path, rules):
    for f in dest.rglob("*"):
        if not f.is_file() or ".git" in f.relative_to(dest).parts or not is_text(f):
            continue
        try:
            text = f.read_bytes().decode("utf-8")   # bytes: read_text would hide CRLF
        except UnicodeDecodeError:
            continue
        # The public tree is LF throughout; some working-tree files are CRLF.
        new = text.replace("\r\n", "\n")
        for r in rules:
            new = new.replace(r["from"], r["to"])
        if new != text:
            f.write_text(new, encoding="utf-8", newline="\n")


def check(dest: Path) -> list[str]:
    hits = []
    for f in sorted(dest.rglob("*")):
        if not f.is_file() or ".git" in f.relative_to(dest).parts:
            continue
        if not is_text(f):
            hits.append(f"{f.relative_to(dest)}: binary file in the public tree")
            continue
        try:
            lines = f.read_text(encoding="utf-8").splitlines()
        except UnicodeDecodeError:
            hits.append(f"{f.relative_to(dest)}: not UTF-8 text")
            continue
        for n, line in enumerate(lines, 1):
            if ALLOW_MARK in line:
                continue
            for name, rx in CHECKS:
                m = rx.search(line)
                if m:
                    hits.append(f"{f.relative_to(dest)}:{n}: {name}: {m.group(0)!r}")
    return hits


CJK = re.compile("[%s-%s%s-%s%s-%s%s-%s]" % tuple(map(chr, (0x3000, 0x30FF, 0x3400, 0x4DBF, 0x4E00, 0x9FFF, 0xFF00, 0xFFEF))))
STAGE = ROOT / "build" / "export_stage"   # the scrubbed copy of what goes out, in the working tree's language
BASE = ROOT / "build" / "export_state" / "base"   # per file: the staged text the public file was last made from


def files_of(top: Path):
    return {p.relative_to(top).as_posix(): p for p in top.rglob("*")
            if p.is_file() and ".git" not in p.relative_to(top).parts}


def has_cjk(path: Path) -> bool:
    try:
        return bool(CJK.search(path.read_text(encoding="utf-8")))
    except UnicodeDecodeError:
        return False


def stage(rules_path):
    rules = tomllib.loads(Path(rules_path).read_text(encoding="utf-8")).get("replace", []) if Path(rules_path).exists() else []
    if STAGE.exists():
        shutil.rmtree(STAGE)
    STAGE.mkdir(parents=True)
    copy_tree(STAGE)
    rewrite(STAGE, rules)
    hits = check(STAGE)
    for h in hits:
        print(h)
    print(f"staged {len(files_of(STAGE))} files in {STAGE}; {len(hits)} problems")
    return not hits


def sync(dest: Path):
    """Brings dest up to the stage.  A file without CJK text goes out as it is.  A file
    with CJK text is the translator's: its public (English) version stays until its staged
    source changes, and is then listed for translation (`diff` shows what changed)."""
    staged, public = files_of(STAGE), files_of(dest)
    copied, pending = [], []
    for rel, src in sorted(staged.items()):
        base, out = BASE / rel, dest / rel
        if not has_cjk(src):
            if not out.exists() or out.read_bytes() != src.read_bytes():
                out.parent.mkdir(parents=True, exist_ok=True)
                shutil.copy2(src, out)
                copied.append(rel)
            base.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(src, base)
        elif not base.exists() or not out.exists():
            pending.append(("new", rel))
        elif base.read_bytes() != src.read_bytes():
            pending.append(("changed", rel))
    removed = [rel for rel in public if rel not in staged]
    for rel in removed:
        (dest / rel).unlink()
        if (BASE / rel).exists():
            (BASE / rel).unlink()
    cjk = [rel for rel, p in files_of(dest).items() if has_cjk(p)]
    for kind, rel in pending:
        print(f"translate ({kind}): {rel}")
    for rel in cjk:
        print(f"CJK text in the public tree: {rel}")
    print(f"{len(copied)} copied, {len(removed)} removed, {len(pending)} to translate, {len(cjk)} public files with CJK text")
    (ROOT / "build" / "export_state").mkdir(parents=True, exist_ok=True)
    (ROOT / "build" / "export_state" / "pending.txt").write_text(
        "".join(f"{k}\t{r}\n" for k, r in pending), encoding="utf-8", newline="\n")
    return not pending and not cjk


def done(dest: Path, rels):
    """Records that the public versions of rels are translations of the current stage."""
    for rel in rels:
        src, out = STAGE / rel, dest / rel
        if not src.exists() or not out.exists():
            raise SystemExit(f"{rel}: not in both the stage and {dest}")
        if has_cjk(out):
            raise SystemExit(f"{rel}: the public file still has CJK text")
        hits = check_file(out, rel)
        if hits:
            raise SystemExit("\n".join(hits))
        (BASE / rel).parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(src, BASE / rel)
        print(f"done: {rel}")


def check_file(path: Path, rel: str):
    hits = []
    for n, line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
        if ALLOW_MARK in line:
            continue
        for name, rx in CHECKS:
            m = rx.search(line)
            if m:
                hits.append(f"{rel}:{n}: {name}: {m.group(0)!r}")
    return hits


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("stage", help="copy and scrub into build/export_stage")
    p.add_argument("--rules", default=str(ROOT / "build" / "export_rules.toml"))
    p = sub.add_parser("sync", help="stage, then bring the public tree up to it")
    p.add_argument("dest")
    p.add_argument("--rules", default=str(ROOT / "build" / "export_rules.toml"))
    p = sub.add_parser("done", help="record translated files as up to date")
    p.add_argument("dest")
    p.add_argument("paths", nargs="+")
    p = sub.add_parser("diff", help="what changed in a staged source since its translation")
    p.add_argument("path")
    a = ap.parse_args()
    if a.cmd == "stage":
        sys.exit(0 if stage(a.rules) else 1)
    if a.cmd == "diff":
        import difflib
        sys.stdout.reconfigure(encoding="utf-8")
        old = (BASE / a.path).read_text(encoding="utf-8").splitlines() if (BASE / a.path).exists() else []
        new = (STAGE / a.path).read_text(encoding="utf-8").splitlines()
        sys.stdout.writelines(l + "\n" for l in difflib.unified_diff(old, new, "translated-from", "now", lineterm=""))
        return
    dest = Path(a.dest).resolve()
    if dest == ROOT or ROOT in dest.parents:
        raise SystemExit("the destination must be outside the working tree")
    if a.cmd == "done":
        done(dest, a.paths)
        return
    if not stage(a.rules):
        sys.exit(1)
    dest.mkdir(parents=True, exist_ok=True)
    sys.exit(0 if sync(dest) else 1)


if __name__ == "__main__":
    main()
