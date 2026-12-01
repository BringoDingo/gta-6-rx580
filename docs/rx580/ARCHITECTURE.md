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

Known gap: about 30k to 100k indirect draws per run are still skipped because robust index binding is not available
on this driver (STATUS.txt, hurdle 4).

## 2. Bindless descriptors: hash and table layout

Translated shaders find descriptors through a hash table shared with the runtime. Two translator options decide its
shape, and the runtime must agree with them (`runtime/src/shader_library.h`, `descriptor_table.h`).

| Translator option | Values | Notes |
| --- | --- | --- |
| `--descriptor-hash` | `fnv1a` (default), `fnv1a_fmix32` | fmix32 finalizer: table 262k slots instead of 8.4M (320 MiB) on this game |
| `--descriptor-table` | `tagged` (default), `plain` | tagged also reads a kind word; on the RX 580 it made library compute 3 to 20 times slower |

The runtime picks one hash for the whole run by majority of the loaded modules' `index.json` metadata, and picks the
tagged layout if *any* module is tagged. `LEONIDA_DESCRIPTOR_TABLE=plain|tagged` and `LEONIDA_DESCRIPTOR_HASH`
override the vote.

Consequence: a pack that mixes layouts or hashes runs every module under one choice. Build comparison packs with
one hash and one layout throughout.

Note that both translator defaults (`fnv1a`, `tagged`) are not the configuration this fork prefers
(`fnv1a_fmix32` + `plain`, untested together with a known-good translator). Always pass both options explicitly.

## 3. Shader translation for the RX 580

Upstream's `tools/rdna2spirv.py`, run with the options in `tools/rx580/translate_library.sh`:
`--mesh-compute --pc-tail-ubo --wave64-graphics off --no-asm --no-validate` plus the two descriptor options.

Translator changes since 2026-11-24 that matter here (from RUN_LOG.md):

- 64-bit address math is lowered to 32-bit pairs, dropping the Int64 capability (`--int64-addresses` restores it).
- Some modules' control flow changed from "barrier rounds" to "structured" (with `lds_bytes` 2060 to 2048).
- Float-math changes: NoContraction markers, denormal and f16 constants.
- A 64-bit range check on swizzled buffer byte offsets in the access-valid mask.

The current translator breaks the 3D world on this game; the translator of commit `559731325` (run with
`--descriptor-hash fnv1a` and no table option) reproduces the old, partly working pack byte for byte. See
BASELINES.md.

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

## 5. Memory on an 8 GB GPU and a 16 GB PC

The Xbox Series X has one memory pool shared by CPU and GPU, and the game assumes it. The RX 580 is a discrete card:
VRAM at about 256 GB/s, system RAM reachable over PCIe 3.0 at roughly 16 GB/s. The runtime emulates shared memory with
shadow copies of title memory on the GPU and a write-back of GPU writes the CPU may read. That write-back is
measured at 3 to 35 ms per submission and is the main CPU cost being tracked.

| Variable | Effect |
| --- | --- |
| `LEONIDA_TEXTURE_MIP_DROP=<n>` | big sampled-only textures leave out their n largest mips on GPUs under 12 GiB |
| `LEONIDA_SHADOW_QUERY_CACHE=1` | a write-watched page with no journal change reuses its last `VirtualQuery` (was 9 to 10 ms a submission) |

Also: physical-page commits and size-0 frees log only the addresses they change (`1bee5c0f6`, re-queries from 100
to 230 per submission down to 0), and shadow-walk timers report where the submitting thread's time goes
(`23261c722`, diagnostic).

`tools/rx580/guard.ps1` stops `gta6rt` before the PC runs out of RAM or disk, and logs pressure every 5 s.

## 6. Observation: profiling and capture

| Variable | Kind | Effect |
| --- | --- | --- |
| `LEONIDA_GPU_PROFILE=<seconds>` | diagnostic | GPU time per shader from timestamp queries, per queue and kind; turns on the device-fault diagnostics object |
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

## Where the fork's code is

| Area | Files |
| --- | --- |
| Mesh as compute, indirect | `runtime/src/indirect_clamp.comp`, `runtime/src/vulkan_indirect_clamp.h`, `runtime/src/vulkan_replay.h` |
| Descriptor hash and layout | `tools/rdna2spirv.py`, `runtime/src/shader_library.h`, `runtime/src/descriptor_table.h` |
| Pipelines and optimisation | `runtime/shims/d3d12_pipeline_compile.h`, `runtime/shims/d3d12_precompile.h` |
| Memory, shadow pages | `runtime/shims/d3d12_vulkan_device.cpp`, `runtime/shims/xmem.cpp`, `runtime/src/title_page_watch.h` |
| Profiling, capture | `runtime/src/gpu_profile.h`, `runtime/src/vulkan_present.h` |
| Differential execution | `runtime/shims/d3d12_vulkan_device.cpp` (`DiffExec`), `runtime/src/diff_exec.comp` |
| Run and pack tooling | `tools/rx580/`, `scripts/windows-boot/boot.ps1` |

`runtime/shims/d3d12_vulkan_device.cpp` is over 25,000 lines; new fork code, especially diagnostics, should go into
its own file where possible.
