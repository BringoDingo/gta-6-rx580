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
    ARGS = dict(cb_desc=0x380, cb_dims=0x10, packed_desc=0x2E0, mask_desc=0xAC0)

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

    def test_translates_with_one_store_view_set(self):
        spv = self.translate()
        # One store (the packed image's), written through the float, uint and sint view the descriptor's format picks
        # at run time.
        self.assertEqual(spv.count("OpImageWrite"), 3)

    def test_reads_the_image_then_writes_it_with_the_level_as_a_floor(self):
        text = ap.listing(**self.ARGS)
        self.assertIn("image_load v16, v[2:3], s[40:47] dmask:0x1", text)
        self.assertEqual(text.count("image_store"), 1)
        self.assertLess(text.index("image_load"), text.index("image_store"))
        self.assertIn("s_load_dwordx8 s[40:47], s[8:9], 0x2e0", text)
        self.assertNotIn("s_cmp", text)  # no branch on a flag: one packed store
        # the level is the three SGPRs the runtime pushes
        for r in ("s29", "s30", "s31"):
            self.assertIn(r + ",", text)

    def test_translates_with_a_load_and_a_store(self):
        spv = self.translate()
        self.assertIn("OpImageFetch", spv)  # a load of the image, the title's way
        self.assertEqual(spv.count("OpImageWrite"), 3)

    def test_offsets_are_arguments(self):
        text = ap.listing(cb_desc=0x100, cb_dims=0x20, packed_desc=0xA0, mask_desc=0x40)
        self.assertNotIn("0x2e0", text)
        self.assertIn("s_load_dwordx8 s[40:47], s[8:9], 0xa0", text)


