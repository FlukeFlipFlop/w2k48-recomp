#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

"""Turn a preprocessed header into a declaration-only translation unit.

Ghidra's CParser (behind both its "Parse C Source" dialog and
tools/analysis/ghidra/VitaParseCHeaders.java) parses declarations only: an inline
function definition anywhere in the input aborts the whole parse. The
preprocessor cannot be asked for declarations alone, so this strips the bodies
afterwards.

A body is recognised as a brace at depth zero whose preceding non-space
character is ')'; struct, union and enum bodies are preceded by a tag name and
are kept, along with everything nested inside them (anonymous unions,
bitfields). The signature in front of a dropped body is left in place and
terminated, so a definition becomes a prototype.

Usage: ghidra_header_tu.py <preprocessed> <out.h>
"""
import sys


def strip_function_bodies(text):
	"""Return (declaration-only text, number of bodies dropped)."""
	out = []
	dropped = 0
	depth = 0          # brace depth in the text we are emitting
	i = 0
	n = len(text)

	while i < n:
		ch = text[i]
		if ch == "{":
			if depth == 0:
				j = i - 1
				while j >= 0 and text[j] in " \t\r\n":
					j -= 1
				if j >= 0 and text[j] == ")":
					d = 1
					i += 1
					while i < n and d:
						if text[i] == "{":
							d += 1
						elif text[i] == "}":
							d -= 1
						i += 1
					# A definition may also be followed by ';', which would
					# then be a stray empty declaration, so swallow it.
					k = i
					while k < n and text[k] in " \t\r\n":
						k += 1
					if k < n and text[k] == ";":
						i = k + 1
					dropped += 1
					out.append(";\n")
					continue
			depth += 1
		elif ch == "}":
			depth = max(0, depth - 1)
		out.append(ch)
		i += 1

	return "".join(out), dropped


def main():
	if len(sys.argv) != 3:
		sys.exit(__doc__)
	raw, dst = sys.argv[1], sys.argv[2]
	with open(raw, encoding="utf-8", errors="replace") as fh:
		text = fh.read()
	data, dropped = strip_function_bodies(text)
	with open(dst, "w", encoding="utf-8") as fh:
		fh.write(data)
	print(f"{dst}: {data.count(chr(10)) + 1} lines, {len(data)} bytes, "
		f"{dropped} function bodies dropped", file=sys.stderr)


if __name__ == "__main__":
	main()
