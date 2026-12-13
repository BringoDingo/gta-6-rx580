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


def floor_lines(levels: tuple[str, str, str] = ("s29", "s30", "s31")) -> list[str]:
    """The body of the pass for one pixel: v16 holds the texel word the title wrote (the light image is an R32_UINT
    image of packed R9G9B9E5 words: the load returns the raw word, which is unpacked here); s22 is the lane mask of pixels the title resolved (its mask image
    is non-zero there; the others it skips and the texel is leftover memory); s28 holds the ceiling (a float) and s29,
    s30 and s31 the level's red, green and blue as floats. The result is the packed word, in v12: the level where the
    title skipped the pixel; else max(texel, level) per channel, a texel above the ceiling counting as garbage.

    Unpacks (mantissa * 2^(exponent - 24)), then as below.

    Takes the larger value per channel (a texel above the ceiling is garbage and becomes the level) and packs it with the shared exponent of the largest (the same rules as e5_pack:
    exponent 0..31, a mantissa that rounds up moves the exponent). Integer operations build the powers of two, so no
    float exponent function is needed.

    `levels` names the registers holding the level's red, green and blue (floats): the user SGPRs s29..s31, or, with
    the crease term (crease_lines), registers of the pixel's own."""
    f = lambda x: f"{f32_bits(x):#x}"
    lr, lg, lb = levels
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
        f"v_max_f32_e32 v20, {lr}, v17",
        f"v_mov_b32_e32 v21, {lr}",
        "v_cmp_lt_f32_e32 vcc_lo, s28, v17",
        "v_cndmask_b32_e32 v17, v20, v21, vcc_lo",
        "v_cndmask_b32_e64 v17, v21, v17, s22",
        f"v_max_f32_e32 v20, {lg}, v18",
        f"v_mov_b32_e32 v21, {lg}",
        "v_cmp_lt_f32_e32 vcc_lo, s28, v18",
        "v_cndmask_b32_e32 v18, v20, v21, vcc_lo",
        "v_cndmask_b32_e64 v18, v21, v18, s22",
        f"v_max_f32_e32 v20, {lb}, v19",
        f"v_mov_b32_e32 v21, {lb}",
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


NEAR_DEFAULT = 0.1               # victory's near plane, in the units its depth is read in
TAN_Y_DEFAULT = 0.45             # tan of half the vertical field of view victory assumes
CREASE_SAMPLES = 12
CREASE_NOISE = (0.06711056, 0.00583715, 52.9829189)
GOLDEN_TURNS = 2.399963 / (2.0 * math.pi)


