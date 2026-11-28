#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

"""Carve the unique GXP programs of the static census out of the extracted data.

The census (`work/shader-census.csv`, docs/notes/asset-inventory.md) counted 44,777 `GXP\\0`
instances / 10,679 unique SHA-256 by scanning the decompressed tree; this turns that into
what a batch translator can eat: one file per unique program, named by its hash, plus a
manifest that says where each came from and how many instances it has.

The `size` field it uses is `SceGxmProgram.size` (u32 LE at +8), the same field
the private magic-scan tool and the extraction spike use - and the same field Vita3K's own
`--recompile-shader` path reads, so a program that carves here is a program it parses.

Usage:
    carve_census.py [--data build/game/data] [--out work/gxp-census] [--jobs 4]

Outputs: <out>/<hash16>.gxp for every unique program, and <out>/manifest.csv
         (sha256,size,file,offset,instances). Re-running only scans; files already
         carved are left alone.
"""

import argparse
import concurrent.futures
import hashlib
import os
import struct
import sys

MAGIC = b"GXP\0"
MAX_PROGRAM = 1 << 20


def scan_file(path):
    """Every GXP in one file: (offset, size, sha256). The size field has to look like a
    program: what follows the header is a shader, so a nonsense size means the magic was
    a coincidence in data and is not reported."""
    try:
        with open(path, "rb") as f:
            data = f.read()
    except OSError:
        return []
    hits = []
    start = 0
    while True:
        p = data.find(MAGIC, start)
        if p < 0:
            return hits
        start = p + 1
        if p + 12 > len(data):
            continue
        size = struct.unpack_from("<I", data, p + 8)[0]
        if not (0 < size <= MAX_PROGRAM) or p + size > len(data):
            continue
        hits.append((p, size, hashlib.sha256(data[p:p + size]).hexdigest()))


def main(argv):
    ap = argparse.ArgumentParser()
    ap.add_argument("--data", default="build/game/data")
    ap.add_argument("--out", default="work/gxp-census")
    ap.add_argument("--jobs", type=int, default=4)
    ap.add_argument("--scan", nargs="*", default=[],
                    help="extra files to scan whatever their extension (the eboot and the "
                         "bundled libraries have GXP programs embedded too)")
    a = ap.parse_args(argv[1:])

    files = []
    for root, _dirs, names in os.walk(a.data):
        for name in names:
            if name.endswith(".rcsmaterial") or name.endswith(".probes"):
                files.append(os.path.join(root, name))
    files.sort()
    print(f"scanning {len(files)} material files under {a.data}", file=sys.stderr)

    os.makedirs(a.out, exist_ok=True)
    unique = {}          # sha256 -> (file, offset, size, instances)
    carved = set(os.path.splitext(name)[0] for name in os.listdir(a.out) if name.endswith(".gxp"))
    instances = 0
    with concurrent.futures.ThreadPoolExecutor(max_workers=a.jobs) as pool:
        for path, hits in zip(files + list(a.scan), pool.map(scan_file, files + list(a.scan))):
            for offset, size, digest in hits:
                instances += 1
                if digest in unique:
                    entry = unique[digest]
                    unique[digest] = (entry[0], entry[1], entry[2], entry[3] + 1)
                    continue
                unique[digest] = (path, offset, size, 1)
                if digest[:16] in carved:
                    continue
                with open(os.path.join(a.out, digest[:16] + ".gxp"), "wb") as f:
                    with open(path, "rb") as source:
                        source.seek(offset)
                        f.write(source.read(size))

    with open(os.path.join(a.out, "manifest.csv"), "w") as f:
        f.write("sha256,size,file,offset,instances\n")
        for digest, (path, offset, size, count) in sorted(unique.items()):
            f.write(f"{digest},{size},{path},{offset},{count}\n")

    total = sum(entry[2] for entry in unique.values())
    print(f"instances {instances}, unique {len(unique)}, carved bytes {total}", file=sys.stderr)
    print(f"wrote {os.path.join(a.out, 'manifest.csv')}", file=sys.stderr)


if __name__ == "__main__":
    main(sys.argv)
