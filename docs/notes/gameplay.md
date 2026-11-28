# Gameplay - how the game behaves

Player-facing facts about WipEout 2048 itself: controls, modes, menus, visual effects, and what is normal
game behaviour (as opposed to a port defect). Check here before reading a report as a bug. Guest function
addresses are APP_VER 01.04; their decompilation is in the private notes. Each fact names its source
(user observation, our trace, decompilation).

## Controls

**Three control schemes**, chosen in the game's options (source: the user, 2026-11-21):

| Scheme | Thrust | Airbrakes |
|---|---|---|
| WipEout | Cross | L = left, R = right (separate) |
| Racer | R | Square = both together (no left/right split) |
| Touch & Tilt | Cross | L = left, R = right |

- The Vita has two shoulder buttons, L and R (`SCE_CTRL_LTRIGGER` 0x100 / `SCE_CTRL_RTRIGGER` 0x200 in
  vita-headers), and no analog triggers. The live binary maps pad L1/R1 and keyboard Q/E to them (ANOM-088);
  the full key table is in docs/notes/renderer-port.md, "Window and input".
- Under **Racer**, R / E / pad R1 accelerates. A report of "both airbrakes up at rest, R closes them" is this
  scheme, not an input bug (task-88: the pad trace shows buttons 0 at
  rest and 0x100/0x200 only while held).
- **The parked ship's fins are raised.** On the start line, before any thrust, the wing fins stand up; they fold
  down once the ship moves. They look like deployed airbrakes in a still image (task-88, dumps viewed by the lead).
- The user prefers the WipEout scheme (split airbrakes); it works with the default mapping.

## Menus and touch

- **The event grids (campaign map) pan by touch drag**, through `sceSystemGesture` DRAG recognizers. The game's
  drag consumer (`FUN_8122e126`) ignores every non-END drag event whose x or y delta is 0, so a perfectly
  horizontal or vertical drag pans jerkily; a slightly diagonal drag pans smoothly. This is the game's own rule
  (task-79; user: no workaround for now).
- **A new save shows `SPTutorial`** after `GameModeChoice`; an existing save goes straight to the shell. Routes that
  start the first base-game event need a blank save (docs/notes/navigation_harness.md, "Base-game first event, new save").

## Glory Moment photo prompt (online, before a multiplayer race; online-52, 2026-11-24, READ + viewed dumps)

What it is: a multiplayer pre-race screen that takes a "Glory Moment" photo of the player. Layout `gloryImageBG` in
`build/game/data/plugins/frontend/NEWGUI/InGame_Definition.xml` (line 35 on: a countdown, a 320x240 camera preview, CANCEL / TAKE PHOTO,
the kill-joy text "Your photo will be sent to participating racers."); strings `MSC_PHOTO_*` in
`build/game/data/plugins/languages/english/entries.xml` (`MSC_PHOTO_CANCEL_PHOTO` = "CANCELLING PHOTO IN..." at line 1550). Seen in
online-51 run1 #4 (the prompt over a stadium-like scene;
`login_t3600.frame6094.png`: blank blue preview) and in the online-46/47 joiners (the old "end-of-event" label in
docs/notes/multiplayer-online.md was wrong: it appears between the lobby panel and GO!, not at the end of an event). It is NOT the
photo mode and not a result screen. Trigger (READ): the `GloryMoment` constructor 0x81002b64 is created from 0x812ad948 inside
FUN_812ad888 (GameModes/GameMode_RaceManager.cpp), i.e. by the race manager at the start of an online race; the screen opens the
front camera (`sceCameraOpen`) and a JPEG encoder (`sceJpegEncoderInit` and `sceJpegInitMJpeg`) to encode the shot.
Our HLE (src/runtime/hle.c): `sceCameraOpen` fills width/height from the SDK resolution table (the first agent's table had an
invented entry; fixed in online-52: 5 = 176x144, 8 = 640x360; the game uses 1 and 6 only) and returns 0; `sceCameraClose/Start/Stop/Read`
are `hle_zero`; `sceCameraGetReverse` writes 0; `sceJpegEnc*` are `hle_zero` (except GetContextSize); `ScePhotoExport` is `hle_zero`.
Vita3K (`SceCamera.cpp`) tracks open/started state, and `sceCameraRead` fills the frame buffer (a solid colour by default) and the
`SceCameraRead` fields. So ours differs: nothing is written, hence the blank preview; the game continues to the race either way
(the joiner reached the same race 540 frames later). Open as ANOM-109 (low priority).

