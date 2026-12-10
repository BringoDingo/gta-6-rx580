# Handoff: GTA VI on an RX 580 through the Leonida Vulkan runtime (2026-12-02, late evening)

Public version of a private handoff. Left out: local paths, per-executable addresses, the run environment and launch
commands, file names and offsets inside the game, crash addresses, names of people and third-party builds, and details
of the test PC beyond the summary below. Run details are in [RUN_LOG.md](../RUN_LOG.md).

Marks: **[V]** read in a file, log or command output when this was written; **[R]** recalled, not rechecked;
**[H]** inference or hypothesis.

## 1. Summary

**Goal.** Run the owner's own GTA VI dump (Xbox Series 1.0.2.1) on an RX 580 8 GB, Ryzen 5 3600, 16 GB RAM (at the
time), Windows 10. Correctly rendered graphics first, then 30 frames a second or more.

**Where things stood.**

- The game boots, loads (about 12 minutes), plays the intro and reaches the take-control prompt. [V]
- With pack C (`spirv_nounwrap_C`) the picture draws, covered by 64-row horizontal stripes (bis32). [V]
- The missing picture with the current translator was traced to `cfg_structure.unwrap_known_pc_guards`; the fork
  opts out of it for the library (`--no-unwrap-pc-guards`), it does not fix it. [V]
- The picture is not correct (stripes, overexposure, skipped indirect draws); about 1.4 frames a second. [V]
- bis33 (pack A, synchronous builds): inconclusive, ran out of time. [V]
- Repository clean and pushed at `f608ae9a6`. [V]

**Best next step [H].** Test offline whether translated wave32 compute programs give wrong results when the RX 580
runs them 64 lanes wide. It is the cheapest test of the main stripe lead (section 6). If clean, find the first
rendering pass that shows the 64-row pattern.

(Later: the wave32 lead was right. `--wave32-split-compute` removed the stripes from pack D on 2026-12-03.)

## 2. How it got here

- **11-24:** first boot; DirectStorage shim; translator speed flags; 128-byte push-constant fallback. Early crashes in
  the title's watchdog.
- **11-25:** mesh shaders run as compute on devices without `VK_EXT_mesh_shader` (`63bcdd0b6`).
- **11-26:** compile-time cuts, keyboard as pad, `LEONIDA_TEXTURE_MIP_DROP`. **Discovery:** the world is drawn with
  indirect mesh draws. The title's watchdog ends a run at about 605 s unless it is kicked (a per-executable setting,
  not published).
- **11-27:** world reached but black; indirect mesh draws as compute (`7047f1a31`). The first such run froze the PC.
- **11-28:** C: had filled up (the likely cause of the stalls); captures moved off C:. First scene with horizontal
  lines. DirectStorage BCPack failures were all one missing profile.
- **11-29:** first real world frame, with bands of 64 rows. "1.5 fps loading" was our own capture code. GPU profile,
  compute optimisation, shadow query cache, page-commit logging fix: 0.2-0.4 to 1.6-2.0 frames a second. Then
  everything re-translated with `fnv1a_fmix32`: grey world, library compute 3 to 20 times slower.
- **11-30:** regression confirmed; not the hash; the tagged table layout causes the slowness; the missing world comes
  from new translator output in non-hot library modules. Repository published.
