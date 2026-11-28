#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

"""Audit the runtime's HLE handlers against the guest prototypes.

The runtime answers an import by reading `GuestCtx` directly, so the handler *is* the calling
convention: where a guest prototype says `float`, the value is in s0..s15 and not in r0..r3, and a
64-bit argument takes two registers. A handler that gets that wrong still returns 0 and still looks
like it worked - `sceGxmSetViewport` built a 0x0 viewport out of integer-register leftovers, and
every float libm call computed from garbage, for as long as the runtime existed.

This prints, for every import the runtime answers whose Vita3K prototype takes or returns a
float/double (or a 64-bit value, or a struct by value), the handler's source line, so the mismatch
can be read off instead of guessed at.

    tools/hle_abi_audit.py            # the whole table
    tools/hle_abi_audit.py --float    # only float/double
    tools/hle_abi_audit.py --name sceGxm
"""

import argparse
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
VITA3K_MODULES = os.path.join(ROOT, "Vita3K", "vita3k", "modules")
RUNTIME_HLE = os.path.join(ROOT, "src", "runtime", "hle.c")

EXPORT_RE = re.compile(r"^\s*(?:DECL_)?EXPORT\s*\(\s*([^,]+?)\s*,\s*(\w+)\s*,\s*(.*?)\)\s*[{;]?\s*$")


def split_params(text):
    params, depth, current = [], 0, ""
    for char in text:
        if char in "(<{":
            depth += 1
        elif char in ")>}":
            depth -= 1
        if char == "," and depth == 0:
            params.append(current.strip())
            current = ""
        else:
            current += char
    if current.strip():
        params.append(current.strip())
    return params


def load_prototypes():
    """(library function name) -> (return type, [parameter types]) from Vita3K's EXPORT lines."""
    prototypes = {}
    for base, _, files in os.walk(VITA3K_MODULES):
        for name in files:
            if not name.endswith(".cpp"):
                continue
            path = os.path.join(base, name)
            with open(path, encoding="utf-8", errors="replace") as handle:
                for line in handle:
                    match = EXPORT_RE.match(line)
                    if match is None:
                        continue
                    ret, function, rest = match.group(1).strip(), match.group(2), match.group(3)
                    if rest.strip() in ("", "void"):
                        continue
                    params = split_params(rest)
                    prototypes[function] = (ret, params)
    return prototypes


def load_handlers():
    """Import name -> (library, handler, source line) from the runtime's table."""
    handlers = {}
    table_entry = re.compile(r'\{"([^"]+)",\s*"([^"]+)",\s*(\w+)\}')
    with open(RUNTIME_HLE, encoding="utf-8") as handle:
        for number, line in enumerate(handle, 1):
            for library, name, handler in table_entry.findall(line):
                handlers[name] = (library, handler, number)
    return handlers


def classify(prototype):
    ret, params = prototype
    reasons = []
    if ret in ("float", "double"):
        reasons.append("returns " + ret)
    for param in params:
        bare = param.replace("*", "* ").split("(")[-1].replace("const", "").strip()
        if re.search(r"\b(float|double)\b", param):
            reasons.append("takes " + bare)
        elif re.search(r"\b(u?int64_t|u?int64|SceUInt64|SceInt64|long long)\b", param) and "*" in param:
            reasons.append("takes 64-bit " + bare)
        elif re.search(r"\b(u?int32_t|unsigned int|int)\b\s*\*", param):
            reasons.append("takes pointer " + bare)
        elif "..." in param:
            reasons.append("varargs")
        elif re.search(r"\b(uint64_t|int64_t|SceUInt64|SceInt64|long long|u64|s64)\b", param) and "*" not in param:
            # a 64-bit value takes two argument registers (an even/odd pair): an argument index
            # into r0..r3 does not name it.
            reasons.append("takes 64-bit value " + bare)
    # floats matter most: they are the ones that are not where an integer read looks.
    return [reason for reason in reasons if "float" in reason or "double" in reason], reasons


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--float", action="store_true", help="only float/double signatures")
    parser.add_argument("--name", default="", help="only imports whose name contains this")
    args = parser.parse_args()

    prototypes = load_prototypes()
    handlers = load_handlers()
    print(f"runtime answers {len(handlers)} imports; {len(prototypes)} Vita3K prototypes parsed", file=sys.stderr)

    rows = []
    for name, (library, handler, line) in sorted(handlers.items()):
        if args.name and args.name not in name:
            continue
        prototype = prototypes.get(name)
        if prototype is None:
            continue
        float_reasons, all_reasons = classify(prototype)
        if args.float and not float_reasons:
            continue
        if not all_reasons:
            continue
        rows.append((name, library, handler, line, ", ".join(all_reasons), bool(float_reasons)))

    width = max((len(row[0]) for row in rows), default=10)
    for name, library, handler, line, reasons, floats in rows:
        marker = "FLOAT" if floats else "     "
        print(f"{marker} {library}:{name.ljust(width)}  {handler}:{line}  {reasons}")
    print(f"\n{len(rows)} imports with a signature worth checking, "
          f"{sum(1 for row in rows if row[5])} of them float/double", file=sys.stderr)
    return 0


if __name__ == "__main__":
    sys.exit(main())
