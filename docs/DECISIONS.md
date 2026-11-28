# DECISIONS

Why the project is built the way it is. IDs D01-D18 and A01-A32 come from the project's original
plan and keep their numbers; D19 onwards were added later. `P*` items are proposals that were never
adopted and live under "Alternatives considered".
Every decision states what evidence would reopen it. Status: **decided**, **interim** (in force
until a named item lands), **open**, **proposed**.

## Decisions

### D01 - Recompile rather than emulate
Status: decided.
- The reasons that hold are **patchability and inspectability**: the result is ordinary C that can
  be profiled, traced and patched at chosen addresses, and higher frame rate or resolution comes
  from replacing specific functions.
- Vita3K runs this game on dynarmic's JIT, which translates each block once and caches it, so the
  cost of emulation is not repeated decoding. Stutter comes from shader and pipeline compilation in
  the renderer, which an emulator can precompile too; it is not a property of CPU translation.
- Reopen if: the Phase 0 catalogue shows the game's issues are few and fixable inside Vita3K. Then
  contribute fixes there and deliver 60 Hz as a patch.

### D02 - Translate instructions; Ghidra is for reading
Status: decided.
- Decompiler output loses information and is often wrong about types, signatures and stack
  variables; it is a reading aid. Ghidra supplies the census, cross-references and names.
- Making our own generated C readable is a separate, cheap question (private notes).

### D03 - Emit C
Status: decided. C is readable, diffable and hand-patchable, and the emitter is a replaceable
backend. Flags and temporaries are per-value C locals, so the compiler drops unused flag
computations (A30, by construction; not measured).

### D04 - dynarmic's A32 frontend as the decoder
Status: decided. A13 passed: the frontend decodes every instruction reachable by static control
flow in all four binaries (docs/notes/recompiler-frontend.md).

### D05 - Oracles
Status: decided, partly implemented.
- No real Vita, so no hardware ground truth (D17).
- In place: the per-opcode fuzzer and the block-level differential, both against dynarmic's JIT
  backend. They test our emitter and `guest.h`, not the decoder, because both sides share
  dynarmic's frontend.
- Open: Unicorn for decoder independence (PLAN item 12). Vita3K is the behavioural reference.

### D06 - Flat 4 GB guest memory at hardware addresses
Status: decided. Guest address `a` is host `base + a`; no byte swapping (both little-endian).

### D07 - Function discovery
Status: decided. Recursive descent from the census, call continuations and the module's own
pointer table, with a trust bit per block; addresses a run asks for come back through
`make round`. Never linear sweep. (docs/notes/recompiler-frontend.md, docs/notes/walk-convergence.md)

### D08 - Fallback for unlifted code: dynarmic's JIT
Status: decided, not implemented (PLAN item 11). On a miss, run the block through the JIT against
the same context and memory and log the address for the next build. Reopen if: the JIT cannot
share `GuestCtx` and the flat region.

### D09 - Floating point
Status: interim. `guest.h` matches dynarmic's two environments (ASIMD standard: flush-to-zero and
default NaN; scalar: reset FPCR). FPCR writes are not modelled. Open against hardware: A15, A32.

### D10 - Threading
Status: interim. A cooperative scheduler runs all guest threads on one host thread and switches
only at imports. Host threads (with exclusives as atomics) wait until the semantics are trusted.
Reopen if: performance requires more than one core.

### D11 - Bundled modules: HLE implementation over lifting
Status: updated 2026-10-21.
- The retail game package (`app0:`) bundles 4 suprx modules in `sce_module/`: `libc.suprx`,
  `libfios2.suprx`, `libult.suprx`, and `right.suprx`. Firmware modules (`vs0:`, e.g. `libscemp4.suprx`)
  are external.
- Decision: Native HLE implementations in `src/runtime/` (`fios.c`, `hle.c`, etc.) are maintained
  rather than lifting the modules' ARM code. Native HLE runs at host speed, provides direct host filesystem
  access for `app0:` data (`build/game/data`), and bypasses DRM (`right.suprx`).
- Consequence: Bundled SDK modules are already 100% native host C. The only remaining SDK code running as
  lifted blocks is what Studio Liverpool statically compiled directly inside `eboot.elf` (C++ STL,
  XML string parser, math routines).

### D12 - GXM: port Vita3K's GXM module and renderer
Status: decided 2026-10-15, running live. Vita3K's SceGxm (about 5,950 lines) and renderer (about
25,800 lines) already run this game. Inherited approximations are replaced only where a specific
defect shows. Licence consequence: A19.

### D13 - Shaders and pipelines ahead of time
Status: decided, revised. All GXP programs exist statically (A20) and translate ahead of time, but
a translation depends on the draw's inputs, so the cache is keyed by
`{version}-{program_sha256}-{inputs_sha256}`. An AOT cache is recorded from the variants a real run
uses. Stutter is pipeline compilation, removed by a persistent `VkPipelineCache` and pre-built
pipelines. (docs/notes/r2-shaders.md)

### D14 - CPU writes to GPU memory
Status: interim. Follows the ported renderer. Live runs use `trust_guest_memory` and
`W2048_PORT_NOMAP=1`. Reopen when performance work starts (A26).

### D15 - Frame-rate strategy
Status: open. The game shipped at 30 fps by design - confirmed: the engine selects presentation
mode 1 at `FUN_81037460`, which costs two vblanks per present, so a paced run measures 33.334 ms
per frame (ANOM-009). The engine follows the display tick and
measures real elapsed time; no `1/60` constant exists in the image (docs/notes/frame-pacing.md,
docs/notes/a12-timing.md). Whether the consumers scale with the measured delta is unmeasured. The
community 60 FPS patch for AppVer 1.04 is a forced branch in the display callback; its pattern is
the target.

| Option | Choose when | Cost |
|---|---|---|
| (a) Simulation at 60 Hz: change the timestep, fix frame-counted code | The step is fixed per frame, the constant is central, few frame-counted subsystems | Medium; risk of changed handling |
| (b) Simulation at 30 Hz with interpolated rendering | Physics is tuned to 30 Hz or many subsystems count frames; required for 120 Hz / uncapped | High: previous and current transforms of the camera and every rendered object |
| (c) Variable timestep already works: remove the cap | Consumers scale with the measured delta (what the static evidence suggests) | Low, plus whatever counts frames |

Deciding evidence: the game-time half of A12 (lap timer against wall clock at 60 Hz and uncapped)
and a survey of what visibly changes speed with the cap removed (UI animation, particles, AI,
camera smoothing, weapon timers, audio triggers) - that list is the Phase 5 work list. If the step
turns out fixed, search for the constants: `1/30` float `0x3D088889`, `1/60` float `0x3C888889`,
`60.0f` `0x42700000`, `1/30` double `0x3FA1111111111111`, and `vmov.f32 sN, #30.0` in the
disassembly (an immediate, so a byte search misses it).

Validating the chosen option: record a timestamped input stream at 30 Hz and play it back at 60 and
120 Hz; compare lap times, finishing order and wall impacts (identical under (c), within an agreed
margin under (a)); race a ghost recorded at 30 Hz; walk the speed-change list item by item.

### D16 - Distribution
Status: decided.
- Ship the recompiler, runtime and build scripts; users supply their own dump.
- Shipped structs, constants and prototypes come from public material or the game's own code, not
  line by line from the NDA SDK.
- Discovery results ship as a versioned address list keyed to the eboot's SHA-256, so the user's
  pipeline is decrypt, walk, emit, compile, with no Ghidra and no SDK.
- A clean-checkout build with the SDK and Ghidra absent is the check; it includes the renderer
  port's LLVM-bitcode externals.

### D17 - Development environment
Status: decided. One Ubuntu 24.04 machine. No Windows, WSL2, Steam Deck or hacked Vita. Windows
and the Deck come after Linux works.
Updated 2026-11-06: Linux works; the Steam Deck is now the primary performance target and the
Raspberry Pi 4 a stretch target (PLAN.md M6, P6). Both are the user's devices; Pi runs are done by
hand by the user. Development stays on this machine. Windows is still after Linux.

### D18 - LLM and agent tooling
Status: decided. Nothing an LLM recovers is trusted without runtime evidence (A27). Agent
reverse-engineering tooling such as REA explains code but cannot supply coverage or exact
semantics; it is not installed, and any use stays local (GUARDRAILS.md).
- Where REA could pay: hand-read code (the ctype function `FUN_812dd6ac`, the display callback
  `0x812ec27b`, the `.gxp` layout) and Phase 5 engine work, naming fields before patching.
- What it would cost: a Node 22+/npm/MCP toolchain, a provider (our Ghidra + VitaLoader Redux), and
  a new data-sharing surface. Setup is `npx rea-agents setup`.

### D19 - Deterministic guest time
Status: decided 2026-10-15; updated 2026-10-21. Guest time and the vblank counter derive from
retired IR instructions, so two runs of one build are byte-identical.
- Note on `--realtime-vblank`: Originally intended to restore the host clock for interactive play.
  Measured 2026-10-21: broken/impractical for interactive play because recompiled code at `-O0`
  executes slower than real time (~3.2M blocks/s vs 266 MHz ARM). The host clock rushes ahead
  relative to instruction progress, clamping `dt` at 0.0667s, prematurely expiring loading screen
  and UI grace timers, and stalling the screen on black. Deterministic instruction-based clock with
  busy-wait fast-forwarding (D31) is the supported timing mode.
(docs/notes/deterministic-mode.md)

### D20 - The role of capture/replay
Status: decided. Capture/replay is a structural regression harness and a pixel oracle only for
content whose inputs the capture carries exactly. It cannot reproduce what the guest CPU writes
between flushes (decoded video frames). Replays skip the sync commands; faithful host-side sync
simulation is not pursued. The runtime keeps writing captures as a side channel for offline A/B.

### D21 - C for the generated code and the runtime
Status: decided 2026-10-18. Rust's memory safety would not cover the expensive bug class here:
nearly every access goes through guest addresses into the flat region, and the bugs found so far
were semantic (flags, rotates, ABI register classes, return values). Compiling about 250 MB of
generated code would also be slower in rustc than in gcc (expected, not measured). Reopen if:
memory-safety bugs in the hand-written runtime become a recurring cost.

### D22 - Version target
Status: decided; **re-keyed to `APP_VER 01.04` on 2026-10-23**.
- Originally keyed to `APP_VER 01.00`, with the condition to re-key once the latest update's eboot
  became available.
- Re-keyed to `APP_VER 01.04` (`roms/wipeout2048-mai-patch-dlc/PCSA00015_patch.zip`,
  `mai_moe/eboot_origin.bin`, SHA-256 `f68bcfa1b9bfce6f3e8c2a13d7cb0d0f5da22c63e17a2e9694ac6ec72f661f14`)
  and verified: 11,822 census functions, 607 imports, 292,282
  lifted blocks, `make test` 8/8, and static call graph (`data/callgraph/`, 118,586 edges, 9,495
  distinct `fn_hash` values) generated on `01.04` (docs/notes/game-metadata.md).

### D23 - System parameters the HLE answers
Status: interim. `SceAppUtil` system parameters are answered from the SDK's `system_param.h`, and
the language parameter answers English (US), which decides which text tables the game loads.
Asynchronous FIOS operations complete immediately: an operation that has already finished is
indistinguishable from a fast one. Before anything ships, the constants are re-sourced from public
headers (D16).

### D24 - Indirect targets in the walk
Status: decided 2026-10-18. The walk resolves every indirect target the image can prove and leaves
the rest to the run's feedback loop:
- a *call*'s continuation comes from the IR (`PushRSB`), which is exact;
- a word range that holds code pointers is read by `--pointer-table`; the `DUMP` rule points it at
  the RW export table and at the RX segment, because this module keeps vtables and
  function-pointer constants in the text segment;
- a `TBB`/`TBH` switch table is resolved from its encoding, and only inside the census function
  that owns the branch (an unbound byte scan seeded 115,968 case roots of which 1,727 did not
  decode, and grew the build 30 %).
Anything else - a method pointer computed at run time, such as `0x81256a08` - stays on
`build/missing-blocks.txt` and `make round`: the run is the only oracle for an address that
exists nowhere in the image. Measurements: docs/notes/walk-convergence.md, section 5.

