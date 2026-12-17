"""tools/rdna2spirv.py --sload-arena: s_load / s_buffer_load read the GPU address arena through %heap_ro, a read-only
storage buffer at set 0 binding 29 (the runtime binds the arena buffer there with LEONIDA_ARENA_BINDING=1), when every
dword of the load lies in it, and through the PhysicalStorageBuffer pointer (heap_base + offset) as before otherwise.

Each program is translated with the switch off and on and run in spirv_mini_interp, 32 lanes in lockstep, with
%heap_ro bound to a list of words that stands for the arena from heap_base. Two memories are used:

  * the same words in both (as on the GPU, where %heap_ro and heap_base are one buffer): the stores of the switch-on
    run must equal those of the switch-off run, for s_load and s_buffer_load of 1 to 16 dwords, an SGPR offset, a
    buffer bound known at translate time and one known only at run time, and a load into VCC;
  * different words in %heap_ro and in the pointer's memory: a load wholly inside the bound buffer must return the
    %heap_ro words, and one that is not (past its end, straddling its end, at a negative offset below heap_base, or
    above 4 GiB) the pointer's words, every dword of it.

A buffer bound that cuts a load short still gives 0 for the dwords past it, in either arm. Structural checks: binding
29 with NonWritable, the index's needs_arena_binding, and nothing of it with the switch off.
"""
import os
import struct
import sys
import tempfile
import unittest
import warnings

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
TOOLS_DIR = os.environ.get("LEONIDA_TOOLS_DIR") or os.path.join(ROOT, "tools")
sys.dont_write_bytecode = True
sys.path.insert(0, TOOLS_DIR)
sys.path.insert(0, HERE)

import rdna2spirv  # noqa: E402
import spirv_mini_interp as si  # noqa: E402

M32 = 0xFFFFFFFF
STUB_DXBC = b"DXBC" + bytes(24) + struct.pack("<I", 0) + bytes(4)
THREADS = 32
VSHARP = [0, 0, 0xFFFFFFFF, 0x31016FAC]   # s[0:3]: the output V# (base 0, NUM_RECORDS all ones)
HEAP = 0x100000
ARENA_BYTES = 0x4000                       # the bound buffer's length (OpArrayLength: ARENA_BYTES / 4)
DATA = 0x2000                              # inside it
OUT_BYTES = 0x1000                         # heap + [0, OUT_BYTES): the lanes' stores through the output V#


def translate(name, body, arena):
    saved = rdna2spirv.SLOAD_ARENA
    rdna2spirv.SLOAD_ARENA = arena
    try:
        with tempfile.TemporaryDirectory() as tmp:
            os.mkdir(os.path.join(tmp, "disasm"))
            os.mkdir(os.path.join(tmp, "fssm"))
            s_path = os.path.join(tmp, "disasm", name + ".s")
            with open(s_path, "w", encoding="utf-8") as f:
                f.write(f"; {name}\n" + "".join(f"\t{ln}\n" for ln in body) + "\ts_endpgm\n")
            with open(os.path.join(tmp, name + ".dxbc"), "wb") as f:
                f.write(STUB_DXBC)
            with open(os.path.join(tmp, "fssm", name + ".fssm"), "wb") as f:
                f.write(bytes(0x138) + struct.pack("<4I", 0x0088, THREADS, 1, 1))
            with warnings.catch_warnings():
                warnings.simplefilter("ignore", ResourceWarning)
                spv = rdna2spirv.translate(s_path)
                return spv, rdna2spirv._translate.last_gen
    finally:
        rdna2spirv.SLOAD_ARENA = saved


def run(spv, memory, arena_words=None):
    pc = VSHARP + [0] * 28 + [HEAP & M32, (HEAP >> 32) & M32]
    # The arena path declares set 0 (uses_tex), so the descriptor table is declared too: bound empty, never read.
    resources = {"%heap_ro": arena_words, "%desc_map": [0] * 16} if arena_words is not None else None
    out = si.run_workgroup(spv, THREADS, THREADS,
                           inputs_for=lambda i: {"%wg_id": (0, 0, 0), "%local_id": (i, 0, 0), "%sg_lane": i},
                           push_constants=pc, memory=dict(memory), resources=resources)
    return {k: v for k, v in out.items() if HEAP <= k < HEAP + OUT_BYTES}