def crease_reference(depth, x: int, y: int, width: int, height: int, near: float, tan_y: float, strength: float,
                     radius: float) -> float:
    """How open the point at (x, y) is, 1 (open) down to 0 (closed): the depth of 12 points around it, in a spiral of
    pixels whose size follows the point's distance, against the plane through it (victory-rx580's creases, from
    upstream: GPL-3.0-or-later). `depth(x, y)` is the depth image's value. Double precision; crease_lines is the
    same arithmetic in single precision, as the title's own shader language has it."""
    def seen(px, py):
        d = depth(min(max(px, 0), width - 1), min(max(py, 0), height - 1))
        z = min(near / max(d, 1e-7), 1000.0)
        nx = (px + 0.5) / width * 2.0 - 1.0
        ny = (py + 0.5) / height * 2.0 - 1.0
        return (nx * tan_y * width / height * z, -ny * tan_y * z, z)

    sub = lambda a, b: tuple(i - j for i, j in zip(a, b))
    dot = lambda a, b: sum(i * j for i, j in zip(a, b))
    c = seen(x, y)
    l, r, u, d = seen(x - 1, y), seen(x + 1, y), seen(x, y - 1), seen(x, y + 1)
    dx = sub(c, l) if abs(l[2] - c[2]) < abs(r[2] - c[2]) else sub(r, c)
    dy = sub(c, u) if abs(u[2] - c[2]) < abs(d[2] - c[2]) else sub(d, c)
    n = (dy[1] * dx[2] - dy[2] * dx[1], dy[2] * dx[0] - dy[0] * dx[2], dy[0] * dx[1] - dy[1] * dx[0] - 1e-9)
    length = math.sqrt(max(dot(n, n), 1e-30))
    n = tuple(i / length for i in n)
    if dot(n, c) > 0.0:
        n = tuple(-i for i in n)
    px_radius = min(radius * height / (2.0 * tan_y * c[2]), 128.0)
    fract = lambda v: v - math.floor(v)
    noise = fract(CREASE_NOISE[2] * fract(x * CREASE_NOISE[0] + y * CREASE_NOISE[1]))
    if not (px_radius >= 1.5 and c[2] < 400.0):
        return 1.0
    total = 0.0
    for i in range(CREASE_SAMPLES):
        turns = noise + i * GOLDEN_TURNS
        rr = math.sqrt((i + 0.5) / CREASE_SAMPLES) * px_radius
        ox = round_half_even(math.cos(2.0 * math.pi * turns) * rr)
        oy = round_half_even(math.sin(2.0 * math.pi * turns) * rr)
        v = sub(seen(x + ox, y + oy), c)
        vv = dot(v, v)
        over = dot(v, n) - 0.004 * c[2] - 0.005
        total += max(over, 0.0) / math.sqrt(vv + 1e-6) * min(max(1.0 - vv / (radius * radius), 0.0), 1.0)
    return min(max(1.0 - strength * 2.0 * total / CREASE_SAMPLES, 0.0), 1.0)


def round_half_even(v: float) -> int:
    return int(round(v))