### D25 - The runtime declares its guest zones to the port
Status: decided 2026-10-19. A live run allocates guest memory in the runtime (the C heap at
`0x82000000`, kernel memory blocks at `0x92000000`, the loaded image at `0x81000000`), while the
ported renderer resolves a CPU access to a protected page through its own allocator and treats an
unknown page as fatal. The runtime therefore declares each zone once (`gxm_live_reserve` ->
`w2048_live_reserve` -> `GuestMemory::reserve`), which is the same bookkeeping `GuestMemory::load`
already performed for the bytes it copies.
- Rejected: teaching the runtime to allocate through `mem::alloc`. The runtime's allocators are
  guest-visible behaviour (a block's base address ends up on screen) and a port-side allocator is
  not the guest's.
- Rejected: a validity predicate that refuses transfers into undeclared ranges. A first attempt
  rejected legitimate heap and stack buffers, because the port cannot know what the runtime has
  handed out unless it is told.
- Cost: the port's allocator believes ~131 MB of the 4 GB is taken; nothing in the live path
  allocates guest memory through it. Measurements: ANOM-011.

### D26 - The device imports answer as the device would with nothing attached
Status: decided 2026-10-19. WipEout 2048 polls the touch panel, the motion sensor and the system
gesture recogniser every frame (7,268 calls returning -1 in one 400M-block run, and
`_sceAppMgrGetAppState` failing 316 times). None of those devices exists here, so the imports now
return what the hardware itself reports in that state:
- `_sceAppMgrGetAppState`: the 128-byte `SceAppMgrAppState` zeroed (no queued events, no overlay),
  success;
- `sceMotionGetState`: the 248-byte `SceMotionState` zeroed - a device lying still reads no
  acceleration, identity orientation and no field - success;
- `sceTouchRead`/`sceTouchRead2`: no records, after the argument checks the real function makes;
- the `SceSystemGesture` update/reset/initialize/count entries: zero.
- Rejected: returning -1 (the stub). The game treats an error as "the system is in an unknown
  state" and retries, which is 7,268 retries a run and a log full of errors, and M3 requires zero
  unimplemented imports.
- Rejected: inventing plausible data (a fake orientation, fake touch points). Zeros are the
  device's own answer for "untouched", not a guess at what the game wants to hear
  (GUARDRAILS rule 3). What is *not* modelled: a real touch panel or sensor, so a game mode that
  needs them would still misbehave - and that stays visible because the zeroed state says so.
- Still unanswered on purpose: `SceNgs` (audio synthesis), `sceFiberGetSelf` (no fiber scheduler),
  `qsort` (needs a guest comparator callback, so it is real work, not a stub).
- Measurements: docs/notes/recompiler-runtime.md, "Devices this runtime lacks"; tests in
  src/runtime/tests/test_libc.c.

### D27 - The audio output port exists and discards
Status: decided 2026-10-19. `sceAudioOutOpenPort` decides whether the game's audio thread lives: with
it unanswered the thread printed `Error: sceAudioOutOpenPort() ffffffff` and exited, and the frontend
never finished initialising. The port now opens (validating type, rate, mode and granularity like the
SDK does), `sceAudioOutOutput` accepts and discards, `sceAudioOutReleasePort`/`SetVolume`/`GetAdopt`
succeed.
- Rejected: leaving it unanswered "because there is no audio". An error return is not silence: the
  game's audio thread treats it as fatal and the subsystem that owns it stops, which is a game-state
  change, not a missing feature.
- Not claimed: sound. Nothing decodes or mixes; the samples go nowhere. `SceNgs` (the synthesizer) is
  answered with the reference emulator's "audio off" semantics for the same reason - it reports
  success and does nothing - and that alone changed no measurable behaviour, which is worth knowing
  before anyone builds real audio.

### D28 - The runtime names the frame buffer; the port presents what it names
Status: decided 2026-10-19. `sceGxmDisplayQueueAddEntry`'s callback data does not identify the buffer
to present: every entry the game queues has a zero base word. So the runtime supplies it - the
`NewFrame` record carries a `DisplayFrameInfo` built from the colour surface of the frame's last
scene (the composition pass), with `pitch` in pixels - and `present_frame` prefers it over the last
`SetContext` surface, which on a frontend frame is a buffer the game only cleared (ANOM-016).
- Rejected: deriving the presented buffer from `sceDisplaySetFrameBuf`. It is called with a null
  base here, so it names nothing either.
- Rejected: matching guest buffers against the port's surface cache. The runtime already knows which
  surface the last scene rendered into; passing one 20-byte struct beats a search.
- Not claimed: that "last scene" is always the composition pass. It is for this game's frame (six
  scenes, the 288-vertex composition last); a title whose last scene is an offscreen pass would need
  the game's own target instead, which is what `framebuf_base` would give if it were ever non-zero.
- Verified: the audio thread starts and stays up, the guest prints `Create speech manager...done` /
  `Create sound manager...done` / `Create g_pFEScreenManager for skin`, and the run goes from 324 to
  375 presented frames and from 1,944 to 2,250 scenes. Measurements: docs/notes/recompiler-runtime.md.

### D29 - Answer SceVideodec with clean errors before implementing it
Status: decided 2026-10-19. The game plays a 1 m 35 s opening video between the boot logos and the
frontend, and this runtime answered none of the nine `SceVideodec` imports. They are now answered so
that the *video cannot start*: `sceVideodecInitLibrary`/`TermLibrary` and the two `QueryMemSize`
calls succeed with plausible sizes written through their pointers, while `sceAvcdecCreateDecoder`
returns `SCE_AVCDEC_ERROR_INVALID_PARAM` (0x80620002).
- Why stub before implementing: it decides the plan. If the game skips the video when the decoder
  cannot be created, the menu is reachable without ffmpeg and decoding becomes cosmetic; if it waits,
  a decoder is on the critical path and the port of `SceVideodec` (619 lines in Vita3K, over
  libavcodec) moves up. One run answers it, and the run needs the game to reach step 4 first.
- Rejected: the generic -1 stub. It hides which import the game is reacting to.
- Not claimed: that the game behaves sensibly. The reference emulator also has no audio compressor;
  games in this state sometimes retry forever, which is what the experiment is for.
- Evidence for the shape: the emulator's own log (private notes) shows
  `sceMp4` is firmware guest code and `SceVideodec` is where ffmpeg decodes H.264.

### D30 - Un-serialize display queue and frame waits (Direction A for ANOM-022)
Status: **superseded 2026-10-22 by D34.** Full entry: private notes.

### D31 - Fast-forwarding busy-waits over -O2 and memory snapshots for iteration turnover
Status: decided 2026-10-21.
- Problem: reaching frame 337 (Boot Studio Logo) requires ~380M blocks, taking ~120 s CPU time and
  ~350 s wall time in live runs, whereas Vita3K reaches it in ~10-20 s. This creates excessive turnover
  delay for testing fixes.
- Cause: in 192M blocks of boot, the game calls `sceKernelGetProcessTime` >5,000,000 times and
  `sceDisplayGetVcount` >2,500,000 times. Over 80% of CPU time is spent in user-space frame-rate busy loops
  (`while (GetProcessTime() < target)`), burning millions of host instructions just to make the
  deterministic virtual clock advance.
- Alternatives evaluated:
  - `-O2` builds: Emitted C functions are reconstructed machine instructions (context struct loads/stores,
    bit shifts, arithmetic). `-O2` provides only ~2.2x speedup while increasing compile time across 32 parts
    to 7.5 minutes, destroying interactive turnaround. Rejected for daily iteration.
  - Memory snapshotting / checkpointing: Deferred until runtime and HLE layers stabilize. Because memory
    layouts, thread states, and HLE descriptors are evolving rapidly, static snapshots would become stale
    and invalid on almost every commit, adding high maintenance overhead.
- Decision: Adopt fast-forwarding of busy-waits in the runtime. When a thread repeatedly polls
  `sceKernelGetProcessTime` or `sceDisplayGetVcount` in a tight loop without intermediate work, grant a
  virtual time advance (`clock_skipped_us += delta`) directly toward the deadline or next vblank.
  This collapses millions of idle spin blocks into a handful of calls, providing near-instant turnover
  without snapshot fragility.
- Measured 2026-10-21: implemented via
  `guest_time_note_poll` / `spin_grant_time`. Clock polls collapsed (from 35.3M down to ~14k).
  In the paced phase (after 158M blocks), block cost dropped 3.0x from 667k to 221k blocks/frame,
  delivering 2.85x more frames in a 380M budget (961 vs 337). Reaching the "Entering main game loop"
  milestone dropped from ~366M to ~230M blocks (89 s to 66 s).
- Limitation uncovered: the first 158M blocks (68% of the run to milestone) are pure asset loading
  and XML parsing with zero clock polls. Fast-forwarding affects the paced phase, not the asset loader.

### D32 - SDK separation, clean-room signatures, and targeted native overlays
Status: decided 2026-10-21.
- Clean-room licensing: Open-source VitaSDK headers (`tools/analysis/ghidra/VitaParseCHeaders.java`) provide
  permissively licensed (MIT/BSD) function prototypes and structure layouts. Standard API names,
  parameter counts, and calling conventions carry zero copyright liability (Google v. Oracle),
  avoiding proprietary SDK entanglements.
- SDK vs Game code separation: Statically linked SDK/middleware code bundled inside `eboot.elf` (C++ STL
  containers, XML parsers, math helpers) is identified via string cross-references and assertion messages
  (`tools/analysis/ghidra/VitaXref.java`). This separates generic boilerplate from Studio Liverpool game logic
  (anti-gravity ship physics, track collision, AI, HUD).
- Targeted native overlays: Hotspot SDK functions inside `eboot.elf` (e.g. `FUN_812d2c72` XML scanner,
  inlining no-op `sceKernelSetGPO` LED writes) are intercepted via runtime function hooks, bypassing
  millions of slow `-O0` lifted blocks without needing whole-program decompilation.
- Recompilation roadmap: Accelerating the remaining game blocks proceeds via bounded intra-chunk block
  chaining first (yielding every 32-64 blocks to prevent `-O0` stack overflow), before full function-level
  inlining.

### D33 - Runtime at -O2 and selective -O2 on hotspot generated parts
Status: decided 2026-10-22.
- Problem: Whole-program `-O2` was rejected in D31 because compiling all 32 generated parts took 7.5
  minutes, destroying build turnover. However, the Makefile's global `CFLAGS := -O0` also covered the
  *runtime's* nine C files, forcing the per-block dispatcher loop in `main.c` to run at `-O0`.
- Decision:
  1. Compile the nine runtime C files (`src/runtime/*.c`) with `RUNTIME_CFLAGS := -O2`. These nine
     files compile in only 3.1 s total (`-j4`), but accelerate the per-block dispatch loop from
     37.07 s to 20.89 s (1.77x speedup on 160M blocks).
  2. Compile `guest_blocks_part000.o` with `PART000_CFLAGS := -O2 -ffp-contract=off`. Profiling via
     `W2048_TRACE_HOT` showed that three functions in `part000.c` (`FUN_812d91d8`, `FUN_812d910a`,
     `FUN_812d93d0`) account for 47.7% of all blocks in early loading. Compiling just this one part
     at `-O2` takes 52 s (incurred only on re-emits, never on runtime edits) and pushes 160M block
     execution to **18.86 s (8.48M blocks/s, 1.97x total speedup)**.
  3. Keep the other 31 generated parts at `-O0` to preserve fast emitter-rebuild turnover.
- Verified: Identical instruction counts, import statistics, boot markers, and pixel-identical
  render outputs. 200M live run wall time dropped from 45.3 s to **23.9 s**.

### D34 - Emit a block's entry condition, and lift where it goes when the condition fails
Status: decided 2026-10-22.
- Problem: dynarmic translates a block whose first instruction is conditional as unconditional
  instructions plus metadata - `IR::Block::GetCondition()`, `ConditionFailedLocation()`,
  `ConditionFailedCycleCount()` - and its backends test the condition before running the block
  (`A32EmitX64::EmitCondPrelude`). Our IR dump recorded only `term` and instructions, and the
  emitter emitted only those, so every `it`-guarded instruction executed on every pass: 1,306 of
  282,476 blocks, silently wrong. That is what pinned the frontend's frame delta at 1/15 s and
  stalled `Boot Connect` (ANOM-022).
- Decision:
  1. The walker writes `cond <name> <fail-location> failcycles=<n>` for each conditional block and
     pushes the failed location as a successor, because it sits inside an IT block where no
     terminal points (+1,062 blocks lifted).
  2. The emitter puts `if (!ir_cond_<name>(c->cpsr)) { c->instructions_run += <failcycles>; return
     <failed-location-hash>; }` before the block's own instruction count. A skipped instruction
     does not execute, so it contributes only dynarmic's failed-cycle count.
  3. `location_hash()` builds dynarmic's hash (`pc | thumb<<32 | it<<40`) so the guard's target is
     the block the walk lifted; the emit report counts guards per condition.
