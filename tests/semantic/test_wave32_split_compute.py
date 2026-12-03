"""--wave32-split-compute: a wave32 compute shader of more than 32 threads on a 64-wide subgroup (AMD Polaris).

One 64-wide subgroup then holds two of the program's waves. Programs written here (no game data) are translated by
tools/rdna2spirv.py and run by spirv_mini_interp.run_workgroup; the expected words come from the RDNA2 rules per
32-thread wave, not from the translator. Without the flag the same program is wrong on a 64-wide subgroup, which the
last test pins so that the model can't pass by being insensitive to the split.

    python -I tests/semantic/test_wave32_split_compute.py
"""
import gc
import os
import struct
import tempfile
import unittest
import warnings

import support
import spirv_mini_interp as si

VSHARP = [0, 0, 0x1000, 0x31016FAC]
WORDS = ("mbcnt", "bcnt", "readfirst", "readlane", "vote", "readfirst_exec", "execz", "append")

PROGRAM = [
    "v_mbcnt_lo_u32_b32 v1, -1, 0",
    "v_cmp_gt_u32_e32 vcc_lo, 40, v0",            # threads below 40: all of wave 0, the first 8 of wave 1
    "s_mov_b32 s6, vcc_lo",
    "v_mbcnt_lo_u32_b32 v10, s6, 0",
    "s_bcnt1_i32_b32 s8, s6",
    "v_mov_b32_e32 v11, s8",
    "v_readfirstlane_b32 s9, v0",
    "v_mov_b32_e32 v12, s9",
    "v_readlane_b32 s12, v0, 3",
    "v_mov_b32_e32 v13, s12",
    "v_cmp_eq_u32_e32 vcc_lo, 45, v0",            # one thread, in wave 1
    "s_cmp_lg_u32 vcc_lo, 0",
    "s_cselect_b32 s11, 1, 0",
    "v_mov_b32_e32 v14, s11",
    "v_cmp_le_u32_e32 vcc_lo, 40, v0",
    "s_mov_b32 exec_lo, vcc_lo",                  # EXEC = threads from 40 on: none of wave 0
    "v_readfirstlane_b32 s10, v0",
    "s_mov_b32 exec_lo, -1",
    "v_mov_b32_e32 v15, s10",
    "s_mov_b32 s14, 0",
    "v_cmp_eq_u32_e32 vcc_lo, 45, v0",
    "s_and_saveexec_b32 s13, vcc_lo",
    "s_cbranch_execz BB_skip",
    "s_mov_b32 s14, 7",                           # a scalar write only the wave that takes the branch makes
    "BB_skip:",
    "s_mov_b32 exec_lo, s13",
    "v_mov_b32_e32 v16, s14",
    "v_mov_b32_e32 v20, 0",
    "ds_write_b32 v20, v20",
    "s_barrier",
    "ds_append v17",                              # each wave adds its 32 lanes once; all of them get the old count
    "s_barrier",
    "v_lshlrev_b32_e32 v21, 5, v0",
] + [f"buffer_store_dword v{10 + k}, v21, s[0:3], 0 offen" + (f" offset:{4 * k}" if k else "")
     for k in range(len(WORDS))] + ["s_endpgm"]


def listing(name, body):
    """The .s listing, with the `; encoding:` bytes a branch target is computed from (one dword per instruction)."""
    labels, count = {}, 0
    for line in body:
        if line.endswith(":"):
            labels[line[:-1]] = count
        else:
            count += 1
    out, index = [f"; {name}  hand-written test program"], 0
    for line in body:
        if line.endswith(":"):
            continue
        word = 0
        if line.startswith("s_cbranch_execz "):
            op, target = line.split()
            rel = labels[target] - index - 1
            word, line = 0xBF880000 | (rel & 0xFFFF), f"{op} {rel}"
        encoding = ",".join(f"0x{b:02x}" for b in word.to_bytes(4, "little"))
        out.append(f"\t{line:<44} ; encoding: [{encoding}]")
        index += 1
    return "\n".join(out) + "\n"


