#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

"""Decode PS Vita PRX relocations (PT_SCE_RELA) and apply them to an image.

Phase 3 prep: the recompiler consumes a fully resolved image, and a PRX module's
absolute addresses are only fixed up by its relocation tables at load time.
This decodes those tables independently of Ghidra, so the result can be checked
against what VitaLoader Redux (and Vita3K) do with the same input.

The entry formats come from `vita3k/kernel/src/relocation.cpp`, which cites
`vitasdk/vita-toolchain/src/sce-elf.h`. There are two consumers of this format:

  * a whole PT_SCE_RELA segment: a bare sequence of entries, its size is the
    program header's p_filesz (this is what a module's own relocations use);
  * a per-import "reference table" pointed at by an import stub (`stub+12`) or
    by an import-variable entry, which starts with a
    `size = (header & 0x0FFFFFFF0) >> 4` header (see ArmRelocator.java).

A fixed-address executable (Sony `e_type` 0xFE00, no PT_SCE_RELA) has nothing to
relocate; `eboot.bin` is such a file.

`PF_DATA_RELA` (0x10000) marks the *data* relocation segment, and it lives in
**p_flags** -- see the modules, where the second PT_SCE_RELA has
`p_flags = 0x10000` and the first has 0. VitaLoader Redux tests the bit in
p_filesz instead (`ArmElfPrxLoader`), which happens to also be set on the large
code segments of libc/libfios2, so its "data relocation segment" comment ends up
on the wrong block. Nothing depends on it (Redux only uses it for the label) but
do not copy that test.

--verify recomputes every patch from the file's own contents: a MOVW/MOVT pair
must already hold the address its entry points at, and an ABS32/REL32 site must
already hold the resolved value. Those relocations are how the loader adjusts a
module for a different load address, so an image that agrees with its tables
everywhere is a module that is already correct at its link address -- which is
also a many-thousand-point check on the decryption and ELF conversion.

Usage:
    decode_relocations.py <elf> [--csv OUT] [--apply OUT.elf] [--stats] [--verify] [--quiet]

    --csv     write one row per relocation
    --apply   write a copy of the ELF with the relocations applied
    --stats   print a per-format / per-code histogram
    --verify  check the image against its own relocation tables
"""

import argparse
import collections
import os
import struct
import sys

PT_LOAD = 1
PT_SCE_RELA = 0x60000000
PF_DATA_RELA = 0x10000

# Entry payload sizes, indexed by the low nibble of the first word.
FORMAT_SIZE = {0: 12, 1: 8, 2: 8, 3: 8, 4: 4, 5: 4, 6: 4, 7: 4, 8: 4, 9: 4}

CODES = {
    0: "R_ARM_NONE", 2: "R_ARM_ABS32", 3: "R_ARM_REL32", 8: "R_ARM_ABS8",
    10: "R_ARM_THM_CALL", 28: "R_ARM_CALL", 29: "R_ARM_JUMP24",
    38: "R_ARM_TARGET1", 40: "R_ARM_V4BX", 41: "R_ARM_TARGET2",
    42: "R_ARM_PREL31", 43: "R_ARM_MOVW_ABS_NC", 44: "R_ARM_MOVT_ABS",
    47: "R_ARM_THM_MOVW_ABS_NC", 48: "R_ARM_THM_MOVT_ABS", 255: "R_ARM_RBASE",
}

# Codes that write nothing (modulemgr ignores them).
NOOP_CODES = {0, 40, 255}

# The 7/8/9 run-length formats: number of packed offsets and their bit width.
PACKED = {7: (4, 7), 8: (7, 4), 9: (14, 2)}


def bits(word, shift, width):
    return (word >> shift) & ((1 << width) - 1)


