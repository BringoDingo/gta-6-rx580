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
