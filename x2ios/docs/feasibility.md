# Feasibility assessment (first assessed 2026-10-30, reassessed 2026-10-31)

Subject: the original plan (a separate document, not included in this repository) and this project's goal of "general x86 -> arm64e"; since 2026-10-30 the subjects of study are limited to The Witness and Sekiro.
Evidence labels: **measured** = run on this machine; **upstream's claim** = what the source project says itself; **inferred** = a judgement, to be verified.

## Conclusions (2026-10-31)

| Goal | Feasibility | In one sentence |
|---|---|---|
| General Win64 AOT toolchain + iOS runtime | high (verified) | M1/M2 passed their gates; a commercial DX11 game reaches its main loop with full HLE, with no game-specific code in the runtime layer |
| The Witness playable on the Windows host | medium-high | the CPU and OS layers work; graphics/audio/input backends are missing, with clear routes for each |
| The Witness playable on iPad | medium | as above, plus three unmeasured items: the Metal backend, iOS memory order and the memory limit |
| Sekiro (the exe from the install directory) | very low -> changed 2026-11-15 | the code section of the file scanned then was not in instruction form; the input the profile now locks has an ordinary `.text`, and static AOT has reached the title screen; see the update below |
| "General" = any x86 program with zero manual work | not feasible (in theory) | unchanged: every program still needs a round of "run -> fill general gaps" |

## Reassessment (2026-10-31)

### The Witness: how far it has come

Full HLE (the same code for host and iOS), measured on the Windows host:

- Reaches the game's main loop: creates the D3D11 device and swap chain, loads the shader cache, loads the world (49,491 entities), then presents continuously; at about 65 s it stops at the next unimplemented interface, `MoveFileExW` (inferred to be the save being written). Measured: `profiles/witness/build.py run` and the measurement script below.
- All 30-odd stopping points on the way were general gaps (Win32/D3D11/DirectSound semantics, function recovery, lifter instructions, setjmp, module base conflicts), all fixed in `tools/`, `runtime/`, `os/`, `graphics/`, `audio/`, without a single game-specific rule. This is the most direct evidence for the "general mechanisms + per-game feedback" route.
- Size (measured): the main module has 16,595 generated entries, 284 MB of generated C, and a 103 MB x86-64 host program; the extra modules Ansel and Bink are lifted with it. 1,377 static `RECOMP_TODO`s, concentrated in the CRT's AVX/FMA paths that cpuid never selects.

### Performance (measured, host i5-14600KF, MSVC /O2)

| Measurement | Result |
|---|---|
| xxhsum benchmark, scalar integer (XXH32 / XXH64) | lifted runs at 1/4.7 and 1/5.2 of native (2.07 vs 9.63 GiB/s; 3.62 vs 18.87 GiB/s) |
| xxhsum benchmark, SIMD (XXH128) | 1/26 (1.27 vs 33.7 GiB/s). Native takes AVX2, while the lifted version follows cpuid to SSE2 only and emulates XMM lane by lane in C; both factors add up |
| Witness main loop, vsync at 1000 Hz (barely waiting), null graphics backend | steady about 93 fps (about 10.7 ms/frame), 1.9 cores on average |
| Witness, 60 Hz | steady 60 fps, 1.4 cores on average |
| Witness memory | peak working set 1.09 GiB (the null backend does not keep the contents of GPU-only resources) |

Reading:

- The scalar overhead of lifted code is about 5x, at the upper end of the first assessment's "2-5x"; SIMD-heavy code is clearly worse (measured).
- Witness's CPU side has headroom to 93 fps on the PC. The M5's single-core performance is in the same class as this PC or above (inferred, not measured), so the CPU side has room for 60 fps on iPad; but a real graphics backend adds the cost of D3D11->Metal translation, and the x86 host is TSO by nature while the iPad is not (see below).
- Room for optimization (inferred): lazy flag computation, NEON vectors for XMM instead of lane-by-lane C, register allocation in hot functions; all general work at the lifter level.

### Remaining risks, by impact

