"""tools/rdna2spirv.py --f32-denorm-flush: the module declares DenormFlushToZero 32 and the explicit f32 flushes
(flush_f32: |x| < 2^-126 -> a zero of x's sign) are left out, so the driver flushes in the ALU instead.

The game runs with MODE denorm32 = 0. The translator writes the flush out where the result depends on it (the legacy
multiplies among others); plain f32 ops are left to the driver. spirv_mini_interp models DenormFlushToZero 32 as
flushing the f32 operands and result of arithmetic, compares and conversions (data and sign moves untouched), which
is what a driver may do. That is exact only on a driver that already runs f32 flushed (AMD's RX 580 driver does:
FloatMode 192 with and without the mode); RDNA2 keeps denormals in some ops under the game's MODE (v_div_fmas_f32
inputs), and the tests that pin those fail with the switch on by design.

  * The legacy forms, with omod and clamp (the rows of test_valu_mul_legacy_denorm.py and more): the switch-on
    module gives the same bits as the switch-off one, which flushes explicitly.
  * Plain f32 arithmetic (mul, add, sub, min, max, mad, fma): the switch-on module gives the switch-off module's
    result for the flushed operands, flushed (the interpreter's model of the mode).
  * Controls: the mode changes what the interpreter computes (so the equalities are not vacuous), a move keeps a
    denormal, and the switch leaves no |x| < 2^-126 compare in a legacy multiply but its two zero tests.
"""
import os
import sys
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import support  # noqa: E402
import spirv_mini_interp as si  # noqa: E402

rdna2spirv = support.rdna2spirv

MODE = "OpExecutionMode %main DenormFlushToZero 32"
CAP = "OpCapability DenormFlushToZero"

DENORMALS = [0x00000001, 0x80000001, 0x007FFFFF, 0x807FFFFF, 0x00400000]
NORMALS = [0x00800000, 0x80800000, 0x3F000000, 0x3F800000, 0xBF800000, 0x4B800000, 0x40400000]
SPECIALS = [0x00000000, 0x80000000, 0x7F800000, 0xFF800000, 0x7FC00000, 0xFFC00000]


def translate(lines, ftz):
    old = rdna2spirv.F32_DENORM_FLUSH
    rdna2spirv.F32_DENORM_FLUSH = ftz
    try:
        return support.translate_lines("ps_f32_denorm_flush", lines + ["exp mrt0 v2, v2, v2, v2 done vm",
                                                                       "s_endpgm"])
    finally:
        rdna2spirv.F32_DENORM_FLUSH = old


def binary(ins, a, b, c=None, mods=""):
    lines = [f"v_mov_b32 v0, {a:#x}", f"v_mov_b32 v1, {b:#x}"]
    if c is not None:
        lines.append(f"v_mov_b32 v3, {c:#x}")
    if ins.startswith("v_mac"):
        lines += ["v_mov_b32 v2, v3", f"{ins} v2, v0, v1{(' ' + mods) if mods else ''}"]
    elif c is not None:
        lines.append(f"{ins} v2, v0, v1, v3{(' ' + mods) if mods else ''}")
    else:
        lines.append(f"{ins} v2, v0, v1{(' ' + mods) if mods else ''}")
    return lines


def word(spv):
    return support.mrt0_words(spv)[0]


def ftz_word(w):
    """A binary32 word with a denormal replaced by a zero of its sign."""
    return w & 0x80000000 if (w & 0x7F800000) == 0 else w


