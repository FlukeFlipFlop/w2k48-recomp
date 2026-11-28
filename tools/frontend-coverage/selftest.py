#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

"""Self-test for the A13 harness: does it find gaps, and does it ignore data?

A coverage run that reports "0 gaps" is only worth something if the harness would have
reported a gap had there been one, and if the walk it reports on is the one that matters.
Three fixtures, each a tiny ELF with a hand-written census:

  udf    - one ARM and one Thumb instruction dynarmic has no semantics for. Both walks
           must find them, and the harness must exit non-zero.
  clean  - only instructions with semantics. Both walks must find nothing.
  pool   - a function that branches over two literal words that happen to encode as
           undefined ARM instructions. The linear walk must report two gaps (it walks
           every byte) and the reachable walk none, which is the distinction A13 rests on.

Usage: selftest.py <frontend-coverage binary>
"""
import re
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

BASE = 0x1000            # vaddr of the text region
FILE_OFFSET = 0x1000     # and its file offset, so vaddr maps to itself
TEXT_SIZE = 0x20

ARM_MOV_R0_R0 = 0xE1A00000
ARM_BX_LR = 0xE12FFF1E
ARM_UDF = 0xE7F000F0         # udf #0
ARM_B_FORWARD = 0xEA000001   # b +4 instructions: from 0x1004 to 0x1010
THUMB_NOP = 0xBF00
THUMB_UDF = 0xDE00           # udf #0


class Text:
    """The loaded segment's bytes, addressable the way the instruction stream is."""

    def __init__(self):
        self.buf = bytearray(TEXT_SIZE)

    def word(self, addr, value):
        struct.pack_into("<I", self.buf, addr - BASE, value)

    def halfword(self, addr, value):
        struct.pack_into("<H", self.buf, addr - BASE, value)


class Elf:
    def __init__(self, text):
        ident = b"\x7fELF" + bytes([1, 1, 1]) + b"\0" * 9   # 32-bit LE, v1, SysV ABI
        ehdr = struct.pack(
            "<16sHHIIIIIHHHHHH", ident,
            2,               # e_type ET_EXEC
            40,              # e_machine EM_ARM
            1,               # e_version
            BASE,            # e_entry
            52,              # e_phoff
            0,               # e_shoff
            0,               # e_flags
            52,              # e_ehsize
            32,              # e_phentsize
            1,               # e_phnum
            0, 0, 0,         # shentsize, shnum, shstrndx
        )
        assert len(ehdr) == 52, len(ehdr)
        phdr = struct.pack("<8I", 1, FILE_OFFSET, BASE, BASE, TEXT_SIZE, TEXT_SIZE, 5, 0x1000)
        self.blob = ehdr + phdr
        self.blob += b"\0" * (FILE_OFFSET - len(self.blob))
        self.blob += bytes(text.buf)

    def write(self, path):
        Path(path).write_bytes(self.blob)


def csv(*rows):
    lines = ["address,name,mode,size,thunk,name_source"]
    for address, name, mode, size in rows:
        lines.append(f"{address:x},{name},{mode},{size},false,DEFAULT")
    return "\n".join(lines) + "\n"


def fixture_udf():
    text = Text()
    text.word(0x1000, ARM_MOV_R0_R0)
    text.word(0x1004, ARM_UDF)
    text.halfword(0x1010, THUMB_NOP)
    text.halfword(0x1012, THUMB_UDF)
    return Elf(text), csv((0x1000, "FUN_1000", "arm", 8), (0x1010, "FUN_1010", "thumb", 4))


def fixture_clean():
    text = Text()
    text.word(0x1000, ARM_MOV_R0_R0)
    text.word(0x1004, ARM_BX_LR)
    text.halfword(0x1010, THUMB_NOP)
    text.halfword(0x1012, THUMB_NOP)
    return Elf(text), csv((0x1000, "FUN_1000", "arm", 8), (0x1010, "FUN_1010", "thumb", 4))


def fixture_pool():
    text = Text()
    text.word(0x1000, ARM_MOV_R0_R0)
    text.word(0x1004, ARM_B_FORWARD)
    text.word(0x1008, ARM_UDF)      # a literal the branch jumps over
    text.word(0x100C, ARM_UDF)
    text.word(0x1010, ARM_MOV_R0_R0)
    return Elf(text), csv((0x1000, "FUN_1000", "arm", 0x14),)


def run(harness, elf, functions):
    with tempfile.TemporaryDirectory() as tmp:
        elf_path, csv_path = Path(tmp) / "code.elf", Path(tmp) / "functions.csv"
        elf.write(elf_path)
        csv_path.write_text(functions)
        proc = subprocess.run([harness, str(elf_path), str(csv_path)],
                              capture_output=True, text=True)
        return proc


def check(failures, name, proc, linear_gaps, reachable_gaps, status):
    # `^` with re.M: the reachable walk also prints "seeded roots undecodable", and a
    # non-greedy `.*?undecodable` stops on that line's count instead of the walk's own.
    linear = re.search(r"=== linear walk.*?^undecodable\s*:\s*(\d+)", proc.stdout, re.S | re.M)
    reached = re.search(r"=== reachable walk.*?^undecodable\s*:\s*(\d+)", proc.stdout,
                        re.S | re.M)
    verdict = re.search(r"^reachable gap sites\s*:\s*(\d+)", proc.stdout, re.M)
    linear_only = re.search(r"^linear-only gap sites\s*:\s*(\d+)", proc.stdout, re.M)
    for label, match, expected in (("linear undecodable", linear, linear_gaps),
                                   ("reachable undecodable", reached, reachable_gaps),
                                   ("reachable gap sites", verdict, reachable_gaps),
                                   ("linear-only gap sites", linear_only,
                                    linear_gaps - reachable_gaps)):
        if not match:
            failures.append(f"{name}: no '{label}' in the output")
        elif int(match.group(1)) != expected:
            failures.append(f"{name}: {label} = {match.group(1)}, expected {expected}")
    if proc.returncode != status:
        failures.append(f"{name}: exit status {proc.returncode}, expected {status}")


def main() -> int:
    if len(sys.argv) != 2:
        print(__doc__)
        return 2
    harness = sys.argv[1]
    failures = []

    udf = run(harness, *fixture_udf())
    check(failures, "udf", udf, linear_gaps=2, reachable_gaps=2, status=1)
    for pattern in (r"arm\s+UndefinedInstruction\s+@ 0x00001004  word 0xe7f000f0",
                    r"thumb\s+UndefinedInstruction\s+@ 0x00001012  halfword 0xde00"):
        if not re.search(pattern, udf.stdout):
            failures.append(f"udf: missing report /{pattern}/")

    clean = run(harness, *fixture_clean())
    check(failures, "clean", clean, linear_gaps=0, reachable_gaps=0, status=0)

    pool = run(harness, *fixture_pool())
    check(failures, "pool", pool, linear_gaps=2, reachable_gaps=0, status=0)
    if "PASS" not in pool.stdout:
        failures.append("pool: expected a PASS verdict")

    if failures:
        for failure in failures:
            print(f"FAIL: {failure}", file=sys.stderr)
        print("--- last output ---", file=sys.stderr)
        print(pool.stdout, file=sys.stderr)
        return 1
    print("selftest: OK (udf, clean, pool)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