- Rejected: emulating the condition inside the block's IR (it is not in the IR - inventing it would
  be a second translator), and treating "conditional" as "always execute" with a warning (silent
  corruption with a log line is still corruption).
- Verified: `dt` is the real elapsed time (0.0010/0.0169/0.0 s on three consecutive walks),
  `0x810fdd24` (OnSuccess) runs at block 231,072,070, the Studio Liverpool card is drawn, the
  opcode fuzzer's subject is untouched, `make test` 7/7 and a fixed-budget run differs only where
  the fix predicts.

### D35 - `sceClibMspace*` is an allocator inside the caller's block
Status: decided 2026-10-22.
- Problem: the family was unanswered, so the guest got `-1` for a space and a `memset` of that
  pointer stopped the run.
- Decision: implement it as its own first-fit allocator over the block the caller created
  (`src/runtime/mspace.c`), not as an alias onto the runtime's heap. The handle and every
  allocation are guest addresses the game reads and writes, so they must lie inside the caller's
  block; the layout inside the block is ours because the handle is opaque. Rejected aliasing onto
  `heap_alloc`: the game would then write inside memory it does not own and never frees the space.
- Verified: `test_mspace` (alignment on the address, reuse, realloc, exhaustion, destroy,
  20,000-iteration churn), ABI against `vita-headers` and the game's own call site, and the run
  passes the point that used to fault.

### D36 - Save data is written beside the extracted assets, through one file table
Status: decided 2026-10-22.
- Problem: `Load Save Bootup` needs `SceAppUtil` slot calls, the classic `sceIo*` API and
  `sceMsgDialog*`; none were implemented, and the boot's own status codes (12 = no save, 17 = no
  memory card, 9 = autosave failed) are decided by the *values* those imports return.
- Decision:
  1. Save data goes to `<assets>/../savedata` - the only directory the runtime writes - so a run
     never writes into the game tree, and deleting the directory reproduces a first boot. `fios`
     maps `savedata...:` device paths there and refuses `..`.
  2. `sceIo*` is served by the same file table as `Fios` rather than a second implementation: the
     handles, the resolution and the writability rule are one thing.
  3. The slot-parameter block (`SlotParam_<id>.bin`) is the record of "a save exists", not a flag in
     the runtime, so a second boot reads the same file a console would.
  4. The message dialog reports `FINISHED` at once with result OK: there is no system overlay to
     draw, and a status of "none" is not one the boot waits for.
- Verified: first boot creates and writes the profile (17,508 B + 844 B), a second boot reads it
  back, `TitleScreen` renders, `make test` 8/8 with `test_savedata` covering the answers above.
  (docs/notes/hle-abi.md)

### D37 - The renderer's no-mapping mode is made correct, not worked around
Status: decided 2026-10-23.
- Problem: with `W2048_PORT_NOMAP=1` the Vulkan path drew nothing (0 % non-black) because
  `max_index` was only computed on the mapping path and vertex-stream sizing was gated on
  `DoubleBuffer`.
- Decision: compute `max_index` from the index data and always size the streams from the vertex
  program in `Vita3K/.../vulkan/scene.cpp`; make `map_memory`/`unmap_memory` no-ops when mapping is
  off; enable `textureCompressionBC` (the font is BC2). Edits stay minimal and in the carried
  Vita3K tree.
- Reopen if: the double-buffer path is retired, or an upstream Vita3K change supersedes these.
- Verified: replay of `<scratch>/a5/cap.capture` (car-profile screen, frames 2740-2759) in NOMAP matches
  double-buffer (99.95 % non-black), and the live run's missing title grid (`ANOM-026`) was proven to
  be a guest-side collinear vertex mesh rather than a NOMAP or `U2F10F10F10` surface-cache fault.
  (private notes)

### D38 - Host fibers are opt-in, and reuse the cooperative scheduler
Status: decided 2026-10-23.
- Problem: a guest call chain emitted as C calls (`FUN_A -> FUN_B -> import`) blocks deep inside
  the host stack. Returning to the dispatcher on a wait would unwind that chain, so the emitter's
  direct-call form needs a way to keep the C stack.
- Decision: give each guest thread an optional host stack (`ucontext`/`swapcontext`, 256 KB with a
  `PROT_NONE` guard page) and let a blocking HLE call yield from inside the chain. The scheduler is
  reused unchanged - the switch asks `guest_thread_schedule()` for the next runnable thread - so
  D10's single-host-thread determinism holds: no host parallelism is introduced, only a stack per
  guest thread on the same host thread. Fibers are off unless `guest_threads_enable_fibers()` is
  called, and every hook is guarded, so the block-by-block dispatcher and the game's own runs are
  unchanged (a 20M-block boot has identical counters with the code in place).
- Reopen if: the emitter's call-chain mode needs more than a stack per thread (priorities,
  pre-emption), or a run needs more host threads, which is D10's business.
- Verified: `src/runtime/tests/test_clock.c` cases 9 and 10 - a semaphore wait three C frames
  deep resumed by another thread's nested chain, a granted delay with nothing else runnable, and a
  wait-for-thread-end resumed by the exiting thread; all three preserve their C locals. With the
  switch disabled the test aborts, so it is testing the mechanism.

### D39 - A second dispatch shape is built beside the first, and chosen at run time
Status: decided 2026-10-23.
- Problem: the block-by-block dispatcher pays a lookup and a loop iteration per *block*, which is
  the largest share of a run's time (docs/notes/performance.md). The function-level emission
  (`src/recompiler/emit_fn_c.py`) runs a whole guest function
  as one C function, but nothing could execute it.
- Decision: link a *batch* of function-level functions into the same binary and choose the path at
  run time with `W2048_FN_DISPATCH=1`. The batch is **every function in the call graph** - 38,064
  functions, 300,236 block locations, cycles, indirect callers and functions that can block
  included - because a function outside the batch is still dispatched block by block, so both shapes
  have to agree on every counter, and because a chain that leaves the batch pays a dispatcher round
  trip. A static cycle is refused per call site by the emitter (`reaches()`), an indirect call is
  bounded at run time (`c->fn_depth`), and a blocking import unwinds (`c->yielded`). The reference is weak: a runtime linked without the batch keeps the block
  path. The batch is compiled at `-O2 -ffp-contract=off`; the block parts stay at `-O0` so a survey
  round stays quick. (D39 was first written for a narrower batch, `leaf_depth <= 2` and
  `can_yield == 0`, 27,007 functions: both filters were removed in `callgraph-8` after the yield
  path was *measured* - 10,946 chains unwound on a yield in 20M blocks with identical counters -
  which took the win from 9.6 % to 47.8 %.)
- The equivalence is the acceptance test, not the speed: a 20M-block `01.04` boot produces
  byte-identical stderr (blocks, IR instructions, imports, missing blocks, per-thread counts,
  final PC) in both shapes. Measured, as the batch grew: 1.09 s -> 0.98 s (about 10 %) with
  `leaf_depth <= 2` and no yielding; 1.13 s -> 0.59 s (**47.8 %**) with every acyclic function
  (81.6 % of executed blocks in chains); 1.08 s -> 0.50 s (**53.7 %**) with every function and the
  indirect call chained too (88.4 %, average chain 300 blocks). Without the per-chain lookup cache
  the first shape was 17 % *slower*, which is why the measurement, not the design, decided it.
- Reopen if: the switch has to be on by default (it must first keep the hang detector working, which
  needs per-block samples), or a chain has to survive a *blocking* import instead of unwinding (then
  fibers, D38, are the mechanism).
- Verified:; docs/notes/recompiler-runtime.md,
  "The hybrid dispatcher".

### D40 - The generated functions are weak, so an overlay replaces one at link time
Status: decided 2026-10-23.
- Problem: a hand-written semantic C version of one guest function (the first of these is
  `src/overlays/`) has to take over from the mechanical translation without editing 38,000
  generated functions or the generated table.
- Decision: every emitted `guest_fn_<entry>` is `__attribute__((weak))`, and the table keeps naming
  the symbol. A strong definition linked from an overlay wins, for direct calls *and* for the table's
  function pointers, with no table change and no emitter rerun.
- Reopen if: an overlay needs to *wrap* the generated version (call it and post-process) rather than
  replace it - a weak symbol cannot alias the version it replaces, so that needs a rename pass
  (`guest_fn_x_mechanical`) instead.
- Verified: `nm` on the part object (`W`), the table object (`U`), `w2048-recomp` (`W`), and a
  relinked binary with a stand-in overlay (`T`); plus a micro-test proving a function-pointer table
  follows the strong symbol.

### D41 - Optimisation that changes the emitted text lives in the function-level shape only
Status: decided 2026-10-24.
- Problem: `--elide-dead-flags` (drop a `cpsr` write a later write in the same block overwrites)
  removes 5 % of the emitted C and about 10 % of the function-level run time, and the same pass
  would apply to `emit_c.py`'s block-per-function output.
- Decision: it is a function-level emitter option (`FN_ELIDE=1` by default) and the block-by-block
  emission keeps every write. That shape is the *reference* the differential compares against -
  both shapes are linked into one binary and `diff -u` of their logs is the acceptance gate - so a
  transformation applied to both would remove the independence that makes a disagreement mean
  something.
- Reopen if: the block emission becomes the shipped path, or a second independent reference exists
  (a Vita3K block trace at a common ordinal), which is what would make the two shapes' agreement
  less load-bearing.
- Verified: 20M and 200M `diff -u` empty between the shapes; the elision's own numbers and the
  reason it is sound are in docs/notes/recompiler-runtime.md ("Dead flag writes").

### D42 - A semantic overlay replaces a function through the linker, and the switch is inside it
Status: decided 2026-10-24.
- Problem: Phase 2 writes readable C for one guest function at a time (`src/overlays/`) and it
  has to replace the mechanical emission of that function, verifiably, and without giving up the
  ability to turn one overlay off to bisect a divergence.
- Decision: the emitter emits `guest_fn_<entry>` weak *and* `guest_fn_gen_<entry>` as a weak alias
  of it; an overlay defines `guest_fn_<entry>` strong, so it wins at link time on every path
  (dispatcher table, direct calls from other emitted functions, indirect calls). The strong
  definition is a six-line wrapper that reads `W2048_OVERLAY_LIMIT` and otherwise calls the alias, so
  the switch is per call and needs no rebuild. The dispatcher only reports the table.
