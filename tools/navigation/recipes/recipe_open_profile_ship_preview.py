# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

"""Recipe: boot -> open profile ship preview (recorded segment) -> 180-frame dump burst (task-90). Record with --attract-timeout 5."""
from nav_dsl import Recipe
from segments.boot_to_title import boot_to_title
from segments.menu_open_profile_ship_preview import menu_open_profile_ship_preview
from segments.profile_ship_burst import profile_ship_burst

recipe_open_profile_ship_preview = Recipe(
    "recipe_open_profile_ship_preview",
    [boot_to_title, menu_open_profile_ship_preview, profile_ship_burst],
    description="Profile screen ship preview, dump burst for blink analysis",
)
