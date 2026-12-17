"""tools/rdna2spirv.py --legacy-mul-const: v_mul_legacy_f32 / v_mad_legacy_f32 / v_mac_legacy_f32 skip the zero test
of an operand that is an instruction constant whose f32 value is finite and at least 2^-126 in magnitude. Such an
operand is never zero, even after the f32 flush, so the legacy rule (0 * anything = +0, NaN and inf included)
can only be triggered by the other operand, whose test stays.

Every case is translated with the switch off and on and run in spirv_mini_interp; both must write the same word, and
both must be the legacy result the case names. The cases include 0 * inf and 0 * NaN in both operand orders, with the
zero in a register (the constant is provable, so the register's test is what gives +0) and as a constant (0 is not
provable: nothing may be dropped), the integer constants whose bits are a denormal (4 is 4 * 2^-149, flushed to 0)
or a NaN (-4 is 0xFFFFFFFC), inf and NaN literals, and each with --f32-denorm-flush on and off. Structural checks:
a provable constant drops exactly its own test, an unprovable one drops nothing.
"""
import os
import sys
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import support  # noqa: E402

rdna2spirv = support.rdna2spirv

INF, NINF, QNAN, NNAN = 0x7F800000, 0xFF800000, 0x7FC00000, 0xFFC00000
ZERO, NZERO, DENORM, NDENORM = 0x00000000, 0x80000000, 0x00000001, 0x807FFFFF
REGISTERS = [ZERO, NZERO, DENORM, NDENORM, INF, NINF, QNAN, NNAN, 0x3F800000, 0xC0000000, 0x00800000, 0x7F7FFFFF]
# (operand text, its f32 bits, provable)
CONSTANTS = [
    ("1.0", 0x3F800000, True), ("-2.0", 0xC0000000, True), ("0.5", 0x3F000000, True),
    ("0x3e22f983", 0x3E22F983, True),              # a literal
    ("0x00800000", 0x00800000, True),              # 2^-126 itself: the smallest normal, not flushed
    ("0x7f7fffff", 0x7F7FFFFF, True),              # the largest finite
    ("0", 0x00000000, False), ("0x80000000", 0x80000000, False),
    ("4", 0x00000004, False),                      # integer inline constant: the denormal 4 * 2^-149
    ("-4", 0xFFFFFFFC, False),                     # integer inline constant: a NaN
    ("0x007fffff", 0x007FFFFF, False),             # the largest denormal
    ("0x7f800000", INF, False), ("0xff800000", NINF, False), ("0x7fc00000", QNAN, False),
]


def is_zero_after_flush(w):
    return (w & 0x7F800000) == 0


def translate(lines, const, ftz):
    saved = rdna2spirv.LEGACY_MUL_CONST, rdna2spirv.F32_DENORM_FLUSH
    rdna2spirv.LEGACY_MUL_CONST, rdna2spirv.F32_DENORM_FLUSH = const, ftz
    try:
        return support.translate_lines("ps_legacy_mul_const", lines + ["exp mrt0 v2, v2, v2, v2 done vm", "s_endpgm"])
    finally:
        rdna2spirv.LEGACY_MUL_CONST, rdna2spirv.F32_DENORM_FLUSH = saved


def program(ins, const_text, reg_word, const_first, addend=0x3F800000):
    lines = [f"v_mov_b32 v1, {reg_word:#x}", f"v_mov_b32 v3, {addend:#x}"]
    srcs = f"{const_text}, v1" if const_first else f"v1, {const_text}"
    if ins == "v_mul_legacy_f32":
        if not const_first:
            return lines + [f"v_mul_legacy_f32_e64 v2, {srcs}"]
        return lines + [f"v_mul_legacy_f32 v2, {srcs}"]
    if ins == "v_mad_legacy_f32":
        return lines + [f"v_mad_legacy_f32 v2, {srcs}, v3"]
    if not const_first:
        return lines + ["v_mov_b32 v2, v3", f"v_mac_legacy_f32_e64 v2, {srcs}"]
    return lines + ["v_mov_b32 v2, v3", f"v_mac_legacy_f32 v2, {srcs}"]


def word(spv):
    return support.mrt0_words(spv)[0]


