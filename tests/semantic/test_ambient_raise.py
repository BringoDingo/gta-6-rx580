"""The stand-in for indirect light (LEONIDA_XLAT_AMBIENT, tools/rdna2spirv.py Gen.ambient_raise).

Two parts. First the arithmetic: the instructions the translator emits for one raised store, run in tests/spirv_interp.py
on zero, a tiny value, a huge one, NaN, infinities, negatives, magenta garbage and an ordinary lit value. Whatever goes
in, what comes out is a finite number, never under the level, never above what the level allows the title's own light.
Second the placement: a synthetic compute program, its container named so the stand-in matches, raises the store whose
descriptor an s_load of the configured offset put in the SGPRs, and no other (a different offset, a descriptor
overwritten after the load, a program with another name, the option off). Standard library only; no game data.
"""
import math
import os
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
TESTS_DIR = os.path.dirname(HERE)
for p in (HERE, TESTS_DIR):
    if p not in sys.path:
        sys.path.insert(0, p)

import unittest  # noqa: E402

import spirv_interp  # noqa: E402
import support  # noqa: E402
from support import rdna2spirv  # noqa: E402

LEVEL = 0.3
TINT = (1.0, 0.98, 0.94)
PART = b"CS_Test_StandIn"
OFFSET = 0x2C0


def f32(x):
    return struct.unpack("<f", struct.pack("<f", x))[0]


def bits(x):
    return struct.unpack("<I", struct.pack("<f", x))[0]


def _gen():
    gen = rdna2spirv.Gen("cs")
    gen.ambient = (LEVEL, PART, OFFSET)
    return gen


def raise_light(rgba):
    """Run Gen.ambient_raise on four input floats in the interpreter; the outputs it computes."""
    gen = _gen()
    inputs = ["%in0", "%in1", "%in2", "%in3"]
    out = gen.ambient_raise(inputs)
    lines = ["%glsl = OpExtInstImport \"GLSL.std.450\"",
             "%void = OpTypeVoid", "%fn_t = OpTypeFunction %void", "%float = OpTypeFloat 32", "%bool = OpTypeBool",
             "%uint = OpTypeInt 32 0", "%c4 = OpConstant %uint 4", "%arr = OpTypeArray %uint %c4",
             "%p_arr = OpTypePointer Function %arr", "%p_f = OpTypePointer Output %float",
             "%vgpr = OpVariable %p_arr Function", "%sgpr = OpVariable %p_arr Function"]
    lines += [f"%in{i} = OpConstant %float {rdna2spirv.float_literal(bits(v))}" for i, v in enumerate(rgba)]
    lines += [f"{name} = OpConstant %float {rdna2spirv.float_literal(b)}" for b, name in gen.fconsts.items()]
    lines += [f"%out_{i} = OpVariable %p_f Output" for i in range(4)]
    lines += ["%main = OpFunction %void None %fn_t", "%entry = OpLabel"]
    lines += [line.strip() for line in gen.body]
    lines += [f"OpStore %out_{i} {o}" for i, o in enumerate(out)]
    lines += ["OpReturn", "OpFunctionEnd"]
    state = spirv_interp.run("\n".join(lines))
    return [state.outputs[f"out_{i}"] for i in range(4)]


FOUND = [f32(LEVEL * t) for t in TINT]
LUMA = (0.2126, 0.7152, 0.0722)
CEILING = max(sum(f * w for f, w in zip(FOUND, LUMA)) * 4.0, 1e-6)       # what the title's own light is held to
NAN = float("nan")
CASES = {
    "zero": (0.0, 0.0, 0.0, 0.0),
    "tiny": (1e-30, 1e-38, 3e-45, 0.0),                # includes a denormal
    "huge": (3e38, 3e38, 3e38, 1.0),
    "max": (65408.0, 65408.0, 65408.0, 1.0),
    "nan": (NAN, NAN, NAN, NAN),
    "nan_one": (NAN, 1.0, 0.5, 0.0),
    "inf": (math.inf, math.inf, math.inf, 0.0),
    "neg_inf": (-math.inf, -math.inf, -math.inf, 0.0),
    "negative": (-1.0, -5.0, -0.1, 0.0),
    "magenta": (0.5, 0.0, 0.5, 0.0),                   # an uninitialised probe: green far under red and blue
    "lit": (2.0, 1.8, 1.5, 0.25),
    "dim": (0.01, 0.01, 0.01, 0.0),
}


def close(got, want, rel=1e-5):
    return all(math.isclose(g, w, rel_tol=rel, abs_tol=1e-9) for g, w in zip(got, want))