- Rejected: an overlay lookup in `fn_lookup` (D39's dispatch point). It was built first and a
  20M-block run made *three* overlay calls - a chained call is a direct C call, so the dispatcher is
  not on the path at all. Also rejected: renaming every emitted function to `guest_fn_gen_*` and
  emitting forwarding wrappers, which is a copy of 38k functions instead of 38k symbol entries.
- Reopen if: overlays need to *stack* (an overlay replacing another overlay), or the alias trick
  stops working on a compiler we care about (it is GNU C; the generated C is compiled with gcc).
- Verified: `nm` shows `T guest_fn_812e5824` and `W guest_fn_gen_812e5824` at a different address,
  and both names `W` at one address for a function with no overlay; 20M-block `diff -u` empty with
  both overlays on, with `W2048_OVERLAY_LIMIT=0` and with one of the two on; `make test` green; the
  fn path takes the same 0.48 s with the overlays off or on.

### D43 - Real-time vblank pacing (`--realtime-vblank`) for interactive live sessions
Status: decided 2026-10-24.
- Problem: with `W2048_FN_DISPATCH=1` running at ~10M–18M blocks/s, 89 guest virtual seconds pass in
  8.95 seconds of wall time (338 fps). A screen with a 4.0-second redirect delay (`Boot Studio Logo`)
  flashes by in ~300 ms, appearing skipped to a human observer.
- Decision: `--realtime-vblank` paces presentation to the host display clock (60 fps), so guest
  seconds match wall seconds for interactive play. Default deterministic mode (instruction-based
  clock) remains the reference for headless parity gates and bisecting.

### D44 - Opt-in fast-forward block collapse (`W2048_FAST_LOAD=1`) for the heap walk
Status: decided 2026-10-24.
- Problem: the heap's free-list walk (`FUN_812e3bd8`) consumes 30.77% (29.74 million blocks) of the
  100M-block boot loading phase. A mechanical C overlay yields 0 speedup because the compiled
  mechanical C is already `-O2`.
- Decision: `overlay_fn_812e3bd8` in `hotspots_top10.c` (private companion repo, PRIVATE_DIR) implements an opt-in
  `W2048_FAST_LOAD=1` mode that charges 1 block per search instead of charging every free-list step,
  achieving 19.5% more file loading at the same budget (801 MB vs 643 MB at 400M blocks). Default mode
  (`W2048_FAST_LOAD=0`) preserves exact per-block accounting so `diff -u` against mechanical execution
  remains empty.
- Extended 2026-10-24 to the three hottest loading functions (`0x812de66e` the XML/text parser,
  `0x812e3b14` the allocate path, `0x812e3d32` the split path): every block that belongs to a cycle
  charges **no** block under `W2048_FAST_LOAD=1` (`ov_block_loop`), while the instruction count stays
  truthful - a measurement must not lie just because the pacing changed. Same budget, **2,686** files
  / 1.00 GB against 2,228 / 801 MB before and 1,864 / 643 MB with the flag off. The guest's I/O
  sequence is byte-identical (first 6,000 FIOS operations, ignoring host pointers).

### D45 - The runtime's kernel-object table grows; it is not a fixed count
Status: decided 2026-10-24.
- Problem: semaphores, mutexes, lightweight mutexes, lightweight conditions and event flags shared
  64 slots (`GUEST_SYNC_MAX`). The game creates 205 `LwMutex`es during the boot and deletes 6, so a
  `sceKernelCreateSema` answered `SCE_KERNEL_ERROR_NO_MEMORY`, the guest stored that code as the
  handle, and every later `sceKernelWaitSemaCB` answered `ILLEGAL_ID` **without blocking** - a
  worker's wait loop spun and opened an uninitialised file name 52,397 times (ANOM-033).
- Decision: the table grows by doubling from 64 to 65,536 entries (`sync_reserve`,
  `src/runtime/thread.c`), the run summary prints occupancy and create/refuse/delete counts, and
  the first refused create prints a one-shot warning. Vita3K - the behavioural reference - keeps
  these objects in unbounded maps, which is the authority for "no fixed count".
- Measured: 400M blocks goes from 52,409 failed opens / 6 draws to 12 failed opens / 40,953 draws,
  and a live run reaches the title screen. Nothing guest-visible changes: the table is host memory.

### D46 - The host audio sink lives in the live build; the guest's silence is the missing synthesiser
Status: decided 2026-10-24.
- Problem: `sceAudioOutOutput` was answered without playing anything, and its second argument (the
  PCM buffer **pointer**) was read as a length, so the port's "drain" delay was 660 guest seconds.
- Decision: the runtime keeps the `sceAudioOut` contract honest (the length is the port's
  granularity, the call blocks for `granularity / frequency`) and hands the PCM to a host sink:
  an SDL3 audio stream in the port, with an 80 ms latency budget that drops and counts buffers an
  unpaced run produces faster than real time. `W2048_AUDIO=0` shuts the device. (Superseded in
  shape by D67, which replaced this one sink with a backend seam and moved the queue and its budget
  into `src/runtime/audio_device.c`; the contract decisions here still hold.)
- Not decided: filling in `SceNgs`. The game's PCM comes from
  `sceNgsVoiceGetStateData(masterVoice, MASTER_BUSS_OUTPUT_MODULE, ...)` in its own fill callback
  (`FUN_813581e4`), and every `SceNgs*` import here is a "nothing happened" stub, so the guest
  produces silence. Porting NGS (racks, voices, patches, the Scream/ATRAC9 modules) is a
  renderer-port-sized job, and inventing audio the guest did not produce - host-decoding
  `frontend_stereo.fft` into the device - was rejected: the emulator is the reference for what the
  guest produces.
  (docs/notes/audio.md)

### D47 - Out-of-the-box defaults for the live binary
Status: decided 2026-10-24.
- Problem: Running the live binary (`w2048-recomp-live`) required remembering and typing four
  environment variables (`W2048_LIVE=1 W2048_LIVE_WINDOW=1 W2048_FN_DISPATCH=1 --realtime-vblank`)
  plus a massive `--blocks` budget just to see a window and interact with the game. Missing any flag
  produced unexpected behaviour (headless run, 338 fps runaway time, or slow block dispatch). Flags
  belong to debugging, not daily use.
- Decision: When invoked as `w2048-recomp-live` without overriding flags, default directly to:
  1. Live Vulkan rendering enabled (`W2048_LIVE=1`);
  2. Interactive window open (`W2048_LIVE_WINDOW=1`);
  3. Function-level batch dispatch enabled (`W2048_FN_DISPATCH=1`);
  4. Real-time host 60 Hz vblank display pacing (`realtime_vblank = 1`);
  5. Unlimited block budget (`block_budget = 0`).
  CLI flags (`--headless`, `--deterministic`, `--block-dispatch`, `--blocks <N>`) remain fully
  supported for headless test harnesses, golden comparisons, and bisecting.
- Verified: `./build/w2048-recomp-live build/game/eboot.elf --assets build/game/data`
  launches immediately into a 60 fps windowed session with zero environment variables.

### D48 - Mouse touchscreen emulation and window close lifecycle
Status: decided 2026-10-25.
- Problem: The PS Vita front touchscreen (`SceTouch`) was unmapped, preventing touch menu navigation,
  and clicking the window 'X' close button did not stop execution because event polling was gated on
  `(blocks_run & 0xFFFF) == 0`, which function dispatch chains frequently skipped.
- Decision:
  1. Map host SDL mouse clicks and drags to PS Vita front touchscreen (`SceTouch`, port 0, touch 0)
     with coordinates scaled to the Vita touchscreen resolution (`0..1919`, `0..1087`).
  2. Wire `SDL_EVENT_QUIT` and `SDL_EVENT_WINDOW_CLOSE_REQUESTED` directly into `w2048_live_should_quit()`,
     polling events on every check so closing the window terminates the process immediately and cleanly.
- Verified: Mouse clicks emit valid touch packets (`active=1`, `force=128`) verified via
  `W2048_TRACE_TOUCH=1` and `W2048_LIVE_INPUT_PUSHCLICK`; window close button exits the process cleanly.

### D49 - Attract Mode as an automated 3D race testbed with configurable timeout
Status: decided 2026-10-25.
- Problem: Navigating the frontend menu to start a race requires resolving complex UI state machines,
  input focus trees, and profile setup (currently stalled on ANOM-037). However, WipEout 2048 features
  an unattended Attract Mode: after 60 seconds of idle on `TitleScreen`, the engine automatically
  loads and runs an in-game 3D demo race on autopilot (`Demo_Definition.xml` / `Launch 2048`).
- Decision: Support `--attract-timeout <sec>` CLI flag and `W2048_ATTRACT_TIMEOUT` env var to override
  the parsed XML float `timeout="60"` in `AttractModeController` (`FUN_81230e56`). Setting `--attract-timeout 5`
  advances into the demo race load within ~5 seconds of idle (~280M blocks), creating an immediate,
  reproducible testbed for in-game 3D rendering and race CPU hotspot profiling without manual menu input.
- Verified: Race transition fires at 5.0s idle, loading ships, audio banks, particles, and submitting
  1,988 3D scenes with depth buffer targeting 960x544.

### D50 - Save data HLE alignment and Vita3K directory compatibility
Status: decided 2026-10-25.
- Problem: Recomp save data HLE differed from Vita3K's layout and the official SDK contract in seven
  areas (slot param layout, file open mode flags, slot ID bounds `0..slotMax-1`, quota calculation,
  and directory layout), preventing save file sharing between Vita3K and the recomp.
- Decision: Align the save-data HLE (in `src/runtime/hle.c`; there is no `savedata.c`) with `vita-headers` (`SceAppUtilSaveDataSlotParam` 0x34C,
  `SceAppUtilSaveDataFile` 0x40, etc.) and Vita3K's `SceAppUtil.cpp`. Support `--savedata <path>` to
  point directly to Vita3K's `ux0:user/00/savedata/PCSA00015/` save directory. Quota is set to 8,192 KiB
  from `param.sfo`.
- Verified: Booting with `--savedata <scratch>/vita3k-save` successfully detects existing save data, reads
  `-AUTO-/DATA.BIN` (22,787 bytes), decodes the profile, and advances past `Load Save Bootup`. A
  corrupted payload of identical size triggers the game's retry loop, confirming true cryptographic /
  format validation.

### D51 - Thread-local storage (`TPIDRURO`) allocation and coprocessor register emulation
Status: decided 2026-10-25.
- Problem: The runtime emitted coprocessor register reads `MRC p15, 0, rX, c13, c0, 3`
  (`IR_COPROC_TPIDRURO`) as `ir_coproc_get_one_word(c) { return c->fpscr; }`. When the FPSCR's N flag
  was set, `TPIDRURO` returned `0x80000000` (Vita user RAM base). In `guest_fn_gen_812f0cd4`
  (SchemaBinaryLoader), the compiler's TLS cache stored through this thread pointer (`str r1, [r11]`),
  landing on `0x80000000` (`0x480000000` in host memory). In live runs, Vita3K's memory guard trapped
  with `Unhandled access to 0x480000000` (ANOM-036).
- Decision:
  1. `emit_c.py` renders coprocessor operand words from dynarmic's packed encoding.
  2. `guest.h` answers `IR_COPROC_TPIDRURO` (0x0f00000d00030000) with `c->tls`, returning 0 for any
     unmodelled register.
  3. `memory.h` reserves a dedicated TLS zone (`GUEST_TLS_BASE 0xA3000000`, 64 KB per thread across 32
     threads, total 2 MB) registered with `gxm_live_reserve`.
  4. `thread.c` allocates and initialises each thread's TLS block from `sce_module_info` (`0x815181e4`).
- Verified: Store lands safely in `0xA3000000`. Attract Mode runs past 280M blocks into demo race
  loading with zero memory traps or SIGTRAPs.

### D52 - `SceSystemGesture` recognizer state machine and touch tap generation
Status: decided 2026-10-25.
- Problem: `GameModeChoice` options highlighted on mouse click but clicking never transitioned into the
  mode. The entire `SceSystemGesture` family was stubbed with `hle_zero`. The frontend's input manager
  relies on `sceSystemGestureGetTouchEventsCount` and `sceSystemGestureGetTouchEventByIndex` to deliver
  tap events.
- Decision:
  1. Implement `SceSystemGesture` recognizers in `src/runtime/hle.c` using the caller's opaque buffer
     as handle (2,456 bytes), tracking tap/release coordinates and timing.
  2. When the user clicks and releases within a 40 px threshold, generate a `TAP` event on release
     with coordinates from the last down sample.
  3. Support `tappedCount` (distinguishing single tap vs double tap).
- Verified: Clicking "Single Player Campaign" generates a tap event and immediately transitions the
  screen into `newFEshell` (Campaign screen); `test_gesture.c` added with 12 unit test suites green.

### D53 - Attract Mode track setup and GameModeAttractMode interner dispatch
Status: decided 2026-10-25.
- Problem: In Attract Mode, track paths are formatted with NULL (`Data/XML/TrackProfiles/(null)_Profile.xml`)
  and track collision mesh builds with 0 vertices / 0 triangles (ANOM-038).
- Root Cause: Traced to ANOM-043: `globals->+0xe4` (0x8153fd24) is set by `FUN_812b5af2` to `0xdaea1f67`
  (interner hash of `"GameModeAttractMode"`). Because no case in `FUN_811494fa` or `FUN_8115f3de` matches
  this hash, no game-mode manager is created, and race descriptor `0x8153fe00` is never written.
- Decision: Do not hardcode track names at the `Track::Track` call site. Resolve the game-mode registration
  upstream so the factory dispatches the proper mode manager and populates the descriptor.

### D54 - Runtime code-bounds checks and FIOS NULL path diagnostics
Status: decided 2026-10-25.
- Problem: Scene entity recursive updates occasionally pop corrupted stack return addresses pointing
  outside executable code (ANOM-042). When `main.c` halted on unlifted blocks, it recorded data addresses
  into `missing-blocks.txt`, triggering redundant 16-minute translation re-emits on subsequent builds.
- Decision:
  1. In `src/runtime/fios.c`, log an explicit diagnostic whenever a guest formats a path containing
     `(null)` (%s from a 0 pointer), pinpointing missing names at the producer.
  2. In `src/runtime/main.c`, record the executable segment bounds and classify stops: branches to
     data or NULL are classified as returns through corrupted frames rather than unlifted code.
  3. Bar non-code targets from `missing-blocks.txt`, preventing build churn.
- Verified: Eliminates `missing-blocks.txt` pollution across crashing runs.

### D55 - Vulkan unnormalized texture sampling and GXM normalize mode ABI
Status: decided 2026-10-25.
- Problem: The Ship Selection screen and in-game lighting LUTs sample textures with unnormalized
  coordinates (`normalize_mode == 0`, Control Word 3 bit 31). In the vendored renderer, `configure_sampler`
  hardcoded `unnormalizedCoordinates = VK_FALSE`, scrambling sampling, while `texture.cpp:490` spammed
  `LOG_ERROR` on every draw, locking the render thread and causing the window to stutter and hang.
- Decision:
  1. In `src/runtime/gxm.c` and `hle.c`, register `sceGxmTextureSetNormalizeMode` and `Get`, setting
     and reading bit 31 of Control Word 3 in the guest descriptor.
  2. In `Vita3K/vita3k/renderer/src/vulkan/texture.cpp`, support `unnormalizedCoordinates = VK_TRUE`
     when `normalize_mode == 0` (with clamp-to-edge and nearest filtering per Vulkan VUIDs).
  3. Replace the per-draw `LOG_ERROR` with a bounded `LOG_WARN` (max 16 distinct descriptor shapes),
     eliminating render thread stalls. Carried as `src/renderer/patches/vita3k-unnormalized-texture.patch`.
- Verified: `test_gxm_texture.c` added (13/13 test suites green); renders cleanly without log spam.

### D56 - Mode registry investigation and non-synthetic resolution (ANOM-043)
Status: decided 2026-10-25.
- Problem: In Attract Mode, `globals->+0xe4` is written to `0xdaea1f67` (interner hash of `"GameModeAttractMode"`).
  The backend manager factory `FUN_811494fa` dispatches via a 21-way jump table (`tbh [pc, r0, lsl #1]`)
  that handles legacy IDs 1..21 only. Because no case matches `0xdaea1f67`, no attract manager is created.
- Findings:
  1. The runtime registry at `0x81965b28` holds 141 dynamically registered events (four classes).
  2. `"GameModeAttractMode"` is absent from the registry (current mode `0x82787e00`, class `0x815161cc`).
  3. No ID $\ge 22$ can match a case in `FUN_811494fa` by construction.
- Decision: Do not synthesize arbitrary values or route hashes to dummy cases (Guardrail 3). Investigate
  why the attract mode object does not register or map to legacy ID 2 (`"Demo"`), which already has a case.

### D57 - Texture dimension plausibility validation and input recorder (ANOM-045)
Status: decided 2026-10-25.
- Problem: On the frontend `profile` screen (3D ship preview), a texture unit bound to matrix floats
  was decoded by Vita3K as a `32768x16384` texture (all-ones dimension fields). `swizzled_texture_to_linear_texture`
  attempted to copy 512 MB in a byte-by-byte loop, causing a 26-91 s freeze followed by a memory fault at
  guest `0x100000000` (host `0x500000000`, ANOM-045).
- Decision:
  1. In `src/runtime/gxm.c` (`texture_plausible`) and `src/renderer/src/port_commands.cpp` (`submit_record`),
     refuse texture records whose decoded dimensions exceed the Vita SDK maximum of 4096.
  2. In `src/renderer/src/port_live.cpp`, add live input transition recording (`W2048_LIVE_INPUT_TRACE=1`)
     and support semicolon-separated key lists in `W2048_LIVE_INPUT_PUSHKEYS`.
- Verified: Replayed navigation reaches frame 3200 cleanly with no fault; the `profile` screen renders.

### D58 - Floating-point to integer rounding mode preservation (ANOM-042 fixed)
Status: decided 2026-10-26.
- Problem: In Attract Mode, the game crashed with a corrupted stack return address (`0x8153fb10` or `0x0`).
- Root Cause: In `FUN_8119f0dc` (grid placement shuffle), `i = rand() % (count - 1)` computed modulo via
  `vdiv.f64` followed by `vcvt.u32.f64` (`FPDoubleToFixedU32`, mode 3 = towards zero / truncation).
  The recompiler's `emit_c.py` dropped the rounding mode argument and narrowed `f64` to `float`, while `guest.h`
  rounded to nearest (`nearbyint`). For large dividends, `rand() % 6` returned out-of-range values (e.g. 22),
  causing the swap of two array elements to write past the end of a local array and exchange the saved `lr` with saved `r9` on the stack.
- Decision:
  1. In `src/runtime/guest.h`, update `ir_to_fixed_u32`/`s32` to take and forward rounding modes 0-4,
     preserving `double` precision without narrowing to `float`.
  2. In `src/recompiler/emit_c.py`, pass dynarmic's rounding mode operand.
  3. In `src/runtime/main.c`, add `W2048_WATCH_VALUE` filter for uncapped value transitions.
- Verified: `test_fp_conversions.c` added; all opcodes verified against dynarmic JIT across all rounding modes.
  `W2048_CLOCK_DIV=200 --attract-timeout 5 --blocks 500000000` runs to budget completion with 0 missing blocks.

### D59 - GXM draw-program contract and a growing shader-id table (ANOM-046 fixed)
Status: decided 2026-10-27.
- Problem: eleven of the ship preview's twenty-four parts were drawn with no program (dark stretched
  triangles), and looked "clean" only if the draw was skipped. The shader patcher's program table held a
  fixed 128 entries, the frontend registers 203, and `sceGxmShaderPatcherRegisterProgram` answered
  `OUT_OF_MEMORY` for the last 75 - which the engine stores as the *material's* shader handle, so the
  create that followed asked for id 0.
