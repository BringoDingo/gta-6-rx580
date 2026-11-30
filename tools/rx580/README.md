# tools/rx580

Helpers used while bisecting shader packs on an RX 580 (see `docs/rx580/STATUS.txt` and `docs/rx580/RUN_LOG.md`).

- `guard.ps1` stops `gta6rt` before the PC stalls (low RAM or a nearly full drive) and logs system pressure every 5 s.
- `translate_library.sh` translates the whole library compute set into a folder, with a chosen descriptor hash and
  table layout, in parallel shards.
- `translate_modules.sh` translates a named subset, one module per process.
- `make_hybrid_pack.py` hard-links a base pack and swaps in the new library (or a subset of it), so each comparison
  pack costs seconds and almost no extra disk.

Nothing here contains game data; all inputs are the user's own dump and its translations.
