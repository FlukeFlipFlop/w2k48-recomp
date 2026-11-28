# GUARDRAILS

Standing rules for working on this project. Each one was paid for at least once; the incident behind
each numbered rule is kept privately. Add a rule when a lesson applies beyond the problem that taught
it. Keep rules short and direct.

**Rule numbers are not stable.** Rules are merged and renumbered when this file is consolidated, so
cite a rule by its title in prose that may outlive the next consolidation.

## Permissions and data

- The game, its decrypted executable, generated C and all game data stay on the user's own machine.
  They are never posted online, committed or sent to a third-party service. Anything that ships is
  sourced from public material (`vita-headers`, Vita3K) or from this project's own code.
- No SDK text: do not copy SDK headers, documentation or samples into the repo or into an external
  service. Cite vita-headers and Vita3K names only.
- Ask before modifying a user's Vita3K data or any tool installed outside the checkout.
- Changes to the vendored Vita3K tree are carried as patch files in `src/renderer/patches/`
  (applied in the order of `series`). Keep the patch file in step with the tree change.
- A build may read an optional private companion directory, `PRIVATE_DIR` (extra overlays and the
  leak guard). The public tree builds without it.

## Environment safety

- **No unauthorized software or system changes.** Do not run scripts or commands that install
  software, add global dependencies or modify system files.
- **Ask before adding a tool.** If a task would be served materially better by installing a
  specialized tool, CLI or library, stop and ask first: say why it is needed and what it buys.
- **Prefer what is already here.** Default to the tools, scripts and languages present in the
  environment (the build notes in BUILDING.md).
- **Save long output before parsing it.** Redirect a command with long output to a temporary file,
  then grep/awk/sed that file in separate commands, so it can be parsed more than once and a wrong
  filter does not lose the build log. Example:
  `cmake --build ... >/tmp/build.log 2>&1; grep -n 'error' /tmp/build.log`.

## Look for prior art first

Before designing an experiment or an instrument for a question about the game, the console or a
library, spend a bounded search - about 30 minutes - on the places that may already have answered
it. The 60 FPS patch in Vita3K's patch list named the exact control-flow shape of the frame cap
before any of our own tracing did.

- **Where to look:** Vita3K's source, issue tracker, compatibility entry and patch list
  (`vita3k-patches`); vita-headers / vitasdk and their issues; psdevwiki and the HENkaku wiki; taiHEN
  plugins and community patch collections for Vita games; N64Recomp and XenonRecomp for recompiler
  design questions.
- **A find is a lead, not a fact.** Check it against this binary (`APP_VER 01.04`), the vita-headers,
  or a run before building on it. Emulator code is a reference with its own approximations; forum
  posts and generated answers are hypotheses.
- **Record the search in the note**, under "Sources": what was found, where, and how it was checked
  - also when nothing was found, so the search is not repeated.
- **Search with public names only**: NIDs, function and API names, error codes. Never paste
  decrypted game code or SDK text into an external service.
- When the search turns up nothing, the experiment goes ahead.

## Investigation discipline

- **Fix upstream first.** A fault early in the chain shows up as symptoms in every later stage.
  The order is: build and environment; guest timing and scheduling; HLE contracts; CPU semantics;
  the GXM command stream; the renderer; pixels. An open problem in an earlier stage is checked
  before more work on a later one.
- **Every investigation has a stop condition**, written down before the work starts. When it is
  reached, step up a stage instead of adding another instrument at the same stage.
- **When the emulator runs code our build does not, ask the emulator.** A write watch or a block
  trace in Vita3K names the code directly; a static search for constants may find nothing,
  because values such as `2/960` are computed at run time.
- **Check existing tools before building one**: RenderDoc and the Vulkan validation layers for
  the GPU side, Vita3K's debugger for the guest side, and the existing `W2048_TRACE_*` switches.
- **Prefer an invariant in the producer over a one-off probe.** A warning that fires whenever a
  value disagrees with its declaration keeps working after the investigation closes.
