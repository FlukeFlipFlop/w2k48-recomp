#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

"""Merge the DLC archives (dlc1.psarc = HD, dlc2.psarc = Fury) into the asset tree.

The game reads DLC tracks through app0:PSP2/Data/art/published/DLC1/environments/<track>/...
(the Fury pack uses the DLC1 prefix too), so the tree must hold them. Files the tree already has
are kept: the APP_VER 01.04 patch supersedes 290 of dlc1's track files, and the patch must win.
DLC directory names are lower case (talons_junction); existing directories are matched
case-insensitively, new ones keep the DLC's spelling (fios resolves case-insensitively).

    merge_dlc.py (--addc DLC_ZIP | --psarc FILE ...) [--tree build/game/data] [--dry-run]

setup_game.py calls merge_psarcs() with the DLC psarc files the import tool (src/importer) found. Only adds files; never
overwrites, so it is safe on a hardlinked tree and idempotent.
"""
import argparse, os, shutil, sys, tempfile, zipfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import psarc  # noqa: E402

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def resolve(base, parts):
    cur = base
    for i, p in enumerate(parts):
        try:
            ents = {e.lower(): e for e in os.listdir(cur)}
        except FileNotFoundError:
            ents = {}
        if p.lower() in ents:
            cur = os.path.join(cur, ents[p.lower()])
        else:
            return os.path.join(cur, *parts[i:]), False
    return cur, True


def merge_psarcs(psarcs, tree, dry_run=False):
    """Add the files of each psarc (in the order given: first writer wins) that the tree does not have yet."""
    tmp = tempfile.mkdtemp(prefix="w2048-dlc-")
    try:
        added = kept = 0
        for n, arc in enumerate(psarcs):
            out = os.path.join(tmp, f"x_{n}")
            psarc.main(["psarc.py", "extract", arc, out])
            src = os.path.join(out, "data")
            for dp, _, fn in os.walk(src):
                for f in fn:
                    s = os.path.join(dp, f)
                    dst, ex = resolve(tree, os.path.relpath(s, src).split(os.sep))
                    if ex:
                        kept += 1
                    else:
                        added += 1
                        if not dry_run:
                            os.makedirs(os.path.dirname(dst), exist_ok=True)
                            shutil.copyfile(s, dst)
            shutil.rmtree(out)
        print(f"merge_dlc: added {added} files, kept {kept} existing{' (dry run)' if dry_run else ''}")
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--addc", help="the DLC zip (dlc1.psarc, dlc2.psarc inside)")
    ap.add_argument("--psarc", action="append", default=[], help="a DLC .psarc file (repeatable, applied in order)")
    ap.add_argument("--tree", default=os.path.join(ROOT, "build/game/data"))
    ap.add_argument("--dry-run", action="store_true")
    a = ap.parse_args()
    if a.addc:
        tmp = tempfile.mkdtemp(prefix="w2048-dlc-zip-")
        try:
            with zipfile.ZipFile(a.addc) as z:
                for n in sorted(x for x in z.namelist() if x.endswith(".psarc")):
                    z.extract(n, tmp)
                    a.psarc.append(os.path.join(tmp, n))
            merge_psarcs(a.psarc, a.tree, a.dry_run)
        finally:
            shutil.rmtree(tmp, ignore_errors=True)
    else:
        if not a.psarc:
            raise SystemExit("merge_dlc.py: give --addc ZIP or --psarc FILE")
        merge_psarcs(a.psarc, a.tree, a.dry_run)


if __name__ == "__main__":
    main()
