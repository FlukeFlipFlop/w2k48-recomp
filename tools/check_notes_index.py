#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

"""Fail if docs/notes/README.md and the notes directory disagree.

Every docs/notes/*.md (except README.md) must be linked from the index, and every .md file the
index links to inside docs/notes/ must exist. Run from anywhere: python3 tools/check_notes_index.py
"""
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
NOTES = os.path.join(ROOT, "docs", "notes")
INDEX = os.path.join(NOTES, "README.md")


def main() -> int:
    notes = sorted(f for f in os.listdir(NOTES) if f.endswith(".md") and f != "README.md")
    text = open(INDEX, encoding="utf-8").read()
    linked = set()
    for target in re.findall(r"\]\(([^)\s#]+)(?:#[^)\s]*)?\)", text):
        if re.match(r"^([a-zA-Z][a-zA-Z0-9+.-]*:|/)", target) or "/" in target or not target.endswith(".md"):
            continue
        linked.add(target)
    missing = [n for n in notes if n not in linked]
    dangling = sorted(n for n in linked if n not in notes)
    for n in missing:
        print("error: %s is not in the index" % n)
    for n in dangling:
        print("error: the index names %s, which does not exist" % n)
    if missing or dangling:
        return 1
    print("ok: %d notes, all indexed" % len(notes))
    return 0


if __name__ == "__main__":
    sys.exit(main())
