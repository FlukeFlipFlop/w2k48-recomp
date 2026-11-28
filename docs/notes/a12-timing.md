# A12: does the engine tolerate 120 Hz? (timing experiment in Vita3K)

**Answer, as far as this machine can measure it: the engine's frame loop and its time accounting
follow the display and stay coherent at 120 Hz — with the emulated display at 120 Hz the same
build and the same guest code present exactly twice as often (60.0 -> 120.0 presents/s), the
engine's own measured frame period halves (16.66 ms -> 8.34 ms) and nothing clamps, stalls or
errors over minutes of running.** The other half of A12 — *game* time against wall time, which
needs a lap: a race clock, animation or physics — **could not be measured here**, and
[What blocks the game-time half](#what-blocks-the-game-time-half) states exactly what it needs
and why every route available on this machine is closed. Nothing below is estimated: every number
is from the CSV/ logs listed in [Files](#files-and-artefacts).

**Correction (2026-10-18):** the mode 0 rows below are the harness's override, not the game's
default. A Vita3K write watch confirms the unmodified emulator writes `0x8152a9b8` to 1 at
`0x812ec126` (return address `0x810374d9` inside `FUN_81037460`) (APP_VER 01.00 addresses, from a Vita3K watch. In 01.04, 0x8152a9b8 is inside the GXP at 0x8152a90c (ANOM-075); the 01.04 global is not identified.). With the SDK/Vita3K display
semantics mode 1 costs two vblanks per frame; a paced runtime run measures 33.334 ms/frame, i.e.
30 presents/s at a 60 Hz display. Do not treat 16.66 ms as the shipped frame period (ANOM-009).
A direct present-rate sample of the unmodified emulator would close the last gap.

Two findings from getting there are worth keeping on their own:

1. **Forcing the engine's display-queue callback into mode 3 (the review's "no vblank wait")
   does not make the guest run faster than 60 Hz** — not on a 60 Hz display, and not with the
   emulator's swapchain made Immediate. The guest's *frame tick* is the display tick, so the lever
   that matters is the emulated display rate, not the callback's presentation mode.
2. **Vita3K's swapchain ignores the `v-sync` setting** and prefers mailbox > fifo_relaxed > fifo
   (`renderer/src/vulkan/screen_renderer.cpp`), which on this NVIDIA/X11 setup picks **Fifo**. Any
   existing Vita3K measurement of this game — including the earlier "226 frames presented" runs of
   the Debug build — was therefore locked to the display's 60 Hz, whatever the guest asked for.

## What A12 asks

the 2026-10-15 review / PLAN Phase 2: decide whether 60/120 Hz is achievable *before* building on it.
The deciding experiment is "game time against wall time at 60 Hz and (effectively) uncapped",
because the engine's time base is a measured 64-bit µs delta
([docs/notes/frame-pacing.md](frame-pacing.md)) and the open questions are (a) whether the *consumers*
of that delta scale by it or silently assume ~16.7 ms (animation, physics, audio), and (b) whether
anything clamps or reacts badly to sub-16 ms frames. This note covers the pacing half and the
blocker on the consumer half.

## Method

**Build.** `cmake --build Vita3K/build/linux-ninja-clang --config Release -j2` (the tree is Ninja
Multi-Config; only `bin/Debug/Vita3K` existed). Result: `bin/Release/Vita3K`, `Vita3K v0.2.1
4182-53b9cdd2`, `Present mode: Immediate`, NVIDIA GTX 1080. Log `<scratch>/a12/build-release.log`.

**Two experiment-only changes** to the Vita3K tree, both in files that are *not* tracked by git
(`git status` stays clean), both commented in place and revertible by deleting the marked block:

- (task-116, 2026-11-22: the live port no longer forces Immediate by default; it needs `W2048_V3K_IMMEDIATE_PRESENT=1` or `W2048_NO_FRAME_LIMIT=1`, as this experiment does.)
- `vita3k/renderer/src/vulkan/screen_renderer.cpp`: forces `vk::PresentModeKHR::eImmediate` (since 2026-11-09 only with `W2048_V3K_IMMEDIATE_PRESENT=1`; stock otherwise - task-55)
  instead of the preference loop that picks Fifo here. Without it every present is throttled to the
  display refresh and nothing can exceed 60 Hz.
- `vita3k/display/src/display.cpp`: the emulated display's refresh rate was hardcoded to
  `TARGET_FPS = 60`; it now reads `VITA3K_A12_HZ` (default 60, unchanged). This is **the A12
  lever**: it is what the guest's vblank waits (`sceDisplayWaitSetFrameBuf`, the mode-1 spin on
  `sceDisplayGetVcount`) and the engine's frame tick are paced against, so it is how a 120 Hz
  display is emulated at all.

