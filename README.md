# pc-nojit-ios

Goal: run Windows PC games on a stock iPhone **with no JIT** (no StikDebug, no TrollStore), installed with SideStore / Sideloadly / LiveContainer.

Keep this repo **private**: game files and anything generated from them must never be published.

## How it works

1. **Ahead of time, on GitHub (Windows runner):** the game's x86-64 code is translated to C (lifting), using [x2ios](https://github.com/zephyr7030/x2ios) and its patched [pcrecomp](https://github.com/sp00nznet/pcrecomp).
2. **On GitHub (macOS runner):** that C is compiled into a normal, signed-able arm64 iPhone app together with x2ios's Windows layer (`os/win64`), Direct3D 11 → Metal backend and iOS host.
3. **On the phone:** the game runs as ordinary app code. Nothing is generated at run time, so no JIT is needed.
4. **Safety net:** code the translation missed used to stop the game (`x2_unresolved_hook` aborted). `x2ios/runtime/interp/x2_interp.c` is a no-JIT x86-64 **interpreter** behind that hook (decoding with [Zydis](https://github.com/zyantific/zydis), MIT, in `third_party/`). It uses the same `cpu64.h` helpers as the lifted code, supports C++ exceptions through interpreted frames, and writes each address it ran to `Documents/x2_interp_targets.txt` so the next build can translate it.

## Milestones

| Step | What | Status |
|---|---|---|
| P1 | x2ios's M1 test programs (C and C++) lifted on GitHub Windows, built on GitHub macOS, PASS in the iPhone Simulator | done: 10/10 and 16/16 (measured, workflow m1-proof) |
| P2 | an open-source Windows program (x2ios M2, xxhsum) the same way | |
| P3 | interpreter fallback: deliberately leave functions out of lifting, the program still passes | done: with X2_INTERP_FORCE=1 (every function interpreted) both still PASS, incl. SSE, threads, TLS and C++ exceptions (measured, workflow m1-proof) |
| P4 | one automatic per-game pipeline: drop a game's folder on a `data` release, get an IPA | |
| P5 | a small real DX11 game reaching its menu in the Simulator | |

## Layout

- `x2ios/`: vendored copy of x2ios at commit `ab5d9f1d8e7ea35e1059b635d6bb8d87353935d4` (GPL-3.0, see `x2ios/LICENSE`). Only change: `tools/devenv.py` finds Visual Studio with vswhere on GitHub runners.
- `ci/mac_ios.py`: builds lifted output into a Simulator app or an unsigned IPA with Xcode's clang.
- `ci/sim_run.sh`: runs an app in the Simulator and saves its log and a screenshot.
- `.github/workflows/m1.yml`: milestone P1. Results are pushed to branches `r-m1-a` / `r-m1-b`.

## Licence

GPL-3.0 (inherited from x2ios). All rights in games belong to their owners.
