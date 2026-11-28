#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

"""Compare two `W2048_DIGEST` logs: the emulator's live run against a replay of the same capture.

The digest (see `vita3k/renderer/src/port_trace.h` in the recorder patch, and
`docs/notes/renderer-port.md`, "The per-draw digest") prints one line per draw of everything the draw
*reads* - programs, GXM record state, render target, draw parameters, and a content digest of the index
buffer, every uniform block and every vertex stream - plus one line per texture binding with its source
address, size, format and content digest.

How the comparison works:

  * **Draws are matched by identity** - render target, programs, record state, draw parameters and index
    buffer - and then compared on the *payload* fields (`stream`, `ubuf`). That separation is the point:
    if the emulator and the replay disagree about which draw to run, that is a state problem, while the
    same draw reading different bytes is a data problem (a capture page snapshotted at flush time).
  * **Guest addresses are not compared**, because the renderer's own ring buffers put the same bytes at
    different addresses in different runs. Sizes and content digests are compared.
  * **Texture bindings** are compared as a multiset on unit, source address, size, format and hash.
  * Interleaved log text is stripped first: on the emulator the guest thread writes log lines to the same
    descriptor and will splice text into the middle of a digest line.

    compare_digests.py --emu work/d4/emu.digest --port work/d4/port.digest
    compare_digests.py --emu ... --port ... --frame 5 --verbose
    compare_digests.py --emu ... --port ... --quiet      # exit status only

Exit status is 0 when every frame agrees on every field, 1 when anything differs, 2 when a file cannot
be read or holds no digest lines.
"""

import argparse
import collections
import re
import sys

LOG_LINE = re.compile(r"\[\d{2}:\d{2}:\d{2}\.\d+\] \|[A-Z]\| \[[a-z_]+\]: .*?(?=(?:port-digest|$))", re.S)
FRAME = re.compile(r"\bf=(\d+)")
TEX = re.compile(r"unit (\S+?) addr (0x[0-9a-f]+) size (\d+) fmt (\d+) hash ([0-9a-f]+)")

IDENTITY = ("target", "prog", "state", "draws", "idx")
PAYLOAD = ("ubuf", "stream")
# `state` is deliberately absent: its hash covers the raw `SceGxmColorSurface` and
# `SceGxmDepthStencilSurface` structs, whose layout contains guest pointers, so it differs between
# any two producers even when every field is equal. A producer-neutral state hash would have to be
# added to the digest itself (out of scope here).
NEUTRAL_FIELDS = ("target", "prog", "draws", "idx", "stream", "ubuf")


def fields(line, neutral=False):
    """The draw's fields, with the guest addresses the renderer assigns itself left out."""
    line = LOG_LINE.sub("", line)
    out = {}
    match = re.search(r"target (0x[0-9a-f]+)\+(\d+x\d+/\d+) fmt (\d+)", line)
    if match:
        if neutral:
            out["target"] = f"{match.group(2)} fmt {match.group(3)}"
        else:
            out["target"] = "+".join(match.groups())
    match = re.search(r"prog ([0-9a-f]+)/([0-9a-f]+) state ([0-9a-f]+) draws (\S+)", line)
    if match:
        out["prog"] = match.group(1) + "/" + match.group(2)
        out["state"] = match.group(3)
        out["draws"] = match.group(4)
    match = re.search(r"idx 0x[0-9a-f]+\+(\d+)=([0-9a-f]+)", line)
    if match:
        if neutral:
            out["idx"] = f"idx+{match.group(1)}={match.group(2)}"
        else:
            out["idx"] = "count" + match.group(1) + "=" + match.group(2)
    out["ubuf"] = ",".join(sorted(f"{n}+{s}={h}" for n, s, h in re.findall(r"(ubuf\w+) 0x[0-9a-f]+\+(\d+)=([0-9a-f]+)", line)))
    out["stream"] = ",".join(sorted(f"{n}+{s}={h}" for n, s, h in re.findall(r"(stream\d+) 0x[0-9a-f]+\+(\d+)=([0-9a-f]+)", line)))
    return out