- **New tracing goes behind the `W2048_TRACE_*` family** and is listed in the note that owns it.
- **Windowed checks beat full runs.** Sizing `--blocks` and `--trace-from` to a narrow window around
  the frontier (e.g. 350M-370M blocks) turns a 30-minute run into a 15-second check.
- **Runs are deterministic by default.** Use it: compare a fixed-budget run summary before and
  after every change, and treat an unexplained difference as a bug to record, not noise.

## Documentation rules

- One home per fact. A measurement lives in the note that produced it; every other file links to it.
- Unexplained behaviour that a user could notice goes in docs/KNOWN_ISSUES.md, in user terms: symptom,
  workaround, status.
- Name the layer a claim belongs to (spec, vita-headers, Vita3K, our runtime) and whether it was
  verified or assumed.
- ASCII only: `-` rather than an em-dash, `->` rather than an arrow, `us` for microseconds.
- **Do not rename `FUN_<addr>` or `guest_fn_<addr>` symbols in code.** The weak-symbol dispatch table
  and all callgraph and tracing tooling require the exact hex PC address symbol. A function's
  semantic name or role is documented in prose in the note that owns it, not by renaming.
- **Decompiler output and transcriptions of generated code never enter this repo; they belong in
  PRIVATE_DIR.** That covers Ghidra pseudocode (auto-named locals and parameters), generated C, and
  hand-written code that mirrors a generated function line by line. Describe behaviour in words and
  write original code. `tools/hooks/pre-commit` runs the leak guard when PRIVATE_DIR is present.

## Rules learned the hard way

Each rule is the instruction only; the incident behind it is kept privately.

1. **An import mapping is a claim about the ABI** - arguments, return value and out-parameters. The SDK
   header is the authority; Vita3K's implementation is the second reference.
2. **The guest is hard-float.** FP arguments are in `s0..s15`/`d0..d7`, results in `s0`/`d0`. Run
   `tools/hle_abi_audit.py` when adding or changing an HLE import; check the libm family by hand.
3. **A plausible value is not a correct one.** Where the HLE synthesises a size, length or layout,
   compare it with what the program or SDK declares.
4. **Completeness is not correctness.** Any change to `guest.h` or `emit_c.py` runs the opcode fuzzer
   and a fixed-budget run compared against the previous build.
5. **A hang detector firing is a hypothesis, not a hang.** Show the loop cannot exit first.
6. **Ported emulator code may rely on a thread we do not have.** Initialise ported state explicitly
   (`renderer::State::should_display`).
7. **Shader cache entries are keyed by translation inputs, not by program hash.** Build an AOT cache
   from the `(program, inputs)` variants a real run logs; never regenerate it from default hints.
8. **Check the Vita3K binary's mtime before trusting a verification run** - Ninja multi-config can say
   "no work to do" after a source change.
9. **Vita3K is a reference, not ground truth.** Investigate a divergence before matching it.
10. **Capture/replay cannot carry what the guest CPU produces between flushes** (decoded video, ring
    buffers rewritten while the renderer lags); it is a pixel oracle only for content its capture
    carries (D20).
11. **Live digests carry no payload hashes under `W2048_PORT_NOMAP=1`.** Payload questions need capture
    + replay; keep `W2048_PORT_NOMAP=1` out of the offline control.
12. **A cooperative block is lazy: code after it runs before the wake.** `guest_thread_wait_end` and
    friends mark the thread waiting and return; do the state change on the waker's side.
13. **Dynarmic's fastmem and page table bypass the memory callbacks.** Disable both
    (`config.page_table`, `fastmem_pointer`) for a write-watch build.
14. **A differential is only as good as the state it seeds.** Seed and compare architectural state from
    the external specification, never from the runtime's own structures.
15. **Read the instrument's own format before trusting its output.** Print trace data in hex unless a
    character view is the point.
16. **The port's allocator is not the runtime's.** Declare every guest zone the runtime owns through
    `gxm_live_reserve`, or valid accesses fault (`Unhandled access`, SIGTRAP).
