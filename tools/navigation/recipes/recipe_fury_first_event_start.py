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
from segments.menu_fury_campaign_selection import menu_fury_campaign_selection
from segments.menu_fury_first_event_start import menu_fury_first_event_start

recipe_fury_first_event_start = Recipe(
    "recipe_fury_first_event_start",
    [
        boot_to_title,
        menu_fury_campaign_selection,
        menu_fury_first_event_start,
    ],
    description="Full lifecycle: boot -> fury campaign selection -> start first event",
)