- Decision:
  1. In `src/runtime/gxm.c`, `programs_reserve` grows the table by doubling from
     `GXM_INITIAL_PROGRAMS`; the only remaining refusal is the host allocator's, and it names itself.
  2. A draw whose resolved vertex or fragment program is 0 is refused with
     `SCE_GXM_ERROR_NULL_PROGRAM` before anything is emitted, and counted in the run summary
     (`gxm draws : N refused (no program)`). Kept as an invariant, not as the fix.
  3. A NULL `sceGxmSetVertexProgram`/`...FragmentProgram` clears the context's program - the SDK
     reading; Vita3K keeps the previous program instead. The two differ only for a draw the engine
     means to drop, and every material has a shader again, so the contract is the SDK's.
  4. A precomputed state stands in for a cleared plain program (SDK `gxm/context.h`).
- Verified: `test_gxm_draw_program.c` (400 distinct ids, a NULL set clears and the draw is refused, a
  precomputed state stands in); `make test` 12 suites green; a live ship run reports 203 registrations,
  0 refusals and 0 create failures, and the hull renders with its livery. The 400M offline summary is
  unchanged - the boot never reaches 128 registrations, so the bug only existed on the frontend path.
  (private notes, ANOM-046)

### D60 - The game-mode id is a name hash, and a new GXM refusal uses the SDK's error value
Status: decided 2026-10-27.
- Problem: ANOM-043 recorded `globals+0xe4 = 0xdaea1f67` as a value that "came out wrong", and task
  63's brief proposed mapping the attract mode onto legacy id 2 (`Demo`) to unblock it.
- Findings:
  1. `FUN_812b5870` hashes a `std::string_view` (`FUN_812e6102` is `strlen`; `FUN_812e7124` builds a
     reflected CRC-32 table, maps each byte through the tolower table at `0x814e7f80`, runs with
     init 0 and a final complement, and parses `#<8 hex digits>` back to its value first).
     `CRC32_lower("GameModeAttractMode") = 0xdaea1f67` exactly, so a console computes the same id - the
     value is a case-insensitive name hash by design, not a corruption.
  2. `FUN_811494fa`'s `switch(globals+0xe4)` runs only when no mode object is current
     (`FUN_812b5890()` empty); the call between the id and the switch, `FUN_81000f40`, is the setup
     log. The attract manager's ctor, the launch task and its update never run at all (320M blocks).
- Decision:
  1. **Do not synthesise or remap the mode id.** `Demo`/2 is not "the attract mode's id"; it is a
     different legacy mode, and substituting it would make a wrong state look plausible (GUARDRAILS
     3, D56). The attract-mode question stays at the layer ANOM-043 names - which path is supposed
     to consume a hashed id - and its next check is the emulator's value for `0x8153fd24` and
     `0x8153fee8` at the launch.
  2. **An indexed draw with a NULL `indexData` is refused** with the SDK's
     `SCE_GXM_ERROR_INVALID_POINTER` (`0x805B0004`) and counted, and a zero `indexCount` is skipped
     and counted; the ported renderer returns early on the same condition. The counters are in the
     run summary, so a screen that should draw says so.
  3. **A new GXM refusal uses the SDK's error range.** `gxm.h`'s `GXM_ERROR_*` family is
     `0x805F00xx`, which `gxm/error.h` does not define (the whole range is `0x805B00xx`). Changing
     every existing refusal is a separate contract change with its own census, so it is recorded as
     ANOM-048 and only the new code uses the declared value.
- Verified: the id reproduction is bit-exact against the run's value; `test_gxm_draw_program.c` pins
  the two refusals and the skips; `make test` 12 suites green; the guard is visible in the live
  binary (`strings ... | grep "no index buffer"`), and a 320M-block attract run reports
  `0 refused (no index buffer), 0 skipped (0 indices)` - so the guard is an invariant here, not the
  attract-mode fix, which is upstream.

### D61 - The runtime declares its own guest zones GPU-visible (ANOM-047)
Status: decided 2026-10-27.
- Problem: from the frontend's handover to the attract race the engine hands GXM vertex streams and
  index buffers that live in the **C heap** (`0x82E37610`, `0x82ECEA00`). The ported renderer
  resolves every stream and index through the table built from the guest's `sceGxmMapMemory`/USSE
  declarations (`VKState::mapped_memories`); the heap is not in it, so those draws logged
  `Buffer at address ... is not mapped` (816 in 60 s) and were dropped - the race rendered garbage.
- Findings:
  1. The guest declares four ranges: `0x92000000+96 MB`, `0x98000000+111 MB`, and two USSE maps
     (`0x9ef00000+64 KB`, `0x9ef54000+1 MB`) that lie *outside* both big ranges.
  2. Our HLE dropped the USSE declarations entirely and answered `*offset = 0` where the reference
     answers the mapping's address, so a pool outside the guest's own ranges could never resolve.
  3. The heap is a zone this runtime invented; on a console the game's `malloc` memory is inside
     blocks it allocates and maps, so those same pointers are GPU-resolvable there. GUARDRAILS 16 at
     the allocator level.
- Decision:
  1. `gxm_declare_runtime_zones()` declares the C heap, printf scratch, per-thread TLS and the GXM
     object zone as GPU-visible, called from the first `sceGxmBeginScene` (the first moment the sink
     exists), idempotent and deduplicated against the guest's own declarations.
  2. The USSE maps are declarations too: both are forwarded (aligned, deduplicated, emitted as the
     same `MemoryMap` command) and answer the guest address of the mapping; a NULL pointer or
     out-pointer is refused per `gxm/error.h`.
  3. Only zones the guest cannot know about are declared. The memblock zone is *not* declared - the
     guest maps its own sub-ranges there and a blanket declaration would shadow them.
  4. `W2048_PORT_NOMAP=1` stays a diagnostic, not the fix: it removes the failure by copying every
     buffer per draw, which hides an undeclared zone rather than declaring it.
- Verified: 8 declarations logged once each; `not mapped` 816 -> 0 with host mapping on; a 70 s
  windowed run survived to the timeout; frame 1560 renders the loading screen at 99% cleanly;
  `test_gxm_draw_program.c` pins the offset, the refusal and the zone predicate; `make test` 12
  suites green. Cost: ~259 MB of host-visible mapped buffers on top of the guest's ~208 MB.
  (private notes, ANOM-047)

### D62 - The emulator's captured renderer input is the source of truth for a screen
Status: decided 2026-10-27.
- Problem: the attract race renders as unrecognizable garbage in our build while Vita3K draws it.
  Small speculative fixes (a stride, a state field) generate noise and do not converge - the user's
  direction after several such attempts.
