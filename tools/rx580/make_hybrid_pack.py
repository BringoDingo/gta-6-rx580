"""Build a comparison shader pack without copying 16 GB: hard-link a base pack, then replace its library modules.

  make_hybrid_pack.py <base pack> <new pack> --library-dir <translate_library.sh output>
  make_hybrid_pack.py <base pack> <new pack> --per-module-dir <translate_modules.sh output> --names names.txt
  make_hybrid_pack.py <base pack> <new pack> --from-library <translate_library.sh output> --names names.txt

--library-dir     a translate_library.sh output: its whole library (index.json + .spv) replaces the base pack's library.
--per-module-dir  one folder per module (translate_modules.sh): only the names in --names are swapped in, and their
                  index entries replace the base pack's.
--from-library    like --per-module-dir, but the new modules come from one translated library folder; only the
                  names in --names are swapped in.
The base pack is never modified (its files are hard-linked; a replaced file's link is removed, never written through).
"""
import argparse
import json
import os
import shutil

ap = argparse.ArgumentParser()
ap.add_argument("base")
ap.add_argument("new")
ap.add_argument("--library-dir")
ap.add_argument("--per-module-dir")
ap.add_argument("--from-library")
ap.add_argument("--names")
a = ap.parse_args()
if sum(bool(x) for x in (a.library_dir, a.per_module_dir, a.from_library)) != 1:
    ap.error("give exactly one of --library-dir, --per-module-dir or --from-library")
if (a.per_module_dir or a.from_library) and not a.names:
    ap.error("--per-module-dir and --from-library need --names")

LIB = "library"
linked = 0
for root, _dirs, files in os.walk(a.base):
    rel = os.path.relpath(root, a.base)
    if a.library_dir and (rel == LIB or rel.startswith(LIB + os.sep)):
        continue
    d = os.path.normpath(os.path.join(a.new, rel))
    os.makedirs(d, exist_ok=True)
    for f in files:
        os.link(os.path.join(root, f), os.path.join(d, f))
        linked += 1
print("hard-linked", linked, "files")

lib = os.path.join(a.new, LIB)
if a.library_dir:
    shutil.copytree(a.library_dir, lib, dirs_exist_ok=True)
    for f in os.listdir(lib):
        if f.startswith(("shard", "index.part")) or f == "merge.log":
            os.remove(os.path.join(lib, f))
    print("library replaced from", a.library_dir)
else:
    with open(a.names, encoding="utf-8") as f:
        names = [x.strip() for x in f if x.strip()]
    index_path = os.path.join(lib, "index.json")
    with open(index_path, encoding="utf-8") as f:
        index = json.load(f)
    if a.from_library:
        with open(os.path.join(a.from_library, "index.json"), encoding="utf-8") as f:
            new_index = json.load(f)
    for k in names:
        dst = os.path.join(lib, k + ".spv")
        if os.path.exists(dst):
            os.remove(dst)
        if a.from_library:
            shutil.copy(os.path.join(a.from_library, k + ".spv"), dst)
            index[k] = new_index[k]
        else:
            src = os.path.join(a.per_module_dir, k)
            shutil.copy(os.path.join(src, k + ".spv"), dst)
            with open(os.path.join(src, "index.json"), encoding="utf-8") as f:
                index[k] = json.load(f)[k]
    os.remove(index_path)
    with open(index_path, "w", encoding="utf-8") as f:
        json.dump(index, f)
    print("replaced", len(names), "modules")
