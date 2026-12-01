# Agent handbook

The process for an AI agent porting a PC program. Each step's products go into that game's profile and notes; general findings go into [docs/reference](../reference/README.md).

| Step | What to do | Products | Status |
|---|---|---|---|
| 01 Survey | Read the PE: sections, imports, `.pdata`, TLS, debug directory (build ID), protection traits, instruction set distribution | the build entry in `profiles/<name>/profile.toml`, "Known facts" in the notes | done once by hand (sekiro); tool to write |
| 02 Function recovery | `.pdata` + relocations + RTTI/vtables + dynamic traces, scoring the catalog | function catalog (`build/`, never committed) | to write |
| 03 Lifting and differential testing | lift -> C; `tests/isa` differential tests, which must mask undefined flags | generated code (`build/`), differential reports | the flow runs in `tests/m1/build_m1.py`; handbook to write |
| 04 Bring-up | Run on the host first (x86-64 Windows is itself the oracle), then on iPad | start-up logs, failure records | to write |
| 05 Graphics | D3D11 -> Metal, offline shader conversion | shader caches (never committed) | to write |
| 06 Debugging | symptom index -> reference entry -> root cause | reference entries | to write |
| 07 Development loop | which games to re-test after changing a general layer, and how to report | - | to write |

## Summary of the rules (in full in [AGENTS.md](../../AGENTS.md))

- Where a general fix is possible, make no game-specific rule; game-specific rules go only in the profile.
- Find the root cause before changing anything; a change that only hides a symptom must state why and be marked unresolved.
- A fixed address holds only on the build (PDB GUID + age) it was found in.
- Local commands always go through `python tools/devenv.py msvc|wsl -- ...`, not hand-built cmd/PowerShell lines.