1. **Graphics backend (the most work)**: D3D11 -> Metal state mapping plus DXBC -> MSL. Witness's 2,025 shaders are all precompiled DXBC and can all be translated offline at build time (for example through an open-source DXBC -> SPIR-V -> MSL chain, licenses to be checked), which fits the "no JIT" constraint; Metal compiling MSL at run time is GPU code and not subject to that constraint (inferred, to be confirmed on the device).
2. **Memory order (a correctness risk)**: lifted code gets TSO for free on the x86 host, while ordinary loads and stores are no longer ordered on iPad; Witness has several worker threads. The `lock` prefix is already atomic, but ordinary loads and stores in lock-free code that rely on TSO may go wrong. Needs multithreaded stress tests on iPad, and acquire/release on ordinary guest accesses if necessary (at a performance cost). Not measured.
3. **iOS memory limit and address space**: a 1 GiB working set plus real texture memory may need the increased-memory-limit entitlement; fixing images at `0x140000000`/`0x190000000` was verified on iPad in M2 with one image (measured); several images are untested.
4. **Input and audio**: a USER32 input backend, XInput HLE, DirectSound mixing out to the host; a moderate amount of work on a settled route.
5. **Unchecked errors in the game log**: several resource loading failures have not been compared with the native log yet (see the Witness notes).

### Sekiro: the static route does not work on this input

`sekiro.exe` from the install directory (read-only scan, measured, sha256 prefix `637aca527538c0ec`, 68,005,144 bytes):

- `.text` is 0x291bc47 bytes with **an entropy of 8.00 throughout**; the entry point lies in the executable `.bind` section (entropy 7.96). So the code section on disk is not in instruction form and exists only after code at the entry expands it at run time. The first assessment's "`.text` entropy 6.45, no wholesale encryption" came from another exe and does not hold for this input.
- Impact: static lifting can only see the expanding code itself, not the game's code. By this project's principle (code that only appears at run time goes to the interpreter; nothing is reconstructed at build time), all 41 MB of game code would fall to the interpreter, one to two orders of magnitude slower than AOT: unplayable.
- The rest (25 imported DLLs, including FMOD Ex, Oodle, Bink, and D3DCompiler/D3DX for compiling shaders at run time) stands as in the first assessment, but all of it comes after the previous point.
- Conclusion: Sekiro is no longer a near-term target of this project. The toolchain's value does not depend on it.
- **Update (2026-11-15)**: the scan above was of the file with sha256 prefix `637aca52...`. The `sekiro.exe` that [profile.toml](../profiles/sekiro/profile.toml) now locks (1.6.0.0, sha256 prefix `10f08e80...`) has a `.text` entropy of 6.45 with the entry in `.text` (measured), so static lifting sees the game's code. Taking static AOT on this input, the Windows host reaches `Present frame 3000` within 180 s and the iPad shows the title screen; the current state and open items are in [the Sekiro notes](../profiles/sekiro/README.md#status-2026-11-15).

### Recommendations

1. Take The Witness as the main line for a complete port: on the Windows host connect graphics (the Metal backend can be verified on macOS/iPad first; the Windows host can use the same front end with a debugging backend), input and audio in turn, then move to iPad.
2. Run the current null-backend Witness on iPad as early as possible, to answer the three unmeasured items: memory order, the memory limit and multi-image layout. None of them needs a graphics backend.
3. Treat lifter performance as separate work (lazy flags, NEON for XMM), tracked with the xxhsum benchmark.
4. For a second game, pick a DX9/DX11 game whose code section is ordinary instructions on disk, to test the coverage of the general layers.

## Material from the first assessment (2026-10-30)

The first assessment's text is kept below as a historical record; where it conflicts with the above, the above holds.

### M0 first round of verification (2026-10-30)

Details and commits are in `upstream/upstream.lock.toml`.

