# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

"""Recorded segment: menu_hd_fury_campaign_selection"""
from nav_dsl import Segment, Gate, Key, Touch, Capture

menu_fury_campaign_selection = Segment("menu_fury_campaign_selection", [
    Gate.wait_frames(79),
    Touch.down(451, 339),
    Gate.wait_frames(5),
    Touch.up(451, 339),
    Gate.wait_frames(139),
    Touch.down(676, 179),
    Gate.wait_frames(5),
    Touch.up(676, 179),
    Gate.wait_frames(163),
    # Key scancode 68 (down)
    Gate.wait_frames(6),
    # Key scancode 68 (up)
    Gate.wait_frames(354),
])
