# tools/rx580

Helpers used while bisecting shader packs on an RX 580 (see `docs/rx580/STATUS.txt` and `docs/rx580/RUN_LOG.md`).

- `guard.ps1` stops `gta6rt` before the PC stalls (low RAM or a nearly full drive) and logs system pressure every 5 s.
- `translate_library.sh` translates the whole library compute set into a folder, with a chosen descriptor hash and
  table layout, in parallel shards.
- `translate_modules.sh` translates a named subset, one module per process.
- `make_hybrid_pack.py` hard-links a base pack and swaps in the new library (or a subset of it), so each comparison
  pack costs seconds and almost no extra disk.
- `set_pack_modules.py` re-points single modules of an existing comparison pack at the old or new translation, so a
  bisect step does not rebuild the whole pack. Run it only while `gta6rt` is not running.
- `translate_full_pack.sh` translates every stage into one pack (one descriptor hash, plain table) and adds what the
  pack needs on a GPU without mesh shaders (`mesh_vs` stages, native pipeline index, stage facts).
- `candidates/` holds the module lists used by the bisect runs (named after the run or split they belong to).

How the helpers fit into an experiment: `docs/rx580/EXPERIMENTS.md`.

Nothing here contains game data; all inputs are the user's own dump and its translations.