17. **Print the caller's own argument (`r0`) next to the global being traced**, so "never written"
    cannot be confused with "watching the wrong object".
18. **Bound a guest string's offset, not its pointer.** Guest strings live at `0x81xxxxxx` and up; unit
    tests of guest-address routines use realistic guest addresses, not offset 0.
19. **Two allocators must never claim one range.** All guest zones are in `memory.h`, their boundaries
    guarded by `_Static_assert`.
20. **A "missing block" at the end of a long healthy run may be a symptom.** Check for upstream state
    or stack corruption before adding a root.
21. **A rate measured on the part of a run that finished is not the run's rate.** Tell slow from stuck
    (queue depth, advancing counters, a stack sample) before sizing timeouts.
22. **Use the debugger before building the fifth instrument.** One `gdb` backtrace or `perf` sample
    answers most hang and hot-spot questions.
23. **Validate a new instrument on the emulator's known-good capture before believing it on ours.**
24. **Compare behaviour, not only pictures, and start upstream.** When pixels disagree, first check both
    runs made the same HLE calls with the same arguments.
25. **A trace hook on one path an import can take sees only that path.** Vita3K resolves `SceLibc`,
    `SceLibm`, `SceFios2` exports at load time, bypassing `call_import`; check every entry path.
26. **A 32-bit AAPCS `va_list` is a plain pointer to the argument array**, not the AAPCS64 struct;
    verify against the guest's disassembly and Vita3K's `vargs::next`.
27. **Read the UI/scene definitions before guessing why a screen never changes**
    (`Bootup_Definition_US.xml` and friends name colours, timers and transitions).
