# Writing fewer thread-local variables on the dispatch path: slower instead, reverted (2026-11-17)

## Idea

In host sampling, Sekiro's main loop thread spent about 1.4% in libdyld (`tlv_get_addr`), called from `dispatch`. `dispatch` wrote three `_Thread_local` variables every time: the current CPU `t_cpu`, the diagnostic ring of dispatch targets `t_ring`, and the ring position `t_ring_pos`. On iOS every thread-local access goes through dyld's `tlv_get_addr`. The change: set `t_cpu` only at thread initialization and at the `x2_guest_call` entry, and record the dispatch target ring only with `X2_DISPATCH_RING=1`.

## Result (measured)

Compared by picture state (`tools/perf_states.py`; see the benchmark notes in [the Sekiro notes](../../profiles/sekiro/README.md)), in frame time:

| Build | about 700 draws | about 1200 draws | runs |
|---|---|---|---|
| t10, t11, t14b (without the change) | 36.3-36.8 ms | 44.7-45.5 ms | 5 |
| t12, t13, t14 (with the change) | 40.0-41.3 ms | 56.0-57.2 ms | 6 |

t14 and t14b differ only in this one place in `runtime/pcrecomp/x2_pcrecomp.c`; the runs alternated, and the results separate completely by build. Setting `X2_DISPATCH_RING=1` (writing `t_cpu` and the ring on every dispatch again) does not restore the speed either.

## Why nothing was saved (measured, disassembly)

In both versions the `dispatch` entry calls `tlv_get_addr` three times unconditionally: `dispatch` contains a loop formed by tail jumps, and the compiler hoisted the address computations of the three thread-local variables to the function's start. So making the writes conditional removed none of the three calls; the change only added a global read and a branch, and register allocation changed too. The generated code and `dispatch` sit at the same addresses in both versions; the host code after them moves back by 180 bytes as a whole.

## Why it got slower

Not found. `t_cpu` is read only by crash reports, `X2_TRACE_MEM`, `X2_WATCH` and the console host; no reader affects execution. The callers of `x2_guest_call` (thread entries, TLS callbacks, window procedures, DirectSound callbacks) are not on the hot path. The "slow" runs also had somewhat more draws in the 1200-draw state (1208-1234 vs 1160-1194), so the game was issuing different content too, by an unknown mechanism (inferred: timing changes altered the game's streaming or LOD decisions).

## To do it later

To really remove the cost, no thread-local variable may appear in `dispatch` at all; conditional writes are not enough. For example, diagnostics can move into a side structure allocated with the CPU structure (accessed through the `c` pointer), with `t_cpu` set once at thread initialization. Verify it afterwards with the same alternating comparison, and watch whether the draw count changes with it.

## Follow-up (2026-11-18)

Done along the lines above: no thread-local variable appears in `dispatch` at all; see [cpu.md](../reference/cpu.md#dispatch-fast-path-and-thread-local-variables-dispatch-only-looks-up-the-cache-everything-else-goes-into-a-non-inlined-slow-path). The draw count difference in the earlier "slow" runs later turned out to be the game's load balancer switching draw distance by frame rate (see the Sekiro notes); comparing by picture state takes care of it.
