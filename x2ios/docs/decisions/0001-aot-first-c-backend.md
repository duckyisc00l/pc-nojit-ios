# 0001 AOT + interpreter fallback; the backend emits C first

- Status: adopted (2026-10-30)
- Background: third-party iOS apps cannot create executable pages; JIT depends on a debugger or special entitlements and cannot be the delivered form.
- Decision: at build time recognizable code is lifted to C and compiled by clang to arm64e/arm64; entries not covered at run time are executed by an interpreter that only reads guest bytes, and recorded to feed back into the next build.
- Why C: readable, compilable directly on the Windows host for differential tests, and the same route as pcrecomp; an LLVM IR backend comes once the performance bottleneck is clear.
- Cost: generated code is large and slow to compile and has to be split; C's undefined behaviour (shifts, overflow, alignment) must be avoided in the generator.
