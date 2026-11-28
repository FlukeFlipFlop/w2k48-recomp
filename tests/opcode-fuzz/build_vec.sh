#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

# Build the per-opcode differential fuzzer. See docs/notes/opcode-fuzzing.md.
# Same as build.sh but the C rule tables come from
# gen_rules_vec.py (the FN_VEC --vec tables). Output: build/opcode-fuzz/fuzz-vec. Run: JOBS=2 bash tests/opcode-fuzz/build_vec.sh && build/opcode-fuzz/fuzz-vec --iterations 16
#
# Links dynarmic twice-over: the A32 frontend (decoder + IR emitter, so the IR can be
# dumped) *and* the x64 backend (the JIT that gives the reference semantics). The
# frontend-coverage harness in ../frontend-coverage deliberately drops the backend; this
# one keeps it, which is the whole point.
#
# Source lists are derived from dynarmic's own src/dynarmic/CMakeLists.txt, the same way
# frontend-coverage/build.sh does it, so they cannot drift from the revision Vita3K
# vendors. Two things need adjusting for the backend:
#
#   * the sources behind `target_architecture_specific_sources(dynarmic "x86_64" ...)` are
#     not in an add_library() block, so that macro is parsed too - and the A64 frontend and
#     the A64/Arm64/RISC-V backends are dropped, since this machine is x86-64 and the game
#     is A32;
#   * common/x64_disassemble.cpp is dropped and replaced by disassemble-stub.cpp: it is
#     the one place the backend reaches for Zydis, and the harness never disassembles.
#
# Usage: build.sh [target]        target is a .cpp file name here (default: fuzz.cpp)
set -euo pipefail

here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
root=$(cd "$here/../.." && pwd)
dyn=$root/Vita3K/external/dynarmic
target=${1:-fuzz.cpp}
out=$root/build/opcode-fuzz/fuzz-vec

if [[ ! -f $dyn/src/dynarmic/CMakeLists.txt ]]; then
    echo "error: $dyn not found (the dynarmic Vita3K vendors)" >&2
    exit 1
fi

# The C half of the fuzzer is generated from the emitter's own rule tables, so it cannot
# drift from what the recompiler actually emits. See gen_rules.py.
python3 "$here/gen_rules_vec.py" "$here/generated_rules.h"

mapfile -t sources < <(python3 - "$dyn" <<'PY'
import sys, pathlib

dyn = pathlib.Path(sys.argv[1])
lines = (dyn / "src/dynarmic/CMakeLists.txt").read_text().splitlines()

# Mirrors frontend-coverage/build.sh: everything that is decoder + IR + IR helpers stays.
skip = ("frontend/A64/", "frontend/A32/disassembler/", "ir/opt/a64_",
        "backend/arm64/", "backend/riscv64/",
        "backend/x64/a64_", "backend/x64/riscv",
        "common/x64_disassemble.cpp", "common/llvm_disassemble.cpp",
        "common/spin_lock_arm64.cpp",
        "interface/A64/")
# Handlers for other hosts.
extra_skip = ("exception_handler_macos", "exception_handler_windows")


def wanted(line):
    if not line.endswith(".cpp"):
        return None
    # a64_types.cpp is only the A64 register/condition name tables, which IR block dumping
    # needs; from the rest of the A64 frontend we lift nothing.
    if line.startswith(skip) and line != "frontend/A64/a64_types.cpp":
        return None
    if any(s in line for s in extra_skip):
        return None
    return line


keep, seen = [], set()


def add(line):
    line = wanted(line.strip())
    if line and line not in seen:
        seen.add(line)
        keep.append(str(dyn / "src/dynarmic" / line))


def block(start):
    """The lines of the call whose opening line is `start`, up to its closing paren."""
    for line in lines[start:]:
        stripped = line.strip()
        if stripped.startswith(")"):
            return
        yield line


for number, line in enumerate(lines):
    stripped = line.strip()
    if stripped.startswith("add_library(dynarmic"):
        for inner in block(number):
            add(inner)
    elif stripped.startswith("target_sources(dynarmic PRIVATE"):
        for inner in block(number):
            add(inner)
    elif stripped.startswith('target_architecture_specific_sources(dynarmic "x86_64"'):
        for inner in block(number):
            add(inner)

print("\n".join(keep))
PY
)
sources+=("$dyn/externals/mcl/src/assert.cpp" "$here/disassemble-stub.cpp"
          # The platform exception handler lives outside the add_library()/arch blocks, in
          # a per-OS if(). This is the one a Linux host needs; the others are skipped by
          # extra_skip above.
          "$dyn/src/dynarmic/backend/exception_handler_posix.cpp")

