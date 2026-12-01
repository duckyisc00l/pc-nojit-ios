# runtime

Target-side runtime (C11); the same code compiles for the Windows x86-64 host (differential tests) and for arm64e/arm64 iOS.

Planned modules: `cpu` (GPR/RIP/RFLAGS lazy flags/XMM-YMM/MXCSR/x87/segment bases), `mem` (guest address space mapping and page protection),
`dispatch` ((module, RVA) -> host entry; a miss goes to the interpreter), `interp` (an interpreter fallback that only reads guest bytes), `atomics` (mapping x86 TSO semantics).
