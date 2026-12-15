# Baselines: known packs and configurations

Reference configurations to compare against. Paths are the test machine's; shader packs are built from the user's
own copy of the game and are never published. Evidence for each line is in RUN_LOG.md.

Test machine: Radeon RX 580 8 GB (Polaris: no mesh shaders, no maintenance5), Ryzen 5 3600, 32 GB RAM (16 GB before 2026-12-04), Windows 10,
game on a hard drive.

## Shader packs

| Pack | Translator | Hash | Table | World at take-control | Library compute speed | Indirect draws emitted |
| --- | --- | --- | --- | --- | --- | --- |
| Old, `spirv_fnv1a` (2026-11-24) | `559731325` | `fnv1a` | none (option did not exist) | drawn, covered by 64-row horizontal stripes | normal | 4.19M |
| New, `spirv` (2026-11-29) | current | `fnv1a_fmix32` | `tagged` | black or flat grey | 3 to 20 times slower | 211k |
| Current translator, whole library | current | `fnv1a` | `plain` | not drawn (bis4; cold pipeline cache) | normal | 1.06M |
| `spirv_nounwrap_C` (default 2026-12-02 to 12-03), every stage fresh | current, `--no-unwrap-pc-guards` on the library | `fnv1a` | `plain` | drawn, same stripes (bis32; black in bis31 with fewer pipelines cached) | normal | 4.19M or more |
| Pack D, pack C's options plus `--wave32-split-compute` (2026-12-03) | current, `--no-unwrap-pc-guards` on the library | `fnv1a` | `plain` | drawn, **no stripes** (bis48 onward); 0.6 to 0.7 frames a second | normal | - |
| **Baseline from 2026-12-09: pack E**, pack D's options with `fnv1a_fmix32` | current, `--no-unwrap-pc-guards` on the library | `fnv1a_fmix32` | `plain` | drawn, same speed as D (bis63); more black captures (7 to 10% against 0.4%), not yet explained | normal | - |
| `spirv_nounwrap_fmix` (pack A), every stage fresh | current, `--no-unwrap-pc-guards` on the library | `fnv1a_fmix32` | `plain` | black in bis27 and bis28, pipelines not all ready; bis33 (synchronous) drew striped 3D scenes but ended before the prompt: not judged | normal | not comparable |

The default pack path `<work>\shaders\spirv` was a directory link to `spirv_nounwrap_C` from 2026-12-02; as of
2026-12-15 it is a link to `spirv_w32split_D` (pack D). The 2026-11-29 folder that had that name is kept as
`spirv_default_1129`. Translating into `<work>\shaders\spirv` (make_game.py's output folder) would write into
whichever pack the link names now: remove the link first.

Runs `bench16` to `bench32` (the `pack` column of BENCH.csv, `E_adopt4`) did not use the default link: they loaded
`spirv_w32split_fmix_E_adopt4`, a variant of pack E, by an explicit path, and each run's digest records the folder it
loaded. A run that names no pack loads whatever the link names, so check the digest's shader line before trusting an
A/B that did not set the pack.

## Reproducing the old translator

Commit `559731325` of `tools/rdna2spirv.py`, run with `--descriptor-hash fnv1a` and no `--descriptor-table` option,
reproduces the old pack byte for byte (checked on several modules, including `lib_cs_01372` and `lib_cs_01050`). Use
a separate worktree at that commit.

## What is established

- The `fnv1a` hash grows the bindless table to 8.4M slots (320 MiB); `fnv1a_fmix32` keeps it at 262k. The hash is
  not the cause of the missing world (bis1).
- The tagged table layout is the cause of the slow library compute, not of the missing world (bis2, bis3).
- The missing world comes from the current translator's output for non-hot library compute modules: half A of the
  691 executed non-hot modules fails (bis5); an 87-module subset fails twice (bis16, bis18).
- Not the cause on their own: the 12 modules with 64-bit address lowering (bis6); 10 modules that behaved oddly in the
  GPU profile (bis7); `lib_cs_01213` + `01216` (bis14); the six first differential suspects (bis20).

- **Cause found (2026-12-02):** the translator's `cfg_structure.unwrap_known_pc_guards` (commit `0681b9d28`) breaks the
  world for the failing 87-module subset: today's translator without that one call draws it (bis25). See RUN_LOG.md.

Withdrawn: the "narrowed to 14 modules" result, built on runs that skipped the first 3D scene.

## Wanted configuration

Reached with pack E: `fnv1a_fmix32` hash, `plain` layout, a translator that draws the world.

## Open defects present in the old pack too

These do not depend on the translator regression and can be worked on with the old pack:

- 64-row horizontal banding over the world: fixed by `--wave32-split-compute` (pack D onward).
- About 30k to 100k indirect draws skipped per run (no robust index binding on this driver).
- Overexposure against the dark reference clip (confirm which pack it was seen with).
- Whether the world under the stripes is otherwise correct is untested.

## Performance reference

With the world drawn (packs D and E, 2026-12-05 onward): about 0.5 to 0.7 frames a second in the yard scene. The
earlier 1 to 2 frames a second (run gpu11) was measured while most of the world was not drawn. Loading: 14 to 50
frames a second, about 8 to 11 minutes to the 3D scene.
