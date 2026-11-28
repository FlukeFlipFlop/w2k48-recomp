# Deterministic mode (PLAN.md step 2)

**Status: implemented and verified for what can be run today.** Guest-visible time and the
vblank counter are now derived from the guest's own retired instructions, so two runs of the
same build produce identical state sequences; the host `CLOCK_MONOTONIC` is behind
`--realtime-vblank`, off by default.

The frame loop itself is still behind the loader hang in `FUN_812d2c72` (PLAN.md step 4), so
"the engine's pacing sees ~60 Hz" is argued from the project's existing figure for a presented
frame rather than measured on a live frame loop; see [What is not verified](#what-is-not-verified).

## Why this was needed

`sceKernelGetProcessTimeWide` returned the host's `CLOCK_MONOTONIC` (via
`guest_time_us()`), the engine samples it every frame for its frame period and update duration
([docs/notes/frame-pacing.md](frame-pacing.md)), and `sceDisplayGetVcount` was the same clock
divided by 16667. So any two-run comparison diverged at the first clock read — measured on the
pre-change build, with everything else already identical:

```sh
for i in 1 2 3; do ./build/w2048-recomp build/game/eboot.elf --blocks 3000000 \
    --assets build/game/data 2>&1 | grep -E '^(blocks run|IR instructions|vblanks|final pc)'; done
```

| run | blocks run | IR instructions | final pc | vblanks |
|---|---|---|---|---|
| 1 | 3,000,000 | 55,679,884 | 0x812d2d60 | **56** |
| 2 | 3,000,000 | 55,679,884 | 0x812d2d60 | **56** |
| 3 | 3,000,000 | 55,679,884 | 0x812d2d60 | **51** |

The guest *work* was already reproducible; only the clock was not. (Reproduce the old behaviour
now with `--realtime-vblank`, which is that clock.)

## The design

### The clock: instructions, at the project's own 60 Hz rate

