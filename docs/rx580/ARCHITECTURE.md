# RX 580 path: what this fork adds

The game runs through upstream's Vulkan runtime (`runtime/`, `gta6rt`), not the Direct3D 12 runtime (`d3d12/`,
`leonida.exe`). The pipeline is upstream's:

```
game executable --(PE loader, shims)--> console D3D12 calls --(runtime/shims/d3d12_*)--> Vulkan replay --> GPU
RDNA2 shader disassembly --(tools/rdna2spirv.py)--> SPIR-V + index.json metadata --(shader pack)--> runtime
```

This page lists only what the fork changes or relies on to get that far on a GPU without mesh shaders. Upstream's
formats and the translator/runtime contract are in [`docs/design.md`](../design.md) and
[`docs/d3d12_vulkan.md`](../d3d12_vulkan.md). Commits by `local` in the history are this fork's.

All switches are environment variables read by `gta6rt`. "Diagnostic" means it observes and should be off in a
measurement run unless it is the thing being measured.

## 1. Mesh shaders as compute

The game draws most of its world with GPU-driven mesh shaders (`ExecuteIndirect` of `DispatchMesh`). The RX 580 has
no `VK_EXT_mesh_shader`, so those draws used to be skipped.

- The translator emits mesh stages as compute (`--mesh-compute`), writing vertices that an ordinary vertex draw then
  reads.
- For indirect mesh draws, the indirect clamp pass (`runtime/src/indirect_clamp.comp`, kind 4) writes, per record,
  the mesh dispatch `{x,1,1}` and its vertex draw `{x * vertices per group,1,0,0}`. Replay
  (`runtime/src/vulkan_replay.h`) then runs `vkCmdDispatchIndirect` followed by `vkCmdDrawIndirect` per record.
- Commit `7047f1a31`. Test: `runtime/test/indirect_clamp_test.cpp`.

| Variable | Default | Effect |
| --- | --- | --- |
| `LEONIDA_MESH_INDIRECT` | on | `0` turns indirect mesh-as-compute off |
| `LEONIDA_MESH_INDIRECT_RECORDS` | 1024 | most records per call |

`LEONIDA_CLAMP_BATCH=1` (off by default, `998fb907a`) clamps runs of up to 512 indirect calls with one dispatch and
three barriers, instead of a dispatch and three barriers per call (about 3,700 passes a frame in bis67). Byte-identical
to the one-pass-per-call path in `indirect_clamp_test`. Until `8b1ad79fe` it switched itself off while the geometry
census was on, so bis75, which had the census on, never batched; since then a batch works with the census too (each
later call gets its census row when the replay reaches it). In bis76 it cut the direct-queue clamp passes 7 to 8
times and their GPU time by about 65 ms a frame.

Known gap: about 30k to 100k indirect draws per run are still skipped because robust index binding is not available
on this driver (STATUS.txt, hurdle 4).

## 2. Bindless descriptors: hash and table layout

Translated shaders find descriptors through a hash table shared with the runtime. Two translator options decide its
shape, and the runtime must agree with them (`runtime/src/shader_library.h`, `descriptor_table.h`).

| Translator option | Values | Notes |
| --- | --- | --- |
| `--descriptor-hash` | `fnv1a` (default), `fnv1a_fmix32` | fmix32 finalizer: table 262k slots instead of 8.4M (320 MiB) on this game |
| `--descriptor-table` | `tagged` (default), `plain` | tagged also reads a kind word; on the RX 580 it made library compute 3 to 20 times slower |

There is one table per device. The runtime builds it from the loaded modules' `index.json` metadata: the tagged
layout if *any* module is tagged (a plain module ignores the extra word, so the two mix safely), and the majority's
hash. When a pack holds modules of **both** hashes, every key is also placed under the other one
(`DescriptorTable::also_serve`), so each module finds it with its own probe, at two slots a key.
`LEONIDA_DESCRIPTOR_TABLE=plain|tagged` and `LEONIDA_DESCRIPTOR_HASH` narrow what the table serves.

