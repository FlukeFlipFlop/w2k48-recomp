# Composable navigation and testing harness (`tools/nav.py`)

Design and phased implementation plan for a deterministic, composable navigation and testing
framework replacing the fixed-frame `run-navigation.sh` + `.nav` setup (both since removed).

**Status 2026-11-02: Phase 1 implemented and verified.** The lockstep control socket protocol
(`src/renderer/include/port/nav_protocol.h`), runtime pause/telemetry hooks (`thread.c`, `fios.c`,
`gxm.c`, `gxm_live.c`), Python DSL (`tools/navigation/nav_dsl.py`), CLI harness (`tools/nav.py`),
and converted/composable segments and recipes are in place. Offline selftest (`tools/nav.py --selftest`)
and live runner navigation pass cleanly. All 18 unit tests in `make test` are green. Phase 2 (Vita3K
integration) remains planned.

- **Phase 1**: Recomp runtime + live renderer (`w2048-recomp-live`) lockstep control socket,
  Python DSL (`tools/nav.py`, `tools/navigation/`), reusable segments, deterministic state
  gates with timeouts, and replay-to-interactive recording handoff.
- **Phase 2**: Vita3K integration (`--target vita3k` / `--target both`) sharing the same
  `W2048_NAV_SOCK` protocol for automated A/B navigation and race-frame differentials.

---

## Why the legacy `.nav` setup is brittle

Four root causes in `src/renderer/src/port_live.cpp` and `src/runtime/`:

1. **Boot-absolute frame numbers (`44@1253-1259`)**: `W2048_LIVE_INPUT_PUSHKEYS` and
   `W2048_LIVE_INPUT_PUSHCLICK` are keyed to `tally.frames` since boot. Changing
   `--attract-timeout`, modifying a prefix, or chaining two segments shifts every subsequent frame
   number, making segments impossible to reuse without manual frame arithmetic.
2. **Host-clock drift during loads (GUARDRAILS 59, 64)**: `w2048-recomp-live` defaults to
   `realtime_vblank = 1` (host `CLOCK_MONOTONIC`). Shader compilation or host load causes preload
   duration to vary by hundreds of frames between runs, so fixed-frame inputs land while a screen
   is still loading and get dropped (worked around in `race-tower-2048-event1.nav` by spamming
   confirm presses at frames 2900, 3200, 3500, 3800, 4100).
3. **No synchronization or state gates**: `run-navigation.sh` passed environment variables
   at startup and cannot pause execution at a frame boundary, query engine state, or fail early
   with a timeout when a transition does not happen.
4. **Manual log parsing and static array caps**: `W2048_LIVE_INPUT_TRACE=1` prints absolute frame
   numbers to `stderr` (`click 608,367@2319-2327`), and static C arrays (`PUSH_KEY_MAX = 32`,
   `PUSH_CLICK_MAX = 32`, `RECORDED_INPUT_MAX = 64`) cap recipe length.

---

## Architecture

A two-part system connected by a local UNIX domain socket (`W2048_NAV_SOCK`):

1. **Frame-boundary control seam (`w2048_live_frame`)**:
   - Because the guest scheduler, HLE layer, and live submission all run on a single cooperative
     host thread, pausing inside `w2048_live_frame()` (`src/renderer/src/port_live.cpp`)
     cleanly pauses all guest execution between frames.
   - `guest_clock_pause()` / `guest_clock_resume()` in `src/runtime/thread.c` subtract any
     wall-clock time spent waiting on the control socket from `host_microseconds()`, preventing
     guest clock drift even when `realtime_vblank = 1`.
   - Batch stepping (`{"cmd": "step", "frames": N}`) lets the binary run at full native speed
     between inputs or gate checks when frame-by-frame inspection is not needed.
2. **Python controller, DSL, and CLI (`tools/nav.py` + `tools/navigation/`)**:
   - Evaluates state gates and timeouts, injects relative inputs, orchestrates replay prefixes
     followed by interactive user handoff, and writes recorded segments directly to Python/JSON
     files.

### Observable engine states at each frame boundary

