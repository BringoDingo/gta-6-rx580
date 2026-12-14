# RX 580 run log (Polaris, no mesh shaders, no maintenance5)

Chronological notes from local runs, newest last. Paths such as D:\Dev\work\shaders are this machine's layout.
Per-exe addresses (RVAs) and the skip-compute name list are deliberately left out: upstream does not publish them,
and they must be measured from your own dump. `<runs>` is the local run-output folder.

Measured in run play1/wd1 (2026-11-26): indirect graphics recorded ~10.5K, emitted 64; skipped 8,901 "mesh indirect" (no vkCmdDrawMeshTasksIndirect — my mesh-as-compute only handles direct DispatchMesh, which the title never uses) and 426 "robust sized index binding" (no VK_KHR_maintenance5 on the Polaris driver). Skip logic: runtime/src/vulkan_replay.h ~2774-2784 and ~4391.

Update 2026-11-27 (run world1, adaptive gate, all async, captures every 15 frames, CAPTURE_LIMIT=800): the title DOES reach the world at ~865 s; its frames are solid black (~90 frames to 1390 s, ~0.2 fps). Indirect graphics: recorded 67,928, emitted 75; skipped mesh 43,475, pending_pipeline 19,727, robust_index 2,334. CPU is not a bottleneck (game 8-25% of all cores); private memory reaches ~19 GB on a 16 GB machine (pagefile peak 6.5 GB). Black world = the mesh-indirect gap, so the next implementation is mesh-as-compute for ExecuteIndirect.

2026-11-27 commit 7047f1a31 (ours-local): indirect mesh draws as compute (clamp kind 4 + per-record dispatch/draw loop in vulkan_replay.h; LEONIDA_MESH_INDIRECT=0 disables). Run mesh1: mesh skips 0, emitted 33,891 (every call has 1 record), then the whole PC hard-froze at ~850-930 s (Kernel-Power 41, bugcheck 0). Suspected cause: mesh shaders translated 2026-11-24 lack upstream d6217dbf5 (s_barrier off the structured top level -> memory fence; a barrier not all waves reach deadlocks the GPU). 2026-11-28: merged mandy (ProjectLeonida/mandy = same repo as origin, 1608 commits) as 911eb6cba; mesh shaders re-translated into D:\Dev\work\shaders\spirv_meshfix. The d3d12/ (leonida.exe, VIctory-based) runtime needs SM 6.6 + mesh shaders, so not usable on the RX 580.

2026-11-28 runs mesh3-mesh6 (re-translated mesh shaders, merged mandy, free disk, guard script, COMPILE_THREADS=3 COMPILE_HEAVY_MAX=1): no PC stall, no DEVICE_LOST in mesh5/mesh6 (mesh4 lost the device at ~1050 s). mesh6: indirect graphics recorded 185,143 emitted 167,177 (skips: pending_pipeline 11,495, robust_index 4,889), yet captures at frames 7261-7381 are all-black (0.00), then the loading slideshow resumes - emitted world draws are not producing a visible image. LEONIDA_TITLE_MEMORY_MB=10240 slowed the load (slideshow past frame 10,000), so leave it unset. New: LEONIDA_CAPTURE_AFTER=<frame> (commit 0a4109b0b). Next: find why emitted world draws render black (LEONIDA_CAPTURE_SOURCE=1, per-pass checks, skipped compute lighting), then the maintenance5-free indexed indirect fallback.

2026-11-28 (user set TdrDelay/TdrDdiDelay=60 and rebooted). Run tdr1 (LEONIDA_PIPELINE_PREWARM_ORDER=1 from pipeline-cache\pipeline_order.log): emitted 502,411 of 524,288 indirect draws, pending_pipeline only 174; user saw a scene with horizontal lines, nothing recognisable. All 519 DirectStorage failures were BCPack bc=7/bc=6 with reason=missing-profile: our build never generated <work>/shaders/bcpack/history.bcph (tools/build_dstorage_history.py <game-root> --out D:\Dev\work\shaders\bcpack\history.bcph; slow, >10 min).

2026-11-29: history.bcph built (needs vcvars64 for `cl`; 21 min) -> 0 DirectStorage failures. Run tdr4 (LEONIDA_CAPTURE_RING=1, commit 0772b9e6e; LIMIT=120 EVERY=5 AFTER=7000): first real world frame at ~frame 9,500 (white fade, then sunset sky, horizon, purple/white lights) covered by regular horizontal dark bands: period 64 rows at 1080p, ~32 dark/32 lit, soft edges (before a blur/upscale). Not yet traced to a pass. Load length varies 9,300-12,000 frames, so always use the ring capture.

2026-11-29 run short1 (25 min cap; + LEONIDA_TEXTURE_REFRESH_ASYNC=1, boot.ps1 -NoD3d12Trace (commit d30a8ecd0), CAPTURE_EVERY=1 LIMIT=60 AFTER=8500 RING=1): in tdr4, world frames cost ~140 ms x 24 submissions, 110 ms of it "textures" (refresh_title_textures on the submit thread); async moved that to 0 ms. Frame 8,500 at ~270 s (33-42 fps early), but the loading phase then ran at 1.5 fps with submit work only 4% of wall time (title waiting, CPU 10-20%: suspect D: HDD holding both game files and the pagefile). World at ~1,265 s (frame ~9,900), 0.2-0.4 fps; same 64-row bands in the sky. C: had only 6 GB free: moved old logs/caps to D:\leonida-runs-archive. Next: -Stacks during the slow phase to see what the title waits on.

2026-11-29 stacks1/capfix1: the 1.5 fps "loading" phase was my capture: VulkanPresenter::write_capture read the frame byte-by-byte from write-combined memory on the title's present thread (commit 7dab44cb1: prefer HOST_CACHED + one bulk copy; ~7 ms a capture now). Disk is NOT the bottleneck (game read ~0 MB/s in the slow phase), so running from D: HDD is fine. capfix1: loading 14-50 fps, world at ~765 s (12.75 min), ~10,000 more frames by 1500 s. World frames still 0.2-0.4 fps: present thread waits on the submit mutex, FenceWaitDispatcher waits on GPU fences, submit CPU only 25-45% of wall time -> looks GPU-bound; no GPU timestamp option exists in the runtime yet. Stripes still present (sky, 64-row period). Stack helper: scratchpad stack_of.py <log> <t> <thread>.

2026-11-29 merged origin/main (1,712 commits) as 40acfbe1c; added LEONIDA_GPU_PROFILE=<s> (405a613de: per-shader GPU time from timestamps; it turns on the device-fault diagnostics object). Run gpu1: world GPU busy 66-94% on the direct queue; draws + indirect clamp + mesh-as-compute were only ~0.6 s of every ~7-9 s busy. 96% of compute time = 40 library compute programs (lib_cs_01914, 01941, 01259, 03004, 01981, ...) at 30-130 ms each per frame, built UNOPTIMIZED by LEONIDA_FAST_PIPELINES=all. New LEONIDA_OPTIMIZE_COMPUTE=<names file> (6720e879f) keeps named ones optimized; precompile them with the same env (gta6rt --precompile-pipelines --names-file <file>; 40 took 15 s). Hot list: <runs>\hot_gpu1_top40.txt. Stripes unchanged after the merge (frame ~19,700 reached by 1350 s).

2026-11-29 runs gpu3-gpu5: CPU side per submission was heaps ~11 ms (console descriptor heap: its page refresh ~4-5 ms + slot fixing ~7 ms) and shadows ~12-16 ms; walk timers (23261c722, "shadow walk parts" log line) showed VirtualQuery ~150-385 calls at ~55 us each = 9-12 ms. LEONIDA_SHADOW_ALIAS_MS=250 did nothing. Commit 707eff26e: LEONIDA_SHADOW_QUERY_CACHE=1 (reuse the last answer for hot write-watched pages with no journal change) cut queries to 19-64 and shadows to 5-9 ms; LEONIDA_FAST_COMPUTE_MIN_BYTES=2097152 keeps every compute module under 2 MiB optimized (all 3,973 precompiled offline in 44 min into <runs>\pipeline-cache, 1.3 GB). gpu5: world 1.4-1.8 fps, GPU 38-52% busy, submit thread ~80% of wall time; next cost = heap slot fixing (~7 ms), heap page refresh, copies ~4 ms, write-back ~3-4 ms. Use both new settings on every run.

2026-11-29 merged 120 more upstream commits (a98b839bc, clean). Run gpu6 tried LEONIDA_CONSOLE_HEAP_GPU=1 + LEONIDA_CONSOLE_GPU_FILTER=1: no gain (heaps 13.8-19.6 ms vs 11-12, heap-fix 9.6 ms, world 1.4-1.6 fps vs gpu5 1.4-1.8) - leave it off.

2026-11-29 runs gpu7-gpu11: nearly all remaining VirtualQuery calls were pages marked kRequery by "whole address space changed" journal entries from xmem commit_pages_locked (1-2 a submission). Commit 1bee5c0f6 logs only the g_page_addresses of the committed pages (and size-0 frees their known extent): re-queries 0, VirtualQuery ~2.3 ms a submission, world 1.6-2.0 fps. Slot fixing: ~4.6-5 ms is inside the fix_console_slots loop itself and not explained by timers (vsharp misses 0.6, records 0.3, retry 0.5). xperf exists but needs admin; scratchpad prof_stacks.py aggregates boot.ps1 -Stacks dumps (symbolize with the SAME gta6rt.exe build).

2026-11-29 run gpu12 (41 -Stacks samples, prof_stacks.py): submit thread 12/32 samples in BindlessSet::create (vkAllocateMemory in amdvlk), continuously t=1045-1100 s. Cause: the bindless descriptor table keeps doubling (8M slots = 320 MiB at t=725 with only 39k used; then ~16M) because our shaders were translated with --descriptor-hash fnv1a (log: "descriptor hash: fnv1a (all 29279 modules)"); FNV-1a keys differing only in high bits share low bits. Real fix = re-translate with rdna2spirv/make_game --descriptor-hash fnv1a_fmix32 (invalidates every pipeline cache; precompile again). Also 4/32 samples: PipelineState::build_mesh_compute reading .spv from disk (ShaderLibrary::spirv) on the submit thread.

