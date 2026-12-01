# Reference: knowledge base of general mechanisms

One file per subsystem (`cpu.md`, `win64.md`, `graphics.md`, `ios.md`...); each finding is written once and linked from elsewhere. Entry format:

```markdown
### <one-sentence title>

- Symptom: the text in the log or what was seen (so it can be searched)
- Cause: the root cause, with its level of evidence (measured / upstream's claim / inferred)
- Fix: what changed where; if only worked around, why it cannot be fixed
- Found in: [<game>](../../profiles/<name>/README.md)
```

Present: [cpu.md](cpu.md) (lifter gaps and patches, the preferred-base constraint, portable gs/cpuid, lock atomicity), [exceptions.md](exceptions.md) (C++ exception unwinding, rethrow, catch by reference), [win64.md](win64.md) (CRT start-up, PEB, how HLE gaps are filled, the process model, pointer encoding, input and the virtual controller), [ios.md](ios.md) (installing, pushing data, connecting to the device directly over Wi-Fi), [toolchain.md](toolchain.md) (arm64e linking, MSVC encodings, calling WSL, host crash reports), [graphics.md](graphics.md) (the COM object model, the DXGI/D3D11 null backend), [audio.md](audio.md) (the DirectSound null backend).

To write: differential masking of undefined flags, how self-modifying code is handled.
