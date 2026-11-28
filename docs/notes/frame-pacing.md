# Frame pacing and the engine's time base (Phase 2, static half)

Answers the Phase 2 gate as far as static analysis can: *is 60/120 Hz achievable,
and how?* — and settles A11. A12's runtime experiment is still owed, but the
mechanism to measure is now identified exactly.

Read with [import-inventory.md](import-inventory.md) (the import slots used as
starting points) and [ghidra-types.md](ghidra-types.md) (why the decompiler can
be read at all).

## The architecture, in one paragraph

The engine runs its update+render work on **its own thread**, and presents through
**GXM's display queue**: `sceGxmInitialize` is given a callback, and the game
submits each frame to the queue. The callback runs on GXM's display thread, does
the actual `sceDisplaySetFrameBuf` + vblank wait, and recomputes frame-time
statistics. The engine's own time base is `sceKernelGetProcessTimeWide()`,
sampled once per iteration on that thread.

## Evidence

Call graph, from the import slots outwards:

```
FUN_8103ec86   (render/update thread entry: 0 call sites — started by the kernel)
 ├─ sceKernelGetProcessTimeWide()           0x812ddc1e..  (frame period, µs)
 ├─ engine update calls (FUN_812ec13e, FUN_812e3f32, FUN_8102f6e8, FUN_812e3fea, …)
 ├─ FUN_8103837e                            0x812ebf70 (APP_VER 01.00) → sceGxmDisplayQueueAddEntry
 └─ sceKernelGetProcessTimeWide()           (work duration, µs), then signal + loop
```

**1. The render thread** — `FUN_8103ec86` @ `0x8103EC86` (487 lines decompiled, and
*zero* references in the image, i.e. a thread entry point). Its loop is gated by a
lightweight mutex (`+0x30`) and two lightweight condition variables (`+0x20`,
`+0x50`) and does the following each frame. It takes the mutex, waits on the first condition
variable while no work is pending and the thread is still running, and exits when told to stop. Then it reads
`sceKernelGetProcessTimeWide()` and stores it as the frame start (64-bit, `ctx + 0x88`); the frame period
(`ctx + 0xa0`/`+0xa4`) is that time minus the previous update end (`ctx + 0x90`), a 64-bit subtraction
with borrow. It runs the engine update, reads the clock again, stores it as the update end (`ctx + 0x90`)
and the update duration (`ctx + 0x98`) as the difference, calls the present function `FUN_8103837e`, clears
the pending flag and signals the second condition variable (`ctx + 0x50`). The engine context is the third
argument of the thread entry.

So the engine derives **both** the frame period and its own update cost from the
real process clock, in microseconds, as 64-bit deltas.

**2. Submission** — `FUN_812ebf70` @ `0x812EBF70` (APP_VER 01.00 address) builds a 20-byte descriptor
(frame base, pitch, width, height, mode), rotates a **triple buffer** (two
modulo-3 index computations), bumps a 64-bit frame counter at `0x819679F8` (APP_VER 01.00)
(written here and in init only; nothing reads it), walks a ring of registered
callbacks, and calls:

```c
sceGxmDisplayQueueAddEntry(previousSyncObject, syncObject, &frameDescriptor);
```

**3. The callback is registered at init** — `FUN_812eb794` @ `0x812EB794` fills a
`SceGxmInitializeParams` on the stack and calls `sceGxmInitialize`:

```
+0x00 flags                        = <from the engine config>
+0x04 displayQueueMaxPendingCount  = 2
+0x08 displayQueueCallback         = 0x812EC27B   /* Thumb bit set */
+0x0C displayQueueCallbackDataSize = 0x14 (20)
+0x10 parameterBufferSize          = <from the engine config>
```

**4. The callback** — `FUN_812ec27a` @ `0x812EC27A`, which the loader's analysis
had missed (only reached through that function pointer; recovered with
`tools/analysis/ghidra/VitaAddFunctions.java`). Per invocation it reads the process clock, builds a `SceDisplayFrameBuf` from the 20-byte descriptor
and reads the vblank counter (`sceDisplayGetVcount`), computing the vblanks elapsed since the last call
(with a `+0xffff` correction on wrap). The descriptor's mode then picks the wait: mode 1 spins on the vcount
until it changes if no vblank has passed, otherwise presents with sync when fewer than two have; mode 2
presents immediately if no vblank has passed and otherwise defers to the next frame; mode 3 never waits
(immediate). It calls `sceDisplaySetFrameBuf`, and, unless the sync is immediate, the blocking
`sceDisplayWaitSetFrameBuf`, then stores the vcount. Last it updates the frame statistics: the frame time
since the previous invocation in seconds, a four-entry ring of frames per second (1/dt) and a four-entry
ring of callback durations, each averaged over the four entries.

