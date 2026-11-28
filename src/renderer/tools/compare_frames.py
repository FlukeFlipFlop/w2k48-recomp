#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

"""Compare the reference frames the emulator's recorder wrote with the ones a replay wrote.

Both sides name their dumps `<prefix>.frame<F>.surf<addr>.ppm` - the emulator's recorder
(`W2048_REF_PPM`) and the replay tool (`--dump-frame`, with `--scan-frames`) - so a frame and a
guest colour surface pair up by file name alone. This script pairs them, reports how far apart the
two renderers are per file, and can write a diff image where the difference is amplified.

    compare_frames.py --dir work/cmp3 --a emu --b port
    compare_frames.py --dir work/cmp3 --a emu --b port --png work/cmp3/diff
    compare_frames.py --dir work/cmp3 --a emu --b port --match
    compare_frames.py --dir work/cmp3 --a emu --b port --view port --png work/cmp3/look

The two renderers do not have to agree on everything for the output to be useful: what is being
looked for is whether the same surfaces hold the same picture, and if not, roughly where they start
to differ (the mean, the share of pixels that differ at all, and the largest difference).

`--match` answers the question the per-frame table cannot: whether the two sides are showing the
same thing at all, just at different frames or in different surface slots. It compares every frame
of one side against *every* frame of the other side that shares a surface, on a subsampled signature
(so it stays fast on 960x544 images), and prints the best match per frame. Two runs that are shifted
by a frame, or a capture whose window boundary is off by one, show up here as an off-diagonal best
match. `--view` writes a side's own images as PNG, for looking at what one renderer produced without
building a difference image first.
"""

import argparse
import os
import re
import struct
import sys
import zlib

NAME = re.compile(r"\.frame(\d+)\.surf([0-9a-f]{8})\.ppm$")


def read_ppm(path):
    with open(path, "rb") as handle:
        data = handle.read()
    parts = data.split(b"\n", 3)
    if parts[0] != b"P6":
        raise ValueError(f"{path}: not a binary PPM ({parts[0]!r})")
    width, height = (int(value) for value in parts[1].split())
    pixels = parts[3]
    if len(pixels) != width * height * 3:
        raise ValueError(f"{path}: {len(pixels)} bytes for {width}x{height}")
    return width, height, pixels


def write_png(path, width, height, rgb):
    rows = b"".join(b"\x00" + rgb[y * width * 3:(y + 1) * width * 3] for y in range(height))

    def chunk(tag, body):
        payload = tag + body
        return struct.pack(">I", len(body)) + payload + struct.pack(">I", zlib.crc32(payload) & 0xFFFFFFFF)

    png = b"\x89PNG\r\n\x1a\n"
    png += chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0))
    png += chunk(b"IDAT", zlib.compress(rows, 6))
    png += chunk(b"IEND", b"")
    with open(path, "wb") as handle:
        handle.write(png)


def compare(a_path, b_path):
    width, height, a = read_ppm(a_path)
    b_width, b_height, b = read_ppm(b_path)
    if (width, height) != (b_width, b_height):
        return None
    total = width * height
    differing = 0
    worst = 0
    channel_sum = 0
    for i in range(total):
        offset = i * 3
        pixel_differs = False
        for channel in range(3):
            delta = abs(a[offset + channel] - b[offset + channel])
            channel_sum += delta
            worst = max(worst, delta)
            if delta > 8:
                pixel_differs = True
        differing += 1 if pixel_differs else 0
    return {
        "width": width,
        "height": height,
        "mean": channel_sum / (total * 3.0),
        "worst": worst,
        "differing": 100.0 * differing / total,
    }


def diff_image(a_path, b_path, out_path, amplify=4):
    width, height, a = read_ppm(a_path)
    _, _, b = read_ppm(b_path)
    amplified = bytearray(width * height * 3)
    for i, (x, y) in enumerate(zip(a, b)):
        amplified[i] = min(255, abs(x - y) * amplify)
    write_png(out_path, width, height, bytes(amplified))
    return out_path


