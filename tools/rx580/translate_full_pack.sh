#!/bin/bash
# Translate every stage into one shader pack with a chosen descriptor hash and the plain table layout, the way
# make_game.py's shader stage does, from listings that already exist, plus the steps a pack needs on a GPU without
# mesh shaders. Run it while no game is running.
#
#   translate_full_pack.sh <work>/shaders <out pack> <descriptor hash> [extra flags for the library pass only]
#
# Flags for every pass go in the COMMON_EXTRA environment variable, e.g. COMMON_EXTRA=--wave32-split-compute (a GPU
# whose only subgroup size is 64).
#
# Example (the library compute programs without the %pc-guard unwrap, docs/rx580/RUN_LOG.md bis25):
#   translate_full_pack.sh D:/Dev/work/shaders D:/Dev/work/shaders/spirv_nounwrap_fmix fnv1a_fmix32 --no-unwrap-pc-guards
#
# Passes: the carved game shaders, the upscaler's FSPX programs, XboxBvhBuilder's, the pipeline library (compute), the
# executable's own; then native_hashes.txt, the mesh vertex stages (tools/mesh_compute_vs.py: without them a
# mesh-as-compute pack draws no mesh geometry) and stage_facts.tsv. SHARDS (default 12) parallel processes.
set -eu
S=${1:?<work>/shaders}; OUT=${2:?out pack}; HASH=${3:?descriptor hash}; shift 3
LIBRARY_EXTRA="$*"
N=${SHARDS:-12}
HERE=$(cd "$(dirname "$0")/../.." && pwd)
T="$HERE/tools"
COMMON="--no-asm --mesh-compute --pc-tail-ubo --descriptor-hash $HASH --descriptor-table plain ${COMMON_EXTRA:-}"
mkdir -p "$OUT"
step() { echo "[pack] $(date +%H:%M:%S) $*"; }

sharded() {   # <listings> <out> <extra flags...>
  local src=$1 out=$2; shift 2
  mkdir -p "$out"
  local pids=()
  for i in $(seq 0 $((N - 1))); do
    python -I "$T/rdna2spirv.py" "$src" --out "$out" --shard $i/$N $COMMON --no-validate --wave64-graphics off "$@" > "$out/shard$i.log" 2>&1 &
    pids+=($!)
  done
  for p in "${pids[@]}"; do wait "$p" || echo "[pack] a shard exited with $? (see $out/shard*.log)"; done
  python -I "$T/rdna2spirv.py" "$src" --out "$out" --merge > "$out/merge.log" 2>&1
}
one() {       # <listings> <out> <extra flags...>
  local src=$1 out=$2; shift 2
  mkdir -p "$out"
  python -I "$T/rdna2spirv.py" "$src" --out "$out" $COMMON "$@" > "$out.log" 2>&1
}

step "game shaders ($N shards)"; sharded "$S/dxbc/disasm" "$OUT"
step "FSPX programs";            one "$S/fspx/disasm" "$OUT/fspx"
step "BVH builder programs";     one "$S/bvh/disasm" "$OUT/bvh" --max-shared-memory 32768
step "pipeline library ($N shards) $LIBRARY_EXTRA"; sharded "$S/library/disasm" "$OUT/library" $LIBRARY_EXTRA
step "executable programs";      one "$S/exe/disasm" "$OUT/exe"
step "native pipeline index"
python -I -c "import sys; sys.path.insert(0, sys.argv[1]); import native_pso_hashes as t; n = t.build(sys.argv[2], sys.argv[3]); t.write(sys.argv[3], n); print(len(n), 'native shader digests')" "$T" "$S/dxbc" "$OUT"
step "mesh vertex stages"
python -I "$T/mesh_compute_vs.py" "$OUT" > "$OUT/mesh_vs.log" 2>&1
step "stage facts"
python -I "$T/stage_facts.py" "$OUT" --jobs "$N" > "$OUT/stage_facts.log" 2>&1
step "done"
