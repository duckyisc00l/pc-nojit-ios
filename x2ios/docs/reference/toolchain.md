# Toolchain

### arm64e linking reports `INVALID relocation has invalid width of 8 bytes`

- Symptom: when ld64.lld links arm64e, every function pointer in `__DATA,__const` reports this error
- Cause: ld64.lld (LLVM 22) does not support `ARM64_RELOC_AUTHENTICATED_POINTER`
- Fix: worked around for now by producing only the arm64 slice; see [failures/2026-10-30-arm64e-lld-auth-reloc.md](../failures/2026-10-30-arm64e-lld-auth-reloc.md)
- Found in: the M1 test program (`tests/m1`)

### MSVC reports "newline in constant" for source files with Chinese comments

- Symptom: `error C2001: newline in constant`, and many `warning C4819`
- Cause: by default MSVC reads source files in the system code page 936 (GBK), and UTF-8 Chinese text breaks string constants apart
- Fix: every cl command gets `/utf-8`
- Found in: the M1 test program (`tests/m1`)

### Commands passed to bash through wsl.exe lose variables and get their paths rewritten

- Symptom: in WSL `$VAR` becomes empty, or `/home/...` becomes `C:/Program Files/Git/home/...`
- Cause: Git Bash rewrites arguments that look like POSIX paths; from the Windows command line through wsl.exe to bash, quoting is parsed in several layers
- Fix: `run_wsl` in `tools/devenv.py` writes the command into a temporary script and has WSL run the script file; from Git Bash add `MSYS_NO_PATHCONV=1`
- Found in: environment setup; `tools/ipad.py pull ... /Documents/x2_log.txt` gets rewritten too, reporting `AfcFileNotFoundError ... C:/Program Files/Git/Documents/...`

### Upstream files edited with Python turn patches into whole-file replacements

- Symptom: `git diff` shows the whole file deleted and added again, and the patch runs to thousands of lines
- Cause: on Windows `Path.write_text` writes in text mode, turning `\n` into `\r\n`
- Fix: scripts use `write_bytes(s.encode())`. Patches are made one by one as local commits in `build/upstream/<name>`, and a new patch is exported as the increment of `git diff HEAD`
- Found in: M1 second batch

### `tools/ipad.py` fails to launch: `FBSApplicationLibrary returned nil`