## Visual effects that depend on game logic

- **Sun lens flare** (horizontal streak, sun glow, glow sprite on the ship's nose): drawn only while its
  intensity is above 0.6. The intensity follows a GPU occlusion query of the sun's position: per slot the game
  draws one quad with depth test ALWAYS and one with LESS_EQUAL, and the ratio of the two sample counts is how
  much of the sun is unhidden. Results are read from a ring of three visibility buffers. So the flare correctly
  fades when the sun goes behind buildings. At the tower start of the first base-game event the sun is about 72 %
  unhidden (~3285 vs ~2362 samples) and the flare is on (ANOM-090, tasks 86/87; functions `FUN_8127ebde`,
  `FUN_8127e30a`, `FUN_8129e1e4`, `FUN_8129e1b8`).
- **Zone event floor**: the floor's lighting ring is a texture the CPU rewrites every frame from a 16-band audio
  meter (`FUN_81026f52`), three 256x32 slots in rotation. Whether the bands should move with the music (the
  user recalls equalizer-like boards) is unverified (ANOM-089 follow-up, private notes).
- **Profile screen ship preview blinks (task-90/91/92, 2026-11-21; cause named: our slice preemption of the game thread, not an HLE wake difference).** The ship is its
  own render pass (a clear triangle `FUN_812f7bc8` + 24 draws via `FUN_812f2e8c`, textures at 0x8276xxxx), one per frame ahead of the
  47-draw UI pass. At default settings (`--slice 100000`) the game submits NO ship pass for a frame and then 48 ship draws in one
  pass. The ship is a *deferred model draw*: the game thread queues it (`FUN_8101ef64`, deferred flag; single-buffered, unlocked queue
  `DAT_81519600`) and the render thread flushes and zeroes the queue (`FUN_8101f800` inside `FUN_8103da80`). Per game frame the main
  thread runs KICK (`FUN_8103d924`: signals the render thread), then ~1.3 ms later ENQ (the ship), then blocks in the render-done wait.
  Normal order: KICK, ENQ, FLUSH (q=1). Blink order: KICK, **slice expiry preempts main before its ENQ** (the render thread is already
  runnable), FLUSH sees q=0, main resumes, ENQ (q=1 left over), and the next frame's ENQ makes q=2 at its flush (the doubled pass).
  Verified (task-92, `W2048_TRACE_DEFERRED=1` + `--trace-threads`): every q=0 flush follows a main->RenderThread switch at a block
  count == ~5.6-6.1k mod 100000 (the slice boundary, which drifts a little each frame because a frame is ~91-100k blocks), 11 q=0
  and 12 q=2 flushes in 395; the earlier slice sweep in task-91.
  **Fixed by the signal-grace scheduler rule (task-93, a workaround for D71; `--signal-grace K`, default 3, docs/notes/recompiler-runtime.md):
  a thread that woke another during its slice keeps the CPU past the slice end. With it every flush has q=1 (397 of 397 at `--slice 100000`, 396 of 396 at `--slice 250000`; off: 10 q=0 and 10 q=2 in 387).**
  Decompiled functions in the private notes ("Render thread ... deferred model queue").

## Racing

- **Rail contact jolts the ship and camera.** Holding thrust with no steering at the first base-game event, the ship
  hits and scrapes the right rail of the first bend: on-screen jumps of up to 24 px and a wobble over ~12 frames,
  repeatable at the same race time across runs with different frame timing, so it is game logic (task-101; ANOM-091). A ship parked on the start line sways a few px and the camera
  does not move; the AI ships do not bump it (the player starts last).
- The game steps positions a fixed amount per frame: on-screen displacement does not scale with guest dt or the
  vblank count (task-101).
- **A bump right after the start of the first base-game event is the game's own behaviour.** Holding thrust from the countdown
  with no steering, the ship bumps about 2 s in (user session build/logs/record-20261122-210536, thrust from frame 6950, F9 at 7085).
  It repeats in a replay, and frame timing around it is clean. Online footage the user is fairly sure comes from a real Vita shows the
  same bump at the same place (user, 2026-11-22). It is the launch under the start gantry: as GO! shows, the ship runs into the gantry's shadow for ~6 frames while the overhead beam sweeps past; the ship stays rigid in frame (task-115).
