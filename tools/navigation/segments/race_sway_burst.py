# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

"""Segment: race visible -> burst of consecutive frame dumps, no input, plain dump at the end (task-89 ship jiggle)."""
import os
from nav_dsl import Segment, Gate, Capture

_BURST = int(os.environ.get("NAV_BURST_FRAMES", "1200"))
_PRE = int(os.environ.get("NAV_PRE_BURST_WAIT", "0"))

race_sway_burst = Segment("race_sway_burst", [
    Gate.wait_for(scene_3d=True, timeout_frames=600, description="Wait for the 3D scene"),
    Gate.wait_frames(_PRE),
    Capture.dump("race_sway", frames=_BURST),
    Capture.dump("race_sway_end"),
])
