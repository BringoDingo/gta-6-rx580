# Differential execution (old vs new shader module, in one run)

`LEONIDA_DIFF_PACK=<shader pack>` turns the runtime into a comparison rig for library compute programs: it runs the old
and the new translation of a program on the same memory and says where they differ. It produces **leads**, not causes:
confirm one with a valid full-game run (EXPERIMENTS.md) before recording it as a cause. It twice pointed at modules that
a full run then cleared (bis20, bis21), for the reasons in "History" below.

Code: `runtime/shims/d3d12_diff_exec.h` (`DiffExec`), the hook in `runtime/src/vulkan_replay.h`
(`ComputePipeline::diff`), the compare shader `runtime/src/diff_exec.comp`, and the verdict in
`runtime/src/diff_exec_verdict.h` (unit test: `runtime/test/diff_exec_verdict_test.cpp`).

## What a job does

At a sampled dispatch of a library program that both packs hold, replay records, on the game's own memory:

1. snapshot **P** of the live part of the GPU address arena (below its high-water mark, minus the descriptor heaps);
2. the **old** module's dispatch, then snapshot **O1**;
3. undo (arena := P wherever they differ), the old module again, and a pass that marks every dword where the arena still
   equals O1 (what the old module reproduces);
4. undo, then the main pack's (**new**) module, and a pass that classifies how the result differs from O1, dword by
   dword. The memory ends as in a run without the diagnostic.

The old module is built from the **old pack's own index entry** (binding use, code base, subgroup size). If it cannot
share a pipeline layout with the new one the program is logged `not comparable` and skipped. The runtime has one descriptor hash and one table layout for the whole run (the main pack's vote, or the
`LEONIDA_DESCRIPTOR_*` overrides). The old pack's modules must probe with that hash, and may be plain under any layout
(a plain module ignores the kind word) but not tagged under a plain table; setup refuses a pack that breaks this.

## Reading a result

```
[diff] library/lib_cs_01372 #101 grid 64x1x1: MISMATCH: old wrote 5120, old unstable 0; new differs: extra 0, missing 0,
value 311 (low8 12); window 665 of 888 MiB live (CUT: the arena is larger than the window), heaps left out 102 MiB;
first at arena+0x1a2f40 [value +0x1a2f40 new=3f800000 old=00000000] ...
```

Per dword of the compared window:

| count | meaning |
| --- | --- |
| `wrote` | the old module's first run changed it |
| `unstable` | the old module's two runs disagree: non-deterministic, left out of the comparison |
| `extra` | new changed it, old did not |
| `missing` | old changed it, new left the original |
| `value` | both changed it, to different values (`low8`: differing only in the low 8 bits) |

`extra + missing + value` are the real differences: places where new differs from an old that is repeatable. The tool does
not guess which dwords are floats, so there is no "close" count; `low8` is the nearest honest equivalent (a rounding
change in a float, or a small integer, differs there).

Verdicts: `same`; `no-arena-writes` (old wrote nothing inside the window: says nothing about the program); `MISMATCH`
(any real difference, even when the window was cut); `unstable` (old differs from itself on most of what it wrote);
`incomplete` (no difference found, but the window did not cover the arena: never reported as `same`);
`not-comparable` (see above, logged when the twin is built).

`LEONIDA_DIFF_LOG=<file>` adds one JSON line per job with the counters, `window_mib`, `live_mib`, `excluded_mib` and
`truncated`.

No old-module twin is built until a job could run (after `LEONIDA_DIFF_AFTER`, and while the `LEONIDA_DIFF_ARM` file
exists): a twin compile makes the game's submissions wait on the driver, and loads are slow enough already.

## Settings

| variable | default | meaning |
| --- | --- | --- |
| `LEONIDA_DIFF_PACK` | off | folder of the old pack (holds `library/lib_cs_*.spv` and its `index.json`) |
| `LEONIDA_DIFF_RUNS` | 3 | jobs per program |
| `LEONIDA_DIFF_EVERY` | 100 | dispatches of a program between its jobs |
| `LEONIDA_DIFF_AFTER` | 0 | seconds after start before the first job |
| `LEONIDA_DIFF_ARM` | none | a file; jobs only run while it exists (an outside watcher can start them at the scene it cares about) |
| `LEONIDA_DIFF_ONLY` | all | comma list of name parts; only those programs |
| `LEONIDA_DIFF_WINDOW_MB` | 1024 | most of the arena a job compares (two snapshot buffers of this size are allocated) |
| `LEONIDA_DIFF_HOST_SNAPSHOTS` | 0 | 1 allows the snapshots in system memory (slower jobs, keeps video memory free) |
| `LEONIDA_DIFF_LOG` | none | JSON-lines file of the results |
| `LEONIDA_DIFF_SWAP` | 0 | seconds a turn. Not 0: no jobs; the dispatches (direct and indirect) of the programs both packs hold alternate between the main pack's module and the other's, the main pack first, counted from `LEONIDA_DIFF_AFTER`. Each change of turn is logged (`[diff] swap: turn …`), so the GPU profile's per-program times can be split by turn. The other pack then needs only the modules to swap: `index.json` (may be `{}`), `library/index.json` and the `.spv` files. For timing a variant that changes the picture on purpose |

