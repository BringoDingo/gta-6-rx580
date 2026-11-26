#!/usr/bin/env python3
"""Write <spirv dir>/stage_facts.tsv: what graphics PSO creation needs to know about each translated module, so that
creating tens of thousands of PSOs opens none of the module files (on a hard disk each open costs several ms).

One line per .spv under the folder: <path relative to it, '/'-separated> TAB <file size> TAB <fully_covered 0|1> TAB
<post_depth 0|1>. The two flags come from the module's header (capabilities and execution modes come before every
debug, annotation and type instruction), the same scan as conservative_raster::inner_coverage_header.

    python -I tools/stage_facts.py <spirv dir> [--jobs N]
"""
import os
import struct
import sys
from concurrent.futures import ThreadPoolExecutor

HEAD = 64 * 1024


def facts(path):
    try:
        size = os.path.getsize(path)
        with open(path, 'rb') as f:
            data = f.read(HEAD)
    except OSError:
        return None
    words = len(data) // 4
    if words < 5:
        return None
    w = struct.unpack('<%dI' % words, data[:words * 4])
    if w[0] != 0x07230203:
        return None
    fully = post = False
    i = 5
    complete = False
    while i < words:
        count, op = w[i] >> 16, w[i] & 0xffff
        if not count:
            return None
        if op in (3, 4, 5, 6, 7, 8, 71, 72) or op >= 19:
            complete = True
            break
        if count > words - i:
            break
        if op == 17 and count >= 2 and w[i + 1] == 5265:
            fully = True
        if op == 16 and count >= 3 and w[i + 2] == 4446:
            post = True
        i += count
    if not complete:
        return None  # the runtime reads such a module itself
    return size, fully, post


def main(argv):
    if len(argv) < 2:
        sys.exit(__doc__)
    root = os.path.abspath(argv[1])
    jobs = 16
    if '--jobs' in argv:
        jobs = int(argv[argv.index('--jobs') + 1])
    paths = []
    for base, _, names in os.walk(root):
        for n in names:
            if n.endswith('.spv'):
                paths.append(os.path.join(base, n))
    paths.sort()
    out = os.path.join(root, 'stage_facts.tsv')
    tmp = out + '.tmp'
    done = skipped = 0
    with ThreadPoolExecutor(jobs) as pool, open(tmp, 'w', newline='\n') as f:
        for path, result in zip(paths, pool.map(facts, paths, chunksize=64)):
            if result is None:
                skipped += 1
                continue
            rel = os.path.relpath(path, root).replace(os.sep, '/')
            f.write('%s\t%d\t%d\t%d\n' % (rel, result[0], int(result[1]), int(result[2])))
            done += 1
    os.replace(tmp, out)
    print('%s: %d modules, %d left to the runtime' % (out, done, skipped))


if __name__ == '__main__':
    main(sys.argv)
