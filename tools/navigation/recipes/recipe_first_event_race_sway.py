# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

"""Recipe: boot -> base-game event 1 -> long burst of frame dumps with no input (task-89). New save needed (see recipe_first_event_race_start)."""
from nav_dsl import Recipe
from segments.boot_to_title import boot_to_title
from segments.menu_nav_event_selection import menu_nav_event_selection
from segments.menu_first_event_start import menu_first_event_start
from segments.race_sway_burst import race_sway_burst

recipe_first_event_race_sway = Recipe(
    "recipe_first_event_race_sway",
    [boot_to_title, menu_nav_event_selection, menu_first_event_start, race_sway_burst],
    description="Base game event 1: long dump burst for ship sway analysis",
    savedata_default="fresh",
)
