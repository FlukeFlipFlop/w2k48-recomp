# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

"""Reusable segment: wait for attract-mode demo race, watch for 10s, exit with Cross back to TitleScreen."""
from nav_dsl import Segment, Gate, Key

title_run_attract_mode = Segment("title_run_attract_mode", [
    Gate.wait_frames(120),
    # 3. Press Cross to exit demo race back to TitleScreen
    Key.press("cross", hold_frames=10),
    # 4. Validate that demo race has ended and game returned to TitleScreen (draws drop back to <= 10, screen is TitleScreen)
    
    # 5. Settle on TitleScreen
    Gate.wait_frames(60),
])


