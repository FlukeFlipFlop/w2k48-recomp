# Performance: `-O0` vs `-O2` throughput

> **Where the time goes now (summary, 2026-11-07, native-perf work paused).** Layer: our runtime, this machine, governor `performance`.
> Seed-43 attract race at 120 Hz (reference profile): frame median about 9.4 ms against an 8.33 ms budget, of which the guest host
> thread is about 6.6 ms (guest-thread time per frame, E2), the submit thread carries the renderer (D70, "Async submit thread"), and
> NGS is about 1.1 ms/frame on the guest thread. 60 Hz paced is stable once the host governor stops dropping frequency (ANOM-063,
> docs/notes/frame-pacing.md). Path: 10.5 ms (task 18/19) -> overlay 0x813bac40 (task 26-1, about -9 % guest time) -> `FN_VEC=1` (E2, -6.5 % frame, now the default; "E2" below). Rejected or
> not worth it: `FN_RECURSE` (E1, no frame-level gain, default 0), register promotion (task 12), dynarmic IR passes (task 10), overlay
> 0x812fc59a (26-2: estimate under 2 %).
> **Measured levers that remain**, none started: (1) re-transcribe the two overlays that still use `u128` (`813bac40`, `812e7d54`, about
> 2.5 % of samples) with `irv_*`; (2) the remaining `u128` lane-loop helpers (min/max, fused steps, estimates; "E2" below);
> (3) thread separation, D71 (designed, parked: NGS worker about -0.5 ms, render thread on its own host thread only if the `f` step-0
> measurement allows). Open upstream of any final claim: the sceNgsSystemUpdate stall and the ~34k-frame render corruption (private notes).

The project's first measured numbers for an optimised build. Compiled and run on this machine
on 2026-10-15, back to back, on the same workload so the two builds are directly comparable.

## Date and machine

- 2026-10-15, 17:06–17:14 local (-07:00).
- Intel Core i5-8600, 6 cores, 3.10 GHz; 16 GB RAM (15.9 GiB visible).
- Linux (Pop!\_OS), kernel `7.1.5-76070105-generic`, x86_64.
- gcc 13.3.0 (Ubuntu 13.3.0-6ubuntu2~24.04.1), GNU Make 4.3.
- The desktop session was busy throughout (load average 4.5–6.7, VS Code and a browser).
  The build uses 4 jobs and the runtime is single-threaded, so this shows up as wall-clock
  jitter rather than as a systematic bias.

## Method

### Compile time at `-O2`

Only the generated translation units were recompiled: the IR dump and the emission stamp
(`build/generated/.emitted-32`) already existed from the current `-O0` build, so deleting
the object directory forces a recompile with no re-walk and no re-emit.

```
rm -rf build/parts-32
time make -j4 CFLAGS='-std=gnu11 -O2 -w -Irecomp/runtime -Ibuild/generated'
```

The build was preceded by a `make -n` dry run with the same `CFLAGS` override, which reported
"Nothing to be done" — confirming that removing `parts-32` would trigger exactly the 33
compiles plus the relink, and nothing else.

### Throughput, both builds, identical workload

```
time ./build/w2048-recomp build/game/eboot.elf \
     --assets build/game/data --blocks 3000000 --quiet
```

Wall time is the `real` line of `time`; **blocks/s** and **guest instructions/s** are the final
summary's `blocks run` and `IR instructions` divided by that wall time. The `-O0` binary was the
pre-existing one from the Makefile default (`CFLAGS := -std=gnu11 -O0 -w ...`); it was measured
before the `-O2` relink overwrote it, so no `-O0` rebuild was performed (the brief said not to).

## Results

| build | compile time | run | blocks run | wall time | blocks/s | guest instructions/s |
|---|---|---|---|---|---|---|
| `-O0` | not measured — pre-existing binary, not rebuilt | 1 | 3,000,000 | 0.938 s | 3,198,294 | 59,360,217 |
| `-O2` | 447.3 s (7 m 27.3 s wall; 25 m 12.8 s user) | 1 | 3,000,000 | 0.415 s | 7,228,916 | 134,168,395 |
| `-O2` | (same build) | 2 | 3,000,000 | 0.412 s | 7,281,553 | 135,145,349 |

All three runs did byte-identical guest work — 3,000,000 blocks, 55,679,884 IR instructions,
49,264 imports called, 0 missing blocks, same final PC — so the comparison is like for like and
the `-O2` pair is a clean repeat. Run-to-run spread at `-O2` was 0.7% of wall time.

Supporting figures:

- `-O2` is **2.26x** (`run 1`) and **2.28x** (`run 2`) the `-O0` blocks/s.
- Binary size: 164,208,896 bytes at `-O0` → 79,534,888 bytes at `-O2`.
- Fixed startup (ELF load + init, measured with `--blocks 1`) is ~0.03 s, so roughly 7% of a
  0.41 s `-O2` run is process startup rather than guest execution; excluding it the marginal
  rate is ~7.8 M blocks/s.
- Compile cost averages 447.3 s / 33 units ≈ 13.6 s per translation unit at `-O2` with `-j4`
  (25 m 12.8 s of user time across the 33 compiles and the link, i.e. ~3.4 cores busy on average).

## Against the stated target

- 60 fps at ~240k blocks per presented frame implies **~14.4 M blocks/s**. Measured at `-O2`:
  **7.23–7.28 M blocks/s**, which is **50%** of that — a factor of **2.0x** short
  (≈30 fps equivalent at 240k blocks/frame).
- For context, the only figure available before this measurement was ~430k blocks/s at `-O0`
  *with tracing on*; with `--quiet` the `-O0` build measures 3.20 M blocks/s, so the old number
  reflects the cost of the trace output, not the interpreter.

## State of the tree after the measurement

- `build/w2048-recomp` is the `-O2` binary, relinked 17:13:40.
- `build/parts-32` now holds `-O2` objects, while the Makefile's default `CFLAGS` is `-O0`;
  the object directory name is keyed on the chunk count, not on the compiler flags.
- No source file was modified. The only deletion was `build/parts-32`, the object directory
  named in the brief; no git command was run.

## Cost model: choosing the cheapest run for a question (2026-10-19)

The three rates that decide every experiment here, all measured on this machine:

| Quantity | Rate | Where it comes from |
|---|---|---|
| guest time | **~18 M blocks per guest second** | 500M blocks = 28 virtual seconds (the run report) |
| plain runtime | **~8.5 M blocks/s** (was ~3.2) | 160M in 18.9 s, `-O2` runtime + hot part, 2026-10-22 |
| live runtime (Vulkan + NVIDIA) | **~8.5 M blocks/s** of guest work | 240M in 36.8 s with dumps, load phase 17 s per 200M |
| presented frames | **~0.11 M blocks per frame** in the boot flow | 82M presenting blocks -> 737 frames (2026-10-22) |

The last three were re-measured on 2026-10-22 (below); the numbers this table carried from 2026-10-19
(3.2 M blocks/s plain, 0.25 M live, 1.07 M blocks per frame) are kept in the tables further down for
the comparisons they belong to. The reason they moved is not the same machine: the dispatcher stopped
paying a binary search per block, and the runtime stopped being compiled at `-O0`.

Two consequences that were learned the expensive way in the sessions of 2026-10-19:

1. **"The bug is 20 seconds into the game" is not a cheap run.** 20 guest seconds is ~360M blocks,
   which is two minutes plain and **25-30 minutes live**. The blank frontend frame is at frame ~320,
   i.e. ~342M blocks, i.e. ~24 minutes of live run.
2. **So do not answer a pixel question with a live run.** A live run is 12x the cost of a plain one
   and produces a picture, not a cause. The cheap loop is: one plain run with `W2048_CAPTURE` at the
   frame of interest (2-4 minutes), then replay the capture for every question after that
   (about a minute a pass, and it can be bisected with a private capture-cutting tool).

What a long run *is* good for, and all it is good for: telling "the game ended" from "the game
stalled" (does the picture change at all between frame 375 and frame 600?), and building a control
count (scenes, draws, frames) whose stability shows a change did not disturb the guest. Both of those
were answered at 500M blocks; the 1B-block live run that followed added nothing and cost an hour.

## 2026-10-20: `-O2` with live rendering, and the parts-N rebuild gotcha

Rebuilt both binaries at `-O2` (the note above measured only the generated parts at `-O2`; this
time the runtime `.c` files were `-O2` too, by deleting `build/parts-32` and
`build/runtime-0` / `runtime-1` and passing `CFLAGS='-std=gnu11 -O2 -w -Irecomp/runtime
-Ibuild/generated'`).

- Correctness is preserved: 400M plain run reports 67 programs, 2,250 scenes, 3,412 draws,
  0 missing blocks - the same shape as the `-O0` build. 200M live reports 63 frames, 7,837 records,
  identical to `-O0`.
- Plain `-O2`: 400M blocks in **39.3 s = 10.2 M blocks/s** (about 2.26x the `-O0` rate).
- Live `-O2` 200M: **182.6 s** vs 216 s at `-O0` - only **1.18x**, because the run is 37.8 s of
  guest CPU and ~145 s of llvmpipe rendering. `-O2` shrinks the guest part; the software renderer
  dominates. Live speed needs a hardware GPU (docs/notes/environment.md), not `-O2`.

**Gotcha:** `build/parts-$(CHUNKS)` has no `mkdir` rule in the Makefile (only the runtime
object dirs do). `rm -rf build/parts-32` makes the next `make` fail with "No rule to make
target 'build/parts-32/guest_blocks_part000.o'". Recreate the directory by hand
(`mkdir -p build/parts-32`) before rebuilding.

## 2026-10-20 (post-reboot): the GPU is back, and it did not speed up live runs

After the reboot fixed the driver mismatch (docs/notes/environment.md), a 200M live run on the GTX 1080
(`W2048_LIVE=1 W2048_PORT_NOMAP=1 W2048_LIVE_WINDOW=1`, `-O2`) measured:

| | llvmpipe (-O2) | NVIDIA GTX 1080 (-O2) |
|---|---|---|
| wall | 182.6 s | 183.9 s |
| user (guest CPU) | 37.8 s | 41.3 s |
| sys | 2.8 s | 15.5 s |
| frames / records | 63 / 7,837 | 63 / 7,837 |

