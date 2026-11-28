#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

"""PSARC ("PSAR") archive reader for WipEout 2048's `PSP2/data.psarc`.

Verified layout (PSARC v1.4, zlib, no name table):

    header (32 bytes)
      0x00 char   magic        "PSAR"
      0x04 u32    version      0x00010004
      0x08 char   compression  "zlib"
      0x0C u32    toc_length   == end of TOC == start of the data area
      0x10 u32    toc_entry_size (30)
      0x14 u32    toc_count
      0x18 u32    block_size   (uncompressed block size)
      0x1C u32    archive_flags
    toc_count entries of 30 bytes, starting at 0x20:
      +0x00 md5[16]
      +0x10 u32    zindex   (index of the entry's first block in the block table)
      +0x14 u40    length   (uncompressed size)
      +0x19 u40    offset   (absolute file offset of the entry's first block)
    block length table, 2 bytes per block, from 0x20 + toc_count*30 to toc_length:
      u16 compressed block length; 0 means a full, stored block (block_size bytes).

Each entry owns consecutive blocks from `zindex`; a block decompresses to at most
`block_size` bytes, and the entry ends once `length` bytes are produced.

Usage:
    psarc.py info    <archive>
    psarc.py verify  <archive>
    psarc.py list    <archive> [--limit N]
    psarc.py cat     <archive> <index> [--bytes N]
    psarc.py extract <archive> <outdir> [--limit N]
    psarc.py find    <archive> <hex-magic> [--context N]
    psarc.py gxp     <archive> [--out CSV]     # GXP shader census (PLAN 1.8)
"""

import hashlib
import os
import struct
import sys
import zlib

MAGIC = b"PSAR"
HEADER_FMT = ">4sI4sIIIII"
HEADER_SIZE = struct.calcsize(HEADER_FMT)
ZLIB_MAGIC = (b"\x78\x01", b"\x78\x5e", b"\x78\x9c", b"\x78\xda")
GXP_MAGIC = b"GXP\0"


class PsarcError(Exception):
    pass


