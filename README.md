# gta-6-rx580

**A fork of Leonida (Leonida Continued / `ProjectLeonida/mandy`) that aims to run Grand Theft Auto VI (Xbox Series
build) on RX 580-class graphics cards: GPUs without mesh shaders, without Direct3D 12 shader model 6.6 and without
the newest Vulkan extensions.**

> [!IMPORTANT]
> **This is NOT Leonida.** It is a separate fork with a different goal. It is not made by, endorsed by or affiliated
> with the Leonida project, its maintainers or Rockstar Games / Take-Two. Leonida's own project page and Discord are
> the place for Leonida; do not report problems from this repository to them.

> [!WARNING]
> **Our version is not playable yet.** On the one machine it has been tested on, it boots the game, loads, plays the
> intro, reaches the first "take control" prompt and draws the opening 3D scene, but at under two frames a second,
> and parts of some models are missing in about half the runs. There is nothing here to play yet. See
> [Where it stands](#where-it-stands).

> [!NOTE]
> This repository **does not contain the game, keys, shaders made from the game, captures or any executable**, and
> it does not explain how to get them. You need your own copy, with its files already readable on disk. Nothing here
> decrypts or works around any protection. Never share the files it creates.

## Why this fork exists

Leonida's playable runtime (`d3d12/`, `leonida.exe`) needs a Direct3D 12 card with shader model 6.6 **and mesh
shaders**: roughly NVIDIA RTX 20-series and newer, or AMD RX 6000 and newer. The game draws most of its world with
GPU-driven mesh shaders, so older cards cannot run that path at all. This fork asks whether a card like the RX 580
(Polaris, 2017, 8 GB) can run the game anyway, however slowly, by turning those mesh-shader draws into ordinary
compute and graphics work.

## How this fork differs from other projects

| | Leonida / Leonida Continued (`mandy`) | Other community forks and launchers | **gta-6-rx580 (this repo)** |
|---|---|---|---|
| Runtime we are talking about | `d3d12/` Direct3D 12 runtime (`leonida.exe`), from VIctory | VIctory forks, Rust continuations, launcher bundles: every one we looked at (2026-11-29) is Direct3D 12 | `runtime/` Vulkan runtime (`gta6rt`), which upstream treats as secondary and has never shown a world frame on |
| GPUs it needs | SM 6.6 and mesh shaders (RTX 20+, RX 6000+) | the same | Targets cards with **neither**; tested on an RX 580 |
| Mesh shader draws | run natively | run natively | **run as compute**: indirect mesh draws are expanded by a compute pass that writes each mesh dispatch and its vertex draw |
| Goal | a steady 30 rendered frames a second at Series X settings | the same | a correctly drawn world on old hardware, then 30 frames a second |
| Memory | measured on a 32 GB PC | measured on 32 GB PCs | run on 32 GB of RAM (16 GB until 2026-12-04), with a guard script, a bounded capture ring and the largest texture mip left out of big sampled-only textures on GPUs under 12 GiB |
| Status in the README | "playable in the open world" | varies | **not playable**; this README says what is and is not drawn |

What this fork has added on top of upstream's Vulkan runtime (all in the git history, small commits you can read):

- Indirect mesh draws as compute (`LEONIDA_MESH_INDIRECT`), the main step toward drawing the world on a card without
  mesh shaders.
- Per-shader GPU time from timestamp queries (`LEONIDA_GPU_PROFILE`), which is how we found where the GPU time goes.
- Keeping chosen compute programs fully optimised (`LEONIDA_OPTIMIZE_COMPUTE`, `LEONIDA_FAST_COMPUTE_MIN_BYTES`) while
  everything else compiles quickly, and a shorter start-up compile.
- Cheaper per-submission CPU work: a cached shadow page query (`LEONIDA_SHADOW_QUERY_CACHE`), less logging per memory
  commit, shadow walk timers.
- A frame capture ring (`LEONIDA_CAPTURE_RING`, `LEONIDA_CAPTURE_AFTER`) that keeps the last N screenshots through a
  long run, with a bulk copy so capturing no longer slows the game, and `boot.ps1 -NoD3d12Trace`.
- Shader-pack comparison tools in [`tools/rx580/`](tools/rx580/README.md): translate the library with chosen
  settings, build hard-linked hybrid packs, a guard that kills the run before the PC stalls.
- A written trail of every run and what it showed: [`docs/rx580/RUN_LOG.md`](docs/rx580/RUN_LOG.md).

**How it works:** [docs/rx580/GUIDE.md](docs/rx580/GUIDE.md) follows the build and run commands through to a draw on the card;
[docs/rx580/SWITCHES.md](docs/rx580/SWITCHES.md) lists every switch.

## Where it stands

Test machine: Radeon RX 580 8 GB, Ryzen 5 3600, 32 GB RAM, Windows 10, game on a hard drive.

| | |
|---|---|
| What works | the game boots, loads, plays the intro, reaches the first "take control" prompt and draws the opening yard scene (walls, buildings, people); menus and HUD render; 30-minute runs usually finish without faults |
| What does not | parts of some models (the watchtower's roof and shaft, window frames, some people) are missing in about half the runs; input in the runs is scripted, so play past the prompt is untested |
| Frame rate | about 1 to 1.7 frames a second in the 3D scene in the last measured runs (2026-12-17) |
| Fixed along the way | the missing world (a translator step, `unwrap_known_pc_guards`, now off for the library), the 64-row stripes (`--wave32-split-compute`), slow library compute (plain table layout), the descriptor table growing to 2.5 GiB (`fnv1a_fmix32` hash) |
| Setup needed | several `LEONIDA_*` settings that the scripts do not yet apply by themselves; see STATUS.txt |

Full status and the open problems are in [`docs/rx580/STATUS.txt`](docs/rx580/STATUS.txt).

## Trying it

This is a research fork, not a package. If you want to reproduce the runs:

1. Build the Vulkan runtime from `runtime/` (see [`docs/first_run_ui.md`](docs/first_run_ui.md)) and translate the
   shaders with `make_game.py` or the helpers in [`tools/rx580/`](tools/rx580/README.md).
2. Start it through `scripts/windows-boot/boot.ps1` with your own game folder. A run needs several `LEONIDA_*`
   settings, including the title watchdog kick and two state addresses **measured from your own copy of the
   executable** (upstream deliberately does not publish them). The run log lists every setting we use by name.
3. Keep a free system drive and a guard running (`tools/rx580/guard.ps1`): a run can still exhaust RAM.

Expect 30 to 45 minutes per test, and no playable result.

## Relationship to upstream

This repository carries the full history of Leonida Continued (`ProjectLeonida/mandy`) and, before it, NotRexed's
[Leonida](https://github.com/ItsNotRexed/Leonida); the commits by `local` are this fork's own. Upstream's README is
kept at [`docs/UPSTREAM_README.md`](docs/UPSTREAM_README.md) for reference. Its status table, requirements and
"playable" claims describe upstream's Direct3D 12 runtime on modern NVIDIA/AMD cards, **not this fork**. Credit for
the loader, the shader translator, the Vulkan layer and everything else we build on belongs to NotRexed, Marvisak
(VIctory), the contributors named in upstream's README and in the history.

Upstream fixes are merged in from time to time; this fork's changes are kept small and in separate commits.

## License

GPLv3 (or any later version), as upstream. See [LICENSE](LICENSE). Third-party code keeps its own license.

Grand Theft Auto and all related names are trademarks of their owners. This project is not affiliated with or
endorsed by them.
