# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

"""Segment: boot to the TitleScreen WITHOUT skipping the intro movie (the intro-length repro of the long run).

`boot_to_title` pulses Cross through the legal/movie screens, which ends the movie after a few frames. The
user's note "the intro running a long time corrupts the race" needs the whole movie to play: this segment
only waits (no input) until the TitleScreen is reached. Run it with `--no-skip-video` so the runtime does not
skip the movie either (the private long-run script's --intro does).
"""
from nav_dsl import Segment, Gate

boot_to_title_natural = Segment("boot_to_title_natural", [
    Gate.wait_for(
        fios_opened="GlobalAudioConfig.xml",
        pad_polling=True,
        timeout_frames=1800,
        description="Gate.wait_for(GlobalAudioConfig.xml, pad_polling=True)",
    ),
    Gate.wait_for(
        fios_opened="canvasTexture.gxt",
        timeout_frames=1200,
        description="Gate.wait_for(canvasTexture.gxt)",
    ),
    Gate.wait_for(
        screen="TitleScreen",
        timeout_frames=20000,
        description="Gate.wait_for(screen='TitleScreen') with no input: the intro movie plays to its end",
    ),
])
