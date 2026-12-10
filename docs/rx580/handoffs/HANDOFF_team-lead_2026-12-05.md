# Handoff for the team lead: GTA VI on an RX 580 (2026-12-05)

Public version of a private handoff. Left out: local paths, launch commands and the local run scripts. Previous:
[HANDOFF_2026-12-03.md](HANDOFF_2026-12-03.md).

## 1. In short

- **Goal:** run the owner's own game copy on an RX 580 8 GB / Ryzen 5 3600 / Windows 10 / 32 GB PC. Correct graphics
  first, then 30 frames a second or better. Current focus: the Vulkan runtime.
- **Picture:** the best runs draw the prison yard with walls, buildings, people and the watchtower. Parts of detailed
  models still go missing in some runs (section 4).
- **Speed:** about **0.55 frames a second** in the 3D scenes, about 55 times short of 30.
- **Memory:** with shifted geometry pages (off by default, under suspicion for one picture fault) the 3 GiB geometry
  budget no longer fills (no refused copies in bis53, bis54, bis56).
- **Correction:** the conclusion that one speed setting (per-frame refresh) breaks the watchtower does not hold; the
  newest run broke it with that setting off.
- **At risk:** the work since 12-03 night was not pushed, on a disk that had shown silent file corruption.

## 2. Questions for the owner

1. What counts as the target: a correct picture, a playable section, or a frame rate?
2. May the unpushed work be committed and pushed after a review?
3. Next picture step: find where the missing model parts are lost (draw never issued, skipped by the runtime, or
   issued with empty data) before more memory or speed work.
4. Replacing the game's upscaler: needed for 30 frames a second, far from enough.

## 3. Runs since the last handoff (pack D)

| Run | Change | Frames/s | Picture and outcome |
|---|---|---|---|
| bis44 | 3 GiB geometry budget | 0.60 | walls and buildings missing: junk requests filled the budget (inferred) |
| bis45 | plus per-frame refresh | 0.86 | walls missing |
| bis47 | conservative raster fallback | - | game code crashed at 519 s; cause unknown; not repeated |
| bis48 | plus 256 MiB limit on one view | 0.47 | **walls back**, tower whole; budget full after about 16 min |
| bis49 | plus per-frame refresh | 0.65 | budget full by 10 min, walls missing |
| bis50 | plus sharing of contained copies | 0.58 | walls; **tower only its top** |
| bis51 | plus geometry pages, per-frame refresh | 0.75 | **tower only its top** |
| bis52 | per-frame refresh off | 0.52 | tower whole; 6,073 refused copies late |
| bis53 | plus shifted pages | 0.55 | refused copies 0; no pictures saved |
| bis54 | same, pictures saved | 0.55 | tower whole; **people in the yard have no heads** |
| bis55 | same plus page check | - | stopped within a minute (launch mistake) |
| bis56 | same plus page check (20 min) | about 0.6 | heads present; **tower loses roof and shaft** |

Per-frame refresh means refreshing copied game memory once a frame instead of before every submission.

## 4. Open picture defect: parts of detailed models go missing

| | whole | broken |
|---|---|---|
| Watchtower | bis48, bis52, bis54 | bis50, bis51, bis56 |
| Heads of people | bis48, bis50, bis51, bis52, bis56 | bis54 |

- In bis51 and bis56 a plain version of the tower is complete, and the detailed version that replaces it about 30
  frames later lacks the roof and shaft; it stays that way to the end of the run.
- Neither per-frame refresh nor geometry pages is needed to break the tower (bis56, bis50). Whether either raises the
  chance is unknown.
- A known lost-write bug affects private geometry copies only; bis56 had none, so it does not explain bis56.
- That heads and tower are one fault is a guess, not shown.
- The page check ran 236 times in bis56 and found nothing; it cannot see pages rewritten between two checks.

Other visible defects: flat square blocks, dots on skin, very bright frames at some scene changes. Input in the runs is
scripted, so play past the take-control screen is untested.

## 5. Speed

- A frame takes 1.5 to 2.1 s; the GPU is busy for 1.2 to 1.4 s of it, 35 to 40 times the 33 ms available at 30 frames
  a second. CPU submission work overlaps and is also far over budget.
- The game's upscaler (FSR 4, a neural network) costs at least 58 to 60 ms of GPU time per upscaled frame on this card.
- Three fog and cloud programs are 33 to 64% of listed compute time.
- Per-frame refresh raised speed (0.52 to 0.75, 0.60 to 0.86) but can leave stale data, so it stays off.
- Shader building is not what slows the usual route.
- The D3D12 route on a VIctory-based fork has not been touched since 12-03 (intro scenes at 5 to 14 frames a second,
  then a crash).

## 6. The 12-04 strategy, item by item

| Item | State |
|---|---|
| Automated shader-pack reduction | not built |
| 64-row stripes | **gone** with pack D (bis34, bis35) |
| Three-level test loop | level 1 (translate, validate all 29,280 modules) and card tests exist; capture and replay not built |
| Shader provenance record | not built |
| FMIX32 experiment | pack E (pack D with FMIX32) built; not run |
| Hardware stability | 32 GB; guard scripts and limited compile threads |
| Offline graphics harness | a shader browser was built; RenderDoc cannot be used on this card |

FMIX32 matters because with pack D's hash the shader lookup table sometimes grows to 2.5 GiB of system memory (bis44,
bis45, bis50, bis51); free RAM fell as low as 0.06 GB.

## 7. State of the code at the time

- Committed locally, not pushed: `0b9c97a66` (nine old test failures: test shaders used more push-constant bytes than
  the card allows), `2c72f6341` (shader browser), `30ed9da68` (geometry pages, shader progress bar, warm-up from all
  recorded runs, view-size limit, copy fixes).
- Not committed: shifted page stores (`LEONIDA_GEOMETRY_PAGES_SHIFT=1`) and the page check
  (`LEONIDA_GEOMETRY_PAGES_CHECK=1`), both off unless set, with tests.
- Known bug, confirmed offline, not yet fixed: if the refresh must skip a view because one 64 KiB block of it cannot be
  watched, a change to another block of that view can be lost (`GeometryViews::refresh`; fixed later in
  `877ef146c`).

## 8. The test PC: risks

- Silent file corruption on the data disk on 12-03; cause not established; no disk or memory test since.
- Fatal processor errors on 11-26 and 12-03 (last 12-03 18:48), with processor and memory settings that looked
  overclocked; a BIOS change was recommended. No hardware error since the evening of 12-03.

## 9. Rules for anyone continuing

- Ask the owner before any game run. Keep a run under 45 minutes. Enter or 1 typed anywhere on the PC can count as
  the controller's A button.
- Commit or push only when the owner asks. The public repository takes no game addresses and no game data.
- Never share the game copy, run logs, saved frames, crash dumps, pipeline caches, skip lists, the local run scripts
  or the local notes.
- After each run report the page file size and lowest free space on C:, check Windows for hardware errors, display
  resets and crash reports, and stop leftover guard scripts.
