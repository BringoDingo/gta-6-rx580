# Full-image stand-in pass (LEONIDA_AMBIENT_PASS)

A local diagnostic for a card without hardware ray tracing. Where the title's rays find nothing, the program that
resolves the diffuse light of its screen probes leaves parts of the light image dark or holding old memory. A stand-in
writes a constant there.

## How it works

`tools/ambient_pass.py` writes the listing of a small compute program: every in-bounds pixel of the light image gets a
floor: where the title skips a pixel (its mask image is zero there, so the memory holds leftovers) the pixel gets the level; where it resolved the pixel, the texel is read, raised per channel to at least the level (the title's own light stays where it is above it) and stored again packed (R9G9B9E5; the image is R32_UINT-backed, so a float store would write the raw bits of the float into it). `tools/rdna2spirv.py`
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
| `LEONIDA_AMBIENT_PASS_LEVEL` | the level (default 0.15) |
| `LEONIDA_AMBIENT_PASS_LEVEL_FILE` | re-read about every 2 s: one number, the new level (a bad file keeps the old one). With it, captures are also written as `lvl<thousandths>_NNN.ppm` |
| `LEONIDA_AMBIENT_PASS_MASK_OFFSET` | offset (bytes) in the title's FIRST table of its mask image; the host reads it for the census (the pass reads it itself, from the same table) |
| `LEONIDA_AMBIENT_PASS_CEILING` | a resolved texel above this is garbage, not light, and becomes the level (default 1000; a safety net) |
| `LEONIDA_AMBIENT_PASS_TINT` | `r,g,b` the level is multiplied by (default `1,0.98,0.94`) |

The level times the tint is pushed to the pass as three floats in user SGPRs 29..31 on each dispatch (`runtime/src/ambient_level.h`),
so a new level needs no rebuild. The arithmetic of the pass is checked offline against the packing (`tests/semantic/test_ambient_pass.py`).

The pass costs show in the GPU profile as `ambient-pass`.

## What the repository does not hold

The program names, the table offsets the generator takes as arguments (`--cb-desc --cb-dims --packed`)
belong to the user's local patch list. A NaN or negative level is refused, and the packing never writes a
NaN or an exponent over 31 (`tests/semantic/test_ambient_pass.py`).

## What the pass did, counted

On sampled runs (every 150th, at most 40) the runtime reads a 48x27 grid of points of the light image right before and
right after the pass, with the mask at the same points, and logs once the submission holding the copies has completed:
the points the title skipped (filled with the level), the points over the ceiling, the points raised to the floor, the
points kept as the title wrote them, how many hold exponent 31 (a sign of leftover junk), and the points where the pass's
result differs from the expected value. Values are compared as values, not bits: R9G9B9E5 can hold one colour in more
than one word. The counts are a sample, not every pixel.
