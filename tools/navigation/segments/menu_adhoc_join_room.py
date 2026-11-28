# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

"""Segment: ad-hoc lobby (GAME LIST) -> wait for a room to be listed -> select first row -> JOIN GAME (task-68).
Coordinates 960x544 from a dump frame (frame 2365 of the hold run; rows at x 100-470, y 140-320;
JOIN GAME button 569-691 x 327-423)."""
from nav_dsl import Segment, Gate, Key, Touch, Capture

menu_adhoc_join_room = Segment("menu_adhoc_join_room", [
    Gate.wait_frames(500),
    Capture.dump("join_list_500"),
    Gate.wait_frames(300),
    Capture.dump("join_list_800"),
    Touch.down(630, 375),
    Gate.wait_frames(6),
    Touch.up(630, 375),
    Gate.wait_frames(90),
    Capture.dump("join_after_join_tap"),
    Key.press("cross"),
    Gate.wait_frames(90),
    Capture.dump("join_after_cross"),
    Key.press("down"),
    Gate.wait_frames(20),
    Key.press("cross"),
    Gate.wait_frames(120),
    Capture.dump("join_after_down_cross"),
])
