# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

"""Dump burst on the profile screen (task-90): 180 consecutive frames, ends with a plain dump."""
from nav_dsl import Segment, Capture

profile_ship_burst = Segment("profile_ship_burst", [
    Capture.dump("profile", frames=180),
    Capture.dump("profile_end"),
])