**Every module is checked against that table as it is read** (`runtime/src/shader_contract.h`). The runtime reads
the module's own code, follows each read of a table entry back to the hash that chose its slot, and notes whether
the kind word is read. A module the table cannot serve, or whose metadata names a hash or layout the runtime does
not know, is refused with a `[rt] shaders: <name> refused: ...` line, instead of running and silently reading
fallback descriptors. If code and metadata disagree but the table has what the code needs, the module runs and a
line says so. A read the scan cannot follow is judged by the metadata.

**A damaged file is refused too.** A module whose instruction stream does not hold together (a word count that is
zero or runs past the file, or a last function that never ends) never reaches the driver; the same goes for a
mesh-compute module's `.mesh_vs.spv`. The translator also records each module's `spv_sha256` in `index.json`, and a
file with other bytes is refused. A tool that swaps a module in a pack must update or remove that field. Packs
translated before it was recorded get the stream check only, which cannot see damage that leaves the stream whole.
This is not hypothetical: on 2026-12-05 the working pack held four damaged files, each overwritten in part or whole,
from a 4 KiB boundary on, with the same unrelated bytes.

To check a whole pack offline (no GPU; it reads every module, so it takes a while on a hard drive):

```
runtime\build\shader_contract_test.exe --pack <pack>
```

Each module's metadata also records `translator`: a revision of the translator's sources and the options that can
change the code. The runtime logs the counts at startup, so a pack assembled from several translations shows it.
Packs translated before this have no record. Not recorded: whether a module has been shown to draw correctly. The
contract check says the table serves a module, not that its translation is right; the missing world was a
translation fault (below) that this check would not have caught.

Both translator defaults (`fnv1a`, `tagged`) differ from the configuration this fork prefers
(`fnv1a_fmix32` + `plain`). Always pass both options explicitly.

## 3. Shader translation for the RX 580

Upstream's `tools/rdna2spirv.py`, run with the options in `tools/rx580/translate_library.sh`:
`--mesh-compute --pc-tail-ubo --wave64-graphics off --no-asm --no-validate` plus the two descriptor options.

Polaris runs only 64-wide subgroups, so packs for this card also pass `--wave32-split-compute`: wave32 compute programs
keep votes, ballots, first-lane reads and shuffles inside each 32-lane half.

Translator changes since 2026-11-24 that matter here (from RUN_LOG.md):

- 64-bit address math is lowered to 32-bit pairs, dropping the Int64 capability (`--int64-addresses` restores it).
- Some modules' control flow changed from "barrier rounds" to "structured" (with `lds_bytes` 2060 to 2048).
- Float-math changes: NoContraction markers, denormal and f16 constants.
- A 64-bit range check on swizzled buffer byte offsets in the access-valid mask.

The missing 3D world of the newer packs was traced to one translator transformation,
`cfg_structure.unwrap_known_pc_guards`: translate the pipeline library with `--no-unwrap-pc-guards`. The descriptor
hash and the table layout were not the cause (the tagged layout was the cause of the slow compute). The translator
of commit `559731325` (run with `--descriptor-hash fnv1a` and no table option) reproduces the old pack byte for
byte. See BASELINES.md.

## 4. Compile time and per-program optimisation

The RX 580 driver takes a long time to optimise large compute modules, so upstream's `LEONIDA_FAST_PIPELINES`
builds without driver optimisation. That made a few hot programs very slow (40 programs took 96 % of a world frame's
compute time, 30 to 130 ms each). The fork keeps optimisation where it pays:

| Variable | Effect |
| --- | --- |
| `LEONIDA_OPTIMIZE_COMPUTE=<file>` | named compute programs keep driver optimisation |
| `LEONIDA_FAST_COMPUTE_MIN_BYTES=<n>` | compute modules under n SPIR-V bytes keep driver optimisation |
| `LEONIDA_COMPUTE_USE_LOG=<file>` | logs every compute module a dispatch asked for, for `gta6rt --precompile-pipelines --names-file` |

Startup compile is also cut by a per-shader facts sidecar (`tools/stage_facts.py`) and a facts cache (`d805abf86`).

