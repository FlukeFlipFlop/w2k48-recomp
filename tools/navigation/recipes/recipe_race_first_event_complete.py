# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

"""Recipe: Full lifecycle run with a new save:
1. Boot to title screen
2. Run attract mode demo race for 10s and cancel back to title
3. Navigate menus to event selection grid
4. Select first event (track tower) and launch race
5. Abandon race via pause menu and confirm exit
"""
from nav_dsl import Recipe
from segments.boot_to_title import boot_to_title
#from segments.title_enter_menu import title_enter_menu
from segments.menu_nav_event_selection import menu_nav_event_selection
from segments.menu_first_event_start import menu_first_event_start
from segments.race_first_event import race_first_event

recipe_race_first_event_complete = Recipe(
    "recipe_race_first_event_complete",
    [
        boot_to_title,
        #title_enter_menu,
        menu_nav_event_selection,
        menu_first_event_start,
        race_first_event,
    ],
    description="Full lifecycle: boot -> attract demo -> menu -> event 1 race -> abandon race (new save)",
    savedata_default="fresh",
)

