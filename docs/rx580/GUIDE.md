# How it works: from command to picture on an RX 580

This guide follows the fork from the commands you type to the pixels the card draws, then says what had to change to
get that far on an RX 580. It is an overview. The formats and the translator/runtime contract are specified in
[`docs/design.md`](../design.md) and [`docs/d3d12_vulkan.md`](../d3d12_vulkan.md), and every environment variable is
listed in [SWITCHES.md](SWITCHES.md). For the current frame rate and open problems, read [STATUS.txt](STATUS.txt).

**The project is not playable.** Nothing here contains the game, and nothing here decrypts or works around any
protection. You need your own copy with its files already readable. Everything built from it (shaders, captures,
logs, dumps) stays on your machine.

## Contents

1. [The idea in one picture](#1-the-idea-in-one-picture)
2. [Command one: build the port](#2-command-one-build-the-port)
3. [Command two: build a shader pack for the RX 580](#3-command-two-build-a-shader-pack-for-the-rx-580)
4. [Command three: run the game](#4-command-three-run-the-game)
5. [Inside the runtime](#5-inside-the-runtime)
6. [One draw, from the game to the GPU](#6-one-draw-from-the-game-to-the-gpu)
7. [What we changed to fit an RX 580](#7-what-we-changed-to-fit-an-rx-580)
8. [The settings a run uses](#the-settings-a-run-uses)

## 1. The idea in one picture

There is no emulator. The console executable's x86-64 code runs directly on the PC's processor. What has to be
replaced is everything around it: the console's system libraries, its graphics API, and its GPU programs.

```
                 build time (once per game copy and per translator change)
 your game files ──> carve shaders ──> disassemble ──> rdna2spirv.py ──> shader pack (SPIR-V + index.json)

                 run time
 game executable ──> PE loader ──> game's own x86-64 code
                                      │ calls imports
                                      v
                          shims (runtime/shims/): files, memory, input, audio, console services
                                      │ console D3D12 calls
                                      v
                          D3D12-on-Vulkan layer ──> Vulkan driver ──> RX 580 ──> window
                                      ^
                                      └── shader pack, looked up by the hash of each console program
```

Two runtimes exist in this repository. This fork uses `runtime/` (the Vulkan one, built as `gta6rt.exe`).
`d3d12/` (`leonida.exe`) is upstream's Direct3D 12 runtime; it needs mesh shaders and shader model 6.6, which the
RX 580 does not have.

## 2. Command one: build the port

```powershell
python -I make_game.py --game <your package folder> --out <output folder> --descriptor-hash fnv1a_fmix32 --mesh-compute --pc-tail-ubo
```

`make_game.py` runs these stages, listed here with what each produces. `--stages` picks a subset.

| Stage | What it does | Output |
|---|---|---|
| `check` | Finds and verifies the game files. `--check` stops here. | a report |
| `shaders` | Carves shader containers from the archives and the executable, unpacks the native RDNA2 code, disassembles it (`llvm-mc`), translates it to SPIR-V in parallel shards, and builds the lookup tables. | `<work>/shaders/` |
| `assets` | Exports models, texture dictionaries and audio banks from your copy. It is the largest stage on disk. | `<work>/assets/` |
| `runtime` | Builds `gta6rt.exe` and its helper DLL with CMake and Ninja, then writes `game_path.txt` and `shader_path.txt` next to them. | `<output folder>` |
| `pipelines` | Compiles Vulkan pipelines ahead of time into the pipeline cache. | cache and journal |

`shaders`, `assets` and `runtime` run side by side; `pipelines` waits for the shaders and the runtime. Expect
hundreds of GB of intermediate files and hours of work. A rerun reuses translated output unless the translator
sources, the wave64 mode or the fallback flags changed.

How the command-line options turn into work:

| Option | Where it ends up |
|---|---|
| `--game`, `--pick`, `--find` | which package folder the stages read |
| `--out`, `--work` | where the finished port and the intermediate files go |
| `--jobs` | translator shards and compile workers |
| `--descriptor-hash`, `--mesh-compute`, `--pc-tail-ubo`, `--loop-limit`, `--compact-spirv`, `--no-float-controls`, `--*-fallback`, `--mesh-serial-waves`, `--native-mesh`, `--wave64-emulate` | passed to `tools/rdna2spirv.py` |
| `--runtime-build`, `--no-sdl3` | the CMake build of the runtime |

`LEONIDA_TRANSLATE_EXTRA` appends further translator flags to every shard.

Note that `make_game.py` writes the `tagged` descriptor table and has no option for the other. The fork's measured
packs use the `plain` table, which is why it has its own pack script.

## 3. Command two: build a shader pack for the RX 580

`tools/rx580/translate_full_pack.sh` rebuilds a whole pack from disassembly that the `shaders` stage already
produced. It is a bash script (Git Bash on Windows). Run it while the game is not running.

```bash
COMMON_EXTRA=--wave32-split-compute bash tools/rx580/translate_full_pack.sh <work>/shaders <pack folder> fnv1a_fmix32 --no-unwrap-pc-guards
```

Arguments, in order: the shader work folder, the output pack, the descriptor hash, then flags that apply to the
pipeline library pass only. Every pass gets `--mesh-compute --pc-tail-ubo --descriptor-table plain` and the chosen
hash. The passes are: game shaders, upscaler programs, BVH builder programs, pipeline library, executable programs,
the native pipeline index, the mesh vertex stages (`tools/mesh_compute_vs.py`) and `stage_facts.tsv`.

The three choices that matter:

| Choice | Why |
|---|---|
| `fnv1a_fmix32` + `plain` table | A much smaller descriptor table, and the `tagged` layout made library compute 3 to 20 times slower on this card. |
| `--wave32-split-compute` | Polaris only runs 64-wide subgroups; wave32 programs have to keep their votes and shuffles inside each half. |
| `--no-unwrap-pc-guards` (library) | With the guards removed, the game's 3D world was not drawn. |

Check a finished pack offline before using it:

```powershell
runtime\build\shader_contract_test.exe --pack <pack folder>
```

## 4. Command three: run the game

For test runs use the boot script. It sets the standard variables, starts the runtime, stops it after a time limit
and writes the logs.

```powershell
powershell -NoProfile -File scripts\windows-boot\boot.ps1 -Name myrun -Seconds 600 -GameDir <game folder> -Shaders <pack folder>
```

What happens to that command:

1. **Parameters are resolved.** Each path comes from the parameter, else an environment variable (`GTA6RT`,
   `LEONIDA_GAME_DIR`, `LEONIDA_EXE`, `LEONIDA_SHADERS`, `LEONIDA_RUNS`), else the side files, else a default.
2. **The environment is set.** Script defaults apply only where your shell left a variable unset. Capture, input
   script, shader path and stack dumps always come from the script. `-SetEnv` and trailing `KEY=VALUE` arguments
   override everything; an empty value removes a variable.
3. **A lock is taken**, so only one game runs at a time.
4. **The runtime starts:** `gta6rt --run <exe> --game-dir <dir> --overlay <dir> --trace <file>`, plus
   `--trace-d3d12` unless `-NoD3d12Trace` is given.
5. **After `-Seconds`** the process is stopped, `tools/boot_trace.py` summarises the trace, the environment is
   restored, and the run folder holds the log, summary, digest and captures.

`scripts/play.ps1` is the plain launcher without the time limit and capture.

### What `gta6rt` does with its arguments

| Mode or option | Meaning |
|---|---|
| `--run <exe>` | load the executable and run it |
| `--dry-run <exe>` | map it and bind imports, report, run nothing |
| `--init <exe>` | also run the TLS callbacks and `DllMain` |
| `--first-run-ui <exe>` | `--run` with a preset profile (Vulkan, 2 GiB arena, on-demand pipelines, frame pacing, keyboard pad) |
| `--game-dir`, `--overlay` | the package drive the title reads, and the folder its writes go to |
| `--mods` | folder of runtime mods |
| `--trace FILE`, `--trace-d3d12` | record shim calls; also record D3D12 calls |
| `-- args...` | passed to the game |
| `--precompile-pipelines` | compile the pack's pipelines and exit (`--threads`, `--filter`, `--names-file`, `--limit`, `--list` and others) |
| `--compile-server` | internal: the separate compile helper process |

For `--run`, in order:

1. Parse arguments; exactly one mode is allowed. Check the processor has AVX.
2. Turn paths absolute. Relaunch once if needed to reserve the image's address range.
3. Set up the file system: the game folder is read-only, writes go to the overlay.
4. Install the fatal-exception filter, load mods, and start emulating the few CPU instructions the console has and
   the PC may not (`SSE4a`, `CLZERO`, `MONITORX`, `CLWB` and others).
5. The PE loader maps the executable, applies relocations, binds every import to a shim, to a host function, to a
   module, or to a stub that reports itself, registers unwind tables and static TLS.
6. Run TLS callbacks and `DllMain`, report the import bindings, apply `LEONIDA_TITLE_PATCH` and start the
   diagnostic threads that were asked for.
7. Call the game's entry point on its own thread.
8. On exit or crash: report unimplemented calls, write a dump if asked, save the pipeline caches.

## 5. Inside the runtime

### Shims

The game imports console functions. `runtime/shims/` implements them:

| Area | Shims |
|---|---|
| Graphics | `d3d12_xs*.cpp` (console interfaces), `d3d12_vulkan_device.cpp` (the Vulkan-backed device), `xbox_present.cpp`, `xg_xs*.cpp` (texture layouts), `xbox_bvh_builder.cpp` |
| Memory and files | `xmem.cpp` (the console's physical memory), `file_system.*`, `dstorage.cpp` (asset streaming and decompression) |
| Input and audio | `gameinput.cpp`, `gameinput_no_sdl.cpp`, `silent_audio.cpp` |
| System services | `xgameruntime*.cpp` (user, saves, packages), and offline stand-ins for networking |

Networking calls answer as an offline machine would. The fork does not connect to any online service.

### The console D3D12 layer

The console's D3D12 is not quite the PC's: some methods sit at extra vtable slots, the title writes some descriptors
and command data itself, and CPU and GPU share one memory. The runtime hands the game proxy objects with the console
layout. With `LEONIDA_D3D12=vulkan`, a Vulkan implementation of `ID3D12Device` sits behind them.

- **Record and replay.** A command list stores compact commands with a snapshot of the state each one needs.
  `ExecuteCommandLists` turns that into a fresh Vulkan command buffer (`runtime/src/vulkan_replay.h`), resolving
  descriptors and inserting barriers. Translating call by call would be wrong, because descriptor heaps can change
  between recording and execution.
- **One address space.** A translated shader computes `host address = heap_base + console address`. The runtime
  allocates buffers inside one large arena so that console addresses written by the game keep working.
- **Shadows.** The title writes into memory it expects the GPU to see. The card has its own memory, so the runtime
  keeps copies, detects what the title changed, and copies GPU writes back where the CPU may read them.
- **Bindless descriptors.** Buffer descriptors are read through addresses. Image descriptors are hashed by the
  shader and looked up in a table the runtime fills.
- **Root signature to registers.** The console driver turns root arguments into the shader's user registers
  `s0..s31`. The runtime reproduces that and passes them as push constants (or partly as a uniform block with
  `--pc-tail-ubo`).

### Shader translation

The console's programs are RDNA2 machine code; the RX 580 cannot run it. `tools/rdna2spirv.py` translates each
program from its disassembly into SPIR-V that simulates it: one invocation per lane, the scalar and vector registers
as arrays, an execution mask, and subgroup operations for anything that looks across lanes. Control flow is rebuilt
into structured form. An instruction the translator does not support is reported, never guessed.

At run time a pipeline carries the console's program. The runtime hashes it, finds the translated module for that
hash and stage in the pack's `index.json`, and checks that the module's descriptor use matches the table it serves.

### Pipelines and presentation

Vulkan pipelines are built at first use, or earlier by warm-up threads, precompiling, or prewarming from a recorded
order. A journal and cache on disk keep them between runs. Presentation goes through the console's `PresentX`, which
the runtime maps to a Vulkan swapchain on the game's window.

## 6. One draw, from the game to the GPU

1. The game creates a pipeline state from console shader containers. The runtime hashes the native program in each
   and picks the SPIR-V module for it.
2. The game records `SetPipelineState`, root arguments, render targets, then a draw or an indirect mesh draw, into a
   command list. The runtime records these in its own form.
3. The game calls `ExecuteCommandLists`. Before submitting, the runtime brings the shadows of title memory up to
   date and translates any console descriptors that changed.
4. Replay builds the Vulkan command buffer: binds the pipeline, the bindless set and the push constants, adds
   barriers, and emits the draw. For an indirect mesh draw it first adds the clamp pass, then a compute dispatch
   that runs the mesh shader, then an ordinary indirect draw of the vertices it wrote.
5. `vkQueueSubmit`. Any memory the GPU wrote that the CPU may read is copied back after the fence.
6. The game presents; the runtime blits the image to the swapchain.

## 7. What we changed to fit an RX 580

Upstream's Vulkan runtime had not drawn a world frame. These are the fork's additions, by problem.
[ARCHITECTURE.md](ARCHITECTURE.md) has the files and commits.

| Problem on this card | What the fork does |
|---|---|
| No mesh shaders; the game draws most of its world with them | Run mesh shaders as compute, including GPU-driven indirect draws. A clamp pass writes each dispatch and vertex draw; `LEONIDA_CLAMP_BATCH` batches those passes. |
| No `VK_KHR_maintenance5` | Indexed indirect draws that cannot be bounded safely are skipped, unless `LEONIDA_INDEXED_INDIRECT=1`. |
| Subgroups are always 64 wide | `--wave32-split-compute`. |
| Huge descriptor table, and slow compute with the tagged layout | `fnv1a_fmix32` hash and the `plain` table. A pack check refuses modules the runtime cannot serve. |
| The 3D world was missing with newer packs | Traced to one translator step; `--no-unwrap-pc-guards`. |
| The driver takes very long to compile large programs | Fast unoptimised builds, with chosen hot programs still optimised (`LEONIDA_OPTIMIZE_COMPUTE`, `LEONIDA_FAST_COMPUTE_MIN_BYTES`), a compute use log to precompile only what is used, and a per-shader facts sidecar. |
| 8 GB of card memory and, as shipped, no Resizable BAR | Leave out the largest mip of big textures, budgeted geometry copies, a card-local mesh scratch buffer, a larger title-window budget. |
| High CPU cost per submission | Cache page queries in the shadow walk, keep descriptor heap answers between submissions, merge upload waits, less logging. |
| 64-bit integer math | Lowered to pairs of 32-bit operations in the translator. |
| Ray-traced lighting is too costly | An optional stand-in ambient pass ([AMBIENT_PASS.md](AMBIENT_PASS.md)). |
| Running without SDL3 | Keyboard and XInput drive the scripted pad. |
| No way to see where time went | Per-shader GPU timing, capture ring, mesh probe and ledger, per-draw capture, differential execution, and a guard script that stops the game before the PC runs out of memory or disk. |

## The settings a run uses

The launch scripts already set the basics (`LEONIDA_D3D12=vulkan`, the device type, a 2048 MiB arena, the pipeline
cache). For the RX 580, add these:

```powershell
powershell -NoProfile -File scripts\windows-boot\boot.ps1 -Name rx580 -Seconds 1700 -Shaders <pack folder> LEONIDA_TITLE_WINDOWS_MB=512 LEONIDA_GEOMETRY_MB=3072 LEONIDA_GEOMETRY_HOST=1 LEONIDA_GEOMETRY_VIEW_MB=256 LEONIDA_MESH_SCRATCH_LOCAL=1
```

STATUS.txt also lists two addresses in the game's executable that a run needs. They are not published; you measure
them from your own copy.

For any comparison between two runs, read [EXPERIMENTS.md](EXPERIMENTS.md) first. Pipeline cache state, a busy PC
and input timing can each change a result by more than the change being tested.
