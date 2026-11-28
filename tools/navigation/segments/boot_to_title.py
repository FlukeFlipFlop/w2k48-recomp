# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

"""Reusable segment: from boot to TitleScreen ready for input."""
from nav_dsl import Segment, Gate, Key

boot_to_title = Segment("boot_to_title", [
    # 1. Wait for audio initialization and controller polling to become active
    Gate.wait_for(
        fios_opened="GlobalAudioConfig.xml",
        pad_polling=True,
        timeout_frames=1800,
        description="Gate.wait_for(GlobalAudioConfig.xml, pad_polling=True)",
    ),
    # 2. Wait for the UI canvas texture to load
    Gate.wait_for(
        fios_opened="canvasTexture.gxt",
        timeout_frames=1200,
        description="Gate.wait_for(canvasTexture.gxt)",
    ),
    # 3. Pulse Cross through boot legal/movie screens until TitleScreen is active
    Gate.repeat_until(
        action=Key.press("cross", hold_frames=10, release_frames=10),
        condition=Gate.cond(screen="TitleScreen"),
        timeout_frames=2400,
        description="Gate.repeat_until(Key.press('cross'), screen='TitleScreen')",
    ),
    # 4. Confirm TitleScreen is active and ready for input
    Gate.wait_for(
        screen="TitleScreen",
        timeout_frames=60,
        description="Gate.wait_for(screen='TitleScreen')",
    ),
])


