# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

"""recipe_attract_cycle: cycle attract-race loads fast (ANOM-067 load-count experiment).

boot to title; then NAV_CYCLE_LOADS (default 16) times: wait for the attract race (draws>=14, 3D scene), run
NAV_CYCLE_RACE_FRAMES (default 300) frames, capture a dump NAV_CYCLE_SHOT_AT (default 200) frames in, press Cross
to leave attract back to the TitleScreen, settle 60 frames. The title's attract timeout (--attract-timeout 5)
then starts the next race. Each load is ~700 frames instead of ~7,400, so the 10th load comes after ~2-3 minutes.
"""
import os
from nav_dsl import Recipe, Segment, Gate, Key, Capture
from segments.boot_to_title import boot_to_title

_loads = int(os.environ.get("NAV_CYCLE_LOADS", "16"))
_race = int(os.environ.get("NAV_CYCLE_RACE_FRAMES", "300"))
_shot = int(os.environ.get("NAV_CYCLE_SHOT_AT", "200"))

_actions = []
for _i in range(1, _loads + 1):
    _actions += [
        Gate.wait_for(draws_min=14, scene_3d=True, timeout_frames=3600, description=f"cycle {_i}: wait for attract race"),
        Gate.wait_frames(_shot),
        Capture.dump(f"cycle{_i:02d}"),
        Gate.wait_frames(max(0, _race - _shot)),
        Key.press("cross", hold_frames=10),
        Gate.wait_for(screen="TitleScreen", draws_max=10, timeout_frames=600, description=f"cycle {_i}: back at TitleScreen"),
        Gate.wait_frames(60),
    ]

attract_cycle = Segment("attract_cycle", _actions)

recipe_attract_cycle = Recipe(
    "recipe_attract_cycle",
    [boot_to_title, attract_cycle],
    description="Cycle attract races fast: enter race, 300 frames, Cross to title, repeat (NAV_CYCLE_LOADS)",
)
