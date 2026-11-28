# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

"""Reusable segment: wait for attract-mode demo race, watch for 10s, exit with Cross back to TitleScreen."""
from nav_dsl import Segment, Gate, Key

title_run_attract_mode = Segment("title_run_attract_mode", [
    # 1. Wait on TitleScreen until the configured attract timeout expires and the demo race starts
    # With the harness default rand seed (42, nav.py), attract mode deterministically chooses track 'tower'
    Gate.wait_for(draws_min=14, scene_3d=True, track="tower", timeout_frames=3600, description="Gate.wait_for(attract_demo_started, track=tower, draws>=14)"),
    # 2. Watch the demo race for 10 seconds (300 frames @ 30 fps)
    Gate.wait_frames(300),
    # 3. Press Cross to exit demo race back to TitleScreen
    Key.press("cross", hold_frames=10),
    # 4. Validate that demo race has ended and game returned to TitleScreen (draws drop back to <= 10, screen is TitleScreen)
    Gate.wait_for(screen="TitleScreen", draws_max=10, timeout_frames=600, description="Gate.wait_for(returned_to_title, screen=TitleScreen)"),
    # 5. Settle on TitleScreen
    Gate.wait_frames(60),
])