Note the three presentation modes: **mode 1 waits for a vblank (spinning on
vcount), mode 2 presents at most once per vblank, mode 3 does not wait at all** —
the game already contains a "no vblank wait" path.

Note (APP_VER 01.00 addresses, from a Vita3K watch. In 01.04, 0x8152a9b8 is inside the GXP at 0x8152a90c (ANOM-075); the 01.04 global is not identified.)

The engine's init selects mode 1: `FUN_81037460` calls `FUN_812ec126(1)`, which writes the global
`0x8152a9b8` that `FUN_812ebf70` copies into the descriptor's fifth word. The GXM init's earlier
write of 0 is overwritten, and a Vita3K write watch confirms the unmodified emulator makes the
same write. With the SDK/Vita3K display semantics, mode 1 costs two vblanks per frame - one in
the callback's own spin, one in `sceDisplayWaitSetFrameBuf` - so a paced runtime run measures
33.334 ms/frame, not 16.7 ms. The mode 0 and 3 rows in a12-timing are the harness's overrides,
not the game's default; see ANOM-009.

## Conclusions

**A11 (pacing uses the display queue, not `sceDisplayWaitVblankStartMulti`) —
confirmed.** There are exactly 3 call sites of `sceDisplayGetVcount` (all inside
the callback), 2 of `sceDisplaySetFrameBuf` and 2 of `sceDisplayWaitSetFrameBuf`
(one each in the callback and in the init path), and pacing is done by the GXM
display-queue callback the game installs at `sceGxmInitialize`.

**The frame rate is not hardcoded.** There is no `1/60f` or `1/30f` constant
anywhere in the image (0 occurrences), while the process clock is sampled on every
frame; the frame period is a measured 64-bit us delta. Presentation is **vblank-locked**, but the
engine's mode 1 costs two vblanks per frame, so the paced runtime presents once per 33.334 ms.
Whether the unmodified game is 30 or 60 Hz needs the emulator measurement in ANOM-009; the 60 Hz
figure below and in a12-timing came from forcing mode 0.

**Consequences for 60/120 Hz.** Because the engine's time base is real elapsed
time rather than a frame count, a 120 Hz presentation should not by itself change
game speed — the same wall-clock interval is simply divided into twice as many
frames. Two things still need the runtime experiment (A12), because static
analysis cannot see them:

1. whether the *consumers* of that µs delta scale by it or silently assume ~16.7 ms
   for some subsystems (animation, physics, audio);
2. whether anything clamps or reacts badly to sub-16 ms frames — the profiler
   cluster at `0x81341Bxx` (five process-clock call sites, `ldrex/strex`-guarded
   counters, a ~69 ms "slow frame" threshold in `FUN_81341bb2`) is a candidate for
   adaptive behaviour.

