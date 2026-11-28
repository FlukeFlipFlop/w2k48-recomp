# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

"""Segment: ad-hoc host lobby (two players listed) -> tap START RACE -> dumps while the race loads and runs (task-70).
START RACE at about (485,480) on 960x544 (read from a dump frame, frame 4439 of the host hold run).
Env NAV_RACE_WAIT: frames to wait in the lobby before the tap (default 1500, B joins about then)."""
import os
from nav_dsl import Segment, Gate, Touch, Capture

_w = int(os.environ.get("NAV_RACE_WAIT", "1500") or 1500)

menu_adhoc_start_race = Segment("menu_adhoc_start_race", [
    Gate.wait_frames(_w),
    Capture.dump("host_lobby_before_start"),
    Touch.down(485, 480),
    Gate.wait_frames(6),
    Touch.up(485, 480),
    Gate.wait_frames(120),
    Capture.dump("host_after_start_120"),
    Gate.wait_frames(480),
    Capture.dump("host_after_start_600"),
])
