# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

"""Recorded segment: menu_first_event_selection.
Selects first event on campaign grid -> confirms details -> waits for race load -> launches 3D race.
"""
from nav_dsl import Segment, Gate, Touch

menu_first_event_start = Segment("menu_first_event_start", [
    # 1. Ensure on Event Selection grid
    Gate.wait_for(screen="newFEshell", timeout_frames=600, description="Gate.wait_for(newFEshell)"),
    Gate.wait_frames(60),
    # 2. Tap first event hex tile at center of screen
    Touch.tap(494, 277, hold_frames=8),
    # 3. Wait for event card zoom animation
    Gate.wait_frames(250),
    # 4. Confirm race details at bottom right (initiates race load)
    Touch.tap(900, 483, hold_frames=8),
    # 5. Wait for race loading to complete and screen to transition to InGame2048
    Gate.wait_for(screen="InGame2048", timeout_frames=2400, description="Gate.wait_for(InGame2048_loaded)"),
    # 6. Wait for event overview card animation
    Gate.wait_frames(200),
    # 7. Confirm event card
    Touch.tap(900, 483, hold_frames=8),
    # 8. Wait for race preview card animation
    Gate.wait_frames(100),
    # 9. Confirm race preview card to launch race
    Touch.tap(899, 483, hold_frames=8),
    # 10. Validate that 3D race is running and active
    Gate.wait_for(race_active=True, scene_3d=True, draws_min=14, timeout_frames=1200, description="Gate.wait_for(race_started)"),
])
