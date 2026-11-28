#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

# Build the A13 frontend-coverage harness. See docs/notes/recompiler-frontend.md.
#
# Links dynarmic's *frontend* only: the decoder, the A32 IR emitter and the IR
# infrastructure. No CPU, no backend, no memory model - the harness supplies its own
# TranslateCallbacks reading the decrypted eboot's PT_LOAD segments.
#
# The source list is derived from dynarmic's own src/dynarmic/CMakeLists.txt so it
# cannot drift from the revision Vita3K vendors, minus backend/ (JIT code generation)
# and minus the A64 frontend. mcl provides the assertion sink the IR uses.
set -euo pipefail

root=$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)
vita3k=${VITA3K_DIR:-$root/Vita3K}
case $vita3k in /*) ;; *) vita3k=$root/$vita3k ;; esac
dyn=$vita3k/external/dynarmic
out=${1:-$root/build/frontend-coverage}

if [[ ! -f $dyn/src/dynarmic/CMakeLists.txt ]]; then
    echo "error: $dyn not found (the dynarmic Vita3K vendors)" >&2
    exit 1
fi

mapfile -t sources < <(python3 - "$dyn" <<'PY'
import re, sys, pathlib

dyn = pathlib.Path(sys.argv[1])
text = (dyn / "src/dynarmic/CMakeLists.txt").read_text()
# backend/ is JIT code generation, frontend/A64/ is a frontend we do not lift from,
# the a64_* IR passes only ever run on A64 blocks, and the rest reach for
# host-architecture leaves (xbyak, Zydis, oaknut, LLVM) that only the CPU needs.
# Everything that is decoder + IR + IR helpers stays.
skip = ("backend/", "frontend/A64/", "frontend/A32/disassembler/", "ir/opt/a64_",
        "common/spin_lock_", "common/x64_disassemble.cpp", "common/llvm_disassemble.cpp")
blocks = re.findall(r"add_library\(dynarmic(.*?)\n\)", text, re.S)
blocks += re.findall(r"target_sources\(dynarmic PRIVATE(.*?)\n\)", text, re.S)
keep, seen = [], set()
for block in blocks:
    for line in block.splitlines():
        line = line.strip()
        if not line.endswith(".cpp"):
            continue
        # a64_types.cpp is only the A64 register/condition name tables, which IR block
        # dumping needs; from the rest of the A64 frontend we lift nothing.
        if line.startswith(skip) and line != "frontend/A64/a64_types.cpp":
            continue
        if line not in seen:
            seen.add(line)
            keep.append(str(dyn / "src/dynarmic" / line))
print("\n".join(keep))
PY
)
sources+=("$dyn/externals/mcl/src/assert.cpp")

echo "objects: ${#sources[@]}" >&2
mkdir -p "$(dirname "$out")"

# Each translation unit is compiled on its own and cached in $objdir, so a change to
# main.cpp relinks instead of recompiling all of dynarmic. Delete $objdir after changing
# the flags below.
jobs=${JOBS:-4}
objdir="$out.objects"
cflags=(-std=c++20 -O2 -g -w -DFMT_HEADER_ONLY
        -I"$dyn/src"
        -I"$dyn/externals/fmt/include"
        -I"$dyn/externals/mcl/include"
        -I"$dyn/externals/robin-map/include")

object_of() {
    printf '%s/%s.o' "$objdir" "$(printf '%s' "$1" | sed 's|[^A-Za-z0-9._]|_|g')"
}

mkdir -p "$objdir"
pending=()
for src in "$root/src/recompiler/walker/main.cpp" "${sources[@]}"; do
    [[ $(object_of "$src") -nt $src ]] || pending+=("$src")
done
objects=()
for src in "$root/src/recompiler/walker/main.cpp" "${sources[@]}"; do
    objects+=("$(object_of "$src")")
done

echo "compiling ${#pending[@]} of ${#objects[@]} objects, $jobs at a time" >&2
running=0
for src in "${pending[@]}"; do
    obj="$(object_of "$src")"
    # Remove it first: a compile that fails must not leave the last good object behind for
    # the link to pick up, which is how a stale object silently ships old code.
    rm -f "$obj"
    g++ "${cflags[@]}" -c "$src" -o "$obj" &
    running=$((running + 1))
    if ((running >= jobs)); then
        wait -n
        running=$((running - 1))
    fi
done
wait

g++ -o "$out" "${objects[@]}"
echo "built $out" >&2
