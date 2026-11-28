# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

"""Recorded segment: menu_fury_first_event_start"""
from nav_dsl import Segment, Gate, Key, Touch, Capture

menu_fury_first_event_start = Segment("menu_fury_first_event_start", [
    Gate.wait_frames(348),
    Touch.down(590, 350),
    Gate.wait_frames(8),
    Touch.up(590, 350),
    Gate.wait_frames(87),
    Touch.down(894, 487),
    Gate.wait_frames(8),
    Touch.up(894, 487),
    Gate.wait_frames(293),
    Touch.down(896, 488),
    Gate.wait_frames(7),
    Touch.up(896, 488),
    Gate.wait_frames(153),
])