| State field | Source in runtime | What it detects |
|---|---|---|
| `frame` / `guest_us` / `vblanks` | `tally.frames`, `guest_time_us()`, `guest_vblank_count()` | Relative presented-frame delays (`wait_frames(30)`) or guest-clock delays (`wait_ms(500)`) |
| `draws` / `scene_3d` | `frame_draws` (`gxm.c`), `0x41000000` (`U2F10F10F10`) scene target | Whether the 3D world renderer is active (`draws >= 200` and `scene_3d == 1`) vs 2D UI (`draws ~ 35-95`) |
| `race` (`mode_id`, `mode_name`, `track`, `race_name`, `reversed`) | `fios.c:note_race_start` (`0x8153fd24`, `0x81965b58`, `0x8153fe00`) | Whether a race mode object is initialized, which track is loaded (`"tower"`, `"altima"`, etc.), or whether the game has returned to frontend (`mode_id == 0`) |
| `fios_recent` | Ring buffer in `fios_fh_open` (`fios.c`) | File-open milestones in recomp (e.g., `TrackProfiles/*_Profile.xml`, `environments/*/track.audio`, `SaveIcon.png`) |
| `pad_polls` | `ctrl_reads` (`hle.c`) | Whether the frontend is actively polling `sceCtrlReadBufferPositive` |
| `mem_u32` / `mem_str` | Direct read from `c->mem + addr` | Arbitrary guest memory assertions or screen registry inspection (`0x816c8ecc` / `0x816c90cc`) |

### What "one frame" means (30 fps game frame vs 60 Hz vblank)

As established in [`docs/notes/frame-pacing.md`](frame-pacing.md) and [`docs/notes/a12-timing.md`](a12-timing.md):
- The game's render/update thread (`FUN_8103ec86`) submits one display-queue entry per rendered
  game frame (`sceGxmDisplayQueueAddEntry` -> `gxm_live_frame()` -> `w2048_live_frame()`).
- In the game's default presentation mode 1 (`*0x8152a9b8 == 1`; a 01.00 address - in 01.04 it is inside the GXP at 0x8152a90c, ANOM-075, and the 01.04 global is not identified; `FUN_812ec27a` is likewise 01.00), the display-queue callback
  (`FUN_812ec27a`) waits for **two 60 Hz vblanks per presented frame** (one in its `sceDisplayGetVcount`
  spin and one in `sceDisplayWaitSetFrameBuf`), giving the official **30 fps** (`33,334 us` per
  rendered frame).
- Because the control socket hooks `w2048_live_frame()` (i.e. `sceGxmDisplayQueueAddEntry` /
  `CommandOpcode::NewFrame`), **1 step in the harness is always 1 rendered game frame**, regardless
  of whether the game is running at 30 fps (2 vblanks/frame) or overridden to 60 fps (1 vblank/frame)!
- Both `frame` (rendered game frames presented) and `vblanks` (60 Hz display ticks) are reported in
  the frame telemetry so recipes can step by exact rendered game frames (`step 1`) or wait by
  guest clock (`wait_ms(1000)`).

---

## Dump-and-halt inspection (`Gate.checkpoint` / single-frame stepping)

**Interactive only.** A halt waits for commands on stdin. A run without a terminal (a delegated agent, a script)
stays frozen at the halt frame until its `timeout`, and the stall watchdog then prints `STALL DETECTED` every few
seconds - that is the halt, not a hang (task-88, 2026-11-21). Unattended recipes end with a plain `Capture.dump`.

To validate navigation or inspect rendering mid-recipe without losing the run:

1. **In a recipe (`Gate.checkpoint`) or CLI (`--pause-at-end` / `--pause-on-gate`)**:
   ```python
   Capture.dump_and_halt("campaign_grid_check", frames=3)
   ```
   - Dumps 1 (or `N` consecutive) presented frames as PNGs (`<out_dir>/campaign_grid_check.frame1420.png`),
     prints the image paths + pixel summary (`non-black %`, `draws`, `track`, `mode_id`) to the
     terminal, and **halts the guest at that exact frame boundary** (with `guest_clock_pause()`
     engaged so 0 us of guest time elapses while halted).