class LegacyMulConstTests(unittest.TestCase):
    def test_switch_gives_the_same_bits(self):
        for ins in ("v_mul_legacy_f32", "v_mad_legacy_f32", "v_mac_legacy_f32"):
            for const_text, _, _ in CONSTANTS:
                for reg in REGISTERS:
                    for const_first in (True, False):
                        for ftz in (False, True):
                            lines = program(ins, const_text, reg, const_first)
                            with self.subTest(ins=ins, const=const_text, reg=hex(reg), first=const_first, ftz=ftz):
                                off = word(translate(lines, False, ftz))
                                on = word(translate(lines, True, ftz))
                                self.assertEqual(f"{on:#010x}", f"{off:#010x}")

    def test_zero_times_inf_and_nan(self):
        # The legacy rule: a zero (or flushed) operand gives +0 whatever the other is. Here the zero is in the register
        # and the constant is the inf / NaN (not provable), and the zero is the constant and the register the inf / NaN.
        cases = []
        for zero in (ZERO, NZERO, DENORM, NDENORM):
            for other in ("0x7f800000", "0xff800000", "0x7fc00000", "-4"):
                cases.append((other, zero))
        for zero_text in ("0", "0x80000000", "4", "0x007fffff"):
            for other in (INF, NINF, QNAN, NNAN):
                cases.append((zero_text, other))
        for const_text, reg in cases:
            for const_first in (True, False):
                for ftz in (False, True):
                    for switch in (False, True):
                        lines = program("v_mul_legacy_f32", const_text, reg, const_first)
                        with self.subTest(const=const_text, reg=hex(reg), first=const_first, ftz=ftz, switch=switch):
                            self.assertEqual(f"{word(translate(lines, switch, ftz)):#010x}", "0x00000000")

    def test_zero_register_times_provable_constant(self):
        # The provable constant drops only its own test: a zero register still gives +0, with a negative constant
        # too (an IEEE multiply would give -0), and a register inf / NaN gives the IEEE product.
        for const_text, bits, provable in CONSTANTS:
            if not provable:
                continue
            for const_first in (True, False):
                for ftz in (False, True):
                    with self.subTest(const=const_text, first=const_first, ftz=ftz):
                        for zero in (ZERO, NZERO, DENORM, NDENORM):
                            got = word(translate(program("v_mul_legacy_f32", const_text, zero, const_first), True, ftz))
                            self.assertEqual(f"{got:#010x}", "0x00000000", hex(zero))
                        got = word(translate(program("v_mul_legacy_f32", const_text, INF, const_first), True, ftz))
                        self.assertEqual(got, INF if bits < 0x80000000 else NINF)
                        got = word(translate(program("v_mul_legacy_f32", const_text, QNAN, const_first), True, ftz))
                        self.assertEqual(got & 0x7FC00000, 0x7FC00000, "a NaN stays a NaN")

    def compare_count(self, spv):
        return spv.count("OpFOrdLessThan %bool") + spv.count("OpFOrdEqual %bool")

    def test_only_the_provable_operand_loses_its_test(self):
        for ins in ("v_mul_legacy_f32", "v_mad_legacy_f32", "v_mac_legacy_f32"):
            for const_text, _, provable in CONSTANTS:
                for ftz in (False, True):
                    lines = program(ins, const_text, 0x3F800000, True)
                    with self.subTest(ins=ins, const=const_text, ftz=ftz):
                        off, on = translate(lines, False, ftz), translate(lines, True, ftz)
                        self.assertEqual(self.compare_count(off) - self.compare_count(on), 1 if provable else 0)
                        if not provable:
                            self.assertEqual(on, off)

    def test_two_constants(self):
        # VOP3 with two inline constants: both provable leaves no test; 0 with 1.0 keeps the test of the 0.
        for a, b, want, tests in (("2.0", "0.5", 0x3F800000, 0), ("0", "1.0", 0, 1), ("-2.0", "-0.5", 0x3F800000, 0)):
            for ftz in (False, True):
                lines = [f"v_mul_legacy_f32_e64 v2, {a}, {b}"]
                with self.subTest(a=a, b=b, ftz=ftz):
                    spv = translate(lines, True, ftz)
                    self.assertEqual(word(spv), want)
                    self.assertEqual(word(translate(lines, False, ftz)), want)
                    self.assertEqual(spv.count("OpFOrdLessThan %bool %"), tests + (0 if ftz else 1))

    def test_registers_are_never_provable(self):
        # The translator may know a constant in an SGPR, but the rule takes only instruction constants.
        lines = ["s_mov_b32 s4, 1.0", "v_mov_b32 v1, 0x7f800000", "v_mul_legacy_f32 v2, s4, v1"]
        for ftz in (False, True):
            self.assertEqual(translate(lines, True, ftz), translate(lines, False, ftz))

    def test_off_by_default(self):
        self.assertIs(rdna2spirv.LEGACY_MUL_CONST, False)
        self.assertIs(rdna2spirv.F32_DENORM_FLUSH, False)
        self.assertIs(rdna2spirv.SLOAD_ARENA, False)


if __name__ == "__main__":
    unittest.main()
