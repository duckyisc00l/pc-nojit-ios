# 2026-11-17 Committing command buffers in segments (X2_COMMIT_DRAWS)

- Idea: most of a frame's draws are committed only at Present, so the GPU starts only after the CPU finishes replaying; committing at a pass boundary every N draws would let the GPU start early.
- Implementation: `commit_draws()` / `X2_SYNC_SPLIT` in `graphics/x2_metal.m` (off by default).
- Result (measured, same Sekiro save, `build/sekiro/bench/t10c-pp` / `t10c-pp-c100`, with `X2_GPU_PASS_PROFILE=1`): without segments 26.25 fps, GPU busy 18.75 ms, idle bubbles 1.72 ms; committing every 100 draws 19.71 fps, GPU busy 18.74 ms, idle bubbles 14.01 ms, replay 17.9 -> 22.4 ms.
- Why (inferred): the GPU was busy only about half the time and was not waiting for whole-frame commits; the extra commits made the GPU idle repeatedly between command buffers, and the replay thread paid the extra commit overhead.
- Conclusion: keep it off. The switch stays for comparison.
