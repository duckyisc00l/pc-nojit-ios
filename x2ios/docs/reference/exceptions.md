# Exceptions and unwinding

### Destructors of intermediate frames do not run when an exception is thrown

- Symptom: a RAII counter is short by exactly the share of "the times an exception was thrown" (`eh_dtor` expected 836, actual 410)
- Cause: eh64 only recognizes `UNW_FLAG_EHANDLER`; functions with destructors but no try carry only `UNW_FLAG_UHANDLER` and are skipped entirely. eh64 also did not run unwind maps at all, but longjmp'd directly. Besides, generate64 does not collect FH3's destructor funclets, so they are not in the dispatch table (measured)
- Fix: patch 0002 (two phases: search on a copy of the CPU first; once a handler is certain, run the unwind maps of the frames on the way and of the catching frame (unwinding to tryLow)), patch 0003 (generate64 adds the actions of FH3 unwind maps to the catalog)
- Found in: M1 second batch (`tests/m1`, guest b)

### `throw;` inside a catch block jumps to a garbage address

- Symptom: `x2: no executable target 0x268`; the trace shows "catch in <funclet address>"
- Cause: a catch funclet that is running shares its FuncInfo with the parent function, so the backtrace took it for a frame that can catch; and eh64 pushes a return address of 0 when it calls a funclet, so the backtrace could not get out of the funclet anyway (measured)
- Fix: patch 0002. A thread-local record holds the catch context that is running (a CPU snapshot of the parent frame, catchHigh, the funclet address); the backtrace skips matching when it meets that funclet's frame, and after leaving the funclet continues the search from the parent frame at catchHigh. A rethrow uses the object thrown last
- Limitation: local objects in a catch block are not destroyed when an exception escapes the catch
- Found in: M1 second batch

### Catch by reference received the object's contents instead of its address

- Cause: eh64 ignored the HandlerType adjectives and always memcpy'd the exception object into the catch parameter slot
- Fix: patch 0002. With adjectives & 8 (reference) the object's address is written; by value it is memcpy'd (without calling a copy constructor, a limitation for non-POD types)
- Found in: M1 second batch

### Other known limitations

- Only FH3 is supported (`/d2FH4-`, or VS2017 and earlier compilers); FH4's landing pads are not done
- Funclets run 0x400 below the stack pointer at the throw, so the frame holding the exception object is not overwritten
- Unwinding restores xmm6-15 (patch 0002 added SAVE_XMM128)

### `setjmp`/`longjmp` need the host stack unwound to the function that called `setjmp`

- Symptom: the guest calls MSVC's `setjmp` (saving the non-volatile registers, `stmxcsr [rcx+58h]`, `fnstcw [rcx+5Ch]`); a later `longjmp` restores the registers and does `jmp [buf+50h]` into the middle of a function.
- Cause: after lifting, each guest function is a C function; if `longjmp`'s indirect jump were dispatched normally, it would run from the middle of a function on a deeper host stack, and `ret` would return to the wrong host caller. Measured: in Witness `setjmp` is at `0x14050a040` with two direct calls; with `_JUMP_BUFFER.Frame` 0, `longjmp` does not go through RtlUnwindEx but jumps right after restoring the registers.
- Fix: it shares the host landing mechanism with C SEH continuation. `tools/lift64.py` recognizes `setjmp` by the Win64 CRT `_JUMP_BUFFER` layout (MxCsr@0x58, FpCsr@0x5C) and gives its direct callers `X2_EH_ENTER` (scope 0, a kind of frame C++/C SEH dispatch ignores), so every instruction of such a function is a resumable label. At run time, `x2_eh_nonlocal_jump`: when dispatch finds no entry and the target lies in the `.pdata` function of the innermost live landing frame (entry RSP above the current RSP), it longjmps back to that frame and continues at the target address; the guest `longjmp` has already restored the registers.
- Measured: Witness gets past `setjmp` (2 callers with landing frames), and `tests/abi/check_seh.py`'s 20 events still match native. **The longjmp jump-back path has not been triggered in Witness yet, so it is not measured**; longjmp with `Frame != 0` (through RtlUnwindEx, running destructors) is not implemented.
- Found in: [Witness](../../profiles/witness/README.md).

### `longjmp` through `RtlUnwindEx` (`_JUMP_BUFFER.Frame != 0`): `unimplemented import KERNEL32.dll!RtlUnwindEx`

- Symptom: after entering a level the log shows `x2: unimplemented import KERNEL32.dll!RtlUnwindEx (rip 0x1425b845e)` three times in a row, then an access violation ends it (guest rip inside the CRT's `longjmp`). The bring-up mode treats that import as an empty function returning 0, and `longjmp` retries in a loop after it returns.
- Cause (measured, disassembly + reading code): MSVC x64's `longjmp`, with `_JUMP_BUFFER.Frame` non-zero, does not restore the registers itself but calls `RtlUnwindEx(Frame, Rip, &record, return value, &context, NULL)`, where `record`'s code is `STATUS_LONGJUMP` (`0x80000026`) and `ExceptionInformation[0]` points at the jump buffer; the system unwinds to the target frame, restores the registers from the buffer and continues at `Rip`. This layer had no `RtlUnwindEx`; and `x2_eh_nonlocal_jump` in `runtime/pcrecomp/x2_eh.c` (the mechanism that unwinds the host stack back to the caller of `setjmp`, see the previous entry) was left as an empty shell returning 0 after the repository was recovered, so `longjmp` with `Frame == 0` could not work either.
- Fix:
  - `x2_eh_nonlocal_jump` reimplemented: the function the target address belongs to (its `.pdata` entry, followed through `UNW_FLAG_CHAININFO` back to the primary block) must equal the function of the innermost landing frame whose "entry RSP is above the current RSP"; when it does, that frame's continuation is set to the target and a host `longjmp` returns to it (the landing point of `X2_EH_ENTER` pops deeper landing frames, then jumps to the target through the function's `_ljump`); otherwise it returns 0 and the caller handles it as "no executable target".
  - `h_RtlUnwindEx` in `os/win64/kernel32_base.c`: handles only `STATUS_LONGJUMP`, restoring rbx, rsp, rbp, rsi, rdi, r12-r15, xmm6-15, MXCSR and the x87 control word from `_JUMP_BUFFER`, setting rax to the return value, then going through `x2_eh_nonlocal_jump`; any other use stops with an error.
- Unresolved: before reaching the target frame Windows calls the unwind handlers of the intermediate frames one by one (`__finally`, C++ frames with objects to destroy); here they do not run. The frame-by-frame virtual unwind (C SEH) was lost when the repository was recovered and has not been rebuilt. `RtlUnwindEx` for exception unwinding is not implemented either.
- Found in: [Sekiro](../../profiles/sekiro/README.md#sound-and-cutscene-video) (as the opening cutscene ends and the level loads).
