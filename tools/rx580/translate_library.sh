#!/bin/bash
# Translate every library compute program (<work>/shaders/library/disasm/*.s) into a folder, N shards in parallel,
# then merge the shard indexes. Used to build comparison packs (shader-pack bisecting, see docs/rx580/STATUS.txt).
#   translate_library.sh <work>/shaders/library/disasm <out dir> [descriptor-hash] [descriptor-table] [shards]
# Example (current translator, old hash, plain table layout):
#   translate_library.sh D:/Dev/work/shaders/library/disasm D:/Dev/work/shaders/lib_plain fnv1a plain 10
# Extra rdna2spirv.py flags go in the EXTRA environment variable, e.g. EXTRA=--int64-addresses.
set -e
SRC=${1:?disasm dir}; OUT=${2:?out dir}; HASH=${3:-fnv1a}; TABLE=${4:-tagged}; N=${5:-10}
HERE=$(cd "$(dirname "$0")/../.." && pwd)
mkdir -p "$OUT"
for i in $(seq 0 $((N-1))); do
  python -I "$HERE/tools/rdna2spirv.py" "$SRC" --out "$OUT" --shard $i/$N --no-asm --mesh-compute --pc-tail-ubo \
    --descriptor-hash "$HASH" --descriptor-table "$TABLE" --no-validate --wave64-graphics off $EXTRA > "$OUT/shard$i.log" 2>&1 &
done
wait
python -I "$HERE/tools/rdna2spirv.py" "$SRC" --out "$OUT" --merge
echo "done: $(ls "$OUT"/*.spv | wc -l) modules in $OUT"
