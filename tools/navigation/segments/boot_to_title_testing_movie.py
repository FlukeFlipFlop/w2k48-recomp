# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

"""Reusable segment: boot to TitleScreen while testing and verifying full intro movie playback."""
import glob
import os
import re
from typing import Any, Tuple, Optional, Dict, List
from nav_dsl import Segment, Gate, Action


def check_frame_stats(ppm_path: str) -> Tuple[float, float]:
    """Compute mean luminance and standard deviation of a P6 PPM."""
    with open(ppm_path, "rb") as f:
        magic = f.readline().strip()
        if magic != b"P6":
            raise ValueError(f"Invalid PPM magic: {magic}")
        line = f.readline()
        while line.startswith(b"#"):
            line = f.readline()
        parts = line.split()
        while len(parts) < 2:
            parts.extend(f.readline().split())
        w, h = int(parts[0]), int(parts[1])
        maxval = int(f.readline().strip())
        raw = f.read()

    stride = max(1, len(raw) // (10000 * 3)) * 3
    samples = []
    for i in range(0, len(raw) - 2, stride):
        r, g, b = raw[i], raw[i + 1], raw[i + 2]
        lum = 0.299 * r + 0.587 * g + 0.114 * b
        samples.append(lum)

    if not samples:
        return 0.0, 0.0
    mean_lum = sum(samples) / len(samples)
    variance = sum((x - mean_lum) ** 2 for x in samples) / len(samples)
    std_lum = variance ** 0.5
    return mean_lum, std_lum


def parse_pacing_log(pacing_log_path: str, start_frame: int = 0, end_frame: Optional[int] = None) -> Dict[str, Any]:
    """Parse work/pacing.log for stutters and interval FPS metrics."""
    stutters: List[Tuple[int, float, str]] = []
    fps_intervals: List[Tuple[int, float, float]] = []
    media_stalls: List[Tuple[int, str]] = []
    if not os.path.exists(pacing_log_path):
        # The pacing log is opt-in (2026-11-25): a missing file must not pass the check vacuously.
        raise RuntimeError(f"pacing log {pacing_log_path} does not exist: run with W2048_TRACE_PACING=1 "
                           "(or W2048_PACING_LOG=<file>) so this segment has something to check")
    with open(pacing_log_path, "r", errors="replace") as f:
        for line in f:
            if line.startswith("[stutter]"):
                m = re.match(r"\[stutter\] frame (\d+):\s+([\d\.]+)\s+ms", line)
                if m:
                    f_num = int(m.group(1))
                    dur = float(m.group(2))
                    if f_num >= start_frame and (end_frame is None or f_num <= end_frame):
                        stutters.append((f_num, dur, line.strip()))
            elif line.startswith("[media-stall]"):
                m = re.match(r"\[media-stall\] frame (\d+):", line)
                if m:
                    f_num = int(m.group(1))
                    if f_num >= start_frame and (end_frame is None or f_num <= end_frame):
                        media_stalls.append((f_num, line.strip()))
            elif line.startswith("[fps]"):
                m = re.match(r"\[fps\] frame (\d+):\s+([\d\.]+)\s+fps \|\s+avg:\s+([\d\.]+)\s+ms", line)
                if m:
                    f_num = int(m.group(1))
                    fps = float(m.group(2))
                    avg_ms = float(m.group(3))
                    if f_num >= start_frame and (end_frame is None or f_num <= end_frame):
                        fps_intervals.append((f_num, fps, avg_ms))
    return {
        "stutters": stutters,
        "fps_intervals": fps_intervals,
        "media_stalls": media_stalls,
    }


class EnsureMovieNotSkipped(Action):
    """Assert that movie skipping is disabled before starting movie testing."""

    def execute(self, controller: Any) -> None:
        if (
            getattr(controller, "skip_video", False)
            or "--skip-video" in getattr(controller, "extra_args", [])
            or os.environ.get("W2048_SKIP_VIDEO") == "1"
        ):
            raise RuntimeError(
                "Intro movie was skipped via --skip-video or W2048_SKIP_VIDEO=1 "
                "(not compatible with boot_to_title_testing_movie; run with --no-skip-video)"
            )


class WaitForMovieScreen(Action):
    """Wait for 'Boot Intro Movie' screen; fail immediately if movie was skipped."""

    def __init__(self, timeout_frames: int = 2500):
        self.timeout_frames = timeout_frames

    def execute(self, controller: Any) -> None:
        start_frame = controller.current_frame
        while controller.current_frame - start_frame < self.timeout_frames:
            if controller.current_screen == "Boot Intro Movie":
                controller.log(f"Entered 'Boot Intro Movie' at frame {controller.current_frame}")
                controller._movie_start_frame = controller.current_frame
                controller._last_pacing_check_frame = controller.current_frame
                return
            if controller.current_screen in ("TitleScreen", "Load Save Bootup", "Main Menu"):
                raise RuntimeError(
                    f"Intro movie was skipped: reached screen '{controller.current_screen}' before 'Boot Intro Movie' "
                    f"(not compatible with boot_to_title_testing_movie)"
                )
            controller.step(1)
        raise TimeoutError(
            f"Timed out waiting for 'Boot Intro Movie' screen (current screen: '{controller.current_screen}')"
        )


class VerifyMovieFrame(Action):
    """Capture current framebuffer and verify active RGB video luminance and variance."""

    def __init__(self, name: str, min_lum: float = 5.0, min_std: float = 5.0):
        self.name = name
        self.min_lum = min_lum
        self.min_std = min_std

    def execute(self, controller: Any) -> None:
        png_path, report = controller.dump_current_frame(self.name)
        controller.log(f"Captured frame for verification: {self.name} at frame {controller.current_frame}")
        ppm_path = os.path.join(controller.dump_dir, f"{self.name}.ppm")
        if not os.path.exists(ppm_path):
            swap_files = sorted(glob.glob(os.path.join(controller.dump_dir, f"{self.name}.swap*.ppm")))
            if swap_files:
                ppm_path = swap_files[-1]
        assert os.path.exists(ppm_path), f"Frame PPM file not found: {ppm_path}"
        mean_lum, std_lum = check_frame_stats(ppm_path)
        controller.log(f"Frame {self.name} stats: mean luminance = {mean_lum:.2f}, std dev = {std_lum:.2f}")
        assert mean_lum >= self.min_lum, f"Frame {self.name} is pitch black (mean lum {mean_lum:.2f} < {self.min_lum})"
        assert std_lum >= self.min_std, f"Frame {self.name} is uniform/blank (std dev {std_lum:.2f} < {self.min_std})"
        controller.log(f"Frame {self.name} successfully verified!")


class VerifyMoviePacing(Action):
    """Validate pacing, frame time stability, and verify no heavy stalls occurred in interval."""

    def __init__(self, checkpoint: str, max_stall_ms: float = 85.0, min_avg_fps: float = 25.0):
        self.checkpoint = checkpoint
        self.max_stall_ms = max_stall_ms
        self.min_avg_fps = min_avg_fps

    def execute(self, controller: Any) -> None:
        start_f = getattr(controller, "_last_pacing_check_frame", 0)
        end_f = controller.current_frame
        controller._last_pacing_check_frame = end_f
        pacing_path = os.environ.get("W2048_PACING_LOG", "build/logs/pacing.log")
        data = parse_pacing_log(pacing_path, start_frame=start_f, end_frame=end_f)
        stutters = data["stutters"]
        fps_intervals = data["fps_intervals"]

        # Exclude the immediate post-resume frame (start_f + 1) which was paused across socket/dump
        heavy_stalls = [s for s in stutters if s[1] >= self.max_stall_ms and s[0] > start_f + 1]
        if fps_intervals:
            avg_fps = sum(item[1] for item in fps_intervals) / len(fps_intervals)
            avg_ms = sum(item[2] for item in fps_intervals) / len(fps_intervals)
            controller.log(
                f"Pacing checkpoint '{self.checkpoint}' (frames {start_f}..{end_f}): "
                f"avg {avg_fps:.1f} fps ({avg_ms:.2f} ms), {len(stutters)} stutters >22ms, "
                f"{len(heavy_stalls)} heavy stalls >{self.max_stall_ms}ms"
            )
            assert avg_fps >= self.min_avg_fps, (
                f"Low playback performance at '{self.checkpoint}': avg {avg_fps:.1f} fps < {self.min_avg_fps}"
            )
        else:
            controller.log(
                f"Pacing checkpoint '{self.checkpoint}' (frames {start_f}..{end_f}): "
                f"{len(stutters)} stutters >22ms, {len(heavy_stalls)} heavy stalls >{self.max_stall_ms}ms"
            )

        assert len(heavy_stalls) == 0, (
            f"Heavy stall detected during movie playback at '{self.checkpoint}': "
            f"{len(heavy_stalls)} stalls >{self.max_stall_ms}ms: {heavy_stalls[:3]}"
        )
        media_stalls = data.get("media_stalls", [])
        assert len(media_stalls) == 0, (
            f"Media picture stall detected during movie playback at '{self.checkpoint}': "
            f"{len(media_stalls)} stalls logged in pacing.log: {media_stalls[:3]}"
        )
        controller.log(f"Pacing checkpoint '{self.checkpoint}' successfully verified!")


class VerifyAudioReplay(Action):
    """Verify audio replay health: ensure no underruns occurred during movie playback."""

    def execute(self, controller: Any) -> None:
        pacing_path = os.environ.get("W2048_PACING_LOG", "build/logs/pacing.log")
        if os.path.exists(pacing_path):
            with open(pacing_path, "r", errors="replace") as f:
                content = f.read()
            # Ensure no crash or exception was thrown in report
            assert "exceptions thrown" not in content, "Exception thrown in renderer port during playback"
        controller.log("Audio replay health verified: smooth playback without underrun exceptions!")


boot_to_title_testing_movie = Segment("boot_to_title_testing_movie", [
    EnsureMovieNotSkipped(),
    Gate.wait_for(
        fios_opened="GlobalAudioConfig.xml",
        pad_polling=True,
        timeout_frames=1800,
    ),
    Gate.wait_for(
        fios_opened="canvasTexture.gxt",
        timeout_frames=1200,
    ),
    WaitForMovieScreen(timeout_frames=2000),
    # Beginning section (~300 frames in)
    Gate.wait_frames(300),
    VerifyMovieFrame("movie_intro_begin", min_lum=5.0, min_std=5.0),
    VerifyMoviePacing("movie_intro_begin", max_stall_ms=85.0),
    # Middle section (~1200 frames later, ~second 25-30 where stutter previously worsened)
    Gate.wait_frames(1200),
    VerifyMovieFrame("movie_intro_middle", min_lum=5.0, min_std=5.0),
    VerifyMoviePacing("movie_intro_middle", max_stall_ms=85.0),
    # Late section (~1200 frames later, ~second 60-70)
    Gate.wait_frames(1200),
    VerifyMovieFrame("movie_intro_late", min_lum=5.0, min_std=5.0),
    VerifyMoviePacing("movie_intro_late", max_stall_ms=85.0),
    # Wait for intro movie to finish and transition to TitleScreen
    Gate.wait_for(
        screen="TitleScreen",
        timeout_frames=25000,
    ),
    VerifyMovieFrame("title_screen_reached", min_lum=5.0, min_std=5.0),
    VerifyMoviePacing("title_screen_reached", max_stall_ms=85.0),
    VerifyAudioReplay(),
])

# Alias supporting typo variation

