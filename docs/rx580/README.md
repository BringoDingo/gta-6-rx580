# docs/rx580

Notes for this fork's goal: running the game on an RX 580-class GPU (no mesh shaders, Polaris) through the Vulkan
runtime. Upstream's own documentation is in [`docs/`](../README.md); start there for formats and the translator's
runtime contract ([`docs/design.md`](../design.md)).

| File | What it is for | Read it when |
| --- | --- | --- |
| [GUIDE.md](GUIDE.md) | How it works, from the build and run commands to a draw on the card, and what was changed for the RX 580 | you are new here |
| [SWITCHES.md](SWITCHES.md) | Every `LEONIDA_*` variable and what it does | you meet a switch you do not know |
| [STATUS.txt](STATUS.txt) | The current state, the open problems and what would help | you want to know where things stand |
| [FINDINGS_2026-12-05.md](FINDINGS_2026-12-05.md) | The last full write-up (12-05); later work is in RUN_LOG and STATUS | you are picking the work up |
| [FINDINGS_2026-12-15.md](FINDINGS_2026-12-15.md) | Register pressure, instruction overhead and queue gaps in the translated pixel shaders (12-14 to 12-15) | you are working on shader cost |
| [FINDINGS_2026-12-16.md](FINDINGS_2026-12-16.md) | The `DESC_CONST` and `NO_BOUNDS` switches draw a different picture (per-draw capture), with their instruction counts | you are working on shader cost |
| [FINDINGS_2026-12-17.md](FINDINGS_2026-12-17.md) | Where the idle time goes: untimed submissions, CPU waits, and what the descriptor heap copy can save | you are working on submit-side cost |
| [FINDINGS_2026-12-21.md](FINDINGS_2026-12-21.md) | Resizable BAR runs, the mesh shader sort and the descriptor lookup cost | you are working on memory placement or shader cost |
| [RUN_LOG.md](RUN_LOG.md) | Runs up to 12-13, with settings and results (later ones are in BENCH.csv and the findings) | you need the evidence behind a claim |
| [ARCHITECTURE.md](ARCHITECTURE.md) | What this fork adds to the runtime and translator, where it lives, its switches | you are changing or debugging the RX 580 path |
| [EXPERIMENTS.md](EXPERIMENTS.md) | How a valid experiment is run, recorded and judged | you are planning or reading a run |
| [BASELINES.md](BASELINES.md) | Known shader packs and configurations, and what each one does | you need a reference to compare against |
| [DIFF_EXEC.md](DIFF_EXEC.md) | The differential-execution diagnostic and its known limits | you use `LEONIDA_DIFF_PACK` |
| [REVIEW_2026-12-01.txt](REVIEW_2026-12-01.txt) | An engineering review of the project and a prioritised plan | you are deciding what to work on next |
| [handoffs/](handoffs/README.md) | Handoff notes from one lead or session to the next, and the rules for adding one | you take over the work, or hand it on |

Helper scripts are in [`tools/rx580/`](../../tools/rx580/README.md).

Rule of thumb: STATUS says what is true now; RUN_LOG says how we know; nothing else should carry its own version of
the current state.