class Psarc:
    def __init__(self, path):
        self.path = path
        self.size = os.path.getsize(path)
        self.f = open(path, "rb")
        (magic, self.version, comp, self.toc_length, self.entry_size,
         self.entry_count, self.block_size, self.flags) = struct.unpack(
            HEADER_FMT, self.f.read(HEADER_SIZE))
        if magic != MAGIC:
            raise PsarcError(f"not a PSARC archive (magic={magic!r})")
        self.compression = comp.rstrip(b"\0").decode("ascii", "replace")
        self.entries_offset = HEADER_SIZE
        self.blocks_offset = self.entries_offset + self.entry_count * self.entry_size
        self.block_size_bytes = max(1, (self.block_size.bit_length() - 1) // 8)
        self.block_count = (self.toc_length - self.blocks_offset) // self.block_size_bytes
        self.data_offset = self.toc_length
        self._names = None
        self._load_block_table()

    # ------------------------------------------------------------- structures

    def _load_block_table(self):
        self.f.seek(self.blocks_offset)
        raw = self.f.read(self.block_count * self.block_size_bytes)
        fmt = ">" + {1: "B", 2: "H", 3: "I", 4: "I"}[self.block_size_bytes]
        self.block_lengths = list(struct.unpack(f">{self.block_count}" + fmt[1:], raw))

    def entry(self, i):
        self.f.seek(self.entries_offset + i * self.entry_size)
        raw = self.f.read(self.entry_size)
        if len(raw) < self.entry_size:
            raise PsarcError(f"entry {i} out of range")
        return {
            "index": i,
            "md5": raw[:16].hex(),
            "zindex": struct.unpack_from(">I", raw, 16)[0],
            "length": int.from_bytes(raw[20:25], "big"),
            "offset": int.from_bytes(raw[25:30], "big"),
        }

    def info(self):
        return {
            "path": self.path,
            "archive_size": self.size,
            "version": f"{self.version >> 16}.{self.version & 0xFFFF}",
            "compression": self.compression,
            "archive_flags": self.flags,
            "toc_length": self.toc_length,
            "toc_entry_size": self.entry_size,
            "toc_entries": self.entry_count,
            "block_size": self.block_size,
            "block_length_bytes": self.block_size_bytes,
            "block_count": self.block_count,
            "data_offset": self.data_offset,
        }

    # ------------------------------------------------------------ decompress

    def _block_raw(self, zi):
        """Return (compressed_len, bytes) for block `zi`."""
        clen = self.block_lengths[zi]
        stored = clen == 0
        if stored:
            clen = self.block_size
        self.f.seek(self.blocks_data_offset(zi))
        return clen, stored

    def block_file_offsets(self):
        """Absolute file offset of every block (derived by walking lengths)."""
        offs = []
        off = self.data_offset
        for clen in self.block_lengths:
            offs.append(off)
            off += self.block_size if clen == 0 else clen
        return offs

    def blocks_data_offset(self, zi):
        if not hasattr(self, "_block_offsets"):
            self._block_offsets = self.block_file_offsets()
        return self._block_offsets[zi]

    def iter_entry_chunks(self, e):
        """Yield decompressed chunks for an entry."""
        remaining = e["length"]
        zi = e["zindex"]
        while remaining > 0:
            if zi >= self.block_count:
                return
            clen = self.block_lengths[zi]
            if clen == 0:
                self.f.seek(self.blocks_data_offset(zi))
                chunk = self.f.read(self.block_size)
            else:
                self.f.seek(self.blocks_data_offset(zi))
                raw = self.f.read(clen)
                chunk = None
                if raw[:2] in ZLIB_MAGIC:
                    try:
                        chunk = zlib.decompressobj().decompress(raw)
                    except zlib.error:
                        chunk = None
                if chunk is None:
                    chunk = raw
            if len(chunk) > remaining:
                chunk = chunk[:remaining]
            remaining -= len(chunk)
            zi += 1
            yield chunk

    def read_entry(self, i):
        e = self.entry(i)
        return e, b"".join(self.iter_entry_chunks(e))

    def names(self):
        """Entry 0 holds a newline-separated path list; entry i+1 is line i."""
        if self._names is None:
            _, blob = self.read_entry(0)
            self._names = [ln for ln in blob.decode("utf-8", "replace").splitlines() if ln]
        return self._names

    def name_of(self, i):
        if i == 0:
            return "(file list)"
        names = self.names()
        return names[i - 1] if 0 < i <= len(names) else None

    def iter_all(self):
        """Yield (entry, data) for every entry with a non-empty payload."""
        for i in range(self.entry_count):
            e = self.entry(i)
            if e["length"] == 0:
                continue
            yield e, b"".join(self.iter_entry_chunks(e))

    def verify(self):
        total = 0
        for clen in self.block_lengths:
            total += self.block_size if clen == 0 else clen
        return total, self.size - self.data_offset


# ------------------------------------------------------------------ commands

def hexdump(data, base=0, width=16):
    for i in range(0, len(data), width):
        chunk = data[i:i + width]
        hexs = " ".join(f"{b:02x}" for b in chunk)
        text = "".join(chr(b) if 0x20 <= b < 0x7F else "." for b in chunk)
        print(f"{base + i:08x}  {hexs:<{width * 3}}  {text}")


def preview(data, limit=512):
    printable = sum(1 for b in data[:4096] if 0x20 <= b < 0x7F or b in (9, 10, 13))
    if data[:4096] and printable / len(data[:4096]) > 0.9:
        print(data[:limit].decode("utf-8", "replace"))
    else:
        hexdump(data[:limit])


def main(argv):
    if len(argv) < 3:
        print(__doc__)
        return 1
    cmd, path = argv[1], argv[2]
    args = argv[3:]
    opts = {}
    positional = []
    i = 0
    while i < len(args):
        if args[i].startswith("--"):
            opts[args[i][2:]] = args[i + 1]
            i += 2
        else:
            positional.append(args[i])
            i += 1

    arc = Psarc(path)

    if cmd == "info":
        for k, v in arc.info().items():
            print(f"{k}: {v}")
    elif cmd == "verify":
        table_total, data_bytes = arc.verify()
        print(f"block table bytes : {table_total}")
        print(f"data region bytes : {data_bytes}")
        print(f"match             : {table_total == data_bytes}")
    elif cmd == "list":
        n = arc.entry_count if "limit" not in opts else int(opts["limit"])
        print("index\tlength\tname")
        for i in range(min(n, arc.entry_count)):
            e = arc.entry(i)
            print(f"{i}\t{e['length']}\t{arc.name_of(i)}")
    elif cmd == "stats":
        from collections import Counter
        exts = Counter()
        sizes = Counter()
        for i in range(arc.entry_count):
            e = arc.entry(i)
            name = arc.name_of(i) or ""
            ext = os.path.splitext(name)[1].lower() or "(none)"
            exts[ext] += 1
            sizes[ext] += e["length"]
        print(f"entries: {arc.entry_count}, total uncompressed: {sum(sizes.values())} bytes")
        for ext, count in exts.most_common():
            print(f"  {ext:<12} {count:>6} files  {sizes[ext]:>14} bytes")
    elif cmd == "cat":
        idx = int(positional[0])
        e, data = arc.read_entry(idx)
        print(f"# entry {idx}: offset={e['offset']:#x} length={e['length']} "
              f"zindex={e['zindex']} md5={e['md5']}", file=sys.stderr)
        preview(data, int(opts.get("bytes", 512)))
    elif cmd == "extract":
        if not positional:
            print("extract needs an output directory")
            return 1
        outdir = positional[0]
        os.makedirs(outdir, exist_ok=True)
        limit = int(opts["limit"]) if "limit" in opts else None
        manifest = open(os.path.join(outdir, "manifest.csv"), "w")
        manifest.write("index,name,md5,offset,length,sha256\n")
        written = 0
        for e, data in arc.iter_all():
            name = arc.name_of(e["index"])
            if "filter" in opts and (not name or opts["filter"] not in name):
                continue
            rel = name if name and not name.endswith("/") else f"{e['index']:05d}.bin"
            dest = os.path.join(outdir, rel.lstrip("/"))
            os.makedirs(os.path.dirname(dest) or outdir, exist_ok=True)
            with open(dest, "wb") as out:
                out.write(data)
            manifest.write(f"{e['index']},{name},{e['md5']},{e['offset']},"
                           f"{e['length']},{hashlib.sha256(data).hexdigest()}\n")
            written += 1
            if limit is not None and written >= limit:
                break
        manifest.close()
        print(f"extracted {written} entries to {outdir}")
    elif cmd == "find":
        magic = bytes.fromhex(positional[0])
        hits = []
        for e, data in arc.iter_all():
            start = 0
            while True:
                p = data.find(magic, start)
                if p < 0:
                    break
                hits.append((e["index"], p))
                start = p + 1
        print(f"occurrences of {magic!r}: {len(hits)}")
        for idx, p in hits[:200]:
            print(f"  entry {idx} + {p:#x}")
    elif cmd == "gxp":
        rows = []
        for e, data in arc.iter_all():
            start = 0
            while True:
                p = data.find(GXP_MAGIC, start)
                if p < 0:
                    break
                size = struct.unpack_from("<I", data, p + 8)[0] if p + 12 <= len(data) else 0
                blob = data[p:p + size] if 0 < size <= 1 << 20 else data[p:p + 256]
                rows.append((e["index"], p, size, hashlib.sha256(blob).hexdigest()))
                start = p + 4
        print(f"GXP programs: {len(rows)}")
        for idx, p, size, digest in rows[:40]:
            print(f"  entry {idx} + {p:#08x} size={size} sha256={digest[:16]}")
        if "out" in opts:
            with open(opts["out"], "w") as out:
                out.write("entry,offset,size,sha256\n")
                for idx, p, size, digest in rows:
                    out.write(f"{idx},{p},{size},{digest}\n")
            print(f"wrote {opts['out']}")
    else:
        print(__doc__)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
