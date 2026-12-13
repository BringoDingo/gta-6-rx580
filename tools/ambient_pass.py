#!/usr/bin/env python3
"""A full-image pass for the indirect-light stand-in (LEONIDA_AMBIENT_PASS in docs/rx580/AMBIENT_PASS.md).

The runtime dispatches the compute program this tool writes right after a title program that resolves light into an
image, and raises every pixel of that image to at least a level (an R9G9B9E5 texel, read, raised per channel, stored packed). The program is an ordinary translated compute shader: it reads its descriptors from the same two descriptor
tables the title's program reads, so no descriptor is decoded on the host.

The title's own numbers (which table offset holds which descriptor, where its constant buffer keeps the image size)
are arguments, never constants of this file: they belong to the user's local patch list, not to the repository.

    python -I tools/ambient_pass.py --cb-desc 0x.. --cb-dims 0x.. --packed 0x.. --mask 0x.. \
        --out listing.s

writes the listing; tools/rdna2spirv.py translates it like any other program (the user data layout, workgroup size
and registers of the program it follows, which it copies). Standard library only; no game data.
"""
from __future__ import annotations

import argparse
import math
import struct
import sys

TINT = (1.0, 0.98, 0.94)         # the warm white the constant is shaded with
MAX_RGB9E5 = 65408.0             # the largest value an R9G9B9E5 texel holds: 511 / 512 * 2^16


def e5_pack(r: float, g: float, b: float) -> int:
    """Three floats as an R9G9B9E5 word (red 8:0, green 17:9, blue 26:18, exponent 31:27, bias 15, 9-bit mantissas).

    A NaN counts as 0, a negative as 0 and anything over the format's largest value as that value, so the result is
    always a valid texel: never an exponent over 31, never a NaN pattern (the format has none)."""
    def clean(x: float) -> float:
        if math.isnan(x) or x <= 0.0:
            return 0.0
        return min(x, MAX_RGB9E5)

    r, g, b = clean(r), clean(g), clean(b)
    top = max(r, g, b)
    # The shared exponent: floor(log2(top)) + 16, held to 0..31 (log2 of 0 would be -inf: top has a floor).
    e = min(max(int(math.floor(math.log2(max(top, 1e-9)))) + 16, 0), 31)
    scale = 2.0 ** (24 - e)
    if top * scale >= 511.5:                       # the largest mantissa rounds up: the next exponent
        e = min(e + 1, 31)
        scale = 2.0 ** (24 - e)
    m = [min(int(c * scale + 0.5), 511) for c in (r, g, b)]
    return m[0] | (m[1] << 9) | (m[2] << 18) | (e << 27)


def e5_unpack(word: int) -> tuple[float, float, float]:
    """The three floats of an R9G9B9E5 word."""
    scale = 2.0 ** ((word >> 27) - 24)
    return tuple(((word >> shift) & 0x1FF) * scale for shift in (0, 9, 18))


def f32_bits(x: float) -> int:
    return struct.unpack("<I", struct.pack("<f", x))[0]