| Finding | Evidence | Effect on the plan |
|---|---|---|
| The repositories and two papers the plan cites **all exist** and are recently active; McSema was archived in 2022 | measured (GitHub API, arXiv API) | the sources are credible |
| pcrecomp 64-bit: mostly SSE2, x87/MMX emit `RECOMP_TODO`, **no AVX**; the function catalog needs IDA; Win64 imports are **forwarded to real Windows** | measured (reading source and README) | CPU lifting is reusable; **there is no Win64 API layer at all off Windows**, which we must build or port from Wine: the largest engineering block |
| Sekiro, 5000 functions / 210k instructions sampled: **AVX 0**, SSE 8.8%, x87 0.01%, MMX ~0; about 9.7M instructions estimated for the whole program | measured (capstone sampling of `.pdata` functions) | the instruction set matches pcrecomp's coverage; about 2.7x the size of Battle Pods (3.6M). Note: only functions covered by `.pdata` were counted; protected code may not be among them |
| 7 of the 227,847 `.pdata` entries fall in the `.interpr` section | measured | `.interpr` holds normal functions with unwind information, not plain data |
| On Madeira, DSR **rewrites its own `.text` every frame**; FEX handled 15,000+ self-modifying code events (SMC) in 35 s | upstream's claim (issues #56, #148, #387) | pure static AOT must handle "code rewritten while running": write-protect the guest `.text` -> after a write, match compiled versions by content hash, and go to the interpreter on a miss |
| DS3 (an 87 MB exe, the same engine generation as Sekiro) runs combat at 16-20 fps on Madeira's JIT route (iPhone Air) | upstream's claim (issue #387) | Sekiro probably already runs on the JIT route; AOT's point becomes "no JIT/debugger dependency + performance", with a ready comparison baseline |
| Playport's compatibility list has 49 titles, none from FromSoftware | measured (`site/compatibility/games.json`) | - |
| Theft4 runs signed AOT (PowerPC -> C++) on an M5 iPad | upstream's claim | there is a precedent for "signed AOT + Metal" on the target device |
| NFSU2Recomp: full AOT x86-32 -> C -> arm64 macOS, 119 fps vs 10-15 fps under Wine | upstream's claim | shows the performance gain of x86 AOT; its license forbids distributing derivatives, so it **may only be read, never copied** |
| Elevator / No Bit Left Behind: x86-64 -> AArch64 **fully static, with no runtime fallback**, at the cost of much larger code | measured (arXiv abstracts) | a second option besides the interpreter fallback, suited to local use on regions "whose jumps cannot be resolved"; using it on the whole 41 MB `.text` would most likely be unacceptable in size (inferred) |
| pcrecomp difftest64 fails to compile locally (the upstream harness forgets to copy `eh64.h`) | measured | a small problem; see `docs/failures/2026-10-30-pcrecomp-difftest64.md` |

**M1 technical gate (2026-10-30, measured)**: two of our own Win64 test programs (C: CPU semantics; C++: TLS, FH3 exceptions, multithreading), lifted by pcrecomp (4 patches), run on an M5 iPad as signed arm64 apps, matching native Windows 10/10 and 16/16, with no JIT. On the way 7 upstream defects were fixed, two of which (the `lock` prefix being dropped, intermediate frames not destroyed) would be fatal for real games. Still missing: arm64e (ld64.lld), SEH, FH4, harder TSO stress tests.

**M2 (2026-10-30, measured)**: xxhsum (xxHash v0.8.4, MSVC `/MT` static CRT, importing only kernel32, 4096 functions) matches native Windows byte for byte on 8/8 commands on an M5 iPad. The static CRT's start-up and exit, stdio, error codes and file IO all come from recompiled code, with only kernel32 HLE below. This is the same road a static-CRT program like Sekiro takes. The iOS build takes about 5.5 minutes (20 MB of C, compiled from WSL through /mnt/d).

**M2 (2026-10-30, measured)**: xxhsum (xxHash v0.8.4, MSVC `/MT` static CRT, importing only kernel32, 4096 functions) matches native Windows byte for byte on 8/8 commands on an M5 iPad. The static CRT's start-up and exit, stdio, error codes and file IO all come from recompiled code, with only kernel32 HLE below. This is the same road a static-CRT program like Sekiro takes.

**Revised judgement**:

- The feasibility of the general toolchain part (M1/M2) is unchanged, still high / medium-high.
- Sekiro's bottlenecks rank as: (1) the Win64 API layer (pcrecomp provides none) (2) self-modifying code at run time (there is circumstantial evidence) (3) D3D11/shaders (4) size. CPU instruction semantics are the lowest risk of all.
- The JIT route (Madeira/Playport) probably already runs FromSoftware games of the same generation; it is worth running as a comparison baseline in M0, to answer first "what is this game's ceiling on iPad".

## What the plan document got right

- AOT + a read-only interpreter fallback is the only realistic form under iOS's no-JIT constraint.
- (module, RVA) addressing, merging static and dynamic traces, differential testing, the M1 technical gate and the stop conditions are all right.
- Levels of evidence, pinned upstream commits, license isolation.

### 1. Self-modifying code at run time (the biggest unknown)

Read-only scan of sekiro.exe (**measured**):

- `.text` is 0x291bc47 bytes (about 41 MB); per 1 MB block the entropy is in the normal range for code (6.45 overall); no wholesale encryption.
- There are unusual sections: `.interpr` (executable, about 48 KB, with 7 functions carrying unwind information) and `.bind` (executable, entropy 7.96, i.e. encrypted or compressed data).
- PC versions of this FromSoftware generation rewrite their own code at run time (**inferred**, community consensus; on Madeira the same-generation DSR gives circumstantial evidence of rewriting `.text` every frame, see the verification table above). Typical signs: code self-checks, small stretches of code rewritten at run time, indirect control flow.

Impact:

- Self-checks read the original bytes; as long as the original PE image is mapped whole as data, the statically translated code itself need not trigger them (**inferred**).
- Code decrypted or rewritten only at run time is invisible to static lifting and can only fall to the interpreter or be filled in from dynamic traces. In quantity, the performance is unacceptable.
- Code generated or rewritten while running can only be obtained at run time; this project's approach is to let the interpreter execute such code from its original bytes, with no reconstruction of any kind at build time.

### 2. Input

- Take the sekiro.exe of the install directory as the baseline and lock its hash;
- existing files may have been altered, and different exes make traces, coverage and diagnosis irreproducible.

### 3. Third-party DLLs are x86 too

25 DLLs are imported (**measured**). System DLLs are implemented by the os/win64 layer; but `fmodex64`, `fmod_event64`, `bink2w64`, `oo2core_6_win64`, `steam_api64` and `amd_ags_x64` are x86 binaries shipped with the game, to be either recompiled with it (multiple modules) or replaced with native implementations (FMOD Ex 4.x is old and has no ready iOS build; Bink/Oodle have ARM builds but are commercial middleware). The general toolchain must support multiple modules from the start.

### 3. Third-party DLLs are x86 too

25 DLLs are imported (**measured**). System DLLs are implemented by the os/win64 layer; but `fmodex64`, `fmod_event64`, `bink2w64`, `oo2core_6_win64`, `steam_api64` and `amd_ags_x64` are x86 binaries shipped with the game, to be either recompiled with it (multiple modules) or replaced with native implementations (FMOD Ex 4.x is old and has no ready iOS build; Bink/Oodle have ARM builds but are commercial middleware). The general toolchain must support multiple modules from the start.

### 4. Shaders compiled at run time

`D3DCOMPILER_43.dll` and `d3dx11_43.dll` are imported, as well as `d3d9.dll`, `DINPUT8.dll`, `XINPUT1_3.dll` (**measured**). If the game calls D3DCompile on HLSL source at run time, every HLSL/DXBC it uses must be converted to MSL offline on the PC and looked up by hash, since iOS has no HLSL compiler.

### 5. Size

227,847 function entries in `.pdata` (**measured**). From experience each x86 instruction expands to several lines of C, so generated code may reach several GB, and compiling needs splitting, parallelism and caching; the final Mach-O's `__TEXT` may exceed 100 MB or more (**inferred**). This is a "slow" problem, not an "impossible" one.

### 6. Memory order

x86 is TSO, ARM weakly ordered. The conservative approach puts acquire/release on every access: correct but slow; on macOS Rosetta uses the hardware TSO bit, and whether third-party iOS apps can use it is unknown (**inferred**: most likely not). The cost of the conservative mode needs measuring in M1.

### 7. iOS platform constraints

- A 64-bit guest address space and several GB of memory may need the extended-virtual-addressing and increased-memory-limit entitlements; whether a free certificate can get them, and whether sideloading allows them, needs measuring.
- arm64e: how third-party arm64e loads changes with OS versions (**inferred**), so an arm64 slice is kept (decision 0002). Local LLVM 22 on Windows already emits arm64e PAC instructions (**measured**).

### 8. Maturity of the upstream projects

Their existence and basic capabilities were verified on 2026-10-30; see "M0 first round of verification" above. Each project's performance figures are still **upstream's claims** and not conclusions until reproduced. The architecture should not bet on any one upstream.

## Performance intuition (inferred)

- An M5 core is far stronger than Sekiro's minimum-spec i3-2100, so there is plenty of CPU headroom; C lifting with registers in a memory structure typically costs 2-5x, which may still be enough.
- An interpreter is one to two orders of magnitude slower than AOT, and a hot path falling into the interpreter is unplayable, so "how much code is decrypted at run time, and is it on the hot path" decides the outcome directly.
- On the GPU side, the cost of D3D11->Metal state translation and first-compile stutter of shaders are more likely bottlenecks than raw GPU power.

## Suggested order of work

1. **M0**: verify the upstreams; generate a manifest from the installed exe; work out items 1 and 4 above on Sekiro first (read-only analysis), since they decide whether Sekiro continues.
2. **M1**: our own Win64 test programs + ABI contract tests, run signed on iPad without JIT. This is the whole project's technical gate, independent of Sekiro.
3. **M2**: full AOT of an open-source Win64 program with source (compiled ourselves, with symbols to compare against), polishing function recovery and the Win32 layer.
4. **M3**: a small commercial DX9/DX11 game without strong protection.
5. Then back to Sekiro. If item 1 shows that code decrypted at run time is common on hot paths, Sekiro should drop to a long-term goal, with the project's focus on the general toolchain.

Also, "general" should cover x86-32 from the start (many older Windows games are 32-bit); decoding and CPU state are already designed to be shared by 32 and 64 bit.