The experiment to run: log `vcount`, the callback's `last_dt` (`0x81967A00`, APP_VER 01.00) and
wall time together for a fixed in-game action, and compare *game* time (a lap
timer, or a scripted input sequence's duration) against wall time while presenting
at 60 Hz versus as fast as possible. The globals to watch make this measurable
without guessing.

**For Phase 4 (HLE).** This hands the runtime a concrete requirement list: the
display-queue contract (register callback via `sceGxmInitialize`, invoke it with
the 20-byte payload, honour `displayQueueMaxPendingCount`), `sceDisplaySetFrameBuf`
with both sync modes, `sceDisplayWaitSetFrameBuf`, and `sceDisplayGetVcount` with
the 16-bit wrap the game corrects for.

## The Vita3K 60 FPS patch (community finding, cross-check)

Vita3K's patch set carries a Wipeout 2048 "60FPS" patch
([`Vita3K/vita3k-patches` `patch/patchlist.xml`](https://github.com/Vita3K/vita3k-patches/blob/main/patch/patchlist.xml)).
Decoded, it is two tiny **control-flow** edits, not a timing constant:

- US/EU (`PCSF00007`, `PCSA00015`, AppVer **1.04**):
  `0x2F5D06` → `blx 0x813F1D4C; b.n …` (bytes `FC F0 22 E8 12 E0`) and
  `0x2F5D46` → `cmp r0, r0` (bytes `80 42`).
- JP/Asia (`PCSC00006`, `PCSD00005`, NID `0xD4C31BD2`): the same two edits at
  `0x2F5D0A` / `0x2F5D4A` — a 4-byte shift, which is how much the two builds'
  code differs here.

`blx` to an import stub + `b.n` over the following block is a "call out, then skip
this decision point" patch, and `cmp r0, r0` is the classic force-a-branch-forever
no-op. That is exactly the shape this note's own trace predicts: the 30→60 cap is a
*branch* in the display callback's wait mode, not a frame-period constant. It
confirms the A11 conclusion from a second, independent direction.

Two caveats that keep it a cross-check rather than a drop-in:

1. **The addresses are for AppVer 1.04**, and this project's dump is the base
   1.00 (`APP_VER 01.00` — [game-metadata.md](game-metadata.md)), so the offsets
   do not transfer. The *pattern* does: find the same compare-and-branch in the
   callback and force the every-vblank path.
2. **For the recompiler this is a Phase 5 item, not a hack.** The equivalent is to
   make the lifted callback (or the HLE display-queue callback) take its no-wait
   path — the recompiled game never needs a hex patch, because the decision is a
   few lines of generated C.

## Reproducing

```sh
export XDG_CONFIG_HOME=$PWD/work/ghidra-xdg XDG_CACHE_HOME=$PWD/work/ghidra-xdg/cache
GH=$GHIDRA_INSTALL_DIR/support/analyzeHeadless

# xrefs + decompiled callers of whatever you are chasing (writes <scratch>/decompile/*.c)
$GH <scratch>/ghidra-project-redux W2048redux -process eboot.elf -noanalysis \
    -scriptPath tools/analysis/ghidra -postScript VitaXref.java <scratch>/decompile 0x813F1E78

# recover a function reached only through a pointer, as Thumb
$GH <scratch>/ghidra-project-redux W2048redux -process eboot.elf -noanalysis \
    -scriptPath tools/analysis/ghidra -postScript VitaAddFunctions.java <scratch>/decompile 0x812EC27A
```

## Measured 2026-10-20: the frontend's frame period is ~66.7 ms

While chasing `Boot Connect` (private notes) the frontend's own
per-frame `dt` was read at its source. `FUN_81000148` (the frontend's frame driver) computes

```c
dt = min(sceKernelGetProcessTime_now - previous, 0.0666667f) * scale;   /* scale = 1.0 */
FUN_81214330(dt, screen);        /* the update walk, dt = s0 */
```

and the screen manager's `Update` (`FUN_81062696`) accumulates it into `manager[+0x3c]`.

| measure | value |
|---|---|
| `dt` seen by the walk | 0.0667 every frame -- the clamp itself |
| `manager[+0x3c]` (watched at `0x82d9261c`) | 0 -> 0.0667 -> 0.1333, one step per frontend frame |
| presents to block 365M | 306 display callbacks against 1111 vblanks = **3.6 vblanks per frame** |
| the same `dt` under `--realtime-vblank` | still 0.0667 |

**Correction (2026-10-22): the reading above is an artefact, and the two conclusions drawn from it
were both wrong.** `0.0666667` was not a clamp being hit: the clamp's two `it`-guarded moves ran
*unconditionally*, because the recompiler did not emit a block's entry condition, and the second of
them (`vmovgt.f32 s16, s0`) always wins - so `dt` was the constant 1/15 no matter what elapsed.
The measurement that settles it is the `dt` value itself: 0.0667 to seven digits on every walk,
under every clock, is a constant, not a duration. With the condition emitted, `dt` is the real
elapsed time (0.0010, 0.0169, 0.0 s on three consecutive walks), a frontend frame is ~236 k blocks
= ~15 ms of guest time, and the same frames present at 1.00 vblank each. The serialized-wait
analysis below is still a true description of the waits, but it was measuring the artefact, not the
frame.

What the old section *was* right about: `0.0666667` is 4 vblanks and is the engine's "do not
believe a huge dt" guard, so anything the frontend times in seconds expired in ~2 frames while `dt`
was pinned there.

## The serialized wait chain and Direction A (2026-10-21, DECISIONS.md D30)

Detailed analysis of why a frame costs ~3.6 vblanks (~60 ms) shows that multiple independent
blocking waits are serialized sequentially on a single thread:

1. **Display callback mode-1 spin**: spins for 1 vblank (`vcount > last_vcount`).
2. **`sceDisplayWaitSetFrameBuf`**: waits for the vblank after SetFrameBuf (+1 vblank).
3. **`display_queue_wait_idle()`**: in `gxm_display_queue_add_entry`, the capacity-1 queue forces
   the `main` thread to block (`guest_thread_wait_end`) until the `display-queue` thread has returned
   to DORMANT.
4. **`sceCtrlReadBufferPositive`**: called by `main` immediately after the display queue returns,
   waiting for `ctrl_last_vcount + 1` (+1 vblank).

Because `main` is serialized behind `display-queue`, these delays are additive rather than pipelined
(1 + 1 + 1 = 3 to 3.6 vblanks).

**Direction A (D30)**:
- Adopt `maxPending = 2` (as Vita3K and hardware do), allowing `main` to queue frame N+1 while
  frame N presents in the background.
- In `hle_ctrl_read_buffer_positive`, avoid waiting if `main` is already at or past the current vblank.
- Sizing frame cost to 1-2 vblanks (16.7-33.3 ms) extends the 100 ms grace period to 3-6 frames,
  letting `TrophyInitThread` complete while `UnityConBasic` is still active.

## `--realtime-vblank` restores 1:1, and the run it produces is a different run (2026-10-24)

Measured live at 800M blocks: without
pacing the guest covers **89 s in 8.95 s wall** and presents 3,028 frames (338 fps); with
`--realtime-vblank` it covers **10 s in 10.4 s wall** and presents 625 frames (60 fps). So the switch
is the answer to "the boot screens flash past" - a two-second XML screen is on screen for a quarter of
a second otherwise.

What it does *not* do is replay the same run slower: the engine's frame delta follows the clock, so the
paced run reaches 12 scenes / 14 draws where the unpaced one stopped at 6 / 6. Treat a paced and an
unpaced run as two different runs (rule 30), and do not compare their block counts as if they were one
timeline.

## Quote guest time with every "the screen is black" claim (2026-10-24)

Task 28 measured the same binary at two budgets: at **800M blocks** a live run is ~**10 guest seconds**
into the boot and issues **6 draws** in the whole run (all within a 19 ms window at t = 0.90-0.92 s,
then nothing); at **4B blocks** it is ~**437 guest seconds** in, reports **13,502 scenes and 20,374
draws**, and dumped frames are **11.29% non-black** (content in x[16..831] y[16..334], dark blue,
identical across four samples). So "the UI draws nothing" was a property of the *budget*, not of the
frontend - and `W2048_TRACE_UI_DRAW=1` (`record_draw` in `src/runtime/gxm.c`) prints every draw with
its guest timestamp, which is the cheapest way to stop making that mistake.

## The two clocks are 7x apart at the same block index (2026-10-25, `callgraph-51`)

`--trace-time 50000000` prints the guest clock every 50M blocks from the same dispatcher in both
builds, so the two `time:` columns are directly comparable:

| at block | offline (instruction clock) | live, default pacing (host clock) |
|---|---|---|
| 100M | 4,671,306 us, vblank 280 | 430,599 us, vblank 25 |
| 200M | 23,319,645 us, vblank 1,399 | 2,378,073 us, vblank 142 |
| 300M | 36,040,709 us, vblank 2,162 | 5,185,375 us, vblank 311 |

The live build defaults to `realtime_vblank = 1` (main.c, `W2048_HAVE_LIVE`), so its guest time is the
host's CLOCK_MONOTONIC and one vblank is 1/60 s of *wall* time; offline, guest time is retired
instructions at 3.75 ns each plus the virtual time granted to a spin. At 300M blocks that is **36 s of
guest time against 5.2 s** - a 7x difference in the `dt` every time-windowed state machine sees, not a
small skew. Two consequences:

- **`--deterministic` is the flag that makes a live run behave like the offline one.** With it, a live
  700M-block run's summary is identical to the offline run's in every line (2,862 frames, 26,886
  scenes, 51,675 draws, 851/17 files, 25,327 switches, 97 virtual seconds). Without it, the same live
  run diverges into a timing-windowed path and stops on a branch to a non-code address (ANOM-039).
- **A live run is not a slower offline run, and a divergence found live must be re-tested with
  `--deterministic` before it is called a renderer bug.** That single comparison is what separated
  ANOM-036 (a real CPU-semantics bug, present both ways) from ANOM-039 (a pacing artefact).

## The live frame limiter (task 5e, 2026-11-07)

**Cause of the free-running race (65-76 fps at "60").** The vblank model was already right: the live
binary's guest clock is the host `CLOCK_MONOTONIC` (`realtime_vblank = 1`), `sceDisplayGetVcount`
is `host_us / 16667`, and the display-queue callback's `sceDisplayWaitSetFrameBuf` sleeps to the
next tick (`hle_display_wait_set_frame_buf`, `guest_vblank_wait_until`). What defeated it is the
back-pressure of the display queue, `gxm_display_queue_add_entry`. With both slots full (one callback
running, one pending) the caller blocks on the display thread's end - but the block is cooperative
and lazy (GUARDRAILS 12: the code after it runs before the wake), so the old code saw "still busy,
pending slot taken", returned `OUT_OF_MEMORY` and **dropped the entry**. The frame was already
emitted to the renderer (`NewFrame` is pushed before that), but its callback - and the vblank it
waits in - never ran. Measured at 1500 presented frames of a headless boot: 1500 AddEntry calls,
only 841-852 display callbacks (658 `OOM busy+pending` returns). So 40-45 % of presents cost no
vblank. The caller was still blocked once per drop, which is why the rate sat just above 60 instead
of at the work limit. `vblank_wait`/`idle_vbl` stayed ~0 because the sleeping thread is the display
thread, and a sleep is only counted when every thread is idle. History: the drop path is as old as
the `display_pending_data` queue (3153f38, Direction A / D30, 2026-10-22); task 3's mode 1 -> 0
collapse (6b47817) did not cause it, it only removed the second vblank per frame. The Vulkan present
mode (Immediate) is irrelevant to this: the renderer presents on `NewFrame`, i.e. at AddEntry time,
and AddEntry is what the queue now paces.

**Fix (the faithful model).** `gxm.c`: an AddEntry that finds both slots full parks its (copied)
entry in `display_blocked_data` and returns; it is still blocked on the display thread's end. The
thread-exit hook (`gxm_display_thread_exited`) starts the pending entry and moves the parked one into
the pending slot. The caller therefore resumes after the running callback has waited its vblank, and
the next callback again waits one tick: the queue holds at most 3 frames and presents at the vblank
rate. No host-side limiter, no present-mode change. It is active only when the guest clock is
the host clock (`guest_time_is_realtime()`); `--deterministic` and offline runs keep the old drop path
bit for bit (the deterministic 4524-frame boot shows 2368 callbacks - the same bug is still there,
and it is part of that run's baseline). `W2048_NO_FRAME_LIMIT=1` (set to anything) restores the old
path in a live run, for free-running measurements (A12).

**Task 3's mode 1 -> 0 collapse stays.** Native mode 1 costs two vblanks per frame (30 fps, ANOM-009);
at target 60/120 the display tick has to be the frame period, which is what the community 60 FPS patch
does too (it skips the extra wait). Mode 1 is kept for 30 and for the intro movie.

**Result** (race-paced, windowed, steady race 4260-5040 frames; summaries in the investigation log, private): 60 target: mean fps 57.8 / 59.5,
vblanks per frame median 1.00 (p95 1.20 / 1.05), frames >= 22 ms 108 (2.14 %) / 40 (0.79 %), frame
p95 19.98 / 17.60 ms. Run 1 sat in the ANOM-057 "present 2.4 ms" state (+1.5 ms of work), run 2 in the
fast state. 120 target: 64 fps, vblanks per frame median 1.88: the work (guest 8 + submit 3.3 + present
0-2.5 ms) cannot meet 8.33 ms, so the limiter has nothing to do and every frame spans two ticks.
Mean fps below 60 means the frame work, not the pacing, is the limit.

## Present mode: Fifo by default (task-114/116, 2026-11-22)

The live port forced Immediate (port_state.cpp, from task 55's "keep the previous behaviour") and the Vulkan present mode was
believed irrelevant to pacing (see above: AddEntry paces). task-114 measured otherwise: on the same replayed route, 4 runs
Immediate gave bursts of irregular frames in 2 of 4 (and zero/two-vblank frames in 3 of 4); 4 runs of the stock mode, which
chose Fifo on this machine (NVIDIA, Wayland, no Mailbox), gave 0 bursts, every frame at exactly one vblank, fps 59.72. Numbers are in the investigation log (private). The 20 s beat hypothesis was refuted there. Since task-116 the default
is the stock preference; `W2048_V3K_IMMEDIATE_PRESENT=1` or `W2048_NO_FRAME_LIMIT=1` select Immediate (the log line
`port: present mode: ...` says which and why).
Acceptance (task-116, 4 untraced replays with the new default): 3 clean (59.70-59.75 fps, 0 bursts, 0-1 irregular-vblank
frames), 1 not (59.7 -> 56.85 fps, 3 bursts, 137 two-vblank frames, cause unknown): Fifo reduces but does not prove away the
bursts (7 of 8 Fifo runs clean, 6 of 8 Immediate runs in task-114/113 with bursts in about half). Unmeasured: input-driven
play under Fifo, host latency, Mailbox.

## Host CPU frequency and the paced tail (2026-11-07)

**system76-power caps the clock in its Performance profile (2026-11-22).** On this machine (Pop!_OS, i5-8600, intel_pstate)
switching to Performance in COSMIC Settings logs `system76-power: setting performance with max 3100000` and sets every
policy's `scaling_max_freq` to 3.1 GHz (base clock; cpuinfo_max 4.3 GHz), while the Balanced profile left turbo to
~4.1 GHz (task-100). So "governor performance" is not "fastest" here: record `scaling_max_freq` with every benchmark,
not only the governor and EPP (ANOM-094).

**A per-core frequency cap does not work on this CPU (2026-11-22, lead check).** With policy0-3 `scaling_max_freq` at
3.0 GHz and policy4-5 at 4.3 GHz, a busy loop pinned to cpu0 runs at 4.1 GHz like every other core (task-106 saw the same
in its runs): the i5-8600's cores share one clock, and the highest request wins. A slower-CPU profile needs the cap on
every policy (sudo, user's step), not `taskset` onto capped cores.

Finding (layer: host OS, measured): the 1-2 % of paced 60 Hz race frames >= 22 ms (ANOM-063) are host
CPU frequency drops, not guest work and not a pacer stall. On this machine (i5-8600, intel_pstate
`powersave`, EPP `balance_performance`) all six cores fall together from 4.1 GHz to ~1.2 GHz while the main
thread works and ramp back over 30+ ms; a cycle that contains one runs the unchanged frame (same blocks and
dispatches) 1.8x slower and becomes a 2-vblank frame. The drops are several times more frequent (0.28 against 1.8 per second) when the process
sleeps half of each frame (paced) than when it never sleeps (unpaced). With governor and EPP set to
`performance` the same recipe has no sustained drop and the tail falls to 0.2-0.5 %. Detail and scripts are in the investigation log (private).

Same recipe in all runs (`recipe_attract_loop --attract-timeout 5 --rand-seed 43 --windowed --target-fps 60`,
`W2048_TRACE_THREAD_TIME=2`, `W2048_TRACE_FRAME_TIME=1`, `freq.py` sampling every ~2 ms, race = frames
2430..6661 = 4,232 intervals, 71 s; reference profile). Spike share = present intervals from `trigger.py`;
frame p50/p95 and drop columns from `metrics.py` (the [tt-stamp] intervals). A drop = a run of samples where the
fastest core is below 2.5 GHz; "sustained" = at least 6 ms.

| run | governor / EPP | >= 22 ms | >= 33 ms | frame p50 / p95 | sustained drops /s (any) | time < 2.8 GHz |
|---|---|---|---|---|---|---|
| p3 | powersave / balance_performance | 57 (1.35 %) | 4 | 16.50 / 18.30 ms | 0.65 (0.97) | 1.65 % |
| q1 | performance / performance | 9 (0.21 %) | 0 | 16.50 / 18.10 ms | 0 (0.63) | 0.17 % |
| q2 | performance / performance | 23 (0.54 %) | 0 | 16.60 / 18.20 ms | 0 (0.41) | 0.10 % |

The remaining "any" drops under `performance` are one or two samples (2-4 ms, shallow, ~1.9 GHz median
minimum), i.e. sampler noise of the aperf/mperf estimate; none lasts 6 ms. The remaining spikes (q1, q2) run
at 4.1 GHz and carry more guest work than a normal cycle (main-thread blocks per cycle 248k and 343k against
235k and 220k normal, fn dispatches 32k and 38k against 24k), at the normal ~13-14k blocks/ms: content-driven
heavy cycles, not slowdowns.

Fix options (neither is implemented):
1. **Spin-wait on stock settings (implemented as an opt-in flag, 2026-11-07; see below).** Spin (pause loop on the monotonic clock) for the last
   part of the pacer's vblank wait and of the display thread's wait instead of sleeping all of it, so the
   core never idles long enough for HWP to drop the clock. Costs CPU use; testable with this recipe (spike share
   and the freq log). Place: the host-clock vblank wait described in "The live frame limiter" above.
2. **Document the `performance` governor (and EPP) for benchmarks.** Valid for measurement but not a fix for
   users on stock settings. `tools/perf_bench.sh race-paced` now records cpu0's governor and EPP in
   summary.txt, so a number carries the policy it was taken under.

**`W2048_PACE_SPIN_US=<n>` / `--pace-spin-us <n>` (opt-in, default 0 = off).** With n > 0 the host-clock idle
wait (`guest_threads_idle` in `src/runtime/thread.c`, the only host-clock pacing wait: the pacer's vblank/DELAY
wait and the display thread's `sceDisplayWaitSetFrameBuf` wait both end there) sleeps until (deadline - n us),
then spins on `CLOCK_MONOTONIC` with `_mm_pause()` to the deadline. The flag is read once. Unset, the code path is
the old `nanosleep` unchanged. It is inert under `--deterministic` (that clock grants time instead of sleeping).
What it trades: about n us of main-thread CPU per wait (roughly per frame) and a hotter package, for a core that
never idles long enough for HWP to drop the clock. The stock-settings test (powersave / balance_performance, the point of the
flag) is PENDING the user switching the governor back; the runs so far were on `performance`, where the tail is
already small.

## The flight log (2026-11-07, long-run instruments)

`W2048_FLIGHT_LOG=<path>` writes one line per presented frame (written by the presenting side, `instr::after_present`
in `port_live.cpp`; buffered, flushed every 3 s and by the watchdog thread every second, so a binary killed by nav.py
loses at most a few seconds). Columns: `f` presented frame, `t` CLOCK_MONOTONIC seconds, `dt` guest microseconds since
the previous row (the guest-visible frame period, GUARDRAILS "measure `dt` first"), `draws`, `hash` (xxh64 of the
presented surface, the `W2048_FRAME_HASH` hash, every `W2048_FLIGHT_HASH_EVERY` frames - default 0 = off, the long-run
script uses 600 - and `-` otherwise, because the readback waits for the device and every one is a >= 22 ms frame:
measured 1.49 % of paced frames over 22 ms with a hash every 60 frames against 0.2 % without), `ngs` updates, `nlast`/`nmax` last and longest update in us since the
previous row, `nact` voices playing, `alag`/`alagmax` audio-out lag past its cadence (docs/notes/hle-abi.md), `abeh` late
loud audio calls, `aur` audio underruns (cadence re-anchored), `ngd` NGS guard hits, `cor` corruption-detector hits, `race`, `ins` (1 when a hash,
shot or dump cost this or the previous frame: the summary leaves those rows out of the percentiles and lag figures), `trk` the track name and `scr` the screen name the nav
harness reads (the private flight-log summary flags a screen that stays constant while the track changes: the ANOM-065 discriminator) (ANOM-065: a frozen name over thousands of frames shows in the summary). A `# mem frame N ...` line
(the `[mem]` numbers, `BROKEN` when `heap_verify` fails) every `W2048_FLIGHT_MEM_EVERY` (600) frames. About 145 bytes a
row: 22 MB for 150,000 frames. Reader: the private flight-log summary (frames, dt and wall-interval percentiles, NGS rate
and longest update, audio lag, screen runs, mem trend, detector triggers, wall gaps, frozen hashes).
`W2048_SHOT_EVERY=<frames>` (+ `W2048_SHOT_DIR`, default `work/shots`) saves the presented surface as PNG
(`shot-<frame>.png`, ~0.57 MB). A shot takes ~20 ms on the presenting side (it was 230 ms while the pixel pass read uncached staging memory byte by byte; the guest felt that
as an audio lag, which would have confounded the legacy-vs-fixed audio comparison); rows with `ins=1` are excluded by the summary.
`--shot-every 0` in the long-run script removes them. Cost: docs/notes/renderer-port.md, "The corruption detector".
