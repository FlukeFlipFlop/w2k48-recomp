# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

"""Recipe: boot -> Ad-hoc lobby -> wait for a listed room -> select it -> JOIN GAME -> hold (task-68). NAV_HOLD_FRAMES as the host."""
import os
from nav_dsl import Recipe, Segment, Gate, Capture
from segments.boot_to_title import boot_to_title
from segments.menu_select_ad_hoc import menu_select_ad_hoc
from segments.menu_adhoc_join_room import menu_adhoc_join_room

join_hold = Segment("join_hold", [
    Gate.wait_frames(300), Capture.dump("join_hold_300"),
] + ([Gate.wait_frames(int(os.environ["NAV_HOLD_FRAMES"]))] if int(os.environ.get("NAV_HOLD_FRAMES", "0") or 0) > 0 else []))

recipe_adhoc_join = Recipe(
    "recipe_adhoc_join",
    [boot_to_title, menu_select_ad_hoc, menu_adhoc_join_room, join_hold],
    description="Boot -> Ad-hoc lobby -> join the first listed room",
)
