# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

"""Recorded segment: menu_select_ad_hoc"""
from nav_dsl import Segment, Gate, Key, Touch, Capture

menu_select_ad_hoc = Segment("menu_select_ad_hoc", [
    Gate.wait_frames(163),
    Touch.down(421, 411),
    Gate.wait_frames(4),
    Touch.up(421, 411),
    Gate.wait_frames(98),
    Touch.down(491, 420),
    Gate.wait_frames(4),
    Touch.up(486, 420),
    Gate.wait_frames(276),
    Touch.down(881, 481),
    Gate.wait_frames(6),
    Touch.up(881, 481),
    Gate.wait_frames(649),
])
