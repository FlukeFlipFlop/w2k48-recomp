# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

"""Recorded segment: race_abandon.
Opens in-race pause menu -> selects Abandon Race -> confirms abandon -> returns to event grid (newFEshell).
"""
from nav_dsl import Segment, Gate, Key, Touch

race_abandon = Segment("race_abandon", [
    # 1. Ensure 3D race is active
    Gate.wait_for(screen="InGame2048", race_active=True, timeout_frames=600, description="Gate.wait_for(in_race)"),
    Gate.wait_frames(100),
    # 2. Press Start to open Pause Menu
    Key.press("start", hold_frames=8),
    # 3. Wait for Pause Menu to appear
    Gate.wait_for(screen="PauseMenuRace", timeout_frames=600, description="Gate.wait_for(PauseMenuRace)"),
    Gate.wait_frames(100),
    # 4. Tap "Abandon Race" button
    Touch.tap(632, 488, hold_frames=8),
    # 5. Wait for Abandon confirmation dialog
    Gate.wait_for(screen="PauseQuitConfirm", timeout_frames=600, description="Gate.wait_for(PauseQuitConfirm)"),
    Gate.wait_frames(60),
    # 6. Tap Confirm button (Yes)
    Touch.tap(426, 320, hold_frames=8),
    # 7. Validate that race unloaded and returned to Event Selection grid
    Gate.wait_for(screen="newFEshell", race_active=False, timeout_frames=1800, description="Gate.wait_for(returned_to_grid, screen=newFEshell)"),
    Gate.wait_frames(60),
])