**Guest measurement, without patching the emulator's guest path.** `<scratch>/a12/a12_run.py` *spawns*
Vita3K, so it is the parent process and can read and write the guest's memory through
`/proc/<pid>/mem` (yama `ptrace_scope = 1` allows the parent; no gdbstub, which would stop the VM).
Vita3K maps the whole 4 GiB guest space at `mmap(1 << 34)` and indexes it directly
(`mem/src/mem.cpp`), so guest `0x81967A00` is at `guest_base + 0x81967A00`; the harness locates
`guest_base` by checking `0x813F2108` (module info, APP_VER 01.00; 01.04 has it at `0x813F4250`) against the decrypted ELF's own bytes. It
samples at 200 Hz (all addresses in this table are APP_VER 01.00, from the installed Vita3K app; none was re-checked on 01.04):

| guest address | what it is |
|---|---|
| `0x819679F8` (u64) | presents: bumped once per `FUN_812ebf70`, i.e. per display-queue entry — the *ground truth* frame rate |
| `0x81967A00` (f32) | the callback's own frame delta in seconds: end of the previous callback -> start of this one |
| `0x81967A04` (f32) | the callback's 4-frame average fps |
| `0x81967A0C` (f32) | the callback's 4-frame average time spent inside SetFrameBuf/WaitSetFrameBuf |
| `0x8152A9B8` (u32) | the presentation mode the callback switches on (`FUN_812ebf70` puts it in the descriptor's 5th word; the engine's init writes 0, and reads back always matched what the harness wrote, so nothing rewrites it). 01.00 address; in 01.04 it is inside the GXP at 0x8152a90c (ANOM-075), the 01.04 global is not identified |

So the **engine's own frame period is `dt + work`** (the vblank wait sits in `work` in the game's
default mode 0), and `presents/s` is the independent check. Reporting `dt` alone is misleading —
that was the first thing the data taught.

**Runs.** 150-180 s each, phases of 30 s alternating the guest's presentation mode (0 = the game's
default, `SCE_DISPLAY_SETBUF_NEXTFRAME` + `sceDisplayWaitSetFrameBuf`; 3 = the review's
"no vblank wait", `SCE_DISPLAY_SETBUF_IMMEDIATE`), so each mode saw the same stretch of the game
(boot -> loading -> title). The first 30 s of every run is boot and reads low; the steady-state
windows are the meaningful ones.

## Results

Same binary, same guest code, only `VITA3K_A12_HZ` differs (per-sample means; `<scratch>/a12/analyze.py`):

| emulated display | guest mode | presents/s | engine frame period (`dt+work`) | dt | work |
|---|---|---|---|---|---|
| 60 Hz | 0 (game default) | 60.0 | **16.66 ms** | 1.6-2.5 ms | 14.1-15.2 ms |
| 60 Hz | 3 (no vblank wait) | 59.9-62.7 | 16.2-16.3 ms | 16.2-16.3 ms | 0.02-0.03 ms |
| 120 Hz | 0 (game default) | **120.0** | **8.34 ms** | 1.3-1.4 ms | 6.9-7.0 ms |
| 120 Hz | 3 (no vblank wait) | **119.8-120.1** | **8.19-8.57 ms** | 8.18-8.54 ms | 0.01-0.02 ms |
| 240 Hz | 0 (game default) | 201.5 | 6.15 ms | 2.8 ms | 3.4 ms |

- **The engine follows the display exactly.** Doubling the emulated display rate doubles the
  present rate (60.0 -> 120.0) and halves the engine's measured frame period (16.66 -> 8.34 ms).
  In mode 3 at 120 Hz the callback's interval is 8.33 ms — 1/120 s, to the resolution of the
  measurement. Nothing in the engine clamps at 60, or at any other rate: sustained over 180 s,
  no stall, no error, no dropped-to-zero window.
- **The presentation mode does not decide the rate; the display does.** At 120 Hz, mode 0 and mode
  3 both land on ~120.0 presents/s, even though mode 3's callback spends 0.01 ms inside the
  present path (it never waits). The guest's frame tick is the display tick — which is also how the
  console works, and it means "120 Hz" for the recompiler means "drive the frame loop at 120 Hz".
- **The engine's time base stays truthful.** `dt` is computed from `sceKernelGetProcessTimeWide`,
  i.e. real elapsed time: at 120 Hz it reports a real 8.3 ms, not 16.7 ms. So every consumer that
  integrates that delta (the physics/animation/animation-clock pattern) keeps wall time at 120 Hz
  — that is the mechanism by which 120 Hz is safe for the *pacing* half.
