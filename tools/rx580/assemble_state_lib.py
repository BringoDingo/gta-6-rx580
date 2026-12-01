"""Merge the per-module outputs of commit_prefilter.sh (KEEP_FULL) into one library folder.

    assemble_state_lib.py <full dir of one state: <dir>/<module>/{<module>.spv,index.json}> <out lib dir>

The result has <module>.spv for every module and one index.json with all their entries: the --new-lib argument of
set_pack_modules.py, so a comparison pack can take those modules from that translator state.
"""
import json
import os
import shutil
import sys

src, out = sys.argv[1], sys.argv[2]
os.makedirs(out, exist_ok=True)
index = {}
for name in sorted(os.listdir(src)):
    d = os.path.join(src, name)
    spv = os.path.join(d, name + '.spv')
    meta = os.path.join(d, 'index.json')
    if not (os.path.isfile(spv) and os.path.isfile(meta)):
        print('skipped (no output):', name)
        continue
    with open(meta, encoding='utf-8') as f:
        entry = json.load(f)
    index.update(entry)
    shutil.copy(spv, os.path.join(out, name + '.spv'))
with open(os.path.join(out, 'index.json'), 'w', encoding='utf-8') as f:
    json.dump(index, f)
print(len(index), 'modules assembled into', out)