class FloorArithmetic(unittest.TestCase):
    """The per-pixel arithmetic of the listing (ambient_pass.floor_lines), run by a small interpreter of the few
    instructions it uses, against e5_unpack / e5_pack: max(texel, level) per channel, packed again."""

    @staticmethod
    def f32(x):
        return struct.unpack("<f", struct.pack("<f", x))[0]

    def run_lines(self, word, level, ceiling=1.0e9, resolved=True):
        import re
        reg = {"vcc_lo": 0}
        reg["s28"] = ap.f32_bits(ceiling)
        reg["s22"] = 1 if resolved else 0
        for i, v in enumerate(level):
            reg[f"s{29 + i}"] = ap.f32_bits(v)
        reg["v16"] = word   # the image is R32_UINT: the load returns the raw word

        def val(tok):
            if tok in reg:
                return reg[tok]
            if tok == "0.5":
                return ap.f32_bits(0.5)
            return int(tok, 0) & 0xFFFFFFFF

        fl = lambda b: struct.unpack("<f", struct.pack("<I", b & 0xFFFFFFFF))[0]
        sg = lambda b: b - (1 << 32) if b & 0x80000000 else b
        for line in ap.floor_lines():
            op, args = line.split(None, 1)
            a = [x.strip() for x in args.split(",")]
            op = op.replace("_e32", "").replace("_e64", "")
            d, s = a[0], [val(x) for x in a[1:]]
            if op == "v_and_b32": r = s[0] & s[1]
            elif op == "v_bfe_u32": r = (s[0] >> s[1]) & ((1 << s[2]) - 1)
            elif op == "v_lshrrev_b32": r = s[1] >> s[0]
            elif op == "v_lshlrev_b32": r = (s[1] << s[0]) & 0xFFFFFFFF
            elif op == "v_add_nc_u32": r = (s[0] + s[1]) & 0xFFFFFFFF
            elif op == "v_sub_nc_u32": r = (s[0] - s[1]) & 0xFFFFFFFF
            elif op == "v_cvt_f32_u32": r = ap.f32_bits(float(s[0]))
            elif op == "v_cvt_u32_f32": r = int(fl(s[0])) & 0xFFFFFFFF
            elif op == "v_mul_f32": r = ap.f32_bits(self.f32(fl(s[0]) * fl(s[1])))
            elif op == "v_add_f32": r = ap.f32_bits(self.f32(fl(s[0]) + fl(s[1])))
            elif op == "v_max_f32": r = ap.f32_bits(max(fl(s[0]), fl(s[1])))
            elif op == "v_min_f32": r = ap.f32_bits(min(fl(s[0]), fl(s[1])))
            elif op == "v_max_i32": r = max(sg(s[0]), sg(s[1])) & 0xFFFFFFFF
            elif op == "v_min_i32": r = min(sg(s[0]), sg(s[1])) & 0xFFFFFFFF
            elif op == "v_min_u32": r = min(s[0], s[1])
            elif op == "v_or_b32": r = s[0] | s[1]
            elif op == "v_mov_b32": r = s[0]
            elif op == "v_cmp_lt_f32":
                reg["vcc_lo"] = 1 if fl(s[0]) < fl(s[1]) else 0
                continue
            elif op == "v_cmp_le_f32":
                reg["vcc_lo"] = 1 if fl(s[0]) <= fl(s[1]) else 0
                continue
            elif op == "v_cndmask_b32":
                r = s[1] if (reg[a[3]] if len(a) > 3 else reg["vcc_lo"]) else s[0]
            else:
                self.fail("the interpreter does not know " + op)
            reg[d] = r & 0xFFFFFFFF
        return reg["v12"]

    def expect(self, word, level, ceiling=1.0e9, resolved=True):
        got = self.run_lines(word, level, ceiling, resolved)
        if not resolved:
            want = ap.e5_pack(*(self.f32(l) for l in level))
            self.assertEqual(got, want)
            return got
        old = ap.e5_unpack(word)
        want = ap.e5_pack(*((self.f32(l) if o > ceiling else max(o, self.f32(l))) for o, l in zip(old, level)))
        self.assertEqual(got, want, f"word {word:#010x} level {level}: {got:#010x} != {want:#010x}")
        return got

    def test_dark_texels_are_lifted_to_the_level(self):
        level = (0.3, 0.294, 0.282)
        for word in (0, 0x00000001, 0x08020100, 0x0c000000):
            got = self.expect(word, level)
            for g, l in zip(ap.e5_unpack(got), level):
                self.assertAlmostEqual(g, l, delta=l * 0.01)

    def test_bright_texels_keep_their_light(self):
        level = (0.3, 0.294, 0.282)
        word = ap.e5_pack(5.0, 3.0, 1.0)
        self.assertEqual(self.run_lines(word, level), word)
        word = ap.e5_pack(200.0, 100.0, 50.0)
        self.assertEqual(self.run_lines(word, level), word)

    def test_a_mixed_texel_raises_only_the_dark_channels(self):
        level = (1.0, 1.0, 1.0)
        got = ap.e5_unpack(self.expect(ap.e5_pack(4.0, 0.1, 2.0), level))
        self.assertAlmostEqual(got[0], 4.0, delta=0.05)
        self.assertAlmostEqual(got[1], 1.0, delta=0.01)
        self.assertAlmostEqual(got[2], 2.0, delta=0.02)

    def test_many_words_and_levels(self):
        import random
        rng = random.Random(7)
        levels = [(0.1, 0.098, 0.094), (0.3, 0.294, 0.282), (1.0, 0.98, 0.94), (3.0, 2.94, 2.82), (30.0, 30.0, 30.0)]
        words = [0, 0xFFFFFFFF, 0x7FFFFFFF, 0xF8000000, 0x07FFFFFF, 0x00000001, ap.e5_pack(65408, 65408, 65408)]
        words += [rng.getrandbits(32) for _ in range(400)]
        for w in words:
            for lv in levels:
                self.expect(w, lv)

    def test_a_texel_above_the_ceiling_is_garbage_and_becomes_the_level(self):
        level = (0.3, 0.294, 0.282)
        got = ap.e5_unpack(self.expect(0xF80001FF, level, ceiling=1000.0))
        for g, l in zip(got, level):
            self.assertAlmostEqual(g, l, delta=l * 0.01)
        # one channel over: the shared exponent leaves the others no precision (they decode as 0), so all three
        # come out as the level
        word = ap.e5_pack(50000.0, 2.0, 1.0)
        got = ap.e5_unpack(self.expect(word, level, ceiling=1000.0))
        self.assertAlmostEqual(got[0], 0.3, delta=0.01)
        self.assertAlmostEqual(got[1], 0.294, delta=0.01)
        # at or below the ceiling it stays
        self.assertEqual(self.run_lines(ap.e5_pack(900.0, 900.0, 900.0), level, 1000.0), ap.e5_pack(900.0, 900.0, 900.0))

    def test_a_skipped_pixel_gets_the_level_whatever_it_holds(self):
        level = (0.3, 0.294, 0.282)
        want = ap.e5_pack(*level)
        for word in (0, 0xF80001FF, 0xFFFFFFFF, ap.e5_pack(5.0, 3.0, 1.0), 0x12345678):
            self.assertEqual(self.expect(word, level, ceiling=1000.0, resolved=False), want)

    def test_a_resolved_pixel_keeps_its_light(self):
        level = (0.3, 0.294, 0.282)
        word = ap.e5_pack(5.0, 3.0, 1.0)
        self.assertEqual(self.run_lines(word, level, 1000.0, resolved=True), word)

    def test_the_largest_texel_stays_valid(self):
        got = self.run_lines(0xFFFFFFFF, (1000.0, 1000.0, 1000.0), 1.0e9)
        self.assertLessEqual(got >> 27, 31)
        self.assertEqual(got, 0xFFFFFFFF)  # already at the format's largest value

    def test_a_resolved_texel_above_the_level_is_kept_value_for_value(self):
        # The census's check: the decoded value of the result equals the decoded value of the title's word wherever the
        # word is above the level (compared by value: a word may be packed with a different, non-canonical exponent).
        level = (0.15, 0.147, 0.141)
        for word in (ap.e5_pack(2.0, 1.5, 1.0), ap.e5_pack(0.5, 0.4, 0.3), 0x04000000 | (300 << 18) | (300 << 9) | 300,
                     0x78000000 | 0x1FF):
            got = ap.e5_unpack(self.run_lines(word, level, 1000.0))
            old = ap.e5_unpack(word)
            for g, o, l in zip(got, old, level):
                if o > l and o <= 1000.0:
                    self.assertAlmostEqual(g, o, delta=o * 0.004 + 1e-9)

    def test_is_listed_in_the_pass(self):
        text = ap.listing(cb_desc=0x380, cb_dims=0x10, packed_desc=0x2E0, mask_desc=0xAC0)
        for line in ap.floor_lines():
            self.assertIn(line, text)


if __name__ == "__main__":
    unittest.main()
