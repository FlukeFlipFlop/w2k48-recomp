# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

"""Pure logic of `nav.py record` / `nav.py replay`: events in, session files out (task-112, ANOM-091).

No sockets and no process handling here, so `nav.py --selftest` can exercise it. A recording is a list
of events the runner streamed (all frame numbers absolute, the handoff frame `H` known):

    pad    {"frame": F, "buttons": B, "lx": .., "ly": .., "rx": .., "ry": ..}   the pad state the guest read at the
                                                                               frame boundary F, sent on change
    touch  {"type": "touch"|"touch_move", "x", "y", "down", "frame": F}
    mark   {"type": "jitter"|"checkpoint"|"finish", "frame": F, "host_ns": N, "wall": "..."}

and the session folder gets segment.py (the replayable timeline), inputs.csv, marks.csv.
"""
from __future__ import annotations

import csv
import os
from typing import Any, Dict, List, Optional, Sequence, Tuple

# Dump window around a jitter mark on replay: frames mark-30 .. mark+10, every frame.
MARK_BEFORE = 30
MARK_AFTER = 10
# A pad boundary sample at frame F was read before F was presented; replaying it from the paused boundary
# F-1 makes the guest read it on the same frame. Approximate by one frame (live timing varies anyway).
PAD_FRAME_OFFSET = -1

NEUTRAL = (0, 128, 128, 128, 128)


INPUTS_HEADER = ["frame", "buttons_hex", "lx", "ly", "rx", "ry", "nav_frame"]
MARKS_HEADER = ["frame", "type", "number", "host_ns", "wall_time", "nav_frame"]


def pad_rows(events: Sequence[Dict[str, Any]]) -> List[Tuple[int, int, int, int, int, int, int]]:
    """(frame, buttons, lx, ly, rx, ry, nav_frame) for every pad event, in order. `frame` is the presented-frame
    counter (what the on-screen counter and frames.csv show) when the state was sampled; `nav_frame` is the
    harness frame base that replay steps in."""
    rows = []
    for ev in events:
        if ev.get("event") == "pad":
            nav = int(ev["frame"])
            rows.append((int(ev.get("pframe", nav)), int(ev["buttons"]), int(ev["lx"]), int(ev["ly"]),
                         int(ev["rx"]), int(ev["ry"]), nav))
    return rows


def write_inputs_csv(path: str, rows: Sequence[Tuple[int, int, int, int, int, int, int]]) -> None:
    with open(path, "w", newline="") as f:
        w = csv.writer(f)
        w.writerow(INPUTS_HEADER)
        for fr, b, lx, ly, rx, ry, nav in rows:
            w.writerow([fr, f"0x{b:04x}", lx, ly, rx, ry, nav])


def write_marks_csv(path: str, marks: Sequence[Dict[str, Any]]) -> None:
    with open(path, "w", newline="") as f:
        w = csv.writer(f)
        w.writerow(MARKS_HEADER)
        for m in marks:
            w.writerow([m["frame"], m["type"], m.get("number", ""), m.get("host_ns", ""), m.get("wall", ""),
                        m.get("nav_frame", m["frame"])])


def number_marks(marks: Sequence[Dict[str, Any]]) -> List[Dict[str, Any]]:
    """Add `number` (1-based, per type) to every mark that is not the finish."""
    counts: Dict[str, int] = {}
    out = []
    for m in marks:
        m = dict(m)
        counts[m["type"]] = counts.get(m["type"], 0) + 1
        m["number"] = counts[m["type"]]
        out.append(m)
    return out


def build_timeline(events: Sequence[Dict[str, Any]], marks: Sequence[Dict[str, Any]], handoff_frame: int,
                   end_frame: Optional[int] = None) -> List[Tuple[int, str]]:
    """The segment as (relative frame, source line) pairs in replay order.

    `events` are pad and touch events; `marks` are numbered marks (jitter, checkpoint). Relative frame 0 is
    the handoff boundary. Each frame with something to do is visited once, in the order pad, touch,
    checkpoint, mark, dump; the gaps become `Gate.wait_until(<frames since the segment started>)`.
    """
    H = handoff_frame
    at: Dict[int, List[Tuple[int, str]]] = {}

    def add(rel: int, prio: int, line: str) -> None:
        rel = max(0, rel)
        at.setdefault(rel, []).append((prio, line))

    for ev in events:
        kind = ev.get("event")
        if kind == "pad":
            b, lx, ly, rx, ry = int(ev["buttons"]), int(ev["lx"]), int(ev["ly"]), int(ev["rx"]), int(ev["ry"])
            add(int(ev["frame"]) - H + PAD_FRAME_OFFSET, 0, f"Pad.set(0x{b:04x}, {lx}, {ly}, {rx}, {ry}),")
        elif kind == "recorded_input":
            t = ev.get("type")
            x, y = float(ev.get("x", 0.0)), float(ev.get("y", 0.0))
            f = int(ev.get("frame", H)) - H
            if t == "touch_move":
                add(f, 1, f"Touch.move({x:.0f}, {y:.0f}),")
            elif t == "touch":
                add(f, 1, f"Touch.{'down' if ev.get('down') else 'up'}({x:.0f}, {y:.0f}),")
    dump_owner: Dict[int, Tuple[int, int]] = {}
    for m in marks:
        mark_frame = int(m.get("nav_frame", m["frame"]))     # replay steps in the harness frame base
        rel = mark_frame - H
        n = int(m["number"])
        if m["type"] == "jitter":
            add(rel, 3, f"Mark.jitter({n}, {int(m['frame'])}),")
            for off in range(-MARK_BEFORE, MARK_AFTER + 1):
                f = rel + off
                if f < 0:
                    continue
                prev = dump_owner.get(f)
                if prev is None or abs(off) < abs(prev[1]):
                    dump_owner[f] = (n, off)
        elif m["type"] == "checkpoint":
            add(rel, 2, f"Capture.dump_and_halt('checkpoint{n}_f{int(m['frame'])}'),")
    for f, (n, off) in dump_owner.items():
        tag = f"m{-off}" if off < 0 else f"p{off}"
        add(f, 4, f"Capture.dump('jitter{n}_{tag}'),")

    lines: List[Tuple[int, str]] = []
    cur = 0
    for f in sorted(at):
        if f > cur:
            lines.append((f, f"Gate.wait_until({f}),"))
            cur = f
        for _, line in sorted(at[f], key=lambda t: t[0]):
            lines.append((f, line))
    if end_frame is not None and end_frame - H > cur:
        lines.append((end_frame - H, f"Gate.wait_until({end_frame - H}),"))
    return lines


def segment_source(name: str, timeline: Sequence[Tuple[int, str]], header: str = "") -> str:
    out = [f'"""Recorded segment: {name}\n{header}"""\n' if header else f'"""Recorded segment: {name}"""\n',
           "from nav_dsl import Segment, Gate, Key, Touch, Capture, Pad, Mark\n\n",
           f'{name} = Segment("{name}", [\n']
    out.append("    Gate.origin(),\n")
    for _, line in timeline:
        out.append("    " + line + "\n")
    out.append("])\n")
    return "".join(out)