- **120 Hz is comfortably inside the emulator's throughput on this machine; 240 Hz is not.** At
  240 Hz the present rate saturates at ~200/s (and the engine's measured period, 6.15 ms, no longer
  agrees with the present rate). That is why 120 Hz is a fair measurement and not a CPU-bound
  coincidence: it tracked the display tick exactly, with headroom.

## Negative results worth keeping

- **Forcing mode 3 alone does not uncap the guest.** With a 60 Hz display, mode 3 gives 60
  presents/s with 0.02 ms of `work` — the callback is not waiting, and the loop is still at 60 Hz.
  Two runs established this: one with the emulator's default Fifo swapchain, one with the
  swapchain forced to Immediate (which changed nothing). The limiter is the *display tick* the
  guest's frame loop is ticked by, not the wait inside the callback.
- **`v-sync: false` in the config does nothing** for this path: `screen_renderer.cpp` picks
  mailbox/fifo_relaxed/fifo in that order regardless of the setting. On this setup it picks Fifo.
- **`--config-location` with a file is not usable in this build**: both a relative and an absolute
  `-c <file> [-w]` end in `[main]: Failed to initialise config`, after which the run silently uses
  the default user config (which is why the first A12 run's `v-sync: false` had no effect — that
  claim needed checking, and this is the measured reason). Isolation that does work:
  `XDG_CONFIG_HOME=<dir>` with `Vita3K/config.yml` inside it (verified: the log's `User config
  path` follows it). In the end it did not matter: the present mode is independent of `v-sync`
  anyway (previous point), and everything the experiment needed was reached with the harness's
  runtime writes instead.

## What blocks the game-time half

A12's other half is "time a lap (or scripted input) at 60 Hz and uncapped": a *game-time*
observable compared against a stopwatch. Entering a race and leaving the craft standing still is
enough — the elapsed race time is game time — so driving is not the problem. **Input and
observation are.** Each of these was verified on this machine:

1. **The screen cannot be read.** X screen capture returns all-black even for a window that is
   definitely drawn: a test client mapped a window and filled it with red, and
   `XCopyArea(root -> pixmap) + XGetImage` returned 0 non-black pixels (XGetImage on the root is
   rejected outright with BadMatch, and the pixmap workaround has no content to copy). So there is
   no way to see the race clock on this display, and no way to navigate menus by eye.
   `Vita3K/build/.../bin/Release/` renders fine to the *user's* Wayland session, but this display
   (`:1`) has no readable framebuffer.
2. **Input cannot be delivered to a frontend that both renders and accepts it.**
   - The **Qt** frontend is the only one with a keyboard->Vita-button mapping
     (`ctrl/src/ctrl.cpp` reads `ctrl.keyboard_state`, filled by
     `gui-qt/src/ctrl_keyboard_filter.cpp`). It starts fine — but on **Wayland**
     (`QT_QPA_PLATFORM=wayland;xcb` with `WAYLAND_DISPLAY=wayland-1`), where XTEST cannot reach it;
     forcing `QT_QPA_PLATFORM=xcb` makes it **abort (SIGABRT/core)** in this environment.
   - The **SDL** frontend runs on X11 when forced (`SDL_VIDEO_DRIVER=x11`; its 960x544 window does
     appear on `:1`), and XTEST works there (verified: `XTestFakeMotionEvent`/`XTestFakeKeyEvent`
     succeed on `:1`, which is a bare X server — root window only, no WM, input focus `None` — so
     there is no user session to disturb). But the SDL frontend has **no keyboard mapping** (SDL
     handles gamepads and IME keys only), so keyboard injection does nothing.
   - The **gamepad** route needs a readable `/dev/input` node: a uinput device can be created
     (`/dev/uinput` opens, the pad appears as `js0`/`eventN` with the right capabilities — writes
     need a 32-byte payload on this 7.1.5 kernel even though the headers say
     `struct input_event` is 24), but there is **no udev**, so the new nodes come out root-only,
     SDL (uid 1000) cannot read them, and `sudo` requires a password. `/dev/input/event*` for the
     real devices are `root:input` and this user is not in `input` either.
3. **Vita3K has no scripted-input facility** (no replay/injection option in the CLI or config
   surface), so the emulator cannot be made to press buttons on its own.

**What would unblock it, cheapest first:**

- **A display where the game's window can be read back.** Any real X server with a
  readback-capable driver, or an Xvfb+XTest pair on the same display (`Xvfb` is not installed
  here), with the SDL frontend forced to X11. The touch path is already usable:
  `SDL_MOUSE_TOUCH_EVENTS=1` turns mouse clicks into the finger events the SDL frontend feeds to
  `touch/state`, and Wipeout 2048's menus are touch-driven — so a scripted click sequence could
  reach a race. Then: read the race clock at two wall times, at 60 Hz and 120 Hz, and compare.
- **Or locate the race clock in guest memory** (RE) and read it with the sampler that already
  exists in `<scratch>/a12/a12_run.py` — no screenshots and no OCR needed. Entering a race still needs
  input, so this pairs with the point above or with a gamepad fix.
- **Or udev rules (or a chmod) for the uinput-created node**, which would make the gamepad path
  work with the SDL frontend as-is: `SDL_VIDEO_DRIVER=x11`, virtual pad, button script.
- **Or a human session**: start a race at 120 Hz and at 60 Hz with the emulated display rate set
  by `VITA3K_A12_HZ`, and compare the race clock against a stopwatch. Nothing in this repo is in
  the way of that; it is only this machine's display/input situation that is.

Until one of those exists, the honest statement of A12 is: **the pacing half says 120 Hz is
achievable and the engine's time base is frame-rate independent by construction; the consumer half
(physics/animation/audio scaling) is still unmeasured, and it is the half that decides whether
120 Hz is *correct*, not just possible.**

## Reproduction

```sh
cd <repo root>
# 1. build the emulator (Release, 2 cores; ~40 min cold, ~3 min after a runtime change)
cmake --build Vita3K/build/linux-ninja-clang --config Release -j2
# 2. one arm: 180 s, guest presentation mode alternated every 30 s, emulated display 120 Hz
python3 <scratch>/a12/a12_run.py --hz 120 --seconds 180 --phase-len 30 --mode alternate \
    --out <scratch>/a12/a12-hz120.csv --log <scratch>/a12/vita3k-hz120.log
# 3. the table
python3 <scratch>/a12/analyze.py <scratch>/a12/a12-hz120.csv
```

`<scratch>/a12/` also holds `xctl` (X11 helper: focus/key/shot), `vpad.py` (uinput gamepad, kept for
when the permissions exist), `ppm2png.py`, `shot.sh` and the run logs.

## Files and artefacts

| Path | What |
|---|---|
| `<scratch>/a12/a12-hz60.csv`, `a12-hz120.csv`, `a12-hz240.csv` (+ `.txt` summaries) | the three rate runs: raw 200 Hz samples and the per-phase table |
| `<scratch>/a12/vita3k-hz60.log`, `vita3k-hz120.log`, `vita3k-hz240.log` | the emulator logs of those runs |
| `<scratch>/a12/a12_run.py`, `analyze.py` | the harness (spawn + `/proc/<pid>/mem` sampler + mode writer) and the analysis |
| `<scratch>/a12/build-release*.log` | the Release build and the two incremental rebuilds |
| `<scratch>/a12/xctl.c`, `vpad.py`, `shot.sh`, `ppm2png.py`, `qt-*.png`, `sdlx-01.png` | the input/screenshot tooling and what it managed to capture (black) |
| `Vita3K/vita3k/renderer/src/vulkan/screen_renderer.cpp`, `Vita3K/vita3k/display/src/display.cpp` | the two experiment-only changes (untracked tree, marked in place) |

## Game time against wall time in our build (task 5e, 2026-11-07)

Method: a temporary probe dumped guest memory 0x81000000..0x84000000 at race frame 1200 and 3000
of the attract race (nav.py recipe_attract_loop, windowed, seed 43), and a word scan looked for
floats that grew by about the wall interval. One survivor in three copies, `0x81519004` / `0x81519008` /
`0x815cbce8` (float seconds, a game clock that the engine integrates from its measured `dt`; not proven
to be the HUD lap timer, which was not located). Probe removed again.

| run | race frames between dumps | wall s | guest-clock s | game clock (float) s | game s per wall s |
|---|---|---|---|---|---|
| limiter on (60) | 1800 (58.0 fps) | 31.06 | 30.77 | 30.23 | 0.973 |
| `W2048_NO_FRAME_LIMIT=1` | 1800 (78.7 fps) | 22.87 | 22.57 | 22.58 | 0.987 |

A fixed per-frame step would have advanced 1800/60 = 30.0 s in both. The free-running run advanced 22.6 s
for 1800 frames: the game clock follows measured time, not the frame count, at 58 and at 79 fps. The
shortfall from 1.0 (about 0.3-0.8 s) is the 48 MB dumps stalling one frame each, which the engine clamps.
This answers the consumer half of A12 for the clock this float belongs to only; physics/animation
consumers are still unmeasured. Limiter notes: docs/notes/frame-pacing.md "The live frame limiter".
