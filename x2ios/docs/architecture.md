# Architecture

```
Build time (PC)                                                 Run time (iPad, no JIT)
┌──────────┐  ┌──────────┐  ┌───────────┐  ┌──────┐  ┌────────┐     ┌───────────────────────────┐
│ loader   │→ │ arch/x86 │→ │ analysis  │→ │ lift │→ │backend │──C──▶│ clang → arm64e/arm64 .o   │
│ PE/ELF   │  │ decode   │  │ funcs/CFG │  │→ XIR │  │ C/LLVM │     │ + runtime + os + graphics │
└──────────┘  └──────────┘  └─────▲─────┘  └──────┘  └────────┘     │ + host → signed IPA       │
                                  │ dynamic traces (Windows)        └───────────┬───────────────┘
                                  └──────────────────────────────────────────────┘ missed entries recorded and fed back
```

## Layers and boundaries

1. **Guest architecture layer** (`tools/x2rc/arch`, `runtime/cpu`): only x86 instruction semantics, shared by 32 and 64 bit; knows nothing of Windows.
2. **Guest OS personality layer** (`os/win64`; `os/win32`, `os/linux` may come later): image loading, thread environment blocks, system calls/APIs, the exception model.
3. **Host layer** (`host/ios`, `graphics`): UIKit, Metal, audio, input.
4. **Profile layer** (`profiles/*`): each game's build, module list and overrides; no lower layer may depend on it.

## Key conventions

- **Addresses**: inside the program always (module ID, RVA); at run time guest VA = module base + RVA, and guest memory = host reservation + offset.
- **Units of execution**: AOT works mainly by function, with basic block entries as a supplement; mid-function entries and shared tails all go into the dispatch table.
- **Dispatch**: a table lookup `guest VA -> host entry`; a miss -> the interpreter runs it and records the address, to feed back into the next build.
- **Pointers**: guest memory holds guest addresses only; host function pointers live only in the dispatch table, signed for arm64e by the compiler/dyld, never forged by hand in code.
- **Memory order**: conservative by default (x86 TSO -> acquire/release), relaxed step by step as differential and stress tests support it.
- **Oracle**: the Windows host is itself x86-64, so instruction semantics and ABI tests first run native vs lifted C on the host, then on iPad.

## Milestones (general first)

| Stage | Product | Exit condition |
|---|---|---|
| M0 | skeleton, environment, upstream verification, input manifest | the same input reproducibly gives the same report |
| M1 | our own Win64 test PE -> C -> signed iPad program | arithmetic/SIMD/indirect call/TLS/exception/callback contracts all pass, no JIT. **2026-10-30: passed on an M5 iPad (arm64; arm64e limited by the linker), see `tests/m1`** |
| M2 | full AOT of an open-source Win64 program (with source to compare) | host and iPad output identical; interpreter fallback measurable. **2026-10-30: xxhsum (static CRT) 8/8 byte-identical on an M5 iPad, see `tests/m2`** |
| M3 | a small commercial DX9/DX11 program | reaches the menu; failure causes can be recorded |
| M4+ | Sekiro | see feasibility.md |


<!-- recovered: the original insertion point of the fragments below was not found in the rebuilt draft; appended in original time order -->
| M2 | full AOT of an open-source Win64 program (with source to compare) | host and iPad output identical; interpreter fallback measurable. **2026-10-30: xxhsum (static CRT) 8/8 byte-identical on an M5 iPad, see `tests/m2`** |