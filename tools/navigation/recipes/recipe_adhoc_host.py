# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

"""Recipe: boot -> Ad-hoc lobby -> CREATE GAME -> long hold with dumps (task-68). NAV_HOLD_FRAMES as recipe_adhoc_menu."""
import os
from nav_dsl import Recipe, Segment, Gate, Capture
from segments.boot_to_title import boot_to_title
from segments.menu_select_ad_hoc import menu_select_ad_hoc
from segments.menu_adhoc_create_room import menu_adhoc_create_room

host_hold = Segment("host_hold", [
    Gate.wait_frames(300), Capture.dump("host_hold_300"),
    Gate.wait_frames(300), Capture.dump("host_hold_600"),
] + ([Gate.wait_frames(int(os.environ["NAV_HOLD_FRAMES"])), Capture.dump("host_hold_end")] if int(os.environ.get("NAV_HOLD_FRAMES", "0") or 0) > 0 else []))

recipe_adhoc_host = Recipe(
    "recipe_adhoc_host",
    [boot_to_title, menu_select_ad_hoc, menu_adhoc_create_room, host_hold],
    description="Boot -> Ad-hoc lobby -> CREATE GAME -> hold with dumps",
)
