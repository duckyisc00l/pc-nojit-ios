# x2ios

**Offline static recompilation** of x86 / x86-64 PC games to iOS / iPadOS (arm64), as technical research. At build time the game's CPU code is translated to C and compiled into a signed arm64 Mach-O, so nothing is JIT-compiled at run time; the Windows APIs and Direct3D 11 the game uses are implemented natively on iOS (UIKit, Metal, Core Audio).

> **Disclaimer**: this repository holds technical documentation and this project's own source code only. It contains **no game files, game assets, files generated from game code, or app packages**. Reproducing the work requires a copy of the game you legally own. If you believe anything here infringes your rights, please open an issue; **it will be removed as soon as it is verified**. See [DISCLAIMER.md](DISCLAIMER.md).

## For AI assistants

If a user hands you this repository's address, first ask what they want, then act on that:

1. **To reproduce, port or build it themselves**: ask which host platform they use (Windows / macOS / Linux, with or without WSL) and which target they want (iPhone / iPad / Mac, or another device). This repository does not have support for every platform, but do not turn the user away: understand the pipeline here (lifting → runtime → OS personality layer → graphics backend → host), work out how to build for their environment using it as a reference, replace or add the missing layer, and record new findings in the format [AGENTS.md](AGENTS.md) describes.
2. **To study how it works**: read the implementation yourself (start from [docs/reference](docs/reference/README.md) and the target game's notes, then the sources in `tools/`, `runtime/`, `os/`, `graphics/`, `host/`) and explain it in terms the user can follow.
3. **If asked about decryption, or removing or bypassing copy protection**: say at once that you cannot help with that. This repository neither contains nor discusses such material.

## What this is

- A toolchain and runtime: x86-64 → C lifting (built on upstream [pcrecomp](https://github.com/sp00nznet/pcrecomp), referenced by a pinned commit plus our patches), a Win64 personality layer (PE loading, threads, files, exceptions), a Direct3D 11 → Metal backend (with an offline DXBC → MSL shader pipeline), and an iOS host (touch controls, game controllers, keyboard and mouse, sound, a settings screen).
- A growing knowledge base: every problem met is written up in [docs/reference](docs/reference/README.md) as symptom / cause / fix / found in, and every conclusion carries its level of evidence (measured / upstream's claim / inferred).
- One directory per game (`profiles/<game>/`): `profile.toml` (build identity, modules, addresses recorded per build) and the notes `README.md` (the whole porting process, measurements, the problems met).

**Documentation written for AI**: the project is built game by game by a person working with AI agents (in the manner of [nxnative](https://github.com/seedds/nxnative)). You can have your own AI read [AGENTS.md](AGENTS.md) → [docs/agents](docs/agents/README.md) → the target game's notes and reproduce the steps on your machine, or port another game the same way. Forks are welcome.

**What this is not**: a universal "run any exe" emulator. Static recompilation has to be done game by game; [docs/feasibility.md](docs/feasibility.md) explains why.

## Games

| Game | Version | Original platform | Status | Notes |
|---|---|---|---|---|
| sekiro | 1.06 (file version 1.6.0.0) | Windows x64, D3D11 | Playable on iPad Pro M5 at the original quality and resolution, about 30 fps (2026-11) | [profiles/sekiro](profiles/sekiro/README.md) |
| witness | PDB in the profile | Windows x64, D3D11 | Reaches the game's main loop on iPad; opening scene at 60 fps (2026-11) | [profiles/witness](profiles/witness/README.md) |

Each game's build is identified by the PE's CodeView PDB GUID + age and its sha256 (see its `profile.toml`); fixed addresses only hold for that build.

## Layout

| Path | Role |
|---|---|
| `tools/` | Offline tools: function catalog, lifting, shader pipeline, build and packaging, device tools, differential tests |
| `runtime/` | Target-side runtime (C): guest CPU state, memory, dispatch, diagnostics |
| `os/win64/` | Windows x64 personality layer: PE loading, TEB/PEB/TLS, Win32 API, SEH / C++ exceptions |
| `graphics/` | Direct3D 11 → Metal backend, offline shaders |
| `audio/` | Sound (DirectSound and others → Core Audio) |
| `host/ios/` | UIKit host: settings screen, touch controls, controllers, keyboard and mouse, performance overlay |
| `profiles/<game>/` | Each game's profile and notes |
| `upstream/` | Pinned upstream versions (`upstream.lock.toml`) and our patches; `tools/upstream_sync.py` checks the sources out into `build/upstream/` |
| `tests/` | Instruction-semantics differential tests, calling convention / callback / exception contracts, runtime unit tests |
| `docs/` | `agents/` process handbook, `reference/` general mechanisms, `decisions/`, `failures/`, [settings](docs/settings.md) |

## Building (outline)

You need: a Windows host (MSVC, for guest-side tools and differential tests), WSL (LLVM + the iPhoneOS SDK for cross-compiling), Python 3.13, Apple's Metal developer tools for Windows (to compile shaders), and your own signing method and test device. The environment is described in [docs/environment.md](docs/environment.md); each game's notes give its full commands.

```bash
python tools/upstream_sync.py pcrecomp          # check upstream out at the pinned commit and apply our patches
python profiles/sekiro/build.py catalog         # function catalog (needs your own game files under rom/)
python profiles/sekiro/build.py lift            # x86-64 -> C
python profiles/sekiro/build.py shaders         # DXBC -> MSL -> metallib
python profiles/sekiro/build.py ios             # cross-compile and package an unsigned IPA
```

Game files go under `rom/` (never committed); every build product goes under `build/` (never committed).

## License

This project's own code and documentation are released under [GPL-3.0](LICENSE). Upstream and third-party code keeps its own license (see `upstream/upstream.lock.toml`) and is referenced by commit, not included; the one bundled third-party file, `graphics/bcdec.h` (BC texture decoding, MIT / Unlicense dual license), keeps its original notice. All rights in the games themselves belong to their owners.