Correctness is preserved (same 63 frames, same 7,837 records, 67 programs). The renderer logs
"Vulkan device: NVIDIA GeForce GTX 1080". But wall time is unchanged, so **rasterization was never
the live bottleneck**: the run is ~41 s of guest CPU and ~127 s of unexplained wall-clock gap on
both drivers. `-O2` and the GPU both leave that gap untouched. The gap is not the deterministic
clock's nanosleep (that path only runs with `--realtime-vblank`). See ANOM-019; the check that
would explain it is a gdb stack sample of the live run mid-flight (GUARDRAILS rule 22).

## 2026-10-21: Analysis of Turnover Bottlenecks, -O2 vs -O0, and Fast-Forwarding Busy Waits (DECISIONS D31)

### Why -O2 is not the solution for development turnover
The recompiler emits C functions that represent reconstructed machine instructions:
```c
c->r[0] = ...;
c->r[1] = ...;
```
GCC's optimizer (`-O2`) achieves at best a 2.2x to 2.3x speedup on this workload because the code is
predominantly context struct loads/stores, bit manipulation, and arithmetic. However, compiling the 32
generated parts at `-O2` takes **7.5 minutes**, which destroys interactive development and testing
turnover. `-O0` compiles in seconds, so `-O0` remains the default during active development.

### Why memory snapshots / checkpoints are deferred
While taking a memory/register snapshot at block 350M would allow instant resumption near `Boot Connect`,
the codebase is still in an active phase where HLE stubs, memory mappings, thread management, and GXM
descriptor formats are evolving rapidly. A static memory snapshot would become invalid and stale on
almost every commit, creating high maintenance overhead. Snapshots are deferred until the runtime and
HLE interfaces stabilize.

### The real bottleneck: user-space busy-wait loops in deterministic mode
Profiling a 192M run reveals the primary driver of execution time:
- `sceKernelGetProcessTime`: **5,000,006 calls** (first from `0x812ddc3b`)
- `sceDisplayGetVcount`: **2,499,976 calls** (first from `0x812ec2af`)

The game implements frame pacing and screen delays via user-space busy-wait loops:
```c
do {
    now = sceKernelGetProcessTime();
} while (now < target);
```
In deterministic mode ($K = 3.75\text{ ns/instr}$), `now` advances *only when instructions execute*.
To simulate 20 virtual seconds (the boot sequence up to frame 337), the CPU is forced to burn
**~380 million blocks** mostly spinning in these do-nothing loops.

### The solution: Fast-forwarding busy waits
When a thread repeatedly polls `sceKernelGetProcessTime` or `sceDisplayGetVcount` in a tight loop
without intermediate context switches, GXM draw submissions, or other thread progress, the runtime
can detect the spin and grant an immediate virtual time jump (`clock_skipped_us += delta`, e.g. toward
the deadline or next vblank). This will collapse millions of spin-loop iterations into a few calls,
cutting turn-around time from minutes to seconds.


## 2026-10-22: the live wall-time gap was the batch drain, not presentation (ANOM-019 fixed)

A live run used to spend several times its guest CPU time in wall clock. The split, measured with
`W2048_TRACE_LIVE_TIME` (port_live.cpp / port_commands.cpp) on a 159M-block run, was not where anyone
had looked:

| | before | after |
|---|---|---|
| wall | 87.2 s | **54.9 s** |
| user (guest CPU) | 58.0 s | 54.7 s |
| presenting phase (from block ~158M) | 30.3 s | **0.2 s** |
| frame callback (`update_live_input`, `flush_scene`) | 0.0 s | 0.0 s |
| `render_frame` + `swap_window` over 13 frames | 0.0 s | 0.0 s |
| voluntary context switches | 535,876 | 8,523 |
| records / frames / presented | 1626 / 13 / 13 | 1626 / 13 / 13 |

The 30.3 s sat in the guest's own time *between* frames, i.e. inside `w2048_live_submit`, and it is
1,613 non-frame records x 20 ms: the live sink passed `drain_ms = 20` to `port::submit_record`, and
`renderer::process_batches` waits out its whole budget when its command queue is empty (it is the
emulator's render thread idling for the next batch). The live sink submits from the guest's thread,
so nothing follows to wait for. Submitting with `drain_ms = 0` removed it; behaviour is identical
(same record, frame and presented counts).

Consequences for the numbers in this note:

- **Live rate, boot flow:** a 240M-block run now takes 84.9 s wall (78.9 s user, 94 % CPU) and
  presents 737 frames with 88,411 records; a 400M-block run takes 141.3 s wall (122.4 s user) and
  presents 2,089 frames. That is **2.83 M blocks/s** end to end.
- **Presentation is 0.54 ms per frame** (`swap_window` 0.4 s over 737 frames, `render_frame` 0.0 s),
  and the vendored renderer already forces `PresentModeKHR::eImmediate` - VSync, mailbox and
  presentation threading are not levers here.
- **Guest pacing is now right in the boot flow:** `W2048_TRACE_FRAME_TIME` reports a 16.7 ms frame
  period (mean 16,677 us, median 17,157 us) and **1.00 vblank per frame** through the warning and
  card phases; the 66.7 ms `dt` clamp of ANOM-022 is not hit there.
- **Real time:** 82M blocks of presenting phase over 737 frames is 111k blocks/frame; at the measured
  -O0 rate that is 39 ms of host time per 16.7 ms guest frame (0.43x real time). At the -O2 rate
  measured above (10.2 M blocks/s) it projects to 10.9 ms + 0.54 ms of presentation, i.e. ~1.4x
  headroom - **a projection, not a measured live -O2 run**; the tree stays at -O0 for turnover.

The same budget as the original observation, after the fix (200M blocks, `/usr/bin/time -v`): wall
**66.5 s**, user 62.5 s, sys 0.7 s, 95 % CPU, 510 frames, 60,476 records - against wall ~184 s,
user ~41 s, 63 frames, 7,837 records before. The wall/CPU gap fell from 143 s (78 % of the wall) to
4 s (6 %).

## 2026-10-22: the loader phase, 2.90 -> 4.29 M blocks/s (dispatcher work, not the named hotspots)

The measurement and the reasoning are in the investigation log (private); the
numbers that belong here are the rates. Same deterministic command each time
(`--blocks 160000000 --spin-limit 0`, 99 % CPU, +-0.2 s run to run):

| configuration | wall | user | M blocks/s |
|---|---|---|---|
| baseline | 55.25 s | 54.98 s | 2.90 |
| + LED fast path (`sceKernelSetGPO`) and an import-window range test | 50.63 s | 50.50 s | 3.17 |
| + direct-mapped block lookup cache | 40.37 s | 40.04 s | 3.97 |
| + XML splitter loop chaining and gated per-block diagnostics | **37.07 s** | **36.95 s** | **4.31** |

That is **1.49x** (37.07-37.51 s across four runs of the final code), with the guest state identical
in every reported field (IR instructions
2,260,336,565, imports 5,102,648, final pc 0x812e9178, spin grants, vblanks, GXM and thread
counters). End to end with the renderer attached: a 200M live run goes from 66.49 s to 45.30 s and a
240M live run with frame dumps from 84.93 s to 58.87 s, with the same records, frames and pixels.

Two consequences for the cost model at the top of this note:

- **A live run's rate is now ~4.3 M blocks/s at -O0**, not 2.83; the 20-second boot window costs
  ~145M blocks instead of 220M.
- The remainder is the guest code itself at `-O0` (14.6 IR instructions per block, each a handful of
  context loads and stores). `-O2` remains the 2.26x lever, and the tree still stays at `-O0` for
  build turnover.

## 2026-10-22: the runtime was compiled `-O0`, and that was most of the cost

`CFLAGS := -std=gnu11 -O0 ...` was applied to the runtime as well as to the 32 generated parts. The
comment justifying `-O0` is about the *parts* (one C statement per IR instruction, 32 units, 4-5
minutes at `-O2`); the runtime is nine small files that compile in 3.1 s at `-O2` with `-j4`, and its
dispatcher runs once per block. `RUNTIME_CFLAGS := -O2` (and `-O2` on the hottest generated part,
part000) changes the plain 160M-block loader run as follows:

| configuration | wall | user | M blocks/s |
|---|---|---|---|
| all `-O0` | 37.07 s | 36.94 s | 4.32 |
| part000 `-O2` | 34.72 s | 34.59 s | 4.61 |
| runtime `-O2` | 20.89 s | 20.77 s | 7.66 |
| **runtime `-O2` + part000 `-O2`** | **18.86 s** (four runs, 18.84-19.00) | **18.75 s** | **8.48** |

**1.97x** on the loader phase, with every reported counter identical (IR instructions 2,260,336,565,
imports 5,102,648, final pc 0x812e9178) and `make test` 6/6. End to end with the renderer: a 200M
live run goes 45.30 s -> **23.91 s** (load phase 37.6 s -> 17.3 s) and a 240M live run with frame
dumps 58.87 s -> **36.83 s**, with the same records, frames, boot markers and pixels.

Two consequences for how runs are sized now:

- **A 20-guest-second window is ~145M blocks and ~17 s plain**, not two minutes. The old advice
  ("do not answer a pixel question with a live run") still holds in kind, but a 240M live run is now
  under 40 s, so the practical gap between plain and live has closed to about 2x.
- The gain is in the *dispatcher*, not the generated code: part000 is 47.7 % of the blocks but only
  6.3 % of the time at `-O0` and 9.8 % once the runtime is optimised. Compiling the other 31 parts at
  `-O1` (about twice the `-O0` emit) is the next question, and is not measured yet.

## The `01.04` loading phase: where its blocks actually go (2026-10-24)

Measured with `W2048_TRACE_HOT=40` over 100M blocks under `W2048_FN_DISPATCH=1`
(the investigation log, private, has the table). Two
numbers change how the next wave should be aimed:

- **The allocator family is about 51% of the phase**, the parser (`0x812de*`) about 32%. The hottest
  single function is the heap's block-list walk `FUN_812e3bd8` at **30.8%**, whose hot blocks
  (`0x812e3d18`, `0x812e3d20`, 7.77M each) are the free-list scan `r11 += 4; r7 += 1; cmp`. The
  4-block XML byte scanner the `01.00` fast path targeted is a minority of the cost here, which is why
  that fast path was not ported.
- **The dispatch shape is worth 6.7x on the same work**: 100M blocks take 2,894 ms through the block
  dispatcher and 434 ms through `W2048_FN_DISPATCH=1`, with identical IR instruction counts. Since
  the slice now re-arms (ANOM-034), that is the fast shape on the *default* slice.

And one negative result worth keeping: transcribing the hottest function into an overlay measured
**nothing** (446-453 ms vs 435-489 ms over four runs each way). The emission is already `-O2` C, so an
overlay that copies it cannot be faster; only code that *differs* - a fused loop, the per-instruction
flags dropped - is, and that changes the block accounting and therefore belongs behind
`W2048_FAST_LOAD=1`.

## `W2048_FAST_LOAD=1`: the heap walk's budget, not its code (2026-10-24)

`overlay_fn_812e3bd8` in `hotspots_top10.c` (private companion repo, PRIVATE_DIR) implements the `01.04` loading phase's
hottest function - the heap's block-list walk, 30.77% of a 100M-block boot - and charges its three-block
cycle (`0x812e3c0e`, `0x812e3d18`, `0x812e3d20`) **nothing** when `W2048_FAST_LOAD=1`, one block per call
instead of one per iteration. The guest runs the same code; only the budget accounting changes.

| run | wall | IR instructions | progress |
|---|---|---|---|
| 100M, off | 454 ms | 1,245,681,866 | in the heap walk (`0x812e3d32`) |
| 100M, **on** | 537 ms | 1,289,899,160 | in the parser (`0x812dea1c`) |
| 400M, off | 2,858 ms | 7,144,179,605 | 1,864 files / 642 MB |
| 400M, **on** | 3,046 ms | 7,641,888,195 | **2,228 files / 801 MB** (+19.5%) |

The same block budget buys 19.5% more loading. Wall time does not improve - the saving is blocks, which
is the point: a survey budget in blocks was being spent inside a free-list walk, and `--blocks` is how
every investigation here is sized. Off by default; a fast-load run must never be compared with a parity
run.

**`W2048_FAST_LOAD` needs `W2048_FN_DISPATCH=1`.** An overlay is a link-time replacement for the
emitted `guest_fn_<addr>` function, so it only runs on the function-dispatch path; the default
block-per-block dispatcher calls the per-block code and the overlay - and therefore the flag - never
executes. A fast-load measurement without fn dispatch reports the flag as having no effect at all,
which is exactly what three runs of task 34 did before the cause was found.

### The three hot loading functions, collapsed (2026-10-24)

Task 30's faithful overlays of the parser (`0x812de66e`, 33 blocks) and the two heap paths
(`0x812e3b14`, 24 blocks; `0x812e3d32`, 80 blocks) now charge **no block** for the blocks that belong
to a cycle, via `ov_block_loop`: 28 of the parser's 30 labelled blocks are in cycles, 3 of the
allocator's 24 and 5 of the split path's 83. The instruction count is *not* collapsed - a measurement
that under-counts work because the pacing changed would be worse than no measurement.

| 400M blocks, `W2048_FN_DISPATCH=1` | files | bytes | IR instructions |
| --- | --- | --- | --- |
| `W2048_FAST_LOAD=0` | 1,864 | 643 MB | 7,144,179,605 |
| `W2048_FAST_LOAD=1`, before this change | 2,228 | 801 MB | 7,641,888,195 |
| `W2048_FAST_LOAD=1`, after | **2,686** | **1.00 GB** | 8,490,351,556 |

That is +20.5% over the heap-walk collapse alone and +44% over the flag off, at an unchanged budget.
Parity is unaffected because the collapse is off by default, and the *sequence* of guest I/O is
unchanged as well - the first 6,000 FIOS operations of the two runs are identical once the host
pointers (which ASLR moves) are ignored.

The next two hottest candidate functions identified during the loading profile (Task 42 definition) are:
- `FUN_812de35c`: **5,559,268 blocks (5.75%)** - XML parser character validator (27 blocks)
- `FUN_812ddd38`: **5,266,326 blocks (5.45%)** - XML string tokenizer/search (37 blocks)
Together they account for **11.20% (~10.8 million blocks)** of the boot loading phase. If additional fast-load
throughput is needed, these two can be overlaid in `hotspots_top10.c` (private companion repo, PRIVATE_DIR) with their inner scan
loops routed through `ov_block_loop`.

## The attract-game baseline: 18 draws a frame, and the allocator is a fifth of the blocks (2026-10-25)

The first in-race measurement anyone has, taken while verifying attract-mode rendering
(`callgraph-56`). It is a baseline, not a race: the world is created without a track (ANOM-038, at the time; tracks load since and the entry is archived as moot), so
what it renders is the engine's empty scene.

| run | blocks | draws | display callbacks | draws/frame | scenes/frame |
|---|---|---|---|---|---|
| live, real-time pacing | 334M (stopped, ANOM-042) | 14,317 | 931 | **15.4** | 10.0 |
| live, deterministic clock | 560M | 40,474 | 2,228 | **18.2** | 9.8 |

That 18 is the number to beat: the brief for a race expects > 500 draws per frame.

### A campaign race, started from the frontend by hand (2026-10-28)

The first measurement on a race the game itself started, not attract: `2048 - Event 1` on track
`tower`, reached by the recorded navigation `<private>/navigation/race-tower-2048-event1.nav` and
replayed headlessly (the old `run-navigation.sh`, since replaced by `tools/nav.py`) with `W2048_TRACE_DRAW=1`, counting draws between
`port-trace: frame N closed` markers (52,346 draws over 2,400 frames).

| window | draws/frame |
|---|---|
| frontend (frames 1-199) | 8.1 |
| the race, from the last tap onward | **37.1** steady (max 38) |

So a hand-started race draws about four times the frontend and about twice the attract run above, and
still an order of magnitude below the > 500 a race should produce: the track loads
(`environments/tower/...`), yet most of the scene's passes are never issued. The identity of the race
came from `W2048_TRACE_RACE=1` (`track="tower" mode="2048 - Event 1" [ok]`); ANOM-047 did not fire on
this route (639M blocks, 59 guest seconds, ended by closing the window).

Pacing over the same runs: **2.03 vblanks per present** (4,523 / 2,229) deterministically and 2.21
real-time, against a console's 1:1; the cleanest real-time run measured ~40 fps (1,268 presents over
1,908 vblanks = 31.8 s of guest time). Audio in the race window: 1,033 buffers, **0 non-silent**.

