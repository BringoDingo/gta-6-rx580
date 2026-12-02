"""Build a tiny "old pack" for DiffExec with known answers, from the library of the main pack.

    make_diffexec_selftest_pack.py <main pack> <out pack> --same A,B --broken C,D --not-comparable E --identical F

For each module the out pack's library holds a variant of the main pack's module:
  same            the module plus an OpSource instruction: different bytes, same behaviour -> DiffExec must say `same`
  broken          every OpFMul turned into OpFAdd (same word count): different results -> must say `MISMATCH`
  not-comparable  the `same` variant with the index entry's `bindings` emptied, so the packs disagree on whether the
                  module uses the bindless set -> must be logged `not comparable` and skipped
  identical       the same bytes -> must be logged `same module in both packs` and skipped
Run the game with LEONIDA_SHADERS=<main pack>, LEONIDA_DIFF_PACK=<out pack> and LEONIDA_DIFF_ONLY=<the module names>
(see docs/rx580/DIFF_EXEC.md, "Self-test"). A module that never dispatches in the run proves nothing either way.
"""
import argparse
import array
import json
import os
import shutil
import sys

ap = argparse.ArgumentParser()
ap.add_argument('main_pack')
ap.add_argument('out_pack')
ap.add_argument('--same', default='')
ap.add_argument('--broken', default='')
ap.add_argument('--not-comparable', default='')
ap.add_argument('--identical', default='')
a = ap.parse_args()

OP_SOURCE = 3
HEADER_OPS = {17, 10, 11, 14, 15, 16, 331}  # Capability, Extension, ExtInstImport, MemoryModel, EntryPoint, ExecutionMode(Id)
OP_FMUL, OP_FADD = 133, 129


def words(path):
    w = array.array('I')
    with open(path, 'rb') as f:
        w.frombytes(f.read())
    return w


def instructions(w):
    i = 5
    while i < len(w):
        wc = w[i] >> 16
        if wc == 0:
            raise ValueError('zero word count')
        yield i, w[i] & 0xFFFF, wc
        i += wc


def with_source(w):
    out = array.array('I', w[:5])
    done = False
    for i, op, wc in instructions(w):
        if not done and op not in HEADER_OPS and op != OP_SOURCE:
            out.extend([(3 << 16) | OP_SOURCE, 2, 450])  # OpSource GLSL 450
            done = True
        out.extend(w[i:i + wc])
    if not done:
        raise ValueError('no place for OpSource')
    return out


def with_fmul_as_fadd(w):
    out = array.array('I', w)
    n = 0
    for i, op, wc in instructions(w):
        if op == OP_FMUL and wc == 5:
            out[i] = (5 << 16) | OP_FADD
            n += 1
    if not n:
        raise ValueError('no OpFMul in the module')
    return out, n


main_lib = os.path.join(a.main_pack, 'library')
with open(os.path.join(main_lib, 'index.json'), encoding='utf-8') as f:
    main_index = json.load(f)
out_lib = os.path.join(a.out_pack, 'library')
os.makedirs(out_lib, exist_ok=True)
# the pack loader wants a root index.json; an empty object is a valid one
with open(os.path.join(a.out_pack, 'index.json'), 'w', encoding='utf-8') as f:
    f.write('{}')
index = {}


def names(text):
    return [x.strip() for x in text.split(',') if x.strip()]


plan = [('same', names(a.same)), ('broken', names(a.broken)), ('not-comparable', names(a.not_comparable)),
        ('identical', names(a.identical))]
for kind, mods in plan:
    for m in mods:
        if m not in main_index:
            sys.exit(f'{m} is not in the main pack')
        src = os.path.join(main_lib, m + '.spv')
        w = words(src)
        entry = json.loads(json.dumps(main_index[m]))
        if kind == 'same':
            out = with_source(w)
        elif kind == 'broken':
            out, n = with_fmul_as_fadd(w)
            print(f'{m}: {n} OpFMul turned into OpFAdd')
        elif kind == 'not-comparable':
            if not entry.get('bindings'):
                sys.exit(f'{m} uses no bindless set; pick a module whose index entry has bindings')
            entry['bindings'] = []
            out = with_source(w)  # not the same bytes, or the identical-module skip would answer first
        else:
            out = w
        with open(os.path.join(out_lib, m + '.spv'), 'wb') as f:
            out.tofile(f)
        index[m] = entry
        print(f'{kind:15} {m}: {len(w)} -> {len(out)} words')
with open(os.path.join(out_lib, 'index.json'), 'w', encoding='utf-8') as f:
    json.dump(index, f)
print('written to', a.out_pack)
