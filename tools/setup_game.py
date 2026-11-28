#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

"""Turn the user's own PCSA00015 dump into build/game/eboot.elf and build/game/data, and check both.

    setup_game.py --tool build/import/w2k48-import --game PATH [--game PATH ...] [--out game]

PATH: zips of the game, the 01.04 patch and the DLC (found by their PARAM.SFO, any file names; a shell glob is
fine), a Vita3K data directory (ux0/app/PCSA00015 ...), a directory of zips, a directory with eboot.elf and data/,
or an eboot.elf plus a data directory. Nothing is written to the inputs.

What happens (the same code runs inside the Flatpak build and in a native `make setup`):

  1. src/importer (w2k48-import, built from a few Vita3K sources) finds the content, picks the eboot,
     turns it into <out>/eboot.elf and checks its sha256 against data/eboot.sha256 - the wrong
     version or a missing patch stops here with a message, before any large file is read;
  2. the psarc archives it lists are extracted into <out>/data, later layers over earlier ones (data, data1,
     data2), then the DLC archives are merged add-only (tools/merge_dlc.py: the patch wins);
  3. <out>/data is compared with data/game-data.sha256 (path, size, sha256 of every file; hashes
     only, no content): any missing, extra or changed file is an error.

The game's data is the user's own and stays on this machine.
"""
import argparse
import hashlib
import os
import shutil
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, HERE)
import merge_dlc  # noqa: E402
import psarc  # noqa: E402

EBOOT_SHA_FILE = os.path.join(ROOT, "data", "eboot.sha256")
DATA_LIST = os.path.join(ROOT, "data", "game-data.sha256")


def sha256_file(path, chunk=1 << 22):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        while True:
            b = f.read(chunk)
            if not b:
                break
            h.update(b)
    return h.hexdigest()


def extract_psarc(archive, out_root):
    """psarc.py's `extract` into out_root (entry names begin with data/)."""
    arc = psarc.Psarc(archive)
    written = 0
    for e, data in arc.iter_all():
        name = arc.name_of(e["index"])
        if name == "(file list)":
            continue
        rel = name if name and not name.endswith("/") else f"{e['index']:05d}.bin"
        dest = os.path.join(out_root, rel.lstrip("/"))
        os.makedirs(os.path.dirname(dest) or out_root, exist_ok=True)
        with open(dest, "wb") as out:
            out.write(data)
        written += 1
    return written


def validate_tree(tree, listing):
    """Compare tree with the shipped list; returns the list of problems (empty = identical)."""
    want = {}
    with open(listing) as f:
        for line in f:
            if line.startswith("#") or not line.strip():
                continue
            h, size, rel = line.rstrip("\n").split(None, 2)
            want[rel] = (int(size), h)
    have = {}
    for dp, _, fns in os.walk(tree):
        for fn in fns:
            p = os.path.join(dp, fn)
            have[os.path.relpath(p, tree).replace(os.sep, "/")] = p
    problems = []
    missing = sorted(set(want) - set(have))
    extra = sorted(set(have) - set(want))
    if missing:
        problems.append(f"{len(missing)} files are missing, e.g. {', '.join(missing[:5])}")
    if extra:
        problems.append(f"{len(extra)} unexpected files, e.g. {', '.join(extra[:5])}")
    bad = []
    for rel in sorted(set(want) & set(have)):
        size, h = want[rel]
        p = have[rel]
        if os.path.getsize(p) != size or sha256_file(p) != h:
            bad.append(rel)
    if bad:
        problems.append(f"{len(bad)} files differ from the expected size/sha256, e.g. {', '.join(bad[:5])}")
    return problems, len(want)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--tool", required=True, help="the built w2k48-import binary")
    ap.add_argument("--game", action="append", nargs="+", required=True, metavar="PATH", help="a game input (repeatable)")
    ap.add_argument("--out", default=os.path.join(ROOT, "build", "game"), help="output directory (default: build/game/)")
    ap.add_argument("--work", help="scratch directory for the import (default: <out>/.import, removed afterwards)")
    a = ap.parse_args()
    games = [p for group in a.game for p in group]
    out = os.path.abspath(a.out)
    work = os.path.abspath(a.work or os.path.join(out, ".import"))
    if os.path.islink(out):
        raise SystemExit(f"error: {out} is a symlink: the game tree must be a real directory")
    os.makedirs(out, exist_ok=True)
    shutil.rmtree(work, ignore_errors=True)
    os.makedirs(work)
    try:
        cmd = [a.tool, "--out", work, "--expect", EBOOT_SHA_FILE]
        for g in games:
            cmd += ["--game", g]
        if subprocess.call(cmd) != 0:
            raise SystemExit("import failed (see the message above); nothing was built")
        shutil.copyfile(os.path.join(work, "eboot.elf"), os.path.join(out, "eboot.elf"))
        want = next(l.split()[0] for l in open(EBOOT_SHA_FILE) if len(l.split()) > 1 and l.split()[1] == "eboot.elf")
        if sha256_file(os.path.join(out, "eboot.elf")) != want:
            raise SystemExit("error: eboot.elf was damaged while copying")

        layers, dlc, trees = [], [], []
        for line in open(os.path.join(work, "sources.txt")):
            kind, path = line.rstrip("\n").split(" ", 1)
            {"layer": layers, "dlc": dlc, "tree": trees}[kind].append(path)
        data = os.path.join(out, "data")
        shutil.rmtree(data, ignore_errors=True)
        if trees:
            print(f"copying the asset tree {trees[0]} ...", flush=True)
            shutil.copytree(trees[0], data)
        else:
            for arc in layers:
                n = extract_psarc(arc, out)
                print(f"{os.path.basename(arc)}: {n} files", flush=True)
            if not os.path.isdir(data):
                raise SystemExit("error: the archives hold no data/ tree")
            merge_dlc.merge_psarcs(dlc, data)
    finally:
        shutil.rmtree(work, ignore_errors=True)

    print("checking build/game/data against data/game-data.sha256 ...", flush=True)
    problems, n = validate_tree(os.path.join(out, "data"), DATA_LIST)
    if problems:
        raise SystemExit("error: the asset tree is not the one this project is built for:\n  " + "\n  ".join(problems) +
                         "\n  (a wrong or incomplete input: the base game, the 01.04 patch and both DLC archives are needed)")
    os.makedirs(os.path.join(out, "savedata"), exist_ok=True)
    print(f"done: {out}: eboot.elf (APP_VER 01.04) and {n} data files, all matching the shipped lists")
    return 0


if __name__ == "__main__":
    sys.exit(main())