- Decision:
  1. **Compare renderer input, not pixels.** The emulator's `W2048_CAPTURE` writes the same format
     our runtime does: the `renderer::Command` stream plus a snapshot of the guest pages it reads.
     Two captures of the same screen can be diffed field by field - index bytes, vertex bytes,
     uniform blocks, program bytes, state payloads - with **content hashes**, never addresses (the
     two guests place the same pools at different bases: `0x60000000`/`0x70000000` in the emulator,
     `0x92000000`/`0x98000000` here).
  2. **Locate the window by code, not by eye.** `W2048_TRACE_DRAW` counts draws per frame: the
     attract race is the sustained 285-1044 draws/frame regime (title screen 200-500, frontend 11-23).
  3. **Validate the instrument on the known-good stream first** (GUARDRAILS 23): replay the emulator
     capture through `build/renderer/replay`; only then trust a diff against our runtime.
  4. **Content determinism is pinned by overriding the choice, not by matching RNG seeds.** Both
     `srand`/`rand` are HLE imports here (glibc) and `UNIMPLEMENTED` in Vita3K, and the seed is a
     clock read, so seeds cannot be matched without patching the emulator; instead the attract
     track/ship is forced on our side with the same data-override machinery as `--attract-timeout`.
- Verified: 10-frame capture of emulator frames 11100-11109 (217 MB, 55,249 commands) loads;
  replay through the port reaches a draw and faults on a page the capture does not describe - the
  next defect, recorded in the investigation RESULT.

### D63 - One RNG implementation on both sides, not a pinned choice
Status: decided 2026-10-27.
- The 2026-10-27 findings, the superseded `vita3k-libc-rand.patch` decision and the 2026-10-28
  correction (findings 1 and 3 turned out to be instrument artefacts) are in
  the private notes. No content pinning: `--attract-track`/`--attract-ship` are
  not added for this purpose.
- **Updated 2026-10-31 (task 68): one generator on both sides, and a lever that re-anchors it.**
  1. **Finding 1 is also an instrument artefact, from the other side.** The game *does* call `srand`:
     once per run, from the boot, at `FUN_81003dd2+0xc0`, with
     `sceKernelGetProcessTimeWide() / 1000` as the seed - and it draws 16 values from the `.data`
     initial state before that. So a stream without a fixed seed differs run to run by construction,
     in *both* producers.
  2. **The generator is `libc.elf`'s own, decompiled**: `srand` (0x81003274) stores `(uint64_t)seed`
     into the 64-bit state at 0x8103d0a8 (initial 1), and `rand` (0x81002e9c) steps it with
     `state = state * 0x5851f42d4c957f2d + 1` and returns `(uint32_t)(state >> 32) & 0x7fffffff` -
     Knuth's 64-bit MMIX LCG. Our runtime had been answering with the host C library's `rand()`,
     a different algorithm, so even a matched seed could not match the content.
  3. **The lever is `W2048_RAND_SEED=<uint32>`** (CLI `--rand-seed N`): the state starts at that seed
     and every `srand` resets it to that seed instead of the guest's clock reading. `W2048_TRACE_RAND=1`
     logs each call with the caller's `lr`. On Vita3K's side both the HLE implementation and the
     routing live in `src/renderer/patches/vita3k-libc-rand.patch`: `SceLibc.cpp` carries the same LCG, and
     `load_self.cpp` leaves `libc.suprx`'s `srand`/`rand` exports unregistered while either variable
     is set, so the eboot's stubs stay `svc #0` and take the HLE path. **Opt-in deliberately**: calls
     made *inside* `libc.suprx` keep using its own copy of the state.
  4. **Verified on our side** (`w2048-recomp-live`, `attract-mode-reenter.nav --attract-timeout 5`):
     one `srand` (boot), 16 draws before it, and the attract track pick is `rand #20` at
     `lr=0x812bd0cf` - the **third** draw of the anchored seed - with the ship pick at `#1962`
     (`lr=0x812bd32f`). Three seed-42 runs gave byte-identical picks and `track="tower"`; seed 1337
     gives a different pick and `track="bridge"`. Nothing per-frame draws on the title screen, so no
     mode-entry hook and no virtual clock is needed for the track to be reproducible.
  5. **Verified on the emulator's side, behaviourally**: with `W2048_RAND_SEED=42 W2048_TRACE_RAND=1`
     Vita3K draws the same LCG values (`#1 = 2104627054`) from guest code at the addresses its own
     image uses, 16 draws then one `srand` then draws at one site - the same *structure* as ours.
  6. **What blocks a same-pick comparison, and it is not the RNG.** The installed app the emulator
     runs is **APP_VER 01.00** (`ux0/app/PCSA00015/sce_sys/param.sfo`) while this recompilation is
     **01.04** (`<dump dir>/PCSA00015`): segment 0 is `0x504914` bytes there against `0x5181e8` here, so
     every guest address differs (its boot `srand` is `lr=0x81003d77`, ours `lr=0x81003e97`) and the
     two images are not expected to reach the pick with the same number of draws. Comparing the
     chosen track/ship therefore needs the emulator to run *our* image, which means installing the
     01.04 `eboot` into its app directory - a change to the Vita3K user data, not made here.
  (docs/notes/hle-abi.md, "`srand`/`rand` are the console's generator"; docs/notes/deterministic-mode.md,
  "The guest RNG")
- **Updated 2026-11-24 (online-50, closes ANOM-108): opt-in restored, clock-site-only scope, `--online` refused.**
  1. No default seed: the hard-coded 42 (main.c, from e90a34c) is gone; a seed is pinned only by an explicit
     `--rand-seed N` / `W2048_RAND_SEED`. Without it the game seeds from the clock as on a console.
  2. A pinned seed replaces ONLY the boot clock seeding, `srand(sceKernelGetProcessTimeWide() / 1000)` (FUN_81003dd2,
     call 0x81003e92; `hle_srand` tests lr 0x81003dd2-0x81003ea0). The generator's state still starts at the seed
     (item 3). Every other guest `srand(x)` keeps x (the event lookup FUN_812ba9b6 does `srand(event_id); rand()`).
     online-49's `online_enabled()` special case is removed: one rule for all modes.
  3. `--rand-seed` / `W2048_RAND_SEED` together with `--online` / `W2048_ONLINE` is refused at startup (message, rc 1).
  4. Why: the id-seeded lookups are already deterministic; pinning them changed game behaviour (online-49, ANOM-107:
     each instance resolved the host's event id to its own class; offline the same pinning made every event lookup follow
     the seed instead of the id, ANOM-108).
  5. Consequence for item 3 above: the Vita3K side (`vita3k-libc-rand.patch`, tagged `reference` in the series) still pins
     EVERY `srand` when `W2048_RAND_SEED` is set, so "one generator on both sides" now holds for the LCG and for the
     boot-site pin, not for the id-seeded calls; those are not pinned here. The patch is not applied in
     `third_party/Vita3K` nor in the workspace `Vita3K/` (upstream); only an earlier, separate patched tree had it.
     Bring the patch to the clock-site rule before using it for a same-pick comparison (not done).

### D64 - GXM state object tables grow dynamically (ANOM-046, ANOM-049)
Status: decided 2026-10-28.
- Problem: The GXM layer allocated fixed static arrays for bookkeeping tables. Shaders previously hit fixed 128 (ANOM-046), and precomputed objects hit fixed 64 (ANOM-049), causing subsequent registrations to fail with `OUT_OF_MEMORY` and in-race draw calls to be dropped with `INVALID_POINTER`.
- Decision: Precomputed draw and state tables grow dynamically with initial capacity 1024, doubling via `precomputed_reserve` and `alloc_precomputed`, matching `programs_reserve`.
- Verified: `test_gxm_draw_program.c` tests 2,500 registrations; live race run registers 33,665 precomputed objects with 0 dropped draws and renders full 3D world geometry (88.35% non-black world target, 99.75% non-black swapchain).
- Applied again 2026-10-29 to the shader patcher's own tables (ANOM-050): 128 entries for patched
  vertex *and* fragment programs, both creates returning success when full, so the draw kept the
  previously bound program - another material's shader and its blend record. 520 vertex and 253
  fragment creates per navigation to the race. Both tables grow now, pinned by
  `test_gxm_patched_programs.c` (400 creates; it fails against the old capacity).

### D65 - Comparing our rendering with the emulator: same moment, inputs first (ANOM-050)
Status: decided 2026-10-29.
- **Problem.** "Our race looks wrong" had been chased with renderer-level instruments, parameter
  sweeps and frame-number-keyed captures; frames do not transfer between runs (a frame index is
  per-run, and the same number was a different screen in two of our own runs), and a picture cannot
  say which pass painted a rectangle.
