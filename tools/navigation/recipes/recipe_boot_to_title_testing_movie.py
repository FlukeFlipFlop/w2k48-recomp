# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

"""Recipe: boot to title screen while validating intro movie video and audio playback."""
from nav_dsl import Recipe
from segments.boot_to_title_testing_movie import boot_to_title_testing_movie

recipe_boot_to_title_testing_movie = Recipe(
    "recipe_boot_to_title_testing_movie",
    [
        boot_to_title_testing_movie,
    ],
    description="Boot to title screen while validating intro movie video and audio playback",
)

# Alias supporting typo variation