def fssm(x, y=1, z=1):
    h = bytearray(0x148)
    rsrc2 = 0x8088 | (0x1000 if z > 1 else 0x800 if y > 1 else 0)        # TIDIG_COMP_CNT: v1 = local y, v2 = local z
    struct.pack_into("<4I", h, 0x138, rsrc2, x, y, z)
    return bytes(h)


def translate(threads, split):
    saved = support.rdna2spirv.WAVE32_SPLIT_COMPUTE
    support.rdna2spirv.WAVE32_SPLIT_COMPUTE = split
    try:
        with tempfile.TemporaryDirectory() as tmp:
            name = f"cs_w32_split{threads}"
            os.mkdir(os.path.join(tmp, "disasm"))
            os.mkdir(os.path.join(tmp, "fssm"))
            path = os.path.join(tmp, "disasm", name + ".s")
            with open(path, "w", encoding="utf-8", newline="\n") as f:
                f.write(listing(name, PROGRAM))
            with open(os.path.join(tmp, name + ".dxbc"), "wb") as f:
                f.write(support.STUB_DXBC)
            with open(os.path.join(tmp, "fssm", name + ".fssm"), "wb") as f:
                f.write(fssm(threads))
            with warnings.catch_warnings():
                warnings.simplefilter("ignore", ResourceWarning)
                spv = support.rdna2spirv.translate(path)
                gc.collect()
            return spv
    finally:
        support.rdna2spirv.WAVE32_SPLIT_COMPUTE = saved


def run(spv, threads, subgroup):
    memory = si.run_workgroup(
        spv, threads, subgroup,
        inputs_for=lambda i: {"%wg_id": (0, 0, 0), "%local_id": (i, 0, 0), "%local_index": i,
                              "%sg_lane": i % subgroup},
        push_constants=VSHARP + [0] * 28, memory={})
    return [[memory.get(32 * t + 4 * k) for k in range(len(WORDS))] for t in range(threads)]


def model(t, threads):
    """The words of thread t of a group of `threads`, except 'append', from its 32-thread wave (the last wave of a
    group may be partial)."""
    base = t & ~31
    wave = range(base, min(base + 32, threads))
    return [sum(1 for j in range(base, t) if j < 40),
            sum(1 for j in wave if j < 40),
            base,
            base + 3,
            int(45 in wave),
            next((j for j in wave if j >= 40), base),
            7 if 45 in wave else 0]


def mismatches(got):
    """{word name: threads that differ from the model}. 'append': every lane of a wave gets one old count, and in some
    order of the waves each old count is the number of lanes of the waves before it."""
    threads, bad = len(got), {}
    for t, words in enumerate(got):
        for k, want in enumerate(model(t, threads)):
            if words[k] != want:
                bad.setdefault(WORDS[k], []).append(t)
    per_wave = [({got[t][7] for t in range(b, min(b + 32, threads))}, min(32, threads - b))
                for b in range(0, threads, 32)]
    count, ordered = 0, all(len(values) == 1 for values, _ in per_wave)
    if ordered:
        for values, size in sorted(per_wave, key=lambda w: min(w[0])):
            ordered = ordered and min(values) == count
            count += size
    if not ordered:
        bad["append"] = per_wave
    return bad


class Wave32SplitCompute(unittest.TestCase):
    def test_exact_on_64_and_32_wide_subgroups(self):
        for threads in (64, 81, 128):     # 81: the last wave has 17 lanes
            spv = translate(threads, True)
            for subgroup in (64, 32):
                with self.subTest(threads=threads, subgroup=subgroup):
                    self.assertEqual(mismatches(run(spv, threads, subgroup)), {})

    def test_small_groups_are_unchanged(self):
        # A group of 32 threads is one wave on any subgroup: the flag must not change its code.
        self.assertEqual(translate(32, True), translate(32, False))

    def test_without_the_flag_a_64_wide_subgroup_is_wrong(self):
        bad = mismatches(run(translate(64, False), 64, 64))
        for word in ("mbcnt", "readfirst", "readlane", "vote", "execz", "append"):
            self.assertIn(word, bad)


if __name__ == "__main__":
    unittest.main()
