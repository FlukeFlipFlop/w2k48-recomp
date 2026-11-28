#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

"""Composable Navigation and Testing Harness for WipEout 2048 recomp and Vita3K.

See docs/notes/navigation_harness.md.
"""

from __future__ import annotations
import argparse
import datetime
import glob
import importlib.util
import json
import os
import re
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time
from typing import Any, Dict, List, Optional, Tuple

# Add scripts and tools/navigation to sys.path
SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
NAV_DIR = os.path.join(SCRIPT_DIR, "navigation")
if SCRIPT_DIR not in sys.path:
    sys.path.insert(0, SCRIPT_DIR)
if NAV_DIR not in sys.path:
    sys.path.insert(0, NAV_DIR)

import recording
from nav_dsl import (
    Action,
    BUTTONS,
    Capture,
    Gate,
    GateCondition,
    Key,
    Mark,
    Pad,
    Recipe,
    Segment,
    Touch,
    ppm_to_png,
)

SCANCODE_TO_BTN: Dict[int, str] = {
    44: "cross",      # Space
    42: "circle",     # Backspace
    41: "circle",     # Escape
    6:  "circle",     # C
    27: "square",     # X
    29: "square",     # Z
    28: "triangle",   # Y
    25: "triangle",   # V
    40: "start",      # Enter
    88: "start",      # Numpad Enter
    43: "select",     # Tab
    229: "select",    # Right Shift
    82: "up",         # Up
    79: "right",      # Right
    81: "down",       # Down
    80: "left",       # Left
    20: "l1",         # Q
    8:  "r1",         # E
    24: "l2",         # U
    18: "r2",         # O
    19: "psbutton",   # P
}



def project_layout(root_dir: str) -> Dict[str, str]:
    """Where the binary, the game data, the saves and the logs are.

    One place for every path nav.py needs. A project checkout keeps them in build/ and build/game/; the
    investigation workspace keeps them in work/. Whichever exists wins (build/ first), so the same
    script serves both; an explicit W2048_LIVE_BINARY still overrides the binary.
    """
    def pick(*candidates: str) -> str:
        for c in candidates:
            if os.path.exists(os.path.join(root_dir, c)):
                return os.path.join(root_dir, c)
        return os.path.join(root_dir, candidates[0])

    build = pick("build", os.path.join("work", "build"))
    game = pick(os.path.join("build", "game"), "game", "work")
    return {
        "binary": os.environ.get("W2048_LIVE_BINARY") or os.path.join(build, "w2048-recomp-live"),
        "eboot": pick(os.path.join("build", "game", "eboot.elf"), os.path.join("game", "eboot.elf"), os.path.join("work", "decrypted", "elf", "eboot.elf")),
        "assets": pick(os.path.join("build", "game", "data"), os.path.join("game", "data"), os.path.join("work", "psarc", "data")),
        "savedata": pick(os.path.join("build", "game", "savedata"), os.path.join("game", "savedata"), os.path.join("work", "savedata"),
                         os.path.join("work", "psarc", "savedata"), "savedata0"),
        "logs": os.path.join(build, "logs") if os.path.isdir(os.path.join(root_dir, "build")) else os.path.join(root_dir, "work"),
    }


def vita3k_binary(root_dir: str) -> str:
    """The reference emulator: --vita3k-bin / W2048_VITA3K_BIN. The project carries no emulator build."""
    rel = os.path.join("Vita3K", "build", "linux-ninja-clang", "bin", "Release", "Vita3K")
    explicit = os.environ.get("W2048_VITA3K_BIN")
    if explicit:
        return explicit
    raise SystemExit("error: no reference emulator given: pass --vita3k-bin PATH or set W2048_VITA3K_BIN "
                     "(a Vita3K build; the project does not carry one)")


def savedata_source(root_dir: str, env: Optional[Dict[str, str]] = None, log: Optional[Any] = None) -> str:
    """Directory the isolated/readonly modes copy from: where the runtime keeps saves
    (src/runtime/paths.c: $W2048_SAVEDATA_DIR, else $XDG_DATA_HOME/w2k48-recomp/savedata, XDG_DATA_HOME
    defaulting to ~/.local/share). The old in-tree locations are only a fallback when that does not exist."""
    env = os.environ if env is None else env
    explicit = env.get("W2048_SAVEDATA_DIR")
    if explicit:
        return explicit
    xdg = env.get("XDG_DATA_HOME")
    if not xdg:
        home = env.get("HOME") or os.path.expanduser("~")
        xdg = os.path.join(home, ".local", "share")
    primary = os.path.join(xdg, "w2k48-recomp", "savedata")
    if os.path.isdir(primary):
        return primary
    old = project_layout(root_dir)["savedata"]
    if log:
        log(f"savedata: {primary} does not exist; falling back to the old location {old}")
    return old


def savedata_args(mode: str, root_dir: str, log: Any, env: Optional[Dict[str, str]] = None) -> Tuple[List[str], Optional[str]]:
    """Return (runner args, scratch dir to delete afterwards) for a savedata mode:
    isolated/readonly = scratch copy of the user's saves, fresh = empty scratch profile, shared = the runtime's own."""
    env = os.environ if env is None else env
    if mode not in ("isolated", "readonly", "fresh"):
        return [], None
    if env.get("W2048_SAVEDATA_DIR"):
        log(f"W2048_SAVEDATA_DIR={env['W2048_SAVEDATA_DIR']} is set, but savedata mode '{mode}' passes --savedata and wins")
    tmp = tempfile.mkdtemp(prefix="w2048_savedata_")
    if mode == "fresh":
        log(f"fresh: brand-new empty savedata profile in {tmp}")
        return ["--savedata", tmp], tmp
    ref_save = savedata_source(root_dir, env, log)
    if os.path.exists(ref_save):
        for item in os.listdir(ref_save):
            s = os.path.join(ref_save, item)
            d = os.path.join(tmp, item)
            if os.path.isdir(s):
                shutil.copytree(s, d)
            else:
                shutil.copy2(s, d)
    if mode == "readonly":
        log("readonly: running on a scratch copy; the reference saves are never written")
    log(f"Isolated savedata copied from {ref_save} into {tmp}")
    return ["--savedata", tmp], tmp