def floor_lines() -> list[str]:
    """The body of the pass for one pixel: v16 holds the texel word the title wrote (the light image is an R32_UINT
    image of packed R9G9B9E5 words: the load returns the raw word, which is unpacked here); s22 is the lane mask of pixels the title resolved (its mask image
    is non-zero there; the others it skips and the texel is leftover memory); s28 holds the ceiling (a float) and s29,
    s30 and s31 the level's red, green and blue as floats. The result is the packed word, in v12: the level where the
    title skipped the pixel; else max(texel, level) per channel, a texel above the ceiling counting as garbage.

    Unpacks (mantissa * 2^(exponent - 24)), then as below.

    Takes the larger value per channel (a texel above the ceiling is garbage and becomes the level) and packs it with the shared exponent of the largest (the same rules as e5_pack:
    exponent 0..31, a mantissa that rounds up moves the exponent). Integer operations build the powers of two, so no
    float exponent function is needed."""
    f = lambda x: f"{f32_bits(x):#x}"
    return [
        "v_and_b32_e32 v17, 0x1ff, v16",
        "v_bfe_u32 v18, v16, 9, 9",
        "v_bfe_u32 v19, v16, 18, 9",
        "v_lshrrev_b32_e32 v20, 27, v16",
        "v_add_nc_u32_e32 v20, 103, v20",             # (exponent - 24) + 127
        "v_lshlrev_b32_e32 v20, 23, v20",             # 2^(exponent - 24)
        "v_cvt_f32_u32_e32 v17, v17",
        "v_cvt_f32_u32_e32 v18, v18",
        "v_cvt_f32_u32_e32 v19, v19",
        "v_mul_f32_e32 v17, v17, v20",
        "v_mul_f32_e32 v18, v18, v20",
        "v_mul_f32_e32 v19, v19, v20",
        # a texel above the ceiling (s28) is not light but garbage: it becomes the level; else the larger of the two
        "v_max_f32_e32 v20, s29, v17",
        "v_mov_b32_e32 v21, s29",
        "v_cmp_lt_f32_e32 vcc_lo, s28, v17",
        "v_cndmask_b32_e32 v17, v20, v21, vcc_lo",
        "v_cndmask_b32_e64 v17, v21, v17, s22",
        "v_max_f32_e32 v20, s30, v18",
        "v_mov_b32_e32 v21, s30",
        "v_cmp_lt_f32_e32 vcc_lo, s28, v18",
        "v_cndmask_b32_e32 v18, v20, v21, vcc_lo",
        "v_cndmask_b32_e64 v18, v21, v18, s22",
        "v_max_f32_e32 v20, s31, v19",
        "v_mov_b32_e32 v21, s31",
        "v_cmp_lt_f32_e32 vcc_lo, s28, v19",
        "v_cndmask_b32_e32 v19, v20, v21, vcc_lo",
        "v_cndmask_b32_e64 v19, v21, v19, s22",
        f"v_min_f32_e32 v17, {f(MAX_RGB9E5)}, v17",
        f"v_min_f32_e32 v18, {f(MAX_RGB9E5)}, v18",
        f"v_min_f32_e32 v19, {f(MAX_RGB9E5)}, v19",
        "v_max_f32_e32 v21, v17, v18",
        "v_max_f32_e32 v21, v21, v19",                # the largest channel
        "v_lshrrev_b32_e32 v22, 23, v21",             # its biased exponent: floor(log2) + 127
        "v_add_nc_u32_e32 v22, 0xffffff91, v22",      # - 127 + 16, the shared exponent
        "v_max_i32_e32 v22, 0, v22",
        "v_min_i32_e32 v22, 31, v22",
        "v_sub_nc_u32_e32 v23, 151, v22",
        "v_lshlrev_b32_e32 v23, 23, v23",             # 2^(24 - exponent)
        "v_mul_f32_e32 v24, v21, v23",
        f"v_cmp_le_f32_e32 vcc_lo, {f(511.5)}, v24",  # the largest mantissa would round up past 511
        "v_add_nc_u32_e32 v25, 1, v22",
        "v_min_i32_e32 v25, 31, v25",
        "v_cndmask_b32_e32 v22, v22, v25, vcc_lo",
        "v_sub_nc_u32_e32 v23, 151, v22",
        "v_lshlrev_b32_e32 v23, 23, v23",
        "v_mul_f32_e32 v17, v17, v23",
        "v_mul_f32_e32 v18, v18, v23",
        "v_mul_f32_e32 v19, v19, v23",
        "v_add_f32_e32 v17, 0.5, v17",
        "v_add_f32_e32 v18, 0.5, v18",
        "v_add_f32_e32 v19, 0.5, v19",
        "v_cvt_u32_f32_e32 v17, v17",
        "v_cvt_u32_f32_e32 v18, v18",
        "v_cvt_u32_f32_e32 v19, v19",
        "v_min_u32_e32 v17, 511, v17",
        "v_min_u32_e32 v18, 511, v18",
        "v_min_u32_e32 v19, 511, v19",
        "v_lshlrev_b32_e32 v18, 9, v18",
        "v_lshlrev_b32_e32 v19, 18, v19",
        "v_lshlrev_b32_e32 v22, 27, v22",
        "v_or_b32_e32 v12, v17, v18",
        "v_or_b32_e32 v12, v12, v19",
        "v_or_b32_e32 v12, v12, v22",
    ]


