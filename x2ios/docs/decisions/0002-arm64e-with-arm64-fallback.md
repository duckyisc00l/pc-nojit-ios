# 0002 arm64e as the main target, with an arm64 slice kept

- Status: adopted (2026-10-30)
- Decision: the toolchain and runtime support both `arm64e-apple-ios` and `arm64-apple-ios` (the two iOS presets in `CMakePresets.json`).
- Why: the third-party arm64e ABI has long been a "preview" on Apple platforms, and whether it actually loads depends on the OS version and the signing method (inferred, confirmed by measurement in M1); the arm64 slice is the fallback.
- Constraints on code: no hand-built host code pointers; function pointers travel only through compiler-generated tables or the `<ptrauth.h>` interfaces; no host pointers in guest memory.