2. **Interactive inspection prompt while halted**:
   While halted at a checkpoint, the operator (or an automated caller) can enter commands at the
   `nav>` prompt (or press hotkeys in the SDL window):
   - `s` / `step [N]` (or `Space` in SDL window): advance **1 rendered game frame** (or `N` frames),
     optionally dumping each stepped frame (`step 5 --dump`).
   - `d [name]`: dump the current frame to PNG and print its path.
   - `i` / `info`: print current guest telemetry (`frame`, `vblanks`, `guest_us`, `draws`,
     `scene_3d`, `race`, recent FIOS opens).
   - `press <btn>` / `tap <x> <y>`: inject an ad-hoc button press or touch and step to see its effect.
   - `r` / `record`: switch into interactive recording mode from this frame onwards.
   - `c` / `continue`: resume recipe execution from the next step.
   - `q` / `abort`: fail/stop the run immediately.

---

## Composable segments and recipe DSL

Navigation is split into reusable segments in `tools/navigation/segments/` and composed into
recipes in `tools/navigation/recipes/`.

```python
from nav_dsl import Segment, Gate, Key, Touch

# Reusable segment: from boot to TitleScreen ready for input
boot_to_title = Segment("boot_to_title", [
    Gate.wait_for(draws_min=30, pad_polling=True, timeout_frames=1800),
    Gate.wait_frames(30),
])

# Reusable segment: TitleScreen -> GameModeChoice -> Campaign grid
title_to_campaign = Segment("title_to_campaign", [
    Key.press("cross", hold_frames=6),
    Gate.wait_frames(90),
    Touch.tap(260, 220, hold_frames=8),
    Gate.wait_frames(150),
])

# Reusable segment: Launch selected event and wait for 3D race rendering
start_event_and_wait_race = Segment("start_event_and_wait_race", [
    Touch.tap(888, 495, hold_frames=8),
    Gate.repeat_until(
        action=Key.press("cross", hold_frames=8, interval_frames=90),
        condition=Gate.cond(race_active=True, scene_3d=True, draws_min=200),
        timeout_frames=2400,
    ),
])
```

- **Gates with timeouts**: Every `Gate.wait_for(...)` and `Gate.repeat_until(...)` requires a
  `timeout_frames` (or `timeout_ms`). If the condition is not met before the deadline, `nav.py`
  fails deterministically with a diagnostic report (which gate timed out, current `draws`,
  `mode_id`, `track`, recent FIOS opens) and dumps a failure screenshot PNG.

---

## Interactive handoff and segment recording

To record a new interaction starting after an existing sequence of segments:

```sh
python3 tools/nav.py record \
    --after boot_to_title,title_to_campaign \
    --save-segment tools/navigation/segments/select_sol_event.py
```

1. **Replay prefix**: `nav.py` launches `w2048-recomp-live` and executes `boot_to_title` +
   `title_to_campaign`. If started with `--headless`, the control socket sends `show_window`
   (`SDL_ShowWindow` + `SDL_RaiseWindow`) at the moment of handoff so the window appears right
   when user input is needed.
2. **Interactive handoff**: The window title updates to show recording status (`F9` jitter mark, `F8` checkpoint, `F10` to finish and save). User keyboard/controller presses and mouse
   taps are streamed back over `W2048_NAV_SOCK` with **relative frame offsets** since the handoff
   (or previous input), rather than absolute boot frames.
3. **Segment export**: Pressing `F10` (or closing the window) writes the new `Segment(...)` file
   with named buttons (`"cross"`, `"up"`, `Touch.tap(x, y)`) ready to be reused in any recipe.
   (Since task-112 a recording exports the whole pad state, `Pad.set(buttons, lx, ly, rx, ry)`, not
   `Key.down/up`; see the next section. F9 is no longer the checkpoint: it is the jitter mark.)

---

## Recording a race with jitter marks (task-112, ANOM-091)