class Elf:
    def __init__(self, path):
        self.path = path
        with open(path, "rb") as fh:
            self.data = bytearray(fh.read())
        if self.data[:4] != b"\x7fELF":
            raise ValueError(f"{path}: not an ELF")
        (self.e_type, self.e_machine, _, self.e_entry, self.e_phoff, _, _, _,
         self.e_phentsize, self.e_phnum, _, _, _) = struct.unpack_from(
            "<HHIIIIIHHHHHH", self.data, 16)
        self.phdrs = []
        for i in range(self.e_phnum):
            off = self.e_phoff + i * self.e_phentsize
            p_type, p_offset, p_vaddr, _, p_filesz, p_memsz, p_flags, _ = \
                struct.unpack_from("<IIIIIIII", self.data, off)
            self.phdrs.append({"type": p_type, "offset": p_offset, "vaddr": p_vaddr,
                               "filesz": p_filesz, "memsz": p_memsz, "flags": p_flags})

    def file_offset(self, index, offset):
        ph = self.phdrs[index]
        return ph["offset"] + offset

    def u32(self, index, offset):
        fo = self.file_offset(index, offset)
        return struct.unpack_from("<I", self.data, fo)[0]

    def write_u32(self, index, offset, value):
        fo = self.file_offset(index, offset)
        struct.pack_into("<I", self.data, fo, value & 0xFFFFFFFF)