Hotspots (`W2048_TRACE_HOT=30`, 307M blocks, by block count):

| function | share | note |
|---|---|---|
| `FUN_812e3bd8` | 13.32 % | pool allocator |
| `FUN_81231046` | 8.63 % | container / lookup |
| *(no lifted owner)* | 7.11 % | |
| `FUN_81003dd2` | 5.42 % | frontend item update |
| `FUN_812e7d54` | 5.42 % | scene-graph walk |
| `FUN_812e3d32` | 4.68 % | pool allocator |
| `FUN_812e3b14` | 4.00 % | pool allocator (free-list insert) |

The allocator family (`FUN_812e3b14`/`FUN_812e3bd8`/`FUN_812e3d32`, all reached from the same class
of code identified in `callgraph-53`) is **~22 % of every block**, more than any game system, and is
a port-side optimisation target that does not depend on the missing track.

## Recompiler and Dispatch Optimizations (2026-11-02)

Implemented as follows:

### 1. In-Engine Statistical Sampling Profiler (`W2048_PROFILE_FN=1`)
- Enabled via `W2048_PROFILE_FN=1`.
- Unlike `W2048_TRACE_HOT` (which forcibly fell back to single-block dispatch at ~4.3 M blocks/s),
  the sampling profiler in `src/runtime/profiler.c` operates at 1 kHz (`ITIMER_PROF` / `SIGPROF`)
  directly under full function dispatch (`W2048_FN_DISPATCH=1`).
- Records both statistical CPU samples (host thread PC mapped to guest function) and dispatch chain
  volume (blocks executed per chain).
- On process termination (window close, SIGTERM, or budget limit), flushes a top-50 hotspot report
  to `stderr` and writes `<scratch>/profile-fn.txt`.
- Attract-mode profiling showed 100% of non-idle CPU spent in guest recomp code (>90% guest vs <10%
  Vulkan/renderer).

### 2. Fast-Path Memory Access (`src/runtime/guest.h`)
- Memory load/store helpers (`ir_read16_impl`, `ir_read32_impl`, `ir_read64_impl`, and write
  counterparts) updated to use `typedef ... __attribute__((aligned(1), may_alias))` direct pointer
  dereferences instead of `memcpy`. Eliminates local stack frame setup and stack canaries in GCC.
- `ir_watch_read` branch and range checking compile-time gated by `#if W2048_ENABLE_WATCH_READ`.
- Enabled via `make WATCH_READ=1`. By default (`WATCH_READ=0`), `ir_watch_read` is completely elided
  at compile time, saving global loads, range comparisons, and conditional branches on every guest read.
- `main.c` warns if `W2048_WATCH_READ` is requested when the binary was built with `WATCH_READ=0`.

### 3. Block Budget Check Hoisting (`src/recompiler/emit_fn_c.py`, `FN_HOIST_BUDGET ?= 1`)
- Hoists the `if (ir_chain_full(c))` check to function entries and intra-procedural CFG backward edges
  (loop headers).
- Straight-line forward blocks execute without per-block budget branches, allowing GCC to optimize
  register allocation and vectorize straight-line sequences.
- Bisection knob: pass `make FN_HOIST_BUDGET=0` to force checking on every block.

### 4. Throughput Benchmark (100M Blocks, `W2048_FN_DISPATCH=1`)
- Workload: `w2048-recomp --assets build/game/data --blocks 100000000 --quiet`
- Wall time: **0.427 s** (0.406 s user, 0.021 s sys).
- Throughput: **234,192,037 blocks/s** and **2.91 billion IR instructions/s**.
- Unit tests: all 18 test suites passing (`make test`).
- Live attract-mode: verified running cleanly to TitleScreen at 60 Hz with 0 audio drops.


## A race frame under `perf` (2026-11-05)

