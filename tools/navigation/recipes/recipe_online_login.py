# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

"""Recipe: recipe_online_menu then accept the EULA and hold through the login list (online-41). See the parameters below."""
import os
from nav_dsl import Recipe, Segment, Gate, Touch, Capture, Key
from segments.boot_to_title import boot_to_title
from recipes.recipe_online_menu import menu_select_online, menu_select_online_pad, online_hold


# online-41: accept the EULA (NetEulaScreen, Definition.xml: acceptEula x=750 y=434 w=122 h=96; centre 811,482), then wait through the
# login list (Online Pass, Medius Login, InitLocation, SyncFriends, Channel Login). All positions/timings are parameters:
# NAV_EULA_X/Y (accept centre), NAV_EULA_SCROLLS (finger drags up the text before accepting, default 12), NAV_EULA_WAIT (frames on the
# EULA before the first action, default 120), NAV_LOGIN_FRAMES (frames to hold after the accept, default 900), NAV_EULA_ACCEPT=0 to only look.
_ax = float(os.environ.get("NAV_EULA_X", "811"))
_ay = float(os.environ.get("NAV_EULA_Y", "482"))
_scrolls = int(os.environ.get("NAV_EULA_SCROLLS", "12"))
_eula_wait = int(os.environ.get("NAV_EULA_WAIT", "120"))
_login_frames = int(os.environ.get("NAV_LOGIN_FRAMES", "900"))

_eula_actions = [Gate.wait_frames(_eula_wait), Capture.dump("eula_0")]
for _i in range(_scrolls):
    # the game's drag consumer ignores a delta with x == 0 or y == 0 (menu_fury_event_grid_drag): diagonal path, 9 steps of 30 px up
    _eula_actions += [Touch.down(480, 390)]
    for _s in range(1, 10):
        _eula_actions += [Gate.wait_frames(3), Touch.move(480 - 5 * _s, 390 - 30 * _s)]
    _eula_actions += [Gate.wait_frames(3), Touch.up(435, 120), Gate.wait_frames(20)]
    if _i % 4 == 3 or _i == _scrolls - 1:
        _eula_actions += [Capture.dump(f"eula_scroll{_i + 1}")]
if os.environ.get("NAV_EULA_ACCEPT", "1") != "0":
    _eula_actions += [Touch.down(_ax, _ay), Gate.wait_frames(6), Touch.up(_ax, _ay), Gate.wait_frames(30), Capture.dump("eula_accepted")]
for _k in range(0, _login_frames, 300):
    _eula_actions += [Gate.wait_frames(min(300, _login_frames - _k)), Capture.dump(f"login_t{_k + 300}")]

online_eula_login = Segment("online_eula_login", _eula_actions)

recipe_online_login = Recipe(
    "recipe_online_login",
    [boot_to_title, menu_select_online_pad if os.environ.get("NAV_ONLINE_INPUT") == "pad" else menu_select_online, online_hold, online_eula_login],
    description="Boot -> online tile -> confirm -> EULA screen -> accept -> hold through the login list (online-41)",
)