For a hand-played race where the user presses a key whenever the ship or camera jitters, and a scripted run then
reproduces the inputs and dumps the frames around each mark.

**Record** (from the repository root, a window opens at the start of the first base-game event's race, before the
pre-race camera pans):

```sh
python3 tools/nav.py record --race first-event --attract-timeout 5 --rand-seed 43 [--session DIR] [--res-scale 2 ...]
```

- `--race first-event` = `boot_to_title, menu_nav_event_selection, menu_first_event_start` on a **blank save**
  (`<session>/savedata/`, created empty; the first event needs one). To navigate the menus yourself use
  `--after boot_to_title` (add `--blank-save` for an empty save); `--after a,b,c` takes any segments/recipes.
  Unknown flags go to the live binary. `--no-frame-counter` drops `--frame-counter`/`--frame-log` (on by default).
- Keys in the window: **F9 = jitter mark** (records the frame and the host time, halts nothing), **F8 = checkpoint**
  (what F9 used to be; on replay it dumps and halts at the `nav>` prompt, so an unattended replay hangs on it - do not
  use it for a race), **F10 = save and exit** (closing the window also exports). Keyboard (arrows, Space, X/Z, Q/E, ...
  see `port_live.cpp`) and gamepad (buttons and both sticks) are recorded as what the guest reads; mouse taps/drags
  are recorded as touch. A focus loss clears the held keys (`live: window focus lost at frame N` in run.log): stay
  in the window while recording.
- Session folder (default `build/logs/record-<time>/`):

| File | Content |
|---|---|
| `segment.py` | the recorded `Segment` (`Pad.set`, `Touch.*`, `Mark.jitter`, `Capture.dump`, `Gate.wait_until(<frames since the segment started>)`); frames relative to the handoff; replayable by `nav.py run` |
| `inputs.csv` | `frame,buttons_hex,lx,ly,rx,ry,nav_frame`: one row per change of the pad state (buttons differ, or an axis moved by more than 3 of 255 from the last row, or returned to 128), no cap on the count. `frame` is the presented-frame counter (the on-screen number, as in frames.csv), `nav_frame` the harness's frame base (about 2 ahead of `frame` in async mode) |
| `marks.csv` | `frame,type,number,host_ns,wall_time,nav_frame` per F9 (`jitter`) / F8 (`checkpoint`); `host_ns` is CLOCK_MONOTONIC, the same clock as frames.csv `host_ns` |
| `frames.csv` | the frame log of task-111 (`frame,guest_us,host_ns,vblanks,dt_us`) for the whole run, prefix included |
| `run.log` | the runner's stdout and stderr (teed to the terminal as well) |
| `session.json` | prefix, blank save, seeds, runner flags, handoff frame, end frame, counts |
| `dumps/` | gate-failure dumps of the prefix, if any |

**Replay** (prefix + `segment.py`, same gates, `--frame-counter` and `--frame-log <session>/replay-frames.csv`, run log
`<session>/replay.log`, on a fresh blank save `<session>/replay-savedata/`):

```sh
python3 tools/nav.py replay <session dir> [--dump-dir D] [--windowed] [--timeout-scale N]
```

Dumps go to `<session>/replay-dumps/` (or `--dump-dir`) as PNGs: for each jitter mark N the frames mark-30 .. mark+10, one
dump per frame, named `jitterN_m30 ... jitterN_p10` plus `.frame<replay frame>`; where two windows overlap a frame is
dumped once. The end of the run prints `Replay marks (kind, number, recorded frame, replay frame)`. A dump is the game's
render target (960x544, as for every nav.py dump), so it carries no on-screen frame counter; the number is in the file
name and in `replay-frames.csv`. PPM swapchain dumps are deleted after conversion (`NAV_KEEP_PPM=1` keeps them). Since task-116 (ANOM-096) the `dump_frame`
command writes only the swapchain slot of the last present (`<name>.swapN.ppm`; the renderer records the index just before
`swap_window`, `port::last_presented_swapchain_index`), so the PNG is the presented frame; earlier dumps took slot 3 always
and two frames in three were repeats.
`nav.py run <session>/segment.py` also works but has no prefix, frame counter or blank save.

