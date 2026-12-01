# arm64e link failure: ld64.lld does not support signed-pointer relocations

- Date: 2026-10-30; evidence: measured (`python tests/m1/build_m1.py ios`)
- Toolchain: LLVM 22.1.8 from the builder environment (clang + ld64.lld), iPhoneOS26.0.sdk
- Observed: the same sources compile and link with `-target arm64-apple-ios26.0`; with `arm64e` they compile, but linking reports

  ```
  ld64.lld: error: INVALID relocation has invalid width of 8 bytes at offset 328 of __DATA,__const in recomp_dispatch.o
  ```

- Cause: under arm64e, statically initialized function pointers (the dispatch table `recomp_dispatch_table`, ObjC metadata and the like) get `ARM64_RELOC_AUTHENTICATED_POINTER` relocations from the compiler, for the linker and dyld to sign at load time. ld64.lld does not know this relocation. (Inferred: ld64.lld's arm64e support is incomplete to begin with; not confirmed in the LLVM sources.)
- Impact: only arm64 slices can be produced for now. The M5 iPad's hardware is arm64e and runs arm64 programs fine, just without pointer authentication in our code. This is exactly the fallback decision 0002 kept open.
- Possible solutions (none verified):
  1. Use an ld64 that supports arm64e (cctools-port's ld64, or Xcode's ld on a Mac).
  2. Store relative offsets instead of function pointers in the dispatch table and sign them at run time with `ptrauth_sign_unauthenticated`. This only solves our own tables; ObjC metadata still needs linker support.
  3. Wait for lld to catch up.
- Conclusion: no change of route. M1 passes its gate with arm64 first; arm64e is a separate experiment. One prerequisite needs checking first: whether third-party arm64e programs load on iPadOS 27 at all.
