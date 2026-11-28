#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

"""Composable Navigation DSL for WipEout 2048 recomp and Vita3K.

Provides high-level, deterministic abstractions (Key, Touch, Gate, Capture,
Segment, Recipe) driven over UNIX domain control socket (W2048_NAV_SOCK).
See docs/notes/navigation_harness.md.
"""

from __future__ import annotations
import os
import struct
import time
import zlib
from typing import Any, Callable, Dict, List, Optional, Tuple, Union

# Vita control button bitmasks (from port_live.cpp / SceCtrl)
BUTTONS: Dict[str, int] = {
    "select": 0x00000001,
    "l3": 0x00000002,
    "r3": 0x00000004,
    "start": 0x00000008,
    "up": 0x00000010,
    "right": 0x00000020,
    "down": 0x00000040,
    "left": 0x00000080,
    "l2": 0x00000100,
    "r2": 0x00000200,
    "l1": 0x00000400,
    "r1": 0x00000800,
    "triangle": 0x00001000,
    "circle": 0x00002000,
    "cross": 0x00004000,
    "square": 0x00008000,
    "psbutton": 0x00010000,
}


def parse_buttons(btn: Union[str, int, List[Union[str, int]]]) -> int:
    """Resolve button names or list of names to a bitmask."""
    if isinstance(btn, int):
        return btn
    if isinstance(btn, str):
        b = btn.lower()
        if b in BUTTONS:
            return BUTTONS[b]
        raise ValueError(f"Unknown button name: {btn}. Valid: {list(BUTTONS.keys())}")
    mask = 0
    for item in btn:
        mask |= parse_buttons(item)
    return mask