**Fidelity limits.** The replay reproduces the pad state at the harness frame it was sampled at (a boundary-F sample is sent
from boundary F-1, so within one frame), relative to the handoff. Live timing varies (guest `dt`, load times), so the race
state at a given frame differs a little between runs and the handoff frame moves by a few frames (recorded handoff 3029,
replay's 3024 in the verification runs). The segment waits with `Gate.wait_until(N)` (telemetry frames since the segment's
start), not `Gate.wait_frames`: a runner step is one callback and the telemetry frame advances by a little less than one per
step, which made the first live replay (built from `wait_frames`) lag the recording by 5, 11 and 21 frames at the three
marks; `wait_until` removes that drift. **The live replays ran the `wait_frames` version; the `wait_until` change is verified by
`--selftest` only (a mock whose steps lose frames) - run one replay to confirm.** Two replays of the same session agreed exactly.
A recorded run that hit a wall because of a 1-frame difference will not hit it the same way: compare the dumps
by what is on screen, not by frame number. The two pre-race camera pans are time-driven and replay faithfully.
Analog sticks are replayed as injected values (`lx != 128` etc. override the live pad).

Verified with synthetic input only (no hand-played race, no gamepad here): SDL key events pushed with
`W2048_LIVE_INPUT_PUSHKEYS` through the real SDL path (`e` held, `left` pulse, scancode 66 = F9 marks, 67 = F10), recorded
in 3 live runs and replayed in 2; the stick/deadband path is exercised only by `nav.py --selftest` (the C++ side is a
plain comparison in `NavController::record_pad_state`).

---

## Concerns, pitfalls, and mitigations

1. **Touch coordinate space (`960x544` vs `1920x1088`) and `SceSystemGesture` tap rules**:
   - *Pitfall*: `sceTouchRead` uses `1920x1088` panel coordinates (`2x` the `960x544` window), and
     `SceSystemGesture` (`hle.c`) only generates a `TAP` event on the **release** frame
     (`pressed -> released` with `< 40 px` movement), replacing its events on each update.
   - *Mitigation*: Standardize `Touch.tap(x, y)` in `nav_dsl` on `960x544` display coordinates
     (matching dumped screenshot pixel coordinates), enforce `hold_frames >= 6` by default, and
     inject directly into the live touch state so headless runs do not depend on SDL window focus.
2. **Rising-edge (`0 -> 1`) requirement on screen transitions**:
   - *Pitfall*: Holding a button continuously across a screen transition does nothing because the
     frontend requires a `0 -> 1` edge after the new screen begins polling (`2026-10-title-screen-render.md`).
   - *Mitigation*: Every `Key.press()` includes a release cooldown (`buttons = 0` for `>= 4`
     frames), and `Gate.repeat_until()` alternates clean press/release pulses.
3. **FIOS path visibility on Vita3K vs recomp (GUARDRAILS 25)**:
   - *Pitfall*: Recomp HLEs `sceFiosFHOpenSync` and sees inner asset paths (`TrackProfiles/...`,
     `track.audio`). Vita3K runs `libfios2.suprx` in guest ARM code and only opens the outer
     `.psarc` via `sceIoOpen`, so inner FIOS path triggers do not fire on Vita3K.
   - *Mitigation*: Guest memory globals (`0x8153fd24` `mode_id`, `0x81965b58` `mode_object`,
     `0x8153fe00` `race_descriptor`) and per-frame `draws` are identical in both recomp and
     Vita3K. Use guest memory + draw count + target format as the primary gate conditions, with
     `fios_opened` as an optional recomp-side hint.