class Decoder:
    """Decodes and (optionally) applies the relocations of one ELF."""

    def __init__(self, elf):
        self.elf = elf
        self.loaded = {i: ph for i, ph in enumerate(elf.phdrs) if ph["type"] == PT_LOAD}
        self.relocs = []
        self.problems = []
        # Carried between entries, exactly as the loader does.
        self.g_addr = 0        # runtime base of the patch segment
        self.g_offset = 0      # offset of the patch site within it
        self.g_patchseg = 0
        self.g_saddr = 0       # runtime base of the symbol segment
        self.g_addend = 0
        self.g_type = 0
        self.g_type2 = 0

    def segment_base(self, index):
        ph = self.loaded.get(index)
        return None if ph is None else ph["vaddr"]

    def patch_site(self, index, offset, where):
        """Validate a patch site and return its (phdr index, offset) or None."""
        ph = self.loaded.get(index)
        if ph is None:
            self.problems.append(f"{where}: patch segment {index} is not PT_LOAD")
            return None
        if offset + 4 > ph["filesz"]:
            self.problems.append(
                f"{where}: patch site 0x{offset:x} outside segment {index} "
                f"(filesz 0x{ph['filesz']:x})")
            return None
        return index, offset

    def emit(self, code, symbol_seg, addend, patch_seg, patch_off, fmt, entry_file_off):
        """Record one patch (and apply it when --apply is in use)."""
        site = self.patch_site(patch_seg, patch_off,
                               f"entry@0x{entry_file_off:x} fmt{fmt}")
        s = 0 if symbol_seg == 0xF else self.segment_base(symbol_seg)
        if s is None:
            self.problems.append(
                f"entry@0x{entry_file_off:x} fmt{fmt}: symbol segment "
                f"{symbol_seg} is not PT_LOAD")
            s = 0
        p = self.loaded[patch_seg]["vaddr"] + patch_off if site else 0
        record = {
            "entry_file_offset": entry_file_off,
            "format": fmt,
            "code": code,
            "code_name": CODES.get(code, f"UNKNOWN_{code}"),
            "symbol_segment": symbol_seg,
            "symbol_value": s,
            "addend": addend,
            "patch_segment": patch_seg,
            "patch_offset": patch_off,
            "patch_vaddr": p,
            "site_ok": site is not None,
        }
        self.relocs.append(record)
        return record

    def decode_segment(self, phdr_index):
        """Decode one PT_SCE_RELA segment. Returns the number of entries."""
        ph = self.elf.phdrs[phdr_index]
        data = bytes(self.elf.data[ph["offset"]:ph["offset"] + ph["filesz"]])
        pos = 0
        entries = 0
        while pos < len(data):
            word = struct.unpack_from("<I", data, pos)[0]
            fmt = word & 0xF
            size = FORMAT_SIZE.get(fmt)
            if size is None:
                self.problems.append(
                    f"segment {phdr_index}: unknown entry format {fmt} at +0x{pos:x}")
                break
            if pos + size > len(data):
                self.problems.append(
                    f"segment {phdr_index}: truncated format {fmt} entry at +0x{pos:x}")
                break
            file_off = ph["offset"] + pos
            self.decode_entry(fmt, data, pos, file_off)
            pos += size
            entries += 1
        return entries

    def decode_entry(self, fmt, data, pos, file_off):
        word = struct.unpack_from("<I", data, pos)[0]

        if fmt == 0:
            symbol_seg = bits(word, 4, 4)
            code = bits(word, 8, 8)
            patch_seg = bits(word, 16, 4)
            code2 = bits(word, 20, 8)
            dist2 = bits(word, 28, 4)
            addend, offset = struct.unpack_from("<II", data, pos + 4)
            self.g_addr = self.loaded.get(patch_seg, {}).get("vaddr", 0)
            self.g_offset = offset
            self.g_patchseg = patch_seg
            self.g_saddr = 0 if symbol_seg == 0xF else self.segment_base(symbol_seg)
            self.g_addend = addend
            self.g_type = code
            self.g_type2 = code2
            self.emit(code, symbol_seg, addend, patch_seg, offset, fmt, file_off)
            if code2:
                second = offset + dist2 * 2
                self.emit(code2, symbol_seg, addend, patch_seg, second, fmt, file_off)

        elif fmt == 1:
            symbol_seg = bits(word, 4, 4)
            code = bits(word, 8, 8)
            patch_seg = bits(word, 16, 4)
            offset_lo = bits(word, 20, 12)
            second = struct.unpack_from("<I", data, pos + 4)[0]
            offset_hi = bits(second, 0, 10)
            addend = bits(second, 10, 22)
            offset = offset_lo | (offset_hi << 12)
            self.g_addr = self.loaded.get(patch_seg, {}).get("vaddr", 0)
            self.g_offset = offset
            self.g_patchseg = patch_seg
            self.g_saddr = 0 if symbol_seg == 0xF else self.segment_base(symbol_seg)
            self.g_addend = addend
            self.g_type = code
            self.g_type2 = 0
            self.emit(code, symbol_seg, addend, patch_seg, offset, fmt, file_off)

        elif fmt == 2:
            symbol_seg = bits(word, 4, 4)
            code = bits(word, 8, 8)
            delta = bits(word, 16, 16)
            addend = struct.unpack_from("<I", data, pos + 4)[0]
            self.g_offset += delta
            self.g_saddr = 0 if symbol_seg == 0xF else self.segment_base(symbol_seg)
            self.g_addend = addend
            self.g_type = code
            self.g_type2 = 0
            self.emit(code, symbol_seg, addend, self.g_patchseg, self.g_offset, fmt, file_off)

        elif fmt == 3:
            symbol_seg = bits(word, 4, 4)
            mode = bits(word, 8, 1)
            offset = bits(word, 9, 18)
            dist2 = bits(word, 27, 5)
            addend = bits(struct.unpack_from("<I", data, pos + 4)[0], 0, 22)
            self.g_saddr = 0 if symbol_seg == 0xF else self.segment_base(symbol_seg)
            self.g_offset += offset
            self.g_addend = addend
            # A MOVW/MOVT pair in one entry: mode picks the Thumb encodings.
            self.g_type = 47 if mode else 43
            self.g_type2 = 48 if mode else 44
            self.emit(self.g_type, symbol_seg, addend, self.g_patchseg,
                      self.g_offset, fmt, file_off)
            self.emit(self.g_type2, symbol_seg, addend, self.g_patchseg,
                      self.g_offset + dist2, fmt, file_off)

        elif fmt == 4:
            offset = bits(word, 4, 23)
            dist2 = bits(word, 27, 5)
            self.g_offset += offset
            self.emit(self.g_type, self.symbol_seg_of(), self.g_addend,
                      self.g_patchseg, self.g_offset, fmt, file_off)
            self.emit(self.g_type2, self.symbol_seg_of(), self.g_addend,
                      self.g_patchseg, self.g_offset + dist2, fmt, file_off)

        elif fmt == 5:
            dist1 = bits(word, 4, 9)
            dist2 = bits(word, 9, 5)
            dist3 = bits(word, 14, 9)
            dist4 = bits(word, 23, 5)
            symbol_seg = self.symbol_seg_of()
            self.g_offset += dist1
            self.emit(self.g_type, symbol_seg, self.g_addend, self.g_patchseg,
                      self.g_offset, fmt, file_off)
            self.emit(self.g_type2, symbol_seg, self.g_addend, self.g_patchseg,
                      self.g_offset + dist2, fmt, file_off)
            self.g_offset += dist3
            self.emit(self.g_type, symbol_seg, self.g_addend, self.g_patchseg,
                      self.g_offset, fmt, file_off)
            self.emit(self.g_type2, symbol_seg, self.g_addend, self.g_patchseg,
                      self.g_offset + dist4, fmt, file_off)

        elif fmt in (6, 7, 8, 9):
            symbol_seg = self.symbol_seg_of()
            if fmt == 6:
                deltas = [bits(word, 4, 28)]
            else:
                count, width = PACKED[fmt]
                deltas, rest = [], bits(word, 4, 28)
                for _ in range(count):
                    deltas.append(rest & ((1 << width) - 1))
                    rest >>= width
                    if not rest:
                        break
            for delta in deltas:
                if fmt != 6:
                    delta *= 4          # packed formats count 32-bit words
                self.g_offset += delta
                # The word already at the site holds a link-time address; the
                # loader turns it into a runtime address by finding the segment
                # that contains it. On a fixed-address image this is identity,
                # but reproduce it so a relocated image behaves the same.
                self.g_type2 = 0
                self.g_type = 2
                orgval = self.elf.u32(self.g_patchseg, self.g_offset) \
                    if self.patch_site(self.g_patchseg, self.g_offset, "packed") else 0
                segbase = 0
                for ph in self.loaded.values():
                    if ph["vaddr"] <= orgval < ph["vaddr"] + ph["memsz"]:
                        segbase = ph["vaddr"]
                        self.g_saddr = ph["vaddr"]
                addend = orgval - segbase
                self.g_addend = addend
                self.emit(2, self.SEG_FROM_ORG, addend, self.g_patchseg,
                          self.g_offset, fmt, file_off)
        else:
            self.problems.append(f"unhandled format {fmt} at 0x{file_off:x}")

    # ---- helpers for the entries that inherit the previous entry's symbol ---

    # Marker meaning "the symbol segment was resolved by scanning for the
    # segment containing the original word" (formats 6-9).
    SEG_FROM_ORG = 0x10

    def symbol_seg_of(self):
        """The symbol segment inherited from the previous entry."""
        base = self.g_saddr
        for index, ph in self.loaded.items():
            if ph["vaddr"] == base:
                return index
        return 0xF

    # ---- applying ---------------------------------------------------------

    def apply(self):
        """Patch the image for every decoded relocation. Returns the count."""
        applied = 0
        for r in self.relocs:
            if not r["site_ok"] or r["code"] in NOOP_CODES:
                continue
            index, offset = r["patch_segment"], r["patch_offset"]
            ph = self.loaded[index]
            p = ph["vaddr"] + offset
            s, a = r["symbol_value"], r["addend"]
            code = r["code"]
            value = None
            if code in (2, 38):            # ABS32 / TARGET1
                value = s + a
            elif code in (3, 41):          # REL32 / TARGET2
                value = s + a - p
            elif code == 42:               # PREL31
                value = (s + a - p) & 0x7FFFFFFF
            elif code == 8:                # ABS8
                fo = self.elf.file_offset(index, offset)
                self.elf.data[fo] = (s + a) & 0xFF
                applied += 1
                continue
            elif code in (10,):            # THM_CALL
                value = self._thumb_call(self.elf.u32(index, offset), s + a - p)
            elif code in (28, 29):         # CALL / JUMP24
                value = self._arm_call(self.elf.u32(index, offset), s + a - p)
            elif code in (43, 47):         # MOVW
                value = self._movw(self.elf.u32(index, offset), (s + a) & 0xFFFF, code == 47)
            elif code in (44, 48):         # MOVT
                value = self._movw(self.elf.u32(index, offset), ((s + a) >> 16) & 0xFFFF, code == 48)
            else:
                self.problems.append(
                    f"cannot apply code {code} ({r['code_name']}) at "
                    f"0x{r['patch_vaddr']:08x}")
                continue
            self.elf.write_u32(index, offset, value)
            applied += 1
        return applied

    @staticmethod
    def _thumb_call(opcode, displacement):
        """R_ARM_THM_CALL: rewrite the BL/BLX immediate (Thumb-2)."""
        upper = opcode & 0xFFFF
        lower = (opcode >> 16) & 0xFFFF
        # Thumb-2 BLX has bit 12 of the second half-word clear.
        bit12 = (lower >> 12) & 1
        disp = displacement >> 1
        imm11 = disp & 0x7FF
        if bit12 == 0:
            imm11 &= 0x7FE
        imm10 = (disp >> 11) & 0x3FF
        i1 = (disp >> 21) & 1
        i2 = (disp >> 22) & 1
        sign = (disp >> 23) & 1
        j1 = 1 if i1 == sign else 0
        j2 = 1 if i2 == sign else 0
        # S and J bits live in the first half-word; J1/J2 and imm11 in the
        # second, which is stored byte-swapped when read as a little-endian u32.
        upper = (upper & 0xF800) | (sign << 10) | imm10
        lower = (lower & 0xD000) | (j1 << 13) | (j2 << 11) | imm11
        return ((upper & 0xFFFF) | (lower << 16)) & 0xFFFFFFFF

    @staticmethod
    def _arm_call(opcode, displacement):
        """R_ARM_CALL / R_ARM_JUMP24: rewrite the 24-bit immediate."""
        if (opcode & 0xF0000000) == 0xF0000000:   # BLX (A2): H comes from bit 1
            opcode = (opcode & 0xFEFFFFFF) | ((displacement & 0x2) << 23)
        return (opcode & 0xFF000000) | ((displacement >> 2) & 0xFFFFFF)

    @staticmethod
    def _movw(opcode, imm16, thumb):
        """Rewrite the immediate of an ARM or Thumb-2 MOVW/MOVT."""
        if thumb:
            imm8 = imm16 & 0xFF
            imm3 = (imm16 >> 8) & 0x7
            imm1 = (imm16 >> 11) & 0x1
            imm4 = (imm16 >> 12) & 0xF
            return (opcode & 0x8F00FBF0) | (imm8 << 16) | (imm3 << 28) \
                | (imm1 << 10) | imm4
        imm12 = imm16 & 0xFFF
        imm4 = (imm16 >> 12) & 0xF
        return (opcode & 0xFFF0F000) | (imm4 << 16) | imm12


