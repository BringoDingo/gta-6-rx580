# Handoff: GTA VI on an RX 580 through the Leonida Vulkan runtime (2026-12-03, about 17:45)

Public version of a private handoff. Left out: local paths, launch scripts and commands, file names inside the game,
details of the test PC, and session identifiers. It adds to [HANDOFF_full_2026-12-02.md](HANDOFF_full_2026-12-02.md);
where they disagree this one is newer. The same evening's later handoff is
[HANDOFF_2026-12-03.md](HANDOFF_2026-12-03.md).

Marks: **[V]** read in a file, log or command output on 12-03; **[R]** recalled; **[H]** inference.

## 0. Read first

1. **Nothing was committed** at the time: 17 changed or new files, including the only copy of the run-log entries for
   bis34 to bis40 (pushed later that night).
2. **Ask the owner before a game run.**
3. **The PC's memory was new and unstable.** RAM doubled to 32 GB; two unexpected restarts with a fatal CPU cache
   error. Check Windows' WHEA-Logger events before trusting a run; build with two jobs.
4. **The game's scene was still not drawn.** The earlier "valid pass" verdicts only ever showed sky.

## 1. Where it stood

- Boots, loads, plays the intro, reaches the take-control prompt. [V]
- With **pack D** the 64-row stripes are gone (bis34, bis35). [V]
- At the prompt: a sunrise sky and horizon, **no character and no walls**. The playable section is a prison. [V; the
  "no scene geometry" reading is H]
- About 1.16 frames a second with pack D against 1.40 with pack C. [V]

## 2. What happened since 12-02

- An overnight sweep found wave32 compute running 64 lanes wide as the stripe suspect.
- **Fix:** translator flag `--wave32-split-compute`. 17 of 17 affected group shapes were wrong on the card before, 0
  after. **Pack D** = pack C plus 215 retranslated compute programs. [V]
- **bis36 geometry counters:** at the prompt 93 to 100% of indirect geometry records are empty; surviving mesh draws
  barely leave the clipper (shadow atlas: about 958,000 triangles in, 78 out a frame). [V]
- **bis37:** skipping occlusion-pyramid and previous-frame culling changed one minor pass; picture the same.
- **bis38, bis39:** the direct depth draws with no output are hair-strand shadows, whose strand points are mostly
  zero. Does not explain the missing scene.
- **bis40:** first mesh probe run (section 3).

| Run | What | Outcome |
| --- | --- | --- |
| bis34 | pack D | prompt over sunrise, no stripes; an unexplained near-freeze at 1,200 to 2,400 s |
| bis35 | repeat | same picture, no freeze |
| bis36 | + geometry census | counters above |
| bis37 | + 29 occlusion programs skipped | same picture |
| bis38 | + depth probe | ended by hand |
| bis39 | + patched hair vertex shader | ended by hand |
| bis40 | + census + mesh probe, first on 32 GB | prompt reached; closed at 1,961 s |

## 3. Best lead: what the mesh programs put out

The game draws its scene with mesh shaders; this card has none, so the runtime runs them as compute into a scratch
buffer and draws from that. The probe (`runtime/src/mesh_probe.h`) copies that output aside.

- In the six saved sunrise frames of bis40, about **96% of sampled passes ran no thread group**. In the slots of those
  that ran, 829 to 946 triangles a frame repeat a corner; 10 could be visible. [V]
- 2 of the 10 land exactly on the small shifting orb in the sky, so mesh output, raster and shading work when the data
  arrives. The other 8 are character shadow casters.
- The unusable output has as many vertices as triangles, triangle k = (k, k, k). In the shadow mesh shader read, each
  instance's vertex and triangle counts are meshlet-record fields plus one, so a record reading zero produces exactly
  this. [V]
- **[H]** For most draws that run, the meshlet records read as zero, or the index choosing them is wrong.

**Next step proposed:** run the same probe with input capture (the draw's descriptor tables, meshlet records and
visible list), then: records zero → look at the upload or copy of geometry; records fine but list empty → the culling
programs that write the list; both fine → translation or addressing of the mesh program.

(Later that evening bis41 drew the world: the cause was two unset memory budgets, `LEONIDA_TITLE_WINDOWS_MB` and
`LEONIDA_GEOMETRY_MB`.)

## 4. Other open leads

- **Indirect indexed draws are all dropped** without `maintenance5`: about 85 calls a frame, 7 not empty. Real
  geometry is missing here. Idea: bound the indices in the clamp pass.
- Why 96% of mesh passes get no groups.
- Pack D: `lib_cs_01891`, `01912`, `01914` take far longer than in pack C though the files are equal.
- bis34's near-freeze (700 ms a submission, about 900,000 page faults a second). Not seen again.
- The sunrise is very bright; no reference compared.
- Hair strand points are zero. Not traced further.

## 5. State of the code at the time

| Change | Files | Default |
| --- | --- | --- |
| wave32 split (the stripe fix) | `tools/rdna2spirv.py`, `tools/rx580/translate_full_pack.sh`, `tests/semantic/test_wave32_split_compute.py` | translator flag |
| geometry census, `LEONIDA_GEOMETRY_CENSUS` | `geometry_census.h`, `indirect_clamp.comp`, `vulkan_indirect_clamp.h`, `vulkan_backend.h`, `vulkan_device_fault.h`, `vulkan_replay.h`, `indirect_clamp_test.cpp` | off |
| depth probe, `LEONIDA_DEPTH_PROBE` | `fsdraw_probe.h`, `d3d12_com.cpp` | off |
| mesh probe, `LEONIDA_MESH_PROBE` | `mesh_probe.h`, `shader_library.h`, `vulkan_replay.h`, `d3d12_vulkan_device.cpp` | off |

- Check before committing the translator change: one edited lane shuffle also applies to pixel shaders without the
  flag. Byte equality was checked for the 215 compute programs only.
- Known test failures then: `d3d12_draw` and three stateful indirect pixel tests, from test shaders that declare 144
  push-constant bytes on a card that allows 128 (fixed later in `0b9c97a66`).

## 6. Rules

- Ask the owner before any game run; keep runs under 45 minutes. Enter or 1 typed anywhere on the PC can count as the
  controller's A button.
- Commit or push only when the owner asks. No per-executable addresses or game data in the repository.
- Comparison runs: one change at a time, judged at the prompt with pipelines ready.
- Report page file size and lowest free space on C: after each run.