def listing(cb_desc: int, cb_dims: int, packed_desc: int, mask_desc: int) -> str:
    """The instruction lines of the pass: every in-bounds pixel of the image is raised to at least the level.

    The program follows the title's: the second descriptor table is user dword 5 (s5), the workgroup ids are s6 and
    s7, the thread ids v0 and v1, a group is 8x4 threads. The image size comes from the title's own constant buffer
    (a 4-dword descriptor at `cb_desc` of the table, the width and height as its dwords at `cb_dims`). The image is
    the descriptor at `packed_desc`: a packed R9G9B9E5 image (R32_UINT behind it). The title's program skips every pixel
    whose mask is zero (the image at `mask_desc` of its FIRST table, user dword 4, read with the same coordinates), and
    those pixels keep whatever memory held: they get the level. The others are read, raised per channel to the level
    (floor_lines) and written back, so the title's own light, where it is above the level, stays.
    The ceiling is user SGPR s28 and the level s29..s31, floats the runtime sets on each dispatch
    (runtime/src/ambient_level.h), so it changes with no rebuild."""
    lines = [
        "s_mov_b32 s8, s5",
        "s_mov_b32 s9, 0",
        f"s_load_dwordx4 s[12:15], s[8:9], {cb_desc:#x}",
        f"s_load_dwordx8 s[40:47], s[8:9], {packed_desc:#x}",
        "s_waitcnt lgkmcnt(0)",
        f"s_buffer_load_dwordx4 s[16:19], s[12:15], {cb_dims:#x}",
        "v_lshl_add_u32 v2, s6, 3, v0",
        "v_lshl_add_u32 v3, s7, 2, v1",
        "v_cvt_f32_u32_e32 v1, v2",
        "v_cvt_f32_u32_e32 v0, v3",
        "s_waitcnt lgkmcnt(0)",
        "v_add_f32_e64 v4, s17, -1.0",
        "v_add_f32_e64 v5, s16, -1.0",
        "v_cmp_lt_f32_e64 s10, v4, v0",
        "v_cmp_lt_f32_e32 vcc_lo, v5, v1",
        "s_nor_b32 s10, vcc_lo, s10",
        "s_and_b32 s10, s10, exec_lo",
        "s_mov_b32 s20, s4",
        "s_mov_b32 s21, 0",
        f"s_load_dwordx8 s[48:55], s[20:21], {mask_desc:#x}",
        "s_waitcnt lgkmcnt(0)",
        "s_mov_b32 exec_lo, s10",
        "image_load v6, v[2:3], s[48:55] dmask:0x1 dim:SQ_RSRC_IMG_2D unorm",
        "image_load v16, v[2:3], s[40:47] dmask:0x1 dim:SQ_RSRC_IMG_2D unorm",
        "s_waitcnt vmcnt(0)",
        "v_cmp_neq_f32_e32 vcc_lo, 0, v6",
        "s_mov_b32 s22, vcc_lo",
    ] + floor_lines() + [
        "v_mov_b32_e32 v13, v12",
        "v_mov_b32_e32 v14, v12",
        "v_mov_b32_e32 v15, v12",
        "image_store v[12:15], v[2:3], s[40:47] dmask:0xf dim:SQ_RSRC_IMG_2D unorm",
        "s_endpgm",
    ]
    return "".join("\t" + ln + "\n" for ln in lines)


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    for name in ("cb-desc", "cb-dims", "packed", "mask"):
        ap.add_argument("--" + name, type=lambda s: int(s, 0), required=True)
    ap.add_argument("--name", default="ambient_pass")
    ap.add_argument("--out", required=True)
    a = ap.parse_args(argv)
    with open(a.out, "w", encoding="utf-8", newline="\n") as f:
        f.write(f"; {a.name}  full-image stand-in pass\n" + listing(a.cb_desc, a.cb_dims, a.packed, a.mask))
    print(f"{a.out}: written (the level comes from user SGPRs s29..s31)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
