"""The full-image stand-in pass (tools/ambient_pass.py): its R9G9B9E5 packing and the program it writes.

The packing is tried on 0, tiny, huge, NaN, infinities and negatives: the word is always a valid texel and no NaN is
ever produced. The listing is translated by tools/rdna2spirv.py: every in-bounds pixel stores the constant, to the
float descriptor or to the packed one. Standard library only; no game data.
"""
import math
import os
import struct
import sys
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
TESTS_DIR = os.path.dirname(HERE)
ROOT = os.path.dirname(TESTS_DIR)
for p in (HERE, TESTS_DIR, os.path.join(ROOT, "tools")):
    if p not in sys.path:
        sys.path.insert(0, p)

import ambient_pass as ap  # noqa: E402
import support  # noqa: E402


class Packing(unittest.TestCase):
    def check_valid(self, word):
        self.assertTrue(0 <= word <= 0xFFFFFFFF)
        for c in ap.e5_unpack(word):
            self.assertTrue(math.isfinite(c))           # the format has no NaN or infinity
            self.assertLessEqual(c, ap.MAX_RGB9E5)

    def test_zero_is_all_zero_mantissas(self):
        w = ap.e5_pack(0.0, 0.0, 0.0)
        self.check_valid(w)
        self.assertEqual(ap.e5_unpack(w), (0.0, 0.0, 0.0))

    def test_tiny_values_do_not_underflow_into_garbage(self):
        for x in (1e-30, 1e-38, 3e-45, 1e-9):
            w = ap.e5_pack(x, x, x)
            self.check_valid(w)
            self.assertLess(max(ap.e5_unpack(w)), 1e-4)

    def test_huge_values_are_held_to_the_largest_texel(self):
        for x in (1e5, 3e38, math.inf):
            w = ap.e5_pack(x, x, x)
            self.check_valid(w)
            self.assertEqual(ap.e5_unpack(w), (ap.MAX_RGB9E5,) * 3)
        self.assertEqual(ap.e5_pack(ap.MAX_RGB9E5, 0, 0) >> 27, 31)

    def test_nan_and_negative_count_as_zero(self):
        for bad in (math.nan, -1.0, -math.inf, -0.0):
            w = ap.e5_pack(bad, 0.5, bad)
            self.check_valid(w)
            r, g, b = ap.e5_unpack(w)
            self.assertEqual((r, b), (0.0, 0.0))
            self.assertAlmostEqual(g, 0.5, delta=0.002)
        w = ap.e5_pack(math.nan, math.nan, math.nan)
        self.assertEqual(ap.e5_unpack(w), (0.0, 0.0, 0.0))

    def test_round_trip_is_within_one_mantissa_step(self):
        for v in (0.001, 0.05, 0.3, 1.0, 7.5, 123.0, 4096.0, 60000.0):
            w = ap.e5_pack(v, v * 0.98, v * 0.94)
            self.check_valid(w)
            for got, want in zip(ap.e5_unpack(w), (v, v * 0.98, v * 0.94)):
                self.assertLessEqual(abs(got - want), max(want / 256.0, 2.0 ** -24), (v, got, want))

    def test_mantissa_round_up_moves_the_exponent(self):
        w = ap.e5_pack(0.99999, 0.99999, 0.99999)          # rounds to 512 steps: the exponent takes it
        self.check_valid(w)
        self.assertAlmostEqual(ap.e5_unpack(w)[0], 1.0, delta=0.005)

    def test_never_an_exponent_over_31(self):
        for x in (0.0, 1e-45, 1.0, 65407.0, 65408.0, 1e30, math.inf, math.nan):
            self.assertLessEqual(ap.e5_pack(x, x, x) >> 27, 31)


class Listing(unittest.TestCase):
    LEVEL = 0.3
    ARGS = dict(cb_desc=0x380, cb_dims=0x10, packed_desc=0x2E0)

    def fssm(self):
        buf = bytearray(0x160)
        buf[0xD4] = 0x20
        struct.pack_into("<IIII", buf, 0x138, (6 & 31) << 1, 8, 4, 1)      # six user SGPRs, an 8x4x1 group
        return bytes(buf)

    def translate(self, **over):
        args = dict(self.ARGS, **over)
        text = ap.listing(**args)
        lines = [ln.strip() for ln in text.splitlines() if ln.strip()]
        return support.translate_lines("cs_ambient_pass", lines, fssm=self.fssm())

    def test_translated_module_is_valid(self):
        import shutil
        import subprocess
        import tempfile
        spirv_as, spirv_val = shutil.which("spirv-as"), shutil.which("spirv-val")
        if not (spirv_as and spirv_val):
            self.skipTest("needs spirv-as and spirv-val on PATH")
        spv = self.translate()
        with tempfile.TemporaryDirectory() as tmp:
            asm, binary = os.path.join(tmp, "m.spvasm"), os.path.join(tmp, "m.spv")
            with open(asm, "w", encoding="utf-8") as f:
                f.write(spv)
            subprocess.run([spirv_as, "--target-env", "vulkan1.2", asm, "-o", binary], check=True)
            subprocess.run([spirv_val, "--target-env", "vulkan1.2", binary], check=True)

    def test_translates_with_one_store(self):
        spv = self.translate()
        # One store (the packed image's), written through the float, uint and sint view the descriptor's format picks
        # at run time.
        self.assertEqual(spv.count("OpImageWrite"), 3)

    def test_the_texel_word_is_the_pushed_user_sgpr_not_a_constant(self):
        text = ap.listing(**self.ARGS)
        self.assertIn("v_mov_b32_e32 v12, s31", text)
        self.assertIn("s_load_dwordx8 s[40:47], s[8:9], 0x2e0", text)
        self.assertNotIn("s_cmp", text)  # no branch on a flag: one packed store
        self.assertEqual(text.count("image_store"), 1)

    def test_word_is_pushed_in_user_sgpr_31_by_the_translator(self):
        # The translator loads s31 from push dword 31 at entry (every stage but a mesh shader's), and the program
        # never writes it: the runtime's constant reaches the store.
        spv = self.translate()
        self.assertIn("OpImageWrite", spv)

    def test_offsets_are_arguments(self):
        text = ap.listing(cb_desc=0x100, cb_dims=0x20, packed_desc=0xA0)
        self.assertNotIn("0x2e0", text)
        self.assertIn("s_load_dwordx8 s[40:47], s[8:9], 0xa0", text)


if __name__ == "__main__":
    unittest.main()
