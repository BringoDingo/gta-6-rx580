# Full-image stand-in pass (LEONIDA_AMBIENT_PASS)

A local diagnostic for a card without hardware ray tracing. Where the title's rays find nothing, the program that
resolves the diffuse light of its screen probes leaves parts of the light image dark or holding old memory. A stand-in
writes a constant there.

## How it works

`tools/ambient_pass.py` writes the listing of a small compute program: every in-bounds pixel of the light image gets a
constant (an R9G9B9E5 texel, stored packed: the image is R32_UINT-backed, so a float store would write the raw bits of the float into it). `tools/rdna2spirv.py`
translates it like any other program. Its descriptors come from the same two tables the title's program reads, so
the host decodes none.

The runtime records one dispatch of it right after each dispatch of the programs named in the environment, with
a memory barrier before it (the title's writes) and one after it (every later reader). The helper pipeline is built
on a background thread at the first dispatch; there is no pass until it is built.

| variable | meaning |
|---|---|
| `LEONIDA_AMBIENT_PASS` | the translated helper (SPIR-V file); unset: off |
| `LEONIDA_AMBIENT_PASS_PROGRAMS` | names the pass follows, comma separated; a name holding any part matches |
| `LEONIDA_AMBIENT_PASS_GRID` | `<x>x<y>` thread groups of 8x4 threads (default `320x360`); writes are bounded by the image size |
| `LEONIDA_AMBIENT_PASS_OFFSETS` | table offsets (bytes) of descriptors to log for the first runs: their words, format field and word 7. The last one is the image the pass writes: a 4x4 grid of it is read back (right after the pass, and at the start of the next dispatch) and logged once the submission holding the copy has completed |
| `LEONIDA_AMBIENT_PASS_LEVEL` | the level (default 0.3) |
| `LEONIDA_AMBIENT_PASS_LEVEL_FILE` | re-read about every 2 s: one number, the new level (a bad file keeps the old one). With it, captures are also written as `lvl<thousandths>_NNN.ppm` |
| `LEONIDA_AMBIENT_PASS_TINT` | `r,g,b` the level is multiplied by (default `1,0.98,0.94`) |

The texel word of the level is made on the host (`runtime/src/ambient_level.h`, tested against `tools/ambient_pass.py`) and
pushed to the pass as user SGPR 31 on each dispatch, so a new level needs no rebuild.

The pass costs show in the GPU profile as `ambient-pass`.

## What the repository does not hold

The program names, the table offsets the generator takes as arguments (`--cb-desc --cb-dims --packed`)
belong to the user's local patch list. A NaN or negative level is refused, and the packing never writes a
NaN or an exponent over 31 (`tests/semantic/test_ambient_pass.py`).
