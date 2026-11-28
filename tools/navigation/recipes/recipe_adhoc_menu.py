# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

"""Recipe: boot to title, select Ad-hoc from the menu, then hold ~10 s on the loading stall (task-64)."""
import os
from nav_dsl import Recipe, Segment, Gate, Capture
from segments.boot_to_title import boot_to_title
from segments.menu_select_ad_hoc import menu_select_ad_hoc

adhoc_hold = Segment("adhoc_hold", [
    Capture.dump("adhoc_hold_start"),
    Gate.wait_frames(300),
    Capture.dump("adhoc_hold_mid"),
    Gate.wait_frames(300),
    Capture.dump("adhoc_hold_end"),
] + ([Gate.wait_frames(int(os.environ["NAV_HOLD_FRAMES"]))] if int(os.environ.get("NAV_HOLD_FRAMES", "0") or 0) > 0 else []))
# NAV_HOLD_FRAMES=N keeps the game running N more frames so W2048_LIVE_QUIT_TEST can end the run cleanly (census print).

recipe_adhoc_menu = Recipe(
    "recipe_adhoc_menu",
    [boot_to_title, menu_select_ad_hoc, adhoc_hold],
    description="Boot -> Ad-hoc menu -> hold 10 s on the loading stall",
)
