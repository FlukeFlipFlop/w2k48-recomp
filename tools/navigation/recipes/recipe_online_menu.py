# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

"""Recipe: boot to title -> GameModeChoice -> online tile -> confirm -> hold with dumps (online-29 census).
Tile centre from NAV_ONLINE_TILE=multiplayer (default, 295,387) or crossplay (677,387). NAV_HOLD_FRAMES as recipe_adhoc_menu."""
import os
from nav_dsl import Recipe, Segment, Gate, Touch, Capture, Key
from segments.boot_to_title import boot_to_title

_TILES = {"multiplayer": (295, 387), "crossplay": (677, 387)}
_tx, _ty = _TILES[os.environ.get("NAV_ONLINE_TILE", "multiplayer")]

menu_select_online = Segment("menu_select_online", [
    Capture.dump("pre_home_0"),
    Gate.wait_frames(40),
    Capture.dump("pre_home_40"),
    Gate.wait_frames(40),
    Capture.dump("pre_home_80"),
    Gate.wait_frames(40),
    Capture.dump("pre_home_120"),
    Gate.wait_frames(43),
    Touch.down(421, 411),            # same Home -> mode entry as menu_select_ad_hoc
    Gate.wait_frames(4),
    Touch.up(421, 411),
    Gate.wait_frames(20),
    Capture.dump("online_mode_t20"),    # online-30: the game's one-time "Online Pass" prompt may show while the grid builds
    Gate.wait_frames(25),
    Capture.dump("online_mode_t45"),
    Gate.wait_frames(53),
    Capture.dump("online_mode_screen"),
    Touch.down(_tx, _ty),
    Gate.wait_frames(4),
    Touch.up(_tx, _ty),
    Gate.wait_frames(150),
    Capture.dump("online_tile_info"),
    Gate.wait_frames(150),            # the tick has delay=3.0 s in Definition.xml
    Capture.dump("online_tile_selected"),
    Touch.down(881, 481),            # confirm tick
    Gate.wait_frames(6),
    Touch.up(881, 481),
    Gate.wait_frames(240),           # Online Campaign map (node 01, "TOUCH TO START")
    Capture.dump("online_campaign_map"),
    Touch.down(795, 360),            # first objective node: starts the multiplayer (Medius) flow
    Gate.wait_frames(4),
    Touch.up(795, 360),
    Gate.wait_frames(60),
])

# NAV_ONLINE_INPUT=pad (online-30): select the tile with the d-pad and Cross instead of a tap, to see the game's own
# "Online Pass" prompt when the pass is missing (a tap on a greyed tile does nothing visible).
menu_select_online_pad = Segment("menu_select_online_pad", [
    Gate.wait_frames(163),
    Touch.down(421, 411),
    Gate.wait_frames(4),
    Touch.up(421, 411),
    Gate.wait_frames(98),
    Capture.dump("online_mode_screen"),
    Key.press("down"),
    Gate.wait_frames(30),
    Capture.dump("online_pad_cursor"),
    Key.press("cross"),
    Gate.wait_frames(60),
    Capture.dump("online_pad_cross_1"),
    Gate.wait_frames(120),
    Capture.dump("online_pad_cross_2"),
])

online_hold = Segment("online_hold", [
    Capture.dump("online_hold_start"),
    Gate.wait_frames(300),
    Capture.dump("online_hold_mid"),
    Gate.wait_frames(300),
    Capture.dump("online_hold_end"),
] + ([Gate.wait_frames(int(os.environ["NAV_HOLD_FRAMES"]))] if int(os.environ.get("NAV_HOLD_FRAMES", "0") or 0) > 0 else []))

recipe_online_menu = Recipe(
    "recipe_online_menu",
    [boot_to_title, menu_select_online_pad if os.environ.get("NAV_ONLINE_INPUT") == "pad" else menu_select_online, online_hold],
    description="Boot -> GameModeChoice -> online tile -> confirm -> hold (census)",
)
