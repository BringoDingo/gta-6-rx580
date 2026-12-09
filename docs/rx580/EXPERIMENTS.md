# How experiments are run and judged

A full-game run costs 30 to 40 minutes, and several conclusions have already been withdrawn because of how runs were
judged (RUN_LOG.md, 2026-12-01). This page is the method. STATUS.txt and RUN_LOG.md hold the results.

## 1. Cheapest test first

Run these before a game run. None needs the game or a GPU.

1. **Translator regression suite**: `python -I scripts/run_semantic_tests.py tests/semantic` (a few minutes on many
   cores).
2. **Differential translator oracles**: `tools/shader_diff.py`, `tools/mem_diff.py`, `tools/cf_diff.py`,
   `tools/wave_diff.py` and the other `tools/*_diff.py`. Each runs seeded programs through a reference model and
   through the translated SPIR-V and compares the bits.
3. **Static comparison** of two packs' SPIR-V and `index.json` metadata for the modules in question.

To compare two translator commits, run 1 and 2 at both and look for anything that passes at one and fails at the
other.

Know what the oracles cannot see. A clean pass at both commits means the generated programs do not exercise the
change, not that the translator is correct. Known gaps:

- `mem_diff.py` does not generate swizzled buffers.
- The ALU oracles run straight-line, single-lane programs; wave, lane-mask, LDS and barrier behaviour is only covered
  as far as `wave_diff.py` and `cf_diff.py` reach.

When a translator change is suspected, check that some oracle generates it. If none does, add a generator before
concluding anything.

## 2. A valid full-game run

A run counts only if it reaches the take-control prompt ("Move around / Move the camera").

- Load time varies from about 790 s to never, and the input script presses A every 120 s, which can skip the first 3D
  cutscene. A run that skipped it showed the cutscene drawing, not the world. Such runs are **inconclusive**, not
  passes.
- A run that never reaches the prompt is inconclusive.
- Judge the world at the prompt, not earlier frames in the capture ring.

## 3. Change one thing

Each comparison changes exactly one of: translator commit, translator options, descriptor hash, table layout, module
set, runtime commit, runtime setting. Everything else matches the run it is compared with.

Watch for confounds that are easy to miss:

- **Cold pipeline cache**: a new pack's first run compiles every pipeline; compare against a run with the same cache
  state, or say that you didn't.
- **Mixed layouts**: one tagged module switches the whole run to the tagged layout, and a pack with both hashes
  gets a table with two slots a key (ARCHITECTURE.md, section 2). Check the startup `descriptor` and `translator`
  lines, and look for `[rt] shaders: ... refused` in the log.
- **Disk activity**: deleting a hard-linked 16 GB pack tree takes 10+ minutes on a hard drive and slows a concurrent
  run. Delete between runs.
- **CPU load**: do not run translation or oracle jobs during a game run; they disturb load timing and can trip the
  memory guard.

### Comparison runs use synchronous pipeline builds

Set `LEONIDA_ASYNC_PIPELINES=0` for any run that is compared with another. With `1`, a draw or dispatch whose pipeline
is still being built is skipped, so the picture depends on how warm the cache happens to be: pack C was black in bis31
and drew the world in bis32 with the same files. With `0` the submission waits for the build instead, and the
`pending_pipeline` skip count must stay at zero.

- Keep the graphics warm-up (`LEONIDA_PIPELINE_PREWARM_ORDER=1`) and precompile compute
  (`gta6rt --precompile-pipelines`): both shorten the waits.
- Loading is slower and its timing shifts against the input script's A presses. The rules in section 2 still apply.
- Other skips remain and are not about readiness: `robust_index`, and the programs in `LEONIDA_SKIP_COMPUTE`.
- Do not compare frame rates or load times between the two modes.

## 4. Narrowing a regression

Prefer narrowing by **translator commit** over narrowing by **module**: a commit names the transformation, a module
only names where it shows.

1. Pre-filter offline: translate the known-failing modules at each candidate commit and skip commits that leave their
   SPIR-V unchanged.
2. Bisect the remaining commits with full-game runs.
3. When one commit is found, narrow within it (one transformation at a time, using translator options where they
   exist).

Narrowing by module (hybrid packs: old pack plus a named subset of new modules) is still useful to confirm a result.
Build packs with `tools/rx580/make_hybrid_pack.py` and adjust them with `tools/rx580/set_pack_modules.py`. Keep
the candidate lists in `tools/rx580/candidates/`.

Differential execution (DIFF_EXEC.md) produces leads. Confirm a lead with a valid full-game run before recording it as
a cause.

## 5. Classify the difference

When translator output changes, decide which kind of change it is before reverting anything:

- **Semantically wrong**: the translation does not do what the RDNA2 code does. Fix the translator.
- **Valid but numerically different**: for example floating-point contraction or denormal handling. Usually keep it.
- **Correct, but exposes a runtime or driver limit**: fix or work around it in the runtime, not the translator.

## 6. Record every run

Add to RUN_LOG.md, for each run:

- run name, date, duration, and whether it reached the take-control prompt;
- runtime commit, translator commit and options, descriptor hash and layout;
- shader pack path and how it was built (base pack, module lists);
- driver version and every `LEONIDA_*` setting that differs from the previous run;
- result: what the world looked like at the prompt, plus the key counters (indirect draws emitted and pending, GPU
  time of the hot programs);
- verdict: pass, fail or inconclusive, and why.

Then update STATUS.txt if the run changes what is known. Withdraw superseded conclusions in STATUS.txt rather than
appending contradicting ones.

## 7. Performance runs

Performance is measured only after the world renders correctly with the configuration being measured. Use
`LEONIDA_GPU_PROFILE` for GPU time per shader and the shadow-walk timers for the submitting thread. Report frame time
from the same scene at the same point.