A new shader pack still needs a cold pipeline compile, which is a confound when comparing packs (EXPERIMENTS.md).

## 5. Memory on an 8 GB GPU and a 32 GB PC

The Xbox Series X has one memory pool shared by CPU and GPU, and the game assumes it. The RX 580 is a discrete card:
VRAM at about 256 GB/s, system RAM reachable over PCIe 3.0 at roughly 16 GB/s. The runtime emulates shared memory with
shadow copies of title memory on the GPU and a write-back of GPU writes the CPU may read. That write-back is
measured at 3 to 35 ms per submission and is the main CPU cost being tracked.

| Variable | Effect |
| --- | --- |
| `LEONIDA_TEXTURE_MIP_DROP=<n>` | big sampled-only textures leave out their n largest mips on GPUs under 12 GiB |
| `LEONIDA_SHADOW_QUERY_CACHE=1` | a write-watched page with no journal change reuses its last `VirtualQuery` (was 9 to 10 ms a submission) |
| `LEONIDA_TITLE_WINDOWS_MB=<n>` | title memory windows; the yard scene needs 512 (default 64) |
| `LEONIDA_GEOMETRY_MB=<n>` | budget for geometry copies; 0 (the default) turns them off, the standard settings use 3072 |
| `LEONIDA_GEOMETRY_HOST=1` | geometry copies in system memory (standard settings) |
| `LEONIDA_GEOMETRY_VIEW_MB=<n>` | largest single geometry view, 256 by default; larger requests were junk that filled the budget (bis44, bis48) |
| `LEONIDA_GEOMETRY_SHARE=1` | copies share bytes another copy already holds (bis50; saved about 4%) |
| `LEONIDA_GEOMETRY_PAGES=2`, `_SHIFT=1`, `_CHECK=1` | paged geometry copies, shifted stores for unaligned views, and a page check (bis51 to bis56); off by default |
| `LEONIDA_MESH_SCRATCH_LOCAL=1` | mesh-as-compute scratch in card memory, not the system-memory arena (bis57, about 35 ms a frame; standard settings) |
| `LEONIDA_ARENA_CACHED=1` | arena in host-cached system memory; no gain (bis58), leave off |
| `LEONIDA_HEAP_ANSWERS_KEEP=1` | keeps console heap V# answers across submissions (`src/console_heap_answer_cache.h`); V# resolve 6.9 to 0.9 ms a submission in bis73 |
| `LEONIDA_SHADOW_RO_KEEP=1` | pages the title itself keeps read-only are copied once and then passed over until a change is noted; shadow walk 13.6 to 4.9 ms in bis74. Experimental: keep off until a verifying mode has run |
| `LEONIDA_MEMORY_PRIORITY=1` | textures the GPU writes (render targets, depth, compute outputs) at memory priority 1.0, the rest at 0.5, through `VK_EXT_memory_priority` and `VK_EXT_pageable_device_local_memory`; off by default. Tested in bis82: it did not make `lib_cs_01891` cheap (318 ms a frame). Kept for when card memory is less full |

`GeometryViews` (`runtime/shims/d3d12_geometry_views.h`) holds the geometry copies. A write beside a tile that has a
read in flight is now reported again on the next refresh (`877ef146c`, test 4b in `runtime/test/geometry_views_test.cpp`).

Also: physical-page commits and size-0 frees log only the addresses they change (`1bee5c0f6`, re-queries from 100
to 230 per submission down to 0), and shadow-walk timers report where the submitting thread's time goes
(`23261c722`, diagnostic).

`tools/rx580/guard.ps1` stops `gta6rt` before the PC runs out of RAM or disk, and logs pressure every 5 s.

## 6. Observation: profiling and capture

| Variable | Kind | Effect |
| --- | --- | --- |
| `LEONIDA_GPU_PROFILE=<seconds>` | diagnostic | GPU time per shader from timestamp queries, per queue and kind; turns on the device-fault diagnostics object. Each report also gives card memory in use against its budget (`[rt] gpu profile memory`) |
| `LEONIDA_CAPTURE_AFTER=<frame>` | diagnostic | frame captures start at a given presented frame |
| `LEONIDA_CAPTURE_RING` + `LEONIDA_CAPTURE_LIMIT` | diagnostic | keep only the last N captures in a ring of files |
| `boot.ps1 -NoD3d12Trace` | diagnostic | leaves out the per-call API trace |

