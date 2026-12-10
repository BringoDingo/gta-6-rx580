# Handoff for a new team lead: GTA VI on an RX 580 (2026-12-07)

Public version of a private handoff. Left out: local paths, launch commands, the local run scripts and backup
locations. Previous: [HANDOFF_team-lead_2026-12-05.md](HANDOFF_team-lead_2026-12-05.md).

## 1. In short

- **Goal:** run the owner's own game copy on an RX 580 8 GB / Ryzen 5 3600 / Windows 10 / 32 GB PC. Correct graphics
  first, then 30 frames a second or better. The owner's wording on speed (12-05): whatever leads to faster play and
  retains the graphics.
- **Picture:** the best runs draw the prison yard with walls, buildings, people and the watchtower. In about half of
  the runs the watchtower loses its roof and shaft (section 4). **Not fixed.**
- **Speed:** about **0.5 to 0.7 frames a second** in the 3D scenes, 40 to 60 times short of 30.
- **Memory:** pack E (the `fnv1a_fmix32` hash) has held the shader lookup table at 10 MiB in six runs; with pack D it
  reached 2.5 GiB and left as little as 0.1 GB of free RAM.
- **At risk:** about 15 changed or new files not committed, on a disk with silent file corruption.
- **Correction to the 12-06 report:** its watchtower finding came from bis65 and bis66, which ran without the usual
  memory switches and filled their geometry budget. A lead, not a result.

## 2. Decisions waiting on the owner

1. Commit and push the uncommitted work after a review.
2. Repeat the ledger runs with the right switches before building anything further (section 4).
3. What counts as the target: a correct picture, a playable section, or a frame rate.
4. Replacing the game's upscaler.
5. A disk and memory check.

## 3. Runs since the last handoff

Frames a second averaged over 900 to 1,800 s; scenes start at different times, so small differences mean little.

| Run | Pack | What it tested | Frames/s | Watchtower | Lowest free RAM |
|---|---|---|---|---|---|
| bis57 | D | mesh scratch in video memory | 0.67 | whole | 0.18 GB |
| bis58 | D | plus cached arena | 0.54 | broken | 6.6 GB |
| bis59 | D | cheaper fog shaders swapped in and out | 0.57 | whole | 0.10 GB |
| bis60 | D | new runtime with the shader contract | 0.66 | whole | 0.78 GB |
| bis61 | E | first run of pack E | 0.48 | broken | 4.8 GB |
| bis62 | E | repeat | - | not seen | crashed in game code at 541 s |
| bis63 | E | repeat | 0.70 | broken | 7.3 GB |
| bis64 | E | lost-write fix | 0.55 | whole | 6.3 GB |
| bis65 | E | mesh ledger, **switches missing** | 0.47 | whole | 5.5 GB |
| bis66 | E | mesh ledger, **switches missing** | 0.46 | broken | 4.9 GB |

- **Standard switches** (bis57 to bis64): `LEONIDA_GEOMETRY_PAGES=2`, `LEONIDA_GEOMETRY_SHARE=1`,
  `LEONIDA_MESH_SCRATCH_LOCAL=1`.
- Pack D and pack E show no clear speed difference.

## 4. Open picture defect: parts of detailed models go missing

| Whole (8) | Broken (7) |
|---|---|
| bis48, 52, 54, 57, 59, 60, 64, 65 | bis50, 51, 56, 58, 61, 63, 66 |

- It happens with both packs, with geometry pages on or off, with per-frame refresh on or off, and with no refused
  geometry copies.
- **The lost-write fix does not cure it:** the bug was real (a test fails without the fix), but bis66 had the fix and
  the tower broke.

**What the mesh ledger showed (bis65 whole, bis66 broken).** The ledger logs every mesh draw and every dropped draw of
one frame a minute.

- The runtime dropped no mesh draw in either run; all dropped draws (about 90 a frame) were ordinary indexed draws.
- 37 to 39% of indirect mesh draws run with zero groups in both runs; that alone is normal.
- A lead: a few static pipelines have more zero-group draws in the broken run (`MS_VS_Transform_4dbafe93~6`,
  `MS_VS_TransformD_c5fd36bb~23`); for the second, the clamp pass's counters show the zeros were already in the
  game's records.
- Not shown: that any of these draws is the tower.
- Both runs filled the 3 GiB geometry budget before the yard scene, so they may not show the usual mechanism.

**Next steps, in order:** repeat the ledger runs with the corrected script until there is one whole and one broken
tower (at most four runs); if the same pipelines differ, find the compute program that writes those records and
compare its inputs; if nothing differs at the draw records, read the meshlet data with the full mesh probe.

(Done on 12-09 as bis67 to bis72: the lead did not reproduce, and the probe found no difference in the sampled
pipelines' outputs; see [RUN_LOG.md](../RUN_LOG.md).)

Matching draws across runs: argument buffer IDs and offsets change every frame and every run. Within one run, pipeline
plus user dwords 14 and 15 is stable; across runs only content works (pipeline, group count, vertex count).

## 5. Speed and memory

- Where a frame goes (bis52, 1.9 s a frame): GPU 1.36 s (compute 0.72, draws 0.33, mesh passes 0.21, clamp 0.09); the
  submitting CPU thread 1.36 s. Both far over budget; they overlap.
- Without Resizable BAR the 2 GiB buffer arena is system memory; shader reads from it are 20 to 104 times slower than
  from card memory in an offline probe. Moving the mesh scratch to card memory saved about 35 ms a frame; caching the
  arena for the CPU gave nothing.
- `lib_cs_01891` costs about 20 to 340 ms a frame, at a level that differs by run. Cheaper fog variants save about
  15 ms usually and 110 ms when costly; not adopted.
- Upscaler (FSR 4): at least 58 to 60 ms of GPU time per upscaled frame.
- Smart Access Memory is off; it would need a BIOS update and unofficial registry values.

## 6. State of the code at the time

Uncommitted, three pieces (pushed on 12-09 as `877ef146c` and `eeeb48ed3`):

| Piece | Main files | Testing |
|---|---|---|
| Shader translation contract | `shader_contract.h`, `shader_library.h`, `descriptor_table.h`, `rdna2spirv.py` | its tests pass; full suite 39 of 522 fail, all among the 40 old failures |
| Lost-write fix | `d3d12_geometry_views.h` and its test | the test fails without it, passes with it |
| Mesh ledger, `LEONIDA_MESH_LEDGER=<seconds>` | `mesh_probe.h`, `vulkan_replay.h` | worked in two runs; no test |

- Pack E is the pack to use. Six damaged files were found in pack D on 12-05 and replaced; pack C still holds the
  damaged copies. Check a pack before a run with `shader_contract_test --pack <folder>`.

## 7. The test PC: risks

- Silent file corruption on the data disk on 12-03 and 12-05; no disk error logged; cause not established.
- Fatal processor errors on 11-26 and 12-03 with settings that looked overclocked; none in the two days before this
  handoff.

## 8. Rules for anyone continuing

- Ask the owner before any game run; an approval is for its task only. Keep a run under 45 minutes. Enter or 1 typed
  anywhere on the PC can count as the controller's A button.
- Commit or push only when the owner asks. The public repository takes no game addresses and no game data; the
  `origin` remote is the upstream project, do not push there.
- Never share the game copy, run logs, saved frames, ledgers, probe files, crash dumps, pipeline caches, skip lists,
  the local run scripts or the local notes.
- After each run report the page file size and lowest free space on C:, check Windows for hardware errors, display
  resets and crash reports, and stop leftover guard scripts.
- **Check the log, not the command, for which switches a run really used.**