def store_sgprs(first, count):
    """Each lane stores sgpr first+k, plus its lane number, at lane * 4 + k * 128 through the output V#."""
    out = ["v_lshlrev_b32 v2, 2, v0"]
    for k in range(count):
        out += [f"v_add_nc_u32 v3, s{first + k}, v0", f"buffer_store_dword v3, v2, s[0:3], 0 offen offset:{k * 128}"]
    return out + ["s_waitcnt vmcnt(0)"]


def pointer(va, lo=6):
    return [f"s_mov_b32 s{lo}, {va & M32:#x}", f"s_mov_b32 s{lo + 1}, {(va >> 32) & 0xFFFF:#x}"]


def vsharp(first, num_records, va=DATA, stride=0):
    return [f"s_mov_b32 s{first}, {va & M32:#x}", f"s_mov_b32 s{first + 1}, {(stride << 16) | ((va >> 32) & 0xFFFF):#x}",
            f"s_mov_b32 s{first + 2}, {num_records:#x}", f"s_mov_b32 s{first + 3}, 0x31016fac"]


def sload(n, va, off="0x10"):
    reg = "s20" if n == 1 else f"s[20:{20 + n - 1}]"
    suffix = "dword" if n == 1 else f"dwordx{n}"
    return pointer(va) + [f"s_load_{suffix} {reg}, s[6:7], {off}", "s_waitcnt lgkmcnt(0)"] + store_sgprs(20, n)


PROGRAMS = {}
for n in (1, 2, 4, 8, 16):
    reg = "s20" if n == 1 else f"s[20:{20 + n - 1}]"
    suffix = "dword" if n == 1 else f"dwordx{n}"
    PROGRAMS[f"s_load_{suffix}"] = sload(n, DATA)
    PROGRAMS[f"s_load_{suffix}_sgpr_offset"] = pointer(DATA) + ["s_mov_b32 s40, 0x20",
        f"s_load_{suffix} {reg}, s[6:7], s40", "s_waitcnt lgkmcnt(0)"] + store_sgprs(20, n)
    PROGRAMS[f"s_buffer_load_{suffix}"] = vsharp(8, 0x1000) + [f"s_buffer_load_{suffix} {reg}, s[8:11], 0x8",
        "s_waitcnt lgkmcnt(0)"] + store_sgprs(20, n)
    PROGRAMS[f"s_buffer_load_{suffix}_cut_short"] = vsharp(8, 0x14) + [f"s_buffer_load_{suffix} {reg}, s[8:11], 0x8",
        "s_waitcnt lgkmcnt(0)"] + store_sgprs(20, n)
    PROGRAMS[f"s_buffer_load_{suffix}_run_time_bound"] = vsharp(8, 0x14) + ["s_mov_b32 s11, 0x31016fac",
        "s_mov_b32 s10, s60", f"s_buffer_load_{suffix} {reg}, s[8:11], 0x8", "s_waitcnt lgkmcnt(0)"] + store_sgprs(20, n)
PROGRAMS["s_load_dwordx2_into_vcc"] = pointer(DATA) + ["s_load_dwordx2 vcc, s[6:7], 0x10", "s_waitcnt lgkmcnt(0)",
    "v_mov_b32 v1, vcc_lo", "v_mov_b32 v5, vcc_hi", "v_add_nc_u32 v1, v1, v0", "v_add_nc_u32 v5, v5, v0",
    "v_lshlrev_b32 v2, 2, v0", "buffer_store_dword v1, v2, s[0:3], 0 offen",
    "buffer_store_dword v5, v2, s[0:3], 0 offen offset:128", "s_waitcnt vmcnt(0)"]

