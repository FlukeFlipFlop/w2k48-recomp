# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

"""Recorded segment: menu_nav_event_selection.
Navigates: TitleScreen -> GameModeChoice -> Single Player Campaign -> SPTutorial -> newFEshell (event grid).
"""
from nav_dsl import Segment, Gate, Key, Touch

menu_nav_event_selection = Segment("menu_nav_event_selection", [
    Gate.wait_frames(60),
    # 1. Ensure TitleScreen is loaded and ready
    Gate.wait_for(screen="TitleScreen", timeout_frames=600, description="Gate.wait_for(TitleScreen)"),
    # 2. Press Cross to enter main menu
    # (repeat until accepted: the title ignores a Cross pressed too soon, observed in task-86 runs 3 and 5)
    Gate.repeat_until(
        action=Key.press("cross", hold_frames=8, release_frames=30),
        condition=Gate.cond(screen="GameModeChoice"),
        timeout_frames=600,
        description="Gate.repeat_until(Key.press('cross'), screen=GameModeChoice)",
    ),
    Gate.wait_frames(30),
    # 4. Tap "Single Player Campaign" button
    Touch.tap(271, 131, hold_frames=8),
    # 5. Wait for campaign intro/tutorial screen (on new save)
    Gate.wait_for(screen="SPTutorial", timeout_frames=600, description="Gate.wait_for(SPTutorial)"),
    # Wait for the button delay="3.0" in Definition.xml to expire
    Gate.wait_frames(200),
    # 6. Tap Confirm tick button until Event Selection shell loads
    Gate.repeat_until(
        action=Touch.tap(895, 498, hold_frames=8, release_frames=12),
        condition=Gate.cond(screen="newFEshell"),
        timeout_frames=1200,
        description="Gate.repeat_until(tap_confirm, screen=newFEshell)",
    ),
    # 7. Wait for the initial new-save camera scroll across the grid to settle at Event 1
    Gate.wait_frames(1500),
])