class NavHarness:
    """Manages the W2048_NAV_SOCK UNIX domain socket and child runner process."""

    def __init__(
        self,
        target: str = "recomp",
        headless: bool = True,
        savedata_mode: str = "isolated",
        dump_dir: Optional[str] = None,
        timeout_scale: float = 1.0,
        pause_at_end: bool = False,
        pause_on_gate: bool = False,
        attract_timeout: Optional[float] = None,
        rand_seed: Optional[str] = None,
        extra_args: Optional[List[str]] = None,
        log_path: Optional[str] = None,
    ):
        self.target = target
        self.log_path = log_path          # tee the runner's stdout+stderr here (record/replay sessions)
        self._rbuf = b""
        self.replay_marks: List[Tuple[str, int, int, int]] = []
        self.headless = headless
        self.savedata_mode = savedata_mode
        self.dump_dir = dump_dir or os.path.join(
            project_layout(os.path.abspath(os.path.join(SCRIPT_DIR, "..")))["logs"], "nav_dumps", f"run_{int(time.time())}")
        self.timeout_scale = max(0.1, timeout_scale)
        self.pause_at_end = pause_at_end
        self.pause_on_gate = pause_on_gate
        self.attract_timeout = attract_timeout
        self.rand_seed = rand_seed
        self.extra_args = extra_args or []
        self.skip_video = False

        self.sock_path = f"/tmp/w2048_nav_{os.getpid()}_{int(time.time())}.sock"
        self.server_sock: Optional[socket.socket] = None
        self.client_conn: Optional[socket.socket] = None
        self.proc: Optional[subprocess.Popen] = None
        self.temp_savedata_dir: Optional[str] = None

        self.current_frame = 0
        self.current_telem: Dict[str, Any] = {}
        self.last_input_state: Dict[str, Any] = {}
        self.active_buttons: int = 0

    def log(self, msg: str) -> None:
        print(f"[nav] {msg}", flush=True)

    def setup_savedata(self, root_dir: str) -> List[str]:
        """Configure savedata path based on mode."""
        args, self.temp_savedata_dir = savedata_args(self.savedata_mode, root_dir, self.log)
        return args

    def start_process(self) -> None:
        """Create UNIX listening socket and launch the runner process."""
        root_dir = os.path.abspath(os.path.join(SCRIPT_DIR, ".."))
        os.makedirs(self.dump_dir, exist_ok=True)

        # 1. Bind UNIX socket
        if os.path.exists(self.sock_path):
            os.unlink(self.sock_path)
        self.server_sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.server_sock.bind(self.sock_path)
        self.server_sock.listen(1)
        self.log(f"Listening on control socket: {self.sock_path}")

        # 2. Build command line
        env = dict(os.environ)
        env["W2048_NAV_SOCK"] = self.sock_path
        if self.headless:
            env["W2048_LIVE_WINDOW"] = "0"
        else:
            env["W2048_LIVE_WINDOW"] = "1"

        if self.target == "recomp":
            # W2048_LIVE_BINARY: run another build (the release profile is build/w2048-recomp-live-release).
            layout = project_layout(root_dir)
            bin_path, eboot, assets = layout["binary"], layout["eboot"], layout["assets"]
            cmd = [bin_path, eboot, "--assets", assets]
            if self.headless:
                cmd.append("--headless")
            if self.attract_timeout is not None:
                cmd.extend(["--attract-timeout", str(self.attract_timeout)])

            flattened = []
            for item in self.extra_args:
                flattened.extend(item.split())
            self.extra_args = flattened

            # --rand-seed: the harness's offline default is 42 (a repeatable attract pick); the binary itself has no
            # default (D63). An online run (--online in the extra args, or the W2048_ONLINE alias) never gets the default, because
            # the binary refuses a pinned seed there; an explicit --rand-seed is passed as given.
            online = any(a == "--online" for a in self.extra_args) or bool(os.environ.get("W2048_ONLINE"))
            seed = self.rand_seed if self.rand_seed is not None else (None if online else "42")
            if seed is not None:
                cmd.extend(["--rand-seed", str(seed)])

            no_skip = "--no-skip-video" in self.extra_args
            if no_skip:
                self.extra_args = [a for a in self.extra_args if a != "--no-skip-video"]
                self.skip_video = False
            else:
                # The binary's --skip-video flag is disabled (ANOM-079); the harness skips the
                # intro by pulsing Cross in boot_to_title.
                self.skip_video = True
            cmd.extend(self.setup_savedata(root_dir))
            cmd.extend(self.extra_args)
        elif self.target == "vita3k":
            bin_path = vita3k_binary(root_dir)
            cmd = [bin_path, "-r", "PCSA00015"]
            cmd.extend(self.extra_args)
        else:
            raise ValueError(f"Unknown target: {self.target}")

        self.log(f"Launching {self.target}: {' '.join(cmd)}")
        if self.log_path:
            self.proc = subprocess.Popen(cmd, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
            threading.Thread(target=self._tee_output, args=(self.proc.stdout,), daemon=True).start()
        else:
            self.proc = subprocess.Popen(cmd, env=env)

        # 3. Accept connection
        self.server_sock.settimeout(20.0)
        try:
            conn, _ = self.server_sock.accept()
            self.client_conn = conn
            self.client_conn.settimeout(300.0)
            self.log("Control socket connected.")
        except socket.timeout:
            self.stop()
            raise TimeoutError("Timed out waiting for runner to connect to W2048_NAV_SOCK")

        # Read initial telemetry sent on frame 1 pause
        while True:
            line = self.read_line()
            data = json.loads(line)
            if data.get("event") == "frame":
                self.current_telem = data
                self.current_frame = data.get("frame", 1)
                break

    def _tee_output(self, stream: Any) -> None:
        """Copy the runner's merged stdout/stderr to the terminal and to `self.log_path`."""
        with open(self.log_path, "wb") as log:
            while True:
                chunk = stream.read1(65536) if hasattr(stream, "read1") else stream.read(4096)
                if not chunk:
                    break
                log.write(chunk)
                log.flush()
                try:
                    sys.stdout.buffer.write(chunk)
                    sys.stdout.buffer.flush()
                except Exception:
                    pass

    def stop(self) -> None:
        """Clean up socket, process, and temporary directories."""
        if self.client_conn:
            try:
                self.client_conn.sendall(b'{"cmd":"quit"}\n')
            except Exception:
                pass
            self.client_conn.close()
            self.client_conn = None

        if self.server_sock:
            self.server_sock.close()
            self.server_sock = None

        if os.path.exists(self.sock_path):
            try:
                os.unlink(self.sock_path)
            except Exception:
                pass

        if self.proc:
            try:
                self.proc.terminate()
                self.proc.wait(timeout=3)
            except Exception:
                try:
                    self.proc.kill()
                except Exception:
                    pass
            self.proc = None

        if self.temp_savedata_dir and os.path.exists(self.temp_savedata_dir):
            shutil.rmtree(self.temp_savedata_dir, ignore_errors=True)
            self.temp_savedata_dir = None

    @property
    def current_screen(self) -> str:
        """Name of the current screen from telemetry."""
        return self.current_telem.get("screen", "")

    def read_line(self) -> str:
        """Read a newline-terminated string from control socket (buffered: a recorded race streams a line per frame)."""
        while True:
            nl = self._rbuf.find(b"\n")
            if nl >= 0:
                line, self._rbuf = self._rbuf[:nl], self._rbuf[nl + 1:]
                return line.decode("utf-8", errors="replace")
            chunk = self.client_conn.recv(65536)
            if not chunk:
                raise ConnectionResetError("Socket closed by runner")
            self._rbuf += chunk

    def send_cmd(self, cmd_dict: Dict[str, Any]) -> None:
        """Send a JSON command line to the runner."""
        line = json.dumps(cmd_dict) + "\n"
        self.client_conn.sendall(line.encode("utf-8"))

    def step(self, frames: int = 1) -> Dict[str, Any]:
        """Advance the guest by N rendered frames and update telemetry."""
        if frames < 1:
            return self.current_telem

        self.send_cmd({"cmd": "step", "frames": frames})
        while True:
            line = self.read_line()
            data = json.loads(line)
            if data.get("event") == "screen_change":
                # Change seen mid-step by the runner (no reply was sent for that frame).
                self.log(f"Screen change: '{data.get('from')}' -> '{data.get('to')}' (Frame {data.get('frame')})")
                self._logged_screen = data.get("to")
                continue
            if data.get("event") == "frame":
                old_screen = getattr(self, "_logged_screen", None)
                if old_screen is None:
                    old_screen = self.current_telem.get("screen")
                new_screen = data.get("screen")
                if old_screen != new_screen and new_screen is not None:
                    self.log(f"Screen change: '{old_screen}' -> '{new_screen}' (Frame {data.get('frame')})")
                self._logged_screen = new_screen if new_screen is not None else old_screen
                self.current_telem = data
                self.current_frame = data.get("frame", self.current_frame + frames)
                return data

    def send_input(
        self,
        buttons: Optional[int] = None,
        lx: int = 128,
        ly: int = 128,
        rx: int = 128,
        ry: int = 128,
        touch: Optional[Dict[str, Any]] = None,
    ) -> None:
        """Inject programmatic pad and touch state."""
        cmd: Dict[str, Any] = {"cmd": "input", "lx": lx, "ly": ly, "rx": rx, "ry": ry}
        if buttons is not None:
            cmd["buttons"] = buttons
        if touch is not None:
            cmd["touch"] = True
            cmd["touch_active"] = touch.get("active", False)
            cmd["touch_down"] = touch.get("down", False)
            cmd["touch_x"] = touch.get("x", 0.0)
            cmd["touch_y"] = touch.get("y", 0.0)

        self.send_cmd(cmd)
        resp = json.loads(self.read_line())
        if resp.get("status") != "ok":
            self.log(f"Input error: {resp}")

    def button_down(self, mask: int) -> None:
        """Assert button mask in persistent active buttons."""
        self.active_buttons |= mask
        self.send_input(buttons=self.active_buttons)

    def button_up(self, mask: int) -> None:
        """Deassert button mask in persistent active buttons."""
        self.active_buttons &= ~mask
        self.send_input(buttons=self.active_buttons)

    def dump_current_frame(self, name: str) -> Tuple[str, str]:
        """Request frame dump, convert to PNG, and save."""
        ppm_path = os.path.join(self.dump_dir, f"{name}.ppm")
        png_path = os.path.join(self.dump_dir, f"{name}.png")

        self.send_cmd({"cmd": "dump_frame", "path": ppm_path})
        resp = json.loads(self.read_line())
        report = resp.get("report", "")

        # Check if ppm exists directly or with .swap*.ppm suffix
        actual_ppm = ppm_path
        if not os.path.exists(actual_ppm):
            swap_files = sorted(glob.glob(os.path.join(self.dump_dir, f"{name}.swap*.ppm")))
            if swap_files:
                # Pick the latest swapchain dump
                actual_ppm = swap_files[-1]

        if os.path.exists(actual_ppm):
            try:
                ppm_to_png(actual_ppm, png_path)
                self.log(f"Dumped frame {self.current_frame} -> {png_path} ({report})")
                if not os.environ.get("NAV_KEEP_PPM"):
                    # The PNG is the product; a burst of PPM swapchain dumps is ~6 MB a frame (NAV_KEEP_PPM=1 keeps them).
                    for stale in [ppm_path] + glob.glob(os.path.join(self.dump_dir, f"{name}.swap*.ppm")):
                        try:
                            os.unlink(stale)
                        except OSError:
                            pass
                return png_path, report
            except Exception as e:
                self.log(f"PNG conversion failed: {e}")
                return actual_ppm, report
        self.log(f"Frame dump requested but no file produced ({report})")
        return "", report

    def fail_timeout(self, gate: Gate, start_frame: int, deadline: int) -> None:
        """Produce diagnostic report and failure dump when a gate times out."""
        self.log(f"ERROR: GATE TIMEOUT: {gate}")
        self.log(f"  Start frame: {start_frame}, Deadline: {deadline}, Current: {self.current_frame}")
        self.log(f"  Draws: {self.current_telem.get('draws')}, Scene 3D: {self.current_telem.get('scene_3d')}")
        self.log(f"  Screen: '{self.current_telem.get('screen')}'")
        self.log(f"  Mode ID: 0x{self.current_telem.get('mode_id', 0):x} ({self.current_telem.get('mode_name')})")
        self.log(f"  Track: {self.current_telem.get('track')}, Race: {self.current_telem.get('race_name')}")
        self.log(f"  Recent FIOS opens: {self.current_telem.get('fios_recent')}")

        dump_path, _ = self.dump_current_frame("failure_gate_timeout")
        if dump_path:
            self.log(f"  Diagnostic failure screenshot: {dump_path}")

        self.stop()
        sys.exit(1)

    def interactive_checkpoint(self, checkpoint_name: str) -> None:
        """Interactive inspection prompt while halted at frame boundary."""
        self.log(f"=== HALTED at checkpoint '{checkpoint_name}' (Frame {self.current_frame}) ===")
        self.log("Enter 's' (step), 'd' (dump), 'i' (info), 'press <btn>', 'tap <x> <y>', 'r' (record), 'c' (continue), 'q' (abort)")

        while True:
            try:
                line = input(f"nav:{self.current_frame}> ").strip()
            except (EOFError, KeyboardInterrupt):
                break

            if not line or line == "c" or line == "continue":
                break
            elif line.startswith("s") or line.startswith("step"):
                parts = line.split()
                n = int(parts[1]) if len(parts) > 1 else 1
                self.step(n)
                self.log(f"Stepped {n} frame(s). Now at frame {self.current_frame}.")
            elif line.startswith("d") or line.startswith("dump"):
                parts = line.split()
                name = parts[1] if len(parts) > 1 else f"manual_{self.current_frame}"
                self.dump_current_frame(name)
            elif line == "i" or line == "info":
                self.log(f"Telemetry: {json.dumps(self.current_telem, indent=2)}")
            elif line.startswith("press"):
                parts = line.split()
                if len(parts) > 1:
                    btn = parts[1]
                    mask = BUTTONS.get(btn.lower(), 0)
                    self.send_input(buttons=mask)
                    self.step(6)
                    self.send_input(buttons=0)
                    self.step(4)
                    self.log(f"Pressed {btn}.")
            elif line.startswith("tap"):
                parts = line.split()
                if len(parts) >= 3:
                    x, y = float(parts[1]), float(parts[2])
                    self.send_input(touch={"active": True, "down": True, "x": x, "y": y})
                    self.step(8)
                    self.send_input(touch={"active": True, "down": False, "x": x, "y": y})
                    self.step(4)
                    self.send_input(touch={"active": False, "down": False, "x": 0.0, "y": 0.0})
                    self.log(f"Tapped {x}, {y}.")
            elif line == "r" or line == "record":
                self.send_cmd({"cmd": "handoff"})
                resp = json.loads(self.read_line())
                self.log("Switched to interactive recording mode.")
                break
            elif line == "q" or line == "abort":
                self.stop()
                sys.exit(0)

    def run_recipe(self, recipe: Recipe) -> None:
        """Execute a full recipe end-to-end."""
        self.start_process()
        try:
            recipe.execute(self)
            self.log(f"Recipe '{recipe.name}' completed successfully at frame {self.current_frame}!")
            self.log(f"  Final telemetry: draws={self.current_telem.get('draws')}, scene_3d={self.current_telem.get('scene_3d')}, "
                     f"mode_id=0x{self.current_telem.get('mode_id', 0):x} ({self.current_telem.get('mode_name')}), "
                     f"track={self.current_telem.get('track')}, race_active={self.current_telem.get('race_active')}, "
                     f"screen={self.current_telem.get('screen')}")
            if self.pause_at_end:
                self.interactive_checkpoint("pause_at_end")
        finally:
            self.stop()

    def _finish_recording_dump(self, event: Dict[str, Any]) -> None:
        """A dump the runner took during a recording (online-54): convert its ppm (or swapchain ppm) to a png."""
        ppm = event.get("path", "")
        stem = ppm[:-4] if ppm.endswith(".ppm") else ppm
        cand = [ppm] + sorted(glob.glob(stem + ".swap*.ppm"))
        src = next((c for c in reversed(cand) if os.path.exists(c)), "")
        if not src:
            self.log(f"Recording dump at frame {event.get('frame')}: no file produced")
            return
        try:
            ppm_to_png(src, stem + ".png")
            self.log(f"Dumped frame {event.get('frame')} -> {stem}.png")
        except Exception as e:
            self.log(f"Recording dump PNG conversion failed: {e}")
        if not os.environ.get("NAV_KEEP_PPM"):
            for stale in cand:
                try:
                    os.unlink(stale)
                except OSError:
                    pass

    def run_record(self, prefix_segments: List[Segment], session_dir: str, save_segment_path: Optional[str] = None,
                   session_info: Optional[Dict[str, Any]] = None) -> None:
        """Run the replay prefix, hand the window to the user, and record what they do (task-112).

        Writes into `session_dir`: segment.py, inputs.csv, marks.csv, session.json (the run's log and
        frames.csv are written by the runner itself, see `record_main`). F9 is a jitter mark and halts
        nothing; F10 (or closing the window) finishes and exports."""
        os.makedirs(session_dir, exist_ok=True)
        events: List[Dict[str, Any]] = []     # pad + touch events, absolute frames
        marks: List[Dict[str, Any]] = []      # jitter / checkpoint marks, absolute frames
        handoff_frame = 0
        end_frame: Optional[int] = None
        self.start_process()
        inputs_path = os.path.join(session_dir, "inputs.csv")
        marks_path = os.path.join(session_dir, "marks.csv")
        try:
            for seg in prefix_segments:
                seg.execute(self)

            self.log(f"Prefix replay finished at frame {self.current_frame}. Handing off to user recording...")
            # online-54: the runner dumps the screen every NAV_RECORD_DUMP_EVERY frames (default 270, 0 = off) into dump_dir
            os.makedirs(self.dump_dir, exist_ok=True)
            self.send_cmd({"cmd": "handoff", "dump_dir": self.dump_dir,
                           "dump_every": int(os.environ.get("NAV_RECORD_DUMP_EVERY", "270"))})
            json.loads(self.read_line())
            handoff_frame = self.current_frame

            self.log("Recording in the window: F9 = JITTER MARK (does not halt), F8 = checkpoint (halts on replay), "
                     "F10 = save and exit. Keyboard, gamepad buttons and sticks are recorded.")
            # inputs.csv grows as the user plays, so a crash still leaves the data.
            with open(inputs_path, "w") as fin:
                fin.write(",".join(recording.INPUTS_HEADER) + "\n")
                fin.flush()
                while True:
                    try:
                        line = self.read_line()
                    except (ConnectionResetError, OSError):
                        self.log("Runner closed connection or exited; exporting what was recorded.")
                        break
                    if not line:
                        continue
                    event = json.loads(line)
                    ev_type = event.get("event")
                    if ev_type == "frame":
                        old_screen = self.current_telem.get("screen")
                        new_screen = event.get("screen")
                        if old_screen != new_screen and new_screen is not None:
                            self.log(f"Screen change: '{old_screen}' -> '{new_screen}' (Frame {event.get('frame')})")
                        self.current_telem = event
                        self.current_frame = event.get("frame", self.current_frame + 1)
                    elif ev_type == "recording_dump":
                        self._finish_recording_dump(event)
                    elif ev_type == "pad":
                        events.append(event)
                        fin.write(f"{event.get('pframe', event['frame'])},0x{event['buttons']:04x},{event['lx']},{event['ly']},"
                                  f"{event['rx']},{event['ry']},{event['frame']}\n")
                        fin.flush()
                    elif ev_type == "recorded_input":
                        if event.get("type") in ("touch", "touch_move"):
                            events.append(event)
                            self.log(f"Recorded {event.get('type')} {event.get('x', 0):.0f},{event.get('y', 0):.0f} "
                                     f"down={event.get('down')} at frame {event.get('frame')}.")
                    elif ev_type == "recording_marker":
                        m_type = event.get("type")
                        f = int(event.get("frame", self.current_frame))
                        if m_type == "finish":
                            end_frame = f
                            self.log(f"Finish marker at frame {f}.")
                            break
                        mark = {"type": m_type, "frame": f, "nav_frame": int(event.get("nav_frame", f)), "host_ns": event.get("host_ns", ""),
                                "wall": datetime.datetime.now().isoformat(timespec="milliseconds")}
                        marks.append(mark)
                        self.log(f"MARK {m_type} #{sum(1 for m in marks if m['type'] == m_type)} at frame {f} "
                                 f"(recorded {len(marks)} mark(s), {len(events)} input event(s))")
        finally:
            if end_frame is None:
                end_frame = self.current_frame
            self.stop()
            if handoff_frame:
                export_session(session_dir, events, marks, handoff_frame, end_frame, save_segment_path, session_info or {})
                self.log(f"Session saved in {session_dir}")


def sanitize_name(text: str) -> str:
    name = re.sub(r"[^0-9A-Za-z_]", "_", text)
    return name if name and not name[0].isdigit() else "seg_" + name


def export_session(session_dir: str, events: List[Dict[str, Any]], marks: List[Dict[str, Any]], handoff_frame: int,
                   end_frame: int, save_segment_path: Optional[str], info: Dict[str, Any]) -> None:
    """Write segment.py, marks.csv, session.json (inputs.csv is written live) into the session folder."""
    numbered = recording.number_marks(marks)
    recording.write_marks_csv(os.path.join(session_dir, "marks.csv"), numbered)
    # inputs.csv is rewritten from the events so it is whole even if the live copy was cut short
    recording.write_inputs_csv(os.path.join(session_dir, "inputs.csv"), recording.pad_rows(events))
    timeline = recording.build_timeline(events, numbered, handoff_frame, end_frame)
    header = (f"Recorded {datetime.datetime.now().isoformat(timespec='seconds')}: handoff at frame {handoff_frame}, "
              f"end at frame {end_frame}, {len(numbered)} mark(s). Frames in this file are relative to the handoff.\n")
    paths = [os.path.join(session_dir, "segment.py")]
    if save_segment_path:
        paths.append(save_segment_path)
    for path in paths:
        name = sanitize_name(os.path.splitext(os.path.basename(path))[0])
        os.makedirs(os.path.dirname(os.path.abspath(path)), exist_ok=True)
        with open(path, "w") as f:
            f.write(recording.segment_source(name, timeline, header))
    meta = dict(info)
    meta.update({"handoff_frame": handoff_frame, "end_frame": end_frame, "segment": "segment.py",
                 "marks": len(numbered), "pad_events": len(recording.pad_rows(events)),
                 "mark_window": [-recording.MARK_BEFORE, recording.MARK_AFTER]})
    with open(os.path.join(session_dir, "session.json"), "w") as f:
        json.dump(meta, f, indent=2)
        f.write("\n")


def convert_legacy_nav(nav_path: str, out_py_path: str) -> None:
    """Convert legacy .nav file (fixed-frame pushkeys and pushclick) into relative Python segment."""
    pushkeys = ""
    pushclick = ""
    with open(nav_path, "r") as f:
        for line in f:
            line = line.strip()
            if line.startswith("pushkeys="):
                pushkeys = line.split("=", 1)[1]
            elif line.startswith("pushclick="):
                pushclick = line.split("=", 1)[1]

    # Parse key items: <code>@<from>[-<to>]
    events: List[Tuple[int, str, Any]] = []  # (frame, kind, data)
    if pushkeys:
        for item in re.split(r"[;,]", pushkeys):
            item = item.strip()
            if not item: continue
            m = re.match(r"^(\d+)@(\d+)(?:-(\d+))?$", item)
            if m:
                code, start, end = int(m.group(1)), int(m.group(2)), int(m.group(3) or (int(m.group(2)) + 6))
                btn_name = "cross" if code in (44, 27) else ("start" if code == 40 else "circle")
                events.append((start, "key", (btn_name, end - start)))

    if pushclick:
        for item in re.split(r"[;,]", pushclick):
            item = item.strip()
            if not item: continue
            m = re.match(r"^(\d+),(\d+)@(\d+)(?:-(\d+))?$", item)
            if m:
                x, y, start, end = float(m.group(1)), float(m.group(2)), int(m.group(3)), int(m.group(4) or (int(m.group(3)) + 8))
                events.append((start, "click", (x, y, end - start)))

    events.sort(key=lambda ev: ev[0])

    lines: List[str] = []
    seg_name = os.path.splitext(os.path.basename(out_py_path))[0]
    lines.append(f'"""Converted from legacy navigation: {os.path.basename(nav_path)}"""')
    lines.append("from nav_dsl import Segment, Gate, Key, Touch, Capture\n")
    lines.append(f'{seg_name} = Segment("{seg_name}", [')

    last_frame = 0
    for frame, kind, data in events:
        delta = frame - last_frame
        if delta > 0:
            lines.append(f"    Gate.wait_frames({delta}),")
        if kind == "key":
            btn, hold = data
            lines.append(f"    Key.press('{btn}', hold_frames={hold}),")
            last_frame = frame + hold
        elif kind == "click":
            x, y, hold = data
            lines.append(f"    Touch.tap({x:.0f}, {y:.0f}, hold_frames={hold}),")
            last_frame = frame + hold

    lines.append("])\n")
    os.makedirs(os.path.dirname(os.path.abspath(out_py_path)), exist_ok=True)
    with open(out_py_path, "w") as f:
        f.write("\n".join(lines))
    print(f"[nav] Converted {nav_path} -> {out_py_path}")


def load_recipe_or_segment(name: str) -> Any:
    """Find and load a recipe or segment by name or file path."""
    if os.path.isfile(name):
        base_name = os.path.splitext(os.path.basename(name))[0]
        spec = importlib.util.spec_from_file_location("dynamic_nav", name)
        mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(mod)
        # 1. Prefer attribute exactly matching filename
        if hasattr(mod, base_name) and isinstance(getattr(mod, base_name), (Recipe, Segment)):
            return getattr(mod, base_name)
        # 2. Prefer any Recipe
        for attr in dir(mod):
            val = getattr(mod, attr)
            if isinstance(val, Recipe):
                return val
        # 3. Otherwise any Segment
        for attr in dir(mod):
            val = getattr(mod, attr)
            if isinstance(val, Segment):
                return val
        raise ValueError(f"No Recipe or Segment found in {name}")

    # Search in recipes/ and segments/
    search_paths = [
        os.path.join(NAV_DIR, "recipes", f"{name}.py"),
        os.path.join(NAV_DIR, "segments", f"{name}.py"),
    ]
    for p in search_paths:
        if os.path.exists(p):
            return load_recipe_or_segment(p)

    raise FileNotFoundError(f"Could not find recipe or segment named '{name}'")


def selftest() -> None:
    """Run an offline unit self-test of the DSL and PPM conversion."""
    print("[selftest] Testing Button bitmasks...")
    assert BUTTONS["cross"] == 0x00004000
    assert BUTTONS["circle"] == 0x00002000

    print("[selftest] Testing Key.down, Key.up and persistent button state...")
    class MockController:
        def __init__(self):
            self.active_buttons = 0
            self.inputs = []
            self.steps = 0
        def send_input(self, buttons=None, touch=None):
            self.inputs.append({"buttons": buttons, "touch": touch})
        def button_down(self, mask):
            self.active_buttons |= mask
            self.send_input(buttons=self.active_buttons)
        def button_up(self, mask):
            self.active_buttons &= ~mask
            self.send_input(buttons=self.active_buttons)
        def step(self, n):
            self.steps += n

    ctrl = MockController()
    kd = Key.down("r2")
    kd.execute(ctrl)
    assert ctrl.active_buttons == BUTTONS["r2"]
    assert ctrl.inputs[-1]["buttons"] == BUTTONS["r2"]

    kp = Key.press("left", hold_frames=5, release_frames=2)
    kp.execute(ctrl)
    # During press, both r2 and left were active
    assert ctrl.inputs[-2]["buttons"] == (BUTTONS["r2"] | BUTTONS["left"])
    # After press, r2 remained active
    assert ctrl.inputs[-1]["buttons"] == BUTTONS["r2"]
    assert ctrl.steps == 7

    ku = Key.up("r2")
    ku.execute(ctrl)
    assert ctrl.active_buttons == 0
    assert ctrl.inputs[-1]["buttons"] == 0

    print("[selftest] Testing DSL composition...")
    g = Gate.wait_for(draws_min=100, scene_3d=True, screen="TitleScreen")
    assert g.condition.draws_min == 100
    assert g.condition.scene_3d is True
    assert g.condition.screen == "TitleScreen"

    telem_mock = {"draws": 150, "scene_3d": True, "mode_id": 0x1234, "track": "tower", "screen": "TitleScreen"}
    assert g.condition.evaluate(telem_mock) is True

    telem_mock_fail = {"draws": 50, "scene_3d": True, "screen": "TitleScreen"}
    assert g.condition.evaluate(telem_mock_fail) is False

    telem_mock_screen_fail = {"draws": 150, "scene_3d": True, "screen": "Boot Intro Movie"}
    assert g.condition.evaluate(telem_mock_screen_fail) is False

    print("[selftest] Testing pure Python PPM -> PNG conversion...")
    with tempfile.TemporaryDirectory() as tmpdir:
        ppm_file = os.path.join(tmpdir, "test.ppm")
        png_file = os.path.join(tmpdir, "test.png")
        # Create a small 2x2 test PPM
        with open(ppm_file, "wb") as f:
            f.write(b"P6\n2 2\n255\n\xff\x00\x00\x00\xff\x00\x00\x00\xff\xff\xff\xff")
        ppm_to_png(ppm_file, png_file)
        assert os.path.exists(png_file)
        with open(png_file, "rb") as f:
            header = f.read(8)
            assert header == b"\x89PNG\r\n\x1a\n"
        print(f"[selftest] PNG generated successfully ({os.path.getsize(png_file)} bytes).")

    print("[selftest] Testing record/replay export (pad events, jitter marks, dump windows, csv)...")
    H = 1000
    evs = [
        {"event": "pad", "frame": 1011, "pframe": 1009, "buttons": 0x200, "lx": 128, "ly": 128, "rx": 128, "ry": 128},
        {"event": "pad", "frame": 1101, "buttons": 0x200, "lx": 40, "ly": 128, "rx": 128, "ry": 128},
        {"event": "pad", "frame": 1131, "buttons": 0, "lx": 128, "ly": 128, "rx": 128, "ry": 128},
        {"event": "recorded_input", "type": "touch", "x": 100.0, "y": 50.0, "down": True, "frame": 1005},
        {"event": "recorded_input", "type": "touch", "x": 100.0, "y": 50.0, "down": False, "frame": 1013},
    ]
    marks = recording.number_marks([
        {"type": "jitter", "frame": 1018, "nav_frame": 1020, "host_ns": 5, "wall": "w"},
        {"type": "jitter", "frame": 1108, "nav_frame": 1110, "host_ns": 9, "wall": "w"},
        {"type": "checkpoint", "frame": 1198, "nav_frame": 1200, "host_ns": 11, "wall": "w"},
    ])
    assert [m["number"] for m in marks] == [1, 2, 1]
    tl = recording.build_timeline(evs, marks, H, end_frame=1250)
    src = recording.segment_source("seg_test", tl)
    ns: Dict[str, Any] = {}
    exec(compile(src, "seg_test.py", "exec"), ns)
    seg = ns["seg_test"]

    class Replayer:
        """Mock controller: counts frames and records what was sent / dumped at which relative frame."""
        def __init__(self):
            self.current_frame = H
            self.active_buttons = 0
            self.timeout_scale = 1.0
            self.sent = []
            self.dumps = []
            self.replay_marks = []
            self.halts = []
        def log(self, msg): pass
        def step(self, n):
            # a step may advance the telemetry frame by less than n (every 10th callback repeats a frame)
            self.calls = getattr(self, "calls", 0) + n
            self.current_frame += n - (self.calls // 10 - getattr(self, "lost", 0))
            self.lost = self.calls // 10
        def send_input(self, buttons=None, lx=128, ly=128, rx=128, ry=128, touch=None):
            self.sent.append((self.current_frame - H, buttons, lx, touch["down"] if touch else None))
        def dump_current_frame(self, name): self.dumps.append((self.current_frame - H, name))
        def interactive_checkpoint(self, name): self.halts.append((self.current_frame - H, name))
    rp = Replayer()
    seg.execute(rp)
    # a pad sample at boundary F is sent from boundary F-1 (PAD_FRAME_OFFSET)
    assert (10, 0x200, 128, None) in rp.sent and (100, 0x200, 40, None) in rp.sent and (130, 0, 128, None) in rp.sent, rp.sent
    assert (5, None, 128, True) in rp.sent and (13, None, 128, False) in rp.sent
    assert rp.current_frame - H == 250                               # the tail up to the finish is kept
    assert [m[:3] for m in rp.replay_marks] == [("jitter", 1, 1018), ("jitter", 2, 1108)]
    assert [m[3] - H for m in rp.replay_marks] == [20, 110]              # non-halting, at the recorded relative frames
    j1 = [d for d in rp.dumps if d[1].startswith("jitter1")]
    j2 = [d for d in rp.dumps if d[1].startswith("jitter2")]
    assert [d[0] for d in j1] == list(range(0, 31)) and [d[0] for d in j2] == list(range(80, 121)), (j1[-1], j2[:2])
    assert len(set(d[0] for d in rp.dumps)) == len(rp.dumps)         # one dump per frame even where windows meet
    assert rp.halts == [(200, "checkpoint1_f1198")]                  # only the F8 checkpoint halts
    with tempfile.TemporaryDirectory() as tmpdir:
        recording.write_inputs_csv(os.path.join(tmpdir, "inputs.csv"), recording.pad_rows(evs))
        recording.write_marks_csv(os.path.join(tmpdir, "marks.csv"), marks)
        rows = open(os.path.join(tmpdir, "inputs.csv")).read().splitlines()
        assert rows[0] == "frame,buttons_hex,lx,ly,rx,ry,nav_frame" and rows[2] == "1101,0x0200,40,128,128,128,1101", rows
        mrows = open(os.path.join(tmpdir, "marks.csv")).read().splitlines()
        assert mrows[1] == "1018,jitter,1,5,w,1020", mrows
        export_session(tmpdir, evs, [{"type": "jitter", "frame": 1020, "host_ns": 5, "wall": "w"}], H, 1250, None, {"after": ["boot_to_title"]})
        meta = json.load(open(os.path.join(tmpdir, "session.json")))
        assert meta["handoff_frame"] == H and meta["marks"] == 1 and meta["pad_events"] == 3
        assert isinstance(load_recipe_or_segment(os.path.join(tmpdir, "segment.py")), Segment)

    print("[selftest] ALL SELFTESTS PASSED.")


RACE_PRESETS: Dict[str, List[str]] = {
    # boot -> title -> campaign grid -> event 1 -> the 3D race is running (stops before the pre-race camera pans)
    "first-event": ["boot_to_title", "menu_nav_event_selection", "menu_first_event_start"],
}


def resolve_segments(names: List[str]) -> List[Segment]:
    segments: List[Segment] = []
    for name in names:
        obj = load_recipe_or_segment(name)
        if isinstance(obj, Recipe):
            segments.extend(obj.segments)
        elif isinstance(obj, Segment):
            segments.append(obj)
        else:
            raise ValueError(f"Object {name} is neither Recipe nor Segment")
    return segments


def frame_args(extra: List[str], frames_csv: str, disabled: bool) -> List[str]:
    """--frame-counter and --frame-log for a session, unless disabled or the caller gave their own."""
    if disabled:
        return []
    flat = " ".join(extra).split()
    out: List[str] = []
    if "--frame-counter" not in flat:
        out.append("--frame-counter")
    if "--frame-log" not in flat:
        out.extend(["--frame-log", frames_csv])
    return out


def record_main(args: argparse.Namespace, extra: List[str]) -> int:
    root_dir = os.path.abspath(os.path.join(SCRIPT_DIR, ".."))
    if args.race:
        after_names = list(RACE_PRESETS[args.race])
    elif args.after is not None and args.after.strip().lower() in ("none", "-", ""):
        after_names = []        # record from boot: no scripted prefix (online-52 MANUAL mode)
    elif args.after:
        after_names = [n.strip() for n in args.after.split(",") if n.strip()]
    else:
        raise SystemExit("error: give --race first-event or --after <segments> (e.g. --after boot_to_title; --after none = from boot)")
    segments = resolve_segments(after_names)

    logs = project_layout(root_dir)["logs"]
    session = os.path.abspath(args.session or os.path.join(logs, f"record-{time.strftime('%Y%m%d-%H%M%S')}"))
    os.makedirs(session, exist_ok=True)
    extra = list(extra)
    user_extra = [a for a in extra if a != "--no-skip-video"]
    savedata_mode = args.savedata_mode or "isolated"
    blank = args.blank_save or args.race == "first-event"
    if blank:
        save_dir = os.path.join(session, "savedata")
        shutil.rmtree(save_dir, ignore_errors=True)
        os.makedirs(save_dir)
        extra = extra + ["--savedata", save_dir]
        savedata_mode = "shared"
    frames_csv = os.path.join(session, "frames.csv")
    extra = extra + frame_args(extra, frames_csv, args.no_frame_counter)
    info = {"after": after_names, "race": args.race, "blank_save": blank, "attract_timeout": args.attract_timeout,
            "rand_seed": args.rand_seed, "savedata_mode": (args.savedata_mode or "isolated") if not blank else "blank",
            "no_skip_video": bool(getattr(args, "no_skip_video", False)),
            "runner_args": user_extra,
            "frame_counter": not args.no_frame_counter, "created": datetime.datetime.now().isoformat(timespec="seconds")}
    harness = NavHarness(
        target=args.target,
        headless=False,
        savedata_mode=savedata_mode,
        dump_dir=os.path.join(session, "dumps"),
        attract_timeout=args.attract_timeout,
        rand_seed=args.rand_seed,
        extra_args=extra,
        log_path=os.path.join(session, "run.log"),
    )
    print(f"[nav] Session folder: {session}", flush=True)
    # SIGTERM/SIGHUP (timeout, hold4.sh cleanup, a closed terminal) become SystemExit so run_record's `finally` still exports
    # whatever was recorded (online-52)
    # The first signal is the only one that counts: a group kill plus `timeout` forwarding delivers it twice, and a second
    # SystemExit inside the `finally` would abort the export.
    def _on_term(signum: int, frame: Any) -> None:
        for s in (signal.SIGTERM, signal.SIGHUP):
            signal.signal(s, signal.SIG_IGN)
        sys.exit(128 + signum)
    for _sig in (signal.SIGTERM, signal.SIGHUP):
        signal.signal(_sig, _on_term)
    harness.run_record(segments, session, args.save_segment, info)
    return 0


def replay_main(args: argparse.Namespace, extra: List[str]) -> int:
    root_dir = os.path.abspath(os.path.join(SCRIPT_DIR, ".."))
    session = os.path.abspath(args.session)
    with open(os.path.join(session, "session.json")) as f:
        info = json.load(f)
    prefix = resolve_segments(info.get("after", []))
    recorded = load_recipe_or_segment(os.path.join(session, info.get("segment", "segment.py")))
    if not isinstance(recorded, Segment):
        raise SystemExit("error: the session's segment file holds no Segment")
    recipe = Recipe(f"replay_{sanitize_name(os.path.basename(session))}", prefix + [recorded])
    run_extra = list(info.get("runner_args", [])) + list(extra)
    savedata_mode = info.get("savedata_mode", "isolated")
    if info.get("blank_save"):
        save_dir = os.path.join(session, "replay-savedata")
        shutil.rmtree(save_dir, ignore_errors=True)
        os.makedirs(save_dir)
        run_extra += ["--savedata", save_dir]
        savedata_mode = "shared"
    if info.get("no_skip_video"):
        run_extra.append("--no-skip-video")
    run_extra += frame_args(run_extra, os.path.join(session, "replay-frames.csv"), args.no_frame_counter)
    dump_dir = os.path.abspath(args.dump_dir or os.path.join(session, "replay-dumps"))
    harness = NavHarness(
        target="recomp",
        headless=not args.windowed,
        savedata_mode=savedata_mode,
        dump_dir=dump_dir,
        timeout_scale=args.timeout_scale,
        attract_timeout=info.get("attract_timeout", 5.0),
        rand_seed=info.get("rand_seed"),
        extra_args=run_extra,
        log_path=os.path.join(session, "replay.log"),
    )
    harness.run_recipe(recipe)
    print(f"[nav] Replay marks (kind, number, recorded frame, replay frame): {harness.replay_marks}", flush=True)
    print(f"[nav] Dumps in {dump_dir}: {len(glob.glob(os.path.join(dump_dir, '*.png')))} png", flush=True)
    return 0


def main() -> None:
    parser = argparse.ArgumentParser(description="WipEout 2048 Navigation & Testing Harness")
    parser.add_argument("--selftest", action="store_true", help="Run harness DSL self-test and exit")

    subparsers = parser.add_subparsers(dest="command")

    # run command
    run_parser = subparsers.add_parser("run", help="Execute a recipe or segment")
    run_parser.add_argument("recipe", help="Recipe name, segment name, or python file path")
    run_parser.add_argument("--target", choices=["recomp", "vita3k"], default="recomp")
    run_parser.add_argument("--vita3k-bin", help="Reference emulator binary (default: W2048_VITA3K_BIN)")
    run_parser.add_argument("--windowed", action="store_true", help="Show live SDL window")
    run_parser.add_argument("--headless", action="store_true", default=True, help="Run headless (default)")
    run_parser.add_argument("--savedata-mode", choices=["isolated", "readonly", "shared", "fresh"], default=None,
                            help="savedata: isolated (default; scratch copy of the user saves), readonly, shared, fresh (empty profile; the default for recipes that declare it)")
    run_parser.add_argument(
        "--attract-timeout",
        type=float,
        default=5.0,
        help="Attract mode timeout in seconds (default: 5.0)",
    )
    run_parser.add_argument(
        "--rand-seed",
        default=None,
        help="Randomness seed (default: 42 offline, none with --online/W2048_ONLINE; 'none' for guest clock)",
    )
    run_parser.add_argument("--dump-dir", help="Directory where screenshot dumps go")
    run_parser.add_argument("--timeout-scale", type=float, default=1.0, help="Multiply gate timeouts")
    run_parser.add_argument("--pause-at-end", action="store_true", help="Halt at end of recipe for inspection")
    run_parser.add_argument("--pause-on-gate", action="store_true", help="Halt on each gate check")
    run_parser.add_argument("--no-skip-video", action="store_true", help="Do not skip intro video")

    # record command
    rec_parser = subparsers.add_parser(
        "record", help="Replay a prefix, hand the window to the user, record the pad (keyboard + gamepad), touch and F9 jitter marks")
    rec_parser.add_argument("--after", "--prefix", dest="after", help="Comma-separated segments to replay before handoff "
                            "(e.g. boot_to_title to navigate the menus yourself; 'none' = record from boot)")
    rec_parser.add_argument("--race", choices=sorted(RACE_PRESETS), help="Prefix preset that stops at the start of a race, "
                            "before the pre-race camera pans: first-event = base-game event 1 (implies --blank-save)")
    rec_parser.add_argument("--blank-save", action="store_true", help="Start from an empty save (the first event needs one)")
    rec_parser.add_argument("--session", help="Session folder (default: build/logs/record-<time>/)")
    rec_parser.add_argument("--save-segment", help="Also write the recorded segment to this file (default: only <session>/segment.py)")
    rec_parser.add_argument("--no-frame-counter", action="store_true", help="Do not pass --frame-counter / --frame-log")
    rec_parser.add_argument("--target", choices=["recomp", "vita3k"], default="recomp")
    rec_parser.add_argument("--vita3k-bin", help="Reference emulator binary (default: W2048_VITA3K_BIN)")
    rec_parser.add_argument("--savedata-mode", choices=["isolated", "readonly", "shared", "fresh"], default=None,
                            help="savedata: isolated (default; scratch copy of the user saves), readonly, shared, fresh (empty profile; the default for recipes that declare it)")
    rec_parser.add_argument(
        "--attract-timeout",
        type=float,
        default=5.0,
        help="Attract mode timeout in seconds (default: 5.0)",
    )
    rec_parser.add_argument(
        "--rand-seed",
        default=None,
        help="Randomness seed (default: 42 offline, none with --online/W2048_ONLINE; 'none' for guest clock)",
    )
    rec_parser.add_argument("--no-skip-video", action="store_true", help="Do not skip intro video")

    # replay command
    rep_parser = subparsers.add_parser("replay", help="Replay a recorded session folder (prefix + segment), dumping around the marks")
    rep_parser.add_argument("session", help="Session folder written by `nav.py record`")
    rep_parser.add_argument("--dump-dir", help="Where the dumps go (default: <session>/replay-dumps)")
    rep_parser.add_argument("--windowed", action="store_true", help="Show the live SDL window (default headless)")
    rep_parser.add_argument("--timeout-scale", type=float, default=1.0, help="Multiply gate timeouts")
    rep_parser.add_argument("--no-frame-counter", action="store_true", help="Do not pass --frame-counter / --frame-log")

    # convert command
    conv_parser = subparsers.add_parser("convert", help="Convert legacy .nav to Python Segment")
    conv_parser.add_argument("nav_file", help="Path to .nav file")
    conv_parser.add_argument("out_py", help="Output python segment file")

    # list command
    subparsers.add_parser("list", help="List available recipes and segments")

    args, extra = parser.parse_known_args()
    if getattr(args, "vita3k_bin", None):
        os.environ["W2048_VITA3K_BIN"] = args.vita3k_bin
    if getattr(args, "no_skip_video", False) and "--no-skip-video" not in extra:
        extra.append("--no-skip-video")

    if args.selftest:
        selftest()
        sys.exit(0)

    if args.command == "convert":
        convert_legacy_nav(args.nav_file, args.out_py)
        sys.exit(0)

    if args.command == "list":
        print("Available recipes:")
        for r in glob.glob(os.path.join(NAV_DIR, "recipes", "*.py")):
            if not os.path.basename(r).startswith("__"):
                print(f"  {os.path.splitext(os.path.basename(r))[0]}")
        print("\nAvailable segments:")
        for s in glob.glob(os.path.join(NAV_DIR, "segments", "*.py")):
            if not os.path.basename(s).startswith("__"):
                print(f"  {os.path.splitext(os.path.basename(s))[0]}")
        sys.exit(0)

    if args.command == "record":
        sys.exit(record_main(args, extra))

    if args.command == "replay":
        sys.exit(replay_main(args, extra))

    if args.command == "run":
        target_obj = load_recipe_or_segment(args.recipe)
        if isinstance(target_obj, Segment):
            recipe = Recipe(target_obj.name, [target_obj])
        else:
            recipe = target_obj

        is_headless = not args.windowed
        harness = NavHarness(
            target=args.target,
            headless=is_headless,
            savedata_mode=args.savedata_mode or getattr(recipe, "savedata_default", None) or "isolated",
            dump_dir=args.dump_dir,
            timeout_scale=args.timeout_scale,
            pause_at_end=args.pause_at_end,
            pause_on_gate=args.pause_on_gate,
            attract_timeout=args.attract_timeout,
            rand_seed=args.rand_seed,
            extra_args=extra,
        )
        harness.run_recipe(recipe)
        sys.exit(0)

    parser.print_help()


if __name__ == "__main__":
    main()
