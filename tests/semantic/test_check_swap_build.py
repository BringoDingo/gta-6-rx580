"""tools/rx580/check_swap_build.py: a variant whose interface differs from the pack's is caught without a GPU."""
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools" / "rx580"))
import check_swap_build as cs

PACK = """
OpDecorate %a Binding 0
OpDecorate %a DescriptorSet 0
OpDecorate %tail Binding 0
OpDecorate %tail DescriptorSet 1
OpMemberDecorate %_struct_42 0 Offset 0
OpMemberDecorate %_struct_43 0 Offset 0
OpMemberDecorate %_struct_43 1 Offset 4
%pc = OpVariable %_ptr_PushConstant__struct_42 PushConstant
"""
# The same module built without --pc-tail-ubo: no set-1 block, the tail words inside the push constants.
NO_TAIL = """
OpDecorate %a Binding 0
OpDecorate %a DescriptorSet 0
OpMemberDecorate %_struct_41 0 Offset 0
OpMemberDecorate %_struct_41 1 Offset 128
OpMemberDecorate %_struct_41 2 Offset 132
%pc = OpVariable %_ptr_PushConstant__struct_41 PushConstant
"""


class CheckSwapBuild(unittest.TestCase):
    def test_same_layout_passes(self):
        # ids are renumbered between builds, so only the shape counts
        renumbered = PACK.replace("_struct_42", "_struct_40").replace("_struct_43", "_struct_41")
        self.assertEqual(cs.compare_layouts(PACK, renumbered), [])

    def test_missing_uniform_tail_is_caught(self):
        problems = cs.compare_layouts(PACK, NO_TAIL)
        self.assertTrue(any("bindings" in p for p in problems))
        self.assertTrue(any("block members" in p for p in problems))

    def test_pack_flags_match_the_library_script(self):
        flags = cs.pack_flags("fnv1a_fmix32", "plain")
        self.assertIn("--pc-tail-ubo", flags)
        self.assertEqual(flags[flags.index("--wave64-graphics") + 1], "off")
        script = (Path(__file__).resolve().parents[2] / "tools" / "rx580" / "translate_library.sh").read_text()
        for flag in ("--no-asm", "--mesh-compute", "--pc-tail-ubo", "--no-validate", "--wave64-graphics off"):
            self.assertIn(flag, script)

    def test_arena_binding_only_where_allowed(self):
        arena = PACK + "OpDecorate %h Binding 29\nOpDecorate %h DescriptorSet 0\n"
        # --sload-arena adds set 0 binding 29: a mismatch unless allowed for that module
        self.assertTrue(any("bindings" in p for p in cs.compare_layouts(PACK, arena)))
        self.assertEqual(cs.compare_layouts(PACK, arena, arena_binding=True), [])
        # allowing it does not hide any other difference: another extra binding, or 29 twice
        other = PACK + "OpDecorate %h Binding 28\nOpDecorate %h DescriptorSet 0\n"
        self.assertTrue(cs.compare_layouts(PACK, other, arena_binding=True))
        twice = arena + "OpDecorate %k Binding 29\nOpDecorate %k DescriptorSet 0\n"
        self.assertTrue(cs.compare_layouts(PACK, twice, arena_binding=True))
        self.assertTrue(cs.compare_layouts(PACK, NO_TAIL + "OpDecorate %h Binding 29\n", arena_binding=True))

    def test_split_compute_flag_is_opt_in(self):
        self.assertNotIn("--wave32-split-compute", cs.pack_flags("fnv1a_fmix32", "plain"))
        self.assertIn("--wave32-split-compute", cs.pack_flags("fnv1a_fmix32", "plain", True))


if __name__ == "__main__":
    unittest.main()