4. **Save-data mutation across runs**:
   - *Pitfall*: Selecting campaign events or entering a race modifies `savedata0:/-AUTO-/DATA.BIN`,
     changing the default state for subsequent runs.
   - *Mitigation*: `nav.py` supports `--savedata-mode isolated|readonly|shared|fresh` (default: `isolated`, a temporary
     copy per run of the user's saves, taken from `$W2048_SAVEDATA_DIR`, else `$XDG_DATA_HOME/w2k48-recomp/savedata`
     (`~/.local/share/...`), like `w2048_savedata_dir()`; the old in-tree paths only as a logged fallback). `fresh` passes
     `--savedata` an empty scratch dir (a brand-new profile) and is the default of recipes that set
     `Recipe(..., savedata_default="fresh")` (the first-event recipes). An explicit `--savedata-mode` always wins; a set
     `W2048_SAVEDATA_DIR` does not override a mode that passes `--savedata` (one log line says so). Scratch dirs are removed at exit.

---

## Implementation phases

### Phase 1: Recomp runtime, live port, and Python framework

1. **Protocol header (`src/renderer/include/port/nav_protocol.h`)**:
   - Header-only UNIX domain socket (`W2048_NAV_SOCK`) line protocol for frame telemetry and
     commands (`step`, `input`, `dump_frame`, `capture`, `show_window`, `handoff`, `quit`).
   - Screen changes (2026-11-08): a `step` of N frames is answered by one `frame` reply, so a
     screen that appears and disappears inside the step used to be invisible. For every frame
     inside a step that is not the last, if `screen` differs from the previous frame's, the runner
     writes `{"event":"screen_change","from":A,"to":B,"frame":F}` before the reply (F is the frame
     the new screen was first seen at; no extra round trips). `NavRunner.step()` logs each as
     `[nav] Screen change: 'A' -> 'B' (Frame F)` and compares the final reply against the last
     screen it logged. Frames match the flight log `scr=` transitions exactly. Recording mode
     sends a `frame` per frame and is unchanged.
2. **Runtime hooks (`src/runtime/`)**:
   - `thread.h` / `thread.c`: `guest_clock_pause()` and `guest_clock_resume()` so socket wait
     time is subtracted from `host_microseconds()`.
   - `fios.h` / `fios.c`: `fios_get_nav_state(FiosNavState*)` exposing `mode_id`, `mode_name`,
     `track_name`, `race_name`, `reversed`, and a small ring buffer of recent FIOS opens.
   - `gxm_live.h`, `gxm_live.c`, `gxm.c`: pass `frame_draws`, 3D scene target flag (`0x41000000`),
     `guest_time_us()`, and `ctrl_reads` into `gxm_live_frame()`.
3. **Live renderer (`src/renderer/src/port_live.cpp`)**:
   - Hook `nav_protocol.h` inside `w2048_live_frame()`.
   - Support direct programmatic button/key/touch state injection without static 32-entry limits,
     while preserving legacy `W2048_LIVE_INPUT_*` environment variables.
   - Support `show_window` (`SDL_ShowWindow` / `SDL_RaiseWindow`), on-demand PNG frame dumps, and
     `F8`/`F9`/`F10` interactive recording hotkeys (F9 = jitter mark since task-112).
   - Rebuild `librenderer_port.a` (`cmake --build build/renderer`) before `make -j4 LIVE=1`
     (GUARDRAILS 55).
4. **Python CLI and segments (`tools/nav.py` & `tools/navigation/`)**:
   - Implement `tools/navigation/nav_dsl.py` (`Segment`, `Recipe`, `Gate`, `Key`, `Touch`,
     `Capture`).
   - Implement `tools/nav.py` (`run`, `record`, `list`, `convert`, `--selftest`).
   - Convert `attract-exit-race-exit.nav`, `attract-mode-reenter.nav`, and
     `race-tower-2048-event1.nav` into reusable segments and recipes.

### Phase 2: Vita3K backend (`--target vita3k` / `--target both`)

1. **Renderer frame boundary (`Vita3K/vita3k/renderer/src/batch.cpp`)**:
   - At `CommandOpcode::NewFrame`, connect to `W2048_NAV_SOCK` via `nav_protocol.h`, report
     `frames_seen`, `race_frame_draws`, and guest memory state from `mem.memory.get()`
     (`0x8153fd24`, `0x81965b58`, `0x8153fe00`), and support on-demand `dump_frame_images` and
     `W2048_CAPTURE`.