class Arithmetic(unittest.TestCase):
    def test_raise_is_finite_and_bounded(self):
        for name, case in sorted(CASES.items()):
            with self.subTest(name):
                r, g, b, a = raise_light(case)
                for c, f in zip((r, g, b), FOUND):
                    self.assertFalse(math.isnan(c) or math.isinf(c), (name, r, g, b))
                    self.assertGreaterEqual(c, f - 1e-7, (name, c, f))     # never under the stand-in
                    self.assertLessEqual(c, max(f, 65408.0), (name, c))    # and inside what an R9G9B9E5 texel holds
                # the fourth component passes through
                self.assertTrue((math.isnan(a) and math.isnan(case[3])) or a == case[3], (name, a))

    def test_values_the_stand_in_replaces_or_keeps(self):
        # No light at all, a NaN, a negative and magenta garbage come out as the stand-in itself.
        for name in ("zero", "tiny", "nan", "negative", "magenta", "dim"):
            self.assertTrue(close(raise_light(CASES[name])[:3], FOUND, 1e-6), name)
        # A lit value stays, held to what the level allows: luma(out) <= luma(found) * 4 (scaled down together).
        r, g, b, _ = raise_light(CASES["lit"])
        self.assertFalse(close((r, g, b), CASES["lit"][:3]))
        self.assertLessEqual(sum(c * w for c, w in zip((r, g, b), LUMA)), CEILING * 1.001 + 1e-6)
        # Light the title already has right, within the bound, is not changed.
        inside = (0.5, 0.45, 0.4, 0.0)
        self.assertLess(sum(c * w for c, w in zip(inside, LUMA)), CEILING)
        self.assertTrue(close(raise_light(inside)[:3], inside[:3]))
        # Infinity is as huge: held to the bound like any very bright value, never infinite.
        r, g, b, _ = raise_light(CASES["inf"])
        self.assertTrue(math.isfinite(r) and r <= max(FOUND[0], 65408.0))


# ---- Placement in a translated program ----

def _program(load_offset=OFFSET, clobber=False, dmask="0x7", extra_after_load=()):
    lines = ["s_mov_b32 s8, s5", "s_mov_b32 s9, 0", f"s_load_dwordx8 s[40:47], s[8:9], {load_offset:#x}",
             "s_waitcnt lgkmcnt(0)"]
    lines += list(extra_after_load)
    if clobber:
        lines.append("s_mov_b32 s41, 0")
    lines += ["v_mov_b32 v2, 0", "v_mov_b32 v3, 0", "v_mov_b32 v12, 0", "v_mov_b32 v13, 0", "v_mov_b32 v14, 0",
              f"image_store v[12:14], v[2:3], s[40:47] dmask:{dmask} dim:SQ_RSRC_IMG_2D unorm", "s_endpgm"]
    return lines


def _fssm_cs(user_sgprs=6, threads=(8, 4, 1)):
    """A minimal compute FSSM container (as tests/semantic/test_active_cache.py builds one)."""
    buf = bytearray(0x160)
    buf[0xD4] = 0x20
    rsrc2 = (user_sgprs & 31) << 1
    struct.pack_into("<IIII", buf, 0x138, rsrc2, threads[0], threads[1], threads[2])
    return bytes(buf)


def _stores(lines, name=b"CS_Test_StandIn_Variant", ambient=(LEVEL, PART, OFFSET)):
    saved = rdna2spirv.AMBIENT
    rdna2spirv.AMBIENT = ambient
    try:
        dxbc = support.STUB_DXBC + name
        spv = support.translate_lines("cs_ambient_probe", lines, dxbc=dxbc, fssm=_fssm_cs())
        gen = rdna2spirv.translate.last_gen
        return gen.ambient_stores, spv
    finally:
        rdna2spirv.AMBIENT = saved


class Unbounded(unittest.TestCase):
    """LEONIDA_XLAT_AMBIENT_MOST=0: the larger of the title's light and the level, nothing more."""

    def setUp(self):
        self.saved = rdna2spirv.AMBIENT_MOST
        rdna2spirv.AMBIENT_MOST = 0.0

    def tearDown(self):
        rdna2spirv.AMBIENT_MOST = self.saved

    def test_lit_value_is_kept(self):
        self.assertTrue(close(raise_light(CASES["lit"])[:3], CASES["lit"][:3]))
        self.assertTrue(close(raise_light(CASES["max"])[:3], CASES["max"][:3]))

    def test_dark_and_bad_values_are_raised_and_finite(self):
        for name, case in CASES.items():
            with self.subTest(name):
                out = raise_light(case)[:3]
                for c, f in zip(out, FOUND):
                    self.assertTrue(math.isfinite(c))
                    self.assertGreaterEqual(c, f - 1e-7)
                    self.assertLessEqual(c, 65408.0)
        for name in ("zero", "nan", "negative", "magenta", "dim"):
            self.assertTrue(close(raise_light(CASES[name])[:3], FOUND, 1e-6), name)


