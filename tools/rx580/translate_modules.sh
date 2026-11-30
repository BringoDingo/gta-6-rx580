#!/bin/bash
# Translate single library programs, one process each (about 2 s apiece, 8 at a time), into <out>/<name>/.
#   translate_modules.sh <names file, one lib_cs_NNNNN per line> <disasm dir> <out dir> [hash] [table]
# A directory source needs the sibling fspx/ and ../index.json, so single .s files are the way to pick a subset.
set -e
NAMES=${1:?names file}; SRC=${2:?disasm dir}; OUT=${3:?out dir}; HASH=${4:-fnv1a}; TABLE=${5:-plain}
HERE=$(cd "$(dirname "$0")/../.." && pwd)
mkdir -p "$OUT"
tr -d '\r' < "$NAMES" | xargs -P 8 -I{} sh -c "mkdir -p '$OUT/{}' && python -I '$HERE/tools/rdna2spirv.py' '$SRC/{}.s' --out '$OUT/{}' \
  --no-asm --mesh-compute --pc-tail-ubo --descriptor-hash $HASH --descriptor-table $TABLE --no-validate --wave64-graphics off > '$OUT/{}/log.txt' 2>&1"
