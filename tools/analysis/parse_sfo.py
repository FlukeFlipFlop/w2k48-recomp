#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

"""Parse a PS Vita / PS3 param.sfo (PSF) file and print its key/value pairs.

Usage: python3 parse_sfo.py <path-to-param.sfo>

Format (verified against PCSA00015 param.sfo):
  Header (20 bytes): magic 0x46535000 ("\\0PSF"), version, key_table_offset,
                     data_table_offset, num_entries
  Key entries: num_entries x 16 bytes, immediately after the header:
      uint16 key_offset     (relative to key_table_offset)
      uint16 data_fmt       (0x0404 = uint32, 0x0204 = utf-8 string, 0x0004 = binary)
      uint32 data_len
      uint32 data_max_len
      uint32 data_offset    (relative to data_table_offset)
  Key names: null-terminated strings at key_table_offset + key_offset.
  Data: at data_table_offset + data_offset.
"""
import struct
import sys

FMT_U32 = 0x0404
FMT_UTF8 = 0x0204
FMT_BIN = 0x0004


def parse_sfo(path: str) -> dict:
    with open(path, "rb") as f:
        d = f.read()

    magic, version, key_table, data_table, num_entries = struct.unpack_from("<4sIIII", d, 0)
    if magic != b"\x00PSF":
        raise ValueError(f"not a PSF file (magic {magic!r})")

    result = {}
    for i in range(num_entries):
        entry = 20 + i * 16
        key_offset, fmt, data_len, data_max_len, data_offset = struct.unpack_from(
            "<HHIII", d, entry
        )
        key = d[key_table + key_offset:].split(b"\0", 1)[0].decode("utf-8", errors="replace")
        raw = d[data_table + data_offset: data_table + data_offset + data_len]
        if fmt == FMT_U32:
            value = struct.unpack("<I", raw[:4])[0] if len(raw) >= 4 else raw
        elif fmt == FMT_UTF8:
            value = raw.rstrip(b"\0").decode("utf-8", errors="replace")
        else:
            value = raw
        result[key] = value
    return result


def main() -> int:
    if len(sys.argv) != 2:
        print(__doc__)
        return 2
    for key, value in parse_sfo(sys.argv[1]).items():
        print(f"{key:24s} = {value}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
