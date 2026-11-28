#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

"""Cross-check the sites the linear walk rejects against binutils and the image itself.

`frontend-coverage` reports two numbers that disagree: the linear walk rejects ~90
instructions, the reachable walk rejects none. That difference is only meaningful if the
rejected sites really are data inside a function's census range, so this gathers two
independent kinds of evidence for each site:

  * binutils' opinion. If objdump (the toolchain in ~/opt/vitasdk) also refuses to give
    the encoding a meaning - "undefined", or an instruction with illegal registers - then
    dynarmic is not the odd one out;
  * whether anything in the image points at the address, i.e. a 4-byte word equal to it
    (function pointer, jump table slot, literal pool entry). A site that nothing points
    at and that no direct branch reaches (the reachable walk settles that) is not code.

Usage:
    triage-gaps.py <elf> <harness-output.txt> [--objdump PATH]
"""

import argparse
import os
import re
import struct
import subprocess
import sys

SITE = re.compile(
    r"^\s*(?P<mode>arm|thumb)\s+(?P<kind>\w+)\s+@ (?P<pc>0x[0-9a-f]{8})\s+"
    r"(?P<encoding>.+?)\s+\((?P<function>\S+)\)\s*$")


class Segments:
    """The loaded PT_LOAD segments, as (vaddr, bytes)."""

    def __init__(self, path):
        data = open(path, "rb").read()
        if data[:4] != b"\x7fELF":
            raise ValueError(f"{path}: not an ELF")
        (_, _, _, _, phoff, _, _, _, phentsize, phnum, _, _, _) = \
            struct.unpack_from("<HHIIIIIHHHHHH", data, 16)
        self.segments = []
        for i in range(phnum):
            off = phoff + i * phentsize
            p_type, p_offset, vaddr, _, filesz, _, _, _ = \
                struct.unpack_from("<IIIIIIII", data, off)
            if p_type == 1:
                self.segments.append((vaddr, data[p_offset:p_offset + filesz]))

    def containing(self, vaddr):
        for vaddr0, blob in self.segments:
            if vaddr0 <= vaddr < vaddr0 + len(blob):
                return vaddr0, blob
        return None

    def pointer_references(self, vaddr):
        """Every word in the image equal to vaddr, as a list of addresses."""
        needle = struct.pack("<I", vaddr)
        hits = []
        for vaddr0, blob in self.segments:
            start = 0
            while True:
                found = blob.find(needle, start)
                if found < 0:
                    break
                hits.append(vaddr0 + found)
                start = found + 1
        return hits


def objdump_opinion(objdump, segments, pc, thumb, tmpdir):
    """The disassembly objdump produces for the instruction at pc, with its encoding."""
    located = segments.containing(pc)
    if not located:
        return "not in a loaded segment", ""
    vaddr0, blob = located
    path = os.path.join(tmpdir, f"seg-{vaddr0:08x}.bin")
    if not os.path.exists(path):
        with open(path, "wb") as out:
            out.write(blob)
    args = [objdump, "-D", "-b", "binary", "-m", "arm", f"--adjust-vma=0x{vaddr0:x}"]
    if thumb:
        args += ["-M", "force-thumb"]
    # Start the stream exactly at pc so objdump decodes this encoding on its own terms
    # instead of continuing a 32-bit instruction that began before it.
    proc = subprocess.run(args + [path, f"--start-address=0x{pc:x}",
                                  f"--stop-address=0x{pc + 6:x}"],
                          capture_output=True, text=True)
    for line in proc.stdout.splitlines():
        match = re.match(r"^\s*([0-9a-f]+):\s+([0-9a-f ]+?)\s\s+(.*)$", line)
        if match and int(match.group(1), 16) == pc:
            return match.group(3).strip(), match.group(2).strip()
    return "", ""


def classify(text):
    """What binutils makes of the encoding, in the same terms the harness uses."""
    if not text:
        return "no-disassembly"
    lowered = text.lower()
    if "illegal" in lowered:
        return "binutils: illegal registers"
    if "undefined" in lowered:
        return "binutils: undefined"
    return f"binutils: {text.split()[0]}"


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("elf")
    parser.add_argument("harness_output")
    parser.add_argument("--objdump", default=os.path.expanduser(
        "~/opt/vitasdk/bin/arm-vita-eabi-objdump"))
    args = parser.parse_args()

    segments = Segments(args.elf)
    sites = []
    for line in open(args.harness_output):
        match = SITE.match(line.rstrip("\n"))
        if match:
            sites.append((int(match["pc"], 16), match["mode"] == "thumb", match["kind"],
                          match["function"]))
    if not sites:
        print("no gap sites found in the harness output", file=sys.stderr)
        return 1

    import tempfile
    tally = {}
    pointed_at = 0
    with tempfile.TemporaryDirectory() as tmpdir:
        for pc, thumb, kind, function in sites:
            text, encoding = objdump_opinion(args.objdump, segments, pc, thumb, tmpdir)
            verdict = classify(text)
            pointers = segments.pointer_references(pc)
            pointed_at += 1 if pointers else 0
            tally[verdict] = tally.get(verdict, 0) + 1
            print(f"0x{pc:08x} {kind:<24} {verdict:<34} {encoding:<12} pointers={len(pointers):<3} "
                  f"{function}")
            for hit in pointers[:3]:
                print(f"           referenced by word at 0x{hit:08x}")

    print()
    for verdict, count in sorted(tally.items(), key=lambda item: -item[1]):
        print(f"{count:4d}  {verdict}")
    print(f"{pointed_at:4d}  sites referenced by a word in the image")
    print(f"{len(sites):4d}  sites total")
    return 0


if __name__ == "__main__":
    sys.exit(main())
