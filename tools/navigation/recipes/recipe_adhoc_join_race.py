# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

"""Recipe: boot -> Ad-hoc lobby -> join the first listed room -> hold through the race start with dumps (task-70)."""
import os
from nav_dsl import Recipe, Segment, Gate, Capture, Key
from segments.boot_to_title import boot_to_title
from segments.menu_select_ad_hoc import menu_select_ad_hoc
from segments.menu_adhoc_join_room import menu_adhoc_join_room

# NAV_RACE_DRIVE=1: after join_race_c (race countdown) wait 1080 frames, then hold Cross for 1800 frames.
_drive = [Gate.wait_frames(1080), Key.hold(["cross", "r2"], 1800), Capture.dump("join_race_d"), Gate.wait_frames(1800), Capture.dump("join_race_e"),
          Gate.wait_frames(600), Capture.dump("join_race_f")]
_idle = [Gate.wait_frames(1200), Capture.dump("join_race_d"), Gate.wait_frames(1800), Capture.dump("join_race_e"),
         Gate.wait_frames(600), Capture.dump("join_race_f")]
join_race_hold = Segment("join_race_hold", [
    Gate.wait_frames(600), Capture.dump("join_race_a"),
    Gate.wait_frames(600), Capture.dump("join_race_b"),
    Gate.wait_frames(600), Capture.dump("join_race_c"),
] + (_drive if os.environ.get("NAV_RACE_DRIVE") else _idle))

if os.environ.get("NAV_RACE_LONG"):
    join_race_hold.actions += [Gate.wait_frames(1800), Capture.dump("join_race_g"), Gate.wait_frames(1800), Capture.dump("join_race_h")]

recipe_adhoc_join_race = Recipe(
    "recipe_adhoc_join_race",
    [boot_to_title, menu_select_ad_hoc, menu_adhoc_join_room, join_race_hold],
    description="Joiner: join room, hold with periodic dumps through the race",
)
