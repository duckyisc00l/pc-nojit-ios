# Handoff (2026-11-17)

Read [AGENTS.md](../AGENTS.md) first (one agent at a time; write notes before context runs out), the [agent handbook](agents/README.md) and your local environment index (each person keeps their own). Each fact is written once, where it is linked; this page gives only entry points, order and commands.

## Current state (evening of 2026-11-16)

- **Sekiro takes static AOT**; on the M5 iPad the level's 3D picture is confirmed, and the optimized compile's improvement of first-frame time and level throughput is verified. iOS now uses the optimized compile of generated functions by default. [Versions, frame rates and retest settings](../profiles/sekiro/README.md#level-performance-baseline-2026-11-16)
- **Shared staging readback is verified**. This round's signed package, per-frame samples and the four-slot write/read order are in [Sekiro's level performance baseline](../profiles/sekiro/README.md#level-performance-baseline-2026-11-16); the general implementation and the WARP/iPad regressions are in [the readback mechanism](reference/graphics.md#where-cpu-readback-waits-come-from).
- The compute shader path is described in [graphics.md: compute shaders and UAVs](reference/graphics.md#compute-shaders-cs-and-uavs). Still missing: GS/HS/DS (87 shaders in all), `DrawInstancedIndirect`, pixel shader UAVs (`OMSetRenderTargetsAndUAVs`; the metadata of 4 shaders is skipped because of it), Append/Consume counters.
- **Start-up time** and level frame rate are measured separately; start-up hot spots are in [the Sekiro notes](../profiles/sekiro/README.md#start-up-time-measured-2026-11-16-ipad-m5-buildsekirostartup_run).
- Today's general fixes (each with an entry in `docs/reference/`): deferred context recording/replay, consistent thread IDs, `DriverCommandLists`, EncodePointer semantics, the vertex format table, texture buffers' `bytesPerRow`, file interfaces (disk space, `SetEndOfFile`, `CopyFile`, `MoveFileEx` and others), the synchronization object table (grown to 1,048,576 entries, a free stack, handles < 2^31), FMOD/Bink as extra AOT modules (sound), `longjmp`/`RtlUnwindEx`.
- Repository state: rebuilt from recovered drafts, **no `.git`**; most check scripts in `tests/abi`, `tools/ios_usb.py` and `profiles/witness/shaders.py` were not recovered. Witness's addresses will change at its next build because the module layout rules changed; not retested. The Windows host `build/sekiro/host.exe` is old and has not been rebuilt from the latest code.

## Performance to-do (from 2026-11-17; the final target is iPhone, so every redundancy must be dealt with; small gains go later but still get done)

After each change, run `tools/ipad_bench.py --config profiles/sekiro/bench.json`, then compare **by picture state** with `py tools/perf_states.py <run directories>... --split 950 --skip-split 45` (in the level the draw count switches randomly between about 700/1200 and the skip count between about 26/64; looking only at the 40 s window of `summary.txt` takes state differences for version differences); alternate control and experiment, at least twice each. Conclusions go into `docs/reference/` and the Sekiro notes. Principle: what can be done at build time does not go into run time; failing that, first launch. Current baseline t37qos (`build/sekiro/X2Sekiro-t37qos-signed.ipa`, equal to the current code, installed on the iPad: about 700 draws 29.6-30.6 ms, high detail about 1240 draws 34.3-35.4 ms; comparisons must alternate installs, each package installed at least twice; t28ts kept for comparison; performance as t20: about 33-35 ms per frame at about 700 draws, about 40.6-40.8 ms at about 1200), the COM object table is lock-free, buffer UAV atomics are fixed (the block flicker is gone), asynchronous replay is off by default; the data of each round is in [the Sekiro notes](../profiles/sekiro/README.md#automated-benchmark-and-cpu-side-optimization-2026-11-17).

Done (2026-11-17): the `tso` memory model (default in `profile.toml`), stack accesses, `getenv` on hot paths, flag liveness, forced inlining of memory accesses with cold diagnostic paths (`X2_WATCH` became the `-DX2_MEMORY_WATCH` compile option), direct mapping of dynamic buffers, a render target view cache, timing, per-object wakeups of synchronization objects, a lock on the file handle table. `relaxed` crashes (not used).

Profiling tools: `X2_HOST_PROFILE=1` (optionally `X2_HOST_PROFILE_DELAY=<seconds>`; the benchmark uses 190) -> `Documents/x2_host_profile.txt` (fetched automatically by `ipad_bench.py`) -> `py tools/host_profile_report.py <file> <app binary> --image X2Sekiro` (the binary comes from the matching signed IPA, `Payload/X2Sekiro.app/X2Sekiro`). `ipad.py crashes <name> <directory>` fetches device crash reports.

CPU (guest code):
1. Writing `c->rip` in every basic block: only for crash diagnostics and sampling profiles; consider writing it only before calls.
2. 9,062 functions still carry local dispatch: 7,430 are C++ functions with try blocks, whose labels could shrink to branch targets plus catch continuations; the rest are unrecognized indirect jumps.
3. Three `tlv_get_addr` calls at the `dispatch()` entry (the diagnostic ring and `t_cpu`; the compiler hoists the address computations to the function start, which conditional writes cannot remove). An attempt with conditional writes was slower for unknown reasons and was reverted; see [the failure record](failures/2026-11-17-dispatch-tls.md); to do it, `dispatch` must not touch thread-local variables at all.
4. Flag writes in `cpu64.h` that do not go through the `_m` mask: `op_shr`/`op_sar`/`op_shl`, `sse_compare`, `bt*` (can be rewritten with the same liveness).
5. The extra modules (Oodle, Bink, FMOD) have not been lifted again with the new lifter (threads at `0x145...`/`0x147...` rank near the top in profiles).
6. Critical sections use Darwin's fair `pthread_mutex` (costly handoffs); evaluate a recursive wrapper around `os_unfair_lock`.

Graphics:
7. Remaining pass breaks: about 60-107 render passes per frame, of which 26-72 really change color targets, about 9 change depth, and about 22 are clears in passes of their own (`X2_DEFER_CLEARS=1` merged about 9.7 of them without a speed-up, to be measured again); every other pass is Load/Store; evaluate DontCare where it can be proven unneeded.
8. Three system work queue threads spend 10-14% each in `iokit_user_client_trap`: find how many command buffers are committed per frame and why (query End commits).
9. Replay: deduplicating encoder state and bindings and the SRV fast path are done ([notes](reference/graphics.md#every-draw-reset-all-encoder-state-and-bindings)), replay 21.7 -> 19.3 ms (about 1200 draws). Remaining: `bind_stage` makes two passes per stage (resolving views, then binding), the 9.5 KB draw packet is copied whole when recorded, and every constant buffer update creates a new version object (`new_version`/`make_current` about 5%). Replay is no longer the bottleneck and comes after the main loop thread.
9b. Register and flag localization and out-of-line unaligned TSO accesses are done (t15, frame time about -3 to -4%, [notes](reference/cpu.md#reads-and-writes-of-the-cpu-structure-make-up-over-a-tenth-of-the-instructions-in-generated-code-register-fields-cannot-stay-in-hardware-registers)). Host sampling of t15 (`build/sekiro/bench/t15-host`, measured): the main loop thread went from 92% busy to 67%, with 31% of its time waiting for an event in `L_000141A5BC80`; the render thread is 59% busy and 40% waiting in the same function, and 52% of its busy time is in `ctx_ExecuteCommandList` (our Metal replay: `draw` 34%, `bind_stage` 16%, `upload` 9.5%, all inclusive). The two threads wait on each other: the bottleneck moved from main-thread computation to the synchronization chain between the two threads.
9c. **First priority now**: shorten the synchronous replay on the render thread. Direction one: `ctx_ExecuteCommandList` only hands the command list to a host encoding thread and returns (first confirm that the data replay reads, dynamic buffers, constant buffer versions, mapped contents, cannot be changed by the guest after the return, or is snapshotted before the handoff). Direction two: keep trimming replay itself (the rest of item 9, plus objc retain/release about 10% and `mach_absolute_time`/`x2_win64_monotonic_ns` about 4%: find who reads the time so often on the replay thread). The synchronization chain of one frame is known (measured with `X2_TRACE_SYNC=1`, `build/sekiro/bench/t16-sync`, see [the Sekiro notes](../profiles/sekiro/README.md#automated-benchmark-and-cpu-side-optimization-2026-11-17)): the main thread releases the recording semaphore about 9 times per frame -> 7 command list recording threads set an event when done -> the render thread waits for that event (about 14 ms/frame) and then replays -> the main thread waits for the render thread's "done" event before the next frame (about 7 ms/frame). So direction one (replay handed to a host thread, `ExecuteCommandList` returning at once) is expected to remove the main thread's wait of about 7 ms; after that the frame time is set by the main thread's own computation (about 24-27 ms).
9c follow-up (2026-11-17): direction one became `X2_ASYNC_REPLAY=1`, measured with no gain, off by default; the real general bottleneck was the COM object table's global lock (about 10,000 waits per frame), now a lock-free lookup (see [graphics.md](reference/graphics.md#the-com-object-tables-global-lock-every-d3d-call-queued)). With the lock gone, replay time grew instead (about 1200 draws 18.9 -> about 27 ms), inferred to be the recording and replay threads competing for cores, to be checked; next, asynchronous replay and the replay thread's core assignment can be reconsidered.
9e. Picture: block flicker and flickering fire and clothing are fixed (the companion buffer of buffer UAV atomics was not bound, [notes](reference/graphics.md#atomics-on-buffer-uavs-wrote-to-an-empty-slot-block-flicker-on-screen-flickering-fire-and-clothing)). Distant scenery vanishing and reappearing in blocks over time: first blamed on the load balancer, corrected after reading the code on the evening of 2026-11-18 (the load balancer only steps down with remote players present); see 9h. To do: the IPA shell settings menu (the profile declares settings -> the shell builds the screen -> three ways to take effect: environment variables / the game's graphics configuration file / parameter overrides), where a load balancer switch would change memory by profile rules after the parameter tables load.
9f. State and next steps on 2026-11-18: host sampling (`build/sekiro/bench/t28-host`) shows **the main loop thread 92% busy, the current bottleneck** (only 5% waiting for the render thread in `L_000141A5BC80`), with the render thread 67% busy. Time is spread over many game functions; the largest self-time hot spots are `dispatch` (3.6%, plus about 1.9% of `tlv_get_addr`, see item 3) and SSE math loops. Packed SSE now uses vector operations ([notes](reference/cpu.md#packed-sse-operations-generated-lane-by-lane-the-compiler-often-cannot-fuse-them-back-into-one-neon-instruction)) with no measurable gain on the device; the noise between two runs is about ±2 ms, larger than single changes gain, so reduce the noise before comparing (for example by locking the load balancer's tier, see 9e, or by looking at the main loop thread's busy time per frame instead). Candidates: (1) XMM localization in leaf functions (feasible with the vector form, to be measured); (2) `dispatch` not touching thread-local variables at all (item 3); (3) keeping the null-address check on guest reads only for addresses without displacement (`[reg+disp]` cannot land exactly on 0); (4) splitting 128-bit SSE reads into two `ldapr` under TSO. Also: the crash in the new area is fixed (several viewports, [notes](reference/graphics.md#several-viewports-and-scissor-rectangles-only-number-0-is-used)); `ipad_bench.py` clears the device's `x2_env.txt` at the end of every run (the automated key script used to be left behind for manual play); long commands get `tools/progress_wait.py`; a full lift takes about 16 minutes and a full iOS compile about 34 minutes; with the device on Wi-Fi use `X2_IPAD_HOST=<iPad's IP>`, and pulling files needs `MSYS_NO_PATHCONV=1`.
9g. Conclusions of the afternoon of 2026-11-18 (each in the reference): (1) QoS on guest threads plus Game Mode is the biggest item of this stage ([ios.md](reference/ios.md#guest-threads-have-no-qos-game-threads-get-scheduled-on-efficiency-cores-and-the-same-package-runs-at-different-speeds-on-two-launches)), and it also cut the noise between two runs from about 3 ms to about 1 ms; the earlier single-install comparisons without QoS (t29-t34, including leaf XMM's -2.4 ms) may all have been affected by per-install tiers; (2) dispatch fast path: dispatch overhead in host sampling 5.5% -> 2.9% (reliable); (3) leaf-function XMM localization, SSE vectorization, LSE2 and PGO show no measurable gain above about 1 ms on the QoS baseline (leaf XMM has not had an on/off comparison on the QoS baseline: `X2_LIFT_LEAF_XMM=0` needs a new lift of about 16 minutes plus a full compile of about 34). Next candidates: use PGO's call edge data to regroup translation units by call graph and allow inlining only at hot call sites (first verify on a hot call chain whether acquire/release accesses block merging register write-backs and reloads); find which code does about 4 million unaligned 64-bit reads per second; the shell settings menu (locking the load balancer no longer makes sense, see 9h). Tools: `tools/progress_wait.py` (wakes long tasks at most every 45 minutes), `X2_DRAW_DIFF`, `X2_TRACE_IO`, `build.py ios --pgo`, `tools/profile_rt.py`; `perf_states.py` gained a `thermal` column.
9h. Evening of 2026-11-18: the save moved to a new place (indoors, with distant scenery outside the windows). (1) New baseline (t37qos, `build/sekiro/bench/s2-a2`, `s2-b`, `s2-b2`, measured before and after reinstalling): about 1900 draws in the normal picture, frames 40.5-41.3 ms, GPU time about 44 ms; here the **GPU is the bottleneck** (at the old place, with about 700 draws, it was the CPU); `s2-a` got stuck at a tutorial pop-up and is not comparable. About 53 tessellation draws per frame are also skipped because HS/DS are not implemented. (2) The distant scenery still vanishes; confirmed that the game's CPU side issues fewer draws (recorded = replayed, no command lists dropped), and occlusion queries (`X2_OCCLUSION_ALL_VISIBLE=1`) and the load balancer were ruled out; details and next steps in "Distant groups vanishing/reappearing" in [the Sekiro notes](../profiles/sekiro/README.md). Needs a comparison with the original PC version at the same place. **Later that evening (unresolved)**: the original PC version does not vanish at the same place (confirmed by the user) -> a porting error. Ruled out one by one: the load balancer, QPC time, FTZ/DAZ, thread count, memory order of stack accesses, decommit (details in that section of the Sekiro notes). Two real errors were fixed on the way: packed floating-point compares wrote only element 0 (upstream lifter, `tools/lift_fixes.py`; the differential test `tools/difftest.py` went from 76 mismatches to 0), and `VirtualFree(MEM_DECOMMIT)` did not zero. The iPad currently has `t46` (with both fixes and the `X2_PEEK`/`X2_QPC_SCALE`/`X2_CPU_COUNT` diagnostic switches). Rebuilt with our own lift transformations off (`t47off`), it vanishes just the same and more (measured 0.41-0.53) -> the error is in the upstream base translation or the runtime. Generated code has been restored to the normal version (lifted again and fully compiled 11-19 00:04). `PulseEvent` was also fixed (it used to equal `SetEvent`, see win64.md); `t48` (`build/sekiro/X2Sekiro-t48-signed.ipa`, installed on the iPad), first run: low state 0.289, high-state frames 41.6 ms, CPU 3.33 cores, the same range as before the fix (measured `build/sekiro/bench/t48-a`), so not the cause either. Next: search upward from the draw entries for the culling code (`X2_PEEK` watching object fields), or extend the differential test to memory-access forms. Not done: per-thread mapping of MXCSR->FPCR (the semantic difference is real, but not the cause this time); CF of `bts r16, r16`; the occasional start-up failure "cannot map at the preferred base 0x140000000" (region `[0x140000000,0x140400000) prot 3 anonymous`, twice in about 25 launches today: `t40-fz-a`, `t45-sc`; find what takes that range first).
9i. 2026-11-19: **the distant-scenery vanishing is fixed** (Metal's visibility counting read 0 for query draws without a pixel shader; a fragment function, `x2_occlusion_count`, now counts by itself; see graphics.md); shaders use `mixed` fast math, and frame time with the distant scenery shown went 41.6 -> about 34 ms. The investigation record follows: the cause of the vanishing was traced to the occlusion query results (the game treats 10 or fewer samples as occluded, and the counts we returned were almost all 0; the old `X2_OCCLUSION_ALL_VISIBLE` reported only 1, an invalid experiment, now changed to report >= 2^20, with which the vanishing no longer appears, measured). Why Metal counted 0 was not fully resolved; progress and next steps are at the end of "Distant groups vanishing/reappearing" in the Sekiro notes. New diagnostics: `X2_PEEK` with multiple levels and `@function` bases, `X2_PEEK_LOG`, `X2_PROBE_QUIET`, `X2_PROBE_CALLERS` (with return value counts), `X2_CALL_HIST`, `X2_OCC_TRACE`, `X2_OCC_DEPTH_ALWAYS`; tools `tools/peek_corr.py`, `tools/probe_callers.py`, `tools/call_hist.py`. Afterwards (t66-t69) it was confirmed that Metal's count result is wrong (82-2,330 pixels should pass geometrically, Metal returns 0), and the guess that constants were changed after encoding did not hold; this question was **paused** in favour of performance (see the open directions at the end of that section of the Sekiro notes). The iPad now has t69 (adding only these environment-switched diagnostics; default behaviour unchanged).
9j. Afternoon of 2026-11-19: (1) textures carry `PixelFormatView` only for typeless formats, GPU busy time about -7.7% (measured by alternating comparison, see [graphics.md](reference/graphics.md#every-texture-carried-the-pixelformatview-usage-render-target-loadstore-moved-at-full-size)); attachment Load/Store of about 730 MB each per frame is still the largest suspect cost on the GPU side (the statistics line `per frame attachment MB`). Next: whether Loads can become DontCare (fully overwritten, just cleared), whether depth can skip its Store after its last use, and `X2_DEFER_CLEARS` measured again at the GPU-bound save. (2) **Measuring caveat**: frame time aligns to the display refresh, so with GPU frames of about 25-33 ms the frame time is always 33.3 ms; judge GPU changes by the busy time of `X2_GPU_PASS_PROFILE=1`, with alternating comparisons. (3) First version of the generic shell (modelled on nxnative's settings screen): `host/settings.tsv` + the profile's `[shell]` -> `tools/shell_settings.py` generates `x2/launcher.json` -> the settings screen in `host/ios/x2_launcher.m` (`X2_LAUNCHER=0` skips it, `X2_SAVED_CHOICES=0` uses the defaults; both added to the benchmark), with the status bar and home indicator hidden; described in [docs/settings.md](settings.md). To do: an in-game menu, the app icon, and the two other ways of taking effect (rewriting the game's graphics configuration file, parameter overrides). (4) Public repository (English): `py tools/export_public.py sync <public repository directory>` first stages a scrubbed copy of the working tree in `build/export_stage` (the English README/AGENTS/DISCLAIMER/LICENSE in `publish/` replace files of the same name, local replacement rules are in `build/export_rules.toml`, `EXCLUDE_FILES` leaves out records unrelated to technique); files without Chinese text are copied as they are, files with Chinese text keep their English translation in the public repository and are listed in `build/export_state/pending.txt` only when their source changes; translation uses `py tools/translate_lines.py extract|apply|anchors` (lines holding Chinese text are replaced one by one so code stays byte-identical, and link anchors are rewritten after headings are renamed; `extract <output> <public repository directory> <path>...` is incremental: lines unchanged since the last translation keep their English text and only new or changed lines are listed), and staging normalizes line endings to LF; `export_public.py diff <path>` shows what changed in a source since its last translation, and `export_public.py done <directory> <path>...` records a finished translation. 2026-11-19: first full translation finished (115 files, 0 Chinese, 0 privacy hits); `git init` done, nothing committed or pushed. The iPad now has o11.
9d. Candidates after evaluating outside suggestions (2026-11-17, by priority): (1) direction one (mind the `NO_OVERWRITE` ring buffer wraparound, readback, queries, `Present`'s synchronization points and the limit of frames in flight); (2) removing ObjC retain/release from the replay hot path (about 10%; `__unsafe_unretained`/raw pointers, with the resource objects themselves holding lifetimes); (3) lifter: RIP-relative reads landing in a read-only section (`.rdata`) use plain loads the compiler can merge and hoist (read-only memory is unaffected by memory order); (4) tessellation: VS+HS compiled as a compute shader and DS as a post-tessellation vertex shader, the compute dispatched before the render pass; (5) argument buffers + `gpuResourceID` + `MTLResidencySet`. Only as switchable experiments: TSO accesses as inline assembly declaring a `*p` memory operand (the form without operands lets the compiler wrongly delete stack writes read back through another register); relaxing SSE/floating-point accesses to plain loads and stores (risking x86's read-read/write-write order; needs long stability tests). Ruled out: the 700/1200-draw switch has nothing to do with occlusion queries (measured `t13-allvis`).

GPU (the profile from `X2_GPU_PASS_PROFILE=1` is in the Sekiro notes):
10. The GPU is busy only about half the time (busy 18.75 ms / frame 37 ms); shaders are not the bottleneck; bring the CPU down first. Then look at the G-buffer pass (3.7 ms).
11. Tessellation (HS/DS), GS and `DrawInstancedIndirect` are not implemented: distant terrain is missing. Metal tessellation must be split into a compute shader computing tessellation factors + a post-tessellation vertex function; a separate task.
12. A PS with `[earlydepthstencil]` drawing to a D24 target has its draw rejected (`x2_metal.m` "requires an early-test implementation").

After 30 fps: upscaling/frame generation, the IPA shell settings menu (performance view, switches, icon, hidden status bar).

## Order of work

1. Compare frame times with the same save, the same camera and the same quality, sampling with `X2_PERF_CAPTURE=1` and reading `/Documents/x2_perf.csv` from the device. Package and level readings are in [the level performance baseline](../profiles/sekiro/README.md#level-performance-baseline-2026-11-16).
2. Keep breaking down the commits at query End, confirming by query type and actual consumer which ones need to cut the command buffer; locate dynamic uploads by `NO_OVERWRITE` bytes and replay cost. The boundary between build-time shaders and run-time PSOs is in [the offline shader pack pipeline](reference/graphics.md#the-offline-shader-pack-pipeline-shader_pack).
3. Facts specific to Sekiro go into the Sekiro notes, general mechanisms into `docs/reference/`, failures into `docs/failures/` (rule 4).

## Common Sekiro commands

`py` is the local Python 3.13; `dpy` is the venv with pymobiledevice3: `<python of the pymobiledevice3 environment>` (Python 3.10; device scripts must use it).

```text
py profiles/sekiro/build.py shaders        # offline shader pipeline (incremental); after changing x2_msl.cpp rebuild /home/builder/x2_msl in WSL
py profiles/sekiro/build.py ios            # incremental IPA build (changing compile macros or runtime headers recompiles all generated code)
pwsh -NoProfile -File build/sekiro/sign_zip.ps1 -InputIpa build/sekiro/X2Sekiro-arm64.ipa -OutputIpa build/sekiro/X2Sekiro-signed.ipa
dpy tools/ipad.py install build/sekiro/X2Sekiro-signed.ipa   # an "Event loop is closed" error on exit does not mean failure; check by CFBundleVersion
dpy tools/ipad.py kill dev.x2ios.sekiro    # always close it after testing
dpy tools/ipad_test.py --bundle dev.x2ios.sekiro --out build/sekiro/<directory> --seconds 120
dpy tools/ipad.py screenshot <png>
dpy tools/ipad_bench.py --config profiles/sekiro/bench.json --out build/sekiro/bench/<name> [--install <signed IPA>]
    # one unattended run: install and check the version -> write x2_env.txt (with the script pressing A into the level) -> launch -> timed screenshots
    # -> fetch logs and x2_perf.csv -> close the app -> summary.txt (fps/P50/P95/draws/GPU over the last 40 s). About 4 minutes; needs a save on the device
MSYS_NO_PATHCONV=1 dpy build/sekiro/replace_file.py <local> /Documents/x2_env.txt
```

Rebuilding x2_msl (WSL): `clang++ -std=c++17 -O2 -I$S/src -I$S/src/include tools/x2_msl.cpp -L$S/build -lspirv-cross-msl -lspirv-cross-glsl -lspirv-cross-core -o /home/builder/x2_msl`, where `S=/home/builder/build/spirv-cross-pinned`.

## Entry points

| Content | Where |
|---|---|
| Sekiro survey, route assessment and upstream candidates | [Sekiro notes](../profiles/sekiro/README.md), [feasibility assessment](feasibility.md), [upstream lock](../upstream/upstream.lock.toml) (`[box64]`) |
| Witness stopping points, wrap-up state and per-build addresses | [Witness current stopping point](../profiles/witness/README.md#current-stopping-point-2026-11-03), [profile](../profiles/witness/profile.toml) |
| CPU path, frame counts and historical verification | [automated continuation check](../profiles/witness/README.md#automated-continuation-check-2026-10-31), [CPU reference](reference/cpu.md) |
| General mechanisms, limits and comparison tests | [reference](reference/README.md), [directory notifications](reference/win64.md), [address reservation](reference/cpu.md#guest-images-cannot-be-mapped-at-their-preferred-base-on-ipad) |
| Graphics backend (Metal, offline shaders, D24, dual-source blending, depth bias, multiple render targets, GenerateMips) | [graphics reference](reference/graphics.md), [this build's shader catalog](../profiles/witness/README.md#preparing-metal-2026-10-31) |
| Input (raw input, classic messages, XInput, the system virtual controller, scripted input) | [win64 reference](reference/win64.md) |
| Sound | [audio reference](reference/audio.md#directsound-secondary-buffers-sent-to-the-host-sound-device) |
| Development devices, fixed app identity, installing and resuming data transfers | [device reference](reference/ios.md), [install replies](reference/ios.md), [prefix resume](reference/ios.md) |
| Notes on the iOS build | [toolchain](reference/toolchain.md) |
| Failures and changes of route | [failures](failures/), [SE3 USB](failures/2026-11-01-se3-usb-restart-pending.md), [Metal bring-up](failures/2026-11-02-se3-metal-bringup.md) |

## Commands

`py`: `python -B -X utf8`.
`dpy`: `<python of the pymobiledevice3 environment> -B -X utf8`.
The device selection rules are in [the device tool](../tools/ipad.py) and in your local environment index (each person keeps their own).

```text
git status --short
git log -6 --oneline
git show --stat 7ceb5c2
py profiles/witness/build.py catalog|lift|host|run|ios
py profiles/witness/build.py ios --metal
py profiles/witness/shaders.py
py profiles/witness/shaders.py --compile --jobs 4
py profiles/witness/shaders.py --verify
py tools/shader_build.py --bootstrap
py tools/upstream_sync.py bcdec
py tests/abi/check_bc.py
py tests/abi/check_gpu_packets.py
py tests/abi/check_depth24.py
py tests/abi/check_shader_depth24.py
dpy tests/device/check_push.py --device se3 --target-file build/se3/target.txt --bundle-file build/se3/bundle.txt
py tools/ios_usb.py --target-file build/se3/target.txt --model iPhone14,6
py tools/ios_usb.py --target-file build/se3/target.txt --model iPhone14,6 --restart
py tests/abi/check_files.py --fixture metal --ios-syntax --ios-out build/se3/metal --identity-profile profiles/witness/profile.toml
py tests/abi/check_files.py --fixture memory --posix --ios-out build/se3/memory --identity-profile profiles/witness/profile.toml
py tests/abi/check_files.py --posix --ios-syntax
py tests/abi/check_pe64.py --posix
py tests/abi/check_files.py --fixture graphics --posix --ios-out build/abi-graphics
py tests/abi/check_files.py --fixture memory --posix --ios-out build/abi-memory
py tests/abi/check_catalog.py
py tests/abi/check_win64_base.py
py tests/abi/check_modules.py
py tests/abi/check_sync.py --posix
py tests/abi/check_seh.py --posix
py tests/abi/check_files.py --ios-out build/abi-files
```

### Installing on and observing devices

Installs always go through `tools/ios_install.py`: Drag-Sign for iPad, iloader for SE3; after the tool times out, the process tree is ended and the installed version on the device is polled by the `CFBundleVersion` written at build time; only a match counts as installed ([why](reference/ios.md)). When observing ends the app is closed by default (so the device does not drain even on USB); add `--keep-running` to keep it.

```text
py profiles/witness/build.py ios --metal
py tools/ios_install.py build/witness/X2Witness-arm64.ipa --device ipad
py tools/ios_install.py build/witness/X2Witness-arm64.ipa --device se3
dpy tools/ipad.py --device ipad version dev.x2ios.witness
dpy tools/ipad.py --device ipad kill dev.x2ios.witness
dpy tools/ipad.py --device ipad ls dev.x2ios.witness "/Documents/work/AppData/Roaming/The Witness"
dpy tools/ipad.py --device ipad mv dev.x2ios.witness <device path> <new path>
dpy tools/ipad_observe.py dev.x2ios.witness build/witness/ipad-metal/<name> --device ipad --seconds 60 --env X2_GFX_BACKEND=metal --env X2_GFX_TRACE=1 --screenshot --shots 30,45
dpy tools/ipad_observe.py <contents of build/se3/bundle.txt> build/se3/witness/<name> --device se3 --seconds 60 --env X2_GFX_BACKEND=metal --env X2_GFX_TRACE=1 --screenshot
```

The game's save is at `/Documents/work/AppData/Roaming/The Witness/*.witness_campaign`; the game continues from the save, and scripted input timetables start from there; to fix the starting point, first move the save away with `ls`/`mv` or replace it with a stored checkpoint (local copies in `build/witness/saves/`). `--shots` saves `screen-<seconds>.png` at the given seconds while observing.

Putting data into a new container: `dpy tools/ipad.py --device ipad push dev.x2ios.witness "<Witness install directory>/data-pc.zip" /Documents/assets/data-pc.zip --resume`, and the same for the `data/` directory.

### Runtime switches

| Variable | Effect |
|---|---|
| `Documents/x2_env.txt` | a launch from the home screen has no environment variables; each line of this file is `key=value` (`#` starts a comment) and goes into the environment at start; variables already set by a debugger launch win |
| `X2_GFX_BACKEND=none` | on iOS, no Metal, only the text log (Metal is the default when linked, since a home-screen launch has no environment variables; `=metal` can still be given explicitly) |
| `X2_GFX_TRACE=1` | resource/state creation, null binding substitutions, frame rate and draw breakdown every 60 frames, `CopyResource`/read `Map` combinations |
| `X2_PROFILE=1` | samples guest function hot spots per thread ([notes](reference/cpu.md#sampling-profile-of-guest-functions-x2_profile)) |
| `X2_AUDIO_TRACE=1`, `X2_AUDIO_BACKEND=none` | device callback levels; turns iOS sound output off |
| `X2_AUDIO_DUMP=<path>` | the console host writes the mix as WAV |
| `X2_INPUT_TRACE=1`, `X2_INPUT_SELFTEST=1` | input tracing; the console host feeds synthetic keyboard, mouse and controller input |
| `X2_GFX_PROBE=1` | every 60 frames reads back and prints 2D render targets of at most 4 texels (usually luminance and exposure results), decoding R16F/R32F/RGBA16F/RGBA32F as floats |
| `X2_INPUT_SCRIPT="25 key W 40; 70 move 300 0; 71 click"` | injects keyboard and mouse input on a timetable (console and iOS hosts); see [scripted input](reference/win64.md#injecting-input-on-a-timetable-x2_input_script) |
| `X2_HOST_NO_VSYNC=1` | the console host skips the simulated refresh wait (for measuring) |
| `X2_MEMORY_TRACE=1` | iOS reports memory use every 15 seconds |
| `X2_TRACE_PROC=1` | prints the result of every `GetProcAddress`; names returning 0 are system exports still to add |
| `X2_PROBE=<hex addresses,...>` | prints the caller and argument registers when dispatching to these guest addresses, and rax on return |
| `X2_WATCH=<hex address>` | reports 32/64-bit writes to that guest address with the rip at the write |
| `X2_PERMISSIVE=1` | for bring-up: an unimplemented import is logged and returns 0 instead of stopping (hides symptoms, see rule 2); in iOS packages it is on by default only when the profile's build script defines `X2_PERMISSIVE_DEFAULT` |
