# Known issues

Visible problems and limits in the current source. Details for contributors live in
`docs/notes/`. Status is as of the first public version (2026-11).

## Rendering

- **Shader pre-compilation not fully complete** On first run, some shaders get compiled when needed, causing race starts animation jumps/frame-time issues.
- **Textures look too coarse at the default 1x render scale.** Some race textures appear
  several mip levels too blurry at 1x; at `--res-scale 2` the same scene is sharp. Workaround:
  `--res-scale 2` (or higher). Status: open, cause not found.
- **Sun lens flare flickers occasionally in the first race.** The main cause (GPU occlusion
  queries) is fixed; a residual flicker remains. Status: open, minor.
- **Floor in the Fury "Zone" event is steadily dark.** The floor flicker is fixed, but the floor
  stays darker than expected; it may depend on audio-driven data. Status: open, unverified.
- **The Studio Liverpool boot card is smaller than in Vita3K and has no panel border.** Cosmetic.
- **Rare burst of garbled textures after very long sessions** (seen once or twice after more than
  70,000 frames of looping demo races, i.e. more than about 20 minutes). Not reproduced
  recently. Workaround: restart the game.
- **Vulkan validation layers report errors** if you turn them on. They are off by default; the
  messages are about shader interface mismatches and a large memory request. No visible effect
  known.

## Timing and performance

- **The player ship may look unsteady at the very start of the first race** (reported as jumping
  instead of swaying). Measurement finds only small steps tied to the uneven frame pacing below.
  Status: open.
- **Frame pacing is not perfectly even.** About 4 % of frames in a default race can present
  after 0 or 2 vblanks (uneven 10/30 ms steps), and a single longer hitch per few minutes was
  seen. Fifo present mode is the default and fixed the worst of it; a residual ~30 fps stretch was
  seen in 1 of 4 test replays. Workaround: close other heavy programs, set the CPU governor to
  `performance`. Status: open, being measured.
- **Cooperative-thread mode is slower than in older measurements** (median 13.4 ms against about
  10.5 ms per frame at 120 Hz). Only matters for `--deterministic` or thread-off modes.

## Input and menus

- **GAME MODE tiles cannot be selected with a gamepad or keyboard in some states.** Touch (mouse)
  works. The game's own code implements no focus for those tiles. Workaround: use the mouse.
  Status: believed to be game behaviour; open.
- **GAME MODE tile labels overlap** (the game draws labels wider than the tile). The game's own
  layout; not changed.
- **`--skip-video` does not skip the intro movie.** The flag only hides it; the run still waits
  its full length. Workaround: press Cross (the game's own skip) during the intro.
- **Online "pass" prompt is not shown.** With online disabled, GAME MODE greys the online tiles
  and the system message box that explains the account requirement never appears. The cause is
  known (the box is a console system dialog we do not provide). Status: open, fix pending.

## Online and multiplayer

- **Online play is experimental and off by default** (`--online`). The original servers are
  needed; whether they still accept clients is outside this project's control. Status:
  experimental.
- **Online lobby: the event shown can differ between players** in some four-player sessions, and
  the end of an online race has not been verified to work for all players. Four instances can start
  one online race together; the cause of the remaining event mismatch is narrowed but not settled.
  Status: open.
- **Glory Moment photo preview is blank.** The camera is not implemented; the game continues to
  the race normally.
- **Ad-hoc multiplayer**: works between instances; a joiner's game list row occasionally came up
  blank in one early test and was not reproduced.

## Long sessions

- **Demo-loop soak:** after roughly 60-68 attract-mode cycles (about 13 minutes of looping demo
  races) the demo can switch race on its own and ignore the exit press. Only affects unattended
  looping. Status: open, parked.
- **Audio engine stall on very long runs.** Seen twice early on (after ~26,000 and ~40,000
  frames) and not reproduced in about 500,000 frames of later runs; the audio output pacing was
  changed in response. Status: open, not reproduced.

## Platform limits

- Linux x86-64 only. No Windows, macOS or arm64.
- Needs glibc 2.38 or newer and a Vulkan driver.
- Only game version 01.04 is supported.
- The import checks the decrypted `eboot.elf` and every data file against pinned hashes. `.pkg` inputs and encrypted
  (retail, NoNpDrm) SELFs are not handled; a dump in the Mai layout (plain `mai_moe/eboot_origin.bin`) is required.
- Tested on one machine and GPU (NVIDIA GTX 1080, Linux); other GPUs and drivers are unverified.
  The Steam Deck is untested.

## Not listed here

Internal items with no user-visible effect (build and test tooling, reference-emulator
behaviour, debug-only instrumentation, unmeasured costs, determinism-gate details) are kept in the
maintainers' notes. Of 35 open or recently open internal entries, 17 are internal and skipped here;
the rest appear above, one entry each, some combined. One earlier report (ship assets requested
under a null directory at race launch) is believed fixed and is not listed.
