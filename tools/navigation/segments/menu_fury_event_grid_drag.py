# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

"""Segment: on the Fury event grid, drag the map ~300 px left and ~120 px down over ~30 frames (Touch.move steps; the game's drag consumer ignores a delta with x == 0 or y == 0, so the path is diagonal)."""
from nav_dsl import Segment, Gate, Key, Touch, Capture

menu_fury_event_grid_drag = Segment("menu_fury_event_grid_drag", [
    Capture.dump("event_grid_before_drag"),
    Touch.down(700, 300),
    Gate.wait_frames(3),
    Touch.move(670, 312),
    Gate.wait_frames(3),
    Touch.move(640, 324),
    Gate.wait_frames(3),
    Touch.move(610, 336),
    Gate.wait_frames(3),
    Touch.move(580, 348),
    Gate.wait_frames(3),
    Touch.move(550, 360),
    Gate.wait_frames(3),
    Touch.move(520, 372),
    Gate.wait_frames(3),
    Touch.move(490, 384),
    Gate.wait_frames(3),
    Touch.move(460, 396),
    Gate.wait_frames(3),
    Touch.move(430, 408),
    Gate.wait_frames(3),
    Touch.move(400, 420),
    Gate.wait_frames(3),
    Touch.up(400, 420),
    Gate.wait_frames(20),
    Capture.dump("event_grid_after_drag"),
])
