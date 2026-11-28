# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

"""Segment: race visible -> short wait -> burst of consecutive frame dumps -> halt (task-86 sky flicker)."""
import os
from nav_dsl import Segment, Gate, Capture

_BURST = int(os.environ.get("NAV_BURST_FRAMES", "130"))
_PRE = int(os.environ.get("NAV_PRE_BURST_WAIT", "60"))

race_start_burst = Segment("race_start_burst", [
    Gate.wait_for(scene_3d=True, timeout_frames=600, description="Wait for the 3D scene"),
    Gate.wait_frames(_PRE),
    Capture.dump("race_start", frames=_BURST),
    Capture.dump_and_halt("race_start_end"),
])