- **Decision.** Capture *the same moment* on both producers with a rule that names no frame number:
  arm on the first frame that issues at least `W2048_CAPTURE_MIN_DRAWS` draws (default 200; measured:
  every 2D screen peaks at 29, the first 3D frame draws 602). `W2048_CAPTURE_ON_RACE` is the same
  switch on both sides. Compare **inputs before pictures**: align the two digests by *what the draw
  is* (draw parameters plus the index buffer's content hash), rebuild program identity from the USSE
  **code** rather than the GXP container (GUARDRAILS 61), and decode per-draw render state from the
  captures' `SetState` payloads. Only then look at the images.
- **Why not a frame number.** It cannot be chosen in advance - the frame the race starts on depends on
  how many frames the intro and the menus took - and `W2048_DIGEST_FOLLOW_CAPTURE=1` exists so one
  emulator run yields both the capture and the digest of exactly the frames it holds.
- **Why the gate is not the track-profile path on the emulator.** Our runtime sees the fios entry name
  (`TrackProfiles`) because its HLE resolves it; the emulator's game runs its own `libfios2`, which
  resolves the path in guest code, so `io::open_file` only ever sees the archive - measured: 0 hits in
  17,616 frames. The path is logged there and arms nothing (GUARDRAILS 43: a filter that never fires
  looks exactly like a capture that never arms).
- **Verified.** The first use found ANOM-050 (patched program tables) in one comparison: 183 of 214
  shared world meshes ran with identical program code and all 183 with byte-identical vertex streams,
  while four meshes ran with another material's fragment program and blending disabled.
- Procedure, switches and numbers: docs/notes/renderer-port.md, "The race-frame differential".

### D66 - SceNgs is a host engine, ported from Project Nativ (docs/notes/audio.md)
Status: decided 2026-10-31.
- **Problem.** Every `SceNgs` import answered "ok, nothing happened", so the game's audio thread
  ran, pulled the master buss, and wrote 2,496 buffers of silence per 400M-block run. The engine
  is the DSP's work on the console (the codec engine drives an audio DSP), so it cannot be
  recompiled: there is no ARM code for it in the image.
- **Decision.** Implement the engine in the runtime (`src/runtime/ngs.c`): a system, racks of
  voices built from a voice definition, patches with a 2x2 gain matrix, per-module parameter
  blocks (player, envelope, distortion, equalizer, filter, reverb, compressor), and
  `SystemUpdate` rendering one granule whose master buss state data is the game's output. The
  reference is Project Nativ's C implementation of the same engine (`nativ/runtime/audio/ngs.c`,
  which was developed against this same title's data); it is ported rather than re-derived, and
  the differences from it are recorded in docs/notes/audio.md.
- **Why not Vita3K's `ngs`.** It exists and is the behavioural reference for the *contract*, but it
  is C++ over its own voice-definition objects and its modules are largely unimplemented; the C
  implementation is what this runtime's flat guest memory and import ABI match.
- **ATRAC9.** The music is ATRAC9 packets fed to a `ScreamAtrac9` voice, so the decode is the
  engine's job. `libatrac9` (MIT, Alex Barney) is vendored unmodified under
  `third_party/libatrac9` and compiled as its own objects.
- **Verified.** `test_ngs.c` (system sizing, a 600-voice rack, a mono player through a patch into
  the master buss sample-exactly, player state, key-off, AT9 section details, stale handles) and a
  400M-block run: 140 voices, 276 patches, 2,323 granules, **1,543 with sound**, peak 12,542; the
  WAV dump's master is 24.78 s at -22 dBFS RMS with 0 samples over full scale before the limiter.
- **Not modelled:** the compressor's dynamics (pass-through), distortion's wet path, pauser
  ramps, the pitch-shift/delay/generator modules (this game builds none of them), and the
  side-chain compressor's gain reduction (its key input steers no audio).

### D67 - The audio device is a backend seam, not one library
Status: decided 2026-10-31.
- **Problem.** The sink was one SDL3 stream inside the renderer port, so sound existed only in a
  live build and only through SDL; the asking question was "alsa, pulse, windows and macOS".
- **Decision.** `src/runtime/audio_device.c` owns the queue, the pump thread, the latency
  budget and a backend registry; a backend is a name plus three calls (`open`, a blocking
  `write`, `close`). The backends built here are `alsa` and `pulse` (both loaded with `dlopen`,
  so neither is a build dependency), `sdl` (through the port's C API, live builds only), `wasapi`
  (Windows shared mode) and `coreaudio` (macOS AudioQueue), plus `null` (counts and discards, the
  default for a plain build and what the host tests run against). `W2048_AUDIO_BACKEND` names one;
  unset tries `alsa, pulse, sdl, wasapi, coreaudio` in order and falls back to `null`.
- **Why dlopen for ALSA and Pulse.** A machine may have neither; the game must still run. The two
  calls the sink needs (`snd_pcm_writei`, `pa_simple_write`) block when the device buffer is full,
  which *is* the pacing: the pump thread spends its time there and the queue stays short.
- **Why the queue stays in the runtime.** The guest's clock is virtual, so an unpaced run produces
  buffers about three times faster than real time. Past `W2048_AUDIO_LATENCY_MS` (80) the surplus
  is dropped and counted rather than played late: a queue that absorbs it plays minutes behind the
  picture.
- **Verified.** `test_audio.c` (backend selection and fallback, mono and 24 kHz conversion through
  the device's own capture, the latency budget's drop counter), and on this machine both Linux
  backends play a paced 0.5 s tone in 0.50 s of wall time with 0 dropped and a 10 ms queue.
  WASAPI and CoreAudio are written against their SDKs but are **not** verified here - this machine
  runs Linux - and a live run must be the first thing to check them.

### D68 - SceAudio's ports are the guest's; the device is the machine's
Status: decided 2026-10-31.
- **Problem.** The old port answered with four invented error codes (the real ones are
  `0x80260001` `NOT_OPENED` through `0x8026000D` `OUT_OF_MEMORY`), kept a single port's state in
  four globals, let `SetVolume` answer 0 without storing anything, and reported `GetAdopt` as 0.
- **Decision.** Take the contract from `vita-headers` (`psp2/audioout.h` and
  `psp2common/audioout.h`), with Vita3K's `SceAudio.cpp` as the second reference:
  - `len` is a frame count, `SCE_AUDIO_MIN_LEN` (64) to `SCE_AUDIO_MAX_LEN` (65472) in multiples of
    64; MAIN requires 48 kHz; mode 0/1 is mono/stereo; a full port table is `PORT_FULL`
    (`0x80260005`).
  - Ports are the platform's (16 slots is more than FW 3.60's eight MAIN + one BGM + one VOICE, and
    it is not keyed by a guest allocation, so a fixed table is the platform's limit, not an
    invented one). Each port keeps its own length, rate, channel count and Q15 volume, and the
    device plays the first port's format - a port opened at another rate or channel count is
    converted on the way in.
  - `sceAudioOutSetVolume` stores the Q15 per-channel values (left, right, both read even for a
    mono port) and the buffer is scaled by them; `sceAudioOutGetAdopt` answers 1 for the three
    profiles and the error for anything else, as the reference emulator does.
  - `sceAudioOutOutput(port, NULL)` waits for the queue instead of playing anything.
- **Verified.** `test_audio.c` covers each refusal, the volume (a captured buffer at half gain) and
  a full port table; the run's report prints the port count and the device's own tally.


### D69 - The movie path is four libraries under the game's own player, on FFmpeg
Status: decided 2026-10-31; demux, AAC and the codec-memory API implemented, the player's decode
threads not yet fed (docs/notes/video.md).
- **Problem.** The intro movie never played: `sceMp4OpenFile` answered -1, so the game's own
  player took its failure branch and the boot skipped 99.5 s of video. There is no `SceAvPlayer`
  here - the player is recompiled guest code at `0x81347000-0x81349200` - and `SceMp4` has **no
  public header anywhere**: Vita3K loads Sony's own `libscemp4.suprx` as guest code and its
  `SceMp4.cpp` is entirely UNIMPLEMENTED, and Project Nativ answers every `SceMp4` import with
  failure, so neither reference has ever played this movie.
- **Decision.** Implement the four libraries the player drives - `SceMp4` (demux), `SceVideodec`/
  `SceAvcdec` (H.264), `SceAudiodec` (AAC) and `SceCodecEngine` (the unmap-memory blocks both
  decoders allocate through) - on the FFmpeg build already vendored for the renderer port
  (`Vita3K/external/ffmpeg`, plain ELF static libraries, gcc-linkable). `SceVideodec` and
  `SceAudiodec` have public contracts (`vita-headers` `videodec.h`, `audiodec.h`); `SceMp4`'s
  structures are read off the guest's own call sites and every offset names the instruction that
  reads it (docs/notes/video.md). File I/O goes through the guest's `fios` so `app0:` paths resolve as
  they do for the rest of the data.
- **The skip flag.** `--skip-video` / `W2048_SKIP_VIDEO=1` answers `sceMp4OpenFile` with failure -
  the old behaviour - so an automated run can have the boot without the movie. With it, a
  460M-block run presents 2,946 frames and reports 0 missing blocks, as before.
- **The elementary stream size bridge (`unit_slots`).** On PS Vita hardware, `SceMp4` and `SceAudiodec`
  are separate system modules; `SceAudiodecCtrl.inputEsSize` is an output parameter populated by
  the decoder, and Vita3K's `decode_audio_frames` passes `ctrl->es_size_max` (1536 bytes) to its AAC decoder.
  Our recomp uses FFmpeg's `av_new_packet`, which benefits from knowing the demuxed container packet size
  accurately. `video.c` caches `(dst, size)` in `unit_slots` when `sceMp4GetNextUnitData` copies units,
  which `audiodec.c` queries before falling back to `CTRL_ES_MAX` (1536). While the guest player's
  in-flight ring buffer has only ~32-64 units, `unit_slots` was set to 16,384 (128 KB RAM) so the
  entire 99.5-second movie (~7,648 units @ 76.8 units/s) fits without wrapping, preventing packet
  size cache misses throughout playback.
- **Why not a video player in the runtime.** The frame the game draws is a GXM draw of a
  YUV420 texture the guest owns; the decode has to land in the guest's buffer with the guest's
  pitch, which is what `sceAvcdecDecode` already is. Anything else would be a second renderer.
- **What is not done.** The player's demux thread hands out the whole file (7,648 units) and the
  decode threads never receive a unit, so no frame is decoded yet; the next check is named in
  docs/notes/video.md ("What the run does now").



### D70 - The renderer submits on the guest thread; no render thread
Status: **reopened and superseded 2026-11-07 by the task 18 async submit thread** (the text below is the original decision, kept for the reasoning).
- **Superseded by.** The sink now submits from a dedicated host thread (`w2048-submit`, `port_live.cpp`) by default for a realtime run with a window; the guest thread only enqueues
  (docs/notes/renderer-port.md "Async submit thread", design in the private notes). It is off for `--deterministic`, `--headless`, capture and the order-sensitive
  instruments, and `W2048_LIVE_ASYNC=0` forces it off, so the synchronous order that deterministic mode, capture/replay and the frame differential assume (D20) is kept where it is needed.
- **Why it was reopened.** The reopen condition was met: with the spikes removed at their source (task 15b/18t) the frame had no headroom in the 16.7 ms interval in steady state (main host thread
  about 16.4 ms with submit 3.5-4.4 ms and frame_cb 2.6 ms on it), and the record-time snapshots the condition asked for were built first (uniform snapshot at bind, protect-before-read texture cache, atomic
  surface dirty flags, `vita3k-*.patch` in docs/notes/renderer-port.md). Measured (docs/notes/performance.md "Async submit thread: perf result"):
  main-path busy about 16.4 -> 11.1-11.5 ms/frame at 60 Hz, frames over 22 ms 4.3-7.0 % -> 1.3 %, frame p95 21-22 -> 16.3-16.5 ms. Equivalence: frame-hash oracle IDENTICAL to the baseline, 100,000-frame soak clean
  (docs/notes/renderer-port.md "Async submit: default on, soak, validation").
- **What it costs.** A coupling that is bounded, not absent: the guest runs at most one frame ahead (`W2048_LIVE_ASYNC_DEPTH=1`; 2 reads vertex streams a frame late); the verify mode still finds 3 vertex reads
  per 3.2 M Draws that the guest rewrote first and a few texture reads in the video picture ring (ANOM-062, not investigated); frames >= 33 ms rose from 0-2 to 8-14 per 5,040 (ANOM-063); at 120 Hz the display gate hands the
  renderer's first-use spikes to the guest. 120 fps is not reached (87 fps average, about 3.8 ms short on the guest thread).
- **What would reopen it (back to the synchronous default).** A verify-mode hit that reaches pixels (a frame differential against sync, or a visible flicker) or any deadlock/watchdog dump in a soak; the
  3 vertex hits turning out to be a read the renderer really does late on a path that matters; or a new instrument that must see commands in guest order and cannot be made to refuse async. Original reopen text, now spent:
  the frame no longer fits the vsync interval after the spikes are removed, or submit above about a quarter of the frame in steady state.

#### Original decision (2026-11-06)
- **Problem.** Vita3K's renderer is built as a producer/consumer pair: the guest thread records
  commands and a render thread consumes them. The live sink could have kept that shape.
- **Decision.** The sink submits synchronously from the guest's own thread (`submit_record` in
  `port_live.cpp`, a zero-drain queue that does not wait out `max_wait_ms`:
  `vita3k-zero-drain-no-wait.patch`, GUARDRAILS 32). There is no render thread and no async submit
  thread. The pacing log's `submit` column is therefore guest-thread time.
- **Why.** A queue and a second thread would have to carry what the guest rewrites between flushes
  (uniform rings, vertex buffers) and the texture write trap that tells the renderer the CPU changed
  a texture (GUARDRAILS 10, 70, 74). The synchronous order is also what deterministic mode, capture and
  replay and the frame differential assume (D20, docs/notes/deterministic-mode.md). Keeping the port's
  queue API while submitting synchronously needed the zero-drain patch, or the sink paid the
  producer queue's idle wait (ANOM-019, GUARDRAILS 32).
- **What it costs.** In a seed-43 attract race the steady frame is guest ~10.5 ms plus submit ~3.8 ms of
  a 16.7 ms vsync interval (docs/notes/performance.md), so steady-state fps is not limited by it. The
  cost is in the spikes: first-use work (CPU PVRTC decode, pipeline creation) lands on the guest thread
  and shows as a 100-230 ms submit at the start of a race. Work that is off the hot path by nature
  (the pipeline-cache save) is moved to a background thread on its own, not by adding a render thread.
- **What would reopen it.** The frame no longer fits the vsync interval after the spikes are removed at
  their source (pre-decoded textures, more pipeline recipes), or a profile shows submit above
  roughly a quarter of the frame in steady state. Then an async submit thread is the next step, with
  record-time snapshots of every guest-rewritten buffer and the texture dirty flags, and a
  `--deterministic` mode that keeps the synchronous order.

### D71 - Thread separation: designed, parked
Status: **reopened 2026-11-21 - building option B** (user, after ANOM-092/D74: the render thread on its own host thread, rest cooperative; option A (NGS worker) and C not now). Staged as the design's steps 1 (extract the dispatcher), 3 (thread-safety groundwork, single runner), 4 (B behind a switch), 5 (soak, then default); one delegated task per step, each gated. Progress: steps 1, 3 and 4a done 2026-11-21 (96078f1, b99a6a4, a952044, task-99; `W2048_THREADS=rt`). **Step 5b done 2026-11-22 (user ruling after task-100 and a hand test: input, window, profile ship, race start fine): runner groups are the DEFAULT in the live binary** (`--threads off` / `W2048_THREADS=off|0` opts out; modes that need a total order - deterministic, headless, capture/replay, block budgets, total-order traces - fall back to cooperative with one info line unless `rt` was asked for explicitly; the plain build is unchanged; task-102, always-on error reports in docs/notes/recompiler-runtime.md "Error reports"). Earlier status: **parked 2026-11-07** (native-perf work stopped at the user's request). Amends the "interim" status of D10 only in that its reopen condition was met on paper and the design was written; no code was built.
- **Design.** Guest threads stay cooperative; the Graphics::RenderThread and the NGS render would run on their own host threads ("runner groups"). Predicted steady 120 Hz frame from the measured split (main ~6.3 ms, render thread ~3.3 ms, audio_out ~0.75 ms of a 10.4-10.5 ms frame): NGS on a worker (A) 9.9 ms; render thread on its own host thread plus A (B+A) 7.1-9.6 ms depending on `f`, the fraction of main's frame at which it waits for the render thread. Full guest-thread-per-host-thread (C) buys ~0.2 ms more than B+A and is not recommended. The design is a local file (not in git).
- **Why parked.** Effort L (B about 3 weeks), and the risks are the ones D10 named: LDREX/STREX and `-O2` loads in 1,000+ exclusive sites, GXM/HLE tables assuming one producer, and a race class in a project whose method is deterministic comparison. The cheaper levers (async submit D70, FN_VEC, overlays) took the frame from 10.5 to ~9.4 ms against 8.33 ms.
- **What would reopen it.** Step 0 of the design: one bounded paced run that measures `f`; B is worth building only if the model gives B+A below 8.8 ms (f >= ~0.3) and main alone (6.3 ms plus syncs) has p95 below 8.3 ms. Build A (NGS worker, ~0.5 ms, small blast radius) first if the 120 Hz goal is revived. Do not reopen for C.

