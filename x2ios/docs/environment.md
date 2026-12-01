# Local environment (measured 2026-10-30)

The machine-wide index is the local environment index; this page records only the parts this project uses and what was found.

Take-over check (2026-10-30, measured): the command `python` points to Python 3.10.11; the project needs 3.13, so `python` (3.13.14, with pefile / capstone) is used. `python -B -X utf8 -c "import sys; print(sys.executable, sys.version)"` checks the current interpreter. Drivers using `tomllib` fail with `ModuleNotFoundError` under 3.10.

## Windows host (x86-64, also the oracle for instruction semantics)

| Component | Version / path | Finding |
|---|---|---|
| LLVM | 22.1.8, `C:\Program Files\LLVM\bin` (with clang-cl, ld64.lld, lld-link, llvm-objdump, llvm-mca, lldb) | `-target arm64e-apple-ios` emits PAC instructions (`braaz`), measured |
| MSVC | VS 2022 BT, 14.44.35207 (also 14.29) | needs the VsDevCmd environment |
| CMake / Ninja | 3.31.6-msvc6; Ninja is in BT's `CommonExtensions\Microsoft\CMake\Ninja`, not on Git Bash's PATH | |
| Python | 3.13.14; capstone and pefile installed; unicorn, lief, keystone, iced-x86, pytest **not** installed | install when needed |
| Rust | 1.98.0 | not used for now |
| Git | 2.55.0 | |
| Disk | 184G free on D:, 550G on C: | generated C and objects can reach GBs; keep them in `build/` |

## WSL Ubuntu-24.04 (iOS cross-compiling)

- Reuses a builder environment at `/home/builder/nxnative-builder-env`: LLVM 22.1.8 (clang, ld.lld, ld64.lld), `sdks/source/iPhoneOS26.0.sdk` (tbd files include arm64e), measured.
- Running LLVM needs `LD_LIBRARY_PATH=$E/llvm22/usr/lib/x86_64-linux-gnu:$E/llvm22/usr/lib/llvm-22/lib`.
- The system has cmake, gcc, python3; **no** ninja or qemu-user.
- Calling `wsl ... bash /mnt/...` from Git Bash needs `MSYS_NO_PATHCONV=1`, or paths are rewritten.
- WSL prints a warning at start-up that the localhost proxy is not mirrored; it can be ignored.

## Devices and signing

- Target device: iPad Pro M5 (iPadOS 26/27). Signing, installing and wireless debugging go through `<sideload-toolkit>` (zsign, pymobiledevice3, iloader-cli).
- Unverified: how third-party arm64e slices load on the target OS, and whether the extended-virtual-addressing / increased-memory-limit entitlements are usable with a free certificate.
