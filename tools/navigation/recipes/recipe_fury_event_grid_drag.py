# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

"""Recipe: reach the Fury event-selection grid, then drag the tile map (task-79)."""
from nav_dsl import Recipe
from segments.boot_to_title import boot_to_title
from segments.menu_fury_campaign_selection import menu_fury_campaign_selection
from segments.menu_fury_event_grid_drag import menu_fury_event_grid_drag

recipe_fury_event_grid_drag = Recipe(
    "recipe_fury_event_grid_drag",
    [
        boot_to_title,
        menu_fury_campaign_selection,
        menu_fury_event_grid_drag,
    ],
    description="Fury event grid: capture, drag the tile map with Touch.move, capture",
)
