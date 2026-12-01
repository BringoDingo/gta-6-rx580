# Differential execution (old vs new shader module, one run)

`LEONIDA_DIFF_PACK=<shader pack>` turns the runtime into a comparison rig for library compute programs. It replaces
the bisect of docs/rx580/STATUS.txt: instead of one 30-40 minute run per half of the candidate modules, one run lists
every program whose new translation does something different from the old one on the same inputs.

## What it does

The main pack (`LEONIDA_SHADERS`) holds the "new" modules. The diff pack holds the "old" ones. At a sampled dispatch of
a library program that both packs hold, replay records this on the game's own memory instead of the single dispatch:

1. snapshot P of the live part of the GPU address arena (below the arena's high-water mark, minus the descriptor heaps);
2. the old module's dispatch, then snapshot O1 of the arena;
3. undo (arena := P wherever they differ), the old module again, compare arena with O1 -> **noise**: how much the old
   module differs from itself (atomic ordering, the CPU writing meanwhile);
4. undo, the main pack's module, compare arena with O1 -> **diff**: old against new. P against O1 -> **wrote**: what
   the old module wrote. The memory ends as in a run without the diagnostic.

A poller thread prints one line per finished job:

```
[diff] library/lib_cs_01372 #101 grid 64x1x1 window 96 MiB: MISMATCH: old wrote 5120 dwords, old-vs-old differs 0
(0 close), old-vs-new differs 311 (12 close); first at arena+0x1a2f40 [+0x1a2f40 old=3f800000 new=00000000] ...
```

Verdicts: `same` (new equals old and old wrote something), `no-arena-writes` (old wrote nothing inside the arena: the
program writes elsewhere or not at all, so it says nothing), `MISMATCH` (differs by more than the old module's own
noise), `noisy` (differs, but no more than the old module differs from itself). "close" counts differing dwords whose
float values agree within 1e-3, so a rounding-only change shows as close and a wrong value does not.

Set `LEONIDA_DIFF_LOG=<file>` for one JSON line per job as well.

## Requirements

- Both packs must use the same descriptor hash and table layout (the runtime picks one for the whole run from the main
  pack). Use a main pack translated with the old pack's settings: `translate_library.sh <disasm> <dir> fnv1a plain`
  with the current translator against the old pack `spirv_fnv1a`.
- It sees only the arena. A program that writes title memory outside it shows `no-arena-writes`.
- It is a diagnostic: the undo copies the snapshot back over what the old module changed, so a dword the CPU writes
  into that region in the few milliseconds of a job can be lost. Do not use it for anything but finding modules.
- The old module is built on a background thread the first time its program is dispatched, so a program is sampled
  from its second dispatch on.

## Settings

| variable | default | meaning |
| --- | --- | --- |
| `LEONIDA_DIFF_PACK` | off | folder of the old pack (holds `library/lib_cs_*.spv`) |
| `LEONIDA_DIFF_RUNS` | 3 | jobs per program |
| `LEONIDA_DIFF_EVERY` | 100 | dispatches of a program between its jobs |
| `LEONIDA_DIFF_AFTER` | 0 | seconds after start before the first job |
| `LEONIDA_DIFF_ONLY` | all | comma list of name parts; only those programs |
| `LEONIDA_DIFF_WINDOW_MB` | 768 | most of the arena a job snapshots (two buffers of this size are allocated) |
| `LEONIDA_DIFF_LOG` | none | JSON-lines file of the results |

## Known limitations (read before acting on a result)

Found by reading the implementation at commit 9be3758 (`DiffExec` in `runtime/shims/d3d12_vulkan_device.cpp`,
`runtime/src/diff_exec.comp`). Until they are fixed, treat every verdict as a lead to confirm with a valid full-game
run (EXPERIMENTS.md), never as a cause.

1. **The old module runs with the new module's metadata.** Only the old pack's `.spv` is read; the twin pipeline uses
   the new pack's pipeline layout and a subgroup size decided from the new pack's `index.json` entry. Where the
   metadata changed between packs (control flow, `lds_bytes`, capabilities), a MISMATCH can come from that rather
   than from a translator bug. Fix: build the twin from the old pack's own index entry, and report "not comparable"
   when the two cannot share one layout.
2. **The window is cut silently.** The compared range ends at the smallest of the arena's high-water mark,
   `LEONIDA_DIFF_WINDOW_MB` (768 MiB) and the arena size, counted from the arena's start. Writes above it are not
   snapshotted, undone or compared, and nothing says so: `same` can mean "nothing looked at". Fix: report the
   high-water mark against the window per job and add an `incomplete` verdict.
3. **Writes outside the window are not undone.** They are seen by the second old run (inflating noise), by the new
   module's run (which then starts from different inputs) and by the game afterwards. This is the likely cause of
   "the old module changes nothing on its first run and something on its second". Fix: snapshot exactly the regions
   the module writes, or run each translation on separate scratch resources.
4. **The verdict compares counts, not addresses.** `MISMATCH` needs more differing dwords than the old-vs-old noise
   count; a real wrong write smaller than unrelated atomic jitter elsewhere is reported `noisy`. Fix: a dword that
   differs old-vs-new and is stable old-vs-old is a real difference whatever the noise elsewhere.
5. **"close" treats every dword as a float**, including integers and pointers. Only apply the tolerance to data
   known to be float.
6. **Snapshot memory placement is not controlled.** The two snapshot buffers (2 x 768 MiB by default) only prefer
   device-local memory and can land in system RAM on a 16 GB machine. Log which one was obtained; smaller,
   region-based snapshots (point 3) shrink this as well.
7. **Lifetime.** The poller is a detached infinite loop; twin builds are detached threads; buffers, pipeline and
   layout are never released; `DiffExec` is a process-wide static bound to the first device. Result slots are never
   reused, so sampling stops silently after 4,096 jobs.
8. **Completion read.** The poller reads a GPU-written marker from host-coherent memory without a host-stage barrier
   or fence wait. The marker is ordered after the results by a full barrier, so stale reads are unlikely in
   practice, but the read is not guaranteed by the Vulkan specification. Cheap fix: a host-stage barrier, or wait on
   the submission's fence or a timeline semaphore.