# (name, program, whether the load lies wholly in the bound buffer)
PLACEMENT = [
    ("inside", sload(4, DATA), True),
    ("last_dwords", sload(4, ARENA_BYTES - 0x20), True),                  # ends exactly at the buffer's end
    ("straddles_the_end", sload(4, ARENA_BYTES - 0x18), False),           # dword 3 is past it: the whole load
    ("past_the_end", sload(2, ARENA_BYTES + 0x100), False),
    ("negative_offset", sload(2, (0xFFFF << 32) | 0xFFFFE000), False),    # sext48: heap_base - 0x2000
    ("above_4_gib", sload(2, (1 << 32) | DATA), False),
    ("s_buffer_load_inside", vsharp(8, 0x1000) + ["s_buffer_load_dwordx4 s[20:23], s[8:11], 0x8",
                                                  "s_waitcnt lgkmcnt(0)"] + store_sgprs(20, 4), True),
    ("s_buffer_load_past_the_end", vsharp(8, 0x1000, va=ARENA_BYTES - 4) + [
        "s_buffer_load_dwordx4 s[20:23], s[8:11], 0x0", "s_waitcnt lgkmcnt(0)"] + store_sgprs(20, 4), False),
    ("s_buffer_load_cut_short_past_the_end", vsharp(8, 0x8, va=ARENA_BYTES - 4) + [
        "s_buffer_load_dwordx4 s[20:23], s[8:11], 0x0", "s_waitcnt lgkmcnt(0)"] + store_sgprs(20, 4), False),
]


def words_at(seed, lo, hi):
    return {HEAP + a: (0x9E3779B1 * (a + 1) + seed) & M32 for a in range(lo, hi, 4)}


def memory_image(seed):
    """The pointer's view: data across the arena, past it, below heap_base and above 4 GiB."""
    mem = words_at(seed, OUT_BYTES, ARENA_BYTES + 0x200)
    mem.update({(HEAP - 0x2000 + a) & ((1 << 64) - 1): (0x51ED27 * (a + 3) + seed) & M32 for a in range(0, 0x100, 4)})
    mem.update({HEAP + (1 << 32) + DATA + a: (0x2545F491 * (a + 5) + seed) & M32 for a in range(0, 0x100, 4)})
    return mem


def arena_words(mem):
    return [mem.get(HEAP + 4 * i, 0) for i in range(ARENA_BYTES // 4)]


class SloadArenaTests(unittest.TestCase):
    def test_same_stores_with_one_memory(self):
        mem = memory_image(0x1234567)
        words = arena_words(mem)
        for name, body in PROGRAMS.items():
            with self.subTest(program=name):
                off, _ = translate("cs_sa_off", body, False)
                on, _ = translate("cs_sa_on", body, True)
                self.assertNotIn("%heap_ro", off)
                self.assertIn("OpArrayLength %uint %heap_ro 0", on)       # control: the arena path is there
                want, got = run(off, mem), run(on, mem, words)
                self.assertTrue(any(v for v in want.values()), "the program stored nothing")
                self.assertEqual(got, want)

    def test_each_load_takes_the_right_arm(self):
        arena_mem, pointer_mem = memory_image(0x1111), memory_image(0x2222)
        words = arena_words(arena_mem)
        for name, body, inside in PLACEMENT:
            with self.subTest(placement=name):
                off, _ = translate("cs_sa_off", body, False)
                on, _ = translate("cs_sa_on", body, True)
                got = run(on, pointer_mem, words)
                want = run(off, arena_mem if inside else pointer_mem)
                other = run(off, pointer_mem if inside else arena_mem)
                self.assertEqual(got, want)
                self.assertNotEqual(want, other, "the two memories must tell the arms apart")

    def test_binding_and_index(self):
        body = PROGRAMS["s_load_dwordx4"]
        on, gen = translate("cs_sa_meta", body, True)
        self.assertIn("OpDecorate %heap_ro DescriptorSet 0", on)
        self.assertIn("OpDecorate %heap_ro Binding 29", on)
        self.assertIn("OpDecorate %heap_ro NonWritable", on)
        self.assertTrue(rdna2spirv.shader_meta(gen, on).get("needs_arena_binding"))
        off, gen = translate("cs_sa_meta", body, False)
        self.assertNotIn("needs_arena_binding", rdna2spirv.shader_meta(gen, off))

    def test_a_program_without_scalar_loads_is_unchanged(self):
        body = ["v_mov_b32 v3, 7"] + store_sgprs(0, 0) + ["buffer_store_dword v3, v2, s[0:3], 0 offen"]
        self.assertEqual(translate("cs_sa_none", body, True)[0], translate("cs_sa_none", body, False)[0])


if __name__ == "__main__":
    unittest.main()
