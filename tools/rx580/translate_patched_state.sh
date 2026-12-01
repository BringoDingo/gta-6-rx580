#!/bin/bash
# Translate a fixed set of library programs with the translator of <base commit> plus some of the commits that came after
# it, applied in order (their changes to tools/ only). Builds states that no commit of the history has: a pull request's
# commits one at a time on top of the tree it was merged into.
#
#   translate_patched_state.sh <label> <base sha> <names file> <disasm dir> <out dir> [commit ...]
#
# Writes <out dir>/<label>/<module>/{<module>.spv,index.json} (assemble_state_lib.py merges them into a library folder)
# and prints "<label>\t<module>\t<md5>" lines. Flags the translator does not know are left out, as commit_prefilter.sh does.
set -u
LABEL=${1:?label}; BASE=${2:?base sha}; NAMES=${3:?names file}; SRC=${4:?disasm dir}; OUT=${5:?out dir}; shift 5
REPO=$(cd "$(dirname "$0")/../.." && pwd)
WORK=${TEMP:-/tmp}/xo_patched_$LABEL
mkdir -p "$WORK" "$OUT/$LABEL"
git -C "$REPO" archive "$BASE" tools | tar -x -C "$WORK"
for c in "$@"; do
  # a commit's change to tools/ as a patch; --3way lets a commit made on another base still apply where it can
  if ! git -C "$REPO" diff "$c^" "$c" -- tools | git -C "$WORK" apply --directory=. --3way 2>/dev/null; then
    git -C "$REPO" diff "$c^" "$c" -- tools > "$WORK/p.diff"
    (cd "$WORK" && patch -p1 --forward < p.diff > "$OUT/$LABEL/patch_$c.log" 2>&1) || echo "[patched] $c did not apply cleanly (see patch_$c.log)" >&2
  fi
done
# POST_EDIT: a shell command run in the exported tree after the patches (for a change no commit makes, such as one line removed)
[ -n "${POST_EDIT:-}" ] && (cd "$WORK" && eval "$POST_EDIT")
help=$(python -I "$WORK/tools/rdna2spirv.py" --help 2>&1)
flags="--no-asm --mesh-compute --pc-tail-ubo --descriptor-hash fnv1a --no-validate"
echo "$help" | grep -q -- "--descriptor-table" && flags="$flags --descriptor-table plain"
echo "$help" | grep -q -- "--wave64-graphics" && flags="$flags --wave64-graphics off"
tr -d '\015' < "$NAMES" | xargs -P 6 -I{} sh -c "mkdir -p '$OUT/$LABEL/{}' && python -I '$WORK/tools/rdna2spirv.py' '$SRC/{}.s' --out '$OUT/$LABEL/{}' $flags > '$OUT/$LABEL/{}/log.txt' 2>&1"
for n in $(tr -d '\015' < "$NAMES"); do
  f="$OUT/$LABEL/$n/$n.spv"
  if [ -f "$f" ]; then echo "$LABEL	$n	$(md5sum < "$f" | cut -d' ' -f1)"; else echo "$LABEL	$n	FAILED"; fi
done