- Symptom: `Request to launch dev.x2ios.m2 failed`, with the underlying error `Application info provider (FBSApplicationLibrary) returned nil`
- Cause: an iPhone and an iPad were both connected over USB; with no device specified the iPhone was chosen, while the app was installed on the iPad (`Drag-Sign-Install.ps1` always uses the iPad's UDID)
- Fix: `tools/ipad.py` chooses the iPad by default when several devices are connected and prints the chosen device's model; `--udid` or `X2_UDID` can name another device
- Found in: M2

### `tools/ipad.py` fails to launch: `FBSApplicationLibrary returned nil`

- Symptom: `Request to launch dev.x2ios.m2 failed`, with the underlying error `Application info provider (FBSApplicationLibrary) returned nil`
- Cause: an iPhone and an iPad were both connected over USB; with no device specified the iPhone was chosen, while the app was installed on the iPad (`Drag-Sign-Install.ps1` always uses the iPad's UDID)
- Fix: `tools/ipad.py` chooses the iPad by default when several devices are connected and prints the chosen device's model; `--udid` or `X2_UDID` can name another device. The principle: every device operation names its device explicitly rather than relying on automatic choice (also written into the local environment index and the toolkit's documentation)
- Found in: M2

### `abort()` exits silently with `0xc0000409` on the Windows host

- Symptom: `[run] exit 0xc0000409`, with no x2 output at all on stderr.
- Cause: MSVC's `abort()` raises SIGABRT and then goes through `__fastfail`, bypassing `SetUnhandledExceptionFilter`, so the existing crash report is never printed. Measured: running the Witness host.
- Fix: `runtime/pcrecomp/x2_pcrecomp.c` installs a SIGABRT handler on Windows too, printing the same guest rip, registers and last 32 dispatch targets as for a crash. Since then aborts in `RECOMP_TODO` and HLE can be traced to a guest function.
- Found in: [Witness](../../profiles/witness/README.md).

### iOS generated code compiled for the A15 instruction set

- Background: the two target devices are an SE3 (A15) and an iPad (M5); the iOS compile used only generic arm64 with `-O2`.
- Change: the iOS compile in `tools/x2build.py` adds `-mcpu=apple-a15` (lost when the repository was recovered, restored 2026-11-17). Object files of generated code are cached by modification time without comparing compile options, so after changing compile options delete `build/<game>/ios-obj-<arch>/` and build again.
- Measured (2026-11-03, iPad M5, Witness opening scene, 60 s of observation): about 13.8-14.1 fps after a full rebuild, against about 12.7-13.6 fps before in the same scene; a small gain that overlaps the measurement noise. Devices older than the A15 are no longer supported.
- Found in: [Witness performance](../../profiles/witness/README.md#current-stopping-point-2026-11-03).

### iOS generated function and data compile units use different optimization levels

- Symptom: all generated code compiled at `-O0`. The huge embedded PE byte arrays needed to save compile resources, so the function compile units used the same level too, and at run time the unoptimized C lifting result executed.
- Measured (WSL, LLVM 22, `-target arm64-apple-ios26.0`): one generated function compile unit of about 3.1 MB compiled alone at `-O0`, `-O1` and `-O1 -fno-inline-functions` gives `__text` of 891,192, 1,341,312 and 539,540 bytes by `llvm-size -m`, taking about 1.85, 9.77 and 4.21 s. This reflects unit size and compile cost; actual execution speed has to be measured.
- Implementation: `profiles/sekiro/build.py ios` turns optimization on for generated function compile units by default; other compile options, resources and the module layout stay as in the original build. `--no-optimize-aot` restores the comparison build. The compile command enters the check records of incremental objects, so switching the option recompiles the affected objects.
- Follow-up (measured, 2026-11-17, reading assembly): `-fno-inline-functions` also stopped the small `static inline` functions in `cpu64.h` / `x2_memory.h` from inlining. Sekiro's `0x1411AB400` (1160 guest instructions), compiled alone, has 394 `bl`: `wr32` 44, `flags_sub` 36, `flags_logicz` 29, `rd64` 28, `wr64` 26 and so on, so every guest memory access and every flag computation was a real function call. With `-O2 -finline-hint-functions` instead (inlining only functions marked inline; generated functions still do not inline into each other) the same function has only 16 `bl` left (calls and dispatch). For the whole unit (`recomp_funcs_0194.c`) compile time goes 4.2 -> 10.5 s, peak memory 380 -> 436 MB, `__text` 0.61 -> 1.27 MB. It is now the default for generated function units.
- Found in: [Sekiro's level performance baseline](../../profiles/sekiro/README.md#level-performance-baseline-2026-11-16).

### iOS incremental compiles do not track headers

- Symptom: after changing `cpu64.h`, `x2_memory.h` or `x2_eh.h` and building again, objects of generated code were not recompiled, and old and new objects were linked together with different macros and function signatures (for example, after `x2_eh_enter`'s parameters changed, old objects called it with the old parameters).
- Cause (measured, reading `tools/x2build.py`): `ios_build`'s incremental check compared only the compile command and the `.c` file's time and size, and still accepted an old stamp format recording only the command line.
- Fix: the stamp includes a digest of the times and sizes of `build/upstream/pcrecomp/runtime/recomp64_cpu/*.h` and `runtime/pcrecomp/*.h`, and the old stamp format is no longer accepted. When those headers change, every object recompiles. Objects of host sources (`graphics`, `os`, `host`, `audio`, `runtime/include`) also carry a digest of every `.h` in those directories (added 2026-11-17): an enum change in `x2_perf.h` changed the size of `x2_perf_gpu` while the source of `d3d11.c` did not change, so it was not recompiled and the two sides disagreed on the structure's layout. Generated code does not include these headers and is not affected.
- Found in: Sekiro performance work (2026-11-17).

### iOS build: extra modules still link old objects after lifting again

- Symptom: after changing the module layout and lifting again, the iPad still reports `module load failed ...: cannot map at the preferred base 0x300000000` with the old address; with more than two extra modules, linking reports `ld64.lld: error: duplicate symbol: L_0001700...`, both from `module.o`.
- Cause (measured, reading `tools/x2build.py`): `ios_build`'s incremental check looks only at each source file's own time and size, and objects go into one directory named after the source file. An extra module's source is a unity file holding only `#include`s: when the included generated code changes, the unity file itself does not, so nothing recompiles; and every module's unity file was called `module.c`, so the objects overwrote each other.
- Fix: `ios_module_sources` names them by tag (`module_<tag>.c`, `descriptor_<tag>.c`) and writes a digest of the included files' times and sizes into a comment at the top of the unity file, so the unity content changes whenever the generated code does.
- Found in: [Sekiro](../../profiles/sekiro/README.md#sound-and-cutscene-video).