`GuestCtx.instructions_run` is the counter that already exists: the emitter puts
`c->instructions_run += <block's instruction count>;` at the top of every lifted block
([emit_c.py](../../src/recompiler/emit_c.py)), so it counts retired IR instructions, is per-thread
(the driver passes each thread's own context to its blocks) and costs nothing extra.

```
guest_time_us() = clock_skipped_us + retired_instructions * 3 / 800      /* 3.75 ns each */
guest_vblank_count() = guest_time_us() / 16667
```

**K = 3.75 ns (3/800 µs) per IR instruction, and why.** Not from this host's speed, which would
be a property of the machine rather than of the guest — from the project's own 60 Hz target:

- [docs/notes/performance.md](performance.md) sets the target as **"60 fps at ~240k blocks per
  presented frame"**, i.e. one presented frame is ~240,000 blocks in this runtime;
- that same document measures this workload at **55,679,884 IR instructions / 3,000,000 blocks =
  18.56 IR instructions per block**;
- so one 60 Hz frame (16,667 µs) ≈ 240,000 × 18.56 ≈ **4.45M IR instructions**, and
  K = 16,667 µs / 4.45M ≈ **3.75 ns**. At exactly K = 3.75 ns a frame's budget is
  4.44M instructions ≈ 239.5k blocks — within 0.2% of the 240k figure the project already uses.

Two consequences, and they are the reason this constant has to be in this ballpark rather than
anywhere:

- **the engine's frame-period measurement stays ~16.7 ms** for as long as a frame's guest work
  fits inside one vblank. The display callback's mode-1 path spins on `sceDisplayGetVcount`
  until the vblank *ticks* (frame-pacing.md), and a tick is now 16,667 us of *instruction* time,
  so the spin terminates on its own work. That is what makes a work-based vblank counter
  possible at all: a counter that only moved when the guest presented would deadlock against
  exactly that spin.
- **that spin is bounded by one frame of virtual time** — at most ~240k blocks — because it can
  never wait for more than one tick. **Exception (2026-10-21, DECISIONS D31):** tight polling loops
  on `sceDisplayGetVcount` or `sceKernelGetProcessTime` are detected and fast-forwarded via
  `spin_grant_time` (`guest_time_note_poll`), eliminating millions of CPU-burning spin iterations
  without spending host time.

### Time that no instruction pays for

A guest that is asleep cannot execute instructions, so a clock made only of instructions could
never move for it: `sceKernelDelayThread`, a `*Wait` with a timeout, and `guest_vblank_wait`'s
own delay are all deadlines in this clock. The old code handled that by sleeping the *host* in
`guest_threads_idle()` — with a work-based clock that sleep would never end (the clock would
still be where it was), and the run would stop with the delay unserved.

So in deterministic mode `guest_threads_idle()` **grants** the time instead: when nothing can run
and the only reason is a deadline, the clock is moved to the earliest deadline. Similarly,
`spin_grant_time` grants virtual time to detected clock busy-waits. That is the
deterministic reading of "the host slept and nothing happened" — nothing but the deadline can
become runnable, since every thread is asleep and every event is signalled by guest code — and it
is a pure function of the guest's own state, so it grants exactly the same amount on every run.
The host-clock path (small steps, so an event can interrupt) is unchanged and still used with
`--realtime-vblank`.

### Monotonicity

`guest_threads_total_instructions()` and `clock_instructions()` are the same function, and a
deleted thread's count is folded into `clock_detached_instructions` in `guest_thread_delete()`
before its slot is cleared (`thread_alloc` zeroes a reused slot, so nothing is counted twice).
Without that, `sceKernelDeleteThread` would have made the clock go *backwards* — the summary's
instruction count would have dropped, and deadlines (`now >= deadline`) and the vblank counter
would have re-armed. The summary's `IR instructions` number is now that same count, so the
number the report prints and the number time is made of cannot disagree.

### The opt-out: `--realtime-vblank` (broken / unsupported)

`--realtime-vblank` (`guest_time_set_realtime_vblank(1)`) puts `CLOCK_MONOTONIC` back behind
`guest_time_us()`, so the vblank counter and every deadline follow it again.

**Status (2026-10-21): Broken / unsupported for interactive runs.** Because recompiled guest C
executes at -O0 at ~3.2M blocks/s (roughly 70-80x slower than real hardware's 266 MHz ARM core),
real host monotonic time advances far faster than instruction progress. The frontend clamps `dt`
to 0.0667 s per frame, which exhausts loading screen timers and the 100 ms UI grace period before
assets finish loading or rendering, leaving the game stalled on a black screen. Deterministic mode
with busy-wait fast-forwarding (D31) is the supported mode. Default is off: a plain run of one
build is deterministic.

## Code changes

| File | Change |
|---|---|
| [src/runtime/thread.c](../../src/runtime/thread.c) | The clock (`guest_time_us` L92, `guest_vblank_count` L105, `guest_time_set_realtime_vblank` L109, `guest_vblank_advance`/`guest_vblank_wait` L114/L122, `clock_instructions` L82, K at L63-65); `guest_thread_delete` folds a thread's instructions into the clock (L264); `guest_threads_init` resets the accumulators (L138); `guest_threads_total_instructions` is now the clock's own count (L354); `guest_threads_idle` grants virtual time instead of sleeping the host (L425, L449). Also drops `vblank_numerator`, a static left over from an earlier clock design that nothing had read for a while (it was the only warning in the file with `-Wall -Wextra`) |
| [src/runtime/thread.h](../../src/runtime/thread.h) | the header comment on the time model, and the clock API's contract |
| [src/runtime/main.c](../../src/runtime/main.c) | `--trace-time N` (L228, L272, L859): prints guest time, the vblank count and retired instructions every N blocks; usage/help text for it and for `--realtime-vblank` (L282) |
| [src/runtime/tests/test_clock.c](../../src/runtime/tests/test_clock.c) | the new runtime test: the conversion and its rate, the vblank boundary, granted time for a delay and for a wait timeout, monotonicity across a delete, and the realtime switch |

No generated code changed (the counter and its update already existed), so this is a relink.

## Verification

### `make test` — passes (6 tests at the time of writing; the count grows with each test)

```
=== test_clock
clock test ok: 34840 us after 8890668 instructions, 2 vblanks
=== test_fios
fios test ok: ...
=== test_memory
heap test ok: 68640 bytes in use, 108003328 peak, 5 blocks
```

The clock test's numbers are the contract: 8,890,668 instructions → 33,334 µs, plus 1,000 µs and
500 µs granted for the two waits = 34,840 µs; the vblank counter is 2 at 33,334 µs and was 0 at
16,666 µs (the boundary), which is the tick the pacing callback's spin waits for.

### `make -j4` — builds (relink only; no generated code is touched)

### Two runs, same build, same `--blocks` budget: identical

```sh
B=./build/w2048-recomp; E=build/game/eboot.elf; A=build/game/data
for i in 1 2; do $B $E --blocks 3000000 --assets $A --trace-time 100000 > /tmp/det-run$i.out 2>&1; done
diff /tmp/det-run1.out /tmp/det-run2.out     # -> no output: identical, including the trace
```

The two runs are **byte-identical**, whole stderr, including all 29 `time:` lines. The trace
lines are the guest-visible clock at fixed points in the run:

```
time: block 2800000  guest 204674 us  vblank 12  instructions 54579884
time: block 2900000  guest 206737 us  vblank 12  instructions 55129884
time: block 3000000  guest 208799 us  vblank 12  instructions 55679884
```

Checks on the value itself: 55,679,884 × 3 / 800 = 208,799 µs, which is what the last line
prints, and 208,799 / 16,667 = 12 vblanks, which is the run summary's `vblanks`. Same blocks run
(3,000,000), same IR instructions (55,679,884), same final pc (0x812d2d60) in both runs and in
the pre-change runs — the guest work was never the problem.

The clock is a function of the run, not of the run's length: a 1,000,000-block run's 9 trace
lines are a prefix of the 3,000,000-block run's (`diff` of the two sets matches), and a second
pair at `--blocks 800000` is identical too. Re-run after the final build: the 3,000,000-block
pair is still byte-identical and still matches the pre-cleanup build's output.

### Control: `--realtime-vblank` is still not reproducible

```sh
for i in 1 2; do $B $E --blocks 3000000 --assets $A --realtime-vblank --trace-time 100000 \
    > /tmp/rt-run$i.out 2>&1; done
diff /tmp/rt-run1.out /tmp/rt-run2.out        # -> 70 lines differ in 6 hunks
```

58 of the differing lines are `time:` lines (host-clock microseconds and vblank counts, e.g.
`block 200000 guest 61592 us vblank 3` vs `guest 53154 us vblank 3`); the rest are the two
clock-derived summary lines (`vblanks: 56` vs `12`, `1 virtual seconds` vs `0`). So the flag
restores the old behaviour exactly, and the deterministic default is what removes the divergence.

### The change alters the clock and nothing else

```sh
diff <(grep -v '^time: block' /tmp/det-run1.out) <(grep -v '^time: block' /tmp/rt-run1.out)
```

differs in exactly two lines — `vblanks: 12` vs `56` and `0` vs `1 virtual seconds`. Same blocks
run, same IR instructions, same imports, same heap, same false-positive-free work: in this
workload the guest's behaviour does not depend on the clock, so the deterministic default is a
change of *what time is*, not of *what the game does*.

## What is not verified

- **A live frame loop.** The run stops on the block budget inside the known `FUN_812d2c72` hang,
  before the engine's display callback is ever entered (`gxm: 0 display callbacks`). So the
  "≈60 Hz frame time" claim is the argument above (K derived from the project's own 240k
  blocks/frame figure) and the clock test, not an observation of the engine's `last_dt`.
  **Checked 2026-10-18:** with the display queue pacing the render thread, the callback runs once
  per *two* vblanks and the frame interval is 33.334 ms, not 16.7 ms, because the game selects
  presentation mode 1 (ANOM-009). The lap-timer half of A12 is still open.
- **Whether ~240k blocks/frame is right.** It is the figure the project's own performance note
  uses; if a real frame turns out much heavier, K is too large and the engine will measure
  frames longer than 16.7 ms (game runs slow but stays deterministic). K is now a single pair of
  constants in `thread.c` (L64-65) and one line in `test_clock.c`, so re-calibrating it is a
  deliberate two-line change; the *structure* (work-derived time, granted time for waits) does
  not change with it.
- **Whether the load a spin puts on the host is acceptable.** A light frame's vblank spin costs
  guest blocks up to a frame budget (~240k), i.e. ~30 ms of host time at the measured `-O2`
  7.2 M blocks/s. That is the price of removing the host clock without a renderer; if it becomes
  the bottleneck, the fix is D12 (the renderer supplies a real presentation path), not a
  smaller K.

## K is not the reason a frame overruns its vblank (measured 2026-10-20)

The open question above ("K is too large and the engine will measure frames longer than 16.7 ms")
now has a measurement. `W2048_CLOCK_DIV=<n>` replaces the clock's denominator (K = 3/n ns per
instruction; default 800, so 3.75 ns), which is how the experiment is run without an edit and a
build.

| run | presents | vblanks | vblanks per present |
|---|---|---|---|
| K = 3.75 ns (default), to 365M blocks | 306 | 1111 | **3.6** |
| K = 0.94 ns (`W2048_CLOCK_DIV=3200`), to 400M blocks | 82 | 287 | **3.5** |

Making an instruction four times cheaper leaves the cost of a frame unchanged: the frame is
dominated by *waiting* (the display callback's own vblank spin plus `sceDisplayWaitSetFrameBuf`,
and the display queue's one-in-flight rule), not by guest work. So re-calibrating K would not make
the engine observe 16.7 ms frames, and the frontend's `dt` (clamped at 0.0667 s every frame,
docs/notes/frame-pacing.md "Measured 2026-10-20") is a statement about the frame's *waits*. The lever is
the display path, not K; the negative result is recorded here so the experiment is not repeated.

## K as a reproducer for a live-only crash (measured 2026-10-25)

The same knob has a second use, and it is not about timing at all: **making the guest clock slower
reproduces a real-time-pacing crash deterministically**. A live run's `dt` sits at the engine's
0.0667 s clamp whenever a host frame overruns (ANOM-042; `0x3d888889` on the crash stack), and
`W2048_CLOCK_DIV=200` puts a deterministic run into that regime: 4x the microseconds per
instruction, so a frame that took one vblank takes four.

| run | result |
|---|---|
| default K (3.75 ns), `--attract-timeout 5`, 600M blocks | 2409 presents / 4887 vblanks, `missing blocks 0`, no stop |
| `W2048_CLOCK_DIV=200`, same command | stops at block 255,298,918 - `no lifted block at 0x8153fb10 (thumb)`, the `FUN_8119f0dc` epilogue popping a data address as `pc` |

What it buys: an intermittent live crash becomes a crash at a known block index, so a write watch can
name the writer. What it does *not* mean: the scaled clock is not a fix, and the live binary cannot
simply switch clocks - `W2048_REALTIME_VBLANK=0` in a live run stalls at the boot logo, because the
display-queue/vblank handshake needs the host clock (see `thread.c`'s clock comment).
(ANOM-042)

## The guest RNG: one generator, and a seed lever that re-anchors it (2026-10-31)

Time is only half of what a run has to agree on. The other half is the random sequence, because the
attract-mode race picks its track and its ship from `rand()`; two runs that draw different numbers
show different content however identical their clocks are. Two things were wrong with ours:

- **The algorithm.** `rand`/`srand` were answered with the host C library's generator. The console
  runs Sony's, compiled into `libc.suprx`, and the reference emulator runs that module as LLE - so
  the two producers drew different sequences from the same seed. The runtime now implements
  `libc.elf`'s own: Knuth's 64-bit MMIX LCG, `state = state * 0x5851f42d4c957f2d + 1`, returning
  `(state >> 32) & 0x7fffffff`, from a 64-bit state whose initial value is 1
  (`docs/notes/hle-abi.md`, "`srand`/`rand` are the console's generator").
- **The seed.** The game seeds once, from the clock, at the boot (`srand(GetProcessTimeWide() / 1000)`
  in `FUN_81003dd2`), after drawing 16 values from the initial state. A clock seed cannot be
  reproduced, so there is nothing to synchronise unless the seed is pinned.

**`W2048_RAND_SEED=<uint32>`** (CLI `--rand-seed N`) (opt-in; there is no default seed, D63 update 2026-11-24) pins it: the state starts at that seed and the boot clock
`srand` (FUN_81003dd2, lr 0x81003dd2-0x81003ea0) is replaced by it, so the guest's clock reading is ignored; every other
`srand(x)` keeps x. Refused with `--online`. Without it the state starts at the `.data` value 1 and the boot `srand` takes the guest clock
(in `--deterministic` mode that clock is virtual: two runs gave the same `seed=6877`). **`W2048_TRACE_RAND=1`** prints every
call with the caller's link register, which is what names the call site:

```
[RAND] srand #1 lr=0x81003e97 seed=900 (effective=42)
[RAND] rand  #20 lr=0x812bd0cf val=258660947
```

Measured on `<private>/navigation/attract-mode-reenter.nav --attract-timeout 5` at 2,800 frames:

| | seed 42, three runs | seed 1337 |
|---|---|---|
| draws before the boot `srand` | 16 (`lr=0x81232083`/`0x812320ad`, alternating) | same |
| `srand` calls | 1, `lr=0x81003e97`, guest seed 900 | same |
| attract **track** pick | `rand #20`, `lr=0x812bd0cf`, value 258660947 - the **3rd** draw of the seed | `#20`, 1253858053 |
| attract **ship** pick | `rand #1962`, `lr=0x812bd32f`, value 1856222837 | `#1947` |
| `W2048_TRACE_RACE` track | `tower` (identical in all three runs) | `bridge` |

Two consequences worth keeping:

- **Nothing draws on the title screen per frame**, so the track pick is the third draw of the anchored
  seed in every run - no mode-entry hook, and no virtual clock, is needed for it to be reproducible.
  The 1,941 draws between the track pick and the ship pick happen inside track *loading*
  (XML/loaders), so the ship's draw index is a function of which track was chosen.
- **A live run is reproducible here without `--deterministic`**: the draws happen in loading code,
  not in the frame loop, so the fixed seed is enough. (The two-run determinism check at 20M blocks -
  239,258,427 IR instructions, identical summaries - covers the offline shape.)

**The emulator side** is in `src/renderer/patches/vita3k-libc-rand.patch`: `SceLibc.cpp` carries the same
LCG and honours the same two variables, and `load_self.cpp` leaves `libc.suprx`'s `srand`/`rand`
exports unregistered while either variable is set, so the eboot's import stubs stay `svc #0` and reach
the HLE. Rebuilt and measured: the emulator draws the same values (`#1 = 2104627054` for seed 42) from
guest code, with the same structure - 16 draws, one `srand`, then draws at a single site.

**What is still not verified: the emulator picks the same *content*.** It runs a different image -
its installed app is APP_VER 01.00, this recompilation is 01.04, so segment 0 is `0x504914` bytes there and `0x5181e8` here and every guest address differs.

## Guest clock offset (W2048_CLOCK_OFFSET_US, 2026-11-08)

`W2048_CLOCK_OFFSET_US=<us>` is added to `guest_time_us()` (thread.c), the one guest time base, in both clock modes (the
deterministic instruction clock and the realtime one). Everything the guest reads derives from it: sceKernelGetProcessTime
/ Low / Wide, `time()`, the vblank counter (`guest_vblank_count() = time / 16667`, so it is shifted too:
`sceDisplayGetVcount`, the pad's vcount), pad/touch timestamps, sleep and wait deadlines. The guest's own frame/update counters
only increment and are not shifted. The first frame's `dt` then reads as the offset (one huge dt at f1; the engine tolerated it).
Default 0 is bit-identical: make test OK, presented-frame hashes 1441/1441 identical to the pre-change binary. Used for ANOM-067: offsets of 1,200 s and 1,060 s did not trigger the corruption.
`recipe_attract_cycle` (tools/navigation/recipes) and `tools/attract_cycle_run.sh` are the load-count counterpart.