def ppm_to_png(ppm_path: str, png_path: str) -> None:
    """Convert binary P6 PPM image to standard PNG using pure Python zlib and struct."""
    with open(ppm_path, "rb") as f:
        magic = f.readline().strip()
        if magic != b"P6":
            raise ValueError(f"Unsupported PPM magic: {magic}")
        line = f.readline()
        while line.startswith(b"#"):
            line = f.readline()
        parts = line.split()
        while len(parts) < 2:
            parts.extend(f.readline().split())
        w, h = int(parts[0]), int(parts[1])
        maxval = int(f.readline().strip())
        raw = f.read()

    stride = w * 3
    scanlines = b"".join(b"\x00" + raw[y * stride : (y + 1) * stride] for y in range(h))

    def make_chunk(tag: bytes, data: bytes) -> bytes:
        return (
            struct.pack(">I", len(data))
            + tag
            + data
            + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)
        )

    ihdr = struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)
    idat = zlib.compress(scanlines, 9)
    with open(png_path, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n")
        f.write(make_chunk(b"IHDR", ihdr))
        f.write(make_chunk(b"IDAT", idat))
        f.write(make_chunk(b"IEND", b""))


class Action:
    """Base class for any navigational action executed by the harness."""

    def execute(self, controller: Any) -> None:
        raise NotImplementedError


class Key(Action):
    """Programmatic gamepad / button input."""

    def __init__(
        self,
        buttons: int,
        hold_frames: int = 6,
        release_frames: int = 4,
        action_type: str = "press",
        description: str = "",
    ):
        self.buttons = buttons
        self.hold_frames = max(0, hold_frames)
        self.release_frames = max(0, release_frames)
        self.action_type = action_type
        self.description = description

    @classmethod
    def press(
        cls,
        btn: Union[str, int, List[Union[str, int]]],
        hold_frames: int = 6,
        release_frames: int = 4,
        interval_frames: Optional[int] = None,
    ) -> Key:
        mask = parse_buttons(btn)
        rel = release_frames
        if interval_frames is not None:
            rel = max(4, interval_frames - hold_frames)
        desc = f"Key.press({btn}, hold={hold_frames}, rel={rel})"
        return cls(mask, hold_frames=hold_frames, release_frames=rel, action_type="press", description=desc)

    @classmethod
    def hold(cls, btn: Union[str, int, List[Union[str, int]]], frames: int) -> Key:
        mask = parse_buttons(btn)
        return cls(mask, hold_frames=frames, release_frames=0, action_type="press", description=f"Key.hold({btn}, {frames})")

    @classmethod
    def down(cls, btn: Union[str, int, List[Union[str, int]]]) -> Key:
        mask = parse_buttons(btn)
        desc = f'Key.down("{btn}")' if isinstance(btn, str) else f'Key.down({btn})'
        return cls(mask, hold_frames=0, release_frames=0, action_type="down", description=desc)

    @classmethod
    def up(cls, btn: Union[str, int, List[Union[str, int]]]) -> Key:
        mask = parse_buttons(btn)
        desc = f'Key.up("{btn}")' if isinstance(btn, str) else f'Key.up({btn})'
        return cls(mask, hold_frames=0, release_frames=0, action_type="up", description=desc)

    def execute(self, controller: Any) -> None:
        if self.action_type == "down":
            if hasattr(controller, "button_down"):
                controller.button_down(self.buttons)
            else:
                controller.send_input(buttons=self.buttons)
        elif self.action_type == "up":
            if hasattr(controller, "button_up"):
                controller.button_up(self.buttons)
            else:
                controller.send_input(buttons=0)
        else:  # press
            base_buttons = getattr(controller, "active_buttons", 0)
            controller.send_input(buttons=(base_buttons | self.buttons))
            if self.hold_frames > 0:
                controller.step(self.hold_frames)
            if self.release_frames > 0:
                controller.send_input(buttons=base_buttons)
                controller.step(self.release_frames)

    def __repr__(self) -> str:
        return self.description or f"Key(buttons=0x{self.buttons:x}, action={self.action_type})"


class Touch(Action):
    """Programmatic front touch panel input (standardized on 960x544 display coordinates)."""

    def __init__(
        self,
        x: float,
        y: float,
        hold_frames: int = 8,
        release_frames: int = 4,
        action_type: str = "tap",
        description: str = "",
    ):
        self.x = float(x)
        self.y = float(y)
        self.hold_frames = max(0, hold_frames)
        self.release_frames = max(0, release_frames)
        self.action_type = action_type
        self.description = description

    @classmethod
    def tap(
        cls,
        x: float,
        y: float,
        hold_frames: int = 8,
        release_frames: int = 4,
    ) -> Touch:
        desc = f"Touch.tap({x}, {y}, hold={hold_frames}, rel={release_frames})"
        return cls(x, y, hold_frames=hold_frames, release_frames=release_frames, action_type="tap", description=desc)

    @classmethod
    def down(cls, x: float, y: float) -> Touch:
        desc = f"Touch.down({x:.0f}, {y:.0f})"
        return cls(x, y, hold_frames=0, release_frames=0, action_type="down", description=desc)

    @classmethod
    def up(cls, x: float, y: float) -> Touch:
        desc = f"Touch.up({x:.0f}, {y:.0f})"
        return cls(x, y, hold_frames=0, release_frames=0, action_type="up", description=desc)

    @classmethod
    def move(cls, x: float, y: float) -> Touch:
        """Move a held touch to (x, y): the panel keeps reporting the finger as down, now at the new
        position. Call between Touch.down and Touch.up, with Gate.wait_frames between steps."""
        desc = f"Touch.move({x:.0f}, {y:.0f})"
        return cls(x, y, hold_frames=0, release_frames=0, action_type="move", description=desc)

    def execute(self, controller: Any) -> None:
        if self.action_type in ("down", "move"):
            controller.send_input(touch={"active": True, "down": True, "x": self.x, "y": self.y})
        elif self.action_type == "up":
            controller.send_input(touch={"active": True, "down": False, "x": self.x, "y": self.y})
        else:  # tap
            controller.send_input(touch={"active": True, "down": True, "x": self.x, "y": self.y})
            if self.hold_frames > 0:
                controller.step(self.hold_frames)
            if self.release_frames > 0:
                controller.send_input(touch={"active": True, "down": False, "x": self.x, "y": self.y})
                controller.step(self.release_frames)
            controller.send_input(touch={"active": False, "down": False, "x": 0.0, "y": 0.0})

    def __repr__(self) -> str:
        return self.description or f"Touch({self.x}, {self.y}, action={self.action_type})"


class Pad(Action):
    """The whole pad state at once: a button mask and the four stick axes (128 = centred).

    This is what `nav.py record` exports for a hand-played race (keyboard and gamepad alike): one
    `Pad.set` per change of what the guest reads, with `Gate.wait_frames` between them."""

    def __init__(self, buttons: int, lx: int = 128, ly: int = 128, rx: int = 128, ry: int = 128):
        self.buttons = int(buttons)
        self.axes = (int(lx), int(ly), int(rx), int(ry))

    @classmethod
    def set(cls, buttons: int, lx: int = 128, ly: int = 128, rx: int = 128, ry: int = 128) -> Pad:
        return cls(buttons, lx, ly, rx, ry)

    def execute(self, controller: Any) -> None:
        controller.active_buttons = self.buttons
        lx, ly, rx, ry = self.axes
        controller.send_input(buttons=self.buttons, lx=lx, ly=ly, rx=rx, ry=ry)

    def __repr__(self) -> str:
        lx, ly, rx, ry = self.axes
        return f"Pad.set(0x{self.buttons:x}, {lx}, {ly}, {rx}, {ry})"


class Mark(Action):
    """A non-halting marker (a jitter mark pressed with F9 while recording): logged, and added to the
    controller's `replay_marks` list; the dumps around it are separate `Capture.dump` actions."""

    def __init__(self, kind: str, number: int, recorded_frame: int):
        self.kind = kind
        self.number = number
        self.recorded_frame = recorded_frame

    @classmethod
    def jitter(cls, number: int, recorded_frame: int) -> Mark:
        return cls("jitter", number, recorded_frame)

    def execute(self, controller: Any) -> None:
        frame = getattr(controller, "current_frame", 0)
        controller.log(f"MARK {self.kind} #{self.number}: recorded at frame {self.recorded_frame}, replay frame {frame}")
        marks = getattr(controller, "replay_marks", None)
        if marks is not None:
            marks.append((self.kind, self.number, self.recorded_frame, frame))

    def __repr__(self) -> str:
        return f"Mark.{self.kind}({self.number}, {self.recorded_frame})"


class GateCondition:
    """Predicate evaluating observable frame telemetry."""

    def __init__(
        self,
        draws_min: Optional[int] = None,
        draws_max: Optional[int] = None,
        scene_3d: Optional[bool] = None,
        mode_id: Optional[int] = None,
        mode_name: Optional[str] = None,
        track: Optional[str] = None,
        race_active: Optional[bool] = None,
        pad_polling: Optional[bool] = None,
        fios_opened: Optional[str] = None,
        screen: Optional[str] = None,
        custom: Optional[Callable[[Dict[str, Any]], bool]] = None,
        description: str = "",
    ):
        self.draws_min = draws_min
        self.draws_max = draws_max
        self.scene_3d = scene_3d
        self.mode_id = mode_id
        self.mode_name = mode_name
        self.track = track
        self.race_active = race_active
        self.pad_polling = pad_polling
        self.fios_opened = fios_opened
        self.screen = screen
        self.custom = custom
        self.description = description

    def evaluate(self, telem: Dict[str, Any]) -> bool:
        if self.draws_min is not None and telem.get("draws", 0) < self.draws_min:
            return False
        if self.draws_max is not None and telem.get("draws", 0) > self.draws_max:
            return False
        if self.scene_3d is not None and bool(telem.get("scene_3d", False)) != self.scene_3d:
            return False
        if self.mode_id is not None and telem.get("mode_id", 0) != self.mode_id:
            return False
        if self.mode_name is not None and self.mode_name not in telem.get("mode_name", ""):
            return False
        if self.track is not None and self.track not in telem.get("track", ""):
            return False
        if self.race_active is not None and bool(telem.get("race_active", 0)) != self.race_active:
            return False
        if self.screen is not None and telem.get("screen", "") != self.screen:
            return False
        if self.pad_polling is not None:
            polls = telem.get("pad_polls", 0)
            if self.pad_polling and polls == 0:
                return False
        if self.fios_opened is not None:
            recent = telem.get("fios_recent", [])
            if not any(self.fios_opened in item for item in recent):
                return False
        if self.custom is not None and not self.custom(telem):
            return False
        return True

    def __repr__(self) -> str:
        if self.description:
            return self.description
        parts = []
        if self.draws_min is not None: parts.append(f"draws>={self.draws_min}")
        if self.scene_3d is not None: parts.append(f"scene_3d={self.scene_3d}")
        if self.mode_id is not None: parts.append(f"mode_id=0x{self.mode_id:x}")
        if self.track is not None: parts.append(f"track={self.track}")
        if self.race_active is not None: parts.append(f"race_active={self.race_active}")
        if self.screen is not None: parts.append(f"screen={self.screen}")
        if self.pad_polling is not None: parts.append(f"pad_polling={self.pad_polling}")
        if self.fios_opened is not None: parts.append(f"fios={self.fios_opened}")
        return "GateCondition(" + ", ".join(parts) + ")"


class Gate(Action):
    """Synchronization barriers, delays, and state assertions."""

    def __init__(
        self,
        condition: Optional[GateCondition] = None,
        frames_delay: int = 0,
        repeat_action: Optional[Action] = None,
        timeout_frames: int = 1800,
        description: str = "",
        until_rel: Optional[int] = None,
    ):
        self.until_rel = until_rel
        self.condition = condition
        self.frames_delay = frames_delay
        self.repeat_action = repeat_action
        self.timeout_frames = timeout_frames
        self.description = description

    @classmethod
    def wait_frames(cls, n: int) -> Gate:
        return cls(frames_delay=n, description=f"Gate.wait_frames({n})")

    @classmethod
    def origin(cls) -> Gate:
        """Remember the current frame as the origin `wait_until` counts from (first action of a recorded segment)."""
        return cls(until_rel=-1, description="Gate.origin()")

    @classmethod
    def wait_until(cls, rel_frame: int) -> Gate:
        """Step until the telemetry frame is `rel_frame` frames after the origin. `wait_frames(n)` counts steps, and a
        step is one runner callback, which may advance the telemetry frame by less than 1 (a recorded race's frames are
        telemetry frames), so a long recorded segment drifts if it is built from waits."""
        return cls(until_rel=int(rel_frame), description=f"Gate.wait_until({int(rel_frame)})")

    @classmethod
    def wait_ms(cls, ms: int) -> Gate:
        # Assuming ~33.334 ms per frame at 30 fps
        frames = max(1, int(ms / 33.334 + 0.5))
        return cls(frames_delay=frames, description=f"Gate.wait_ms({ms} -> {frames} frames)")

    @classmethod
    def cond(
        cls,
        draws_min: Optional[int] = None,
        draws_max: Optional[int] = None,
        scene_3d: Optional[bool] = None,
        mode_id: Optional[int] = None,
        mode_name: Optional[str] = None,
        track: Optional[str] = None,
        race_active: Optional[bool] = None,
        pad_polling: Optional[bool] = None,
        fios_opened: Optional[str] = None,
        screen: Optional[str] = None,
        custom: Optional[Callable[[Dict[str, Any]], bool]] = None,
    ) -> GateCondition:
        return GateCondition(
            draws_min=draws_min,
            draws_max=draws_max,
            scene_3d=scene_3d,
            mode_id=mode_id,
            mode_name=mode_name,
            track=track,
            race_active=race_active,
            pad_polling=pad_polling,
            fios_opened=fios_opened,
            screen=screen,
            custom=custom,
        )

    @classmethod
    def wait_for(
        cls,
        draws_min: Optional[int] = None,
        draws_max: Optional[int] = None,
        scene_3d: Optional[bool] = None,
        mode_id: Optional[int] = None,
        mode_name: Optional[str] = None,
        track: Optional[str] = None,
        race_active: Optional[bool] = None,
        pad_polling: Optional[bool] = None,
        fios_opened: Optional[str] = None,
        screen: Optional[str] = None,
        custom: Optional[Callable[[Dict[str, Any]], bool]] = None,
        timeout_frames: int = 1800,
        description: str = "",
    ) -> Gate:
        cond = cls.cond(
            draws_min=draws_min,
            draws_max=draws_max,
            scene_3d=scene_3d,
            mode_id=mode_id,
            mode_name=mode_name,
            track=track,
            race_active=race_active,
            pad_polling=pad_polling,
            fios_opened=fios_opened,
            screen=screen,
            custom=custom,
        )
        desc = description or f"Gate.wait_for({cond}, timeout={timeout_frames})"
        return cls(condition=cond, timeout_frames=timeout_frames, description=desc)

    @classmethod
    def repeat_until(
        cls,
        action: Action,
        condition: Union[GateCondition, Gate],
        timeout_frames: int = 2400,
        description: str = "",
    ) -> Gate:
        cond = condition.condition if isinstance(condition, Gate) else condition
        desc = description or f"Gate.repeat_until({action}, {cond}, timeout={timeout_frames})"
        return cls(
            condition=cond,
            repeat_action=action,
            timeout_frames=timeout_frames,
            description=desc,
        )

    def execute(self, controller: Any) -> None:
        if self.until_rel is not None:
            if self.until_rel < 0:
                controller.origin_frame = controller.current_frame
                return
            target = getattr(controller, "origin_frame", controller.current_frame) + self.until_rel
            while controller.current_frame < target:
                before = controller.current_frame
                controller.step(min(target - controller.current_frame, 10))
                if controller.current_frame < before:
                    break
            return
        if self.frames_delay > 0:
            remaining = self.frames_delay
            chunk_size = 10
            while remaining > 0:
                step_now = min(remaining, chunk_size)
                controller.step(step_now)
                remaining -= step_now
            return

        if self.condition is None:
            return

        # State gate wait / repeat
        start_frame = controller.current_frame
        deadline = start_frame + int(self.timeout_frames * controller.timeout_scale)

        while controller.current_frame <= deadline:
            telem = controller.current_telem
            if self.condition.evaluate(telem):
                return

            if self.repeat_action is not None:
                self.repeat_action.execute(controller)
            else:
                controller.step(1)

        # Timeout reached
        controller.fail_timeout(self, start_frame, deadline)

    def __repr__(self) -> str:
        return self.description or f"Gate(delay={self.frames_delay}, cond={self.condition})"


class Capture(Action):
    """Frame dump or checkpoint inspection marker."""

    def __init__(self, name: str, frames: int = 1, halt: bool = False):
        self.name = name
        self.frames = max(1, frames)
        self.halt = halt

    @classmethod
    def dump(cls, name: str, frames: int = 1) -> Capture:
        return cls(name, frames=frames, halt=False)

    @classmethod
    def dump_and_halt(cls, name: str, frames: int = 1) -> Capture:
        return cls(name, frames=frames, halt=True)

    def execute(self, controller: Any) -> None:
        for i in range(self.frames):
            frame_no = controller.current_frame
            suffix = f"_{i}" if self.frames > 1 else ""
            dump_name = f"{self.name}{suffix}.frame{frame_no}"
            controller.dump_current_frame(dump_name)
            if i + 1 < self.frames:
                controller.step(1)
        if self.halt:
            controller.interactive_checkpoint(self.name)

    def __repr__(self) -> str:
        kind = "dump_and_halt" if self.halt else "dump"
        return f"Capture.{kind}('{self.name}', frames={self.frames})"


class Segment:
    """A named, reusable sequence of actions."""

    def __init__(self, name: str, actions: List[Action], description: str = ""):
        self.name = name
        self.actions = actions
        self.description = description

    def execute(self, controller: Any) -> None:
        controller.log(f"--- Segment: {self.name} ---")
        for idx, act in enumerate(self.actions):
            controller.log(f"[{self.name} #{idx+1}] {act}")
            act.execute(controller)

    def __repr__(self) -> str:
        return f"Segment('{self.name}', {len(self.actions)} actions)"


class Recipe:
    """A composite navigation plan containing one or more Segments."""

    def __init__(self, name: str, segments: List[Segment], description: str = "",
                 savedata_default: Optional[str] = None):
        self.name = name
        self.savedata_default = savedata_default  # savedata mode when --savedata-mode is not given (e.g. "fresh")
        self.segments = segments
        self.description = description

    def execute(self, controller: Any) -> None:
        controller.log(f"=== Recipe: {self.name} ===")
        for seg in self.segments:
            seg.execute(controller)

    def __repr__(self) -> str:
        return f"Recipe('{self.name}', {len(self.segments)} segments)"

