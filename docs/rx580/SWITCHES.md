# Switches

Every `LEONIDA_*` environment variable the Vulkan runtime, the translator and the scripts read, grouped by area. The table leaves out the `LEONIDA_` prefix. ★ marks a switch added by this fork (143 of 464); the rest come from upstream.

How to read it:

- **Unset is the normal state.** You do not need any of these to build. The launch scripts set the few a run needs; see [GUIDE.md](GUIDE.md#the-settings-a-run-uses).
- **Default** is what happens when the variable is unset. "built in" means the value is a constant in the code.
- Boolean switches take `1` or `0` unless the row says otherwise.
- The source is the authority. These one-line summaries leave out edge cases; `runtime/README.md` and the comment where a switch is read say more.
- Test programs under `runtime/test` and `tests/` read some further variables of their own, not listed here.

## Areas

- [Where things are](#where-things-are) (12)
- [The graphics device](#the-graphics-device) (16)
- [Shader pack and translator](#shader-pack-and-translator) (34)
- [Geometry, meshes and indirect draws](#geometry-meshes-and-indirect-draws) (26)
- [Memory](#memory) (22)
- [Uploads and textures](#uploads-and-textures) (37)
- [Shadows of title memory](#shadows-of-title-memory) (18)
- [Console descriptor heaps and views](#console-descriptor-heaps-and-views) (22)
- [Pipeline compilation](#pipeline-compilation) (32)
- [Pipeline cache and prewarm](#pipeline-cache-and-prewarm) (13)
- [Submission, queues and frame refresh](#submission-queues-and-frame-refresh) (11)
- [Display and capture](#display-and-capture) (23)
- [Input](#input) (16)
- [Files and streaming (DirectStorage)](#files-and-streaming-directstorage) (13)
- [Offline console services](#offline-console-services) (8)
- [Console COM slot numbers](#console-com-slot-numbers) (11)
- [Loader, CPU and process](#loader-cpu-and-process) (17)
- [Crashes, hangs and device loss](#crashes-hangs-and-device-loss) (27)
- [Profiling and timing](#profiling-and-timing) (22)
- [Probes: draws, compute and descriptors](#probes-draws-compute-and-descriptors) (40)
- [Differential execution](#differential-execution) (10)
- [Ambient stand-in pass](#ambient-stand-in-pass) (13)
- [Developer tools and tests](#developer-tools-and-tests) (15)
- [Read only by the other runtimes](#read-only-by-the-other-runtimes) (6)

## Where things are

Paths the runtime and the launch scripts read.

| Switch | Default | Effect |
|---|---|---|
| `GAME_DIR` | `--game-dir` | The game folder, for package paths. |
| `SHADERS` | `shader_path.txt` | Folder of the translated shader pack. |
| `EXE` | from the game folder | `boot.ps1`: the executable to run. |
| `RUNS` | `~/leonida-runs` | `boot.ps1`: where run logs and captures go. |
| `SAVE_DIR` | `%LOCALAPPDATA%/Leonida/saves` | Folder for save blobs. |
| `WRITE_DIR` | `<game>/overlay` | Folder for everything the title writes. Overrides `--overlay`. |
| `PIPELINE_CACHE_DIR` | beside the runtime | Folder of the pipeline cache and journal. Several builds can share one. |
| `XMEM_BACKING_DIR` | page file | Folder for sparse temporary files that back XMem's physical pages. `--first-run-ui` sets it. |
| `COMPAT_DIR` | unset | Folder of compat modules the loader reads. |
| `CONTENT_PACKAGES` | unset | `id1=path1;id2=path2`: installed content packages to report and mount. |
| `PORT_WORK` | a drive path in the script | `scripts/port_ctl.py`: its work folder. Set it before using that script. |
| `TEST_DIR` | temp folder | Test scratch folder for the loader tests (use one the antivirus ignores). |

## The graphics device

Which D3D12 the title sees, and how the Vulkan device is set up.

| Switch | Default | Effect |
|---|---|---|
| `D3D12` | host D3D12 | `vulkan` puts the Vulkan-backed D3D12 device behind the console proxy. Required for this fork. |
| `D3D12_LISTS` | console | `pc` hands the title PC-shaped command lists. |
| `DEVICE_TYPE` | Series X | 0 to 8: the console model `XSystemGetDeviceType` reports. The launch scripts use 6. |
| `VK_DEVICE` | automatic | Which Vulkan physical device to use. |
| `VK_VALIDATION` | off | `1` enables the Vulkan validation layer. |
| `VK_GRAPHICS_FAMILY_ONLY` | unset | `1` puts the compute and copy queues in the graphics family. |
| `VK_MAX_QUEUES_PER_FAMILY` | device limit | At most N `VkQueue`s per family. |
| `HOST_IMAGE_COPY` | `auto` | `VK_EXT_host_image_copy` for CPU texture copies: `0` off, `1` on where present; `auto` avoids NVIDIA. |
| `MEMORY_PRIORITY` ★ | off | `1` gives GPU-written textures memory priority 1.0 and the rest 0.5. |
| `CONSERVATIVE_RASTER_FALLBACK` ★ | unset | `1`: on a GPU without conservative rasterisation (GCN 4), build the pipeline without it instead of refusing. Loses some pixels. |
| `CONSOLE_FORMATS` | on | Accept texture descriptions the console allows and PC GPUs may not. `0` refuses them. |
| `CONSOLE_D16S8` | by GPU | `native` or `d24`: how the console's D16S8 format is created. |
| `MESH_AS_COMPUTE` | on | Run mesh shaders as compute on a GPU without mesh shaders. `0` refuses those pipelines. |
| `RT_AS` | on | `off` records no acceleration-structure builds; `empty` builds them with no geometry. Diagnostic. |
| `BVH_BUILDER` | shim | `console` turns the BVH builder shim off. |
| `UPLOAD_SYSMEM` | by GPU | `1` keeps upload heaps in system memory. |

## Shader pack and translator

Read by `make_game.py`, the translator or the runtime's pack loader. Translator switches take effect only when you translate again.

| Switch | Default | Effect |
|---|---|---|
| `TRANSLATE_EXTRA` | empty | Extra `rdna2spirv.py` flags `make_game.py` appends to every shard. |
| `BARY_FALLBACK` | automatic | `1`/`0` forces the barycentric fallback on or off. |
| `F16_INTERP_FALLBACK` | off | GPU test runner: translate 16-bit interpolation with the fallback. |
| `PC_TAIL_UBO` | off | `1`: s0..s31 in 128 push-constant bytes, the rest in a uniform block at set 1. |
| `MESH_SERIAL_WAVES` | off | GPU test runner: translate mesh shaders one wave at a time. |
| `FMA` | translator default | How fused multiply-add is emitted (`exact` needs no extension). |
| `W64_EMULATE` | off | Exact wave64 emulation for any subgroup size (benchmarks and GPU tests). |
| `DESCRIPTOR_HASH` | from the pack | `fnv1a` or `fnv1a_fmix32`: override the pack's descriptor hash. The fork's packs use `fnv1a_fmix32`. |
| `DESCRIPTOR_TABLE` | from the pack | `plain` or `tagged`: override the descriptor table layout. The fork's packs use `plain`. |
| `ARENA_BINDING` ★ | off | `1` also binds the arena as a buffer at set 0 binding 29. |
| `SHADER_OVERLAY` ★ | unset | Folder of `<name>.spv` files that replace pack modules. Diagnostic. |
| `SHADER_CARVE_NATIVE` | on | `0` makes shader carving use the Python path instead of the native accelerator. |
| `XLAT_UNIFORM_SLOAD` ★ | off | Experiment: make scalar-load addresses uniform so the driver keeps them in scalar registers. |
| `XLAT_DESC_FN_CONTROL` ★ | driver choice | Experiment: function control of the descriptor probe (for example `DontInline`). |
| `XLAT_DESC_BCAST_IN` ★ | off | Experiment: broadcast descriptor words before the probe. |
| `XLAT_DESC_CONST` ★ | off | Measurement only: skip the descriptor probe (wrong picture, shows its cost). |
| `XLAT_DESC_LOG` ★ | off | Diagnostic modules: record which descriptors each probe call sees. |
| `XLAT_FMT_CONST` ★ | off | Measurement only: skip run-time buffer format decode. |
| `XLAT_NO_BOUNDS` ★ | off | Measurement only: drop the `s_buffer_load` limit check. |
| `XLAT_NO_EXEC` ★ | off | Measurement only: write vector registers without the EXEC mask. |
| `XLAT_SLOAD_BUF` ★ | off | Experiment: scalar loads read a bound storage buffer instead of a raw pointer. |
| `XLAT_SLOAD_BUF_CLASSES` ★ | unset | JSON file saying which load sites may use that buffer. |
| `XLAT_SLOAD_BUF_FRAC` ★ | all | Experiment: share of sites put on the buffer. |
| `XLAT_SLOAD_BCAST_RESULT` ★ | off | Experiment: broadcast the loaded result. |
| `XLAT_BCAST_REPORT` ★ | unset | File that receives a per-module report for the experiment above. |
| `XLAT_SLOAD_RANGE_LOG` ★ | unset | Diagnostic modules: count scalar loads at or above an address. |
| `XLAT_SLOAD_SITE` ★ | unset | Diagnostic modules: mark per load site where its addresses fall (block 0 to 15). |
| `XLAT_SLOAD_HEAPCOPY` ★ | unset | With `XLAT_SLOAD_SITE`: also mark loads from a given address range. |
| `XLAT_AMBIENT` ★ | off | Stand-in for ray-traced indirect light: raise chosen image stores to this level. |
| `XLAT_AMBIENT_PROGRAM` ★ | unset | Part of the shader container name that stand-in applies to. |
| `XLAT_AMBIENT_SLOT` ★ | unset | Descriptor table offset of the images it writes. |
| `XLAT_AMBIENT_MOST` ★ | 4 | Cap on the title's own light, as a multiple of the stand-in; 0 is no cap. |
| `XLAT_AMBIENT_TAG` ★ | off | Diagnostic: write green and blue so you can see which path feeds which surface. |
| `SLOAD_RANGE_LOG` ★ | unset | Runtime side of the scalar-load range and site logs. |

## Geometry, meshes and indirect draws

Polaris has no mesh shaders, so mesh work runs as compute and writes into buffers. Most of this area is specific to the fork.

| Switch | Default | Effect |
|---|---|---|
| `MESH_INDIRECT` ★ | on | Run indirect mesh draws as compute. `0` drops them. |
| `MESH_INDIRECT_RECORDS` ★ | 1024 | Most records of one `ExecuteIndirect` call that run; the rest are dropped and logged. |
| `INDIRECT_CLAMP` | on | Pass that bounds GPU-written indirect arguments. `0` disables it. |
| `INDIRECT_GROUP_BUDGET` | device limit | Lower bound on dispatch groups per indirect dispatch. |
| `CLAMP_BATCH` ★ | off | `1` batches the clamp passes of a run of indirect commands. |
| `INDIRECT_DRAWS` | on | `off` drops indirect draws. |
| `INDEXED_INDIRECT` ★ | off | `1`: without `VK_KHR_maintenance5`, run indexed indirect draws clipped to the index view. |
| `MESH_SCRATCH_LOCAL` ★ | unset | `1` puts the mesh scratch in card memory. About 35 ms a frame faster on the RX 580; a standard setting. |
| `MESH_SCRATCH_MB` | 128 | Size of that scratch buffer. |
| `MESH_VERTEX` ★ | unset | Folder of index-writing compute and vertex module pairs; a mesh shader with a pair is drawn indexed. Needs `MESH_SCRATCH_LOCAL`. |
| `MESH_VERTEX_SWAP` ★ | unset | A/B test: alternate between the compute path and the indexed path. |
| `MESH_VERTEX_SWAP_S` ★ | 20 | Seconds per A/B turn. |
| `MESH_VERTEX_SWAP_AFTER` ★ | 0 | Seconds before the first turn. |
| `MESH_VERTEX_SWAP_LIST` ★ | unset | File of shader names that narrows which take the alternate path. |
| `MESH_VERTEX_SWAP_LIST_MODE` ★ | `only` | `only` or `skip` for that list. |
| `MESH_MAIN_OPT` ★ | unset | Folder of replacement mesh-compute and vertex modules, for a fair A/B. |
| `GEOMETRY_MB` | 0 | Card-memory budget for copies of streamed buffer views. 0 is off. The RX 580 setup uses 3072. |
| `GEOMETRY_HOST` | 0 | Where the copies live: 0 card memory, 1 cached system memory, 2 write-combined. The RX 580 setup uses 1. |
| `GEOMETRY_VIEW_MB` ★ | 256 | A larger single view gets no copy (junk descriptors can claim gigabytes). 0 is no limit. |
| `GEOMETRY_WHOLE_VIEWS` | off | Copy whole views on refresh instead of only the changed 64 KiB tiles. |
| `GEOMETRY_SHARE` ★ | off | Answer a view from inside a copy that already holds it. |
| `GEOMETRY_PAGES` ★ | off | Paged copies: `1` for read-only views, `2` for every view the GPU is not known to write. |
| `GEOMETRY_PAGES_SHIFT` ★ | off | Also page views that are not 4-byte aligned. |
| `GEOMETRY_PAGES_CHECK` ★ | off | Diagnostic: compare pages with the title's memory. |
| `GEOMETRY_STALE_CHECK` ★ | off | Diagnostic: look for copies that fell behind. |
| `GEOMETRY_ASYNC` | unset | Speed over correctness: refresh geometry copies on a worker thread. |

## Memory

Sizes of the arenas and the choice of card or system memory. The RX 580 has no resizable BAR, so much of the arena is system memory.

| Switch | Default | Effect |
|---|---|---|
| `ARENA_MB` | 256 | Arena that holds default-heap buffers, shader-visible heaps and programs; at most 4095. Launch scripts use 2048. |
| `ARENA_CACHED` ★ | off | `1` uses host-cached memory for the arena. No gain measured. |
| `ARENA_NULL_MB` | 0 | Keep the first N MiB of the arena zeroed, for shaders that compute from a null base. |
| `ARENA_CHECK` | off | Extra checking of arena allocations and frees. |
| `ARENA_LOG` | off | One line per address handed out or refused. |
| `ADDRESS_GUARD` | off | `1`: page table the translated shaders can check, so a bad address hits a sink instead of faulting. |
| `ADDRESS_BINDINGS` | off | `1` records which objects own GPU addresses, for fault reports. |
| `IMPORT_BELOW_ARENA` | unset | `1` keeps a host-memory import the driver placed below the arena. |
| `TITLE_HEAP` | CRT heap | `1` gives `XMemAlloc` a Win32 heap of its own. |
| `TITLE_MEMORY_MB` | from the host | Memory the title is told it has (2048 to 65536). Lower it to shrink its pools. |
| `TEXTURE_MIP_DROP` ★ | `auto` | Leave out the N largest mips of big textures (1 on cards under 12 GiB). |
| `TITLE_WINDOWS_MB` | 64 | Memory for windows over the title's own memory. The RX 580 setup uses 512. |
| `TITLE_BUFFER_COVERAGE` | on | A view counts as covered only if a known buffer spans all of it. |
| `TITLE_BUFFERS_MB` | 512 | Cap on buffers made over title memory for vertex and index views. |
| `TITLE_IMAGE_POOL` | on | Pool title image allocations; `0` allocates each on its own. |
| `TITLE_IMAGE_DEFER` | on | Allocate title textures when first needed. |
| `TITLE_IMAGE_STAGING` | on | Use staged uploads where a host-copyable image would exclude card memory. |
| `PLACED_IMAGE_DEFER` | on | Defer memory for placed textures. |
| `HEAP_GUARD_MB` | 64 | Most padding after a descriptor heap. 0 is none. |
| `XMEM_SEC_COMMIT` | on under Wine | `0` commits XMem sections page by page. No effect on Windows. |
| `POOL_ZERO_PAGES` | unset | `1` answers a read of an unmapped pool page with a zero page. |
| `STREAM_BUFFER_WINDOWS` | on | `0` requires stream-buffer windows to fit in the arena. |

## Uploads and textures

How title textures reach the GPU and how often the runtime checks them for changes.

| Switch | Default | Effect |
|---|---|---|
| `UPLOAD_BATCH` ★ | off | `1`: title image uploads of one submission share a command buffer and barriers. |
| `UPLOAD_BATCH_MB` ★ | built in | Size limit of an upload batch. |
| `UPLOAD_BATCH_SLOTS` ★ | built in | How many batches can be in flight. |
| `UPLOAD_MERGE_WAITS` ★ | on | Fold upload waits into the next submission. Measured 1.4 to 1.7 times faster, same picture. |
| `UPLOAD_NARROW_BARRIER` ★ | off | Experiment: barriers around uploads name only the image stages. |
| `UPLOAD_LOG` | off | Diagnostic: log upload chunks and allocations. |
| `UPLOAD_ALIAS` | off | Experiment: let upload CPU pointers answer as GPU addresses. Changes behaviour. |
| `ORDER_TEXTURE_UPLOADS` | on | Fill host-transfer images through the ordered copy. `0` uses `WriteToSubresource`. |
| `ORDER_BUFFER_COPIES` | on | `0` omits the dependency between buffer copies, for comparisons. |
| `TEXTURE_REFRESH_ASYNC` | off | Refresh changed title textures off the submitting thread. |
| `TEXTURE_PAGE_CHECK` | on | Check texture pages are readable before hashing or copying. |
| `TEXTURE_HASH_BUDGET_US` | 400 | Microseconds a pass may hash. 0 removes the time limit. |
| `TEXTURE_SWEEP_BUDGET_US` | 400 | Microseconds a pass may spend on residency checks and uploads. |
| `TEXTURE_STALE_LOG` ★ | off | Diagnostic: list textures that changed but were not uploaded again. |
| `TEXTURE_PROBE` | off | Diagnostic: one line per view of a title-memory texture. |
| `TRACE_TEXTURE` | unset | Diagnostic: follow given texture addresses. |
| `REFRESH_MAPPED_TEXTURES` | on | Refill mapped textures outside the fill budget. |
| `TITLE_TEXTURE_PERIOD_MS` | 16 | Shortest time between passes over title-memory textures. |
| `TITLE_TEXTURE_CHECK_KB` | 4096 | KiB hashed per pass. |
| `TITLE_TEXTURE_FILL_MB` | 32 | MiB refilled per pass. |
| `TITLE_TEXTURE_FILL_MS` | 8 | Time limit for filling in a pass. 0 is none. |
| `TITLE_EVERY_BUDGET_US` | 0 | Time limit for the synchronous pass before a submission. 0 is none. |
| `TITLE_VIEW_REFRESH_MS` | 0 | Shortest time between checks of one texture's bytes when a view is written. |
| `TITLE_FILL_ASYNC` | unset | Speed over correctness: fill textures on a worker, not the title's thread. |
| `TITLE_PARTIAL_MIPS` ★ | unset | `1` fills a texture from its first readable mip when the large ones are not. |
| `TITLE_PARTIAL_MIPS_MB` | 2048 | Memory those partly filled textures may hold. |
| `TITLE_MIP_CLAMP` ★ | off | Allow a first fill to start at any readable mip. |
| `TITLE_MIP_CLAMP_PLACED` ★ | off | Extend the clamp to textures the title places. Can show leftover memory. |
| `MAP_READBACK` | off | `1` writes small render targets back into title memory when mapped (exposure statistics). |
| `LINEAR_MAP_FIRST` | unset | `1` gives a mapped linear-leased texture the linear mapping instead. |
| `LOCK_TRACE` | unset | Diagnostic: first 256 texture maps with a read range. |
| `PLACED_TEXTURE_UAV` | on | Write UAVs of textures in placed memory. `0` writes a null descriptor. |
| `PLACED_IMAGE_KEYS` | on | GPU-written placed textures keep their image address as their key. |
| `RGBA4_COPY_REFUSE` | unset | `1` refuses footprint copies of RGBA4 targets stored as RGBA8. |
| `VOLUME_MIPS` | on | Compute the layout of 3D textures with mips or block formats. |
| `XG_TRACE` | unset | Diagnostic: log texture layout computers. |
| `XG_TRACE_FORMAT` | unset | A DXGI format number: log its first 256 layout computers. |

## Shadows of title memory

GPU-side copies of memory the title writes directly. The runtime finds what changed and copies only that.

| Switch | Default | Effect |
|---|---|---|
| `WRITE_WATCH` | on for Windows | `0` guards every page instead of using write watch. |
| `SHADOW_FULL_WALK` | unset | Query every page at every refresh. |
| `SHADOW_QUERY_CACHE` ★ | unset | `1` reuses the last page query while nothing has changed. A standard RX 580 speed setting. |
| `SHADOW_JOIN` | unset | `1` merges adjoining pieces into one copy. |
| `SHADOW_KEEP` | on | Copy only the 256-byte pieces the title changed, so shader writes into the copy survive. |
| `SHADOW_RO_KEEP` ★ | off | Experimental: copy the title's read-only pages once. |
| `SHADOW_ALIAS_MS` | 0 | Copy pages mapped at two addresses at most this often. |
| `SHADOW_GPU` | unset | `1` copies aliased pages on the GPU from an imported host section. |
| `SHADOW_GPU_MB` | 1024 | Most memory imported for that. |
| `SHADOW_BAR_MB` ★ | unset | Do not use: the device was lost in the one long run with it. |
| `SHADOW_BAR_MIN_MB` ★ | 64 | Smallest buffer the switch above applies to. |
| `SLOT133_IMPORT` | on | Diagnostic: `0` never imports title memory, so no GPU store can reach it. |
| `SLOT133_LAYOUT_WORD` | unset | `1` reads a fourth argument as a barrier layout instead of a resource state. |
| `STRAY_RO_HEAL` | unset | `1` makes a leftover read-only page writable again when the title writes it. |
| `ACCESSIBLE_CACHE` ★ | unset | Cache readability checks. Gave no speed; leave off. |
| `MEM_PROBE_CACHE` | unset | Add pipeline cache size to the memory probe. |
| `TITLE_WRITEBACK` | on | Copy GPU writes back into title memory. `0` turns it off. |
| `WRITE_VIEW_LOG` ★ | off | Diagnostic: every buffer range the GPU writes through. |

## Console descriptor heaps and views

The title writes some descriptors itself, in console format. These control how the runtime copies and translates them.

| Switch | Default | Effect |
|---|---|---|
| `CONSOLE_HEAP_SHADOW` | on | Keep an arena copy of console heaps that shaders can read. |
| `CONSOLE_FIX_US` | 0 | Microseconds per submission spent translating changed slots. 0 is no limit. |
| `CONSOLE_RETRY_US` | 500 | Microseconds per submission retrying slots with no resource yet. 0 retries all. |
| `CONSOLE_HEAP_GPU` | off | Translate heap slots with a compute pass. No gain measured. |
| `CONSOLE_HEAP_CARD` ★ | unset | With `CONSOLE_HEAP_GPU`: keep the copy in card memory. |
| `CONSOLE_HEAP_ARENA` | unset | With `CONSOLE_HEAP_GPU`: keep the copy in the arena. |
| `CONSOLE_GPU_FILTER` | unset | With `CONSOLE_HEAP_GPU`: rescan only the slots a change touches. |
| `CONSOLE_GPU_TSHARPS` | on | With `CONSOLE_HEAP_GPU`: register texture descriptors on the resolver thread. |
| `CONSOLE_GPU_RETRY_MS` | 2000 | With `CONSOLE_HEAP_GPU`: how often unresolved words are asked again. |
| `HEAP_FAST_COMPARE` ★ | on | Find changed heap slots by comparing 4 KiB blocks in parallel. |
| `HEAP_COMPARE_THREADS` ★ | 3 | Workers for that compare. |
| `HEAP_CROSSCHECK` ★ | 16 | Every Nth submission also run the slow compare and report misses. |
| `HEAP_ANSWERS_KEEP` ★ | off | `1` keeps translated answers across submissions. A large CPU saving on the RX 580. |
| `DESC_MIRROR` | on | Mirror descriptor writes between a heap and the title's address. |
| `COMPUTE_DIRECT_HEAPS` | on | Pass heaps directly in compute user registers. |
| `GRAPHICS_DIRECT_HEAPS` | on | The same for draws. |
| `GRAPHICS_STAGE_LAYOUT` | on | Lay graphics root arguments out as the console does. |
| `CBV_RAW` | off | Alternative constant buffer descriptor mode with a byte count. |
| `SLOT70_TITLE` | on | Give a raw view of title memory a real buffer view instead of null. |
| `UNBACKED_VSHARP` | off | Diagnostic: buffer descriptors written empty because nothing backs them. |
| `UNKNOWN_TSHARP` | off | Diagnostic: texture descriptors with no texture at their address. |
| `BINDLESS_IDLE_WAIT` | off | Restore the old wait for idle before changing the bindless set. |

## Pipeline compilation

The title creates tens of thousands of pipelines. On GCN 4 hardware, compile time is one of the two big costs.

| Switch | Default | Effect |
|---|---|---|
| `PIPELINE_COMPILE` | unset | `on-demand` prepares pipelines at bind time (set by `--first-run-ui`); `cache-only` asks the driver cache first. |
| `LAZY_PIPELINES` | on | Build graphics pipelines at first draw. |
| `LAZY_COMPUTE` | on | Build compute pipelines at first dispatch or by the warm-up thread. |
| `ASYNC_PIPELINES` | off | `1` compiles first-use pipelines on workers. Use `0` when comparing runs. |
| `ASYNC_MIN_BYTES` | built in | Smallest compute module that goes asynchronous. |
| `ASYNC_MIN_BYTES_GRAPHICS` | `ASYNC_MIN_BYTES` | The same for graphics and mesh. |
| `FAST_PIPELINES` | unset | `graphics`, `compute` or `all`: build without driver optimisation. Slower shaders, far shorter builds. |
| `OPTIMIZE_COMPUTE` ★ | unset | File of compute programs that stay optimised under `FAST_PIPELINES`. |
| `FAST_COMPUTE_MIN_BYTES` ★ | 0 | Compute modules smaller than this stay optimised under `FAST_PIPELINES`. |
| `COMPILE_THREADS` | half the threads, 2 to 8 | Compile workers. |
| `GRAPHICS_COMPILE_WORKER` | on | Use a worker for graphics builds. |
| `COMPILE_HEAVY_MAX` | threads minus 1 | Most large builds at once. |
| `SERIAL_BIG_COMPILES` | unset | `1` builds large pipelines one at a time. |
| `BIG_COMPILE_BUDGET_MB` | 3/4 of free memory | Memory budget for large builds. 0 is one at a time. |
| `PIPELINE_THREADS` | half the threads | Workers for reading the session cache. |
| `COMPILE_HELPER` | off | `1` compiles large modules first in a separate process. |
| `COMPILE_HELPER_MIN_BYTES` | 128 KiB | Smallest module sent to the helper. |
| `COMPILE_HELPER_WAIT_MS` | 120000 | How long an async build waits for the helper. 0 is no limit. |
| `COMPILE_HELPER_PENDING_MS` | 120000 | How long a dispatch may wait. 0 is no limit. |
| `COMPILE_HELPER_THREADS` | 2 | Builds the helper runs at once (about 3.5 GB each for very large modules). |
| `COMPILE_HELPER_IDLE_THREADS` | 1 | Of those, how many fill the library at idle priority. |
| `COMPILE_GATE` | `auto` | Keep submissions out of the driver during a compile. `0` can lose the device. |
| `COMPILE_GATE_RECALIBRATE` | unset | `1` measures the driver again instead of using the saved verdict. |
| `COMPILE_GATE_WAIT_MS` | built in | Longest a submission waits at the gate. |
| `COMPILE_GATE_PROBE_MS` | built in | Calibration probe time. |
| `COMPILE_GATE_HELD_WAIT_MS` | 0 | Longer limit when the driver is known to hold. 0 waits until compiles leave. |
| `COMPUTE_WARMUP` | on | Background warm-up of compute pipelines. |
| `COMPUTE_WARMUP_MAX_BYTES` | 1 MiB | Largest module the warm-up builds. |
| `COMPUTE_WARMUP_LIVE_MAX_BYTES` | unset | While the title is submitting, hold back warm-ups larger than this. |
| `COMPUTE_USE_LOG` ★ | unset | File listing every compute module a dispatch used, for `--precompile-pipelines --names-file`. |
| `SKIP_COMPUTE` | unset | Name parts of compute programs that are never built or run. `all` skips every one. |
| `STUB_PIPELINES` | off | Diagnostic: a missing shader does not fail the pipeline. |

## Pipeline cache and prewarm

What is kept between runs so the next run compiles less.

| Switch | Default | Effect |
|---|---|---|
| `PIPELINE_JOURNAL` | on | `0` turns the journal off. |
| `PIPELINE_JOURNAL_SEED_DIR` | `pipeline_cache.d` beside the exe | Read-only journal filled by precompiling. |
| `PIPELINE_JOURNAL_BYTES` | 32 GiB | Cap on the journal. |
| `PIPELINE_JOURNAL_ASK_SHARED` | on | Ask the shared journal too. |
| `PIPELINE_CACHE_BYTES` | 4 GiB | Cap on what a session adds to the cache. 0 turns the session file off. |
| `DIRECT_SESSION_CACHE` | on | `0` merges the offline seed even when only the session cache exists. |
| `STARTUP_CACHE_CHECKPOINTS` | off | Snapshot the cache during startup. |
| `HEAVY_PIPELINE_CACHE_MS` | built in | Compiles at least this long trigger a write of the heavy cache. 0 keeps cache lookups for heavy modules. |
| `PIPELINE_ORDER_LOG` | off | `1` records the order the title first asks for pipelines. |
| `PIPELINE_PREWARM_ORDER` | unset | Order log to prewarm from at boot (`1` for the default file). |
| `PIPELINE_PREWARM_BUDGET_MS` | 300000 | Most build time to prewarm. |
| `PIPELINE_PREWARM_MAX_ENTRIES` | 4096 | Most entries to prewarm. |
| `PIPELINE_PREWARM_MERGE` ★ | unset | Merge all recorded runs instead of taking the longest one. |

## Submission, queues and frame refresh

Where the CPU time of a submission goes, and the switches that trade correctness for speed.

| Switch | Default | Effect |
|---|---|---|
| `SUBMIT_ASYNC` | 0 | Run command-list replay and submission on per-queue workers (up to N batches). |
| `SLOT31_ASYNC` | unset | Speed over correctness: do page mappings on a worker. |
| `SLOT31_RUNS` | unset | Remap runs of pages at once instead of page by page. |
| `SLOT31_CPU_TWIN` | unset | Repeat those mappings in the CPU view of the pool. |
| `QUEUE_PAGE_MAPPINGS` | on | Read, but nothing calls the function; no effect at present. |
| `REFRESH_PER_FRAME` | 0 | Speed over correctness: `1` refreshes shadows and copies once per frame, `2` adds descriptor heaps. |
| `PRELUDE_QUEUE_WAIT` | on | Make the descriptor pass wait for other queues. `0` is an experiment. |
| `MIRROR_EXACT` | unset | `1` signals console fences as soon as the GPU reaches them. |
| `MIRROR_LAG` | unset | Measure how late fence mirrors update. |
| `VALUE_WAIT_TIMEOUT_MS` | 200 | A value gate opens after this time regardless. |
| `LIST_VALUES` | on | `0` drops console list value writes. |

## Display and capture

The window, presentation and saving frames. Captured frames are pictures of the game; keep them out of the repository.

| Switch | Default | Effect |
|---|---|---|
| `FRAME_PACING` | unset | `1` paces frames by the title's interval (set by `--first-run-ui`). |
| `PRESENT_NO_TEAR` | off | `1` keeps the swapchain FIFO only. |
| `PRESENT_UNCAP` | off | Remove the frame-rate cap. |
| `PRESENT_PLANE1` | on | `0` shows only the first output plane. |
| `PRESENT_WINDOW` | title's window | Choose which window receives the picture. |
| `WINDOW` | unset | `WxH` resizes the title's window. |
| `SDR_EOTF` | sRGB | `gamma22` decodes SDR with a 2.2 power curve. |
| `HDR` | off | `1` reports an HDR display to the title. |
| `SHADER_BAR` ★ | on | Progress bar while pipelines compile. |
| `TITLE_HUD` | off | On-screen frame rate and memory figures. |
| `DEV_OVERLAY` | off | Same kind of overlay with submission phases and compile counts. |
| `PACKAGE_SPLASH` | on | `0` disables the splash screen. |
| `CAPTURE` | unset | Folder for saved frames. |
| `CAPTURE_EVERY` | 30 | Save every Nth presented frame. |
| `CAPTURE_LIMIT` | 24 | Most frames saved. |
| `CAPTURE_AFTER` ★ | 0 | Start at this presented frame. |
| `CAPTURE_AFTER_S` ★ | 0 | Start this many seconds into the run. |
| `CAPTURE_RING` ★ | off | Keep only the last N frames. |
| `CAPTURE_TRIGGER` ★ | unset | Capture one frame when this file appears. |
| `CAPTURE_REPEAT` ★ | off | Detect stale frames shown between newer ones. |
| `CAPTURE_SOURCE` | off | Also save the source texture that was presented. |
| `PRESENT_DUMP` | unset | `DIR` or `DIR,N`: write every Nth frame as PNG. |
| `PRESENT_TRACE` ★ | off | Record frame and present events. |

## Input

Keyboard, controller and scripted input.

| Switch | Default | Effect |
|---|---|---|
| `KEYBOARD_PAD` | on, focused | Keyboard and mouse as a pad. `always` reads input even without focus. |
| `MOUSE_SENSITIVITY` | 1 | Mouse to right stick scale, 0.1 to 10. |
| `INPUT_SCRIPT` | unset | Timed presses such as `a@70,start@120`. |
| `INPUT_FILE` ★ | unset | File whose appended lines drive input in a headless run. |
| `INPUT_LOG` | on | Log presses in script form, so a session can be replayed. |
| `INPUT_STATS` | unset | Diagnostic: how the title asks for readings. |
| `INPUT_TRACE` | unset | Diagnostic (build without SDL3): the title's reading calls. |
| `INPUT_ON_PICKER` ★ | unset | `1` presses A once when the account picker appears. |
| `PROMPTS` | `auto` | Button prompt style: `xbox`, `playstation`, `keyboard`. |
| `PROMPTS_SWITCH_MS` | 300 | Shortest time between prompt style changes. |
| `GAMEINPUT_THREAD` | 1 | `0` stops the background pad poll (tests). |
| `RUMBLE` | on | `0` silences rumble. |
| `DS_TRIGGERS` | built in | DualSense adaptive trigger mode. |
| `DS_TRIGGER_GAIN` | 1 | Trigger effect strength, 0 to 4. |
| `DS_TRIGGER_FREQ` | built in | Vibration frequency of the trigger effect. |
| `DS_LIGHTBAR` | unset | `RRGGBB` or `off`. |

## Files and streaming (DirectStorage)

How the title's asset reads are served.

| Switch | Default | Effect |
|---|---|---|
| `DSTORAGE_EXTENDED` | on | `0` refuses page lists, BCPack and swizzle requests. |
| `DSTORAGE_HISTORY` | sidecar file | Path of calibrated BCPack predictor values; `0` disables. |
| `DSTORAGE_HOLD_PAGES` | on | Hold page requests until submitted. |
| `DSTORAGE_HOLD_MS` | 2000 | Longest a hold lasts. |
| `DSTORAGE_WORKERS` | built in | Worker threads. |
| `DSTORAGE_FAST_INFLATE` | on | `0` uses the plain inflate. |
| `DSTORAGE_FAST_BCPACK` | on | `0` uses the scalar BCPack search. |
| `DSTORAGE_FITTED` | on | `0` requires confirmed BCPack entries. |
| `DSTORAGE_LOST_DIVISOR` | 32 | Up to 1 in N blocks of a texture may be approximated. 1024 is the decoder's limit. |
| `DSTORAGE_TRACE` | off | Log every retired request. |
| `BCPACK_NATIVE` | on | `tools/bcpack.py`: `0` uses the Python path. |
| `IO_TRACE` | unset | File with one line per read the title asks for. |
| `READ_STATS` ★ | unset | Every N seconds: read counts, sizes and latencies. |

## Offline console services

Stand-ins for the console's system libraries. Nothing here connects to any online service.

| Switch | Default | Effect |
|---|---|---|
| `GAMERTAG` | built in | Local profile name. |
| `PACKAGED` | 1 | `0` makes the process report as not packaged. |
| `PACKAGE_ID` | built in | Package identifier string. |
| `ANALYTICS_FORM` | by device | Form string of the analytics info call. |
| `LOCAL_SPEECH` | unset | `1` forwards speech synthesis to the host library where present. |
| `AUDIO` | host output | `silent` discards all audio. |
| `LOG_GAME_EVENTS` | off | Log the title's game event calls. |
| `TRACE_XGAMESAVE` | off | Log every save call. |

## Console COM slot numbers

The console's D3D12 interfaces add methods at fixed vtable slots. These override the numbers if a build differs. Leave them alone.

| Switch | Default | Effect |
|---|---|---|
| `XS_FRAME_INTERVAL_SLOT` | built in | Slot of `SetFrameIntervalX`. |
| `XS_SCHEDULE_EVENT_SLOT` | built in | Slot of `ScheduleFrameEventX`. |
| `XS_WAIT_EVENT_SLOT` | built in | Slot of `WaitFrameEventX`. |
| `XS_FRAME_STATISTICS_SLOT` | built in | Slot of `GetFrameStatisticsX`. |
| `XS_QUEUE_X_SLOT` | built in | Slot of `CreateCommandQueueX`. |
| `XS_LIST_X_SLOT` | built in | Slot of `CreateCommandListX`. |
| `XS_PRESENT_X_SLOT` | built in | Queue slot of `PresentX`. |
| `XS_SUSPEND_X_SLOT` | built in | Queue slot of `SuspendX`. |
| `XS_RESUME_X_SLOT` | built in | Queue slot of `ResumeX`. |
| `XS_STREAM_ENUM` | console and PC | `pc` accepts only PC pipeline-stream numbering. |
| `DEPTH_BOUNDS_SLOT70` | on | Forward console list slot 70 to `OMSetDepthBounds`. |

## Loader, CPU and process

Running a console executable on a PC.

| Switch | Default | Effect |
|---|---|---|
| `SKIP_CPU_CHECK` | unset | `1` skips the AVX check (exit code 4). |
| `ISA_PATCH` | on | `0` disables rewriting of instructions the host CPU lacks. |
| `ISA_FUSE_4B` | off | Also rewrite a class of 4-byte AVX2 sites. |
| `LZCNT_PATCH` | on | `0` disables the `LZCNT`/`TZCNT` rewrite. |
| `CLZERO_PATCH` | on | `0` emulates `CLZERO` on each fault instead. |
| `CLWB_PATCH` | on | `0` traps `CLWB` every time. |
| `TLS_GA_PATCH` | on | `0` disables a thread-local storage rewrite. |
| `BASE_RESERVED` | set by the runtime | Internal marker for the relaunch that reserves the image base. Do not set. |
| `RT_ENV_INIT` | never set | A name looked up only to make the C runtime build its environment table. |
| `RNG_SEED` | random | Repeatable random bytes for testing. |
| `TITLE_WATCHDOG` | on | `0` disables the title's hang watchdog handling. |
| `TITLE_WATCHDOG_KICK` | unset | `<trap RVA>,<kick RVA>`: keep the watchdog quiet. Addresses are measured locally. |
| `TITLE_PATCH` ★ | unset | `<rva>:<expected>:<new>[;...]`: byte changes to the loaded image. Values are measured locally. |
| `SKIP_ASSERTS` | 0 | Step over the first N soft asserts. |
| `SKIP_INT3` | off | Log and step over every `int3` in title code. |
| `SKIP_NULL_WRITE` | off | Diagnostic: survive the title's deliberate hang-detector crash. |
| `UNIMPLEMENTED` | built in | What an unimplemented import does: `log` returns 0; `stop` ends the run. |

## Crashes, hangs and device loss

Turn these on when the GPU or the game stops.

| Switch | Default | Effect |
|---|---|---|
| `CRASH_DUMP` ★ | off | Folder for a minidump on a fatal exception. Dumps hold game memory; never share them. |
| `CRASH_DUMP_FULL` ★ | off | Larger dump. |
| `DEVICE_FAULT` | unset | `1` enables device-loss and stall reports; the launch script uses 2. |
| `DEVICE_FAULT_ROOTS` | off | Include each dispatch's root words in the report. |
| `DEVICE_MARKERS` | unset | `1` writes per-draw GPU markers (AMD) to find a hang. |
| `DESCRIPTOR_RING` | unset | Record the descriptor tables each list binds. |
| `STALL_CHECKPOINTS` | off | Ask for checkpoints even if the device was not reported lost. |
| `HANG_EXIT_S` | 0 | Treat this many seconds without progress as a hang, report and exit. |
| `AFTERMATH` | off | NVIDIA Aftermath crash dumps. |
| `AFTERMATH_DLL` | built in path | Aftermath library. |
| `AFTERMATH_DIR` | built in | Where dumps go. |
| `AFTERMATH_KEEP_SPIRV` | unset | Keep every module for the decoder. |
| `AFTERMATH_SHADER_ERRORS` | unset | More shader error reporting. |
| `STRICT_REPLAY` | unset | Fail a command list on an unresolved resource instead of dropping the draw. |
| `LOCAL_DIAGNOSTICS` | unset | Turn on boot diagnostics on stderr. |
| `STALL_SAMPLE` | off | Once a second, print the call chain of busy threads. |
| `STALL_ALL` | unset | With the sampler: at this second, dump every thread. |
| `STACKS` | unset | Dump thread stacks at these seconds after entry. |
| `STACK_BEGIN` | marker | Not a setting: a marker string `scripts/windows-boot/mapped_stack.py` uses in debugger output. |
| `STACK_END` | marker | The matching end marker. |
| `PEEK_RVA` | unset | With the stall sampler: print one value from the image each second. |
| `PEEK_WATCH` | unset | With the stall sampler: print the watchdog table (one specific build). |
| `PEEK` | unset | Print values at given image offsets every `PEEK_SECONDS`. |
| `PEEK_SECONDS` | 5 | Period of `PEEK`. |
| `POOL_DIAG_AT` | unset | Dump a resource pool when a given assert hits. |
| `GAME_STATE_RVA` | unset | `tools/stage_timeline.py` and `boot.ps1`: where the game state value is. Not published. |
| `SESSION_STATE_RVA` | unset | The same for the session state value. |

## Profiling and timing

Measuring where time goes.

| Switch | Default | Effect |
|---|---|---|
| `GPU_PROFILE` ★ | unset | Every N seconds: GPU time per shader and card memory use. |
| `GPU_PROFILE_TOP` ★ | 30 | Pipelines listed per report. |
| `GPU_PROFILE_GAPS` ★ | 0 | Log GPU idle gaps of at least N ms. |
| `GPU_PROFILE_COPY` ★ | off | Include copy work in the profile. |
| `GPU_LATENCY` | off | Per-queue submit-to-done times. |
| `GPU_LABELS` | unset | Write console list labels when the GPU finishes. |
| `PASS_TRACE` | unset | Order of compute programs in the frame after every Nth present. |
| `SUBMIT_PHASES_SECONDS` | 5 | Period of the CPU submission-phase line. 0 is off. |
| `PHASE_LOG` ★ | unset | Log phases that took at least N ms. |
| `FRAME_TIMES` ★ | unset | File with the time of every presented frame. |
| `SAMPLE_MS` | unset | Start the CPU thread sampler at this period. |
| `SAMPLE_REPORT_S` | 10 | Seconds between sampler reports. |
| `SAMPLE_WAITS` | unset | Also sample waiting threads. |
| `SAMPLE_GAP` ★ | unset | Report samples taken while the GPU is idle separately. |
| `SAMPLE_SHIMS` | unset | Share of title-thread samples inside the runtime. |
| `SAMPLE_DETAIL` | unset | Thread IDs to unwind 16 frames deep. |
| `SAMPLE_FIND` | unset | Say which threads have these functions on their stack. |
| `SAMPLE_WATCH` ★ | unset | Record two registers when a sample lands in an address range. |
| `PSO_PROFILE` | off | Time every pipeline creation. |
| `TRACE_PIPELINE_COMPILE` | off | Log each pipeline build's trigger and thread. |
| `MEM_PROBE` | unset | Every N seconds: memory by type and consumer. |
| `MEM_TRACE` ★ | off | Page state of textures still waiting for memory. |

## Probes: draws, compute and descriptors

Deep diagnostics. All are off by default, most slow the run, and several write game data to disk or the log.

| Switch | Default | Effect |
|---|---|---|
| `DESC_PROBE` | unset | Which heap slots the API wrote and which the title wrote. |
| `DESC_LOG_PROGRAM` ★ | unset | Log descriptor words for matching programs. |
| `DESC_LOG_OFFSETS` ★ | unset | Byte offsets for that log. |
| `DRAW_DIAG` | with local diagnostics | Log sampled draws and whether they were skipped. |
| `FSDRAW_PROBE` | unset | Records of full-screen draws and their bindings. |
| `FSDRAW_SLOTS` | 4 | Table slots shown. |
| `FSDRAW_POKE_CB` | unset | Experiment that changes the picture: write a known colour into a constant buffer. |
| `DEPTH_PROBE` ★ | off | Sample draws into the shadow-map sized viewports. |
| `DEPTH_PROBE_RECORDS` ★ | off | Records written by a patched vertex shader. |
| `COMPUTE_INPUTS` | unset | Turn on the compute input probe. |
| `COMPUTE_INPUT_LIMIT` | all | Matching dispatches logged in full. |
| `COMPUTE_INPUT_DRAW_LIMIT` ★ | all | The same for draws. |
| `COMPUTE_INPUT_SLOTS` | unset | `root/slot` pairs to read. |
| `COMPUTE_HEAP_RECORDS` | unset | Records to read from a heap. |
| `LOG_ALLOCINFO` | unset | Every resource allocation query. |
| `LOG_EXE_PIPELINES` | unset | Pipelines that use shaders from the executable. |
| `PROGRAM_HASH_LOG` ★ | off | Each compute program's library name and container hash. |
| `PSO_STREAM_AUDIT` | off | Raw pipeline-stream tags. |
| `GEOMETRY_CENSUS` ★ | off | Counts of views, failures and per-draw pipeline statistics. |
| `MESH_PROBE` ★ | unset | Every N seconds: save what mesh-as-compute passes wrote. Needs the census. |
| `MESH_PROBE_MB` ★ | built in | Probe buffer size. |
| `MESH_PROBE_DIR` ★ | unset | Where samples are saved (game data). |
| `MESH_PROBE_ONLY` ★ | all | Name parts to sample. |
| `MESH_PROBE_START` ★ | 0 | Seconds before the first sample. |
| `MESH_LEDGER` ★ | unset | Every N seconds: every mesh draw of one frame. |
| `MESH_LEDGER_START` ★ | 0 | Seconds before the first ledger. |
| `PS_SWAP` ★ | unset | Folder of variant pixel shaders, drawn in alternate turns for measurement. |
| `PS_SWAP_S` ★ | built in | Seconds per turn. |
| `PS_SWAP_LISTS` ★ | built in | Command lists per turn. |
| `DRAW_CAPTURE` ★ | unset | Folder: capture one frame's draws of a chosen pixel shader. |
| `DRAW_CAPTURE_PS` ★ | swap variants | Pixel shader name part. |
| `DRAW_CAPTURE_RANGE` ★ | all | Draw ordinals `a-b`. |
| `DRAW_CAPTURE_MAX` ★ | 6 | Most draws. |
| `DRAW_CAPTURE_MB` ★ | 512 | Staging memory. |
| `DRAW_CAPTURE_AFTER_S` ★ | 0 | Seconds before capturing. |
| `DRAW_CAPTURE_STEADY` ★ | 3 | Neighbouring frames that must look alike. |
| `DRAW_CAPTURE_STEADY_DIFF` ★ | 0.04 | Allowed difference between them. |
| `DRAW_CAPTURE_TRIES` ★ | 12 | Frames to try. |
| `DRAW_CAPTURE_WAIT_S` ★ | 90 | Longest wait for GPU copies. |
| `DRAW_CAPTURE_SETTLE_S` ★ | 8 | Delay before the CPU reads them. |

## Differential execution

Runs the old and new translation of a compute program on the same memory and compares the results. See [DIFF_EXEC.md](DIFF_EXEC.md). Not for play.

| Switch | Default | Effect |
|---|---|---|
| `DIFF_PACK` ★ | unset | The old pack to compare against. |
| `DIFF_RUNS` ★ | 3 | Jobs per program. |
| `DIFF_EVERY` ★ | 100 | Dispatches between jobs. |
| `DIFF_AFTER` ★ | 0 | Seconds before the first job. |
| `DIFF_ARM` ★ | unset | Jobs run only while this file exists. |
| `DIFF_ONLY` ★ | all | Name parts to include. |
| `DIFF_SWAP` ★ | unset | Alternate variants every N seconds to compare cost. |
| `DIFF_WINDOW_MB` ★ | 1024 | Most arena a job compares. |
| `DIFF_HOST_SNAPSHOTS` ★ | 0 | `1` allows snapshots in system memory. |
| `DIFF_LOG` ★ | unset | File with one JSON line per job. |

## Ambient stand-in pass

An extra compute pass that fills in indirect light the card cannot ray trace. Off unless `AMBIENT_PASS` names a program. The names and offsets it needs belong to the game and are not published. See [AMBIENT_PASS.md](AMBIENT_PASS.md).

| Switch | Default | Effect |
|---|---|---|
| `AMBIENT_PASS` ★ | unset | The translated helper program (SPIR-V). |
| `AMBIENT_PASS_PROGRAMS` ★ | unset | Name parts of the programs it runs after. |
| `AMBIENT_PASS_LEVEL` ★ | 0.15 | Light level. |
| `AMBIENT_PASS_LEVEL_FILE` ★ | unset | File re-read every 2 s: level, and optionally creases on or off. |
| `AMBIENT_PASS_TINT` ★ | `1,0.98,0.94` | Colour multiplier. |
| `AMBIENT_PASS_GRID` ★ | `320x360` | Thread groups. |
| `AMBIENT_PASS_CREASE` ★ | `1,0.6` | Crease strength and radius in metres. |
| `AMBIENT_PASS_NEAR` ★ | 0.1 | Near plane for reading depth. |
| `AMBIENT_PASS_TAN_Y` ★ | 0.45 | Tangent of half the vertical field of view. |
| `AMBIENT_PASS_CEILING` ★ | 1000 | Values above this are treated as garbage. |
| `AMBIENT_PASS_PROBE` ★ | unset | Describe given descriptors in the log. |
| `AMBIENT_PASS_OFFSETS` ★ | unset | Table offsets to log; the last is the output image. |
| `AMBIENT_PASS_MASK_OFFSET` ★ | unset | Offset of the mask image, for the census. |

## Developer tools and tests

Read by scripts, test runners and offline tools, not by a normal game launch.

| Switch | Default | Effect |
|---|---|---|
| `TOOLS_DIR` | repository `tools/` | Benchmarks and tests: which copy of the tools to use. |
| `TEST_COUNT` | set by the runner | Semantic test runner bookkeeping. |
| `SCENE_MODE` | set by the runner | Guest scene test mode. |
| `SCENE_AUDIO` | `offline` | Guest scene: `winmm` plays audio. |
| `COMPARE_RAW_TRACEBACK` | unset | Conformance compare: show the raw traceback. |
| `VK_HARNESS` | built harness | `tools/first_light.py`: path of the Vulkan harness. |
| `VULKAN_LOADER` | system | `tools/vk_subgroup_info.py`: Vulkan loader library. |
| `WORLD_ATLAS_NATIVE` | on | `0` uses the Python atlas matcher. |
| `RDNA2_ISA_XML` | unset | ISA description file for coverage reports. |
| `HW_ARCH` | detected | Hardware oracle: GPU architecture. |
| `HW_DRM_NODE` | automatic | Hardware oracle on Linux: render node. |
| `HW_DRM_ALLOW_DISPLAY` | unset | Allow a GPU that drives a display. |
| `AMD_CLANG` | from the SDK | Hardware oracle: compiler. |
| `HIP_DLL` | from the SDK | Hardware oracle: HIP runtime. |
| `HOST_CC` | Visual Studio | Hardware oracle: host compiler. |

## Read only by the other runtimes

These are set or read by the D3D12 runtime (`d3d12/`, upstream's `leonida.exe`) launch scripts. `gta6rt`, which this fork runs, ignores them.

| Switch | Default | Effect |
|---|---|---|
| `CACHE_DIR` | beside the build | D3D12 runtime shader cache folder. |
| `DATA_DIR` | beside the build | D3D12 runtime data folder. |
| `DISPLAY_MODE` | 3840x2160 | D3D12 runtime: display size the console output reports. |
| `ASPECT` | unset | D3D12 runtime: wide aspect such as `21:9` or `auto`. |
| `PRESENT_SCALE` | `stretch` | D3D12 runtime: `fit` letterboxes. |
| `BCPACK_TABLES` | built in | D3D12 runtime: BCPack format tables. |