Layer: our runtime and the ported renderer, measured on this machine. Scene: the `--rand-seed 43
--attract-timeout 5` attract race (track "mall", ~600-750 draws a frame), reached with a scratch
`nav.py` recipe, windowed, `perf record -F 999 -p <pid>` for 10-15 s inside the race. The main thread
is on-CPU 99% of the wall time (`perf stat --per-thread`), so the profile accounts for the frame.
`perf_event_paranoid=2` here: `-g`/dwarf call graphs fail ("Failure to open any events") and `gdb -p`
is blocked by `ptrace_scope`, so callers came from an `LD_PRELOAD` `getenv` counter and the source.
All guest threads run as fibers on the one host main thread, so "guest" includes audio_out,
SndStream, NGS/ATRAC9 decode and the guest render thread, not only game logic.

Self time by bucket, before the fixes below (texture protection already on):

| Bucket | Share | Largest members |
|---|---|---|
| Translated guest code (`guest_fn_gen_*`) | 56% | `812fc59a` (ComputeTransform, 5.5%), `812fc39e` (5.0%), `8118c300` (3.4%), `813bac40` (2.7%) |
| Runtime: HLE, GXM, dispatcher | 9% | `h_system_update` 2.8%, `route` 1.1%, `main` 1.0% |
| `getenv` + `strncmp` | 7.7% | per-record and per-call lookups, see below |
| Other in-binary | 7.7% | `rs_read` 2.8% (NGS resampler), `biquad_run` |
| Vita3K renderer | 6.6% | `check_bound_texture` 2.2%, `vulkan::draw` 1.1% |
| libc `mem*`/mutex | 4% | |
| Vulkan driver | 3.4% | |
| PVRTC decompress (CPU, on the guest thread) | 3.0% | `PVRTDecompressPVRTC` 1.4% |
| vdso (clock reads) | 2.3% | |

What changed:

- `W2048_TEXTURE_PROTECT` is now on by default (`port_state.cpp`): ~32 us per bind to ~16 us. Race
  frame 38.9 -> 29.8 ms (submit 17.8 -> 8.6 ms). Checked by eye in races and menus.
- `getenv` was looked up per record and per call: `W2048_LIVE_SKIP` and `W2048_TRACE_EXEC` 7.8 M
  times each in one 60 s race, plus `W2048_TRACE_LIVE*`, `W2048_TRACE_MATH`, `W2048_TRACE_GXM` and
  `W2048_NGS_DEBUG`. All are now read once. `getenv` fell from 7.7% to 0.01%; race frame 29.8 ->
  25.5 ms (submit 5.7 ms, guest 17.6 ms). One run per state, so +-1 ms.

Next, in order: the animation code at `0x812fc59a`/`0x812fc39e` (11% together) is the largest single
cost; PVRTC decompression and texture uploads on the guest thread; `h_system_update`; then moving
submit to its own thread (frame time becomes max(guest, submit) instead of the sum).

## NEON float add/sub/mul: SSE fast path (2026-11-05)

Layer: the runtime's `guest.h`. The hot animation code (`FUN_812fc39e`, `FUN_812fc59a`: quaternion to
matrix, 4x4 multiplies; 11% of a race profile) is NEON, and every NEON float op was a four-lane loop
(extract lane, flush denormal input, op, canonicalise NaN/flush result, shift back into a u128).
`guest_fn_gen_812fc39e` was 32 KB of x86 for 458 bytes of Thumb.

`ir_vec_add32/sub32/mul32` now run one SSE instruction and keep the result when no input and no
result lane is a NaN or a denormal (the only cases where ARM's standard FP environment and plain
x86 round-to-nearest differ); otherwise they call the old lane loop, kept as out-of-line cold
`*_scalar` functions. `ir_vec_neg32/abs32` are XOR/AND masks. VMLA/VMLS are mul+add in the IR (not
fused), so they take the same path.

Checks: `src/runtime/tests/test_neon_fast.c` (6.0 M fast-vs-scalar comparisons incl. NaN payloads, denormals,
min-normal/max-finite boundaries, one odd lane in four; plus a timing line, 1.9-2.3x on a dependent
chain); opcode fuzzer output identical before and after (FPVectorAdd32/Sub32/Mul32/Neg32/Abs32 green,
the same 2 unrelated opcodes mismatch as before); a 9 B-block offline run (boot and menus only,
`W2048_FN_DISPATCH=1 --rand-seed 43`) byte-identical before and after.

Result (seed-43 attract race, two runs): frame 25.5 -> 20.6 / 21.2 ms (40.6 -> ~50 fps), guest
17.6 -> 12.8 / 13.0 ms, submit unchanged (5.7 ms). `guest_fn_gen_812fc39e` 32246 -> 16918 bytes and
5.3% -> 2.3% of samples; `812fc59a` 5.5% -> 3.3%.

Open: `-ffp-contract=off` is not set in `CFLAGS`; gnu11 defaults to `fast`, so a build that targets an
FMA-capable CPU (`-march=native`) could fuse the unfused VMLA in both paths. Set it before any
compiler-flag experiment. The `vpush`/`vpop` block copy (16 `ir_get_vector` calls per prologue) lives
in `emit_c.py` and is a separate step with its own fuzzer gate.

## `audio_out_thread`: 26% of blocks, 0.2% of the time (2026-11-05)

The stall report's per-thread block counts (main 3.77 G, audio_out 1.90 G, render 1.55 G) read as if audio
were a quarter of the guest work. It is not: `audio_out_thread` (`FUN_8135c6d0`) fills a 512-sample buffer by
calling the game's `TickCallback` (`FUN_813581e4`, ~3.8 k short blocks, ~94 times a second) and then
`sceAudioOutOutput`. In the race profile those functions are 0.15% and 0.01% of samples. The audio cost is
the host-side NGS render: `h_system_update` 2.3% + `rs_read` (resampler) 1.8% + `route` 0.6% + `biquad` 0.15%,
about 5% of the main thread (~1 ms a frame). 77% of the audio buffers in a pacing summary are silent
(`91780 silent of 118561`), so skipping the render of voices with no audible output is the lever, if audio
ever matters; nothing is wrong with the thread. Functions are in the private notes.

## The race-start stalls: CPU PVRTC decoding on the bind thread (2026-11-05)

Layer: Vita3K's renderer (`texture/format.cpp` -> `texture/pvrt-dec.cpp`), run on our guest thread.
The frames over 50 ms in a race are not mid-race: they cluster at its start (a ~200-300 ms guest
stall at the load, a ~500 ms submit at the first 351-draw frame, then a burst of 90-320 ms submits
while the draw count ramps 455 -> 1128). `W2048_TRACE_RECORD_COST=1` now prints any single record over
30 ms (`live: slow record N ms: frame F op O state S ...`); every one of them was a
`SetState(Texture)` bind, ~34 ms for the 1024x1024 ones, 66-168 ms for the 2048x2048 ones - the CPU
PVRTC decoder at ~32 ns a pixel. A race decodes 86 512x512, 33 1024x1024 and two 2048x2048 textures
(`W2048_TRACE_PVRT=1`), all on first use.

Fix: `PVRTDecompressPVRTC` splits the word rows over up to 8 threads for textures of 64 K pixels or
more (rows write disjoint pixels and only read the compressed data). `W2048_PVRT_THREADS=1` is the old
single thread. Carried in `src/renderer/patches/vita3k-pvrtc-parallel.patch` (on top of
`vita3k-pvrtc-linear-stride.patch`; it reverse-applies to the tree). Check: a standalone program
decoding random data in 12 size/mode/layout combinations gives the same hash for the original code,
the new code on 1, 3 and 8 threads, and the default (3.1x faster at 8 threads on that mix).

Result (seed-43 attract race, two runs each, before = after NEON): single records over 30 ms 37 -> 4
(worst 168 -> 59 ms); frames over 50 ms 24/22 -> 8/9 (worst 500 -> 230 ms); steady race frame
20.6/21.2 -> 18.2/19.5 ms. Remaining (the guest stall at the load was the synchronous pipeline-cache save, fixed 2026-11-06, last section): a ~200-230 ms guest stall at the load (~frame 1830), a ~200 ms submit at the first race frame (351 draws, many mid-sized decodes and pipeline
creations), and a ~80-110 ms burst while the draw count ramps. A persistent cache of decoded
textures would remove the decode on later runs; not done.

## `vrsqrte`/`vrecpe`: the estimate tables were a search loop (2026-11-05)

`perf annotate` of `guest_fn_gen_812fc39e` after the NEON fast path put ~58% of that function in four
instructions (`add; imul; imul; jbe`): `ir_rsqrt_estimate_table` (guest.h), the table behind `vrsqrte`,
found each entry by a linear search from 512 upward (up to ~500 steps) on every lane of every call (the
quaternion normalise at the top of the function). It is a pure function of a value in [128, 512), so
`ir_rsqrt_estimate_table` and `ir_recip_estimate_table` are now 512-entry lookup tables generated from the
original functions (kept as `*_compute` and compared entry by entry, inputs 0..4095, in
`src/runtime/tests/test_neon_fast.c`). The `vpush`/`vpop` prologue (16 vector reads) is not the cost; that item
is dropped.

Checks: `make test`; opcode fuzzer output identical to the baseline (`FPVectorRSqrtEstimate32` and
`FPVectorRecipEstimate32` green, ~2000 cases each); the 9 B-block offline run (boot and menus,
`W2048_FN_DISPATCH=1 --rand-seed 43`) byte-identical to the pre-NEON run.

