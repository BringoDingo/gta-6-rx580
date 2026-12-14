"""tools/rdna2spirv.py LEONIDA_XLAT_SLOAD_BCAST_RESULT (a local experiment, off by default): every scalar-loaded dword is
read through a first-lane broadcast (OpGroupNonUniformBroadcastFirst), so the driver keeps it in a scalar register.

The wrap must not change a result. Each program is translated twice, with the wrap off and on, and both run in
tests/semantic/spirv_mini_interp.py on the same memory, 32 lanes in lockstep; every lane stores what it loaded plus its
own lane number (so a value that is the same in all lanes and one that differs per lane are both in the output), and
the whole memory afterwards must be equal. The loads cover s_load and s_buffer_load of 1, 2, 4, 8 and 16 dwords,
an SGPR offset, a buffer bound that cuts the load short, and a load into VCC. Two controls: a run with the wrap on
must contain the broadcast (so the test would notice it missing), and a pointer that is a lane mask must be recorded
as a violation by the structural check (Gen.bcast_violations).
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
HEAP = 0x10000
DATA = 0x2000          # where the loaded data lives (heap-relative console address)
OUT = 0                # heap + 0: the lanes' stores through the output V#


def translate(name, body, bcast):
    saved = rdna2spirv.SLOAD_BCAST_RESULT
    rdna2spirv.SLOAD_BCAST_RESULT = bcast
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
        rdna2spirv.SLOAD_BCAST_RESULT = saved


def run(spv, memory):
    pc = VSHARP + [0] * 28 + [HEAP & M32, (HEAP >> 32) & M32]
    return si.run_workgroup(spv, THREADS, THREADS,
                            inputs_for=lambda i: {"%wg_id": (0, 0, 0), "%local_id": (i, 0, 0), "%sg_lane": i},
                            push_constants=pc, memory=dict(memory))


def store_sgprs(first, count):
    """Each lane stores sgpr first+k, plus its lane number, at lane * 4 + k * 128 through the output V#."""
    out = ["v_lshlrev_b32 v2, 2, v0"]
    for k in range(count):
        out += [f"v_add_nc_u32 v3, s{first + k}, v0", f"buffer_store_dword v3, v2, s[0:3], 0 offen offset:{k * 128}"]
    return out + ["s_waitcnt vmcnt(0)"]


def pointer(lo=6):
    return [f"s_mov_b32 s{lo}, {DATA:#x}", f"s_mov_b32 s{lo + 1}, 0"]


def vsharp(first, num_records, stride=0):
    return [f"s_mov_b32 s{first}, {DATA:#x}", f"s_mov_b32 s{first + 1}, {stride << 16}",
            f"s_mov_b32 s{first + 2}, {num_records:#x}", f"s_mov_b32 s{first + 3}, 0x31016fac"]


PROGRAMS = {}
for n, reg in ((1, "s20"), (2, "s[20:21]"), (4, "s[20:23]"), (8, "s[20:27]"), (16, "s[20:35]")):
    suffix = "dword" if n == 1 else f"dwordx{n}"
    PROGRAMS[f"s_load_{suffix}"] = pointer() + [f"s_load_{suffix} {reg}, s[6:7], 0x10", "s_waitcnt lgkmcnt(0)"] + store_sgprs(20, n)
    PROGRAMS[f"s_load_{suffix}_sgpr_offset"] = pointer() + ["s_mov_b32 s40, 0x20",
        f"s_load_{suffix} {reg}, s[6:7], s40", "s_waitcnt lgkmcnt(0)"] + store_sgprs(20, n)
    PROGRAMS[f"s_buffer_load_{suffix}"] = vsharp(8, 0x1000) + [f"s_buffer_load_{suffix} {reg}, s[8:11], 0x8",
        "s_waitcnt lgkmcnt(0)"] + store_sgprs(20, n)
    PROGRAMS[f"s_buffer_load_{suffix}_cut_short"] = vsharp(8, 0x14) + [f"s_buffer_load_{suffix} {reg}, s[8:11], 0x8",
        "s_waitcnt lgkmcnt(0)"] + store_sgprs(20, n)
    PROGRAMS[f"s_buffer_load_{suffix}_run_time_bound"] = vsharp(8, 0x14) + ["s_mov_b32 s11, 0x31016fac",
        "s_mov_b32 s10, s60", f"s_buffer_load_{suffix} {reg}, s[8:11], 0x8", "s_waitcnt lgkmcnt(0)"] + store_sgprs(20, n)
PROGRAMS["s_load_dwordx2_into_vcc"] = pointer() + ["s_load_dwordx2 vcc, s[6:7], 0x10", "s_waitcnt lgkmcnt(0)",
    "v_mov_b32 v1, vcc_lo", "v_mov_b32 v5, vcc_hi", "v_add_nc_u32 v1, v1, v0", "v_add_nc_u32 v5, v5, v0", "v_lshlrev_b32 v2, 2, v0",
    "buffer_store_dword v1, v2, s[0:3], 0 offen", "buffer_store_dword v5, v2, s[0:3], 0 offen offset:128", "s_waitcnt vmcnt(0)"]

# A pointer built from a lane mask (what the structural check must flag): v_cmp writes a mask to s[6:7], which then
# addresses a load. Never a real program; the check must record it.
MASK_POINTER = ["v_cmp_eq_u32 s[6:7], 0, v0", "s_load_dword s8, s[6:7], 0x0", "s_waitcnt lgkmcnt(0)"] + store_sgprs(8, 1)


def memory_image():
    mem = {}
    for i in range(0, 0x200, 4):
        mem[HEAP + DATA + i] = (0x9E3779B1 * (i + 1) + 0x1234567) & M32
    return mem


class SloadBroadcastTests(unittest.TestCase):
    def test_same_memory_with_and_without_the_wrap(self):
        mem = memory_image()
        for name, body in PROGRAMS.items():
            with self.subTest(program=name):
                off, _ = translate("cs_sb_off", body, False)
                on, _ = translate("cs_sb_on", body, True)
                self.assertNotIn("OpGroupNonUniformBroadcastFirst", off)
                if "into_vcc" not in name:       # a load into VCC is left alone (the dwords are data, not wrapped)
                    self.assertIn("OpGroupNonUniformBroadcastFirst", on)   # control: the wrap is really there
                want, got = run(off, mem), run(on, mem)
                self.assertTrue(any(k < HEAP + 0x1000 and v for k, v in want.items() if k not in mem or want[k] != mem[k]),
                                "the program stored nothing: the test would pass on anything")
                self.assertEqual(got, want)

    def test_structural_check_is_clean_on_data_addresses(self):
        for name, body in PROGRAMS.items():
            with self.subTest(program=name):
                _, gen = translate("cs_sb_chk", body, True)
                self.assertGreaterEqual(gen.bcast_loads, 1)
                self.assertEqual(gen.bcast_violations, [])

    def test_structural_check_flags_a_lane_mask_pointer(self):
        _, gen = translate("cs_sb_mask", MASK_POINTER, True)
        self.assertTrue(gen.bcast_violations, "a pointer made from a lane mask must be recorded")


if __name__ == "__main__":
    unittest.main()
