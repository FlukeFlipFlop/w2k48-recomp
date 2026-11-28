# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

"""Segment: race visible -> wait out the countdown -> dumps at rest, with L (0x100), with R (0x200) (task-88).
Env: NAV_AIRBRAKE_WAIT (frames before the first dump), NAV_AIRBRAKE_STEP (frames between dumps)."""
import os
from nav_dsl import Segment, Gate, Capture, Key

_WAIT = int(os.environ.get("NAV_AIRBRAKE_WAIT", "1200"))
_NOINPUT = os.environ.get("NAV_AIRBRAKE_NOINPUT", "0") == "1"
_STEP = int(os.environ.get("NAV_AIRBRAKE_STEP", "12"))

def _series(tag, n):
    out = []
    for i in range(n):
        out.append(Capture.dump(f"{tag}{i}", frames=1))
        out.append(Gate.wait_frames(_STEP))
    return out

_CROSS = os.environ.get("NAV_AIRBRAKE_CROSS", "0") == "1"
_MOVING = os.environ.get("NAV_AIRBRAKE_MOVING", "0") == "1"
def _probe(tag, bit):
    return [Key.down(bit)] + _series(tag, 2) + [Key.up(bit), Gate.wait_frames(40)]
_body = (_series("a_rest", 1) + [Key.down(0x200), Gate.wait_frames(150)] + _series("m_R", 2)
         + _probe("n_L", 0x100) + _probe("o_Sq", 0x8000) + _probe("p_X", 0x4000) + _probe("q_Tri", 0x1000)
         + _probe("r_Ci", 0x2000) + [Key.up(0x200)]
         if _MOVING else
         _series("a_rest", 25) if _NOINPUT else
         _series("a_rest", 2) + [Key.down(0x4000)] + _series("b_X", 4) + [Key.up(0x4000)]
         + _series("c_rest", 4) + [Key.down(0x100)] + _series("d_L", 4) + [Key.up(0x100)]
         + _series("e_rest", 2) + [Key.down(0x200)] + _series("f_R", 4) + [Key.up(0x200)]
         if _CROSS else
         _series("a_rest", 5) + [Key.down(0x100)] + _series("b_L", 5) + [Key.up(0x100)]
         + _series("c_rest", 5) + [Key.down(0x200)] + _series("d_R", 5) + [Key.up(0x200)]
         + _series("e_rest", 5))

race_airbrake_test = Segment("race_airbrake_test", [
    Gate.wait_for(scene_3d=True, timeout_frames=600, description="Wait for the 3D scene"),
    Gate.wait_frames(_WAIT),
] + _body + [Capture.dump("end")])