Result (seed-43 attract race, two runs): frame 18.2/19.5 -> 17.8/16.2 ms, guest 12.1/12.7 -> 11.1/11.0 ms
(the race now averages ~58-64 fps over its steady stretches). `guest_fn_gen_812fc39e` is out of the top of
the profile. Top now: a vdso clock read (`0xa68`, 3.8%: the guest's process-time calls), `check_bound_texture`
3.2%, `guest_fn_gen_812fc59a` 2.9%, `h_system_update` 2.6%, `rs_read` 2.4%.

## Texture lookup cache and clock reads (2026-11-05)

From a dwarf call-graph profile of a race (`perf_event_paranoid=1`):

- `find_texture` (`gxm.c`) was a linear scan over every texture the game ever initialised, called on each
  bind (`check_bound_texture`, 3.2%) and from ~25 texture getter/setter imports. A 1024-slot direct-mapped
  cache sits in front of it: a hit is validated against the table (used, same address), a "not in the table"
  answer is trusted only while `texture_generation` is unchanged (it advances when a texture is created and
  at `gxm_init`). Textures are never freed, so a hit cannot go stale.
- `clock_gettime` was ~5% of a race: half inside the NVIDIA driver (`swap_window`), ~2% our own
  `steady_clock::now()` - four reads per record in `submit_record` for the opt-in split and one in
  `w2048_live_submit` for `W2048_TRACE_RECORD_COST`. Those are read only when the option is on; the
  per-record scope timer that feeds the pacing log's `submit` column stays.

Result (seed-43 attract race, two runs): submit 4.4/4.5 -> 3.8 ms, guest 11.0/11.1 -> 10.4/10.6 ms; frame
16.2/17.8 -> 16.5/16.7 ms, i.e. pinned at the 60 fps vsync interval (guest + submit ~14.3 ms of the 16.7).
Further speedups now show as headroom, not as fps. Remaining named costs: the NVIDIA driver's present
(`swap_window` 3%), `BufferTrapping::access_buffer` memcpy in `draw` (1.3%), the NGS render (~5%),
`guest_fn_gen_812fc59a` (2.9%).

## The race-start guest stall: a synchronous pipeline-cache save (2026-11-06)

Layer: Vita3K's Vulkan `PipelineCache` as used by our runtime (`w2048_live_note_race_start`, called from
`fios.c` when the race's first file opens). Reproduced with the navigation harness
(`python3 tools/nav.py run recipe_attract_loop --attract-timeout 5 --rand-seed 43`, seed-43 "mall"
race): a 185-315 ms frame with 12 draws and `guest:` ~ the whole frame, at the TitleScreen ->
InGame2048 change (~frame 1820-1840).

How it was found: `perf record -p` showed the main thread nearly idle for the stall, so it was neither
guest code nor the idle sleep (`W2048_TRACE_IDLE=1`, new: prints each host idle sleep over 1 ms with the
soonest thread, what it waits on and its LR - the whole run slept 3.4 s and no single sleep was long).
The stderr log of the same run had `Saving pipeline recipes` / `Saving pipeline cache` twice within
150 ms at exactly that frame.

Cause: `save_pipeline_cache()` on the guest thread wrote `pipeline-cache-vk13.dat` (26 MB) and the
recipes file, ~85 ms each time, and the race start calls it twice (two files open as the race starts).

Fix (`src/renderer/patches/vita3k-async-cache-save.patch`): `save_pipeline_cache()` is a no-op when the
pipeline and recipe counts are unchanged since the last save, and otherwise takes a snapshot on the caller
(shader hashes, recipes serialised to a buffer, `getPipelineCacheData`, the pipeline hash list; 13 ms) and
writes the three files from a background thread, joined before the next save and in `cleanup()`. The
files are the same: recipes 762,604 bytes before and after, cache 26,340,949, and the next start
precompiled 1524/1524 pipelines from them.

Result (same scene): the 195-315 ms guest stall at the load is gone; no frame near it exceeds ~25 ms.
Remaining over 50 ms: the ~200 ms submit on the first race frame (351 draws) and the 100-130 ms submits
while the draw count ramps. Not checked: that a save in flight at process exit finishes (the thread is
joined by the member's destructor, `exit()` before that would cut the file; the next run would then
ignore a short cache).

## Native-perf baseline and task 9 (2026-11-06)

Layer: our runtime, measured on this machine (i5-8600), seed 43. Raw outputs and summaries are in the investigation logs (private): before, and
after task 9's fusion, `FN_FUSE=1`, binary of 2026-11-06 16:12, git 39a1ff5). Plan and gates: private notes; codegen background: [codegen-quality.md](codegen-quality.md).

**The headless `race` mode is unpaced.** `tools/perf_bench.sh race` drives `nav.py` headless and the
run is not held to 60 Hz (about 12.6k frames in 180 s, `vblank_wait` near 0, mean 68-76 fps). Its
frame, guest and submit milliseconds are therefore compute cost, comparable between builds, and not
the 60 fps gate. The gate needs a paced run (`--windowed`, or the live binary without nav). The
"over 22 ms" share also counts vblank skips, so it is inflated. The pacing log has no per-frame line:
median and p95 are over the 60-frame interval means.

| steady race, 10.2k frames (headless, unpaced) | baseline | after task 9 |
|---|---|---|
| frame ms, median / p95 | 14.35 / 18.10 | 12.60 / 17.85 |
| guest ms, median / p95 | 9.10 / 10.80 | 8.50 / 10.85 |
| submit ms, median / p95 | 2.80 / 4.70 | 2.60 / 5.20 |
| mean fps | 69.9 | 76.4 |
| frames over 22 ms | 3.24 % | 1.84 % |

The median guest time drops 0.6 ms (6.6 %); p95 is flat. One baseline run and one after-run each, so
the 1.4 pp stutter difference is not established (the baseline's own `profile` run, an older live binary, gave 4.52 %,
which suggests the run-to-run spread is of that size).

| other gates | baseline | after task 9 |
|---|---|---|
| `tput` (100M blocks, `W2048_FN_DISPATCH=1`, min of 3) | 0.472 s, 211.9 M blocks/s (90.5 %) | 0.468 s, 213.7 M blocks/s (91.2 %) |
| `long` (9 B blocks, seed 43) | 186.6 s | 172.6 s, stderr identical to the baseline (170 lines) |
| `equiv` (G3, 100M, `--slice 0`) | block path 2.91 s, fn 0.49 s | 2.91 s, 0.48 s; identical to the baseline |
| `race-offline` (G4b) | race named, census list reached | same; 0x812fc59a still 897 calls |

`tput` is 91 % of the 2026-11-02 reference (0.427 s, 234.2 M blocks/s) before and after; the cause is
open (ANOM-055, private notes). Task 9 does not move `tput` (the loader is not vector-heavy).

Build cost (G7, `perf_bench.sh buildcost` on the task 9 build, `TIME_UNITS=1`, `-j4`): 24 batch units
plus the table; sum of unit wall 1,912 s (user 1,878 s); max peak RSS per unit 1,140 MB, worst four
concurrent 4.4 GB (of about 15 GB), so the batch stays well inside memory at `-j4`. Per unit 54-109 s.
No pre-task-9 G7 run exists to compare with (the baseline `buildcost` was never run); the emitted C
shrank 276.5 MB to 247.1 MB (-10.6 %, 6.64 M to 6.25 M lines), so the compile cost went down, not up.

The per-function effect of the fusion (`0x812fc59a`: 8,225 to 4,681 emitted lines, x86 31,518 to
22,736 instructions) is in [codegen-quality.md](codegen-quality.md), not repeated here.

## Register promotion pilot: no gain (task 12, 2026-11-06)

Layer: our emitter (`emit_fn_c.py`, `FN_PROMOTE`), measured on this machine. Briefs and raw output are in the investigation log (private). Verdict also in
[codegen-quality.md](codegen-quality.md) ("Task verdicts"). `FN_PROMOTE` stays 0.

**Expectation (assumed, not measured).** codegen-quality.md "Cause 2": every guest store goes through a
`may_alias` pointer, so gcc reloads `c->r[]`, `c->mem` and the counters after each store; a disassembly
regex put roughly a third of one hot function's instructions on context-relative operands. Keeping
`r0..r14` and `cpsr` in C locals was expected to remove that traffic.

**Method.** Pilot v2 = the top 10 race functions with no overlay (`nm`: `guest_fn_<addr>` is `W`), about
23.5 % of race CPU, from a fresh profile (`src/recompiler/promote-pilot.txt`). Write-back/reload trimmed by
dirty/live dataflow, shared exits. Two alternating `tools/perf_bench.sh profile` runs per build
(`W2048_PROFILE_FN`, ~80 s of race each). The v1 A/B used a pilot list from a stale profile (task 5c) and
only two of its functions were hot; it is not evidence either way.

| | promotion off | promotion on (v2 pilot) |
|---|---|---|
| pilot-function samples (2 runs) | 18,873 / 19,943 | 20,113 / 20,157 (+3.7 % mean) |
| guest ms, race median (unpaced) | 9.8 / 9.8 | 10.1 / 10.0 |
| static, pilot: x86 instructions / ctx operands | 22,996 / 7,344 | 23,855 (+4 %) / 6,316 (-14 %) |

Correctness: the corpus dataflow test, G3 and G4b (stderr identical to the baseline) pass.

**Why it did not pay off** (reasoning, not yet measured):

1. The premise was a static count, never a cycle measurement. On x86 a reload just after a store to `*c`
   is an L1 hit served by store forwarding and largely overlapped by the out-of-order core; many
   context operands need not mean much time.
2. The hot functions are call-dense or tiny. `0x81003dd2` has 139 direct calls, and every call pays a
   write-back and reload; `0x813bac40` (the hottest) runs ~4.6 blocks per call over 64 M calls, so entry
   loads and exit write-backs are pure added cost.
3. Only half the premise was tested: the counters (`blocks_run`, `instructions_run`, updated every block)
   and the vector registers (`c->ext[]`) stay in `*c` (tasks 13 and 14), so reloads after stores remain.
4. x86-64 has 16 GPRs; with `c`, `m`, up to 15 guest registers and temporaries, gcc spills to the stack,
   and a spill costs about what the `c->r[]` access did. AArch64 (31 GPRs) may behave differently.

**Next check.** Attribute cycles inside the top race functions before choosing the next codegen lever:
`perf record` + `perf annotate` (no `-g`: `perf_event_paranoid=2`, see "A race frame under `perf`") and
`perf stat` (IPC, branch and cache misses) over a race window. Context loads/stores dominating -> try the
counter half of task 13; call/dispatch protocol (`ir_chain_full`, return-location checks, indirect
calls) dominating -> B3/B4 (native calling convention, inlining). The unpaced race median frame is already
~13.5 ms; the 60 fps miss is the tail (about 3 % of frames over 22 ms, worst ~300 ms), which is task 15 and
lever A, not codegen.

## W2048_TRACE_THREAD_TIME=1 (task 15)

Host monotonic time per guest thread and bucket (guest, gxm, submit, frame_cb, ngs, io, sync, other, idle_vbl,
idle_oth), taken at HLE entry/exit, thread switch, idle sleep and the renderer calls, never per block. The pacing log gets a
`[thread-time]` line per slow frame and an interval block every 60 frames; the exit report (stderr) has totals, event counts
and a CPU check. Cost: tput +24% (boot is HLE-heavy), about 3-5% in a race..

`W2048_TRACE_THREAD_TIME=2` (2026-11-07) additionally prints `[tt-stamp] frame N: X ms | t=<CLOCK_MONOTONIC s>` for every frame, and the slow-frame lines end with ` | t=...`, so frames can be lined up with `perf record -k CLOCK_MONOTONIC`.

## W2048_TRACE_SUBMIT_SPIKES=1: what is inside a slow submit (task 15b, 2026-11-06)

Layer: our runtime + Vita3K's renderer, measured on this machine (headless seed-43 race, 6700 frames, two runs, the
switch on). Per-frame time per (opcode, state) key, every record over 1 ms with its phase split (build / submit /
process_batches / post) and a description (texture size+format, program address), and a sampler thread that sends SIGUSR2
to the submitting thread while one record has run for over 1.5 ms and stores `backtrace()`s (port_live.cpp `spike_*`,
`port::describe_record`; a frame with submit >= 10 ms prints a `[submit-spike]` block to stderr, the exit report prints
`[submit-spike-total]` rows). Result: 86-89% of the submit excess in slow race frames is `SetState(Texture)`, and 83% of
the stack samples are CPU PVRTC-II 4bpp decoding in `TextureCache::upload_texture`; no pipeline was created after
start-up.

