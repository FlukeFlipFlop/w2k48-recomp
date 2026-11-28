# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

"""Recipe: boot -> Ad-hoc lobby -> CREATE GAME -> wait for the joiner -> START RACE -> dumps at load, +10 s, +30 s, +60 s (task-70)."""
import os
from nav_dsl import Recipe, Segment, Gate, Capture, Key
from segments.boot_to_title import boot_to_title
from segments.menu_select_ad_hoc import menu_select_ad_hoc
from segments.menu_adhoc_create_room import menu_adhoc_create_room
from segments.menu_adhoc_start_race import menu_adhoc_start_race

# NAV_RACE_DRIVE=1: hold Cross (accelerate) from +15 s so the ships move and the remote ship is seen; same dump schedule.
if os.environ.get("NAV_RACE_DRIVE"):
    race_hold = Segment("race_hold", [
        Gate.wait_frames(600), Capture.dump("host_race_p10s"),
        Gate.wait_frames(300), Key.hold(["cross", "r2"], 900), Capture.dump("host_race_p30s"),
        Key.hold(["cross", "r2"], 1800), Capture.dump("host_race_p60s"),
        Gate.wait_frames(600), Capture.dump("host_race_p70s"),
    ])
else:
    race_hold = Segment("race_hold", [
        Gate.wait_frames(600), Capture.dump("host_race_p10s"),
        Gate.wait_frames(1200), Capture.dump("host_race_p30s"),
        Gate.wait_frames(1800), Capture.dump("host_race_p60s"),
        Gate.wait_frames(600), Capture.dump("host_race_p70s"),
    ])

# NAV_RACE_LONG=1: two more dumps (+100 s, +130 s) to see the race end naturally.
if os.environ.get("NAV_RACE_LONG"):
    race_hold.actions += [Gate.wait_frames(1800), Capture.dump("host_race_p100s"), Gate.wait_frames(1800), Capture.dump("host_race_p130s")]

recipe_adhoc_host_race = Recipe(
    "recipe_adhoc_host_race",
    [boot_to_title, menu_select_ad_hoc, menu_adhoc_create_room, menu_adhoc_start_race, race_hold],
    description="Host: create room, START RACE, hold ~70 s with dumps",
)
