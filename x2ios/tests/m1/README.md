# M1 technical gate

Goal: our own Win64 test program goes through lift -> C -> signing and runs on iPad, without JIT, with output identical to the native Windows run.

```bash
python tools/upstream_sync.py pcrecomp      # pinned commit + patches applied
python tests/m1/build_m1.py --guest a all   # native → catalog → lift → host → ios
python tests/m1/build_m1.py --guest b all   # second batch: C++ / TLS / threads
# Sign and install (installs on the device): Drag-Sign-Install.ps1 build/m1/X2M1-arm64.ipa
# Verify on the device (in Git Bash add MSYS_NO_PATHCONV=1):
#   <pymobiledevice3 venv>/python.exe tools/ipad.py run dev.x2ios.m1 /Documents/x2_log.txt
```

| Stage | What it does | Products (build/m1/) |
|---|---|---|
| native | MSVC compiles the CRT-less `guest/m1_guest.c` and `x2host.dll` and runs them natively | `m1_guest.exe`, `expected.txt` (oracle) |
| catalog | Takes the true function boundaries from the PDB and runs disasm64 for comparison | `funcs.txt` |
| lift | Patched pcrecomp generate64, with the PE embedded as data | `gen/` |
| host | Compiles and runs the recompiled code on Windows x86-64 (`X2_PORTABLE_SEG`) and compares with the oracle | `m1_host.exe` |
| ios | Cross-compiles arm64 in WSL (arm64e on a best-effort basis) + the `host/ios` app shell, and packages an unsigned IPA | `X2M1-arm64.ipa` |

## Coverage

First batch covers: integers and flags, 128-bit multiply and divide, bit operations (bsf/bsr/bswap/popcnt/double-precision shifts), dense switch jump tables, function pointer tables and vtable-like indirect calls, recursion, scalar/packed SSE floating point and packed integers, `rep stos/movs`, lock atomics, guest->host->guest callbacks, Win64 floating-point arguments (xmm1).

Second batch (guest b, `m1b_guest.cpp` + `tls_support.c`, importing kernel32 / vcruntime140 / x2host): static TLS (template initial values, zero fill, per-thread isolation), TLS callbacks (counts of process attach and thread attach/detach), FH3 C++ exceptions (destructors of intermediate frames, catch by reference, catch by value, nested non-matching handlers, `catch(...)`, `throw;` inside catch), CreateThread/WaitFor*/GetExitCodeThread, an atomic `lock` counter over 4 threads, a message-passing memory order test.

Not covered yet: SEH (`__try/__except`), FH4 exception tables, destruction of local objects in a catch block when an exception escapes it, waits with finite timeouts, harder memory order stress tests.

## Status (2026-10-30)

- host: 10/10 match the oracle (measured)
- iOS arm64: **10/10 PASS on an M5 iPad (iPadOS 27.0.1)** (measured, 2026-10-30, twice in a row). Signing and installing use zsign + Ad Hoc (`Drag-Sign-Install.ps1`, USB); launching and reading logs use `tools/ipad.py run dev.x2ios.m1 /Documents/x2_log.txt`. The preferred base 0x140000000 can be mapped on the device
- guest b: host 16/16; **16/16 PASS on the M5 iPad, 3 times in a row** (measured, 2026-10-30). The message-passing test read no stale data on ARM over 3x20000 rounds, but every round has a handshake and the reordering window is tiny, so **this does not show the TSO problem is absent**
- iOS arm64e: not supported by the linker; see [docs/failures/2026-10-30-arm64e-lld-auth-reloc.md](../../docs/failures/2026-10-30-arm64e-lld-auth-reloc.md)