Captures are read from host-cached memory with one bulk copy (`7dab44cb1`); before that, capturing every frame
dropped the game from 33 to 42 to 1.5 frames a second.

## 7. Input

`LEONIDA_KEYBOARD_PAD`: keyboard and XInput controller drive the scripted pad without SDL3 (`8a6a2fa40`). Runs use an
input script that presses A on a timer, which matters for run validity (EXPERIMENTS.md).

## 8. Differential execution (diagnostic)

`LEONIDA_DIFF_PACK=<old pack>` runs the old and new translation of each library compute program on the same memory
and reports differences. Class `DiffExec` in `runtime/shims/d3d12_vulkan_device.cpp`, comparison shader
`runtime/src/diff_exec.comp`. See DIFF_EXEC.md, including its known limitations, before acting on its output.

## 9. Shader translation contract

Since `eeeb48ed3` the translator writes its revision and options into the pack index, and for each module its
descriptor hash, table layout and SPIR-V SHA-256 (`runtime/src/shader_contract.h`). The runtime checks every module
against what it probes, serves both hashes when a pack mixes them, and refuses a damaged or unservable module with
`shaders: <name> refused: ...` in the log. `shader_contract_test --pack <dir>` checks a whole pack offline; run it
after building a pack and before a game run.

## 10. Geometry and mesh diagnostics

All off unless set; local diagnostics, not for measured runs.

| Variable | Effect |
| --- | --- |
| `LEONIDA_GEOMETRY_CENSUS=1` | counts geometry pages, views, bind and allocation failures, cap refusals |
| `LEONIDA_MESH_PROBE=<seconds>` | samples mesh-as-compute inputs and outputs (bis40, bis41, bis69 to bis72); keeps the mesh scratch in the arena, so not for timing. `LEONIDA_MESH_PROBE_ONLY=<a,b,...>` limits it to passes whose shader names contain one of the pieces. Reads descriptor tables in console heaps since `48abe1d85` |
| `LEONIDA_MESH_LEDGER=<seconds>` | logs every mesh-as-compute draw and every dropped draw of one frame, with the clamped record the GPU saw; needs the census (bis67, bis68) |
| `LEONIDA_DIFF_SWAP=<seconds>` | alternates library programs with local variants every n seconds to compare their cost (bis59) |

## Where the fork's code is

| Area | Files |
| --- | --- |
| Mesh as compute, indirect | `runtime/src/indirect_clamp.comp`, `runtime/src/vulkan_indirect_clamp.h`, `runtime/src/vulkan_replay.h` |
| Descriptor hash and layout | `tools/rdna2spirv.py`, `runtime/src/shader_library.h`, `runtime/src/descriptor_table.h` |
| Pipelines and optimisation | `runtime/shims/d3d12_pipeline_compile.h`, `runtime/shims/d3d12_precompile.h` |
| Memory, shadow pages | `runtime/shims/d3d12_vulkan_device.cpp`, `runtime/shims/xmem.cpp`, `runtime/src/title_page_watch.h`, `runtime/src/console_heap_answer_cache.h` |
| Geometry copies | `runtime/shims/d3d12_geometry_views.h` |
| Shader contract | `runtime/src/shader_contract.h`, `runtime/src/shader_library.h` |
| Profiling, capture | `runtime/src/gpu_profile.h`, `runtime/src/vulkan_present.h` |
| Differential execution | `runtime/shims/d3d12_vulkan_device.cpp` (`DiffExec`), `runtime/src/diff_exec.comp` |
| Run and pack tooling | `tools/rx580/`, `scripts/windows-boot/boot.ps1` |

`runtime/shims/d3d12_vulkan_device.cpp` is over 25,000 lines; new fork code, especially diagnostics, should go into
its own file where possible.