- **12-01:** **method correction:** only runs that reach the prompt count; earlier module-bisect claims withdrawn.
  DiffExec added. Bisect by translator commit instead: **bis25 (today's translator without the unwrap) draws**.
- **12-02:** `--no-unwrap-pc-guards`; full-pack script. **Discovery:** the 11-29 default pack had no `mesh_vs` files,
  so it could not draw mesh geometry at all. bis29 (pack B) and bis32 (pack C) draw; bis27, bis28 (pack A) and bis31
  (pack C) black with pipelines not ready. Comparisons move to synchronous builds; pack C made the default.

| Run | Pack | Outcome |
| --- | --- | --- |
| gpu17 | old pack | world, striped |
| bis22 | translator state C | valid fail |
| bis23 | translator state B | valid fail |
| bis25 | current translator, no unwrap | **valid pass** |
| bis26b | bisect pack | valid fail |
| bis27, bis28 | pack A | black (pipelines not ready) |
| bis29 | pack B | **valid pass** |
| bis30 | pack C | crash in title code, not valid |
| bis31 | pack C | black |
| bis32 | pack C | **valid pass** |
| bis33 | pack A, synchronous | inconclusive |

## 3. State at the time

- **Working pack:** pack C, every stage from the current translator, `fnv1a` hash, plain table,
  `--no-unwrap-pc-guards` on the library only. Pack B also worked.
- **Performance, bis32:** 1.43 frames a second, about 39 submissions a second; per submission heaps 12.9 ms,
  shadows 4.0, replay 3.2. GPU profile (10 s): direct queue 53% busy; dispatch 3,032 ms, draw 1,030, indirect clamp 886
  (53,947 runs), mesh-as-compute 229. Costliest: `lib_cs_01914`, `01912`, `01891`. About 0.38 s of direct-queue GPU
  time a frame [H]. 30 frames a second is not close on this path.
- **Memory:** runs committed 34 to 42 GB on 16 GB of RAM. The "page file 25 GB" figures in the run log are its
  allocated size; peak page-file use over the day was about 5.9 GB.
- **Method:** a run counts only at the prompt with pipelines ready; change one thing per comparison; synchronous
  builds for comparisons.

## 4. Dead ends

| Tried | What happened |
| --- | --- |
| D3D12 runtimes | need SM 6.6 and mesh shaders; not on this card |
| `LEONIDA_TITLE_MEMORY_MB=10240` | slower load |
| `LEONIDA_COMPILE_GATE=0` | stalls, crash, device lost |
| Synchronous builds with a cold cache | Windows "Application Hang" kill |
| Blaming the hard drive for slow loading | it was our capture read (`7dab44cb1`) |
| `LEONIDA_SHADOW_ALIAS_MS=250` | no effect |
| `LEONIDA_CONSOLE_HEAP_GPU=1` | no gain |
| Full `fmix32` re-translation of 11-29 | grey/black, slow; confounded by the tagged layout, the unwrap and missing `mesh_vs` |
| Tagged descriptor layout | compute 3 to 20 times slower |
| Hash as cause of the missing world | bis1 still failed |
| About 20 module-bisect runs | invalid method; replaced by commit bisect |
| DiffExec suspect lists | did not break the world on their own |
| Offline oracles and a control-flow fuzzer | no difference found; they do not generate barriers, LDS, wave ops |
| Black pack A runs as evidence against `fmix32` | pipelines were not ready; no longer counted |

## 5. Odd findings

1. **bis30:** the title stopped on its own breakpoint after about 233 s; a bounded append into a 96 KiB buffer
   overflowed with 56 copies of one block differing only in a fade value. Did not recur.
2. **Title card.** Brightness data does not confirm the run log's claim that bis32 showed the "Nine months ago" card;
   treat that statement as unconfirmed.
3. **Prompt box brightness** differs between runs; a fade may explain it.
4. **Two DirectStorage reads of one map file fail in most runs** (zlib bad header), passing and failing runs alike.
   Could be the dump, the shim's reading of the request, or harmless.
5. **Millions of views get no backing memory** and are written empty, so stores through them are lost. Not looked at.
6. **First-chance access violations** in the runtime reading reserved memory, a few per run; runs continue.
7. **Same files, different picture:** pack C black in bis31, drawn in bis32; pipeline readiness is the likely reason.
8. **About 8% missing draws does not explain a fully black frame.**

## 6. Open questions and the stripe lead

Open: why removing tautological `%pc` guards breaks the world; where the 64-row stripes first appear; whether
`fnv1a_fmix32` works; which pass overexposes; what the skipped indexed indirect draws contain.

The stripe lead [H unless marked]: the card runs subgroups of 64 only, while 1,529 of 2,684 library modules ask for
32 [V]. In `tools/rdna2spirv.py` the per-half handling of a wider subgroup is switched on for pixel shaders only; for
wave32 compute the cross-lane operations (source lane, votes, lane gathers, read-first-lane) are not split by half, so
with 64 threads in one physical subgroup the second console wave can see or mix with the first [V: code read]. 101
wave32 library compute modules have more than 32 threads per group. Another project on the same GPU reported a
similar lane-width bug and no stripes.

Order of work proposed: offline wave32-on-64 test; fix and translate the exposed modules if it fails; find the first
pass with the 64-row pattern; bound indexed indirect draws in the clamp pass; rerun pack A synchronously; then speed.

## 7. Notes on other work

A review of a public VIctory-based fork that runs on an RX 580 (D3D12, its own translator to DXIL) was attached to
the private version. Points taken from it: check wave size for the stripes; ray-tracing passes that draw nothing on a
card without RT can be skipped; emulated mesh draws need enough output room or objects vanish; screen-probe temporal
resolve must run or daylight goes black; title thread priority can starve submission; CPU-side copy-back and heap work
are the costs to cut. Its reported speed (10 to 18 frames a second) was on 32 GB of RAM.
