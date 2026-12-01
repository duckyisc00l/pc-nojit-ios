"""Line-by-line translation of the public tree (see tools/export_public.py).

The working tree is Chinese and the public tree English.  A staged file is translated by
replacing each line that holds CJK text, so code and layout stay byte-identical:

  py tools/translate_lines.py extract <out.txt> <public tree> <path>...   # CJK lines left to translate
  py tools/translate_lines.py apply <public tree> <in.txt>   # write the translated lines back
  py tools/translate_lines.py anchors <public tree>          # fix Markdown links to renamed headings

Both text files hold blocks of a header line "@@ <path>:<line number>" followed by exactly one
line of text.  Both start each file from its staged copy (build/export_stage), except that lines the
stage left unchanged since the last translation (build/export_state/base) keep their English text;
`apply` replaces the listed lines, refuses a file that would still hold CJK text, and records the original headings
so `anchors` can rewrite '#<old anchor>' in links across the public tree to the new ones.
"""
import json
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
STAGE = ROOT / "build" / "export_stage"
BASE = ROOT / "build" / "export_state" / "base"
HEADINGS = ROOT / "build" / "export_state" / "headings.json"
CJK = re.compile("[%s-%s%s-%s%s-%s%s-%s]" % tuple(map(chr, (0x3000, 0x30FF, 0x3400, 0x4DBF, 0x4E00, 0x9FFF, 0xFF00, 0xFFEF))))
HEADER = re.compile(r"^@@ (.+):(\d+)$")


def read_blocks(path):
    blocks, lines = {}, Path(path).read_text(encoding="utf-8").split("\n")
    i = 0
    while i < len(lines):
        m = HEADER.match(lines[i])
        if not m:
            if lines[i].strip():
                raise SystemExit(f"{path}:{i + 1}: expected '@@ <path>:<line>'")
            i += 1
            continue
        if i + 1 >= len(lines):
            raise SystemExit(f"{path}:{i + 1}: header without a text line")
        blocks.setdefault(m.group(1), {})[int(m.group(2))] = lines[i + 1]
        i += 2
    return blocks


def start(rel, dest):
    """The lines a translation of rel starts from.  If the public file is an earlier translation
    of the base snapshot (same line count), lines the stage left unchanged keep their English text
    and only new or changed lines come from the stage; otherwise every line comes from the stage."""
    import difflib
    new = (STAGE / rel).read_text(encoding="utf-8").split("\n")
    base, out = BASE / rel, Path(dest) / rel
    if not base.exists() or not out.exists():
        return new
    old = base.read_text(encoding="utf-8").split("\n")
    eng = out.read_text(encoding="utf-8").split("\n")
    if len(old) != len(eng):
        return new
    merged = list(new)
    for tag, i1, i2, j1, j2 in difflib.SequenceMatcher(None, old, new, autojunk=False).get_opcodes():
        if tag == "equal":
            merged[j1:j2] = eng[i1:i2]
    return merged


def extract(out, dest, rels):
    parts = []
    for rel in rels:
        for n, line in enumerate(start(rel, dest), 1):
            if CJK.search(line):
                parts.append(f"@@ {rel}:{n}\n{line}\n")
    Path(out).write_text("".join(parts), encoding="utf-8", newline="\n")
    print(f"{len(parts)} lines from {len(rels)} files -> {out}")


def slug(heading):
    """GitHub's heading anchor: lower case, punctuation dropped, spaces to '-'."""
    text = re.sub(r"^#+\s*", "", heading).strip().lower()
    text = re.sub(r"[^\w\- ]", "", text, flags=re.UNICODE)
    return text.replace(" ", "-")


def apply(dest, path):
    dest = Path(dest)
    heads = json.loads(HEADINGS.read_text(encoding="utf-8")) if HEADINGS.exists() else {}
    for rel, repl in read_blocks(path).items():
        src = start(rel, dest)
        renamed = heads.setdefault(rel, {})
        for n, text in repl.items():
            if not 1 <= n <= len(src) or not CJK.search(src[n - 1]):
                raise SystemExit(f"{rel}:{n}: not a CJK line left to translate")
            if src[n - 1].lstrip().startswith("#") and rel.endswith(".md") and text.lstrip().startswith("#"):
                renamed[slug(src[n - 1])] = slug(text)
            src[n - 1] = text
        # Anchors in links still name the old headings until `anchors` runs.
        left = [i + 1 for i, l in enumerate(src) if CJK.search(LINK.sub("", l))]
        if left:
            raise SystemExit(f"{rel}: lines {left[:10]} still hold CJK text")
        out = dest / rel
        out.parent.mkdir(parents=True, exist_ok=True)
        out.write_text("\n".join(src), encoding="utf-8", newline="\n")
        print(f"translated {rel} ({len(repl)} lines)")
    HEADINGS.parent.mkdir(parents=True, exist_ok=True)
    HEADINGS.write_text(json.dumps(heads, ensure_ascii=False, indent=0), encoding="utf-8", newline="\n")


LINK = re.compile(r"\]\(([^)#\s]*)#([^)\s]+)\)")


def anchors(dest):
    dest = Path(dest)
    heads = json.loads(HEADINGS.read_text(encoding="utf-8")) if HEADINGS.exists() else {}
    fixed, missing = 0, []
    for md in sorted(dest.rglob("*.md")):
        if ".git" in md.relative_to(dest).parts:
            continue
        text = md.read_text(encoding="utf-8")

        def sub(m):
            nonlocal fixed
            target = m.group(1)
            rel = md.relative_to(dest).as_posix() if not target else \
                (md.parent / target).resolve().relative_to(dest.resolve()).as_posix()
            old = m.group(2)
            new = heads.get(rel, {}).get(old)
            if new and new != old:
                fixed += 1
                return f"]({target}#{new})"
            if CJK.search(old) and target:
                # The heading no longer exists in the target (sections lost when the working tree was
                # recovered); keep the link to the file.
                missing.append(f"{md.relative_to(dest)}: #{old}")
                return f"]({target})"
            if CJK.search(old):
                missing.append(f"{md.relative_to(dest)}: #{old} (same file, left as is)")
            return m.group(0)
        new_text = LINK.sub(sub, text)
        if new_text != text:
            md.write_text(new_text, encoding="utf-8", newline="\n")
    for m in missing:
        print(f"unresolved anchor: {m}")
    print(f"{fixed} anchors rewritten, {len(missing)} unresolved (cross-file ones now link to the file only)")


if __name__ == "__main__":
    if len(sys.argv) < 3:
        raise SystemExit(__doc__)
    cmd = sys.argv[1]
    if cmd == "extract":
        extract(sys.argv[2], sys.argv[3], sys.argv[4:])
    elif cmd == "apply":
        apply(sys.argv[2], sys.argv[3])
    elif cmd == "anchors":
        anchors(sys.argv[2])
    else:
        raise SystemExit(__doc__)
