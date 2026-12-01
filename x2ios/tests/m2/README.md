# M2: full AOT of xxhsum

Goal: take a real Win64 program with source to compare against all the way through "lift -> C -> signed iPad app", with output byte-identical to native Windows.

- Program: `xxhsum` from xxHash v0.8.4 (the command line is GPLv2, the library BSD; generated code and binaries stay in `build/m2`, never committed)
- Compiled with MSVC 19.44 `/O2 /MT`, static CRT, `/GS` on by default. Like Sekiro it imports only kernel32 (103 functions)
- Size: 4096 functions (PDB 3865 | disasm64 2258), 11 compile units, 20 MB of C, 0 lifting errors, 307 `RECOMP_TODO` (all in AVX/SSE4 branches cpuid never selects)

```bash
python tools/upstream_sync.py pcrecomp xxhash
python tests/m2/build_m2.py all          # native → catalog → lift → host → ios
# Sign and install (always on the iPad): Drag-Sign-Install.ps1 build/m2/X2M2-arm64.ipa
# Run on the device (the iPad is chosen by default when several devices are connected): <pymobiledevice3 venv>/python.exe tools/ipad.py run dev.x2ios.m2 /Documents/x2_log.txt
```

## Tests

16 deterministically generated test files (xorshift64, implemented once in Python and once in C), sized to cover every length branch of XXH32/64/XXH3 (0 bytes to about 1 MB). 8 commands, each a fresh guest process (the image reloaded), comparing the raw bytes of stdout and stderr and the exit code:

`-V`, `-H0`, `-H1`, `-H2`, `-H3` (each over the 16 files), `--tag -H3`, `-c sums_h1.xxh`, `missing.bin` (the error message goes through the CRT's strerror, exit code 1).

## Status (2026-10-30, measured)

- host: 8/8 byte-identical
- **M5 iPad (arm64): 8/8 byte-identical**
- arm64e: not supported by the linker (as in M1)
- The iOS build takes about 5.5 minutes (20 MB of C, compiled from WSL through /mnt/d, 16 in parallel)

## What this step forced into being

- The kernel32 layer of `os/win64`: heaps, FLS/TLS, critical sections, SLists, code pages (UTF-8), modules (only the main image; every other DLL is treated as absent), files and standard handles, time and time zone (UTC), a minimal PEB
- pcrecomp patch 0005: `pmuludq` (the core of XXH3's SSE2 accumulator, 296 sites), and `pmulhuw`'s int32 overflow
- cpuid reports only the instruction sets the lifter implements (SSE2/SSE3/POPCNT); otherwise the CRT picks SSE4.2/AVX paths
- Crash diagnostics: on a host crash, print the guest rip, registers and the last 32 dispatch targets
- `tools/x2build.py`: the build steps every program shares