def mov_immediate(word, thumb):
    """Read back the 16-bit immediate of an ARM or Thumb-2 MOVW/MOVT."""
    if thumb:
        return (((word >> 16) & 0xFF) | (((word >> 28) & 0x7) << 8)
                | (((word >> 10) & 1) << 11) | ((word & 0xF) << 12))
    return (word & 0xFFF) | (((word >> 16) & 0xF) << 12)


def verify(dec):
    """Check every patch site against the value its own relocation computes.

    Each site is checked on its own rather than by pairing MOVW with MOVT: the
    two halves of an address are frequently not adjacent in this title (the same
    symbol+addend group has pairs anywhere from 4 to 0x18 bytes apart), and each
    half is an independent patch anyway.

    Returns (checked, matches, per-code counts, mismatches).
    """
    elf = dec.elf
    checked = matches = 0
    groups = collections.Counter()
    problems = []

    for r in dec.relocs:
        if not r["site_ok"]:
            continue
        code = r["code"]
        if code in NOOP_CODES:
            continue
        base = r["symbol_value"] + r["addend"]
        if code in (43, 47):
            want = base & 0xFFFF
            have = mov_immediate(elf.u32(r["patch_segment"], r["patch_offset"]),
                                 code == 47)
        elif code in (44, 48):
            want = (base >> 16) & 0xFFFF
            have = mov_immediate(elf.u32(r["patch_segment"], r["patch_offset"]),
                                 code == 48)
        elif code in (2, 38):
            want, have = base & 0xFFFFFFFF, elf.u32(r["patch_segment"], r["patch_offset"])
        elif code in (3, 41):
            want = (base - r["patch_vaddr"]) & 0xFFFFFFFF
            have = elf.u32(r["patch_segment"], r["patch_offset"])
        elif code == 42:
            want = (base - r["patch_vaddr"]) & 0x7FFFFFFF
            have = elf.u32(r["patch_segment"], r["patch_offset"]) & 0x7FFFFFFF
        elif code == 8:
            want = base & 0xFF
            have = elf.data[elf.file_offset(r["patch_segment"], r["patch_offset"])]
        else:
            continue
        checked += 1
        groups[r["code_name"]] += 1
        if have == want:
            matches += 1
        else:
            problems.append(f"{r['code_name']} at 0x{r['patch_vaddr']:08x}: image "
                            f"0x{have:x} != table 0x{want:x}")

    return checked, matches, groups, problems


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("elf")
    ap.add_argument("--csv", metavar="OUT")
    ap.add_argument("--apply", metavar="OUT.elf")
    ap.add_argument("--stats", action="store_true")
    ap.add_argument("--verify", action="store_true")
    ap.add_argument("--quiet", action="store_true")
    args = ap.parse_args(argv)

    elf = Elf(args.elf)
    dec = Decoder(elf)
    segs = [i for i, ph in enumerate(elf.phdrs) if ph["type"] == PT_SCE_RELA]

    if not segs:
        print(f"{args.elf}: no PT_SCE_RELA segment — "
              f"e_type=0x{elf.e_type:04x}, nothing to relocate")
        return 0

    total = 0
    for i in segs:
        ph = elf.phdrs[i]
        kind = "data" if (ph["flags"] & PF_DATA_RELA) else "code"
        n = dec.decode_segment(i)
        total += n
        if not args.quiet:
            print(f"  segment [{i}] {kind:4s} file 0x{ph['offset']:06x} "
                  f"size 0x{ph['filesz']:6x} entries {n}")

    sites = [r for r in dec.relocs if r["site_ok"]]
    print(f"{args.elf}: {total} entries, {len(dec.relocs)} patches, "
          f"{len(sites)} at valid sites, {len(dec.problems)} problems")

    if args.stats:
        print("  formats:", dict(collections.Counter(r["format"] for r in dec.relocs)))
        codes = collections.Counter(r["code_name"] for r in dec.relocs)
        print("  codes  :", dict(codes.most_common()))
        print("  patch segments:",
              dict(collections.Counter(r["patch_segment"] for r in dec.relocs)))

    if args.verify:
        checked, matches, groups, vproblems = verify(dec)
        print(f"  verify: {matches}/{checked} patch sites already hold the value "
              f"the tables compute  {dict(groups)}")
        for p in vproblems[:10]:
            print("    mismatch:", p)
        if len(vproblems) > 10:
            print(f"    ... {len(vproblems) - 10} more mismatches")

    if dec.problems:
        for p in dec.problems[:20]:
            print("  problem:", p)
        if len(dec.problems) > 20:
            print(f"  ... {len(dec.problems) - 20} more problems")

    if args.csv:
        import csv
        with open(args.csv, "w", newline="") as fh:
            w = csv.DictWriter(fh, fieldnames=list(dec.relocs[0].keys()))
            w.writeheader()
            for r in dec.relocs:
                r = dict(r)
                for k in ("symbol_value", "addend", "patch_offset", "patch_vaddr",
                          "entry_file_offset"):
                    r[k] = f"0x{r[k]:x}"
                w.writerow(r)
        print(f"  wrote {args.csv}")

    if args.apply:
        n = dec.apply()
        with open(args.apply, "wb") as fh:
            fh.write(bytes(elf.data))
        print(f"  applied {n} relocations -> {args.apply}")

    return 0 if not dec.problems else 1


if __name__ == "__main__":
    sys.exit(main())