def identity(draw):
    return tuple(draw.get(key, "") for key in IDENTITY)


def load(path, neutral=False):
    """{'draws': {frame: [draw, ...]}, 'textures': {frame: Counter(...)}}"""
    raw = LOG_LINE.sub("", open(path, errors="replace").read())
    out = {"draws": collections.defaultdict(list), "textures": collections.defaultdict(collections.Counter)}
    for chunk in raw.split("port-digest")[1:]:
        match = FRAME.search(chunk)
        if not match:
            continue
        frame = int(match.group(1))
        if chunk.startswith("-tex"):
            found = TEX.search(chunk)
            if found:
                if neutral:
                    # Strip address: (unit, size, fmt, hash)
                    out["textures"][frame][(found.group(1), found.group(3), found.group(4), found.group(5))] += 1
                else:
                    out["textures"][frame][found.groups()] += 1
            continue
        out["draws"][frame].append(fields(chunk, neutral=neutral))
    return out


def describe(draw, neutral=False):
    key_order = NEUTRAL_FIELDS if neutral else (IDENTITY + PAYLOAD)
    return " ".join(f"{key}={draw[key]}" for key in key_order if draw.get(key))


def compare_frame(live, replay, verbose):
    """Returns (problems, summary lines)."""
    problems = []
    lines = []

    live_by_identity = collections.defaultdict(list)
    for draw in live:
        live_by_identity[identity(draw)].append(draw)
    unmatched_live = list(live)

    matched = 0
    differing = collections.Counter()
    for draw in replay:
        candidates = live_by_identity.get(identity(draw))
        if not candidates:
            problems.append(("draw only in the replay", draw))
            continue
        counterpart = candidates.pop(0)
        unmatched_live.remove(counterpart)
        matched += 1
        for field in PAYLOAD:
            if draw.get(field, "") != counterpart.get(field, ""):
                differing[field] += 1
                if verbose:
                    problems.append((f"draw matched by identity, {field} differs", draw, counterpart))
    for draw in unmatched_live:
        problems.append(("draw only in the emulator", draw))
    for field in PAYLOAD:
        if differing[field]:
            problems.append((f"{differing[field]} matched draw(s) read a different {field}", None))

    if live or replay:
        lines.append(f"draws {matched}/{max(len(live), len(replay))} identity-matched, "
                     f"stream differs {differing['stream']}, ubuf differs {differing['ubuf']}")
    return problems, lines