2026-11-29 repo survey before the re-translation: upstream is now ProjectLeonida/mandy (747 forks, ~300 open PRs). Our Vulkan gta6rt path is the only one usable on the RX 580; every other GTA VI PC runtime (ProjectLeonidaL/leonida Rust continuation, VIctory-* forks, fixafail, i95 launcher's 47 runtimes) is D3D12 needing SM 6.6 + mesh shaders. Candidate for later: PR #2566 (aslan2142/leonida integration/perf-cpu-gpu-r6, fetched as refs/remotes/aslan/perf-r6; 68k lines, 7 conflicts with ours-local) - PageMirror/in-place console heap + translator perf incl. 872a8cf41 "heap T# carries its bindless index in dword 6" (shaders skip hash probing); runtime stays compatible with older packs, so it can be merged later without re-translating, but its translator gains need another translation. Other relevant open PRs: #1877 (reuse rendering scopes across draws), #1196 (bulk descriptor staging copy), #2391/#1897 (shadow walk). Re-translation 2026-11-29: make_game --stages shaders --jobs 12 --wave64-emulate off --mesh-compute --pc-tail-ubo --descriptor-hash fnv1a_fmix32 (LEONIDA_TRANSLATE_EXTRA="--no-validate --wave64-graphics off"); old output kept as D:\Dev\work\shaders\spirv_fnv1a (16.5 GB). Last full shader stage took ~40 min.

2026-11-29 re-translation result (D:\Dev\work\shaders\spirv = new fmix32, translator 5e6edcf9; old = spirv_fnv1a): bindless table now 262k slots/10 MiB for 45k entries (fixed). BUT runs gpu13-gpu15: world frames flat grey/dark grey in the letterbox (old shaders: sunset sky + stripes), world fps 0.4-1.0 and GPU 70-84% busy: library compute programs now cost 50-370 ms each (lib_cs_01372 368 ms, 01339 162, 01396 116, 01378 72) vs ~5-12 ms with the old pack. pending_pipeline skips 48k (cold) then 33k (second run). Not yet known whether the hash or the 62 translator changes since 2026-11-24 cause it; bisect = translate current translator with --descriptor-hash fnv1a. Revert = rename spirv -> spirv_fmix, spirv_fnv1a -> spirv.

**Why:** these are the remaining work items to get world geometry drawn on this GPU once the load completes.

**How to apply:** next big implementation = mesh-as-compute for ExecuteIndirect (GPU-driven dispatch count + generated VS draw), plus a non-robust index-buffer fallback. Related: .

2026-11-30 quick-bisect findings (no full re-translation needed): one module translates in ~2 s: `python -I tools/rdna2spirv.py <one .s> --out <dir> --no-asm --mesh-compute --pc-tail-ubo --descriptor-hash=fnv1a|fnv1a_fmix32 [--descriptor-table plain|tagged] --no-validate --wave64-graphics off` (library .s files: D:\Dev\work\shaders\library\disasm\lib_cs_NNNNN.s). lib_cs_01372: old pack 1,861,300 B, current translator fnv1a 1,832,388, fmix32 1,832,580, plain+fnv1a 1,830,452 -> the hash costs ~190 B, translator changes ~2-4% of code. The old pack has NO `descriptor_table` meta (plain layout); new modules are `tagged` (shader reads a kind word the runtime fills, vulkan_bindless.h ~660) - a second change besides the hash. Runtime picks hash/layout globally (majority of module metas, or LEONIDA_DESCRIPTOR_HASH / LEONIDA_DESCRIPTOR_TABLE env), so a hybrid pack of only the modules a run uses can be forced with env. Cold-cache is another suspect for the grey frame: every new SPIR-V needs fresh pipelines (pending_pipeline 33k vs 174 in the warm tdr1 run).

2026-11-30 REINTERPRETATION of the new-pack "grey": the gpu15 ring capture (<runs>\cap_gpu15, frames ~30000-30721) shows frames 030-043 = the clean Lucia loading-screen artwork (sunset, palm, car, no 64-row stripes), then black and flat grey (43.8/45.8/51.0) at the end. So the new pack renders the loading art without the old stripes, and the grey is the NEXT scene (intro cutscene / credit cards), not a regression of the same scene. Earlier old-vs-new comparison compared different scenes. Reference video of the real intro (PS5 Pro, https://www.youtube.com/watch?v=iVy1zG39YTk): Rockstar logo ~12 s, dark night 3D cutscenes with letterbox+subtitles interleaved with illustrated credit cards (patterned dolphin/deer/flamingo shapes on dark grey-purple), purple "VI" title ~48 s. The built-in browser can play it: set quality via movie_player.setPlaybackQualityRange('hd1080'), seek via video.currentTime, zoom-screenshot region [8,34,560,345] at 1600x900 viewport. Still to verify: compute-pass slowness (lib_cs_01372 368 ms) and pending_pipeline skips are real regressions or a different phase.

2026-11-30 run gpu16 (new fmix32/tagged pack, 2400 s, ring 120 frames every 15; captures in <runs>\cap_gpu16, ring file order is NOT chronological - use index.txt's last 120 lines): chronology = Lucia loading art (clean, pulsing fade) -> black -> flat grey 43.8/45.8/51.0 -> white-grey "PROLOGUE" title card (frame ~27406) -> grey -> black 3D with HUD prompt "Move around / Move the camera" (frames ~27750-27840, i.e. the take-control moment, input script's A presses likely skipped cutscenes). So the new pack reaches the end of the intro; HUD/UI renders, the 3D world is black (the known gap, not a regression). End stats: indirect graphics recorded 342k emitted 211k skipped 131k (robust_index 78k, pending_pipeline 53k); direct queue 73-76% busy. Per-run GPU ms of library compute (top-30 appearances): old pack gpu11/12: lib_cs_01396 26-32, 01378 1-11, 01372 21; new pack gpu13: 69/75/58; gpu16: 134/88/93, plus 01390/01385 1-2 -> ~10. So 3-5x slower on the new pack, but the old runs never reached this phase, so inputs may differ. boot.ps1 ended with the log-lock error at the very end of gpu16 even though the run completed all 2400 s.

2026-11-30 gpu17 = SAME settings as gpu16 but -Shaders D:\Dev\work\shaders\spirv_fnv1a (old pack; runtime log: "descriptor hash: fnv1a; table: 9311 tagged / 19968 plain modules; using tagged" - so the old pack already held ~9.3k tagged modules, probably the 11-28 mesh re-translation). RESULT: REGRESSION CONFIRMED. Old pack renders the 3D world at the take-control moment (ring frames ~24900-25700 of gpu17): dusk/sunset horizon with red/green/yellow light spots, covered by ~64-row horizontal stripes, with the same "Move around / Move the camera" prompt (frame ~24961); it reached the prompt ~frame 24960 vs ~27750 for the new pack, where the 3D is black. Indirect graphics at end: old recorded 4.3M emitted 4.19M (pending_pipeline 5.2k, robust_index 110k) vs new recorded 342k emitted 211k (pending 53k, robust 78k). Compute ms/run, same top programs (gpu17 old vs gpu16 new): lib_cs_01396 26.8 vs 134, 01378 13.0 vs 88, 01372 29.8 vs 93, 01390 0.5 vs 10.3, 01385 0.6 vs 9.6 (3-20x slower) and the new pack also runs them far more often (dispatch = 76% of direct GPU time vs 52%). Old pack bindless table 8.4M slots / 320 MiB (the growth problem) but ran 2400 s without a crash. So my earlier "grey is just the next scene" reading was only half right: the scene order is the same, but the new pack's 3D world is black where the old one draws it. Next = bisect which of {fmix32 hash, tagged-everywhere, 62 translator changes} breaks it: overlay current-translator fnv1a modules (library compute first, ~2.7k modules, ~8-10 min to translate) onto spirv_fnv1a and rerun. Until then spirv_fnv1a is the better working pack (revert = rename spirv -> spirv_fmix, spirv_fnv1a -> spirv).

2026-11-30 bisect arm A, run bis1 (pack D:\Dev\work\shaders\spirv_bisectA = hard-linked spirv_fnv1a + its library\ replaced by all 2,684 library compute modules translated with the CURRENT translator, --descriptor-hash fnv1a, default tagged table; translated in ~9 min with 10 shards of `rdna2spirv.py <library\disasm> --out <dir> --shard i/10 --no-asm --mesh-compute --pc-tail-ubo --descriptor-hash fnv1a --no-validate --wave64-graphics off`, then --merge; same run settings as gpu16/17; boot.ps1 produced its digest this time). RESULT: still regressed, so the HASH IS NOT THE CAUSE. Compute ms/run at end: lib_cs_01396 214-217, 01372 96, 01390 21, 01385 25 (new pack gpu16: 134/93/10/10; old pack: 27/30/0.5/0.6). Ring chronology: Lucia art -> black (~25290-26040) -> flat grey 56/58/63 (~26116-26191) -> black at frame 26326 (end, 2400 s); never reached the 3D take-control moment (old pack ~24,961, new ~27,750), so bis1 was simply slower. Indirect: recorded 1.40M emitted 1.27M (pending_pipeline 79k, robust_index 52k). Bindless table 8.4M slots again (fnv1a). Remaining suspects for the library-compute slowness: tagged layout (old library modules were plain) or the 62 translator changes since 11-24. Next arm: translate the ~40 hot modules (hot_gpu1_top40.txt) with --descriptor-table plain, overlay, shorter run; then old-translator versions.

2026-11-30 bisect arm B, run bis2 (1800 s; pack D:\Dev\work\shaders\spirv_bisectB = spirv_bisectA with 82 hot library modules (99.6% of gpu-profile dispatch time in bis1; list scratchpad\hotB2.txt) re-translated current translator + fnv1a + `--descriptor-table plain`; single modules translated one-per-process into per-module out dirs: `rdna2spirv.py <disasm>\lib_cs_NNNNN.s --out <dir> --no-asm --mesh-compute --pc-tail-ubo --descriptor-hash fnv1a --descriptor-table plain --no-validate --wave64-graphics off`, 82 in 13 s with xargs -P8; plain modules have NO descriptor_table meta in index.json; a dir source needs sibling fspx/ and ../index.json so single .s files are the way). RESULT: the TAGGED LAYOUT IS THE CAUSE OF THE COMPUTE SLOWDOWN: ms/run with plain: lib_cs_01396 2.6-39 (old pack 27), 01372 9-12, 01378 2.4-3, 01390 1.0, 01385 0.56 (vs 214/96/21/25 tagged in bis1). BUT the world is still not drawn: ring shows Lucia art -> black -> "NINE MONTHS AGO" card (~27511) -> grey -> white flash (27991-28351) -> flat grey 52.66 with the HUD prompt "Move around / Move the camera" (frames ~28651-28711, ~1700 s): HUD renders, 3D world flat grey, where the old pack shows dusk sky + stripes. Indirect: emitted 1.05M, pending_pipeline 7.7k, robust_index 39k. So a second, separate defect: something in the new translations breaks the world render (not the hash, not the layout). Next arm C: old pack + only the 82 hot modules (new translator, plain) -> if the world renders the culprit is in the other ~2.6k library modules/their tagged layout; if grey the culprit is among the 82 (then halve). Practical fix candidate for the slowdown + table growth: fmix32 hash with PLAIN layout.

2026-11-30 bisect arm C, run bis3 (1800 s; pack D:\Dev\work\shaders\spirv_bisectC = hard-linked spirv_fnv1a + ONLY the 82 hot library modules replaced by current-translator/fnv1a/plain ones). RESULT: the world DOES render like the old pack (ring frames ~30346-31066: bright striped sunlit frames with the 64-row stripes, white flash; frame 31066 at 1800 s), indirect emitted 1.01M pending_pipeline 3.2k. So the 82 hot modules are fine under the new translator + plain layout; the grey-world culprit is in the OTHER ~2,602 library modules (current translator and/or tagged layout) [bis2 had those new+tagged]. Next arm D: whole library new translator PLAIN (~10 min translate, fnv1a): renders => tagged layout breaks it (and slows it) => use plain everywhere (+fmix32); grey => a translator change in the non-hot modules, then halve.

2026-11-30 bisect arm D, run bis4 (1800 s; pack D:\Dev\work\shaders\spirv_bisectD = old-pack root files hard-linked from spirv_bisectC + library\ = ALL 2,684 modules translated with current translator + fnv1a + `--descriptor-table plain` (script scratchpad xlateD.sh, 10 shards, ~9 min); the pack's library has 0 tagged modules). RESULT: world NOT drawn: ring = Lucia art -> black -> pure white 225.9 with NO stripes (frames ~31741-32341; arm C's white flash showed the 64-row stripes) -> black at the end (frame ~32700). Compute fast (lib_cs_01396 1.8-6.4 ms/run), indirect emitted 1.06M but pending_pipeline 101k (COLD pipeline cache for the new plain SPIR-V: confound; bis2 was warm and also grey, so layout is not the cause). Reading: tagged layout = slowness only; the grey/black world comes from the translator changes in the ~2,600 non-hot library modules. All 2,671 of 2,683 modules differ byte-for-byte old vs new (12 identical), 769 distinct library modules run in the bis runs, 691 of them non-hot (list: scratchpad cand.txt). Typical diff (lib_cs_01230/01449): a new 64-bit buffer-offset range check (swizzled byte offset <= 0xFFFFFFFF ANDed into the access-valid mask, constant 4294967295) + extra OpLogicalAnd on masks; hot modules carry the same and render fine, so not proof. Translator commits since 11-24 touching rdna2spirv.py: ~62 (wave-mask/permute eager 11-24/25, addr-no-int64 #850, lds-bound-access #521, f16 cvt, one-lane fold, mesh-serial, lane-masks ...). Next: split the 691 candidates in halves (old library + hot82 new plain + half new plain), each ~30 min and warm cache for the plain new modules now; OR bisect translator commits.

2026-11-30 idea from a Reddit post the user found (unverified, about a private VIctory/D3D12 build on a stronger PC): "the gap to 30 fps in the city is the copy-back" - the runtime copies GPU-written game buffers back to title memory in case the CPU reads them; with copy-back off the game's 30 fps cap held. Their detector: remove those buffers' pages from the working set and poll twice a second which came back (a returned page = touched); 64 of 105 watched buffers were never touched after startup. Relevance to us: our Vulkan runtime has a similar per-submission shadow write-back (log "write-back 3-35 ms (1 call)" in the shadow walk parts line, plus "copies"). Park for the performance phase AFTER the world renders: first measure whether the title ever reads those pages, then skip write-back for never-read buffers. Treat the post as a hint, not as fact.

2026-11-30 module bisect after arm D (hybrid packs = old pack spirv_fnv1a + the 82 hot modules new/plain/fnv1a + a named subset of the 691 executed non-hot library modules, same subsets taken from spirv_bisectD; lists in tools/rx580/candidates/): bis5 = half A (345 lowest-numbered candidates) -> FAIL (black, then flat grey 43.8/46.7/52.66, no striped world; indirect emitted 1.05M, pending 5.5k). Static analysis of old vs new index.json meta and opcode histograms (scratchpad opdelta.py): index meta differs only in control_flow ('barrier rounds' -> 'structured', 5 candidates, 37 modules overall, with lds_bytes 2060 -> 2048) and capabilities (Int64 dropped, 12 candidates: the translator now lowers 64-bit address math to 32-bit pairs; `--int64-addresses` restores it); only lib_cs_01952 changes an opcode no hot module changes. bis6 = the 12 int64-capability modules -> PASS (world renders with stripes), so 64-bit address lowering is NOT the culprit. bis7 = 10 modules that behaved oddly in the GPU profile of the failing run (00934 01217 01887 01114 01009 00933 00863 01196 01838 01474) -> PASS. So the culprit is in the other 325 half-A modules (none of the barrier-structured 5 are in half A). 147 of those 325 share a float-math change (FMul/FNegate/Decorate deltas: NoContraction markers, denormal/f16 constants) that only 17 of the 104 known-good modules have -> next run bis8 = pack spirv_bisectL = old + hot82 + those 147 (tools/rx580/candidates/A_prime_float_changes_147.txt). Caveat: ring captures only show the last ~120 frames and game load time varies 800-1490 s while the input script presses A every 120 s until 1230 s, so a cutscene skip could in theory mimic a fail; failures so far correlate with the module set, not with timing. Housekeeping: deleting a hard-linked 16 GB pack tree (45k files) takes 10+ minutes on the D: HDD and slows a concurrent run, so delete between runs.

## 2026-12-01 update: method correction, old translator reproduced, differential execution

- Method correction: only runs that reach the "Move around / Move the camera" prompt count. The input script presses A
  every 120 s and skips the first 3D cutscene, and load time varies from about 790 s to never, so earlier "pass" runs
  (bis8-bis15) only showed the cutscene drawing. The "culprit narrowed" claims built on them are withdrawn.
- Old translator reproduced byte for byte: commit 559731325 with `--descriptor-hash fnv1a` and no descriptor-table option.
  A worktree of it can re-translate any module with the old behaviour.
- Valid results so far: half A of the executed non-hot modules fails (bis5), the 87-module subset fails twice (bis16,
  bis18), `lib_cs_01213`+`01216` pass (bis14). bis17 and bis19 never reached the prompt: inconclusive.
- Differential execution tool added (docs/rx580/DIFF_EXEC.md). Runs diff1/diff2 compared old and new library modules on
  the game's own memory inside one run. diff2 reproduced the failing scene (white flash, then flat grey) and ran 1,025
  jobs inside it.
- bis20 (old pack + 82 hot new + six diff1 suspects new): reached the prompt with a coloured striped world: those six
  (01050, 01428, 01449, 01455, 01041, 01535) are not sufficient to break the world.
- bis21 (nine diff2 suspects new: 00031, 02108, 01009, 01840, 00932, 01126, 02113, 02114, 01460): running when this was
  written.
- Caveat on the tool: in some jobs the old module changes nothing on its first run and something on its second, so the
  snapshots do not fully reproduce what the module sees (descriptor heaps are left out). Its list is a lead, not proof.

## 2026-12-01 to 12-02: commit bisect finds the cause (bis21 to bis25)

Method: translator states were enumerated offline (tools/rx580/commit_prefilter.sh): on the old-to-HEAD line the translator
has four output states (old, B from the 11-25 merge of upstream's 455 commits, C from the 11-27 merge, HEAD from the 11-29
merge). Each in-game test put the 87-module failing subset (candidates/v2_S_first.txt) at one state into the old pack
(hot 82 new), everything else old, same input script and length.

| run | the 87 modules translated by | at the take-control prompt |
| --- | --- | --- |
| bis21 | HEAD, nine other diff-run suspects only | 3D scenes draw (prompt not confirmed) |
| bis22 | state C (merge c6ae47b56) | world missing (flat grey 52.66): valid fail |
| bis23 | state B (merge d17a64036) | world missing: valid fail |
| bis24 | M1 = upstream PR #808 merged (fe1553456) | failing signature, prompt not in the ring: inconclusive |
| bis25 | today's translator with the one call `cfg_structure.unwrap_known_pc_guards(tree, out_pcs)` removed from `capped_tree` | **world drawn (striped, lit) with the prompt: valid pass** |

Offline check: the old-output base (384abe5b0) plus only commit 0681b9d28 reproduces M1's bytes for all 87 modules; the
other three commits of PR #808 change nothing in them (tools/rx580/translate_patched_state.sh).

Conclusion: `unwrap_known_pc_guards` (upstream commit 0681b9d28, 2026-11-25, "unwrap tautological %pc guards in structured
CFGs", added to stop an AMD LLPC crash in the MeshEXT pipeline of `ms_wave_info_s3`) is what breaks the world for the
translated library modules. Not yet known: whether the unwrap is wrong for some control flows or exposes a runtime
limit, which of the 87 modules matter, and whether the rest of the library needs it removed.

The offline oracle suite (19 tools, 150 programs, seed 7) passed identically at 559731325 and at HEAD, so the change is in
control-flow structure the fuzzers do not generate.

DiffExec was repaired meanwhile (docs/rx580/DIFF_EXEC.md); it has not yet been run on this known pair.

### Study of the unwrap (2026-12-02, offline)
- What it changes: in the 87 failing-subset modules, translating with and without `unwrap_known_pc_guards` differs only by
  removed `if (%pc == g) { ... }` wrappers: 4,579 of them (about 50 per module), each one OpLoad, OpIEqual,
  OpSelectionMerge, OpBranchConditional, OpBranch and two OpLabels. Metadata (control_flow, lds_bytes, capabilities,
  subgroup size) is identical.
- Fuzzer search for a counterexample: tools/cf_diff.py (control-flow/EXEC differential fuzzer against a reference model),
  1,200 programs, wave 32 and 64, two seeds, with the unwrap on and with the call removed: 4,800 passes each, 0 mismatches.
  So the unwrap is not wrong in the control-flow shapes the fuzzer generates. What it does not generate: workgroup barriers,
  LDS, wave operations and exec-dependent memory access, which is where the unwrap's purpose (barrier placement) and a
  Polaris compiler difference would show.
- Open: which of the 87 modules matter. DiffExec (repaired) on this known pair (main pack with the unwrap, diff pack
  without it) would name them in one run.

## 2026-12-02: DiffExec on the unwrap pair, and the culling-module test

- unwrap4: DiffExec with the current translator's pack as the main pack (unwrap on) and the 87 failing-subset modules
  translated without the unwrap as the other pack, armed as the world load began (unwrap1 to unwrap3 never got jobs:
  slow loads; twins are no longer built before jobs may start). 218 jobs over 37 of the 87 programs; six always matched.
  Largest mismatches are dwords the unwrap-on module writes and the unwrap-off one does not: tree instance culling
  (lib_cs_01411, 34,291), slod instance culling (01422, 22,429), slice copy (01007, 6,051), ambient light map (00874,
  5,936), prop instance culling (01405, 3,334); smaller: 01406, 01050, 01854, 01057. Leads only.
- bis26: stopped by the memory guard at 689 s (C: nearly full after the page file moved to C: only). No result.
- bis26b: the 87 modules with the unwrap on, except those nine with it off (candidates/unwrap4_mismatch_9.txt). VALID
  FAIL: reached the take-control prompt and went on into the prison scene's objectives, the world stayed flat grey. So
  removing the unwrap from those nine alone is not enough; at least one of the other 78 modules is also needed (50 of the
  87 never produced a comparison). It does not clear the nine.

## 2026-12-02: whole packs without the unwrap

- A new switch, `rdna2spirv.py --no-unwrap-pc-guards`, reproduces the bis25 modules byte for byte (87 of 87).
- Found: the 11-29 default pack had no `mesh_vs` files for its 9,282 mesh-as-compute shaders (make_game.py does not run
  tools/mesh_compute_vs.py), so it could not draw mesh geometry whatever else was wrong. tools/rx580/translate_full_pack.sh
  builds a complete pack including them.
- Pack A (spirv_nounwrap_fmix): every stage translated fresh, fnv1a_fmix32 + plain, the unwrap off in the library pass
  only. Checked against the old working pack (counts, a mesh_vs for every mesh shader, one hash and layout, sample
  library modules).
  - bis27, cold pipeline cache: reached the take-control prompt, world black. 927,737 of 6.1M indirect draws skipped
    for pipelines not yet compiled. Not conclusive on its own.
  - bis28, warm cache: reached the prompt, world black again. 196,559 of 2.4M skipped for pending pipelines, and that
    count kept rising to the end of both runs (in earlier packs it stops rising early), so some of pack A's pipelines are
    not ready in time. VALID FAIL. About 8% missing draws does not by itself explain a fully black world.
- Pack B (spirv_nounwrap_B): bis4's makeup (old-pack graphics, fnv1a) with only the unwrap changed: the whole library
  translated fresh with --no-unwrap-pc-guards, plain table. Its 87 failing-subset modules equal the bis25 ones; the rest
  of the pack equals bis4's.
  - bis29: VALID PASS. Prompt on black, then within a few hundred frames the world draws (lit, striped scene), as with
    the old pack. So the unwrap opt-out works across the whole library. First time the current translator's library draws
    this title's world.

So pack A's failure lies in what A changes beyond B: the fnv1a_fmix32 hash, or the freshly translated graphics stages
(all plain table), possibly with its pipelines that were never ready in time. Not yet separated.

- Pack C (spirv_nounwrap_C), to separate them: every stage translated fresh as in A, but with the old fnv1a hash; the
  unwrap off in the library pass, on in the graphics stages. Checked: library byte-identical to B (2684 of 2684), every
  other entry equal to A apart from the hash.
  - Pipelines before the run: `--precompile-pipelines` builds compute only (21 built, 616 already journaled, 0 failed,
    244 left out by LEONIDA_SKIP_COMPUTE). For graphics the in-game warm-up budget was raised
    (LEONIDA_PIPELINE_PREWARM_BUDGET_MS=3600000): 884 of 884 selected, against 543 (341 over budget) in bis27-29.
  - bis30: NOT VALID, says nothing about pack C. The title stopped on a breakpoint (int3) of its own,
    233 s in, long before the prompt (no indirect draws yet). The failed check is a bounded append: a 98,304-byte
    buffer, 96,768 used, 1,728 more asked for. The buffer held 56 copies of one 1,728-byte parameter block, identical
    except a fade value stepping by 0.0042 (0.720 to 0.951) and its complement, so whatever drains it had not done so
    for 56 appends. Why is not known. No earlier run since 11-24 faulted at this address (Windows event log). Compared
    with bis29: another pack, and the larger warm-up, with about 32 frames/s against 46 until some 205 s in, a dip
    to 9 to 22, then 48 from about 218 s; the crash came about 15 s after that recovery, at a submission count bis27-29
    passed. Neither is shown to be the cause. A Windows dialog stayed up while the runtime presented black frames until
    the process was ended by hand.
    Dumps and the buffer are kept with the run data.
  - bis31: the same command again. Passed the point where bis30 stopped (no crash in the whole run; about 49 frames/s
    early, so the warm-up was served from cache). Reached the prompt at about frame 28156 and stayed black to the end,
    frame 28621; in bis29 the world drew about 180 frames after its prompt first showed. Valid by the prompt rule:
    black. Not clean: pipelines beyond the warm-up were still being built all through the run (368 slow builds past
    the offline cache, against 1 in bis29), and the indirect draws skipped for pending pipelines were still rising at
    the end (210,084 of 2.38M, against 117,011 of 4.45M and level in bis29). Also seen, not yet checked: the "Nine
    months ago" card of bis29 is in none of bis31's captures, and the prompt's box is lighter.
  - bis32: pack C a third time, with bis31's builds in the cache. VALID PASS. "Nine months ago" card, prompt at
    about frame 24406, world from frame 24556, drawn in every capture to the end (frame 25786, 2640 s), with the same
    stripes. No crash. 162 slow builds past the offline cache (bis31: 368); 196,832 of 4.52M indirect draws skipped for
    pending pipelines.
  - Correction to the bis31 entry: bis29's skipped count was not level in the sense meant there. It stood at 370 until
    the 3D scene began and then rose to 117,011, level only over its last two log lines. A rising count alone does not
    spoil a run.
  - So the freshly translated graphics stages work with the fnv1a hash. bis31's black screen was the same pack with
    fewer pipelines ready (its card is also missing); that readiness caused it is the likely reading, not a proven one.
    Pack A's black runs (bis27, bis28) may have had the same trouble and no longer count against fnv1a_fmix32; A needs
    running again with its pipelines cached.
  - With freshly translated graphics the prompt's backing box is a little lighter (bis28, bis31, bis32) than with the
    old ones (bis29). Not examined.
  - Memory in bis32: peak commit 36.2 GB, page file 25.2 GB, lowest free space on C: 14.4 GB (bis31: 41.5, 28.8,
    11.2).

- Pack A with synchronous builds (bis32's settings except `LEONIDA_ASYNC_PIPELINES=0` and the pack). Precompile before
  it: 637 considered, 120 built, 516 journaled, 1 being built by another process, 0 failed, 244 skip-listed, 142 s.
  - bis33: 2640 s, no crash, no failed build. INCONCLUSIVE: the take-control prompt is in none of its captures.
    Loading ran at about 36 frames/s. At the first 3D scene, about t=810 to 840 s, the game began waiting on builds:
    nothing was submitted from t=840 to t=2024 s, then 0.5 to 1.8 frames/s with further waits (124 s from t=2282).
    207 slow and 18 other builds past the offline cache, saved (heavy cache about 459 to 503 MB).
  - Indirect draws: 567,371 recorded, 524,288 emitted, 38,351 skipped, all robust_index; none for pending pipelines.
  - Pictures: loading art to frame 25426, then a 3D scene (blue-white stripes, light beams) to about 25696, a white
    flash, and the striped orange scene from 25786 to the end (25891), by eye the world of bis25, bis29 and bis32. No
    "Nine months ago" card. Pack A's bis28 and pack C's bis32 showed flat dark blue and grey where these two scenes
    appear to belong (matched by order and length, not proven). In bis25 the prompt appeared over the orange scene 150
    frames after it began; bis33 ended 105 frames into it.
  - So no pass for fnv1a_fmix32 yet, and no sign of the black world either. The same command again should reach the
    prompt with these builds cached (expected, not tested).
  - Memory: peak commit about 34 GB, page file 24.2 GB, lowest free space on C: 15.1 GB.

- Offline (2026-12-03, no game run): wave32 compute on the 64-wide RX 580. A translated wave32 compute shader of more
  than 32 threads treated the whole 64-lane subgroup as its wave in votes, ballots, first-lane reads and shuffles
  (pixel shaders already kept to their 32-lane half). A hand-written program, run with vk_compute_test in each of the 17
  group shapes the affected pack C programs use, gave wrong words in all 17; translated with the new
  `--wave32-split-compute` it matched the model in all 17. This also shows lane = local index mod 64 on this driver for
  those shapes. Pack C holds 215 such programs (101 game, 101 library, 7 FSPX, 6 BVH; one is on the skip list). Whether
  this causes the stripes or the overexposure is not known: no run with the new pack yet.
- Pack D (spirv_w32split_D): pack C hard-linked, with those 215 programs retranslated. Retranslated without the flag
  they equal pack C's byte for byte (215 of 215); with it 213 differ. All 213 pass spirv-val and compile on this driver
  (vk_pipeline_check on a copy with `float_controls` removed from its index, which the runtime does not read). Five of
  lib_cs_03272 to 03281 take 70 to 230 s to compile; the old ones took 48 to 174 s. Semantic suite: 530 files, 6529
  tests, one file failing (test_interp_computed_ij_fallback, 2 tests), which fails the same way without the change.

- Pack D in the game (2026-12-03): bis32's settings with only the pack changed (so `LEONIDA_ASYNC_PIPELINES=1`, not the
  synchronous setting of the comparison rule: pack C has no valid synchronous run). Precompile before it: 637
  considered, 25 built (the changed programs among those pack C's runs use), 612 journaled, 0 failed, 244 skip-listed.
  - bis34: ran 2644 s, no crash, no failed build. VALID PASS. "Nine months ago" card, then a sea horizon under a blue
    sky, a white flash and a sunrise, prompt over the sunrise from frame 24391, world drawn to the end (frame 24496).
  - THE STRIPES ARE GONE. Row brightness minus its 65-row mean: RMS 47 with a period of 61 to 62 rows in bis32, 1.3
    with no such period in bis34's sunrise. The coloured dot flashes of bis32 are in none of the frames looked at. One
    run. Where bis32 showed flat dark blue and grey before the prompt, bis34 draws the sea scenes.
  - Not judged: the sunrise is very bright and its lower half has no visible detail (no reference compared); the
    prompt's text is hard to read on it and its box shows no dark fill.
  - A slow stretch, cause not known: from about t=1200 to t=2400 s, about 0.05 frames/s. GPU direct queue 1 to 11% busy;
    the submit thread spent about 700 ms a submission in replay (3 to 4 ms afterwards), with about 900,000 page faults/s
    (bis32: 33,000) and private memory up from 18 to 23 GB. No long pipeline build is reported in it. It ended by
    itself. bis32 had no such stretch.
  - Speed after it: about 1.05 frames/s against bis32's 1.4; GPU direct about 600 ms a frame against 360, most of the
    difference in lib_cs_01891, 01912 and 01914, which pack D did not change. The two runs are not at the same moment of
    the shot.
  - Indirect draws: 1,096,213 recorded, 1,048,576 emitted, 42,494 skipped (robust_index 33,426, pending_pipeline 9,068).
    174 slow and 21 other builds past the offline cache. 14 access violations inside the runtime, 12 of them at t=445 s,
    none fatal (bis32: 3).
  - Memory: peak commit 43.8 GB, page file 29.9 GB, lowest free space on C: 9.0 GB (bis32: 36.2, 25.2, 14.4). The
    guard stops a run at 3 GB free.

- Pack D repeated (2026-12-03):
  - bis35: bis34's launcher, settings and pack. Ran 2645 s, no failed build. VALID PASS: prompt over the sunrise, world
    drawn to the end.
  - The stripes stayed gone. Same row measure over 100 sunrise frames: 2.5 (bis32 48 over 82 striped frames). No thin
    horizontal dashes: the only such pixels are in the 7 frames that show the prompt's own text and box.
  - bis34's slow stretch did not come back: 3 five-second windows under 0.2 frames/s after t=900 (bis32 3, bis34 217),
    page faults near zero in the 3D scene. Its cause is still not known.
  - Speed lower than pack C's, now twice: about 1.16 frames/s over t=2400 to 2640 against bis32's 1.40, both runs ending
    on the same sunrise. GPU direct about 585 ms a frame against 370. Median ms a run: lib_cs_01891 97.6 (bis32 12.7),
    01912 66.7 (27.3), 01914 83.1 (54.1). Pack D's files for these three equal pack C's; why they take longer is not
    known.
  - Indirect draws: 5,114,201 recorded, 4,978,261 emitted, 131,072 skipped (robust_index 130,931, pending_pipeline 141).
    2 exceptions in the startup trace (bis34: 14, bis32: 3).
  - Memory: peak commit 43.3 GB, page file 29.5 GB, lowest free space on C: 8.6 GB.
  - Still not judged: the sunrise is very bright, its lower half has no visible detail, and the prompt's text is hard to
    read on it.
  - Corrections to bis35 and to what a "pass" shows:
    - Not an identical-input repeat: the log holds 25 A presses beyond the script (t=225 to 245 s and 875 to 882 s).
      With LEONIDA_KEYBOARD_PAD=always this build takes Enter or 1 typed in any window as A.
    - No camera input reached the game. The pad of a build without SDL3 reads no mouse and no WASD (arrows are the left
      stick; the right stick comes only from an XInput controller or the script's rsup/rsdown), and no XInput
      controller was logged. In the captures the horizon moves as in bis34 and then holds still to within 2 rows.
    - The world has not been shown to draw. At the same take-control prompt, bis26b (a flat grey run) went on to
      "Approach a cellmate" and "Go with the prison guard", so the playable section is in a prison. bis34 and bis35 show
      a sunrise with no character and no walls. Inferred: what passes here is sky and atmosphere only, and the earlier
      "VALID PASS" verdicts show no more than that.

- Offline trace of the missing scene (2026-12-03, no game run; bis35's log from t=1500 to 1800 on):
  - Per frame at the take-control scene: about 3,400 mesh-as-compute dispatches (4.7 us each), 7,100 draws, 3,500 mesh
    records through the clamp pass. No mesh draw is skipped. Nothing records how many records are empty or how many
    triangles reach the rasteriser.
  - vulkan_replay.h skips every indirect INDEXED draw when maintenance5 is missing (this card): about 86 ExecuteIndirect
    calls a frame, 2.2% of indirect graphics calls. How many draws each call holds is not recorded.
  - The culling programs (CS_*BatchCull*, CS_BatchCull*Meshlets: lib_cs_01405 to 01462) run, are wave64 with 64 or 128
    threads, and are the same files in packs C and D, so the wave32 split does not touch them. Their output is not
    recorded.
  - LEONIDA_SKIP_COMPUTE lists 721 programs; 206 of them are dispatched and dropped, 196 of those CS_RaytracingResolve,
    most of the rest ray-traced shading (CS_Primary_Shade, CS_IrradianceCache_Shade*). Not shown to hide geometry.

- Geometry counters (2026-12-03, bis36; local diagnostic build with LEONIDA_GEOMETRY_CENSUS=60, otherwise bis35's
  launcher and pack D):
  - Ran 2645 s with no fault in the digest, reached the take-control prompt over the same sunrise, no character or walls.
    Scripted input only. About 0.8 frames/s with the counters on; not a speed reference. Peak commit 37.4 GB, page file
    26.5 GB, lowest free space on C: 11.8 GB.
  - Per frame at the prompt (22 reports, 1,063 frames; steady from report to report):

    | pass (size, colour targets) | indirect records | empty | triangles into / out of the clipper |
    |---|---|---|---|
    | shadow atlas 1280x5120, 0 | 1,613 | 1,505 (93%) | 958,500 / 78 |
    | 1280x720, 6 | 1,157 | 1,124 (97%) | 80,400 / 376 (about 22,000 pixels) |
    | 1280x720, 0 | 495 | 494 | 1,842 / 1,842 |
    | 1280x720, 2 | 180 | 180 | 3,036 / 0 |
    | 1280x720, 3 | 165 | 163 | 37,500 / 5,200 |
    | 1280x720, 1 | 15 | 13 | 591,600 / 28,500 (mostly direct draws) |
    | 768x768, 0 (depth) | 41 | 41 | 49,500 / 0 (direct draws) |
    | 256x256, 0 (depth) | 11 | 11 | 6,900 / 0 (direct draws) |

    Fullscreen passes put out as many triangles as went in.
  - Meshlet culling programs do get work at the prompt: CS_BatchCullMeshlets 436 groups a frame, the PreSkinned one
    2,843, the paraboloid-shadow pair 514 and 4,745. The _Prev and BatchCS variants had work in the first scene reports;
    later reports cut them off (40 compute rows a report), so whether they still run is not shown.
  - The records that are not empty carry little to the screen: in the six-target pass about 33 records and 626 groups a
    frame put out about 376 triangles. A mesh-as-compute draw covers the maximum primitives of every group, so this
    ratio mixes unused slots with lost triangles, and a mesh shader that emits nothing would look the same. The direct
    draws into the 768x768 and 256x256 depth targets have no such padding and put out none.
  - Dropped indexed draws (no maintenance5): 85 calls a frame, 78 empty; the other 7 ask for about 229,000
    indices x instances a frame, at most 168 indices a record. They carry some geometry; the pass is not recorded.
  - Dropped indirect dispatches at the prompt: only CS_RaytracingResolve programs on the skip list.
  - Not known: what share of empty records is normal for this title; which graphics programs the rows belong to
    (graphics pipelines have no names in the counters). This does not show that occlusion culling is the cause.
  - Test suite, with and without the counters: d3d12_draw and the three non-indexed stateful indirect pixel tests fail
    on this card. Cause found the same day: the test shaders declare 144 bytes of push constants, this card allows 128,
    and the runtime then moves the heap base into a uniform block at set 1, which those shaders do not declare. The
    vertex colour arrives; the tint read through the missing heap base is zero. With the test shaders rewritten to the
    128-byte layout (not committed) all six draw test modes pass. Every module in pack D declares 128 bytes, so the game
    does not take this fault. The fixtures still need that variant for such devices.

- Occlusion passes skipped (2026-12-03, bis37; same exe, pack D and settings as bis36, plus 29 modules added to
  LEONIDA_SKIP_COMPUTE: lib_cs_01123 to 01148, the depth pyramid and CPU occluder image programs, and 01452, 01456,
  01464, the previous-frame culling programs; the grouping is bymsec/victory-rx580's):
  - Ran the full 2640 s with no fault in the digest and reached the take-control prompt over the same sunrise, no
    character or walls. The log shows 01123, 01126, 01133, 01144, 01452 and 01456 asked for and dropped. Peak commit
    37.1 GB, page file 26.5 GB, lowest free space on C: 11.9 GB.
  - Input was not identical: 41 presses logged against 35 scripted (bis36: 36), with extra A presses at 203 to 205 s,
    long before the scene (inferred: Enter or 1 typed on the PC).
  - Per frame at the prompt, bis36 then bis37 (bis37: 21 reports, 1,009 frames):

    | pass (size, colour targets) | indirect records empty | mesh groups | triangles into / out of the clipper |
    |---|---|---|---|
    | 1280x720, 6 | 97.1% / 96.9% | 626 / 718 | 80,400 / 376, then 92,100 / 377 (pixels about 21,900 / 22,800) |
    | shadow atlas 1280x5120, 0 | 93.3% / 93.1% | 6,327 / 6,324 | 958,500 / 78, then 960,300 / 81 |
    | 1280x720, 3 | 98.8% / 89.7% | 284 / 1,543 | 37,500 / 5,200, then 198,900 / 8,700 (pixels 7,200 / 10,400) |
    | 768x768 and 256x256 depth | 100% / 100% | 0 / 0 | direct draws still put out no triangle |

  - The three-target pass is the one clear change, steady from report to report: about 17 records a frame are not empty
    instead of 2, and five times the triangles reach the clipper. Inferred: the skip does let more through culling. The
    triangles leaving the clipper rose far less, and the picture did not change.
  - Meshlet culling dispatch sizes are much as before (CS_BatchCullMeshlets 436 groups a frame in both; PreSkinned
    2,843 / 2,609; paraboloid pair 514 and 4,745 / 512 and 4,262). Dropped indexed draws are unchanged.
  - Reading: occlusion culling is not what keeps the world off the screen, as far as this one run can show. Limits: a
    skipped program leaves its outputs unwritten, nothing clears them. The pyramid programs reduce with a minimum
    (inferred: reversed depth, where a pyramid of zeros hides nothing); that the unwritten pyramid stays zero is not
    confirmed. Skipping a previous-frame pass removes its output; it does not make everything pass.

- Why the direct depth draws put out no triangle (2026-12-03, bis38 and bis39; pack D, runs ended by hand once the
  data was in; local diagnostics only, not committed):
  - The only direct draw pipeline into a depth-only 768x768 target is the hair-strand local shadow
    (VS_HairStrandGeometry with PS_SmhLocalShadow, triangle strips).
  - bis39 put a copy of that vertex shader in pack D that also writes each vertex's results to unused arena space
    (env LEONIDA_ARENA_NULL_MB=4, LEONIDA_DEPTH_PROBE=1, LEONIDA_DEPTH_PROBE_RECORDS=1). Original module restored
    after the run (hard link to pack C again, bytes compared).
  - In the records sampled (1024 latest vertices at a time) every position is (-4,-4,0,1), the shader's own discard
    value. The transform it loads is not zero and looks like a view-projection. The strand direction it computes has
    length zero and the point words it reads are zero.
  - Read directly from GPU memory while the run was up (read-only, not synchronised with the draws): in the strand
    buffer range holding the points these draws index, 2 to 3% of 382,773 points had a position, about 4 to 5% only the
    fourth word, the rest were all zero. Sampled strand starts for the drawn hair assets were zero. The regions of the
    other layout (a second offset in the parameter block) did hold data in 42 of 43 cases.
  - Those point regions are the output of the CS_InterpolateStrands programs, which do dispatch; no hair or strand
    program is on the skip list.
  - Not established: why the points come out empty (the interpolation program's inputs, its level-of-detail masks or its
    translation), and whether any of the emptiness is intended.
  - Reading: this explains empty hair shadows, and corrects the bis36/bis37 hint of a general vertex or transform fault:
    the transform arrives. It does not explain the missing world. The larger lead is unchanged: in the shadow atlas
    mesh passes about 958,000 triangles enter the clipper a frame and about 80 leave it; what positions the mesh
    programs put out there has not been looked at.

- What the mesh programs put out (2026-12-03, bis40; pack D, bis32 settings plus the geometry census; local diagnostics
  only, not committed). Ran 1,961 s, ended by hand. First long run after the RAM was doubled to 32 GB (two CPU cache
  error crashes earlier that day; none logged during this run). Page file 16.9 GB throughout, lowest C: free 15.9 GB,
  lowest free RAM 8.7 GB, peak commit 35.5 GB.
  - A probe copied aside, for one frame every 140 s or so, the output slots of each mesh pass (first 8 thread groups)
    and the record that sized it. Nine frames saved; about 900 to 1,200 passes a frame did not fit in the later ones.
  - In the six saves of the sunrise view (sky, horizon, no world): about 96% of the sampled passes ran no thread group.
    In the slots of those that ran, 829 to 946 triangles a frame repeat a corner and 10 could be visible.
  - Those 10: two from a TransformD program and eight from two skinned character shadow programs. The two TransformD
    triangles land on pixels x 1117-1125, y 31-39 of 1904x1041, exactly on the one object visible in that sky (a small
    shifting blob, also noticed by the user watching live). So mesh output, rasterisation and shading work for geometry
    whose data arrives.
  - The run reached the take-control prompt over this view: it is on screen in the kept frames 14326 to 14431, which
    take in the second of those six saves (14367).
  - An earlier frame had 296 visible triangles in four slots of one TransformD program (about 128 vertices and 74
    triangles a group, distinct indices).
  - The unusable triangles have a fixed shape: as many vertices as triangles, triangle k = (k,k,k). In the one cascade
    shadow program read, each instance's vertex and triangle counts are fields of a meshlet record plus one, so a record
    that reads zero produces exactly this. Inferred, not proven: for most draws that run, the meshlet records read as
    zero, or the index that picks them points to the wrong place. This probe did not save any input.
  - Not established: why so many passes are sized to zero groups (some may be unused records by design).
  - After the run the probe gained an input capture (user data, the two descriptor tables, the buffers they name, the
    visible list). Built and tried on made-up data only; not yet run in the game.

- THE WORLD DRAWS (2026-12-03, bis41; pack D, bis40 settings plus the memory budgets below; local run). Ran 28 min,
  ended when the game window was closed. No hardware error logged during it. Page file 16.9 GB throughout, lowest C:
  free 16.5 GB, lowest free RAM 5.3 GB, peak commit 37.6 GB.
  - Settings that were new: LEONIDA_TITLE_WINDOWS_MB=512, LEONIDA_GEOMETRY_MB=3072, LEONIDA_GEOMETRY_HOST=1 (system
    memory, write-back; this card has no Resizable BAR), LEONIDA_ARENA_MB=3072 (the device caps it at 2048). No earlier
    run had set the window or geometry budget; every checked log had run out of the 64 MiB window default, and with
    geometry copies off a console-heap V# into title memory that nothing else mapped read zero records.
  - Picture: from frame 8506, buildings, ground, fence, a bus and people draw, where bis40's view at its prompt
    (frames about 13,900 to 14,400) was an empty sky. (Frame numbers are not comparable between runs: they depend on
    how fast the loading screens ran. bis40's capture ring had wrapped, so its ring_000 is not frame 8506.) The
    take-control prompt is on screen by frame 8581 and the view turns by frame 8656. Faults seen: flat screen-aligned
    square blocks, missing walls and roof indoors, people seated on nothing, missing clothing.
  - Mesh probe: 29,847 visible triangles in the sampled groups of frame 8304 and 140,218 in frame 8364 (bis40's sunrise
    frames: 10 to 865). Not the same frames or moments, so not a like-for-like count.
  - Budgets: the geometry cap filled at about 15 min (236k copies, 3.2 GB over about 1.8 GB of watched pages; about 40k
    further ranges refused; nothing evicted). The arena filled too and fell back to separate buffers. The probe's new
    input capture mostly failed: the table pointers lay above the arena and outside the geometry copies.
  - Dropped indexed indirect draws in the census: wind-swayed foliage, distant window emissives, particles and a
    screen tile grid. The tile grid may be what leaves the square blocks (not tested).
  - Speed: about 15 to 22 fps early, 0.2 to 0.7 fps once the world was loading, about 0.4 at the end. The submitting
    thread was busy over 90% of the wall time; the GPU waited on it. Per submission: descriptor heaps 35 to 55 ms,
    shadow and window refresh 20 to 30 ms, geometry refresh about 8 ms, replay 6 to 16 ms.
  - Part of the heap time: geometry_va asked VirtualQuery about the title page of each V# not already aliased.
    VirtualQuery's cost grows with the run of like pages after the address (a test on mapped sections: about 7 us per
    MiB); in the running game, over 89 addresses, median 9 us, mean 139 to 159 us, worst 6 ms.
    QueryVirtualMemoryInformation (region information) took a flat 3.3 to 3.7 us and agreed on mapped or not in all 89.
    vsharp-resolve cost about 27 us a call here against 7 us in bis40.
- After bis41 (built, not yet run in the game): geometry_va answers from an existing copy or a standing refusal before
  asking about the page, and otherwise uses the region-information query. A fix for the dropped indexed indirect draws
  without maintenance5 (index count bounded in the clamp pass) is in the build, off unless LEONIDA_INDEXED_INDIRECT=1.
  On the card: geometry_views (86 checks), title_memory_map, indirect_clamp, indirect_clamp_safety,
  indirect_topology_and_stats, d3d12_indirect_zero and d3d12_unmapped_vsharp (also with geometry copies) pass.
- bis42 (2026-12-03): GPU hang, then the PC reset. bis41 settings with the speed fix, LEONIDA_INDEXED_INDIRECT=1,
  4096 MiB of geometry copies, and the mesh probe and unbacked-V# listing off. About 7 min in (15,000 submissions,
  11 to 15 fps just before) the direct queue stopped making progress; Windows reported a graphics driver reset
  (LiveKernelEvent 141) about 75 s later (TdrDelay is 60 s on this machine) and vkQueueSubmit returned device lost.
  About half a minute after that the machine reset with a fatal processor error (WHEA 18, cache hierarchy, bank 5; the
  same code as the two on 12-03 afternoon, one of which was during a build, and one on 11-26). Geometry at the last
  report: 62.6k copies, 3.8 GB, none refused. Not established: which submission's work hung the card. The indexed
  draws are the only new GPU work in this run, which makes them the first suspect; they stay off until shown safe.
  The speed fix was not judged. No frame was captured.
- bis43 (2026-12-03): GPU hung again with indexed draws off, then the PC reset. bis42 settings without
  LEONIDA_INDEXED_INDIRECT. Passed bis42's hang point, 11 to 15 fps on the loading screens (the speed fix:
  vsharp-resolve about 7 ms a submission against 23 in bis41), then a dark 3D scene at about 0.4 to 0.75 fps. The 4096
  MiB geometry cap filled (about 127k refusals). Submissions stopped about 19 min in; Windows logged six display driver
  hang-and-recover events over the next 9 min (LiveKernelEvent 141), then an unclean restart with no processor error
  recorded. The runtime never reported device lost, so the watcher that ends it on VK_ERROR_DEVICE_LOST did not act.
  So indexed draws are not needed for the hang. Both hung runs had the new build and 4096 MiB of geometry copies; bis41
  (old build, 3072 MiB) ran 28 min without one. Which of these, or the machine, is at fault is not established.

## 2026-12-04: view limit, shared and paged geometry copies (bis44 to bis56)

From the local notes of the sessions that ran them. All on pack D (wave32-split compute), 30 minutes unless said.
Frame rates and times are from 1200 to 1800 s unless said; scenes start at different times, so small differences mean
little. "Per-frame refresh" is `LEONIDA_REFRESH_PER_FRAME=1` (copied title memory refreshed once a frame).

| Run | Change from the run before it | fps | Picture and outcome |
|---|---|---|---|
| bis44 | bis41's 3 GiB geometry budget on the newer build | 0.62 | walls and buildings missing: very large junk requests filled the budget (inferred) |
| bis45 | plus per-frame refresh | 0.87 | walls missing |
| bis47 | conservative raster fallback | - | access violation in game code at 519 s; cause unknown; did not recur in bis48 |
| bis48 | `LEONIDA_GEOMETRY_VIEW_MB=256`, per-frame refresh off | 0.47 | walls back, watchtower whole; budget full after about 16 min |
| bis49 | plus per-frame refresh | 0.66 | budget full by 10 min, walls missing |
| bis50 | plus `LEONIDA_GEOMETRY_SHARE=1` | 0.58 | walls; watchtower only its top. 53% of copied bytes were already held by another copy; sharing saved about 4% |
| bis51 | plus `LEONIDA_GEOMETRY_PAGES=2` | 0.76 | refused copies 2,733 to 10; watchtower only its top |
| bis52 | per-frame refresh off | 0.53 | watchtower whole; 6,073 refused copies late in the run |
| bis53 | plus `LEONIDA_GEOMETRY_PAGES_SHIFT=1` | 0.56 | unaligned own copies and refused copies to 0; no frames saved |
| bis54 | same, frames saved | 0.56 | watchtower whole; people in the yard have no heads |
| bis55 | plus `LEONIDA_GEOMETRY_PAGES_CHECK=1` | - | stopped within a minute (launch mistake) |
| bis56 | same as bis55, 20 minutes (12-05) | - | heads present; watchtower loses roof and shaft; the check ran 236 times and found nothing (it cannot see pages rewritten between two checks) |

No hardware error or display driver reset in bis44 to bis56. Offline, on the card: the RX 580 rounds unaligned dword
loads and stores down, which is why unaligned views need the shifted page stores.

## 2026-12-05: mesh scratch in card memory (bis57)

- The GPU address arena is system memory on this card (host-visible, no Resizable BAR), and with it the scratch mesh
  shaders run as compute write. A standalone probe measured shader loads there at 20x (scattered) to 104x (in order)
  slower than card memory above cache size. `LEONIDA_MESH_SCRATCH_LOCAL=1` (new, off by default) gives the scratch a
  device-local buffer. Card tests `d3d12_mesh_compute` and `d3d12_mesh_compute_local_scratch` pass.
- bis57: bis52's settings plus the switch, frames saved from 5000, ran its full 1804 s, no faults, no hardware error
  or driver reset. 1200 to 1800 s against bis52: mesh passes 204.6 to 186.7 ms a frame, draws 333.4 to 316.2 (35 ms
  together; the target was 100). Frame rate 0.53 to 0.69, mostly NOT the switch: `lib_cs_01891` ran at 36 ms against
  328, a flip also seen in bis41, bis45 and bis51 without it. Watchtower whole and people drawn in the final frames.
  The bindless descriptor table grew to 2,560 MiB at about 1,600 s; free RAM fell to 180 MB then. Write-up:
  `FINDINGS_2026-12-05.md`.
- bis58: bis57's settings plus `LEONIDA_ARENA_CACHED=1` (new, off by default: the arena in host-cached system memory),
  ran 30 minutes, no faults, no hardware error or driver reset. 1200 to 1800 s against bis52, which had the same cost
  for `lib_cs_01891`: 0.547 against 0.533 frames a second, no gain. Leave it off. The watchtower was only partly drawn
  at the end, as also in bis50, bis51 and bis56 without the switch. `lib_cs_01891`'s time per run settles at a different
  level from run to run (about 20, 36, 192 or 325 ms) and moves with the scene; cause unknown.
- bis59: bis58's settings without the cached arena; `LEONIDA_DIFF_SWAP=100` (new) lets `lib_cs_01891` and `lib_cs_01871`
  (each local light's glow in haze) take turns with local copies that march half as many steps and treat every light as
  having no projected texture; compute input probe on both. Ran its full 1811 s, no faults, no hardware error or driver
  reset. 1274 to 1800 s, one view, same tile counts: `lib_cs_01891` 36.0 to 23.7 ms, `lib_cs_01871` 8.3 to 5.5 (about
  15 ms a frame); 0.600 against 0.615 frames a second, within noise. Earlier, one turn each at the high cost: 327 to 234
  and 62 to 46 ms (about 110 ms), with no clear frame-rate difference. Saved frames differ across a change of version no
  more than within one. The original fell from 327 to 36 ms at about 1,264 s with the tile counts unchanged, so tile
  count does not explain the levels. Bindless table 2,560 MiB from about 1,260 s; free RAM about 100 MB at the lowest.
  Watchtower whole in the frames looked at.

## 2026-12-05 to 12-09: pack D against pack E, and the watchtower (bis60 to bis72)

Backfilled on 2026-12-09 from the session reports, not from the run folders. Figures are as reported; where a run is
missing below, its notes were not available when this was written. Fill those in from the local notes.

Pack E is the `fnv1a_fmix32` build with pack D's other options (BASELINES.md). All runs 30 minutes on the standard
settings (STATUS.txt) unless said.

| Run | Pack | 3D start | Outcome | Watchtower |
|---|---|---|---|---|
| bis60 | D | 583 s | full run, no faults | whole |
| bis61 | E | 673 s | full run; slow (85 to 97 submissions per 10 s against 115 to 131) | broken (roof floats, no shaft) |
| bis62 | E | about 472 s | frame rate fell under 1 a second, then a crash in the game's own code; not attributed | - |
| bis63 | E | 492 s | full run (1803 s), no faults, no hardware or display error | broken |
| bis64 | E | - | full run; 22,108 geometry cap refusals | whole |

Frames a second after the 3D start, bis60 (D) / bis61 (E) / bis63 (E): 300 to 600 s 0.61 / 0.46 / 0.64; 600 to 900 s
0.64 / 0.50 / 0.72; 900 to 1200 s 0.71 / not reached / 0.71. GPU busy 59 to 69% (bis60), 61 to 68% (bis63). Game CPU
19 to 21%. Black captures 0.4% (bis60), 10.5% (bis61), 7.4% (bis63), not yet binned by phase. bis63 also showed one,
then two flat light rectangles over the foreground figure's back. Lowest free RAM on pack E: 4.8 GB.

Reading: pack E matches pack D on speed; bis61 looks like a slow run on the machine side. Pack E is the baseline from
here, counted as matching D on speed but not yet proven stable (bis62).

Watchtower, comparing the end-of-run geometry counters of whole runs (bis57, 59, 60, 64) against broken ones (bis58,
61, 63): bind failures and allocation failures zero in every run; pages with a slot and views made in the same range
in both groups; cap refusals zero except in bis64, which was whole. So the parts are not lost to allocation, binding or
the cap.

- bis65, bis66: gave a lead on the tower's draws that did not reproduce in bis67 and bis68.
- bis67 (whole) and bis68 (broken): `LEONIDA_MESH_LEDGER` with the geometry census. bis67 is also the frame-rate
  reference for bis73 (0.49 frames a second). Their last saved frames were different frames (9298 against 5893), so
  the comparison of all pipelines did not single out the tower's draws. `TransformD_8f670aab~15` appeared only in
  bis68 (55 of its 79 draws had zero groups); this lead and an OctaSLOD lead were later withdrawn after whole-against-
  whole runs gave the noise level.
- Finding across these runs: in each run the tower is whole or broken from when the yard first appears and does not
  change afterwards, and the window frame lines go missing in the same runs. This points at the first load and copy of
  those models, not at the draws of later frames.
- bis69 to bis72: the mesh ledger runs plus `LEONIDA_MESH_PROBE` from 1,150 s, limited to four pipelines
  (`LEONIDA_MESH_PROBE_ONLY`: OctaSLOD_5fd19871, TransformD_8f670aab~15, Transform_4dbafe93~6, TransformD_c5fd36bb~23).
  The probe keeps the mesh scratch in the system-memory arena and slows the run, so these runs are not on the standard
  settings. Each saved three probe frames of about 295 passes, none dropped for room.

| Run | Outcome | Watchtower | Frames a second |
|---|---|---|---|
| bis69 | full run, no faults | whole | 0.43 |
| bis70 | crash at 497 s, a write fault in game code (as bis62), before the yard and the probe | - | - |
| bis71 | full run, no faults | whole | 0.42 |
| bis72 | full run, no faults | broken | 0.52 |

  Result: nothing in the four pipelines' outputs separates whole from broken. Byte comparison is useless (no two
  passes match even between whole runs), the share of never-written slot words is 48 to 49% in all three, and the
  group and vertex lists differ as much between the two whole runs as between whole and broken. Across the three
  whole (bis67, 69, 71) and two broken (bis68, 72) ledgers, 7 of about 266 measures separate the groups, 6 of them
  skinned-person pipelines with 6 to 10% fewer draws when broken (could be chance at two runs). The probe read no
  inputs: the descriptor tables a mesh pass reads lie in a console descriptor heap past the arena, which the probe did
  not look in (fixed in `48abe1d85`, not yet run). The tower's own draws remain unidentified.

## 2026-12-09: kept V# answers (bis73) and the title's read-only pages kept (bis74)

- Build: these runs were made after the lost-write fix (`877ef146c`) was committed; whether the executable
  included it is not recorded. Record the build commit with each run from here on.

- `LEONIDA_HEAP_ANSWERS_KEEP=1` (new, off by default) keeps the console heap's V# answers across submissions, dropped
  by the same slot changes as the slot records (`src/console_heap_answer_cache.h`). Test `console_heap_answer_cache`
  (randomized model, plus a control that must catch a stale answer).
- bis73: the standard settings plus the switch, ran its full 1804 s, no faults, no hardware error. 1200 to 1800 s
  against bis67: V# resolve 6.9 to 0.9 ms a submission, heaps 17.9 to 12.3. Answers 87 to 91% hits; the cache
  (262,144 entries) filled and started again 20 times. Shadows rose 14.4 to 21.0 (write-back 5.1 to 9.3), replay 10.1
  to 13.3; 0.55 against 0.49 frames a second, within the spread between runs. Watchtower whole at the end.
- `LEONIDA_SHADOW_RO_KEEP=1` (new, off by default): a page the title keeps read-only itself is copied once, then
  passed over until the title memory map notes a change to it, a kernel write pins it or xmem aliases it. Before, these
  pages were queried and read again at every refresh (815 KiB a submission in bis73, 90% of the bytes copied). Tests
  `d3d12_shadow_ro_keep` and `_off`.
- bis74: bis73's settings plus `LEONIDA_SHADOW_RO_KEEP=1`, ran its full 1803 s, no faults, no hardware error. Last
  third against bis73: shadow walk 13.6 to 4.9 ms a submission, copies 11.5 to 3.8, VirtualQuery 36 to 0.1 calls a
  refresh, 2,864 KiB a submission passed over. Write-back rose again, 11.4 to 15.2 (it has risen run on run without the
  switch: 6.6, 7.9, 11.4), so the shadows phase only fell 21.0 to 16.3; 0.49 frames a second in both.
- In every late bis74 frame looked at, the watchtower's shaft is missing, as are the window frame and some people.
  The tower was also only partly drawn in bis50, bis51, bis56 and bis58 without the switch, so this does not show the
  switch serves stale pages, nor that it does not. One gap found and closed after the run: a kernel write opened by a
  file shim between two refreshes left no mark (`reopen_range` now drops the page from the kept set). Keep the switch
  off until a mode that copies anyway and logs every kept page whose bytes changed has run.
- bis75: bis73's settings plus `LEONIDA_CLAMP_BATCH=1`, ran its full 1803 s, no faults, no hardware error. The run
  wrapper keeps the geometry census on, and batching is off while it is: clamp passes 2,323 runs for 2,383 commands, so
  the switch was not exercised. 0.64 frames a second (1200 to 1800 s) against bis73's 0.49, from `lib_cs_01891` at
  28 ms a run against 325, the level flip seen before. The late frames lack the watchtower's shaft without
  `LEONIDA_SHADOW_RO_KEEP`, so bis74's tower is not the switch's doing.
- After bis75: `8b1ad79fe` lets batching run with the census on (each later command of a run hands over its census
  row when the replay reaches it), so the next run with the switch can be compared with bis73 directly.

## 2026-12-09: clamp batching with the census on (bis76)

- bis76: bis73's settings (`LEONIDA_HEAP_ANSWERS_KEEP=1`, mesh ledger and census on) plus `LEONIDA_CLAMP_BATCH=1`,
  build `8b1ad79fe`. Full 1800 s, no faults, no hardware error, no display reset. Lowest free RAM 4.0 GB, lowest free
  C: 24.9 GB.
- Batching acted. Over the last 30 profile blocks (5 frames each), direct-queue clamp passes went from 1.22 to 0.16
  for each mesh-as-compute command (bis67 1.23, bis73 1.22, bis75 1.23), and their GPU time from 457 ms a block
  (bis73) to 130 ms, about 65 ms a frame less.
- Frame rate 0.51 frames a second at 1200 to 1800 s against bis73's 0.49, both with `lib_cs_01891` at its slow level
  (327 and 325 ms a run). The clamp saving is about 3% of a frame of some 2 s, which is what the change in frame rate
  shows; it is within the run-to-run spread on its own. Submitting thread per submission: heaps 12.2, shadows 18.8,
  replay 13.3 ms (bis73 12.2, 20.9, 13.2).
- Last frame: the prison-window view with the watchtower broken (cabin floating, no shaft), as in bis75. The
  wrong-texture block on the character's back is there as before.

## 2026-12-09: speed baseline without diagnostics (bis77)

- bis77: pack E, build `8b1ad79fe`, every diagnostic off (no GPU profile, memory probe, state peek, device-fault
  report, pipeline order log, census or ledger) and the speed switches on: `LEONIDA_MESH_SCRATCH_LOCAL=1`,
  `LEONIDA_CLAMP_BATCH=1`, `LEONIDA_REFRESH_PER_FRAME=1`, geometry pages level 2 and sharing. Frames saved every 15th
  only. `LEONIDA_HEAP_ANSWERS_KEEP=1` was left out by mistake. Full 1800 s, no faults, no hardware error, no display
  reset. Lowest free RAM 3.8 GB, lowest free C: 24.5 GB.
- Frame rate 0.60 frames a second at 900 to 1800 s (bis63 0.70, bis64 0.55, bis73 0.49, bis75 0.65, bis76 0.52 by
  the same measure).
- The submitting thread's work fell by more than half. Per frame (27 submissions): shadows 35 ms against 340 to 575
  in bis63 to bis76, geometry 35 against 195 to 253, replay 118 against 160 to 377; heaps unchanged at 448. The thread
  was busy 38% of the wall time against 73 to 77%.
- So the frame rate is no longer set by that thread. With no GPU profile in this run the GPU's share is not measured;
  earlier profiles put it at 1.2 to 1.4 s a frame, which fits a frame of about 1.7 s. Nor is it known which level
  `lib_cs_01891` ran at. The likely limit is now the GPU, not proven.
- Last frame: the prison-window view, watchtower broken (cabin floating, no shaft), the flat block on the character's
  back. No other difference from bis75 and bis76 seen in it.

## 2026-12-09: is it the GPU, or do the CPU and GPU take turns? (bis78)

- New, always on and cheap: a second phase line, `[rt] submit threads`, with each submitting thread's share of the wall
  time in the submit phases against the CPU it used in all (`GetThreadTimes`), and the time CPU threads spent blocked
  on the GPU (the presenter's frame-slot wait, blocking `SetEventOnCompletion`). The list-values line adds how long
  gates held their queue's later work back (from a gate's start to the end of its signal). Test:
  `xs_proxy_mock_test` checks the hold time of a 100 ms gate.
- bis78: bis77's settings plus `LEONIDA_HEAP_ANSWERS_KEEP=1` and the GPU profile, with each thread's CPU and the
  process's GPU engine use read from outside (Windows counters). Full 1800 s, no faults, no hardware error, no display
  reset. Lowest free RAM 3.6 GB, lowest free C: 24.5 GB.
- 900 to 1800 s: 0.65 frames a second (1,545 ms a frame). GPU busy: direct queue 82% by the profile (1,272 ms a
  frame), 3D engine 84% by Windows' counter; the two agree. CPU threads blocked on the GPU: none to speak of (present
  and fence waits under 1%). The thread that submits was in the phases 34% of the time and used 29% of a CPU.
- So the GPU is the main limit, with about 16% idle (some 250 ms a frame). Taking turns does not describe it: no CPU
  thread waits for the GPU through those paths, and the submitting thread is mostly idle.
- One title thread used 93 to 97% of a CPU from about 480 s (the world loading) to the end and submits nothing after
  the first seconds. CPU time alone cannot say whether it works or spins on a value the GPU writes. If it works, it is
  a second limit close behind the GPU (about 1.47 s a frame of CPU).
- List-value gates: 9 a frame. Summed over queues they held work back for 5.2 times the wall time (several queues at
  once, longest hold 15 s); how much of that left the GPU idle is not measured.
- GPU time per frame, top programs: `lib_cs_01891` 320 ms (its slow level), `01912` 66, `01871` 59, `01315` 24,
  `01914` 17; upscaler passes about 10 ms each. By kind: dispatch 54%, draw 24%, mesh-as-compute 14%.
- Last frame: watchtower broken, as in bis75 to bis77.
- Remap deferrals against the tower, 25 runs (bis48 to bis77): broken towers in bis56, 58, 75 and 76 had no deferred
  slot-31 remap from 120 s before the yard view first shows to 60 s after; bis67 and bis71 (whole) had 9 and 10. No
  sign that a deferral at load time breaks the tower.

## 2026-12-10: the busy title thread waits; dropping lib_cs_01891 (bis79)

- New in the sampler (`LEONIDA_SAMPLE_MS`): for the busiest threads, the exact instruction addresses their CPU samples
  land on (`[rt] sampler: rips`). A thread that waits by polling puts nearly all of them on a few addresses.
- bis79: bis78's settings plus the sampler (20 ms, `LEONIDA_SAMPLE_SHIMS=1`) and `lib_cs_01891` added to the compute
  skip list, as a gain test (its output is missing, so the picture does not count). Full 1800 s, no faults, no hardware
  error, no display reset. Lowest free RAM 4.3 GB, lowest free C: 24.4 GB.
- 900 to 1800 s: 0.91 frames a second (1,095 ms a frame) against bis78's 0.65 (1,545 ms). GPU direct queue busy 74%
  by the profile (814 ms a frame, from 1,272), 78% by Windows' counter. The frame got 450 ms shorter, more than
  01891's own 320 ms: `01912` (66 to 35 ms) and `01871` (59 to 8 ms) got cheaper too, perhaps because they read what
  01891 writes. So 450 ms is an upper bound on what a faster 01891 can give.
- The title thread at 94% CPU waits. 98% of its CPU samples fall on 14 addresses in one title function, a loop that
  arms the CPU's monitor on a 64-bit counter (`monitorx`), sleeps in `mwaitx` until the counter changes or a short timer
  ends, compares it with a target and yields if it is short; 67% sit on the instruction after `mwaitx`. Time asleep in
  `mwaitx` counts as CPU time. 1% of its samples are inside our runtime. It also cannot be a 1.47 s a frame limit: the
  frame took 1,095 ms while it kept its 94%. Whether the counter is one the GPU writes (a fence value) is likely but
  not yet shown.
- A runtime thread at 45%: the asynchronous texture refresh, hashing texture bytes (real work, off the submit path).
- Last frame: watchtower whole (bis75 to bis78 broken). One run; the tower has varied between runs before.

## 2026-12-10: what the title's wait loop waits for (bis80)

- The title's call before its loop is fence slot 12 (`src/fence_mirror_registry.h` now lists the addresses slot 12
  hands out). New in the sampler: `LEONIDA_SAMPLE_WATCH=<rva>-<rva>,<address register>,<target register>`. For
  samples inside a given title loop, it compares the value it watches with its target, and, when the address is a
  fence mirror, the real fence's completed value too. Each report adds a `[rt] sampler: watch:` line. The range and
  the registers come from a run's own disassembly; they are given at run time and are not in the repository.
- bis80: bis78's settings (01891 not skipped) with the sampler watching the loop, plus `LEONIDA_MIRROR_LAG=1`. 900 s,
  no faults, no hardware error, no display reset. Lowest free RAM 4.1 GB, lowest free C: 24.6 GB.
- Every sample inside the loop (6,683, from about 480 s on) watched the same fence mirror. In every one, the real
  fence had not reached the target either: 5.5 fence values short on average. Not once was the GPU there with the
  mirror trailing. The mirror shows a value 19 us on average after the runtime's fence dispatcher sees it (6,227
  updates, longest 24 ms, 3 over 1 ms).
- So the title thread waits for the GPU, not for our copy of the fence. Its CPU time is no separate limit; making the
  GPU work shorter is what shortens its wait.

## 2026-12-10: card memory against the budget (bis81)

- With `LEONIDA_GPU_PROFILE`, each report now adds `[rt] gpu profile memory:` (VK_EXT_memory_budget over the
  device-local heaps: in use against the budget, and system memory the GPU uses). The question: does `lib_cs_01891`
  run at its costly level (about 325 ms a frame) when card memory is over its budget, and at its cheap level (20 to
  36 ms) when it is not?
- bis81: bis78's settings. Full 1800 s, no faults, no hardware error, no display reset. Lowest free RAM 4.5 GB, lowest
  free C: 24.6 GB. 900 to 1800 s: 0.64 frames a second, GPU direct queue 83% busy, 01891 at its costly level.
- Card memory climbs during loading (0.3 GB to 6.4 GB by 430 s) and sits at 6.86 GB of a 7.08 GB budget (97%) from
  about 650 s to the end, never over. 01891 first runs at 745 s, already at its costly level, and stays there.
  Nothing changes during the run for its cost to follow.
- System memory the GPU uses: 2.37 GB with the card nearly empty (the 2 GiB buffer arena and the title windows, put
  there on purpose), then about 3.4 GB more while the world loads (the 3 GiB geometry budget,
  `LEONIDA_GEOMETRY_HOST=1`), 5.7 GB in all. Nearly all of it is placed there by the runtime, not moved off a full card;
  whatever the driver may have moved out is at most a few hundred MB, and this figure cannot show it. (Windows'
  counters: 6.4 GB card, 6.4 GB shared.)
- So the card is close to full before 01891 first runs, which fits data being pushed out of it, without showing it.
  Last frame: watchtower whole.

## 2026-12-10: textures the GPU writes kept on the card (bis82)

- `LEONIDA_MEMORY_PRIORITY=1` (new, off by default): with `VK_EXT_memory_priority` (and
  `VK_EXT_pageable_device_local_memory` when present, as on the RX 580) the textures the GPU writes itself (render
  targets, depth buffers, compute outputs) are allocated at priority 1.0, everything else at the default 0.5, so under
  pressure the OS moves other memory off the card first. `[rt] memory priority:` lines say how much took the high
  priority. `d3d12_texture_memory_test` passes with it on and off, with no validation error.
- The test: about 40% of past runs had `lib_cs_01891` at its cheap level. If its costly level is its inputs being
  moved off a full card, three cheap runs in a row with the switch on (6% by luck) would show it; one costly run
  would make it unlikely.
- bis82: bis81's settings plus the switch. Full 1800 s, no faults, no hardware error, no display reset. Lowest free RAM
  4.1 GB, lowest free C: 24.1 GB. 2.14 GiB in 1,171 allocations took priority 1.0. Card 6.84 of 7.06 GB, as in bis81.
  900 to 1800 s: 0.64 frames a second, 01891 at 318 ms a frame from its first run (719 s): the costly level.
- So keeping GPU-written textures on the card does not make 01891 cheap; the memory explanation is unlikely. The two
  further runs were not made: they could not change that. Last frame: watchtower whole.

## 2026-12-10: 01871 and 01912 share 01891's cost level (no run; GPU profiles of bis48 to bis82)

- Did `01871` and `01912` get cheaper in bis79 because they read what `01891` writes? Across the 30 profiled runs
  from bis48, t = 1200 to 1800 s, ms a frame:

  | | 01891 | 01871 | 01912 |
  | --- | --- | --- | --- |
  | costly runs (bis50, 52 to 54, 58, 61, 64, 65, 68, 69, 73, 76, 78, 81, 82) | 300 to 350 | 56 to 65 | 61 to 74 |
  | cheap runs (bis51, 57, 59, 60, 63, 67, 72, 75) | 27 to 58 | 0 to 11 | 32 to 36 |
  | bis79 (01891 dropped) | - | 9 | 35 |

- In bis59, the one run that changed level midway, all three fell in the same 10 s profile blocks (t 1247 to 1267):
  01891 by about 8 times, 01871 by about 7, 01912 by about 1.9.
- So the three share one cost level: together about 370 ms a frame between the two levels, not 01891's 290 alone.
  bis79's 9 and 35 ms are their cheap-level figures. They cannot tell whether bis79 was a cheap run or the two read
  01891's output: 01871 is a sibling pass of 01891's shape (lights in haze), so a shared input is as likely as a
  chain. Which it is needs what the three bind, not more timing.

## 2026-12-10: bis83, where the GPU's idle time goes (owner approved)

- `LEONIDA_GPU_PROFILE` now times each submission from `vkBeginCommandBuffer`, names draws by their vertex (or mesh)
  and pixel shaders, and adds an idle line per `VkQueue`: the gaps between timed submissions, split into the
  submitting thread being late, preparing the submission, a semaphore wait, untimed work (present, image uploads,
  sparse binds, copy-queue submissions) and the rest, on the CPU's clock through calibrated timestamps. Unit test
  `gpu_profile_idle`.
- Standard settings plus the profile, 1800 s. 0.88 frames a second after 1000 s (median 0.96): a cheap-level run
  (01891 34 ms a frame, 01912 28, 01871 7.5), so not comparable with bis82's 0.64. First run after a restart, which
  does not decide the level: bis56, 3.7 h after one, was costly.
- Per frame after 1000 s: the direct queue and the compute queues share one `VkQueue`, busy 831 ms with 330 ms of
  gaps, of which 246 ms hold untimed work, 40 the thread preparing, 30 the rest, 8 the thread late and 7 semaphore
  waits. The other `VkQueue` (compute) is busy 19 ms. The submitting thread is not what keeps the GPU waiting.
- Named draws: skinned character draws are the top graphics cost, about 114 ms a frame as draws and 38 ms as mesh
  passes run as compute, about 0.35 ms a draw. Cascade shadows are about 1 % of the frame.
- Health: lowest free RAM 8.2 GB, no system errors. Last frame: the yard through the window, whole.

## 2026-12-10: bis84, the memory-placement probe (step 2a)

- Build: commit 09c7e767c, a clean rebuild with the VS 2022 Build Tools MSVC 14.44.35207 toolset (an earlier build
  had mixed in 14.42 headers from the wrong environment; every object was rebuilt). gta6rt.exe SHA-256 3605AB83...
  Standard settings plus the GPU profile, the compute input probe on 01891, 01912, 01871 and the skinned character and
  terrain draws (each compute program sampled at its own rate, one dispatch in 10 after the first 30), heap records
  for 01891's light textures, the memory breakdown with its card split every 60 s, and the stale geometry check every
  3 s from the first frame.
- Ran its full 1803 s, no faults. 0.73 frames a second after 1000 s. 01891 at 170 ms a frame, 01912 42, 01871 32:
  between the cheap level (34, 28, 7.5 in bis83) and the costly one (324, 74, 62): the levels are not two.
- Memory: every texture the probed programs and draws read is a runtime image in card memory, including 01891's
  outputs and its per-light textures (BC-compressed, 256 x 256). At the end, on the card 5640 MiB: texture blocks
  2506, render targets 2148, sampled textures 317, other 652 of 691. In system memory: the arena (2048 MiB) and every
  geometry copy (2948 MiB). 01891's buffer inputs are arena, arena shadow and geometry copies, among them its light
  records. Textures are not the placement problem; buffers are.
- Stale geometry check: 500 checks, no tile changed unseen. 237 tiles were left waiting for a copy after a seen write
  for over 10 s (232 of them in one group at about 530 s). About half the tiles looked at each time could not be read
  from title memory, so the check covers the other half. Tower whole in the last frame: a broken-tower run is needed
  to tell what the check shows there.

## 2026-12-10: bis85, the whole light table and the cost within one view (step 2a)

- Build: commit 028437726 on top of 1c22b633f, MSVC 14.44.35207, gta6rt.exe SHA-256 009BA9DD... A first try with
  1c22b633f did not start: the probe's 16 KiB line buffer was thread_local and took the exe's TLS to 26902 bytes, over
  the loader's 16384-byte home template. 028437726 keeps only a pointer in TLS (7238 bytes). The incremental link kept
  the large TLS section after the fix; the exe had to be relinked from scratch.
- Settings as bis84, except: 01891's slots are not probed (only its light table is read, from title memory and
  through the GPU's view page by page), probe lines are written whole, the stale check logs unreadable ranges and
  retry tiles with their views, and frames are captured every 8 presented frames.
- Ran its full 1803 s, no faults, tower whole. 0.88, 0.79 and 0.90 frames a second in the three stretches below.
- Light table: all 384 records were read in every sample, and the GPU's view matched title memory (no page missing).
  The game fills at most 29 records, from the start of the table; the rest are zero. From about 480 s to the end, every
  sample held 29 lights, 8 with a texture. bis84's 104 records were the bytes left in the table's first 64 KiB page,
  not a short copy. The table is not short, and the game does not use 384 lights.
- 01891's cost is not set by the light count: with 29 lights throughout and the camera on one unchanged view (the yard
  through the window), it ran 36 ms a run until 1193 s, about 62 to 1316, about 93 to 1601, about 55 to 1673 and 36 to
  the end. Frames from the cheap and costly stretches look the same, haze included.
- Other programs in the costly stretch against the cheap ones: 01891 x2.6, 01315 and 01312 x2.1, 01912 x1.6, 01871
  x1.5, upscaler x1.2, 01914 and the skinned draws about x1.0. Not a clock drop, which would slow them alike. Card
  memory placement did not change at the switches.
- Stale geometry check: 509 checks, no tile changed unseen, and no tile readable again held a copy that differed.
  Every unreadable tile was title memory no longer committed (none interrupted or written while read). 15 tiles, all
  in small paged views, waited over 10 s for a copy after a seen write, scattered from 52 to 607 s; no group like
  bis84's at 530 s.

## 2026-12-10: bis86, graphics pipelines optimized, and a driver check of the flag

- Same build as bis85. Standard settings, but `LEONIDA_FAST_PIPELINES=compute` (graphics pipelines built with the
  driver's optimization), against a copy of the pipeline cache, every pipeline build traced, 2643 s.
- The world loaded as usual, no faults. Of 1361 graphics builds, 1358 came from the cache and 3 were compiled (longest
  41.5 s); all were done by about 600 s. 01891 stayed at about 167 ms a run from 617 s to the end.
- Draws against bis84 (same 01891 level, 1500 to 1800 s), by GPU time per draw: the ten costliest draws took 7.8 %
  more, most within 8 % either way, one skinned-character pipeline 60 % more. No gain.
- The hits came from `pipeline_cache.heavy.bin`, a second cache opened only when a build misses the main one (bis85 never
  opened it). Its optimized graphics entries most likely date from the two runs of 26 November that built graphics
  optimized; every later writer asked for unoptimized graphics. A cache opened only sometimes is a possible source of
  run-to-run differences.
- Driver check, no game run: a standalone Vulkan program built the costliest skinned-character pixel shader (1.13 MB
  of SPIR-V) with and without `VK_PIPELINE_CREATE_DISABLE_OPTIMIZATION_BIT`, reading the results through
  `VK_AMD_shader_info`. Optimized: 5.2 s to build, 192 VGPRs, no scratch, 31139 instructions. Unoptimized: 3.5 s, 194
  VGPRs, 512 bytes of scratch, 40566 instructions. Built twice against one cache in either order, with a marker in
  the shader so the driver's own cache had not seen it, the second build compiled in full: the driver applies the flag
  and keys its caches on it. So bis86 did run optimized graphics, and 23 % fewer instructions did not make the draws
  faster. `LEONIDA_FAST_PIPELINES=all` stays.
- 192 VGPRs leaves room for one wave per SIMD on this GPU (256 per lane), so the shader cannot hide memory waits behind
  other waves. Next: the same figures for the costliest pipelines.
- Later finding, 2026-12-10, offline: this negative result was measured before a translator fix to scalar loads
  (loads through a bound read-only buffer instead of raw buffer pointers; not yet written). In an offline build with
  that change the same skinned shader needs 128 VGPRs optimized (two waves) and still 174 unoptimized (one), so
  optimized graphics may only pay off after it. Retest optimized graphics once that change is in.

## 2026-12-10: bis87a, two texture mip levels dropped; new baseline with empty acceleration structures

- Same build as bis85, `LEONIDA_TEXTURE_MIP_DROP=2`, meant as the first of up to three runs with card memory under
  75 % of the budget. Stopped after about 18 minutes: memory settled at 88 % (6.38 of 7.22 GB) against 97 % in bis85,
  texture blocks 1795 MiB against 2676 MiB. The run missed the memory goal, so it does not test the memory theory.
  01891 took 28 to 75 ms a run (eight runs), never the 167 ms level of bis86; one short run, a hint at most.
- Offline, no run: no program in the GPU-time top 20 traces rays (64 compute programs contain BVH intersections;
  in bis85 only one ran, during loading). With `LEONIDA_RT_AS=off` no structure is built, so the few ray-tracing
  programs that run walk whatever the structures' memory holds.
- New value `LEONIDA_RT_AS=empty`: every build is recorded with nothing in it, so each structure is a header and a
  root with no children, and every ray misses after one step. Runs from bis88 on use it instead of `off`: **a new
  baseline**. Do not compare runs before and after it as equal.
- Seen while testing it, on this GPU: `vk_xdxr_build_test` followed by `xdxr_bvh.py check-build` fails every BOX16
  case (half-precision boxes, used for bottom-level builds with `MINIMIZE_MEMORY`): validation errors and rays that
  miss what they should hit. The failures are the same without the change. Irrelevant while ray tracing is off;
  must be fixed before it is turned on. `d3d12_vulkan_device_test` also fails one allocation-size check (tiled 4x
  MSAA against the host), likewise without the change.

## 2026-12-11: the per-call gap against VIctory, and shader data moved to card memory (bis89, bis90)

- Comparison with VIctory (the D3D12 port on the same RX 580): about 8 frames a second in play against 0.8 to 1.0
  here, 98 ms of GPU time a frame against 810 to 1060. Per draw call, the skinned character pass costs 0.53 ms here
  and 0.013 ms there; deferred, terrain and shadow passes 4 to 13 times. This runtime also issues 2 to 5 times the
  calls, but the views differ (VIctory's run was played, this one stands still), so that part is not settled. The
  depth pyramid and GPU culling programs run in both.
- The waiting around each call is not the cost: the cheapest mesh pass goes through the same barrier, expansion,
  barrier and draw for 0.012 ms a call, so at least 97 % of the skinned pass's 0.53 ms is shader time. Batching
  calls would win at most about 37 ms a frame.
- 01891 (fog) has stayed at one of two levels for a whole run since bis59 (bis88 about 38 ms, bis89 about 170 ms a
  frame). VIctory never shows the costly level: at most 36 ms a frame over two runs.
- Where the data every shader reads lives, without Resizable BAR: the console descriptor heap copy (38 MiB plus a
  64 MiB null guard), the arena (about 1.1 GiB of default-heap buffers), the constants heap (a 174 MiB title
  import) and the geometry copies (about 1.3 GiB) are all system memory, read over the bus. Only the bindless
  table and the mesh scratch were in card memory.
- New `LEONIDA_CONSOLE_HEAP_CARD=1` (with `LEONIDA_CONSOLE_HEAP_GPU=1`): the descriptor heap copy in card memory.
  bis90 against bis89: every pass compared costs 22 to 26 % less per call (skinned 0.53 to 0.40 ms), GPU time
  1058 to 881 ms a frame, 0.78 to 0.89 frames a second, with 01891 at its costly level in both. Memory placement
  matters, but this one buffer is not the whole gap. bis90 also ran the GPU heap pass, which by itself (run gpu6)
  changed nothing.
- New `LEONIDA_SHADOW_BAR_MB=<n>`: title buffers of 64 MiB or more shadowed in the card's 256 MiB CPU-visible
  window instead of read in place; by default that is the constants heap. **Do not use it**: in bis91 (with the
  heap card copy) the GPU stopped finishing work about 9.5 minutes in, during the opening cutscene, and the device
  was lost at 632 s; 01891 never ran. bis90, the same without it, ran clean. Likely cause: the copy is refreshed
  only from pages the CPU is seen to write, so a write it does not see (the GPU's, or a value the runtime writes for
  the title after submission) leaves it stale. Under investigation; the switch stays off by default.
- `LEONIDA_GPU_PROFILE_TOP=<n>` lists more than 30 pipelines a report (bis89 used 400).

## 2026-12-11: the title's own upscaler instead of FidelityFX (bis92, bis92b)

`LEONIDA_TITLE_PATCH` (see the runtime README) changes short, checked byte runs in the title's image before it runs.
Used to take the title's own upscaler instead of FidelityFX, as the D3D12 runtime's `LEONIDA_OWN_UPSCALER` does.
The upscaler choice alone stops the title at a breakpoint after 129 s (bis92): on Series S its scale is then taken
frame by frame and full scale is not survived. With the scale also pinned to 2/3 (1280x720, as FidelityFX
renders), bis92b ran its full 1203 s with no faults and a normal picture. The FidelityFX passes cost 62 ms a frame
in bis90 (median) and are gone; the title's own upscale costs 0.5 ms. Whole-run totals are not comparable between
the two (different play-throughs, bis92b ended in a heavier scene); per-call costs are.

## 2026-12-11: the console heap's compare without the copy (bis103 to bis109)

Samples of the title thread in the first scene showed the heap step as the largest cost: every submission copied the console descriptor heap (27 MiB) and compared 884,736 slots one by one to find about one that changed (bis105: copy 3.3 ms, loop 4.6 ms, scan 0.9 ms). The heap's pages are all pinned, because the heap lies inside a buffer the GPU uses as imported host memory (a `hold` pin, which lasts as long as the import): such pages cannot be write-watched or guarded (a read-only page in an import loses the device), so every submission has to read them. The fix reads less often per byte: no copy, a 4 KiB block compare split over the submitting thread and three workers, single slots only in blocks that differ, and a slot that differs read once for both the snapshot and the GPU pass (`LEONIDA_HEAP_FAST_COMPARE`, default on).

- Heap step per submission: about 8 ms to about 3 ms (compare 1.7-1.9 ms, near the memory's speed for 27 MiB live plus the snapshot; scan 0.9 ms).
- First scene (same script, bis109, 5 minutes, `-HeapCard -OwnUpscaler -QualityGroups vol,lod`, silent audio): median 55.9 frames/s from t=28-130 s (bis103: 35.0, bis105: 36.1); a 2-minute run (bis108) read 83. The shadows phase moved between runs (2.4-5.6 ms per submission) without a change to it; not explained.
- Cross-check (`LEONIDA_HEAP_CROSSCHECK`, every 16th submission, the old per-slot compare run first): 1,945 runs in bis109, 11,928 slots seen, 0 missed, 12 written back in between.
- Also tried: a cache for the per-view readability check (`LEONIDA_ACCESSIBLE_CACHE=1`, off by default): 99% hits, no speed gain, and the one run with it ended on a game breakpoint at a site not seen before; not shown to be the cause.
- The game world is still limited by the GPU, not by this.

## 2026-12-11: the repeated picture, and what is left (bis110 to bis117)

A whole 1904x1041 frame sometimes equals one 2 to 3 captures back and not the one before it (about 10% of frames in a
stretch on a loading screen with animated stars, bis112 and bis113; the owner sees it as a fast back-and-forth jitter
in the 3D scene after the intro). It is present with the title's own upscaler on and off and since before the fast
heap compare, so those are not the cause. **Not found; parked by the owner.**

- Local diagnostics now in the tree, all off by default: `LEONIDA_CAPTURE_REPEAT` (detector), `LEONIDA_PRESENT_TRACE`
  (in-memory ring dumped at a repeat), `LEONIDA_WRITE_VIEW_LOG` (see the runtime README).
- Not the present path: the copy has an ALL_COMMANDS to TRANSFER barrier on the same queue, waits the acquire
  semaphore at the transfer stage and signals one semaphore per swapchain image. The capture reads the swapchain image
  after the copy, so a captured repeat is a repeat of what was put into the swapchain.
- Not the frame-event signals in the stretches traced: the title calls the frame event twice a frame (the token goes up
  by 2 a present), the calls return at once, and the presents were 24 to 33 ms apart around a repeat.
- Not a label wait: 2,850 waits, 2,849 met at submission, none held.
- Synchronization validation (the Khronos layer, `LEONIDA_VK_VALIDATION=1`, 600 s): 10 WRITE-AFTER-PRESENT reports in
  one burst at start-up, nothing else. Likely the start-up splash path, which writes the same swapchain image in a
  second submission with no wait of its own; not yet changed. The layer cannot see our copies of the title's pages
  arriving late.
- Only 1 repeat in each traced run since bis113's 44, the one in bis117 on a flat-colour frame: the detector should
  skip frames with no detail. Open candidates: stale per-frame data the title keeps 3 sets of, a shadow refresh that
  lands a write one submission late, the title drawing an older state.
- Next, GPU side: the constants heap's write views (the ledger above, then skip refreshing the pages a write view
  covers), then the translator's register pressure (raw-pointer loads kept per lane; the per-access descriptor lookup
  in unoptimised builds), then the fog's 180 to 300 ms swing.

## 2026-12-13: one gather program adopted on the broadcast translation, without an output comparison

`LEONIDA_XLAT_SLOAD_BCAST_RESULT` (off by default) reads each scalar-loaded dword through a first-lane broadcast, which
removes the driver's scratch spills in the costliest gather compute program (about 63-75 ms a call before, about 15 ms
after). That one program now ships on it in the local run pack; every other program stays on the old translation.

Adopted on: (1) a structural check in the translator (`Gen.bcast_violations`, `LEONIDA_XLAT_BCAST_REPORT=<file>`): no wrapped
load takes an address word from a lane mask, 0 violations in 13 programs; the check only knows a register is a mask when it
can prove it. (2) `tests/semantic/test_sload_bcast.py`: small programs with the wrap off and on give identical memory in the
mini interpreter, which checks the plumbing, not that lanes agree on the loaded address (that is (1)). (3) Timing: the
program's per-call cost fell in three runs and in a swap run (same scene, alternating modules).

NOT done: no comparison of the program's outputs. The repo's interpreters cannot run it (float arithmetic, images). The image
diff in the runtime's diff mode is still to build, and is required before broadcast becomes the default for more programs.
`diff_dispatch` now logs once a program why it got no twin or no job (`[diff] <program>: <reason>`), because an earlier diff
run built twins for only one of 13 programs and the cause was not found.

### Three more gather programs adopted (same basis)

Three more compute programs ship on the broadcast translation in the local run pack, adopted on the same basis as the first:
same-scene timing outside the noise band, the structural check (0 violations), and the plumbing test, without an output
comparison. A 100 s swap run with ~94 byte-identical programs as controls (new/old per-call ratio 0.71 to 1.33, median
0.96) gave 0.32 (4 adjacent-turn pairs), 0.27 (2 pairs) and 0.04 (1 pair, 43 old runs); none ran slower. The first
program's one same-view capture pair (of 6 pairs) showed matching lighting. Two further programs stay on the old
translation: they got no same-scene pair, so they are unresolved, not failed. The image diff is still required before
broadcast becomes the default for the whole pack.