def crease_lines() -> list[str]:
    """The creases: leaves in v26, v27 and v28 the level's red, green and blue times how open the pixel is (v2, v3 are
    its coordinates, s16 and s17 the image size as floats, v-registers 40 and up are scratch). The depth image is the
    descriptor in s[56:63] (loaded by listing); s24 holds the near plane, s25 the tangent of half the field of view, s26 the strength and
    s27 the radius in metres, floats the runtime sets on each dispatch; s29..s31 are the level."""
    f = lambda x: f"{f32_bits(x):#x}"
    out: list[str] = [
        "v_cvt_u32_f32_e32 v40, s16",
        "v_add_nc_u32_e32 v40, 0xffffffff, v40",       # width - 1
        "v_cvt_u32_f32_e32 v41, s17",
        "v_add_nc_u32_e32 v41, 0xffffffff, v41",       # height - 1
        "v_rcp_f32_e32 v42, s16",
        "v_mul_f32_e32 v42, 2.0, v42",                  # 2 / width
        "v_rcp_f32_e32 v43, s17",
        "v_mul_f32_e32 v44, s16, v43",
        "v_mul_f32_e32 v43, 2.0, v43",                  # 2 / height
        "v_mul_f32_e32 v44, s25, v44",                  # tan_y * width / height
        "v_mov_b32_e32 v45, s25",
        "v_cvt_f32_u32_e32 v46, v2",
        "v_cvt_f32_u32_e32 v47, v3",
        "v_mul_f32_e32 v48, s27, s27",
        "v_rcp_f32_e32 v48, v48",
        "v_sub_f32_e32 v48, 0, v48",                    # -1 / radius^2
    ]

    def seen(dest: tuple[str, str, str], ix: str, iy: str) -> list[str]:
        x, y, z = dest
        return [
            f"v_max_i32_e32 v50, 0, {ix}",
            "v_min_i32_e32 v50, v40, v50",
            f"v_max_i32_e32 v51, 0, {iy}",
            "v_min_i32_e32 v51, v41, v51",
            "image_load v52, v[50:51], s[56:63] dmask:0x1 dim:SQ_RSRC_IMG_2D unorm",
            "s_waitcnt vmcnt(0)",
            f"v_max_f32_e32 v52, {f(1e-7)}, v52",
            "v_rcp_f32_e32 v52, v52",
            f"v_mul_f32_e32 {z}, s24, v52",
            f"v_min_f32_e32 {z}, {f(1000.0)}, {z}",
            f"v_cvt_f32_i32_e32 {x}, {ix}",
            f"v_add_f32_e32 {x}, 0.5, {x}",
            f"v_fma_f32 {x}, {x}, v42, -1.0",
            f"v_mul_f32_e32 {x}, {x}, v44",
            f"v_mul_f32_e32 {x}, {x}, {z}",
            f"v_cvt_f32_i32_e32 {y}, {iy}",
            f"v_add_f32_e32 {y}, 0.5, {y}",
            f"v_fma_f32 {y}, {y}, v43, -1.0",
            f"v_mul_f32_e32 {y}, {y}, v45",
            f"v_mul_f32_e32 {y}, {y}, {z}",
            f"v_sub_f32_e32 {y}, 0, {y}",
        ]

    c = ("v60", "v61", "v62")
    out += seen(c, "v2", "v3")
    for dest, (dxi, dyi) in ((("v63", "v64", "v65"), (-1, 0)), (("v66", "v67", "v68"), (1, 0)),
                             (("v69", "v70", "v71"), (0, -1)), (("v72", "v73", "v74"), (0, 1))):
        out.append(f"v_add_nc_u32_e32 v53, {dxi & 0xFFFFFFFF:#x}, v2")
        out.append(f"v_add_nc_u32_e32 v54, {dyi & 0xFFFFFFFF:#x}, v3")
        out += seen(dest, "v53", "v54")
    # dx, dy: the difference to the neighbour whose depth is nearer (v78..v80, v81..v83)
    for first, (lo, hi), dst in ((78, (63, 66), 78), (81, (69, 72), 81)):
        out += [
            f"v_sub_f32_e32 v87, v{lo + 2}, v62",
            f"v_sub_f32_e32 v88, v{hi + 2}, v62",
            "v_and_b32_e32 v87, 0x7fffffff, v87",
            "v_and_b32_e32 v88, 0x7fffffff, v88",
            "v_cmp_lt_f32_e32 vcc_lo, v87, v88",
        ]
        for k in range(3):
            out += [
                f"v_sub_f32_e32 v89, v{60 + k}, v{lo + k}",
                f"v_sub_f32_e32 v90, v{hi + k}, v{60 + k}",
                f"v_cndmask_b32_e32 v{dst + k}, v90, v89, vcc_lo",
            ]
    out += [  # n = cross(dy, dx) + (0, 0, -1e-9), normalised, turned to face the eye
        "v_mul_f32_e32 v87, v82, v80",
        "v_mul_f32_e32 v88, v83, v79",
        "v_sub_f32_e32 v75, v87, v88",
        "v_mul_f32_e32 v87, v83, v78",
        "v_mul_f32_e32 v88, v81, v80",
        "v_sub_f32_e32 v76, v87, v88",
        "v_mul_f32_e32 v87, v81, v79",
        "v_mul_f32_e32 v88, v82, v78",
        "v_sub_f32_e32 v77, v87, v88",
        f"v_add_f32_e32 v77, {f(-1e-9)}, v77",
        "v_mul_f32_e32 v87, v75, v75",
        "v_fma_f32 v87, v76, v76, v87",
        "v_fma_f32 v87, v77, v77, v87",
        f"v_max_f32_e32 v87, {f(1e-30)}, v87",
        "v_rsq_f32_e32 v87, v87",
        "v_mul_f32_e32 v75, v75, v87",
        "v_mul_f32_e32 v76, v76, v87",
        "v_mul_f32_e32 v77, v77, v87",
        "v_mul_f32_e32 v87, v75, v60",
        "v_fma_f32 v87, v76, v61, v87",
        "v_fma_f32 v87, v77, v62, v87",
        "v_cmp_lt_f32_e32 vcc_lo, 0, v87",
    ]
    for k in range(3):
        out += [f"v_sub_f32_e32 v88, 0, v{75 + k}", f"v_cndmask_b32_e32 v{75 + k}, v{75 + k}, v88, vcc_lo"]
    out += [  # the dither, and the size in pixels of the radius at this distance
        f"v_mul_f32_e32 v84, {f(CREASE_NOISE[0])}, v46",
        f"v_mul_f32_e32 v87, {f(CREASE_NOISE[1])}, v47",
        "v_add_f32_e32 v84, v84, v87",
        "v_fract_f32_e32 v84, v84",
        f"v_mul_f32_e32 v84, {f(CREASE_NOISE[2])}, v84",
        "v_fract_f32_e32 v84, v84",
        "v_mul_f32_e32 v49, s27, s17",
        "v_mul_f32_e32 v87, 2.0, v45",
        "v_rcp_f32_e32 v87, v87",
        "v_mul_f32_e32 v49, v49, v87",
        "v_rcp_f32_e32 v87, v62",
        "v_mul_f32_e32 v87, v49, v87",
        "v_min_f32_e32 v85, 0x43000000, v87",           # min(.., 128)
        f"v_cmp_le_f32_e32 vcc_lo, {f(1.5)}, v85",
        f"v_cmp_lt_f32_e64 s11, v62, {f(400.0)}",
        "s_and_b32 s11, s11, vcc_lo",
        f"v_mul_f32_e32 v96, {f(0.004)}, v62",
        f"v_add_f32_e32 v96, {f(0.005)}, v96",
        "v_mov_b32_e32 v86, 0",
    ]
    for i in range(CREASE_SAMPLES):
        out += [
            f"v_add_f32_e32 v87, {f(i * GOLDEN_TURNS)}, v84",
            "v_cos_f32_e32 v88, v87",
            "v_sin_f32_e32 v89, v87",
            f"v_mul_f32_e32 v90, {f(math.sqrt((i + 0.5) / CREASE_SAMPLES))}, v85",
            "v_mul_f32_e32 v88, v88, v90",
            "v_mul_f32_e32 v89, v89, v90",
            "v_rndne_f32_e32 v88, v88",
            "v_rndne_f32_e32 v89, v89",
            "v_cvt_i32_f32_e32 v88, v88",
            "v_cvt_i32_f32_e32 v89, v89",
            "v_add_nc_u32_e32 v53, v2, v88",
            "v_add_nc_u32_e32 v54, v3, v89",
        ]
        out += seen(("v91", "v92", "v93"), "v53", "v54")
        out += [
            "v_sub_f32_e32 v91, v91, v60",
            "v_sub_f32_e32 v92, v92, v61",
            "v_sub_f32_e32 v93, v93, v62",
            "v_mul_f32_e32 v94, v91, v91",
            "v_fma_f32 v94, v92, v92, v94",
            "v_fma_f32 v94, v93, v93, v94",
            "v_mul_f32_e32 v95, v91, v75",
            "v_fma_f32 v95, v92, v76, v95",
            "v_fma_f32 v95, v93, v77, v95",
            "v_sub_f32_e32 v95, v95, v96",
            "v_max_f32_e32 v95, 0, v95",
            f"v_add_f32_e32 v97, {f(1e-6)}, v94",
            "v_rsq_f32_e32 v97, v97",
            "v_mul_f32_e32 v97, v97, v95",
            "v_fma_f32 v98, v94, v48, 1.0",
            "v_max_f32_e32 v98, 0, v98",
            "v_min_f32_e32 v98, 1.0, v98",
            "v_fma_f32 v86, v97, v98, v86",
        ]
    out += [
        f"v_mul_f32_e32 v87, s26, {f(2.0 / CREASE_SAMPLES)}",
        "v_mul_f32_e32 v88, v86, v87",
        "v_sub_f32_e32 v88, 1.0, v88",
        "v_max_f32_e32 v88, 0, v88",
        "v_min_f32_e32 v88, 1.0, v88",
        "v_cndmask_b32_e64 v88, 1.0, v88, s11",
        "v_mul_f32_e32 v26, s29, v88",
        "v_mul_f32_e32 v27, s30, v88",
        "v_mul_f32_e32 v28, s31, v88",
    ]
    return out