class F32DenormFlushTests(unittest.TestCase):
    def same_bits(self, lines):
        off, on = translate(lines, False), translate(lines, True)
        self.assertIn(MODE, on)
        self.assertNotIn(MODE, off)
        self.assertEqual(f"{word(on):#010x}", f"{word(off):#010x}", "\n".join(lines))

    def test_legacy_multiply_rows(self):
        for a, b in [(0x00000001, 0x4B800000), (0x7F800000, 0x807FFFFF), (0xFF800000, 0x007FFFFF),
                     (0x80000001, 0xFFC00000), (0x00800000, 0x3F000000), (0x80800000, 0x3F000000),
                     (0x80800000, 0x3F800000), (0x00000000, 0x7F800000), (0x80000000, 0xFF800000)]:
            for mods in ("", "mul:2", "mul:4", "div:2", "clamp"):
                ins = "v_mul_legacy_f32_e64" if mods else "v_mul_legacy_f32"
                with self.subTest(a=hex(a), b=hex(b), mods=mods):
                    self.same_bits(binary(ins, a, b, mods=mods))

    def game_mode(self, ins, operands):
        """The switch-on result must be the game's MODE: the IEEE op (switch off) on flushed operands, flushed."""
        on = translate(binary(ins, *operands), True)
        want = ftz_word(word(translate(binary(ins, *(ftz_word(x) for x in operands)), False)))
        self.assertEqual(f"{word(on):#010x}", f"{want:#010x}", f"{ins} {[hex(x) for x in operands]}")

    def test_plain_arithmetic_on_denormals(self):
        for ins in ("v_mul_f32", "v_add_f32", "v_sub_f32", "v_max_f32", "v_min_f32"):
            for a in DENORMALS + NORMALS[:3] + SPECIALS[:2]:
                for b in DENORMALS[:3] + NORMALS[:3] + SPECIALS[:2]:
                    with self.subTest(ins=ins, a=hex(a), b=hex(b)):
                        self.game_mode(ins, (a, b))

    MAD_ROWS = [(0x00000001, 0x7F800000, 0x3F800000), (0x80800000, 0x3F000000, 0x80000000),
                (0x00800000, 0x3F000000, 0x00000001), (0x7FC00000, 0x00000000, 0x3F800000),
                (0x40400000, 0x40000000, 0x807FFFFF), (0x00000000, 0xFF800000, 0x80000000),
                (0x00800000, 0x3F000000, 0x80000000), (0x80800000, 0x3F000000, 0x00000000)]

    def test_legacy_multiply_add(self):
        for ins in ("v_mad_legacy_f32", "v_mac_legacy_f32"):
            for a, b, c in self.MAD_ROWS:
                with self.subTest(ins=ins, a=hex(a), b=hex(b), c=hex(c)):
                    self.same_bits(binary(ins, a, b, c))

    def test_plain_multiply_add(self):
        for ins in ("v_mad_f32", "v_fma_f32"):
            for a, b, c in self.MAD_ROWS:
                with self.subTest(ins=ins, a=hex(a), b=hex(b), c=hex(c)):
                    self.game_mode(ins, (a, b, c))

    def test_the_interpreter_mode_is_not_vacuous(self):
        # 2^-149 * 1.0: the IEEE product is the denormal itself; under the mode it is +0. The same module text with
        # and without the execution mode must differ, or the equality above would prove nothing.
        spv = translate(binary("v_mul_f32", 0x00000001, 0x3F800000), True)
        self.assertEqual(word(spv), 0)
        self.assertEqual(word(spv.replace(MODE, "")), 0x00000001)
        # A sign move keeps a denormal (FNegate is no ALU flush): v_mov of a denormal is not touched either.
        spv = translate(["v_mov_b32 v2, 0x80000001"], True)
        self.assertEqual(word(spv), 0x80000001)

    def test_header_and_index(self):
        lines = binary("v_mul_f32", 0x3F800000, 0x3F800000)
        on, off = translate(lines, True), translate(lines, False)
        self.assertIn(CAP, on)
        self.assertNotIn("DenormFlushToZero", off)
        self.assertLess(on.index(CAP), on.index("OpExtInstImport"))
        meta_on = rdna2spirv.shader_meta(rdna2spirv.translate.last_gen, on)
        self.assertIn("shaderDenormFlushToZeroFloat32", meta_on["float_controls"])
        # f16 denormals stay preserved: the two widths are independent (denormBehaviorIndependence).
        self.assertIn("OpExecutionMode %main DenormPreserve 16", on)

    def test_no_explicit_flush_left(self):
        on = translate(binary("v_mul_legacy_f32", 0x3F800000, 0x3F800000), True)
        off = translate(binary("v_mul_legacy_f32", 0x3F800000, 0x3F800000), False)
        # Without the switch: the legacy zero test of each operand (|x| < 2^-126) plus the flush of the product.
        # With it only the two zero tests are left: the flush is the driver's.
        self.assertEqual(off.count("OpFOrdLessThan"), 3)
        self.assertEqual(on.count("OpFOrdLessThan"), 2)


if __name__ == "__main__":
    unittest.main()