def e5_decode(word):
    """An R9G9B9E5 word as three floats (red 8:0, green 17:9, blue 26:18, exponent 31:27, bias 15, 9 mantissa bits)."""
    scale = 2.0 ** ((word >> 27) - 15 - 9)
    return tuple(((word >> sh) & 0x1FF) * scale for sh in (0, 9, 18))


class Tag(unittest.TestCase):
    """LEONIDA_XLAT_AMBIENT_TAG: green at the float store, blue (a packed word) at the alias, to see which feeds what."""

    def setUp(self):
        self.saved = rdna2spirv.AMBIENT_TAG
        rdna2spirv.AMBIENT_TAG = True

    def tearDown(self):
        rdna2spirv.AMBIENT_TAG = self.saved

    def test_packed_constant_is_pure_blue_30(self):
        self.assertEqual(e5_decode(rdna2spirv.AMBIENT_TAG_PACKED), (0.0, 0.0, 30.0))

    def test_float_store_writes_green_and_alias_store_writes_the_packed_word(self):
        n, spv = _stores(_program())
        self.assertEqual(n, 1)
        self.assertIn(rdna2spirv.float_literal(bits(30.0)), spv)
        lines = _program(load_offset=OFFSET + 0x20)
        lines[-2] = "image_store v[12:15], v[2:3], s[40:47] dmask:0xf dim:SQ_RSRC_IMG_2D unorm"
        n, spv = _stores(lines)
        self.assertEqual(n, 1)
        self.assertIn(str(rdna2spirv.AMBIENT_TAG_PACKED), spv)

    def test_alias_is_left_alone_without_the_tag(self):
        rdna2spirv.AMBIENT_TAG = False
        lines = _program(load_offset=OFFSET + 0x20)
        lines[-2] = "image_store v[12:15], v[2:3], s[40:47] dmask:0xf dim:SQ_RSRC_IMG_2D unorm"
        self.assertEqual(_stores(lines)[0], 0)


class Placement(unittest.TestCase):
    def test_store_of_the_loaded_descriptor_is_raised(self):
        n, spv = _stores(_program())
        self.assertEqual(n, 1)
        self.assertIn("NMax", spv)

    def test_other_offset_is_left_alone(self):
        self.assertEqual(_stores(_program(load_offset=0x2E0))[0], 0)

    def test_descriptor_overwritten_after_the_load_is_left_alone(self):
        self.assertEqual(_stores(_program(clobber=True))[0], 0)

    def test_other_dmask_is_left_alone(self):
        # Only a store of red, green and blue is the light; two channels are another image.
        lines = _program()
        lines[-2] = "image_store v[12:13], v[2:3], s[40:47] dmask:0x3 dim:SQ_RSRC_IMG_2D unorm"
        self.assertEqual(_stores(lines)[0], 0)

    def test_other_program_name_is_left_alone(self):
        self.assertEqual(_stores(_program(), name=b"CS_Something_Else")[0], 0)

    def test_off_by_default(self):
        self.assertEqual(_stores(_program(), ambient=None)[0], 0)


class Config(unittest.TestCase):
    NAMES = ("LEONIDA_XLAT_AMBIENT", "LEONIDA_XLAT_AMBIENT_PROGRAM", "LEONIDA_XLAT_AMBIENT_SLOT")

    def setUp(self):
        self.saved = {k: os.environ.get(k) for k in self.NAMES}

    def tearDown(self):
        for k, v in self.saved.items():
            if v is None:
                os.environ.pop(k, None)
            else:
                os.environ[k] = v

    def test_config_needs_level_name_and_offset(self):
        full = {"LEONIDA_XLAT_AMBIENT": "0.3", "LEONIDA_XLAT_AMBIENT_PROGRAM": "CS_X", "LEONIDA_XLAT_AMBIENT_SLOT": "0x2c0"}
        cases = [(full, (0.3, b"CS_X", 0x2C0)),
                 ({k: v for k, v in full.items() if k != "LEONIDA_XLAT_AMBIENT_SLOT"}, None),
                 ({k: v for k, v in full.items() if k != "LEONIDA_XLAT_AMBIENT_PROGRAM"}, None),
                 ({k: v for k, v in full.items() if k != "LEONIDA_XLAT_AMBIENT"}, None),
                 (dict(full, LEONIDA_XLAT_AMBIENT="nan"), None), (dict(full, LEONIDA_XLAT_AMBIENT="-1"), None),
                 (dict(full, LEONIDA_XLAT_AMBIENT="x"), None), (dict(full, LEONIDA_XLAT_AMBIENT="0"), None)]
        for env, expected in cases:
            with self.subTest(env):
                for k in self.NAMES:
                    os.environ.pop(k, None)
                os.environ.update(env)
                self.assertEqual(rdna2spirv._ambient_config(), expected)


if __name__ == "__main__":
    unittest.main()
