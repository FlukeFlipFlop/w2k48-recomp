#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

# Preprocess the C runtime headers (newlib, from the arm-vita-eabi toolchain)
# into a declaration-only translation unit for Ghidra.
#
# The SDK suite (vita_headers_to_ghidra.sh, in the private companion) covers the psp2 API. This
# suite covers what it does not: plain C library calls (printf, malloc, memcpy,
# the float math functions, time, sockets) that the game imports from
# SceLibc/SceLibm, plus the C++/libgcc runtime ABI by hand
# (tools/analysis/c-headers/vita-runtime.h).
#
# Unlike the SDK suite this one needs the real target toolchain, because the
# point is to read newlib's own headers rather than shims:
#
#     ~/opt/vitasdk   (vitasdk-bootstrap-x86_64-linux-gnu, see docs/notes/environment.md)
#
# Usage: tools/analysis/c_runtime_headers_to_ghidra.sh [out.h]
set -euo pipefail

root=$(cd "$(dirname "$0")/../.." && pwd)
out="${1:-$root/work/ghidra-headers/c-runtime.h}"
vitasdk="${VITASDK:-$HOME/opt/vitasdk}"
cpp_bin="${ARM_VITA_EABI_GCC:-$vitasdk/bin/arm-vita-eabi-gcc}"

if [ ! -x "$cpp_bin" ]; then
	echo "error: $cpp_bin not found; set VITASDK to the vitasdk root" >&2
	exit 1
fi

mkdir -p "$(dirname "$out")"
raw=$(mktemp)
trap 'rm -f "$raw"' EXIT

# -P  drop line markers: CParser only wants declarations
# The -D block neutralises the qualifier spellings CParser cannot parse, plus the
# static/inline storage classes, which it also rejects. The target preprocessor
# already resolves its own include paths (gcc's builtin dirs + the newlib tree),
# so no explicit -I is needed for the standard headers.
#
# -std=gnu17: gcc 15 defaults to C23, whose stddef.h defines nullptr_t through
#   __typeof__ -- a GCC extension CParser does not implement, and a single bad
#   declaration costs the whole parse.
# __builtin_va_list: gcc's builtin, unknown to CParser, so give it the type the
#   ABI actually uses.
"$cpp_bin" -E -P -x c \
	-I "$root/tools/analysis/c-headers" \
	-D__VITA__ -D__SCE__ \
	-std=gnu17 \
	-D'__builtin_va_list=void *' \
	-D'_Static_assert(c,m)=' \
	-D'__attribute__(x)=' -D'__attribute(x)=' \
	-D'__extension__=' -D'__inline=' -D'__inline__=' \
	-D'restrict=' -D'__restrict=' -D'__restrict__=' \
	-D'__const=' -D'__const__=' \
	-D'__volatile=' -D'__volatile__=' -D'__signed__=signed' \
	-D'__asm__(x)=' -D'__asm(x)=' \
	-D'__declspec(x)=' -D'__cdecl=' -D'__stdcall=' \
	-D'__nonnull(x)=' -D'__format(x,y)=' -D'__pure2=' -D'__packed=' \
	-D'__malloc_like=' -D'__always_inline=' \
	-D'__builtin_bswap32(x)=(x)' -D'__builtin_bswap16(x)=(x)' \
	-D'static=' -D'inline=' \
	"$root/tools/analysis/c-headers/c-runtime.h" > "$raw"

python3 "$root/tools/analysis/ghidra_header_tu.py" "$raw" "$out"