def compare_frame_neutral(live_draws, replay_draws, live_tex, replay_tex, verbose, show):
    """Producer-neutral comparison of one frame."""
    n_emu = len(live_draws)
    n_port = len(replay_draws)
    min_draws = min(n_emu, n_port)

    # Program-pair multiset
    emu_progs = collections.Counter(d["prog"] for d in live_draws if "prog" in d)
    port_progs = collections.Counter(d["prog"] for d in replay_draws if "prog" in d)
    only_emu_progs = emu_progs - port_progs
    only_port_progs = port_progs - emu_progs

    # Target size/format multiset
    emu_targets = collections.Counter(d["target"] for d in live_draws if "target" in d)
    port_targets = collections.Counter(d["target"] for d in replay_draws if "target" in d)
    only_emu_targets = emu_targets - port_targets
    only_port_targets = port_targets - emu_targets

    # Positional comparison of paired draws
    per_field = collections.Counter()
    differing_draws = []
    first_diverge_idx = None

    for i in range(min_draws):
        ed = live_draws[i]
        pd = replay_draws[i]
        diff_fields = [k for k in NEUTRAL_FIELDS if ed.get(k, "") != pd.get(k, "")]
        for k in diff_fields:
            per_field[k] += 1
        if diff_fields:
            if first_diverge_idx is None:
                first_diverge_idx = i
            differing_draws.append((i, diff_fields, ed, pd))

    if first_diverge_idx is None and n_emu != n_port:
        first_diverge_idx = min_draws

    # Textures
    only_emu_tex = live_tex - replay_tex
    only_port_tex = replay_tex - live_tex
    tex_ok = sum((live_tex & replay_tex).values())
    tex_total = max(sum(live_tex.values()), sum(replay_tex.values()))

    has_diff = (n_emu != n_port or bool(only_emu_progs) or bool(only_port_progs)
                or bool(only_emu_targets) or bool(only_port_targets)
                or any(per_field.values()) or bool(only_emu_tex) or bool(only_port_tex))

    all_differing = []
    for i, diff_fields, ed, pd in differing_draws:
        all_differing.append({"type": "paired", "index": i, "diff_fields": diff_fields, "emu": ed, "port": pd})
    if n_emu > n_port:
        for i in range(n_port, n_emu):
            all_differing.append({"type": "extra_emu", "index": i, "emu": live_draws[i]})
    elif n_port > n_emu:
        for i in range(n_emu, n_port):
            all_differing.append({"type": "extra_port", "index": i, "port": replay_draws[i]})

    diff_count = (len(all_differing)
                  + (1 if (only_emu_progs or only_port_progs) else 0)
                  + (1 if (only_emu_targets or only_port_targets) else 0)
                  + (1 if (only_emu_tex or only_port_tex) else 0))

    verdict = "identical" if not has_diff else f"{diff_count} difference(s)"

    detail_lines = []
    if n_emu != n_port:
        diverge_str = f" (first divergence at draw [{first_diverge_idx}])" if first_diverge_idx is not None else ""
        detail_lines.append(f"    draw count differs: emu has {n_emu}, port has {n_port}")
        detail_lines.append(f"    positional pairing after the first extra/missing draw is unreliable{diverge_str}")

    if only_emu_progs or only_port_progs:
        detail_lines.append("    program-pair multisets differ:")
        for p, c in sorted(only_emu_progs.items()):
            detail_lines.append(f"      emu-only : {p} (x{c})")
        for p, c in sorted(only_port_progs.items()):
            detail_lines.append(f"      port-only: {p} (x{c})")
    elif verbose and emu_progs:
        detail_lines.append(f"    program-pair multisets: identical ({len(emu_progs)} unique pair(s))")

    if only_emu_targets or only_port_targets:
        detail_lines.append("    target size/format multisets differ:")
        for t, c in sorted(only_emu_targets.items()):
            detail_lines.append(f"      emu-only : {t} (x{c})")
        for t, c in sorted(only_port_targets.items()):
            detail_lines.append(f"      port-only: {t} (x{c})")
    elif verbose and emu_targets:
        detail_lines.append(f"    target size/format multisets: identical ({len(emu_targets)} unique target(s))")

    if any(per_field.values()):
        diff_str = ", ".join(f"{k}: {per_field[k]}" for k in NEUTRAL_FIELDS if per_field[k])
        detail_lines.append(f"    per-field differences in {min_draws} paired draw(s): {diff_str}")
    elif min_draws > 0 and verbose:
        detail_lines.append(f"    per-field differences in {min_draws} paired draw(s): none (0)")

    if all_differing:
        detail_lines.append(f"    differing draws (showing up to {len(all_differing) if verbose else show}):")
        max_show = len(all_differing) if verbose else show
        for entry in all_differing[:max_show]:
            if entry["type"] == "paired":
                detail_lines.append(f"      draw [{entry['index']}] differs in {', '.join(entry['diff_fields'])}:")
                detail_lines.append(f"        emu : {describe(entry['emu'], neutral=True)}")
                detail_lines.append(f"        port: {describe(entry['port'], neutral=True)}")
            elif entry["type"] == "extra_emu":
                detail_lines.append(f"      draw [{entry['index']}] only in emu:")
                detail_lines.append(f"        emu : {describe(entry['emu'], neutral=True)}")
            elif entry["type"] == "extra_port":
                detail_lines.append(f"      draw [{entry['index']}] only in port:")
                detail_lines.append(f"        port: {describe(entry['port'], neutral=True)}")
        if not verbose and len(all_differing) > show:
            detail_lines.append(f"      ... ({len(all_differing) - show} more differing draw(s) omitted, use --verbose)")

    if only_emu_tex or only_port_tex:
        detail_lines.append(f"    textures differ ({sum(only_emu_tex.values())} emu-only, {sum(only_port_tex.values())} port-only):")
        tex_diffs = []
        for t, c in sorted(only_emu_tex.items()):
            tex_diffs.append(f"      emu-only : unit {t[0]} size {t[1]} fmt {t[2]} hash {t[3]} (x{c})")
        for t, c in sorted(only_port_tex.items()):
            tex_diffs.append(f"      port-only: unit {t[0]} size {t[1]} fmt {t[2]} hash {t[3]} (x{c})")
        max_tex_show = len(tex_diffs) if verbose else show
        for line in tex_diffs[:max_tex_show]:
            detail_lines.append(line)
        if not verbose and len(tex_diffs) > show:
            detail_lines.append(f"      ... ({len(tex_diffs) - show} more differing texture binding(s) omitted)")
    elif verbose and (live_tex or replay_tex):
        detail_lines.append(f"    textures: identical ({tex_ok} binding(s))")

    return has_diff, verdict, detail_lines, tex_ok, tex_total


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--emu", required=True, help="the emulator's W2048_DIGEST_OUT file")
    parser.add_argument("--port", required=True, help="the replay's W2048_DIGEST_OUT file")
    parser.add_argument("--frame", type=int, help="report only this frame")
    parser.add_argument("--verbose", action="store_true", help="print every differing entry")
    parser.add_argument("--show", type=int, default=3, help="differing entries to print per frame (default 3)")
    parser.add_argument("--quiet", action="store_true", help="per-frame verdict only")
    parser.add_argument("--neutral", action="store_true", help="producer-neutral comparison (positional pairing, strip guest addresses)")
    parser.add_argument("--ignore-addresses", action="store_true", dest="neutral", help="alias for --neutral")
    args = parser.parse_args()

    try:
        live = load(args.emu, neutral=args.neutral)
        replay = load(args.port, neutral=args.neutral)
    except OSError as error:
        print(f"cannot read: {error}", file=sys.stderr)
        return 2
    if not live["draws"] or not replay["draws"]:
        print("no digest lines found (was W2048_DIGEST set, and did the run reach a draw?)", file=sys.stderr)
        return 2

    frames = sorted(set(live["draws"]) | set(replay["draws"]))
    if args.frame is not None:
        frames = [frame for frame in frames if frame == args.frame]

    bad_frames = 0
    for frame in frames:
        live_draws = live["draws"].get(frame, [])
        replay_draws = replay["draws"].get(frame, [])
        live_tex = live["textures"].get(frame, collections.Counter())
        replay_tex = replay["textures"].get(frame, collections.Counter())

        if args.neutral:
            has_diff, verdict, detail_lines, tex_ok, tex_total = compare_frame_neutral(
                live_draws, replay_draws, live_tex, replay_tex, args.verbose, args.show
            )
            if has_diff:
                bad_frames += 1
            print(f"f={frame:<3} draws: {len(live_draws)} emu, {len(replay_draws)} port; textures {tex_ok}/{tex_total} identical  ->  {verdict}")
            if not args.quiet:
                for line in detail_lines:
                    print(line)
        else:
            problems, lines = compare_frame(live_draws, replay_draws, args.verbose)
            only_live, only_replay = live_tex - replay_tex, replay_tex - live_tex
            if only_live or only_replay:
                problems.append((f"textures differ ({sum(only_live.values())} emu-only, {sum(only_replay.values())} replay-only)", None))
            tex_ok = sum((live_tex & replay_tex).values())
            tex_total = sum(live_tex.values()) or sum(replay_tex.values())

            if problems:
                bad_frames += 1
            verdict = "identical" if not problems else f"{len(problems)} difference(s)"
            print(f"f={frame:<3} {'/'.join(lines)}; textures {tex_ok}/{tex_total} identical  ->  {verdict}")
            if args.quiet:
                continue
            shown = problems if args.verbose else problems[: args.show]
            for problem in shown:
                print(f"    {problem[0]}")
                for draw in problem[1:]:
                    if draw is not None:
                        print(f"      {describe(draw)}")

    print(f"{len(frames)} frame(s), {bad_frames} with differences")
    return 0 if bad_frames == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