Setup logs where the snapshots were placed. By default they must be in video memory, or the diagnostic stays off.

## Self-test (known answers)

`tools/rx580/make_diffexec_selftest_pack.py` builds a small "old pack" from the main pack's own modules with answers known
in advance, so the tool can be checked in a real run:

| variant | how it is made | expected |
| --- | --- | --- |
| `--same` | the module plus one `OpSource` instruction: other bytes, same behaviour | `same` |
| `--broken` | every `OpFMul` turned into `OpFAdd` | `MISMATCH` (or `unstable` if the module is not repeatable) |
| `--not-comparable` | the `same` variant with `bindings` emptied in its index entry | logged `not comparable`, skipped |
| `--identical` | the same bytes | logged `same module in both packs`, skipped |

Run with `LEONIDA_SHADERS=<main pack>`, `LEONIDA_DIFF_PACK=<that pack>`, `LEONIDA_DIFF_ONLY=<the module names>`,
`LEONIDA_DIFF_EVERY=3`, and a time limit long enough for the modules to dispatch (about 1,050 s into the load for the
small ones used here; big modules also wait their turn at the one-at-a-time twin compile, so pick modules under 60k words).
A module that never dispatches proves nothing. Run once more with `LEONIDA_DIFF_WINDOW_MB=64`: the `same` variants must then
report `incomplete` and say the window was cut.

Result at the commit that added this section (2026-12-02, main pack = the current translator's library, RX 580):

- `same` variants (`lib_cs_01212`, `01839`, `01091`, `01095`): `same` at all three samples each.
- `broken` variants: `lib_cs_01609` and `lib_cs_01610` report `MISMATCH` (missing 13,375 plus value 6,686, and value 6,686);
  `lib_cs_02058` reports `unstable` (its old module disagrees with itself on what it writes).
- `not-comparable` and `identical` were logged and skipped as expected.
- Found and fixed by this test: setup refused an old pack whose overall descriptor vote differed from the main pack's.
- Window cut (`LEONIDA_DIFF_WINDOW_MB=300`, arena 844 MiB live): every job, including the broken modules, reported
  `incomplete` with "CUT: the arena is larger than the window"; none reported `same`.
- Also found: a window that lies entirely inside the descriptor heaps (64 MiB here) ran no jobs and said nothing. It now logs
  "no job can run" and asks for a larger `LEONIDA_DIFF_WINDOW_MB`.

## Limits that remain

- **It sees only the arena window.** Writes above the window, into the descriptor heaps (left out because the CPU
  rewrites them constantly; the job says how much), or to title memory outside the arena are not compared, and are not
  undone. They can reach the old module's second run and the new module's. A cut window is reported, and a cut job
  never says `same`, but the leak itself is not fixed. Closing it needs a per-dispatch capture of exactly what the module
  writes, or separate scratch resources per translation.
- **The undo can lose a CPU write.** It copies the snapshot over what the old module changed, so a dword the CPU writes
  into that region in the few milliseconds of a job can be lost. Use it for finding modules, not for play.
- **Memory.** Two window-sized snapshots (2 GiB by default) plus a small bit map stay allocated while it is on; lower
  `LEONIDA_DIFF_WINDOW_MB` on a tight card (jobs on a larger arena then report `incomplete`).
- **Lifetime.** The instance, its poller thread and its twin-build threads are never torn down (they live until the
  process exits), and it is bound to the first device. Result slots are reused once their line is printed.

## History

The first version (commit 9be3758) compared counts instead of locations, called any integer under 2^23 a "close" float,
built the old module under the new entry's metadata, never said when its window cut the arena (every job in diff2 used a
665 MiB window while the arena's high-water mark was 874-888 MiB), did not put a barrier before the host read, and never
reused result slots. Its suspect lists cleared in bis20 and bis21. The current version fixes those; its self-test is the
verdict unit test. It has not yet been checked against a module pair known to differ (the next step once a culprit is
found: it should report that pair as a `MISMATCH` and a known-identical pair as `same`).
