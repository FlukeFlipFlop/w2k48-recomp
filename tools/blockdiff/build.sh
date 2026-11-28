#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

# Build the block-level differential. See docs/notes/block-differential.md.
#
# It links two things that are built separately, and links them rather than rebuilding:
#
#   * dynarmic's A32 frontend *and* x64 backend, through the opcode fuzzer's build script -
#     that script derives its source list from dynarmic's own CMakeLists.txt, so this cannot
#     drift from the revision Vita3K vendors, and it caches one object per source file under
#     build/opcode-fuzz/, which is shared with the fuzzer so the ~200 dynarmic objects
#     are compiled once for both tools;
#   * the runtime's own generated C - the same object files `make` built for the game, out of
#     build/parts-32 -, because the point is to compare *these* compiled blocks against
#     the JIT. They are already there after `make`; this script checks rather than rebuilds,
#     since the main build belongs to the Makefile.
#
# Usage: JOBS=2 tools/blockdiff/build.sh
set -euo pipefail

here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
root=$(cd "$here/../.." && pwd)
out=$root/build/blockdiff

objects=()
shopt -s nullglob
for object in "$root"/build/parts-*/guest_blocks_part*.o \
              "$root"/build/parts-*/guest_blocks_table.o; do
    objects+=("$object")
done
shopt -u nullglob
if ((${#objects[@]} == 0)); then
    echo "error: no generated objects in $root/build/parts-*: run 'make -j4' first" >&2
    exit 1
fi
# One object directory only: two vintages would define the same block names twice.
newest=$(printf '%s\n' "${objects[@]}" | sed 's|/guest_blocks_part[0-9]*\.o$||;s|/guest_blocks_table\.o$||' | sort -u)
if (($(wc -l <<<"$newest") != 1)); then
    echo "error: several object directories exist ($(tr '\n' ' ' <<<"$newest"))" >&2
    exit 1
fi
parts_dir=$newest
for stale in "$root/build/parts-32/guest_blocks.h" "$root/build/generated/guest_blocks.h"; do
    if [[ -f $stale && $stale -nt ${objects[0]} ]]; then
        echo "note: $(basename "$(dirname "$stale")") is newer than the objects: run 'make -j4'" >&2
    fi
done

# The dynarmic half: the same script the fuzzer uses, with a source file of ours. It caches
# its objects under build/opcode-fuzz/dynarmic.objects, which the fuzzer also uses.
# Where the dynarmic objects already are: the fuzzer's directory if it has been built (then
# nothing is recompiled), otherwise a directory of this tool's own.
dynobj=$root/build/opcode-fuzz/dynarmic.objects
if [[ -d $root/build/opcode-fuzz/fuzz.objects ]]; then
    dynobj=$root/build/opcode-fuzz/fuzz.objects
fi
DYNOBJ=${DYNOBJ:-$dynobj} JOBS=${JOBS:-2} LINK_EXTRA="${objects[*]}" \
    OUT=$root/build/blockdiff/blockdiff "$root/tests/opcode-fuzz/build.sh" "$here/blockdiff.cpp"

echo "built $out" >&2
