#!/usr/bin/env python3
"""Before any LEONIDA_PS_SWAP run: prove the way the variants are built reproduces the pack.

Run it with the same translator inputs the pack was built from. It rebuilds the pixel shaders in a swap folder with the
pack's own flags (the ones tools/rx580/translate_library.sh passes) and no experimental switch, and requires every
rebuilt file to be byte-identical to the pack's. It then checks that each variant in the folder has the pack's
interface: the same descriptor sets and bindings, and the same push-constant block. A variant built with the wrong
flags (for example without --pc-tail-ubo, which moves the heap base into a uniform block at set 1) reads a wrong heap
base and draws a different picture whatever experiment it carries; a capture run on it says nothing about the experiment.

  check_swap_build.py --src <translator input dir> --pack <pack dir> --swap <variant dir> [--spirv-dis PATH]
                      [--wave32-split-compute] [--arena-binding]

--wave32-split-compute rebuilds with that flag too, as the compute packs were built (spirv_w32split_*).
--arena-binding accepts one binding more than the pack's, set 0 binding 29 (rdna2spirv --sload-arena, bound by the
runtime with LEONIDA_ARENA_BINDING=1), in a variant whose index entry says needs_arena_binding; any other difference
still fails.

Exit status 0 only when both checks pass.
"""
import argparse
import json
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
TRANSLATOR = HERE.parent / "rdna2spirv.py"


ARENA_BINDING = (0, 29)  # rdna2spirv SLOAD_ARENA_BINDING, runtime bindless::arena_binding


def pack_flags(descriptor_hash, descriptor_table, wave32_split_compute=False):
    """The flags of tools/rx580/translate_library.sh, in the order it passes them (plus the compute packs' split)."""
    return (["--no-asm", "--mesh-compute", "--pc-tail-ubo", "--descriptor-hash", descriptor_hash,
             "--descriptor-table", descriptor_table, "--no-validate", "--wave64-graphics", "off"]
            + (["--wave32-split-compute"] if wave32_split_compute else []))


def layout_signature(disassembly):
    """What the host must provide to a module: (set, binding) pairs, the push-constant and uniform block shapes."""
    sets, bindings, blocks = {}, {}, set()
    for line in disassembly.splitlines():
        m = re.match(r"\s*OpDecorate (%\S+) (DescriptorSet|Binding) (\d+)", line)
        if m:
            (sets if m.group(2) == "DescriptorSet" else bindings)[m.group(1)] = int(m.group(3))
    pairs = sorted((sets.get(v, 0), bindings[v]) for v in bindings)
    member_offsets = re.findall(r"OpMemberDecorate (%\S+) (\d+) Offset (\d+)", disassembly)
    per_struct = {}
    for struct, index, offset in member_offsets:
        per_struct.setdefault(re.sub(r"\d+", "N", struct), []).append((int(index), int(offset)))
    for variables in per_struct.values():
        blocks.add(tuple(sorted(variables)))
    push = re.findall(r"OpVariable %_ptr_PushConstant_(\S+) PushConstant", disassembly)
    return {"bindings": pairs, "blocks": sorted(blocks), "push_constant": len(push)}


def compare_layouts(pack_text, variant_text, arena_binding=False):
    """Problems (empty when the interfaces match) between a pack module's layout and a variant's. With arena_binding
    the variant may have one binding more, ARENA_BINDING, if the pack has none there."""
    a, b = layout_signature(pack_text), layout_signature(variant_text)
    problems = []
    variant_bindings = list(b["bindings"])
    if arena_binding and ARENA_BINDING not in a["bindings"] and variant_bindings.count(ARENA_BINDING) == 1:
        variant_bindings.remove(ARENA_BINDING)
    if a["bindings"] != variant_bindings:
        problems.append(f"descriptor sets/bindings differ: pack {a['bindings']} variant {b['bindings']}")
    if a["blocks"] != b["blocks"]:
        problems.append("uniform or push-constant block members differ (the pack's heap-base block is not the variant's)")
    return problems


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--src", required=True, help="the translator's input folder of the swap folder's shaders")
    ap.add_argument("--pack", required=True, help="the shader pack the game runs on")
    ap.add_argument("--swap", required=True, help="the folder LEONIDA_PS_SWAP will point at")
    ap.add_argument("--hash", default="fnv1a_fmix32")
    ap.add_argument("--table", default="plain")
    ap.add_argument("--spirv-dis", default=shutil.which("spirv-dis") or "spirv-dis")
    ap.add_argument("--wave32-split-compute", action="store_true", help="the pack was built with it (compute packs)")
    ap.add_argument("--arena-binding", action="store_true",
                    help="accept set 0 binding 29 in variants whose index entry says needs_arena_binding")
    args = ap.parse_args(argv)
    swap, pack = Path(args.swap), Path(args.pack)
    names = sorted(p.name for p in swap.glob("*.spv"))
    if not names:
        print(f"FAIL: no .spv files in {swap}")
        return 1
    failed = 0
    with tempfile.TemporaryDirectory() as tmp:
        out = Path(tmp) / "plain"
        run = subprocess.run([sys.executable, "-I", str(TRANSLATOR), args.src, "--out", str(out)]
                             + pack_flags(args.hash, args.table, args.wave32_split_compute),
                             capture_output=True, text=True)
        if run.returncode:
            print("FAIL: the translator did not run:\n" + run.stderr[-600:])
            return 1
        for name in names:
            rebuilt, original = out / name, pack / name
            if not original.exists():
                print(f"FAIL {name}: not in the pack")
                failed += 1
            elif not rebuilt.exists():
                print(f"FAIL {name}: the plain rebuild did not make it (is it in --src?)")
                failed += 1
            elif rebuilt.read_bytes() != original.read_bytes():
                print(f"FAIL {name}: the plain rebuild is not byte-identical to the pack")
                failed += 1
        arena = set()
        if args.arena_binding and (swap / "index.json").exists():
            index = json.loads((swap / "index.json").read_text(encoding="utf-8"))
            for key, entry in index.items():
                spv = entry.get("spirv") if isinstance(entry, dict) else None
                if isinstance(entry, dict) and entry.get("needs_arena_binding"):
                    arena.add(Path(spv).name if spv else key + ".spv")
        for name in names:
            if not (pack / name).exists():
                continue
            texts = []
            for path in (pack / name, swap / name):
                done = subprocess.run([args.spirv_dis, str(path)], capture_output=True, text=True)
                texts.append(done.stdout)
            for problem in compare_layouts(*texts, arena_binding=name in arena):
                print(f"FAIL {name}: {problem}")
                failed += 1
    print(("FAIL" if failed else "OK") + f": {len(names)} module(s) checked, {failed} problem(s)")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
