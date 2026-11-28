# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

"""Recorded segment: menu_hd_start_zone_event"""
from nav_dsl import Segment, Gate, Key, Touch, Capture

menu_hd_start_zone_event = Segment("menu_hd_start_zone_event", [
    Gate.wait_frames(47),
    Touch.down(474, 265),
    Gate.wait_frames(5),
    Touch.up(474, 265),
    Gate.wait_frames(79),
    Touch.down(496, 186),
    Gate.wait_frames(5),
    Touch.up(496, 186),
    Gate.wait_frames(201),
    Touch.down(145, 68),
    Gate.wait_frames(3),
    Touch.up(145, 68),
    Gate.wait_frames(378),
    Touch.down(886, 500),
    Gate.wait_frames(5),
    Touch.up(886, 500),
    Gate.wait_frames(123),
    Touch.down(884, 485),
    Gate.wait_frames(5),
    Touch.up(884, 485),
    Gate.wait_frames(702),
    Capture.dump_and_halt('checkpoint_f2302'),
    Gate.wait_frames(47),
])