### D72 - Graphics options reuse Vita3K's renderer settings; the window follows the scale
Status: **decided 2026-11-09** (commits 60c027e, abaef82). Facts, numbers and the not-done list: docs/notes/renderer-port.md, "Graphics options (live binary)".
- **Decision.** `--res-scale`, `--fullscreen`, `--screen-filter` and `--aniso` are plumbing over what the ported Vita3K renderer already implements (`res_multiplier`, the screen filters, the sampler's `maxAnisotropy`). No Vita3K tree change and no patch file. The window is sized from the scale (960M x 544M, resizable, clamped to usable bounds) and fullscreen letterboxes to 1.765; touch maps through the picture rectangle. Defaults leave the output byte-identical (framehash b046578b023108b2).
- **Why.** The reference already does the work, so the smallest change is CLI and window code in our own files (GUARDRAILS 71: a defect that is not in Vita3K belongs in our layer, and nothing is added to its renderer). SSAA via the scale is the AA option because real MSAA is a large change (programmable blending is per-sample), and the game's own MSAA is dropped by the reference too. Aniso defaults to 1 to keep the Vita look.
- **What would reopen it.** A need for real Vulkan MSAA honouring the game's request; gamma (a new screen shader and a Vita3K patch); a LOD/mip fix that ANOM-072 shows belongs in the renderer (then the scale and aniso behaviour must be re-checked); or a frame-pacing change that makes vsync-off or frame skip worth the contract risk.

### D73 - No 4x MSAA switch: supersampling via `--res-scale` stands in for it
Status: **decided 2026-11-09** (user question after D72; no code). Background: docs/notes/renderer-port.md, "Graphics options (live binary)".
- **Decision.** The live binary offers no `--msaa` option. The anti-aliasing option is `--res-scale 2` (or more). It takes 4 samples per pixel for everything, which is at least what the Vita's 4X MSAA gave, at about 7% wall time in an unpaced run on this machine (task-30). A `--msaa 4` alias for `--res-scale 2` (when no scale is given, with a log line saying it is supersampling) is a few lines in `main.c`. Add it only if people look for an "MSAA" switch.
- **Why not real Vulkan MSAA** (multisampled attachments with a resolve at the end of a scene; Vita3K layer, read from source):
  - **Blending.** The renderer emulates GXM programmable blending by reading the framebuffer in the fragment shader (shader interlock or input attachments). With multisampled attachments every such read becomes per-sample, so shading runs per sample and costs about as much as SSAA, losing MSAA's advantage.
  - **Scope.** Every pipeline is created with `SampleCountFlagBits::e1`. The surface cache, depth buffers, render-to-texture reads and resolves would all need a multisample-aware path.
  - **Reference.** Vita3K does not do this, so it would be a large patch against the vendored tree that takes the renderer away from the reference we judge against (GUARDRAILS 71).
- **Why not honour only the game's request** (render the six 4X-MSAA targets, tasks 29/30, at 2x and downscale at resolve): Vita3K already doubles MSAA targets without downscale, so part of the path exists. But the 3D scene, the bulk of the frame, is drawn into those targets anyway, so the saving over a global 2x is small. It would add a mixed-resolution surface path for little gain.
- **What would reopen it.**
  - **Cost:** a GPU-bound target (for example the Steam Deck) where 2x everywhere costs much more than the MSAA targets alone.
  - **ANOM-072:** if it proves the game's LOD bias assumes MSAA's sample density, a 1x default that matches hardware would need either per-target scaling or a LOD correction.
  - **Upstream:** Vita3K gaining real MSAA.

## Alternatives considered


- **Emulate instead of recompile** - see D01.
- **Recompile Ghidra's decompiler output, or rewrite by hand** - see D02 and
  (private notes).
- **Agent-driven reverse-engineering tooling (REA)** - see D18. Assessed 2026-10-15: useful for
  reading code (the ctype function `FUN_812dd6ac`, the display callback, Phase 5 engine work), not
  on the critical path.
- **AOT backend inside Vita3K (P4)** - see the P4 entry below.

### P4 - AOT backend inside Vita3K (rejected 2026-10-20)
Status: rejected/archived 2026-10-20: the HLE layer answers every boot-path import and embedding the
translation in Vita3K would forfeit the standalone binary. Full entry in the private notes.

## Assumptions register

How to check each open assumption is in the table after this one.

| ID | Assumption | Status |
|---|---|---|
| A01 | Vita3K's issues are mostly GPU-side, not CPU | open (Phase 0) |
| A02 | 2048 shares substantial code with HD Fury | open |
| A03 | vitaslop's claims about 2048 hold | open |
| A04 | WSL2 Vulkan goes through D3D12 | obsolete (no WSL2) |
| A05 | FAGDec output is consumable | confirmed: SELF segments decrypted offline by `tools/decrypt_self.py`, byte-identical both to Vita3K's decryptor and to the on-console MaiDump `mai_moe/eboot_origin.bin` |
| A06 | Bundled modules can be recompiled | confirmed (imports resolve inside them; they decode completely) |
| A07 | Loader and NID databases resolve imports | confirmed (two Ghidra paths, 96.9 % of imports named) |
| A08 | Executable loads at `0x81000000` | confirmed; it needs no relocation (docs/notes/relocations.md) |
| A09 | Code is mostly Thumb-2 | confirmed |
| A10 | Vita3K runs a re-signed eboot | open |
| A11 | The frame cap is a vblank wait | confirmed: a GXM display-queue callback (docs/notes/frame-pacing.md) |
| A12 | Simulation step is fixed per frame | pacing half: no, follows the display tick; consumer half open |
| A13 | dynarmic's frontend covers the game | confirmed |
| A14 | Discovery finds nearly all executed code | open: converged on the paths run so far only |
| A15 | Fast FP mode is gameplay-identical | open |
| A16 | No reliance on Vita scheduler specifics | open |
| A17 | clang beats MSVC on huge TUs | obsolete (no MSVC) |
| A18 | Vita3K's GXM layer can be extracted | confirmed (D12) |
| A19 | Vita3K is GPL-2.0 (only vs or-later) | open: read LICENSE before distributing |
| A20 | All GXP shaders exist statically | confirmed for the boot subset; full playthrough owed |
| A21 | Audio uses NGS + ATRAC9 | open (SceNgs is imported; data not checked) |
| A22 | Textures are swizzled/tiled, PVRTC | confirmed: PVRTC and UBC decode byte-for-byte (docs/notes/r1-textures.md) |
| A23 | FMVs use `sceAvPlayer` | open: the video imports the guest stops on are SceVideodec/SceMp4/codec-engine; `sceAvPlayer` not checked (docs/notes/import-inventory.md) |
| A24 | The game uses `sceCamera` | open |
| A25 | Native render resolution is 960x544 | supported: display surfaces are 960x544 |
| A26 | Page-protection dirty tracking is viable | open |
| A27 | LLM struct layouts are correct | assume false (D18) |
| A28 | No runtime code generation | supported: no executable-memory imports |
| A29 | No modules beyond `sce_module/` | mostly: `sceSysmoduleLoadModule` is imported |
| A30 | Flags as locals let the compiler drop them | partly false: the computation is a local, but every `SetCpsr*` commits to `c->cpsr` (docs/notes/codegen-quality.md) |
| A31 | Unicorn is an accurate oracle | open; more important without hardware |
| A32 | VFP runs with FPSCR.FZ set | open |

### How to check the open assumptions

| ID | Check | If false |
|---|---|---|
| A01 | Phase 0 on the Release emulator: run a race twice (shader stutter only the first time), change the resolution at a slow spot (GPU-bound if the rate moves), profile with `perf` (time in JIT'd code means CPU-bound) | The CPU-overhead motivation becomes valid again |
| A02 | Diff the `strings` of both decrypted executables: shared source paths, asserts, RTTI names | Drop the PS3 binary as a reference |
| A03 | Run vitaslop (MIT, AOT ARM to WebAssembly, GXP to WGSL) with this dump and read the subsystems needed | Vita3K stays the only reference |
| A10 | Boot an unmodified re-signed eboot in Vita3K before patching | Patch experiments are not possible here (no Vita) |
| A12 | Game-time half: lap timer against wall clock at 60 Hz and uncapped (D15) | Option (a) or (b) instead of (c) |
| A14 | The JIT fallback's log after a full playthrough of every mode (campaign, time trial, zone, battle) is empty | Add the logged addresses as roots |
| A15 | Replay the same input in exact and fast FP mode on several tracks; compare lap times and final positions | Exact mode for the functions that diverge |
| A16 | Log thread priorities and affinities; soak runs unpinned and pinned to one core; divergence in only one points at a scheduling assumption | A priority-respecting scheduler for those threads |
| A19 | Read Vita3K's LICENSE: GPL-2.0-only is incompatible with Apache-2.0 dependencies | Re-evaluate D12 before distributing |
| A20 | Hash every program at `sceGxmShaderPatcherRegisterProgram` over a full playthrough and diff against the census | Keep runtime translation with a persistent cache |
| A21 | Import inventory (`sceNgs*`, `sceAudiodec*`/`sceAtrac*`) and the audio files' headers; LibAtrac9 (MIT) decodes ATRAC9 | Implement the libraries actually imported |
| A23 | Import inventory: `sceAvPlayer` against SceVideodec/SceMp4 | Implement the API actually imported |
| A24 | Import inventory: `sceCamera` | Drop it |
| A26 | In page-protection mode, count distinct pages written per frame in a busy race | Hashing, or page protection for textures and hashing for small dynamic buffers |
| A31 | Without hardware, compare Unicorn with dynarmic's JIT and Vita3K where they disagree, and investigate each case | Mark known Unicorn deviations in the harness |
| A32 | Find `VMSR FPSCR` writes in startup or libc init | Weakens fast FP mode; rely on the A15 replay |

### D74 - Signal grace: a waker keeps the CPU past its slice (a workaround for D71)
Status: **decided 2026-11-21, interim** (user, after ANOM-092; task-93). Mechanism and switch: docs/notes/recompiler-runtime.md.
- **Decision.** When a slice ends and the running thread woke another thread during that slice, it keeps the CPU for one more slice, at most `--signal-grace K` times in a row (default 3; 0 turns it off; `W2048_SIGNAL_GRACE`). Generic, not keyed to thread names.
- **Why.** On the Vita threads run in parallel, so a waker keeps running while the woken thread starts. Our cooperative single-host-thread scheduler let a slice boundary hand the CPU to the woken render thread before main had queued the profile ship, so the game's unlocked deferred-draw queue was flushed empty, then doubled (ANOM-092). With the rule the queue holds 1 at every flush at slices 100000 and 250000. Option B (a shorter slice) only made the window rarer.
- **It is a workaround, not the model.** The real fix is D71 (threads on host threads). The rule changes thread interleaving everywhere; it makes race pacing modestly worse: same-binary A/B, 2 runs per arm alternating (task-94, race start frames 2900-4100, governor powersave/EPP balance_performance): frames presented after 0/2/3+ vblanks 112 vs 67 (spreads 8 and 20), guest dt sd 6080 vs 5625 us, pacing 60.75 vs 62.55 fps (on vs off). Every run, on or off, has one 160-195 ms hitch.
- **Default per mode (2026-11-22, task-102).** The grace is inert across runner groups, so the default is **0 when runner groups are on (the live default) and 3 in cooperative mode** (`--threads off`, deterministic, headless, plain build); `--signal-grace K` / `W2048_SIGNAL_GRACE` overrides either. The rule stays for cooperative mode, so it is not removed.
- **What would reopen it.** D71 being built (remove the rule); a same-binary A/B showing worse race pacing (narrow the trigger, e.g. only a wake in the last part of the slice, or lower K); another race between a waker and a woken thread that the rule does not cover.
