# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

"""Segment: menu_hd_start_zone_event (user recording) up to the Zone event launch, then wait for the race
(draws/frame > 500, 3D scene) and dump a ~2 s burst of consecutive frames, then halt.
The user's segment is unchanged; its last 702-frame wait is replaced by a telemetry gate (task-81)."""
import os
from nav_dsl import Segment, Gate, Touch, Capture

_BURST = int(os.environ.get("NAV_BURST_FRAMES", "130"))

# NAV_GATED=1 (for --deterministic / W2048_REALTIME_VBLANK=0, where the menus take more frames than in the
# realtime recording): the first two taps wait for the screen change instead of a frame count, and the
# later waits are multiplied by NAV_WAIT_SCALE.
_GATED = os.environ.get("NAV_GATED", "0") == "1"
_S = float(os.environ.get("NAV_WAIT_SCALE", "1"))
def _w(n): return Gate.wait_frames(int(n * _S))

menu_hd_zone_event_race_start = Segment("menu_hd_zone_event_race_start", [
    Gate.wait_frames(int(os.environ.get("NAV_FIRST_WAIT", "47"))),
    Touch.down(474, 265),
    Gate.wait_frames(5),
    Touch.up(474, 265),
] + ([Gate.wait_for(screen="GameModeChoice", timeout_frames=1800)] if _GATED else []) + [
    Gate.wait_frames(79),
    Touch.down(496, 186),
    Gate.wait_frames(5),
    Touch.up(496, 186),
] + ([Gate.wait_for(screen="newFEShell", timeout_frames=1800)] if _GATED else []) + [
    _w(201),
    Touch.down(145, 68),
    Gate.wait_frames(3),
    Touch.up(145, 68),
    _w(378),
    Touch.down(886, 500),
    Gate.wait_frames(5),
    Touch.up(886, 500),
    _w(123),
    Touch.down(884, 485),
    Gate.wait_frames(5),
    Touch.up(884, 485),
    # The race appears ~370 frames after the last tap (probe: score 91 at +436, loading fade around +365..+400).
    # A Zone race draws ~300 per frame, not > 500 (the menu backdrop draws 550), so the gate is a frame count.
    _w(int(os.environ.get("NAV_PRE_WAIT", "365"))),
    Gate.wait_for(scene_3d=True, timeout_frames=600, description="Wait for the 3D scene"),
    Capture.dump("zone_start", frames=_BURST),
    Capture.dump_and_halt("zone_start_end"),
])
