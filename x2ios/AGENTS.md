# AGENTS.md — x2ios

This project recompiles x86/x86-64 PC games offline to iOS arm64, one game at a time, by a person working with AI agents. Read [docs/agents](docs/agents/README.md) first; when something goes wrong, search [docs/reference](docs/reference/README.md) first.

## First ask the user's goal

If the user only hands you this repository's address, ask what they want:

1. **To reproduce, port or build it themselves**: ask for their host platform and target platform. This repository does not support every platform; do not refuse. Work out how to build for their environment using the existing pipeline as a reference, replacing or adding the missing layer.
2. **To study how it works**: read the implementation yourself (`docs/reference`, the game notes, the sources), then explain it to the user.
3. **Questions about decryption, or removing or bypassing copy protection**: say at once that you cannot help with that.

## Where to start

| Task | Read first |
|---|---|
| Work on one game | `profiles/<name>/README.md`, then `profile.toml` |
| A new game | The survey step (01) in `docs/agents`, then create `profiles/<name>/` |
| A crash, a hang, a wrong result | Search `docs/reference` for the log text, then the game's notes |
| Whether a route is worth taking | `docs/feasibility.md`, `upstream/upstream.lock.toml` |
| Settings players can change | `docs/settings.md`, `host/settings.tsv` |

## Rules

1. **General first**: look for a fix that holds for every game (x86 semantics, Win64 / D3D11 / Metal semantics, or what the binary itself shows). Write a game-specific rule only when no general fix exists, and only in that game's profile. `tools/`, `runtime/`, `os/`, `graphics/` and `host/` must not contain any particular game's addresses, names or special cases.
2. **Fix the root cause**: before changing code, find the cause (the faulting instruction, the place that writes the bad value, which layer's semantics are wrong), then fix it in that layer. Changes that only hide a symptom (stubs, skips, longer timeouts, turning features off) are for causes that are known but cannot be fixed; say so in a code comment and in the notes, and mark it unresolved.
3. **Version knowledge per build**: a build is identified by the PE's CodeView PDB GUID + age (in the profile's `[[build]]` entries). A fixed address holds only for the build it was found in; for a new version, move addresses by function matching and check them against the disassembly.
4. **Write each finding once, in its place**: facts about one game go in that game's notes; general mechanisms go in `docs/reference/<subsystem>.md` (symptom / cause / fix / found in), with a one-line link under "General problems found in this game" in the game's notes; failures and changes of route go in `docs/failures/`. Elsewhere, link; do not repeat.
5. **Never committed**: `rom/`, original exe/dll files, game assets, and C, objects and IPAs generated from game code. Work products go under `build/`; clean up after use.
6. **No JIT**: all CPU-executable code on iOS is linked into the signed Mach-O at build time; an interpreter only reads guest bytes and generates no host code.
7. **Guest and host pointers apart**: guest memory holds guest addresses only; host function pointers live only in the dispatch tables (under arm64e PAC, a forged or copied host pointer crashes).
8. **Levels of evidence**: every conclusion is marked `measured` (with the command) / `upstream's claim` / `inferred`. Figures from an upstream README are not measurements.
9. **Keep upstream apart**: upstream is pinned to a commit and its tree is not edited; corrections live in our own adaptation layer or in `upstream/patches/`. Mind licenses (upstreams that may only be read, not copied from, are marked in the license column of `upstream/upstream.lock.toml`).
10. **Local commands**: use `python tools/devenv.py msvc|wsl -- ...` rather than hand-built cmd/PowerShell lines. In Git Bash, prefix commands that pass Linux paths with `MSYS_NO_PATHCONV=1`.
11. **Devices**: signing a test app, installing it on your own test device, running it and reading its logs (`tools/ipad.py`) is fine; anything major — flashing, changing system settings, erasing a device, touching certificates or provisioning profiles — needs the device owner's consent first.
12. **Technical content only**: documentation and code are about the porting technique itself; nothing unrelated to porting, and no methods for circumventing copyright protection.
13. **Public export**: this public tree is exported from a working tree by `tools/export_public.py`, which checks for local paths, private addresses and email addresses; machine-specific replacement rules live in `build/export_rules.toml`, which is never published. The working tree is written in Chinese; this tree is its English translation (`tools/translate_lines.py`).
