"""Check the upstreams in upstream.lock.toml out into build/upstream/<name>, pinned to the locked commit, then apply the patches in order.

Usage: python tools/upstream_sync.py <name> [...]
Patches live in upstream/patches/<name>/*.patch (sorted by file name); each is applied as one local commit.
Changes in the checkout are reset; a new patch is made in the checkout and exported with git diff HEAD.
"""
import subprocess
import sys
import tomllib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
LOCK = ROOT / "upstream" / "upstream.lock.toml"


def git(*args, cwd=None):
    subprocess.run(["git", "-c", "core.autocrlf=false", *args], cwd=cwd, check=True)


def sync(name):
    entry = tomllib.loads(LOCK.read_text(encoding="utf-8"))[name]
    dest = ROOT / "build" / "upstream" / name
    if not (dest / ".git").exists():
        dest.parent.mkdir(parents=True, exist_ok=True)
        git("init", "-q", str(dest))
        git("remote", "add", "origin", entry["url"], cwd=dest)
    git("fetch", "-q", "--depth", "1", "origin", entry["commit"], cwd=dest)
    git("checkout", "-q", "--force", entry["commit"], cwd=dest)
    git("clean", "-qfdx", cwd=dest)
    patches = sorted((ROOT / "upstream" / "patches" / name).glob("*.patch"))
    for p in patches:
        # one local commit per patch: a new patch is the increment of git diff HEAD
        git("apply", "--whitespace=nowarn", str(p), cwd=dest)
        git("add", "-A", cwd=dest)
        git("-c", "user.name=x2ios", "-c", "user.email=x2ios@local", "commit", "-q", "-m", p.stem, cwd=dest)
    print(f"{name}: {entry['commit'][:12]} + {len(patches)} patches -> {dest}")


if __name__ == "__main__":
    sys.stdout.reconfigure(encoding="utf-8")
    for n in sys.argv[1:] or ["pcrecomp"]:
        sync(n)