28. **Do not rebuild the reference emulator for a question its logs or `gdb` can answer** (15-30
    minutes, and rule 8's trap).
29. **Bound investigation runs to a narrow window** (`--trace-from <start> --blocks <end>`).
30. **When a state machine stops reacting, measure the guest-visible frame period (`dt`) first**; a
    clamped `dt` (0.0667 s instead of 0.0167 s) breaks time-windowed logic.
31. **A watched address is an object only while that object lives there.** Window watches with
    `W2048_WATCH_FROM`, include the vptr word, print hex.
32. **A synchronous sink must not pay the render thread's idle wait**: never pass a non-zero
    `drain_ms` when submitting from the guest thread.
33. **Measure the guard, not just the optimisation.** In a hot loop test the rare condition first, and
    A/B with the optimisation off.
34. **A build flag chosen for one target is not a policy for the build.** Generated code stays `-O0`
    for compile speed; the runtime is `RUNTIME_CFLAGS := -O2`.
35. **A block's semantics are not all in its instruction list.** Read all frontend metadata
    (`GetCondition`, `ConditionFailedLocation` for Thumb `IT` blocks).
36. **An import that answers `-1` is not a failure the guest handles.** Guests branch on specific SDK
    error codes; check `returned -1` in the run summary whenever a loop stalls or a path corrupts.
37. **Run headless or scripted live runs under `timeout -k <secs>`**, and check `ps`, not exit codes.
38. **A computed continuation is a root; count the sites before building a scanner.** A handful of
    `addw ip, pc; bx ip` sites belong in `data/missing-blocks.txt`.
39. **A gap after a function is not automatically that function's code.** Promote function-shaped gaps
    to `SYN_*`; absorb only pure branch clusters into the preceding function.
40. **A build stamp must be older than the files it guards, and headers are prerequisites** (generated
    units depend on `guest.h` / `guest_blocks.h`).
41. **An expression folder must respect pseudo-ops that re-read parent operands.** `GetNZCVFromOp`
    re-evaluates its parent's inputs; never fold a temp across a `SetRegister` to one of them.
42. **Sweep a fast path's parameters before blaming code size or I-cache** (`W2048_FN_CHAIN`).
43. **Count how often a safety filter fires before paying for it.**
44. **Measure chain length, not only block coverage.** Guard indirect chains with `c->fn_depth`.
45. **A flag write is dead only if a later write in the same block covers all its bits**
    (`SetCpsrNZC` does not kill `SetCpsrNZCV`'s V; the block's last flag write is never dead).
    Recompute use counts after eliding.
46. **Weight dispatcher samples by chain length** (`spin_sample(..., weight)`), and check the detector
    still fires on a self-loop.
47. **Diff a rebuilt reference artifact against the consumer's copy, not its row count**.
48. **Pass known function bounds to Ghidra (`setBody`)** instead of trusting `createFunction`.
49. **Interpose overlays at link time (`OV_HOOK`, a strong `guest_fn_<entry>`), not in `fn_lookup`.**
    Before trusting a diff or a timing, check the overlay is linked (`nm` shows `T`) and executed
    (`calls > 0` under `W2048_TRACE_FN=1 W2048_FN_DISPATCH=1`).
50. **Every block and import stub of an overlay checks `if (ir_chain_full(c))`**, flow uses explicit
    `goto` (no C fall-through), and `W2048_OVERLAY_LIMIT=<hex>` bisects a diverging overlay.
51. **Verify candidate addresses before an overlay wave** against `data/callgraph/functions.csv`,
    the emitter's IR dump and `grep OV_HOOK src/overlays/*.c`. Overlays also exist as plain strong
    `guest_fn_<addr>` definitions (`hotspots_top10.c`, in the private companion repo, PRIVATE_DIR) that `OV_HOOK` misses: check `nm` (`T` vs `W`)
    or grep `guest_fn_` definitions in `src/overlays/`.
52. **A budget above a thread stall measures a spin, not progress.** Check per-thread block counts;
    model a hardware call's real duration (512 frames at 48 kHz is 10.67 ms).
53. **Audit hidden tag arguments and macro contracts in `SceLibm`** (`_FSin(x, tag)`, `_FLog(x, tag)`,
    `_FDtest(&f)`) against the SDK's `math.h` macros and guest call sites (docs/notes/hle-abi.md).
54. **Keep watches and trace formats consistent across paths and consumers**: honour
    `W2048_WATCH_FROM` in the block loop and the HLE helpers, deduplicate read watches by
    `(pc, offset, size)`, and grep the parser scripts before changing a `W2048_TRACE_*` format.
55. **The live link needs a current `librenderer_port.a`.** In the project `make` builds it (`make port`) and
    asks ninja what is stale; the old manual `ninja -C build/renderer` step is gone. Check with `strings` or mtime.
56. **HLE and GXM object tables grow (`realloc`) and log refusals.** Never assume "the engine meant to
    skip this draw" when Vita3K renders it.
57. **Attribute a visual artifact to one draw pass before blaming a shader or texture**
    (`W2048_SKIP_DRAW_PROGRAM`, `W2048_TRACE_DRAW_STATE`); check a dump tool's channel order on a
    known pixel.
58. **Audit 3D GXM contracts against `SceGxm.cpp` field by field**; 2D menus never exercise padded
    `vec3`/`half` uniform strides or the visibility buffer's `0xFF` init (docs/notes/gxm-3d-pipeline.md).
59. **Control for guest time, swapchain index and pad delivery when testing input**
    (`W2048_TRACE_FRAME_TIME`, `W2048_TRACE_PAD`). Inspect images or frame diffs, never colour counts;
    for a race check fios opens, draws per frame (> 500) and the 3D colour surface.
60. **Capture and read both stdout and stderr of live runs**; page-protection faults print to stdout.
61. **Compare patched shader code (USSE instructions), not GXP container hashes**; patcher-filled header
    fields differ between implementations.
62. **Match field ownership and truncation modes in shared structs** (`SceAppUtilSaveData`), and diff
    output files byte for byte against Vita3K's.
63. **Decode coprocessor and instruction immediates from the encoding; never stub one register read
    with another.** Keep `bash tests/opcode-fuzz/build.sh` building whenever `guest.h` changes.
64. **A live-only divergence is a clock/`dt` difference until proven otherwise.** Test with
    `--deterministic`, or offline with `W2048_CLOCK_DIV=200`; `missing-blocks.txt` records only
    addresses inside executable segments.
65. **Count import calls (`W2048_TRACE_IMPORT_CENSUS`) before implementing or porting a fix**; a
    zero-call import cannot explain a symptom.
66. **When a field looks ignored or NULL, change the data or trace all its writers and readers**
    (hardlinked asset tree with `cp -al`; `--watch` + `c53Refs.java` + `W2048_TRACE_BLOCK`).
67. **`SceGxmTexture` descriptors are 16-byte values copied at set time, never pointers read at draw
    time.** Copy by value in the setter (`SceGxm.cpp:3184, 3233, 3970`), bind only units up to the
    program's declared texture count, and use `gxm::get_width`/`get_height`.
68. **Sweep candidate buffer strides by vertex bounding-box sanity before reading the shader**
    (`W2048_TRACE_VERTEX_DUMP`).
69. **Validate `src/renderer/patches/*.patch` as a chain, not one at a time.** The patches stack (later ones touch the same
    lines), so `git -C Vita3K apply --check --cached <patch>` on one patch proves nothing. Apply the whole set in the
    order in docs/notes/renderer-port.md to pristine HEAD in a scratch clone and compare every changed file's sha256 with
    the live tree.
70. **Snapshot inline any buffer the guest rewrites several times per frame**; uniform blocks travel
    inline in the capture record (`gxm_capture_uniform_block`).
71. **If a rendering defect does not happen in Vita3K, the bug is not in Vita3K's unpatched renderer.**
    It is in (1) our HLE (`gxm.c` against `SceGxm.cpp`), (2) a host-integration boundary (page-fault
    dirty tracking, memory mapping) or (3) a local patch (`git -C Vita3K diff`). Never add heuristics to
    Vita3K's renderer for a symptom Vita3K does not have.
72. **Verify that a test reaches the state under test, and write unit tests from the external
    contract.** Check the run log's final frame and phase against the script's timeline before claiming
    a transition passed.
73. **A recorded route belongs to the sink's pacing, and an old binary is not the previous source
    state.** Re-record a route by probing and write the pacing into it; for a before/after comparison,
    build both states from source.
74. **An HLE copy into guest memory must be a user-space store** (stage in host memory, then `memcpy`),
    never a syscall that writes guest memory (`read`, `recv`, `ioctl`, `mmap` fills), or the renderer's
    write trap never fires; report `ferror`. A bookkeeping table written by one call is undone by its
    inverse (`gxm_unmap_memory`).
75. **A call-site address is a property of the build; a value and its ordinal are behaviour.** Check
    which image runs (the emulator's installed app is APP_VER 01.00, ours 01.04) before believing an
    address, and compare what the code produces in call order. An address learned from a Vita3K trace or watch
    is a 01.00 address: never hard-code it into the runtime without finding the 01.04 one.
76. **A dispatch slice that ends re-arms even when the same thread keeps the CPU.** Gate a wave of
    overlays with `--slice 0` while bisecting.
77. **A growable table with parallel arrays has one capacity, advanced only when every array has
    grown.** Grow the whole family in one function, and add a new array to that function.
    (`gdb -batch -ex run -ex bt` works here.)
78. **A library can export a name twice.** When implementing a name for one library, grep the import
    table for every other library that exports it; a stub under the other library (a `hle_zero`
    unlock) leaves the first half of a pair without its second. Lock reports name the holder and where
    it was taken (`--trace-threads`, `W2048_TRACE_SYNC=1`).
79. **A wait's object is half a report; the holder's last blocks are the other half.** When a report
    names an object, print its owner and the owner's `GuestThread::history`.
80. **GXM `mipCount 0` wraps to `0xF` (no mips), as in the reference** (`min(15, mipCount - 1)`,
    unsigned); never special-case it to 0, and fix such contracts in `gxm.c`, not in the renderer
    (docs/notes/video.md).
81. **Cache eviction must skip textures and samplers bound in the active draw state**
    (`get_lru_matching`).
82. **A paced frame-time tail may be the host's CPU frequency, not the program.** Record the governor
    and EPP with every paced benchmark, and sample `scaling_cur_freq` before attributing a spike to
    guest work (docs/notes/frame-pacing.md, "Host CPU frequency and the paced tail").
83. **An empty HLE stub for a release/delete/destroy import is a leak, and its argument count is part of the
    ABI.** Census create-vs-release net occupancy per load (`W2048_TRACE_LOADCENSUS`) when something breaks after
    N repetitions; a bump allocator nobody frees into is a time bomb. A fault that appears after a fixed number of
    repetitions of a scene is a count, not a time: separate the two with a fast cycle recipe
    (`recipe_attract_cycle`) and a clock offset (`W2048_CLOCK_OFFSET_US`).
84. **`data/callgraph/functions.csv` is a build input.** It is a prerequisite of the function-batch stamp, so any
    edit re-emits and recompiles all 38k functions (~17 min). Batch such edits, make them when a full rebuild is due anyway,
    and say so in the change description. Free-text notes about functions do not belong in it (see the content rule above).
85. **A framehash baseline is a property of the binary AND the asset tree.** Record the asset state (e.g. DLC
    merged) with the baseline, and rebuild it after any change to `build/game/data`.
86. **A package installed on the host can change every run, and a reference default can switch it on.** After installing
    anything (a Vulkan layer, a driver, a library), re-measure a paced run before comparing timings, and check that each
    optional feature the reference enables by default is gated in our port (Vita3K's `validation-layer = true` turned the newly
    installed Khronos layer on in every live run: submit 4x, race audio choppy).
87. **A bulk `sed -i` over tracked files rewrites every mtime, even where nothing changed, and make then rebuilds
    everything.** Edit with a script that writes only changed files, or restore mtimes afterwards (`git log` commit
    time) before the next `make -n`; check the dry run is a relink, not a 17-minute rebuild (2026-11-13 carve).
88. **Page protection sees only whole pages.** A cache that write-protects the pages inside an object misses every store to
    the partial head and tail page; check the object's alignment before trusting a "never dirty" entry, and hash the edge
    bytes (`vita3k-texture-edge-pages.patch`).
89. **Decode an SDK enum by its named values, never by a narrowing cast or `!= 0`.** GXM enums are register bit
    fields (`SCE_GXM_VISIBILITY_TEST_ENABLED` is 0x4000, `OP_INCREMENT` is 0): a `(u8)mode` disabled every query and
    an `op != 0` inverted the op. Look the values up in vita-headers when mapping a setter.
90. **A synchronous guest call must answer the callee's imports the way the dispatcher does.** A block table's
    entry for an import stub is the image's own `mov r0,-1; bx lr`, so a loop that only looks blocks up hands every
    callee import `-1`. `guest_call_sync_impl` is the one implementation (2- and 3-argument entries); census with
    `W2048_TRACE_SYNC_CALL=1`.
91. **An overlay wrapper cannot read a function's result after calling `guest_fn_gen_X`.** The mechanical function returns
    the next entry location at the first import or chain limit, not when the guest function has returned, so state read
    after the call is the state at that cut (an overlay read `*p == 0` after a successful allocator and a half-done
    handler). Trace at entry, or wrap the callee's own entry points.
92. **An unmapped import's -1 can be a wrong *match*, not an error.** `strtol` answering -1 was a valid, non-zero id that
    matched no request, so a reply was parsed and silently dropped and the failure showed 10 s later as a timeout. When a
    reply is received but nothing reacts, list the libc/parse imports on the handler's path (`imports with no
    implementation`) before reading protocol bytes.
93. **An isolated root must not reach the user's data through a link.** A scratch `W2048_ROOT` whose `build/game/` or
    `cache/` is a symlink (or hardlink tree) to the real one turns a negative test that edits "its" copy into an edit of
    the user's files. Copy the file under test (`cp --remove-destination`, after `[ ! -L ]`), or mount the real tree
    read-only (`bwrap --ro-bind`); remove scratch links when the task ends.
