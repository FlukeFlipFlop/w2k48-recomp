# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

"""Recipe: boot -> Fury Zone event -> race visible -> burst of frame dumps (task-81 flicker)."""
from nav_dsl import Recipe
from segments.boot_to_title import boot_to_title
from segments.menu_hd_zone_event_race_start import menu_hd_zone_event_race_start

recipe_zone_event_start = Recipe(
    "recipe_zone_event_start",
    [boot_to_title, menu_hd_zone_event_race_start],
    description="Zone event start: burst of dumps from the first visible race frame",
)
