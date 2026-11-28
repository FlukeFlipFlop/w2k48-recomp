#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

"""Merge / inspect tool for the shader manifest (format "w2k48-shader-manifest 1").

  shader_manifest.py merge A B... -o OUT   union, sorted, deduplicated; refuses mixed versions
  shader_manifest.py stats FILE            counts per stage, programs, pipelines
  shader_manifest.py check FILE            well-formedness + field-length guard (no shader bytes)

The format is specified in docs/notes/renderer-port.md ("Shader manifest"). Stdlib only.
"""
import argparse
import re
import sys

MAGIC = "w2k48-shader-manifest 1"
HEX = r"[0-9a-f]+"
TAGS = {"-", "masked-fetch1"}
MAX_FIELD = 64        # a sha256 is the longest key a record may carry
MAX_REC = 2048        # P record_data hex (the fixed-function state prefix, ~2 * 300 bytes)
MAX_LIST = 1024       # comma lists (16 texture formats, attributes, streams)
MAX_LINE = 4096
ORDER = {"V": 0, "F": 1, "P": 2}

RE_HEXLIST = re.compile(r"^%s(,%s)*$" % (HEX, HEX))
RE_ID = re.compile(r"^[0-9a-f]{16}$")
RE_SHA = re.compile(r"^[0-9a-f]{64}$")


def read(path):
    with open(path, encoding="ascii") as f:
        lines = f.read().split("\n")
    if lines and lines[-1] == "":
        lines.pop()
    if len(lines) < 3 or lines[0] != MAGIC:
        raise SystemExit("%s: not a %s file" % (path, MAGIC))
    return lines[:3], lines[3:]


def sort_key(line):
    return (ORDER.get(line[:1], 9), line)


def check_lines(body):
    errs = []
    ids = {}
    pend = []
    seen = set()
    for n, line in enumerate(body, 4):
        if line in seen:
            errs.append((n, "duplicate record"))
        seen.add(line)
        if not line.isascii() or any(c in line for c in "\t\r"):
            errs.append((n, "non-ASCII or control character"))
            continue
        f = line.split(" ")
        k = f[0]
        if len(line) > MAX_LINE:
            errs.append((n, "line too long"))
            continue
        for x in f:
            lim = MAX_REC if (k == "P" and x is f[-1]) else MAX_LIST if "," in x else MAX_FIELD
            if len(x) > lim:
                errs.append((n, "field longer than a key needs (%d chars)" % len(x)))
        if k in ("V", "F"):
            if len(f) != 7:
                errs.append((n, "%s record has %d fields, want 7" % (k, len(f))))
                continue
            _, vid, prog, tag, mask = f[:5]
            if not RE_ID.match(vid) or not RE_SHA.match(prog) or tag not in TAGS or mask not in ("0", "1"):
                errs.append((n, "bad id/program/tag/mask"))
                continue
            if k == "F":
                cf, tex = f[5], f[6]
                if not re.fullmatch(HEX, cf) or len(cf) > 8:
                    errs.append((n, "bad colour format"))
                    continue
            else:
                tex, attrs = f[5], f[6]
                if attrs != "-" and not all(re.fullmatch(r"%s(:%s){4}" % (HEX, HEX), x) for x in attrs.split(",")):
                    errs.append((n, "bad attribute list"))
                    continue
            if not RE_HEXLIST.match(tex) or len(tex.split(",")) != 16:
                errs.append((n, "texture list is not 16 hex values"))
                continue
            ids.setdefault(k, set()).add(vid)
        elif k == "P":
            if len(f) != 11:
                errs.append((n, "P record has %d fields, want 11" % len(f)))
                continue
            _, ph, vid, fid, prim, rp, blend, tc, flags, streams, rec = f
            ok = (re.fullmatch(r"[0-9a-f]{16}", ph) and RE_ID.match(vid) and RE_ID.match(fid)
                  and re.fullmatch(HEX, prim) and RE_HEXLIST.match(rp) and len(rp.split(",")) == 5
                  and RE_HEXLIST.match(blend) and len(blend.split(",")) == 8
                  and RE_HEXLIST.match(tc) and len(tc.split(",")) == 2
                  and re.fullmatch("[01]{4}", flags)
                  and (streams == "-" or re.fullmatch(r"%s:%s(,%s:%s)*" % (HEX, HEX, HEX, HEX), streams))
                  and re.fullmatch(r"([0-9a-f]{2})+", rec))
            if not ok:
                errs.append((n, "malformed P record"))
                continue
            pend.append((n, vid, fid))
        else:
            errs.append((n, "unknown record type %r" % k))
    for n, vid, fid in pend:
        if vid not in ids.get("V", ()):
            errs.append((n, "pipeline references unknown vertex variant %s" % vid))
        if fid not in ids.get("F", ()):
            errs.append((n, "pipeline references unknown fragment variant %s" % fid))
    if body != sorted(body, key=sort_key):
        errs.append((0, "records are not in canonical order (run merge)"))
    return errs


def cmd_merge(a):
    head = None
    recs = set()
    for p in a.inputs:
        h, body = read(p)
        if head is None:
            head = h
        elif h != head:
            raise SystemExit("%s: header %r differs from %r (version/target mismatch)" % (p, h[1:], head[1:]))
        recs.update(body)
    with open(a.o, "w", encoding="ascii", newline="\n") as f:
        f.write("\n".join(head + sorted(recs, key=sort_key)) + "\n")
    print("%s: %d records" % (a.o, len(recs)))


def cmd_stats(a):
    h, body = read(a.file)
    v = [l.split(" ") for l in body if l[:1] == "V"]
    fr = [l.split(" ") for l in body if l[:1] == "F"]
    p = [l for l in body if l[:1] == "P"]
    print(h[1], h[2])
    print("vertex variants:   %d (%d programs)" % (len(v), len({x[2] for x in v})))
    print("fragment variants: %d (%d programs, %d masked-fetch)" % (len(fr), len({x[2] for x in fr}), sum(x[3] != "-" for x in fr)))
    print("programs total:    %d" % len({x[2] for x in v + fr}))
    print("pipelines:         %d" % len(p))
    print("bytes:             %d" % sum(len(l) + 1 for l in body))


def cmd_check(a):
    h, body = read(a.file)
    if not re.fullmatch(r"shader-version [0-9]+", h[1]) or h[2] != "target spirv-vulkan":
        raise SystemExit("%s: bad header lines %r" % (a.file, h[1:]))
    errs = check_lines(body)
    for n, e in errs[:20]:
        print("%s:%d: %s" % (a.file, n, e))
    if errs:
        print("check FAILED: %d problem(s)" % len(errs))
        sys.exit(1)
    print("check ok: %d records" % len(body))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sp = ap.add_subparsers(dest="cmd", required=True)
    m = sp.add_parser("merge")
    m.add_argument("inputs", nargs="+")
    m.add_argument("-o", required=True)
    m.set_defaults(fn=cmd_merge)
    s = sp.add_parser("stats")
    s.add_argument("file")
    s.set_defaults(fn=cmd_stats)
    c = sp.add_parser("check")
    c.add_argument("file")
    c.set_defaults(fn=cmd_check)
    a = ap.parse_args()
    a.fn(a)


if __name__ == "__main__":
    main()
