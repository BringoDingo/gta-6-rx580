#!/bin/bash
# Translator-commit pre-filter: translate a fixed set of library programs at many translator revisions and record the
# MD5 of each output, so revisions that change the output can be told apart without running the game.
#
#   commit_prefilter.sh <commits file: one sha per line, first field> <names file> <disasm dir> <results tsv> [workdir]
#
# For each distinct translator state (the blob ids of the files the translator imports, so commits that only touch
# other tools are one state) the tools/ tree is exported with `git archive` into <workdir> (default $TEMP/xo_tree),
# every named program is translated with the flags the old and the plain comparison packs use, the output's MD5 is
# appended to <results tsv> as "<sha>\t<module>\t<md5>", and the tree is removed. Flags a revision does not know
# (--descriptor-table, --wave64-graphics) are left out, so an old revision runs with what it has.
# KEEP_DIR=<dir> keeps each state's translated .spv files in <dir>/<sha>/.
# KEEP_FULL=<dir> keeps each state's whole translator output (with the index.json files) in <dir>/<sha>/.
# Run it while no game is running: it keeps six translator processes busy.
set -u
COMMITS=${1:?commits file}; NAMES=${2:?names file}; SRC=${3:?disasm dir}; RESULTS=${4:?results tsv}
WORK=${5:-${TEMP:-/tmp}/xo_tree}
REPO=$(cd "$(dirname "$0")/../.." && pwd)
FILES="tools/rdna2spirv.py tools/cfg_structure.py tools/file_mode.py tools/fssm_header.py tools/fssm_unpack.py tools/lane_masks.py tools/replace_retry.py tools/report_paths.py tools/shader_ir.py tools/shader_meta.py tools/shader_stage_manifest.py tools/spirv_loop_guard.py tools/spirv_stubs.py tools/wave64_emulate_opt.py tools/wave64_halves.py tools/mesh_compute_vs.py"
mkdir -p "$WORK"; touch "$RESULTS"
declare -A seen
while read -r sha rest; do
  [ -z "$sha" ] && continue
  grep -q "^$sha	" "$RESULTS" && continue
  key=""
  for f in $FILES; do key="$key $(git -C "$REPO" rev-parse -q --verify "$sha:$f" 2>/dev/null || echo none)"; done
  if [ -n "${seen[$key]:-}" ]; then
    echo "$sha	=	${seen[$key]}" >> "$RESULTS"   # same translator files as an earlier revision
    continue
  fi
  seen[$key]=$sha
  dir="$WORK/$sha"; rm -rf "$dir"; mkdir -p "$dir"
  git -C "$REPO" archive "$sha" tools | tar -x -C "$dir"
  help=$(python -I "$dir/tools/rdna2spirv.py" --help 2>&1)
  flags="--no-asm --mesh-compute --pc-tail-ubo --descriptor-hash fnv1a --no-validate"
  echo "$help" | grep -q -- "--descriptor-table" && flags="$flags --descriptor-table plain"
  echo "$help" | grep -q -- "--wave64-graphics" && flags="$flags --wave64-graphics off"
  out="$WORK/out_$sha"; rm -rf "$out"; mkdir -p "$out"
  tr -d '\r' < "$NAMES" | xargs -P 6 -I{} sh -c "mkdir -p '$out/{}' && python -I '$dir/tools/rdna2spirv.py' '$SRC/{}.s' --out '$out/{}' $flags > '$out/{}/log.txt' 2>&1"
  for n in $(tr -d '\r' < "$NAMES"); do
    f="$out/$n/$n.spv"
    if [ -f "$f" ]; then echo "$sha	$n	$(md5sum < "$f" | cut -d" " -f1)" >> "$RESULTS"; else echo "$sha	$n	FAILED" >> "$RESULTS"; fi
  done
  echo "[prefilter] $sha done ($(date +%H:%M:%S)), flags: $flags" >&2
  if [ -n "${KEEP_DIR:-}" ]; then mkdir -p "$KEEP_DIR/$sha"; for n in $(tr -d '' < "$NAMES"); do cp "$out/$n/$n.spv" "$KEEP_DIR/$sha/" 2>/dev/null; done; fi
  if [ -n "${KEEP_FULL:-}" ]; then mkdir -p "$KEEP_FULL/$sha"; cp -r "$out"/. "$KEEP_FULL/$sha/"; fi
  rm -rf "$dir" "$out"
done < "$COMMITS"
echo "[prefilter] finished" >&2
