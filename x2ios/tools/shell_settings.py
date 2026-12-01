"""Writes an app's settings list (x2/launcher.json) for the iOS shell.

Rows come from host/settings.tsv (generic), then from the game profile's [shell] table:
  [shell.defaults]  VARIABLE = "value"   replaces a row's tested default
  [[shell.setting]] variable, kind, values, default, section, label, note   adds a row of the game's own
The host reads the list in host/ios/x2_launcher.m.  Usage:
  py tools/shell_settings.py [--profile profiles/<game>/profile.toml] --out <launcher.json>
"""
import argparse
import json
import re
import tomllib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
KINDS = ("toggle", "choice", "range")


def parse_row(variable, kind, values, default, section, label, note, where):
    if not re.fullmatch(r"X2_[A-Z0-9_]+", variable):
        raise SystemExit(f"{where}: variable {variable!r} is not X2_<NAME>")
    if kind not in KINDS:
        raise SystemExit(f"{where}: kind {kind!r} is not one of {KINDS}")
    row = {"env": variable, "kind": kind, "section": section, "label": label,
           "note": "" if note in ("", "-") else note, "default": str(default)}
    if kind == "toggle":
        on, _, off = values.partition("/")
        if not on or not off:
            raise SystemExit(f"{where}: toggle values must be <on>/<off>")
        row["on"], row["off"] = on, off
        ok = row["default"] in (on, off)
    elif kind == "choice":
        row["options"] = [list(o.split("=", 1)) for o in values.split(",")]
        if any(len(o) != 2 for o in row["options"]):
            raise SystemExit(f"{where}: choice values must be value=label,...")
        ok = row["default"] in (o[0] for o in row["options"])
    else:
        lo, hi, step = (float(x) for x in values.split(":"))
        row["min"], row["max"], row["step"] = lo, hi, step
        ok = lo <= float(row["default"]) <= hi
    if not ok:
        raise SystemExit(f"{where}: default {row['default']!r} is not one of the values")
    return row


def build(profile=None):
    rows = []
    for n, line in enumerate((ROOT / "host" / "settings.tsv").read_text(encoding="utf-8").splitlines(), 1):
        if not line.strip() or line.startswith("#"):
            continue
        cols = line.split("\t")
        if len(cols) != 7:
            raise SystemExit(f"host/settings.tsv:{n}: expected 7 tab-separated columns, got {len(cols)}")
        rows.append(parse_row(*cols, where=f"host/settings.tsv:{n}"))
    shell = tomllib.loads(Path(profile).read_text(encoding="utf-8")).get("shell", {}) if profile else {}
    for i, s in enumerate(shell.get("setting", [])):
        rows.append(parse_row(s["variable"], s["kind"], s["values"], s["default"], s["section"], s["label"],
                              s.get("note", ""), where=f"{profile} [[shell.setting]] #{i + 1}"))
    by_env = {r["env"]: r for r in rows}
    for env, value in shell.get("defaults", {}).items():
        if env not in by_env:
            raise SystemExit(f"{profile} [shell.defaults]: {env} is not a setting")
        r = dict(by_env[env], default=str(value))
        parse_row(r["env"], r["kind"], *_values(r), r["default"], r["section"], r["label"], r["note"],
                  where=f"{profile} [shell.defaults] {env}")
        by_env[env].update(default=str(value))
    if len(by_env) != len(rows):
        raise SystemExit("a variable is listed twice")
    return {"schema": 1, "settings": rows}


def _values(r):
    if r["kind"] == "toggle":
        return (f"{r['on']}/{r['off']}",)
    if r["kind"] == "choice":
        return (",".join("=".join(o) for o in r["options"]),)
    return (f"{r['min']}:{r['max']}:{r['step']}",)


def write(out, profile=None):
    data = build(profile)
    Path(out).write_text(json.dumps(data, ensure_ascii=False, indent=1) + "\n", encoding="utf-8")
    return Path(out)


if __name__ == "__main__":
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--profile")
    ap.add_argument("--out", required=True)
    a = ap.parse_args()
    print(write(a.out, a.profile))
