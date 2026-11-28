# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

"""Segment: ad-hoc lobby (GAME LIST) -> CREATE GAME -> dumps while the game proceeds (task-68).
Coordinates are 960x544, read from a dump frame (frame 2365 of the hold run)."""
from nav_dsl import Segment, Gate, Touch, Capture

menu_adhoc_create_room = Segment("menu_adhoc_create_room", [
    Gate.wait_frames(500),
    Capture.dump("host_before_create"),
    Touch.down(787, 375),
    Gate.wait_frames(6),
    Touch.up(787, 375),
    Gate.wait_frames(60),
    Capture.dump("host_after_create_60"),
    Gate.wait_frames(240),
    Capture.dump("host_after_create_300"),
])