## PVRTC decode off the slow frames (task 18t, 2026-11-06)

Layer: Vita3K's texture cache and PVRTC decoder on the guest thread (patches in renderer-port.md). Starting point: task 15b
(86-89% of the slow-frame submit excess is `SetState(Texture)`, 83% of its samples CPU PVRTC-II 4bpp decode).
`W2048_TRACE_TEXUPLOAD=1` on the seed-43 race (session total, PVRT `0x83000000`): 491 first-sight uploads 1048 ms, 312
re-uploads after eviction 490 ms (the cache held 1024 entries and filled in the menus; the tree did not carry
`vita3k-texture-cache-size.patch`, now applied: 4096). No upload was "dirty with unchanged data" for PVRT, so eviction was the only
repeat cause.
Decoder: original 30 ns/px; now 10 ns/px on one thread and 1.8 ns/px on 8 (2048x2048: 125 ms -> 43 ms -> 7.7 ms standalone).
Check: a diff test (private) compares old and new on 336 random cases (2/4 bpp, I/II, Z-order and
linear, 15 sizes) and 5729 captured race PVRTC sources (all mips): 0 mismatches, gcc -O2 and clang -O3.
Race (seed 43, 6700 frames, uploads >= 3 ms): 78 -> 34 (657 -> 141 ms); >= 5 ms: 61 -> 2; worst 41 -> 19 ms; spike frames
(submit >= 10 ms) 77/53 (15b) -> 14, their submit sum 1728/1208 -> 331 ms. What is left in them: GPU memory block creation
(`VmaBlockVector::CreateBlock`), a staging-buffer fence wait at the first race frame, and ~3 ms first-sight 1024x1024 decodes.
Caveat: the race scene and the swapchain `present` time (0.1 or 2.2 ms, a state the run falls into; seen on the unchanged
binary too) vary run to run, so whole-run frame statistics are not comparable between runs.

## Async submit thread: perf result at 60 and 120 Hz (task 18, 2026-11-07)

Layer: our runtime and renderer port (design and caveats in docs/notes/renderer-port.md "Async submit thread"; full tables and logs in the investigation log, private). `tools/perf_bench.sh race-paced`, windowed, 6,700-frame clean quit, steady race frames only,
`W2048_TRACE_THREAD_TIME=1`, back to back on one machine, async at the default depth 1.

| config | frames >= 22 ms | frames >= 33 ms | frame p50 / p95 (interval means) | main host thread busy, ms/frame |
|---|---|---|---|---|
| 60 sync, 2 runs | 4.3 %, 7.0 % | 2, 0 | 16.8 / 21.1-22.0 | 15.3-15.6 (+ 1.1 NGS) |
| 60 async, 2 runs | 1.27 %, 1.31 % | 8, 14 | 15.9-16.0 / 16.3-16.5 | 10.0-10.4 (+ 1.1 NGS) |
| 120 sync, 1 run | 3.73 % | 1 | 14.95 / 20.8 | 13.7 (+ 1.1 NGS) |
| 120 async, 1 run | 0.05 % | 1 | 11.5 / 14.1 (87 fps) | 11.0 (+ 1.1 NGS) |

