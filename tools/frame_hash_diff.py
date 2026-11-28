#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

"""Compare two W2048_FRAME_HASH files (the frame-hash oracle, task 16).

    tools/frame_hash_diff.py a.txt b.txt [--context N]

Each line: "frame <n> guest_vblank <v> hash <h> present s<addr> all <c> surfaces <k> [s<addr>:<WxH>:<hash>:<centre> ...]".
`hash` is the presented surface (the oracle). `all` chains every colour surface drawn in the frame and
is informational: intermediate surfaces can hold never-written regions (uninitialised GPU memory), so
a difference in `all` alone is reported but does not fail (use --strict-all to fail on it).
Prints the first divergent frame, the runs of divergent frames, which surfaces differ in the first
one, and the frame numbers to dump for a look (W2048_LIVE_DUMP_FRAME=<list>). Frames present in only
one file are reported separately and compared over the common range.
Exit 0 identical, 1 presented hashes differ (or frames missing/vblank differs), 2 bad input.
"""
import argparse, sys

def load(path):
    d = {}
    for line in open(path, errors="replace"):
        t = line.split()
        if len(t) < 10 or t[0] != "frame" or t[2] != "guest_vblank" or t[4] != "hash" or t[6] != "present":
            continue
        d[int(t[1])] = (int(t[3]), t[5], t[7], t[9], t[12:])
    return d

def runs(frames):
    out = []
    for f in frames:
        if out and f == out[-1][1] + 1:
            out[-1][1] = f
        else:
            out.append([f, f])
    return out

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("a"); ap.add_argument("b")
    ap.add_argument("--strict-all", action="store_true")
    ap.add_argument("--context", type=int, default=2, help="frames before/after each run to suggest for dumping")
    o = ap.parse_args()
    a, b = load(o.a), load(o.b)
    if not a or not b:
        print(f"FAIL: no frame lines in {o.a if not a else o.b}"); return 2
    common = sorted(set(a) & set(b))
    only_a, only_b = sorted(set(a) - set(b)), sorted(set(b) - set(a))
    print(f"{o.a}: {len(a)} frames ({min(a)}..{max(a)}); {o.b}: {len(b)} frames ({min(b)}..{max(b)}); common {len(common)}")
    if only_a or only_b:
        print(f"frames only in a: {len(only_a)}; only in b: {len(only_b)}")
    div = [f for f in common if a[f][1] != b[f][1]]
    vbl = [f for f in common if a[f][0] != b[f][0]]
    if vbl:
        print(f"guest_vblank differs in {len(vbl)} frames, first at frame {vbl[0]} ({a[vbl[0]][0]} vs {b[vbl[0]][0]})")
    alldiff = [f for f in common if a[f][3] != b[f][3]]
    missing = [f for f in common if a[f][2].startswith("missing")]
    if missing:
        print(f"note: presented surface not among the frame's drawn surfaces in {len(missing)} frames of a (first {missing[0]}); their hash is 0")
    if alldiff:
        names = {}
        for f in alldiff:
            for x, y in zip(a[f][4], b[f][4]):
                if x != y:
                    k = ":".join(x.split(":")[:2]); names[k] = names.get(k, 0) + 1
        print(f"`all` (informational) differs in {len(alldiff)} frames, first {alldiff[0]}; differing surfaces: " +
              ", ".join(f"{k} x{n}" for k, n in sorted(names.items(), key=lambda kv: -kv[1])))
    if not div and not only_a and not only_b and not vbl and not (alldiff and o.strict_all):
        print(f"IDENTICAL presented hashes: {len(common)} frames" + (" (intermediate surfaces differ, see above)" if alldiff else ""))
        return 0
    if div:
        f = div[0]
        print(f"first divergent frame: {f} (hash {a[f][1]} vs {b[f][1]}, guest_vblank {a[f][0]} vs {b[f][0]})")
        sa, sb = a[f][4], b[f][4]
        for i in range(max(len(sa), len(sb))):
            x = sa[i] if i < len(sa) else "-"; y = sb[i] if i < len(sb) else "-"
            if x != y:
                print(f"  surface {i}: a {x}\n              b {y}")
        r = runs(div)
        print(f"divergent frames: {len(div)} of {len(common)} in {len(r)} run(s)")
        for lo, hi in r[:20]:
            print(f"  frames {lo}..{hi} ({hi - lo + 1})")
        if len(r) > 20:
            print(f"  ... {len(r) - 20} more runs")
        want = sorted({x for lo, hi in r[:5] for x in (lo - o.context, lo, hi, hi + o.context) if x in a})
        print("dump with: W2048_LIVE_DUMP_FRAME=" + ",".join(map(str, want)) + " W2048_LIVE_DUMP_DIR=<dir>")
    return 1

if __name__ == "__main__":
    sys.exit(main())
