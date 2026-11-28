# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

"""Recorded segment: menu_open_profile_ship_preview"""
from nav_dsl import Segment, Gate, Key, Touch, Capture

menu_open_profile_ship_preview = Segment("menu_open_profile_ship_preview", [
    Gate.wait_frames(148),
    Touch.down(510, 261),
    Gate.wait_frames(4),
    Touch.up(510, 261),
    Gate.wait_frames(90),
    Touch.down(280, 171),
    Gate.wait_frames(4),
    Touch.up(280, 171),
    Gate.wait_frames(134),
    Touch.down(895, 38),
    Gate.wait_frames(6),
    Touch.up(895, 38),
    Gate.wait_frames(308),
])
