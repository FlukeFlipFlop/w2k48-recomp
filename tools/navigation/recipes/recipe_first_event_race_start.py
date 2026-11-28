# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

"""Recipe: boot -> base-game campaign event 1 -> race visible -> burst of frame dumps (task-86).
Needs a NEW save (SPTutorial gate): run with `--savedata-mode isolated` and pass an empty dir as
`--savedata <emptydir>` (later --savedata wins over the harness's temp copy of build/game/savedata)."""
from nav_dsl import Recipe
from segments.boot_to_title import boot_to_title
from segments.menu_nav_event_selection import menu_nav_event_selection
from segments.menu_first_event_start import menu_first_event_start
from segments.race_start_burst import race_start_burst

recipe_first_event_race_start = Recipe(
    "recipe_first_event_race_start",
    [boot_to_title, menu_nav_event_selection, menu_first_event_start, race_start_burst],
    description="Base game event 1 start: burst of dumps from the first visible race frames",
    savedata_default="fresh",
)