def signature(path, step=6):
    """A cheap subsampled luma grid, for comparing images against many candidates quickly."""
    width, height, pixels = read_ppm(path)
    out = []
    stride = width * 3
    for y in range(0, height, step):
        base = y * stride
        for x in range(0, width, step):
            offset = base + x * 3
            out.append((pixels[offset] + pixels[offset + 1] + pixels[offset + 2]) // 3)
    return out


def signature_distance(a, b):
    return sum(abs(x - y) for x, y in zip(a, b)) / len(a)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--dir", required=True, help="directory holding both sides' PPMs")
    parser.add_argument("--a", required=True, help="first prefix, e.g. the emulator's `emu`")
    parser.add_argument("--b", required=True, help="second prefix, e.g. the replay's `port`")
    parser.add_argument("--png", help="write an amplified difference image per pair to <PNG>.frameN.surfX.png")
    parser.add_argument("--only", type=int, help="report only this frame number")
    parser.add_argument("--quiet", action="store_true", help="print only the pairs that differ")
    parser.add_argument("--match", action="store_true",
                        help="match every frame of --a against all frames of --b that share its surface")
    parser.add_argument("--view", help="write this side's images as PNG under <PNG>.<side>.<name>.png")
    args = parser.parse_args()

    found = {}
    for entry in sorted(os.listdir(args.dir)):
        match = NAME.search(entry)
        if match is None:
            continue
        prefix = entry[: match.start()]
        if prefix not in (args.a, args.b):
            continue
        found.setdefault((int(match.group(1)), match.group(2)), {})[prefix] = os.path.join(args.dir, entry)

    if not found:
        print(f"no PPMs named <prefix>.frame<F>.surf<addr>.ppm in {args.dir}", file=sys.stderr)
        return 1

    pairs = sorted(key for key, sides in found.items() if args.a in sides and args.b in sides)
    one_sided = sorted(key for key, sides in found.items() if len(sides) == 1)
    print(f"{len(pairs)} frame/surface pair(s) with both sides, {len(one_sided)} only on one side")
    for frame, surface in one_sided[:10]:
        side = next(iter(found[(frame, surface)]))
        print(f"  only {side}: frame {frame} surface 0x{surface}")
    if len(one_sided) > 10:
        print(f"  ... and {len(one_sided) - 10} more")

    if args.view:
        if args.view not in (args.a, args.b):
            print(f"--view must name one of the two sides ({args.a}, {args.b})", file=sys.stderr)
            return 1
        if not args.png:
            print("--view also needs --png <prefix> to name the PNGs", file=sys.stderr)
            return 1
        for frame, surface in sorted(found):
            path = found[(frame, surface)].get(args.view)
            if path is None:
                continue
            out = f"{args.png}.{args.view}.frame{frame}.surf{surface}.png"
            write_png(out, *read_ppm(path))
            print(f"  {out}")

    if args.match:
        signatures = {}

        def sig(path):
            if path not in signatures:
                signatures[path] = signature(path)
            return signatures[path]

        def filled(values):
            return 100.0 * sum(1 for value in values if value) / len(values)

        by_surface = {}
        for (frame, surface), sides in found.items():
            for side, path in sides.items():
                by_surface.setdefault(surface, {}).setdefault(side, []).append((frame, path))
        for surface in sorted(by_surface):
            sides = by_surface[surface]
            mine = sorted(sides.get(args.a, []))
            theirs = sorted(sides.get(args.b, []))
            if not mine or not theirs:
                print(f"  surface 0x{surface}: {len(mine)} {args.a} frame(s), {len(theirs)} {args.b} frame(s) "
                      f"- nothing to match")
                continue
            print(f"  surface 0x{surface}: " +
                  ", ".join(f"{args.a} {frame} = {filled(sig(path)):.1f}% non-black" for frame, path in mine))
            for frame, path in mine:
                mine_sig = sig(path)
                ranked = sorted((signature_distance(mine_sig, sig(other)), other_frame)
                                for other_frame, other in theirs)
                best, rest = ranked[0], ranked[1:]
                note = ""
                if filled(sig(dict(theirs)[best[1]])) < 0.5:
                    note = "  <- best match is empty, so nothing was compared"
                print(f"    {args.a} frame {frame} ({filled(mine_sig):.1f}% non-black) best matches "
                      f"{args.b} frame {best[1]} (shift {best[1] - frame:+d}, distance {best[0]:.2f}), "
                      f"next {rest[0][0]:.2f}" + note)

    identical = 0
    for frame, surface in pairs:
        if args.only is not None and frame != args.only:
            continue
        sides = found[(frame, surface)]
        result = compare(sides[args.a], sides[args.b])
        if result is None:
            print(f"  frame {frame} surface 0x{surface}: different sizes")
            continue
        if result["worst"] == 0:
            identical += 1
        elif args.quiet:
            continue
        print(f"  frame {frame} surface 0x{surface}: {result['width']}x{result['height']}, "
              f"mean |diff| {result['mean']:.2f}, {result['differing']:.2f}% of pixels differ, "
              f"worst {result['worst']}")
        if args.png:
            out = f"{args.png}.frame{frame}.surf{surface}.png"
            diff_image(sides[args.a], sides[args.b], out)
            print(f"    difference image: {out}")
    print(f"{identical} pair(s) identical")
    return 0


if __name__ == "__main__":
    sys.exit(main())
