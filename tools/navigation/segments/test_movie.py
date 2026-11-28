# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

"""Compatibility shim for boot_to_title_testing_movie."""
from segments.boot_to_title_testing_movie import (
    boot_to_title_testing_movie,
    VerifyMovieFrame,
    WaitForMovieScreen,
    EnsureMovieNotSkipped,
    check_frame_stats,
)

test_movie = boot_to_title_testing_movie
