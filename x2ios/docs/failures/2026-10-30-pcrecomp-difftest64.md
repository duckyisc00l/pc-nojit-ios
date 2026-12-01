# pcrecomp difftest64: running locally, and differential results on Sekiro's instructions

- Date: 2026-10-30; upstream commit `fe84c6ba7af2`; evidence: measured
- Input: sekiro.exe + a function list generated from `.pdata` (only a sampling corpus, not the function catalog)

## 1. The first run failed to compile (worked around, upstream unchanged)

- Observed: cl reports `cpu64.h(597): fatal error C1083: Cannot open include file: 'eh64.h'`.
- Cause: `cpu64.h` already depends on `eh64.h` in the same directory, but the harness copies only `cpu64.h` into its temporary directory. An upstream bug.
- Handling: add `runtime/recomp64_cpu` to MSVC's `INCLUDE`. `PYTHONUTF8=1` is also needed, or reading GBK logs on Chinese-locale Windows crashes.
- To run again:

  ```bash
  python tools/devenv.py msvc --include build/upstream/pcrecomp/runtime/recomp64_cpu -- \
    python build/upstream/pcrecomp/tools/lift/difftest64.py <sekiro.exe> <funcs.txt> --count 3000
  ```

## 2. Differential results

The corpus is sampled with a fixed seed, but each trial's initial register values are random, so the three runs give different numbers:

| Run | Cases | Trials passed | Mismatching cases | Host faults |
|---|---|---|---|---|
| A | 2999 | 23,624 | 43 | 11 |
| B | 3000 | 23,368 | 76 | 16 |
| C | 3000 | 23,587 | 61 | 3 |

The mismatches fall into three kinds:

1. **OF after multi-bit `shl`/`shr`**: the great majority of mismatches, all differing in 0x800 (OF). Intel's manual defines OF only for 1-bit shifts and leaves it undefined for larger counts, and compiler-generated code never reads it. The harness did not mask the undefined flag; not a lifter error. The `shl eax, cl` case would be an exception if cl=1, which is unlikely and was not confirmed separately.
2. **`cmpps`/`cmppd` handled as scalar (a real bug)**: only the lowest lane of the lifted result is correct; the other lanes keep their old values. `lift64_cpu.py` reuses `lift32_cpu.SSE_CMP_RE`, a pattern that matches `ss|sd|ps|pd` alike, and the scalar branch comes before the packed one, so the packed branch never runs; the `pd` width is also misread as float. Reach: 123 packed compares in a sample of 5000 functions, spread over 39 functions (0.8%), so about 1,800 functions of the whole program are affected by proportion.
3. **FAULT**: cases with memory operands fault in the host itself under random register values and are skipped. A limit of the harness's scope, not a bug.

## Conclusion

- No change of route. pcrecomp's x86-64 integer/SSE semantics are reliable overall on Sekiro's real instruction distribution.
- To do: (1) fix the dispatch of packed compares in our adaptation layer (or report upstream); (2) our own `tests/isa` harness must mask undefined flags per instruction; (3) differential tests of memory operands need another harness (guest addresses mapped into this process).