- The main-path figures in step 7 excluded NGS; the buckets sum to the frame time (all guest threads, `audio_out_thread` included, run on one host thread), so NGS (7.5-8.0 s over a 6,700-frame run, 1.1 ms/frame, in
  sync and async alike) belongs on the critical path. Corrected: 60 Hz async about 11.1-11.5 ms (sync about 16.4); 120 Hz async about 12.1 ms against an 8.33 ms budget, so reaching 120 fps needs about 3.8 ms off the guest thread (CORRECTED 2026-11-07: the 12.1 ms added a main-path median (11.0) to a run-mean NGS figure (1.1); the measured frame of that run was 11.5 ms, a gap of about 3.2 ms. On the later build of the task 19 reference-profile 120 Hz runs, which includes task 14' (e6bddab, 4,260 steady frames each) the median frame is 10.60 and 10.40 ms (medians of interval means), i.e. 10.5 ms, and the non-idle [thread-time] bucket medians sum to 10.32 and 10.46 ms (guest 7.55, gxm 1.18-1.26, submit 0.53, ngs 0.54-0.59, frame_cb 0.18, other 0.28, sync 0.06-0.07); the run reaches 94.6-95.7 fps. So the gap to 8.33 ms is 2.1-2.3 ms (about 2.2), not 3.8: part of the difference is the arithmetic above, part is task 14' and later work.) buckets sum to 10.32 and 10.46 ms (guest 7.55, gxm 1.18-1.26, submit 0.53, ngs 0.54-0.59, frame_cb 0.18, other 0.28, sync 0.06-0.07). The gap to the 8.33 ms budget is 2.1-2.3 ms (about 2.2), not 3.8; the run reaches 94.6-95.7 fps]
  (step 7's 2.7 ms omitted NGS). The submit-side saving (about 5 ms/frame at 60 Hz) and the 60 Hz tail are the result; 120 fps is not reachable by this change alone.
- The design target of under 1 % of frames over 22 ms was missed (1.3 %); the remaining slow frames are guest compute (guest bucket 14-28 ms, NGS 3-5 ms), and the >= 33 ms count rose from 0-2 to 8-14 (private notes, ANOM-063; the guest's waits on the submit thread are not involved at 60 Hz; at 120 Hz the display gate does carry the renderer's first-use spikes).
- Correction (2026-11-07, spike attribution): the statements above that the remaining slow frames are "guest compute and NGS" say where the extra time lands, not why. The cause is host CPU frequency drops (all cores 4.1 -> ~1.2 GHz under intel_pstate `powersave`, which stretch an unchanged frame); on a `performance` governor the share of paced intervals >= 22 ms falls from 1.35 % to 0.2-0.5 % with none >= 33 ms. The NGS-offload estimate stands only as a per-frame cost reduction. Table, fix options and detail: docs/notes/frame-pacing.md "Host CPU frequency and the paced tail". Benchmarks of paced runs must record the governor (`perf_bench.sh race-paced` summary.txt now does).
- Not measured: the pace limiter (`W2048_LIVE_ASYNC_PACE` does not exist), p99 as a frame percentile (the pacing log has interval means plus frames over 22.2 ms only), sync-vs-async spread beyond two runs.
- Sync rows of this session are 2-3x worse than the older sync baselines (2.1 % in native-perf-baseline/race-paced-60-limited); compare the async rows with each other, not with that baseline.


## Task 14': vector op emission cost (2026-11-07)

Layer: our runtime (`src/runtime/guest.h`), measured on this machine. Starting point: the task 12d attribution (about 46 % of
samples in the hottest translated functions are vector/FP). Premise check (`perf record -F 1999 -p`, race, 120 Hz /
`W2048_NO_FRAME_LIMIT=1`, `perf annotate` of 813bac40, 812fc59a, 81276e14, 8127a712; instructions classed by operand kind): the
guard instructions (pand/pcmpeqd/por/pmovmskb) plus xmm operands on the stack were 17 %, 33 %, 39 % and 36 % of those functions'
samples (27 % weighted). The cause of the stack traffic was not the guard but the `u128 <-> __m128i` `memcpy` in
`ir_u128_to_vec`/`ir_vec_to_u128`: gcc stores the two 64-bit halves of the `__int128` and reloads 16 bytes (a failed store-to-load
forward, the hot `movaps 0x10(%rsp)`), and does the reverse for the result.
Change: the conversions go through registers (`movq`, `movq`, `punpcklqdq` in; `movq`, `movhlps`+`movq` out), and the NaN/denormal
test is four float-compare instructions per vector (`ir_vec_plain_lanes`: `|x| >= FLT_MIN` or `|x| == 0`, which is false for
NaN and for non-zero denormals - the same lane set as the old exponent/fraction test) combined with and, one `movmskps`. FPSCR
semantics untouched (the scalar path is unchanged). Emitter unchanged (the vector values were already plain locals).
Static: 813bac40 xmm-to-stack operands 64 -> 32. Gates: G2 fuzz 0 mismatches (set equal to baseline), `make test` (incl. `test_neon_fast`)
OK, G3 PASS, framehash IDENTICAL; also 40 M random lanes from a NaN/denormal/inf/zero pool, fast vs scalar, 0 differences.
Perf (two alternating runs each, same tree, old binary kept as a copy; race-paced 120 Hz target, free-running): guest bucket
median 8.44 / 8.03 -> 7.39 / 7.43 ms/frame (-10 %); frame mean 11.30 / 11.00 -> 9.95 / 10.10 ms; out-of-line `ir_*` symbols
2.5 % -> 0.8 % of samples; in 813bac40 the guard + stack-spill share fell from 18.5 % to 5.9 %. Remaining: 812fc59a still shows 19 %
stack-spilled xmm operands (other helpers: max/min, compare, lane ops stay u128 loops), and the `-O0` lifted-block units still call
out-of-line copies. 

## Build profiles: reference and release (task 19, 2026-11-07)

`make PROFILE=reference` (the default) is the deterministic, instrumented build and the debugging oracle.
`make PROFILE=release [LIVE=1]` compiles the **runtime and the overlays** with `-DW2048_RELEASE=1` and removes
only what changes no guest-visible state, counter or scheduling decision. Layer: our runtime, measured on this
machine, both profiles built from the same tree (GUARDRAILS 73).

- **Keyed outputs (GUARDRAILS 40):** binaries `w2048-recomp-release` / `w2048-recomp-live-release`, runtime
  objects `build/runtime-<LIVE>-release/`, overlay objects `build/overlays-release/`, stamp
  `.live-<LIVE>-release`. The generated C (lifted blocks, function batch) and ATRAC9 are **shared**, so
  switching profiles after both exist is a relink (`make -n` shows 0 compiles for all four combinations); the first
  release build compiled only 13 runtime files and 7 overlays (6 s plain, 23 s live with LTO link). The
  renderer library takes no compile-time profile: the release runtime tells it at run time
  (`w2048_live_set_release(1)` from `gxm_live_start`), so `librenderer_port.a` is built once. `make test PROFILE=release`
  compiles the tests with the define. The old `rm -f build/.live-*` in the stamp rule is gone (each flavour has its own
  object directory, so the stamps cannot mislead).
- **Not in release (every `#if W2048_RELEASE` site):**

| Site | What release does | Why it is safe |
|---|---|---|
| `src/overlays/overlays.h` `OV_LIVE(pc)` (used by all 5 overlay files, ~25 sites: every `guest_fn_<entry>` wrapper and `OV_HOOK`, every `ov_mine`) | constant 1: wrapper calls the overlay body directly | `W2048_OVERLAY_LIMIT` defaults to all-live; release ignores the variable (warning at start). Interior-entry delegation (`entry_loc != OVERLAY_ENTRY`) is kept. |
| `overlays.h` `ov_enter` / `ov_delegate` | empty | They only advanced `guest_overlay_calls`/`guest_overlay_delegated` and each row's `calls`/`delegated`, after a linear scan of the 55-row table (`overlay_entry`, 0.74 % of a race profile). Only the `W2048_TRACE_FN` report reads them. Release prints zeros there; `perf_bench.sh race-offline --require-calls` needs the reference build. |
| `src/runtime/main.c` fn-dispatch loop, `profiler_is_active()` | `if (0)` | One cross-unit call per chain (~22k per frame). Only `W2048_PROFILE_FN` (mode `profile`) uses it; release warns if it is set. |
| `main.c` option parsing | warns when `W2048_OVERLAY_LIMIT` / `W2048_PROFILE_FN` are set | Tells the reader the switch is inert. |
| `src/runtime/gxm.c` draw-state trace | `guest_time_us()` read only when `W2048_TRACE_DRAW_STATE` > 0 | The read was before the test (one realtime clock read per draw). It has no side effect in either clock mode except the `W2048_TRACE_THREAD_TIME` event count `g_tt_cnt[TTC_TIMEUS]` (a count, not a bucket time). |
| `src/runtime/gxm_live.c` | calls `w2048_live_set_release(1)` before `w2048_live_start` | Selects the next row. |
| `src/renderer/src/port_live.cpp` (runtime flag, no `#if`) | the per-record `SubmitScopeTimer` (2 `steady_clock` reads per record, ~10k per frame) runs only if `W2048_TRACE_SUBMIT_SPIKES` or `W2048_SUBMIT_TIMER=1` is set | Its readers are the pacing log's `submit` field (and the `guest` field derived from it as frame minus the others) and the spike trace. **In release the pacing log prints `submit: 0.0` and an inflated `guest:`; use the `[thread-time]` lines (TSC based) instead, or set `W2048_SUBMIT_TIMER=1`.** Reference (flag unset) times as before. |

- **Kept on purpose:** the per-block counters and `spin_sample` (the hang detector). `spin_sample` is 1.29 % of a race
  profile; every field it writes (`ring`, `at`, `filled`, `blocks`, `signature*`, `repeats`) is read by the warn and stop
  decisions in the dispatcher (`main.c`, "spin_slot" block), so there is no stats-only part to remove; its cost is the
  detector itself, which belongs to a later task with the state oracle. `W2048_TRACE_THREAD_TIME` and its
  `tt_push/tt_pop` stay (race-paced needs them in release). `watch_check` and the other `trace_*` flags are read-once
  statics behind one predictable branch; a `perf` profile shows none of them.
- **Measurement**: see the table in RESULT.md and below. Instruments that need the reference build:
  `W2048_OVERLAY_LIMIT`, `W2048_TRACE_FN` overlay counters, `--require-calls`, `W2048_PROFILE_FN`, pacing-log `submit`/`guest` fields.
- `tools/nav.py` and `perf_bench.sh race*` honour `W2048_LIVE_BINARY=<path>` (default `build/w2048-recomp-live`), so the
  release live binary runs through the same nav recipe.

Measured (task 19): boot throughput (`tput`, 100M blocks, min of 5) reference 0.484 s vs release 0.458 s (+5.4 %); paced race at the
120 Hz target (2 alternating runs each) guest bucket 7.55 vs 7.55 ms/frame, main-thread CPU -0.5 / -2.2 %, submit-thread record time unchanged:
**the release profile is below the 2 % bar on the race**; kept as infrastructure. Gates: G1, G3, frame-hash oracle (1.03 B deterministic blocks) identical in both
profiles.

## E1: dispatcher round-trips and `FN_RECURSE` (task E1, 2026-11-07)

Layer: our emitter and runtime, measured on this machine (reference profile unless stated; governor
performance). Details and the census tables: docs/notes/recompiler-runtime.md "E1".

- Census, live headless race, frames 2000..6699: **8,963 chain starts per display frame** (a chain
  start = one `fn_lookup` + `guest_fn_*` entry from the dispatcher loop). 72.5 % are self-recursion
  calls and the returns into their callers, 3.8 % call-graph cycles. Cost per hop about 40-45 ns
  (dispatcher symbols ~6 % of guest time per `perf`), so the ceiling is ~4-5 % of the guest bucket.
- `FN_RECURSE=1` (self-recursion as depth-capped C calls, compiled with `-O2` like the rest): hops
  8,963 -> 2,173 per frame (-76 %), `guest_fn_*` calls over 1.5 G blocks 29.9 M -> 7.6 M (`--slice 0`,
  identical guest-visible output). Offline wall for 1.5 G blocks (`--slice 0`, fn dispatch, 3 alternating
  runs): 22.05 s -> 21.46 s (-2.7 %).
- Race-paced 120 Hz, 4 alternating runs per side (first off run discarded, my own `objdump` ran
  during it): frame ms mean of interval means 9.79 off vs 9.93 on, thread-time guest 6.98 vs 7.13
  ms/frame, `guest ms` median 5.4 vs 5.2. Release profile, 2 pairs: 9.89 vs 9.74 ms, guest 7.00 vs 6.91.
  Run-to-run spread is +-3 %, larger than the effect: **no measurable gain at the frame level (< 2 %)**.
- Knob default stays **off**. With it on, the default-slice run is not bit-identical to knob-off
  (slice-end overshoot lands on a different block after a recursion; first difference at block
  198,901,706), the frame-hash oracle differs from the knob-off one, and `--slice 0` is identical.
- G7: build time of the 24 units 2,021 s vs 1,912 s summed wall (+5.7 %, but the on build overlapped a
  framehash run); max unit RSS 1,131 vs 1,140 MB; worst four concurrent 4.4 GB.

## E2: vector values as `__m128i` (`FN_VEC`, task E2, 2026-11-07)

Layer: our emitter and runtime, reference profile, governor performance. Full numbers and gates are in the investigation log (private); design in docs/notes/codegen-quality.md "E2".

- Attribution (whole attract run, perf annotate of the top 60 translated functions): vector plumbing (u128 <-> xmm transfers, spills,
  `ext[]` half accesses, reg copies, shrd) = 4.17 % of guest-thread samples (2.83 % without reg copies and shrd), a lower bound; 13-23 % inside
  the vector-heavy functions. `GuestCtx.ext` was already 16-byte aligned (offset 0x50); the cost is the `u128` GPR-pair type.
- `FN_VEC=1`: U128 temporaries are `__m128i` (`irv_*` helpers), a `GetVector` after the `SetVector` of the same q slot reuses the value. Race-paced
  120 Hz, 3 alternating pairs: frame 10.05 -> 9.40 ms (-6.5 %), guest thread-time median 7.21 -> 6.58 ms (-8.7 %). Bit-identical on G1, G2 (also with
  the --vec tables and with `-DW2048_NO_SIMD`), G3, G4b (vs the HEAD binary), framehash. Build cost +2 % wall, max RSS 1,202 vs 1,140 MB.
- Default flipped to 1 at the wrap-up (2026-11-07): G4 (9 B blocks, `--rand-seed 43`) FN_VEC=1 output identical to the FN_VEC=0 HEAD binary (171 lines of stderr, same IR instruction count and imports); the release profile relinks and runs the attract race to its second race with no errors.

## Threads off vs on (task-100, 2026-11-21)

Layer: our runtime, live binary at HEAD 4d25a05 plus task-100 (SceCommonDialog BKL, SDL polling on the window thread; threads-off output byte-identical, deterministic 300M). Arms: cooperative (default) vs
`W2048_THREADS=rt` (Graphics::RenderThread on its own host thread, D71 option B), default signal grace both, `tools/perf_bench.sh race-paced` (windowed, nav.py `recipe_attract_loop`, steady race frames 1645..6661;
60 Hz 5,016 frames, 120 Hz 4,272 frames per run), alternating off/on, 2 runs each at 60 and 120 Hz. `W2048_TRACE_THREAD_TIME` (the script's default) refuses threaded mode, so both arms ran with
`W2048_TRACE_FRAME_TIME=1` instead; its line now ends in `wall_us` (host CLOCK_MONOTONIC) and the per-frame values below are the wall-clock deltas between consecutive NewFrame records on the guest
side. Host: governor powersave, EPP balance_performance, all cores 4.10 GHz before and after every run (GUARDRAILS 82: no DVFS drop seen). Verified: banner and
"matched by name: runner group 1" in the on runs, none in the off runs.

Per run (ms; "over budget" = a frame delta above 16.67 / 8.33 ms; "over 1.33x" = above 22.2 / 11.1 ms; fps = the pacing log's mean over the steady race; underruns = ALSA buffer underruns recovered, whole run incl. boot):

```
run        n    median   p95    p99    >bud%  >1.33bud%  max    fps(log) mean_dt underruns
120-off-1   4272   12.84  17.26  19.27   97.5    72.40    68.0   78.3  12.93 49
120-off-2   4285   13.88  18.93  21.58   98.9    82.66    38.2   72.5  13.96 49
120-on-1    4272    9.62  13.46  15.89   60.8    22.59    34.9  111.7   9.22 47
120-on-2    4275    9.16  12.46  14.50   55.0    14.41    38.9  118.0   8.79 45
60-off-1    5016   16.87  21.31  24.40   51.9     3.03   113.4   61.1  16.99 45
60-off-2    5014   16.72  21.36  25.32   50.5     3.03    48.5   61.2  16.93 40
60-on-1     5013   16.47  20.34  30.27   49.3     2.61    43.8   63.2  16.83 39
60-on-2     5014   16.43  20.44  32.74   49.2     2.95    40.6   62.8  16.86 39
```

Per arm (mean of 2, spread = min-max):

```
60 off: median 16.80 (spread 16.72-16.87) p95 21.33 (spread 21.31-21.36) p99 24.86 (spread 24.40-25.32) >bud% 51.23 (spread 50.54-51.91) >1.33bud% 3.03 (spread 3.03-3.03) max 80.97 (spread 48.51-113.43) fps 61.15 (spread 61.10-61.20)
60 on: median 16.45 (spread 16.43-16.47) p95 20.39 (spread 20.34-20.44) p99 31.50 (spread 30.27-32.74) >bud% 49.27 (spread 49.20-49.33) >1.33bud% 2.78 (spread 2.61-2.95) max 42.20 (spread 40.56-43.84) fps 63.00 (spread 62.80-63.20)
120 off: median 13.36 (spread 12.84-13.88) p95 18.10 (spread 17.26-18.93) p99 20.43 (spread 19.27-21.58) >bud% 98.20 (spread 97.47-98.93) >1.33bud% 77.53 (spread 72.40-82.66) max 53.09 (spread 38.21-67.96) fps 75.40 (spread 72.50-78.30)
120 on: median 9.39 (spread 9.16-9.62) p95 12.96 (spread 12.46-13.46) p99 15.20 (spread 14.50-15.89) >bud% 57.94 (spread 55.04-60.84) >1.33bud% 18.50 (spread 14.41-22.59) max 36.88 (spread 34.85-38.90) fps 114.85 (spread 111.70-118.00)
```

Retake with the cap lifted (task-105, 2026-11-22, binary 4da094f, governor performance, EPP performance, scaling_max_freq 4.3 GHz, cores 4.10 GHz sampled every 5 s). One run per row; the interval-mean median comes from the pacing log, the per-frame one from `W2048_TRACE_FRAME_TIME` wall deltas:

```
row                                   interval-mean median  per-frame median / p95 / p99   fps(log)
120 cooperative, THREAD_TIME run 1    13.10                 n/a                            75.5
120 cooperative, THREAD_TIME run 2    11.70                 n/a                            83.0
120 threaded default, FRAME_TIME      8.30                  9.69 / 13.69 / 16.16           111.2
60  threaded default, FRAME_TIME      15.80                 16.96 / 20.36 / 22.62          63.1
```

Reading. 120 Hz: threads on cut the median frame from 13.4 ms (75 fps) to 9.4 ms (115 fps), p99 20.4 -> 15.2 ms, frames over 11.1 ms from 77 % to 18 %; the differences are 4-8x the spread inside an arm
(median 12.84/13.88 off vs 9.62/9.16 on). It does not reach the 120 Hz budget: mean frame 8.8-9.2 ms vs 8.33, 112-118 fps, 55-61 % of frames above 8.33 ms. The design's prediction
(Step 0, B 7.2-7.6 ms) is an unconstrained frame time; a paced run cannot show less than 8.33 ms, so the comparable number is "keeps the pace": 114.9 of 120 fps, i.e. the predicted ~7.5 ms of work
is not reached in a paced run either: 114.9 of 120 fps. The cooperative arm is also slower than the design's 10.4 ms (13.4 ms, 75 fps); not explained here (untested differences: Step 0
ran governor performance, this run powersave at a steady 4.10 GHz; this run dumps frames and writes the pacing log). So the on arm's gain (-4 ms) is about what the design predicted (-3 ms), from a slower base.
60 Hz: both arms are on budget (61.2 vs 63.0 fps; the log's fps is above 60 because the interval means include the wait slop); median 16.80 vs 16.45, p95 21.3 vs 20.4 (just outside
the spread); the p99 is worse on (24.9 off, 31.5 on): consecutive NewFrame records bunch up in a depth-1 pipeline and the gap after them is long, while the presented cadence stays on budget
(no [stutter] line at or above 22 ms in either on run in the steady window, 4-5 in the off runs; worst logged 111.9 ms off, none on). Max frame delta 80.9 -> 42.2 ms (60 Hz), 53 -> 37 ms (120 Hz).
Audio underruns: 40-49 per run off, 39-47 on, no difference beyond run-to-run noise (the count includes boot and load screens).

## Minimum spec (task-109, 2026-11-22)
Host i5-8600 (6 cores, no SMT, shared clock 4.10 GHz sampled, scaling_max_freq 4.3 GHz), GTX 1080, governor/EPP performance; binary build/w2048-recomp-live 2026-11-22 01:03, threaded default; `recipe_attract_loop --attract-timeout 5 --rand-seed 43 --windowed`, `W2048_NO_FRAME_LIMIT=1 --target-fps 120` (the 120 Hz tick still limits the race on 4-6 cores: upper bound on compute frame time), `taskset -c`. Full tables, method and caveats:. Estimates in the last block are labelled as such.

| cores | race mean fps | race median / p95 / p99 ms | game / submit / grp1 thread CPU ms per frame |
|---|---|---|---|
| 0-5 | 112.8 (replicate 100.6) | 9.20 / 13.12 / 15.53 | 7.34 / 7.37 / 5.44 |
| 0-3 | 108.8 | 9.56 / 13.14 / 15.65 | 7.31 / 7.76 / 5.26 |
| 0-1 | 91.2 | 10.57 / 16.42 / 20.34 | 7.47 / 6.96 / 3.97 |
| 0-1, paced 60 | 59.4 | 16.80 / 20.54 / 22.50 | 7.88 / 6.54 / 4.02 |
Menu (title) is ~185-189 fps at all three core counts. GPU (GTX 1080): ~1.1-1.4 ms busy/frame at res-scale 1, ~1.7 ms at res-scale 2 (1632 MHz; util 12-21 %). Estimate (1/clock scaling, p99 <= budget + 20 %): 60 fps needs ~3.2 GHz on 4-6 cores (~4.2 GHz on 2), 30 fps ~1.6 GHz; minimum cores 3 (three busy threads, 18-23 ms CPU/frame). Critical thread: the game thread (guest 2.5 + GXM record/submit 4.8 ms/frame).

### Reading the numbers (lead's analysis, 2026-11-22)

What limits the frame rate: the CPU (verified here), not the GPU (estimated).

- **Cores.** Going from 6 cores to 4 changes nothing measurable; run-to-run noise is ~10 % (the 0-5 replicate gave
  100.6 fps). Going from 4 to 2 costs ~19 % mean fps. On 2 cores a 60 Hz paced race still averages 59.4 fps, but about
  8 % of frames are late (p99 22.5 ms).
- **Busy threads per frame.** Three threads are busy every frame: the game thread, the submit thread and the render
  thread group. Together they use 18-23 ms of CPU per frame. So a 3-core machine is the floor, and 4 cores leave room
  for audio, the driver and the OS.
- **The fps figures are upper bounds on compute.** Even with `W2048_NO_FRAME_LIMIT=1`, the 120 Hz tick still makes
  the race wait a little each frame on 4-6 cores.
- **Clock estimate (assumed, not measured).** It assumes frame time scales as 1/clock at this CPU's per-clock speed,
  with a p99 frame at most the budget + 20 %. The 2-core rows agree with it.

  | Target | 4+ cores | 2 cores |
  |---|---|---|
  | 60 fps | ~3.2 GHz | ~4.2 GHz |
  | 30 fps | ~1.6 GHz | ~2.1 GHz |

  The memory and cache hierarchy differ between machines, so treat these as +-15 %. To check them, cap every core
  (the i5-8600's cores share one clock, so a per-core cap does nothing; docs/notes/frame-pacing.md) and run short races at
  3.0 and 2.0 GHz. That check has not been run yet.
- **Steam Deck (estimated).** It has 4 Zen 2 cores at up to 3.5 GHz, with per-clock speed similar to this Coffee Lake
  CPU. That puts it just above the 60 fps line. The user reports the threaded build runs on the Deck with no audio
  stutter (2026-11-22); nobody has measured its fps yet.
- **GPU (estimated from GPU-load samples).** The GTX 1080 is busy ~1.1-1.4 ms per frame at res-scale 1 and ~1.7 ms at
  res-scale 2. Scaled by raw throughput, the Deck's GPU (~1.6 TFLOPS vs ~8.9) would need ~6-8 ms per frame. That is
  still inside 16.7 ms, but res-scale 2 on the Deck may not be. Benchmarking a GPU here was out of scope (user,
  2026-11-22).

### Where the frame goes, and what to speed up next

These are game, submit and render-thread costs per race frame, on 4-6 cores at 4.1 GHz.

1. **The game thread does GXM record/submit, ~4.8 ms per frame.** This is the critical path. It is our port's
   command recording (`gxm.c` and the renderer port's command build) for 650-850 draws per frame, not game code.
   Cutting it lowers the 60 fps clock threshold most directly and helps 2-core machines most.
2. **Guest code on the game thread: ~2.5 ms per frame.** Most of it is already in the function batch at `-O2`. The
   wins left are in the emitter (see the E1/E2 and register-promotion sections above, which found little).
3. **The submit thread: 7-9 ms of CPU per frame.** It runs in parallel, so it does not limit the frame today. But it
   is close behind, and once item 1 shrinks it becomes the limit.
4. **The render thread group: 4-6 ms per frame.** It runs in parallel and is not limiting.

Audio, display and the driver threads cost almost nothing. A plan for item 1 should start from a per-draw profile of
the record path (`perf` on the game thread during a race, as in "A race frame under `perf`" above).