echo "dynarmic objects: ${#sources[@]}" >&2

jobs=${JOBS:-2}
# DYNOBJ lets a second tool (tools/blockdiff) share this object directory, which is a
# per-source cache: the ~200 dynarmic objects are then compiled once for both. The target's
# own object still lives here too, keyed by its path, so nothing is shared that should not be.
objdir=${DYNOBJ:-$out.objects}
# DYNARMIC_ENABLE_CPU_FEATURE_DETECTION mirrors how Vita3K builds dynarmic, and it is also
# what makes the FP-to-fixed opcodes constructible: without SSE4.1 dynarmic falls back to a
# lookup table whose key does not match the emitter's argument types, and the lookup throws.
# Change these flags and delete $objdir.
cflags=(-std=c++20 -O2 -g -w -DFMT_HEADER_ONLY -DDYNARMIC_ENABLE_CPU_FEATURE_DETECTION=1
        -I"$dyn/src"
        -I"$dyn/externals/fmt/include"
        -I"$dyn/externals/mcl/include"
        -I"$dyn/externals/robin-map/include"
        -I"$dyn/externals/xbyak"
        -I"$root/src/runtime"
        # The generated block table and import list, for tools that compare the runtime's
        # own compiled blocks (tools/blockdiff) rather than only building IR.
        -I"$root/build/generated"
        -I"$here")

object_of() {
    printf '%s/%s.o' "$objdir" "$(printf '%s' "$1" | sed 's|[^A-Za-z0-9._]|_|g')"
}

mkdir -p "$objdir" "$(dirname "$out")"
case $target in /*) main=$target ;; *) main="$here/$target" ;; esac
all=("$main" "${sources[@]}")
objects=()
for src in "${all[@]}"; do
    objects+=("$(object_of "$src")")
done

pending=()
for src in "${all[@]}"; do
    [[ $(object_of "$src") -nt $src ]] || pending+=("$src")
done
# The generated headers are included by the harness, so a regenerated header has to
# invalidate the harness object even though it is newer than nothing.
for header in "$here/generated_rules.h" "$here/generated_cases.h"; do
    # shellcheck disable=SC2012
    if [[ -f $header && $header -nt $(object_of "$main") ]]; then
        pending+=("$main")
    fi
done

# Deduplicate while keeping order.
mapfile -t pending < <(printf '%s\n' "${pending[@]}" | awk 'NF && !seen[$0]++')

echo "compiling ${#pending[@]} of ${#objects[@]} objects, $jobs at a time" >&2
logdir="$objdir/logs"
mkdir -p "$logdir"
: > "$out.failures"
running=0
for src in "${pending[@]}"; do
    obj="$(object_of "$src")"
    log="$logdir/$(basename "$obj").log"
    # Remove the object first: a compile that fails must not leave the last good object
    # behind for the link to pick up, which is how a stale object silently ships old code.
    # Failures are collected rather than aborting, so one broken source does not hide the
    # errors in the next twenty.
    rm -f "$obj" "$log"
    (
        if ! g++ "${cflags[@]}" -c "$src" -o "$obj" 2>"$log"; then
            echo "FAIL $src" >> "$out.failures"
        fi
        rm -f "$log"
    ) &
    running=$((running + 1))
    if ((running >= jobs)); then
        wait -n
        running=$((running - 1))
    fi
done
wait

if [[ -s $out.failures ]]; then
    echo "compile failures:" >&2
    sed 's/^/  /' "$out.failures" >&2
    exit 1
fi

# LINK_EXTRA: space-separated extra objects or libraries to link in. tools/blockdiff uses
# it to link the runtime's own generated block objects, which the Makefile built: the point
# of that tool is to compare *those* compiled blocks against the JIT.
g++ -o "$out" "${objects[@]}" ${LINK_EXTRA:-} -lm
echo "built $out" >&2