def listing(cb_desc: int, cb_dims: int, packed_desc: int, mask_desc: int, depth: bool = False,
            depth_format: int = 22) -> str:
    """The instruction lines of the pass: every in-bounds pixel of the image is raised to at least the level.

    The program follows the title's: the second descriptor table is user dword 5 (s5), the workgroup ids are s6 and
    s7, the thread ids v0 and v1, a group is 8x4 threads. The image size comes from the title's own constant buffer
    (a 4-dword descriptor at `cb_desc` of the table, the width and height as its dwords at `cb_dims`). The image is
    the descriptor at `packed_desc`: a packed R9G9B9E5 image (R32_UINT behind it). The title's program skips every pixel
    whose mask is zero (the image at `mask_desc` of its FIRST table, user dword 4, read with the same coordinates), and
    those pixels keep whatever memory held: they get the level. The others are read, raised per channel to the level
    (floor_lines) and written back, so the title's own light, where it is above the level, stays.
    The ceiling is user SGPR s28 and the level s29..s31, floats the runtime sets on each dispatch
    (runtime/src/ambient_level.h), so it changes with no rebuild.

    With `depth` the level is multiplied per pixel by how open the pixel is (crease_lines): corners and the feet of
    walls get less of it. The depth image's descriptor is read at the address in user SGPR s22 (s23 is 0): the runtime
    finds which descriptor of the title's tables is the depth image, so the listing names no offset of it. The title
    reads a depth-stencil image through a T# of its stencil plane (format 5); the listing changes that T#'s format
    field (word 1, bits 28:20) to `depth_format` (22: 32_FLOAT, 7: 16_UNORM), the depth plane, whose view the runtime
    makes for the same image."""
    lines = [
        "s_mov_b32 s8, s5",
        "s_mov_b32 s9, 0",
        f"s_load_dwordx4 s[12:15], s[8:9], {cb_desc:#x}",
        f"s_load_dwordx8 s[40:47], s[8:9], {packed_desc:#x}",
        "s_mov_b32 s20, s4",
        "s_mov_b32 s21, 0",
    ] + (["s_load_dwordx8 s[56:63], s[22:23], 0x0"] if depth else []) + [
        "s_waitcnt lgkmcnt(0)",
    ] + (["s_and_b32 s57, s57, 0xe00fffff", f"s_or_b32 s57, s57, {depth_format << 20:#x}"] if depth else []) + [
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
        f"s_load_dwordx8 s[48:55], s[20:21], {mask_desc:#x}",
        "s_waitcnt lgkmcnt(0)",
        "s_mov_b32 exec_lo, s10",
    ] + (crease_lines() if depth else []) + [
        "image_load v6, v[2:3], s[48:55] dmask:0x1 dim:SQ_RSRC_IMG_2D unorm",
        "image_load v16, v[2:3], s[40:47] dmask:0x1 dim:SQ_RSRC_IMG_2D unorm",
        "s_waitcnt vmcnt(0)",
        "v_cmp_neq_f32_e32 vcc_lo, 0, v6",
        "s_mov_b32 s22, vcc_lo",
    ] + floor_lines(("v26", "v27", "v28") if depth else ("s29", "s30", "s31")) + [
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
    ap.add_argument("--depth", action="store_true", help="read the depth image too: the creases")
    ap.add_argument("--depth-format", type=int, default=22, help="GFX10 format of its depth plane (22: 32_FLOAT)")
    ap.add_argument("--name", default="ambient_pass")
    ap.add_argument("--out", required=True)
    a = ap.parse_args(argv)
    with open(a.out, "w", encoding="utf-8", newline="\n") as f:
        f.write(f"; {a.name}  full-image stand-in pass\n" + listing(a.cb_desc, a.cb_dims, a.packed, a.mask, a.depth, a.depth_format))
    print(f"{a.out}: written (the level comes from user SGPRs s29..s31)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
