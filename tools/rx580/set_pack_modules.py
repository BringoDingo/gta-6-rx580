"""Re-point individual library modules of an existing comparison pack at the old or the new translation.

Building a pack with make_hybrid_pack.py hard-links ~48,000 files (10+ minutes on a hard drive). Between bisect runs
only a few modules change, so keep ONE pack directory and move just those modules:

  set_pack_modules.py <pack> --old-lib <old pack>/library --new-lib <translated library> \
      --new-names names_to_make_new.txt --old-names names_to_make_old.txt

Each named module's .spv is replaced (the file is removed first, so a hard link into another pack is never written
through) and its index.json entry is copied from the matching library. Nothing else is touched. Run it only while
gta6rt is not running (the runtime holds the pack's files open). A manifest of what each module now points at is
written to <pack>/library/hybrid_manifest.json.
"""
import argparse
import json
import os
import shutil
import subprocess
import sys

ap = argparse.ArgumentParser()
ap.add_argument("pack")
ap.add_argument("--old-lib", required=True)
ap.add_argument("--new-lib", required=True)
ap.add_argument("--new-names")
ap.add_argument("--old-names")
a = ap.parse_args()

# the runtime holds the pack open while it runs; replacing files under it would corrupt the run or fail half-way
tasks = subprocess.run(["tasklist", "/FI", "IMAGENAME eq gta6rt.exe"], capture_output=True, text=True).stdout
if "gta6rt.exe" in tasks:
    sys.exit("gta6rt.exe is running; wait for the run to end before changing the pack")

lib = os.path.join(a.pack, "library")
index_path = os.path.join(lib, "index.json")
manifest_path = os.path.join(lib, "hybrid_manifest.json")


def names(path):
    if not path:
        return []
    with open(path, encoding="utf-8") as f:
        return [x.strip() for x in f if x.strip()]


with open(index_path, encoding="utf-8") as f:
    index = json.load(f)
manifest = {}
if os.path.exists(manifest_path):
    with open(manifest_path, encoding="utf-8") as f:
        manifest = json.load(f)

# old first, then new: a module named in both lists ends up new
for label, src_lib, wanted in (("old", a.old_lib, names(a.old_names)), ("new", a.new_lib, names(a.new_names))):
    with open(os.path.join(src_lib, "index.json"), encoding="utf-8") as f:
        src_index = json.load(f)
    for k in wanted:
        if k not in src_index:
            sys.exit(f"{k} is missing from {src_lib}")
    for k in wanted:
        dst = os.path.join(lib, k + ".spv")
        tmp = dst + ".tmp"
        shutil.copy(os.path.join(src_lib, k + ".spv"), tmp)
        if os.path.exists(dst):
            os.remove(dst)
        os.replace(tmp, dst)
        index[k] = src_index[k]
        manifest[k] = label
    print(f"{label}: {len(wanted)} modules")

tmp = index_path + ".tmp"
with open(tmp, "w", encoding="utf-8") as f:
    json.dump(index, f)
os.replace(tmp, index_path)
with open(manifest_path, "w", encoding="utf-8") as f:
    json.dump(manifest, f, indent=0, sort_keys=True)
print("done;", sum(1 for v in manifest.values() if v == "new"), "modules marked new in the manifest")
