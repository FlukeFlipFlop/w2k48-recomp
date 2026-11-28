# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

import os
from nav_dsl import Recipe, Segment, Gate
from segments.boot_to_title_natural import boot_to_title_natural

attract_continuous = Segment("attract_continuous_intro", [
    Gate.wait_for(draws_min=14, scene_3d=True, timeout_frames=3600, description="Wait for first attract demo race"),
    Gate.wait_frames(6000),
    Gate.wait_for(draws_min=14, scene_3d=True, timeout_frames=3600, description="Wait for second attract demo race"),
    Gate.wait_frames(6000),
] + ([Gate.wait_frames(int(os.environ["NAV_HOLD_FRAMES"]))] if int(os.environ.get("NAV_HOLD_FRAMES", "0") or 0) > 0 else []))
# NAV_HOLD_FRAMES=N keeps the recipe (and so the game) running N more frames; the private long-run script sets it to
# --frames so the game's own W2048_LIVE_QUIT_TEST ends the run instead of the recipe ending after two races.

recipe_attract_loop_intro = Recipe(
    "recipe_attract_loop_intro",
    [
        boot_to_title_natural,
        attract_continuous,
    ],
    description="Continuous attract mode across multiple races, after the whole intro movie has played (run with --no-skip-video)",
)