2. **Pad and touch injection (`Vita3K/vita3k/ctrl/src/ctrl.cpp` & `touch/src/touch.cpp`)**:
   - In `retrieve_ctrl_data()`, OR active `nav_protocol` buttons/axes into the pad state.
   - In `touch_vsync_update()`, inject active `nav_protocol` front-panel touches (`x * 2`,
     `y * 2`) directly into `SceTouchData` regardless of `ts.renderer_focused`, enabling headless
     SDL touch and button driving in Vita3K.
3. **Differential runner in `tools/nav.py`**:
   - Add `--target vita3k` and `--target both` to drive both binaries through the same recipe and
     compare captures/frames at the target gate.


## Touch drags (task-79, 2026-11-20)

- `Touch.down(x, y)`, then `Touch.move(x, y)` steps with `Gate.wait_frames(n)` between them, then
  `Touch.up(x, y)`: a drag. `move` re-sends the held touch at the new position through the same
  injection as `down` (the nav controller's touch state, not SDL events).
- The recorder (`nav.py record`) writes `Touch.move(x, y)` lines: the live binary's SDL mouse-motion
  handler records one `touch_move` sample per frame while the button is held (`port_live.cpp`,
  `poll_live_events`). Not exercised by a human recording in task-79; the DSL and the nav.py
  parsing were checked by running `Touch.move` against a stub controller and `py_compile`.
- The event-grid pan needs a **diagonal** path. The frontend's drag consumer (`FUN_8122e126`, the
  drag recognizer at offset 0x2b80 of its object) discards a non-END drag event whose `deltaVector.x` or `.y`
  is 0. A purely horizontal drag is ignored by the game. Recipe: `recipe_fury_event_grid_drag`
  (segment `menu_fury_event_grid_drag`: ~300 px left, ~120 px down over ~33 frames; captures before
  and after).
- The runtime side: `sceSystemGestureUpdateTouchRecognizer` generates DRAG events (BEGIN once the
  finger is >4 panel px from the press, ACTIVE each update with the move since the previous update,
  END on release, one eventID per drag). Before task-79 only TAP existed, so no drag ever reached the
  game. See docs/notes/hle-abi.md (SceSystemGesture) and `src/runtime/tests/test_gesture.c`.

## Base-game first event, new save (task-86, 2026-11-21)

`recipe_first_event_race_start` = `boot_to_title` + `menu_nav_event_selection` (restored from `d42c794^`, with the Cross
at the title now `repeat_until(screen=GameModeChoice)`: a Cross pressed too soon is ignored and the attract race then
starts) + `menu_first_event_start` + `race_start_burst` (race visible -> `NAV_PRE_BURST_WAIT` 60 frames -> `NAV_BURST_FRAMES` 130
dumps -> halt). Verified: reaches Event 1 (tower) with draws ~959 in about 3700 nav frames.

- **Blank save.** The `isolated` mode copies the user's progress, so the SPTutorial gate would not appear. The first-event
  recipes default to `--savedata-mode fresh` (empty scratch profile); otherwise `--savedata-mode shared` with
  `W2048_SAVEDATA_DIR=<empty dir>` also works. Do not pass
  `--savedata <dir>` to nav.py: argparse prefix-matches it to `--savedata-mode`.
- Graphics flags as env (`W2048_RES_SCALE=2 W2048_ANISO=2`) and `--target-fps 120` (an unknown option, passed through to the
  binary). With trace switches that slow the title, add `--attract-timeout 60`.
- Command: `W2048_SAVEDATA_DIR=$PWD/blankdir W2048_RES_SCALE=2 W2048_ANISO=2 timeout -k 10 900 python3 tools/nav.py run
  recipe_first_event_race_start --windowed --savedata-mode shared --attract-timeout 60 --rand-seed 43 --dump-dir DIR --target-fps 120 </dev/null`.
- `recipe_race_first_event_complete.py` imports `menu_nav_event_selection` again and loads.
