# DOCUMENTATION - what this is, how it works, and why

A plain-language explanation of the project for someone who has not been in the room. It
describes the design, which changes slowly; it quotes no live results. Where things stand is in
`KNOWN_ISSUES.md` and the maintainers' plan (not in this repo), why each choice was made in
[DECISIONS.md](DECISIONS.md), and the evidence in [docs/notes/](notes/).

---

## 1. What we are building

**WipEout 2048** is a PS Vita game. Its code is ARM machine code for that console. We turn it into
a normal Linux program, not by pretending to be a Vita (what an emulator does) but by
**translating the game's machine code into C once, in advance, and compiling that C with gcc**.

The console's *services* - graphics, file system, threads, input - cannot be translated, because
on the console they are the operating system and hardware. We write replacements and point the
game's calls at them.

The result is C that can be read, patched and profiled. That is what makes the project's goals -
higher frame rate, higher resolution, fixing specific glitches - tractable (DECISIONS.md D01).

The game itself: it shipped at 30 fps by design (the frame-rate work is DECISIONS.md D15). Its
controls include buttons, tilt steering and rear-touch acceleration, so input means `SceCtrl`,
`SceTouch` (front and rear) and `SceMotion`. Online, ad-hoc and PS3 cross-play are out of scope;
those imports only need to fail cleanly. The Vita has a quad-core ARM Cortex-A9 and a PowerVR
SGX543MP4+ GPU, little-endian with a 32-bit address space.

Two words used throughout:

- **HLE** (high-level emulation): our implementation of a console service. When the game calls
  `sceKernelCreateThread`, we intercept the call and run our own C function
  ([src/runtime/hle.c](../src/runtime/hle.c)).
- **Block**: a straight run of ARM instructions with one entry and one exit. Each block becomes one
  C function, so control flow is a table lookup: "the game is at address X, run the function for X".

### Why not decompile it and rewrite the code by hand?

A decompiler (Ghidra, IDA) produces a **reading aid**: plausible C that explains what a function
does. It loses information on purpose, guesses types and signatures, and is often wrong in ways
that look right. Rewriting about 11,600 functions from it would be a reimplementation with no
mechanical check against the console. Translating instructions keeps the meaning exact by
construction, so an error ("this opcode's semantics are off by one") is caught by a test rather
than by review (DECISIONS.md D02). The cost of making our own generated C readable is worked out in
the maintainers' private notes.

The division of labour: **dynarmic for semantics** (the decoder Vita3K itself uses), **Ghidra for
reading** (the census, cross-references, naming the code we write HLE for), and **the run for
coverage** (which addresses the game actually executes).

---

## 2. How it works

```
  eboot.bin (encrypted SELF)
      |  tools/decrypt_self.py        byte-identical to Vita3K's own decryptor
      v
  build/game/eboot.elf          the game's ARM code as a plain ELF
      |  Ghidra census + imports named from three NID databases
      v
  data/census.csv       which bytes are code, and what each function is called
      |  tools/frontend-coverage        dynarmic decodes; we walk the control flow
      v
  build/ir-eboot.txt                     about 250k blocks as dynarmic IR
      |  src/recompiler/emit_c.py        one C function per block
      v
  build/generated/*.c              about 250 MB of C in 32 files, built in parallel
      |  make -j4                        gcc + src/runtime/*
      v
  build/w2048-recomp               loads the image, runs the game, answers its imports
```

With `make LIVE=1` the runtime also links the ported Vita3K renderer and draws through Vulkan.
Commands are listed in [BUILDING.md](../BUILDING.md).

### The five hard parts

| Problem | Why it is hard | What we do |
|---|---|---|
| **Finding the code** | Functions call each other through pointers, and Ghidra misses some; a block missing from the table stops the run. | Walk the control flow, read the module's own function-pointer table, and let the run report any address it wanted; `make round` lifts those too (D07). |
| **Turning ARM into C** | Flags, Thumb/ARM modes, VFP and NEON; a subtle mistake gives a program that mostly works. | dynarmic decodes ARM into an explicit IR, and a harness proves it decodes every reachable instruction (A13). We translate the IR to C; every opcode the game uses has a rule, and a missing one becomes a named trap. |
| **The console's services** | About 600 imported functions that exist only on a Vita, plus *variable* imports the loader must fill in. | HLE, in the order the game asks, with the SDK headers as the authority for each signature (GUARDRAILS.md rule 1). |
| **The graphics API (GXM)** | A PowerVR GPU with its own shader machine; about 10,700 unique shader programs. | Port Vita3K's GXM module and renderer, and translate the shaders to SPIR-V (D12, D13). |
| **Knowing it is right** | No Vita to compare against; "correct" means guest-visible behaviour. | The layers in the next section. |

### There is no x86 step, and "correct" is not "identical machine code"

The pipeline makes exactly two transformations, and dynarmic sits on the first only:

```
ARM / Thumb machine code
   |  dynarmic's ARM frontend: decode, and describe what each instruction does
   v
dynarmic IR    a small explicit language ("add these two 32-bit values and set these flags")
   |  src/recompiler/emit_c.py: one C function per block
   v
C source
   |  gcc
   v
native x86-64 program
```

dynarmic also has an x86-64 JIT backend - it is what makes Vita3K run this game - but the
translation does not use it; only the test harnesses do. Our emitter plays the role of a backend
that emits C. Nothing is translated to x86 assembly by us, and nothing is translated back to ARM.

A block becomes a C function that performs the semantics on the guest's registers, flags and
memory and returns the next location. A real one, three ARM instructions long:

```c
u64 guest_block_00000001812e918a(GuestCtx* c) {
    c->r[0] = 0x0u;                                  /* movs r0, #0 */
    u32 v1 = nz_of32(0x0u);
    c->cpsr = (c->cpsr & ~0xC0000000u) | (v1 & 0xC0000000u);   /* ... and its N and Z flags */
    u32 v3 = c->r[5];
    u32 v4 = ir_sub32(v3, 0x0u, 0x1u);               /* cmp r5, #0 */
    u32 v5 = nzcv_sub32(v3, 0x0u, 0x1u);
    c->cpsr = (c->cpsr & ~0xF0000000u) | (v5 & 0xF0000000u);
    return ir_cond_ne(c->cpsr) ? 0x00000001812e9192ull : 0x00000001812e9190ull;  /* bne */
}
```

Everything that can be got wrong is written once in [guest.h](../src/runtime/guest.h):
`ir_sub32(a, b, carry)` is `a - b - (1 - carry)`, the ARM rule where the third argument is the
incoming carry flag. There is no instruction selection, register allocation or encoding to get
wrong; gcc does those. We are responsible for *meaning*.

**What "matching" means.** The specification is guest-visible state: after a block, the guest's
registers, flags, memory and next location must be what the console's CPU would produce. Compiling
our C back to ARM and diffing it would test gcc, could never be byte-equal, and would only ever
conclude "behaviourally the same" - which is measured more directly against an independent CPU
model.

**How it is established, in layers:**

| What could be wrong | What catches it |
|---|---|
| An opcode with no implementation | The emitter emits a named trap and reports it; the report must be empty. |
| A wrong decode (data taken for code) | The A13 harness: an independent walk of every reachable instruction. |
| A block the walk never found | The run names the address; `make round` lifts it. Later the JIT fallback (D08). |
| A wrong meaning for an opcode | The per-opcode fuzzer and the block-level differential against dynarmic's JIT; later Unicorn for decoder independence (D05). |
| A block's *entry condition* (dynarmic keeps it outside the instruction list) | The `cond` line in the IR dump and the guard the emitter writes from it (D34); the emit report counts them per condition. |
| A wrong signature or contract in an HLE service | The SDK headers, `tools/hle_abi_audit.py`, `_Static_assert`s on the layouts handed to the guest, and the import report of each run. |
| The runtime's own algorithms (heap, mspace, files, clock, input, libc conversions) | `make test`, and `heap_verify` in every run summary. |

Which of these are done is tracked in PLAN.md.

### Execution shapes, live rendering and interactive runtime

The project compiles two binaries with distinct execution roles:

1. **Deterministic / Headless (`build/w2048-recomp`)**:
   - Executes with a deterministic virtual clock (instruction and vblank based).
   - Used for differential test harnesses, opcode fuzzing, and golden log comparisons (`diff -u`).
   - Runs with block budgets and headless render diagnostics.

2. **Interactive Live Binary (`build/w2048-recomp-live`)**:
   - Links the ported Vita3K GXM renderer and Vulkan backend (`make LIVE=1`).
   - Defaults out of the box to live rendering, windowed display, host 60 Hz display pacing, function-level batch dispatch (`W2048_FN_DISPATCH=1`), and unlimited block budget with zero environment flags required (DECISIONS D47).
   - Provides CLI flags (`--headless`, `--deterministic`, `--block-dispatch`, `--blocks <N>`) for debugging and bisecting.

### Runtime subsystem architecture

- **Graphics (GXM to Vulkan)**: Ported from Vita3K's GXM runtime. Emulates vertex streams, attribute formats, depth/stencil surfaces, uniform buffer padding (DECISIONS D12, D45), and translates GXP shaders into Vulkan SPIR-V pipelines cached persistently on disk (DECISIONS D13). Supports unnormalized texture coordinates (`normalize_mode == 0`) with Vulkan-compliant clamp samplers and nearest filtering (DECISIONS D55). Enforces texture dimension plausibility (`texture_plausible`, max 4096 px) to reject runaway swizzle loops caused by matrix floats bound as textures (DECISIONS D57). Shader-patcher program ids come from a table that grows rather than a fixed size, because the guest keeps the id for the life of the process (203 by the frontend's ship screen) and stores a refusal in its own material record (DECISIONS D59, ANOM-046). A draw with no vertex or fragment program is refused with `SCE_GXM_ERROR_NULL_PROGRAM` and counted as `gxm draws : N refused (no program)`; a NULL program set clears the context's program (the SDK reading, where Vita3K keeps the previous one).
- **Diagnostics & FIOS Tracking**: The runtime classifies stop conditions into unlifted blocks, NULL branches, and returns through corrupted stack frames to data addresses, barring non-code targets from polluting `missing-blocks.txt`. FIOS logs guest paths formatted with NULL pointers (`(null)/...`) at creation time (DECISIONS D54).
- **Instruction Semantics & Floating-Point**: Dynarmic's IR is emitted as C with faithful operand preservation, including float-to-integer rounding modes (mode 3 truncation for C integer casts) and full double precision in `guest.h`, ensuring exact mathematical operations for pseudo-random number generation and physics calculations (DECISIONS D58).
- **Audio**: `src/runtime/ngs.c` is the game's sound engine - a host implementation of `SceNgs` (system, racks, voices, patches, player/envelope/filter/reverb modules, ATRAC9 decode through the vendored `libatrac9`) whose master buss `sceNgsVoiceGetStateData` is the PCM the game's audio thread writes out (DECISIONS D66). `src/runtime/hle.c` answers `SceAudio` with the SDK's ports, Q15 volume and drain time (DECISIONS D68), and `src/runtime/audio_device.c` plays it through a backend seam - `alsa`, `pulse`, `sdl`, `wasapi`, `coreaudio` or `null` - with one queue, one pump thread and an 80 ms latency budget that drops what arrives too late (DECISIONS D67).
- **Video**: the game's own player (recompiled guest code at `0x81347000`) drives four system libraries, all implemented on the FFmpeg build the renderer port vendors: `SceMp4` (demux on libavformat, its structures read off the guest's call sites because no public header exists), `SceVideodec`/`SceAvcdec` (H.264 on libavcodec, into the guest's YUV420 picture), `SceAudiodec` (AAC, a parser for the length-less access units and a synthesised AudioSpecificConfig) and `SceCodecEngine` (the unmap-memory blocks both decoders allocate through). `W2048_SKIP_VIDEO=1` answers `sceMp4OpenFile` with failure (the `--skip-video` flag is disabled, ANOM-079) (DECISIONS D69, docs/notes/video.md).
- **Input & Touchscreen**:
  - Host keyboard (`Space` = Cross, `Escape` = Circle, `X` = Square, `Y` = Triangle, `Return` = Start, `Tab` = Select) and connected gamepads map directly to `SceCtrl` buttons.
  - Host mouse clicks and drags map to PS Vita front touchscreen (`SceTouch`, port 0, touch 0) scaled to native Vita coordinates `0..1919` x `0..1087` (DECISIONS D48).
  - Gesture recognizers (`SceSystemGesture`): State machine in `src/runtime/hle.c` translates mouse press-and-release into tap events, enabling frontend button activation and screen transitions (DECISIONS D52).
  - Live input transition recorder (`W2048_LIVE_INPUT_TRACE=1`) logs real user keyboard/mouse events into deterministic, replayable `W2048_LIVE_INPUT_PUSHKEYS` and `PUSHCLICK` specs for reproducible automated testing (DECISIONS D57).
  - Window close events (`SDL_EVENT_QUIT`) trigger clean process exit on every frame.
- **Thread Management & TLS**: Each guest thread receives dedicated 64 KB thread-local storage (`c->tls`) at `0xA3000000`. Coprocessor instruction `MRC p15, 0, rX, c13, c0, 3` (`TPIDRURO`) returns the thread pointer, supporting multi-threaded compiler TLS and schema loaders (DECISIONS D51).
- **Save Data Management**: `src/runtime/hle.c` implements `SceAppUtilSaveData*` (the `sceIo*` file layer is in `fios.c`) against against `<assets>/../savedata` or an external directory via `--savedata <path>`. Structures (`SceAppUtilSaveDataSlotParam` 0x34C, `SceAppUtilSaveDataFile` 0x40), quota (8,192 KiB), and file layouts are binary-compatible with Vita3K's `ux0:user/00/savedata/PCSA00015/` (DECISIONS D50).
- **Attract Mode Testbed**: After 60 seconds of idle on `TitleScreen`, the engine launches an autopilot 3D demo race (`Demo_Definition.xml`). The `--attract-timeout <sec>` CLI flag and `W2048_ATTRACT_TIMEOUT` env var allow triggering this in-game 3D transition within seconds (e.g. 5s) for instant 3D rendering and profiling without manual menu navigation (DECISIONS D49).
- **Guest RNG**: `srand`/`rand` implement the console's own `SceLibc` generator (Knuth's 64-bit MMIX LCG, decompiled from `libc.elf`), not the host C library, and the attract race's track/ship are picked from it. `--rand-seed <n>` / `W2048_RAND_SEED` is opt-in (no default; refused with `--online`) and pins only the boot clock seeding `srand` to a fixed seed, so the picks repeat run to run (the game's own `srand(x)` calls keep x); `W2048_TRACE_RAND=1` logs each call with its caller (DECISIONS D63, docs/notes/deterministic-mode.md).

---

## 3. Why this approach

Emulation works - the game runs in Vita3K on this machine. The project exists because it wants a
program that can be **changed**: patched for frame rate and resolution, instrumented, profiled, and
fixed where the emulator approximates. A recompiled game is ordinary C, so each of those is an edit
to a known function rather than a patch to a JIT's output.

Stutter is not a reason to recompile: it comes from shader and pipeline compilation in the
renderer, which an emulator can precompile as well. It is removed here by a persistent pipeline
cache (D13).

Three risks could have ended the project early, and each was answered by measurement:

| Risk | How it was checked | Evidence |
|---|---|---|
| The instructions cannot be decoded reliably | A harness that walks every reachable instruction | docs/notes/recompiler-frontend.md |
| The image is encrypted, relocated or not what it seems | Offline decryption compared byte-for-byte with Vita3K's; relocation tables recomputed | docs/notes/self-decryption.md, docs/notes/relocations.md |
| The console API is a swamp | Import inventory from three NID databases plus the official SDK headers | docs/notes/import-inventory.md |

What is given up:

- **It is a lot of work.** The console API is large and the graphics layer is a project of its own.
- **No real hardware.** The oracles are dynarmic's JIT, Unicorn and Vita3K: references, not ground
  truth. Floating point in particular may differ at the edges until validated (D09).
- **Nothing that ships contains game code** (D16). Users supply their own dump.

---

## 4. When are we finished?

The milestones M0-M5 and their status are in PLAN.md. Each is an observable result with a test,
not a feeling:

- **M1** is a run summary: blocks, instructions, imports answered, missing blocks, stop reason.
- **M2** is a draw-call log and a presented frame.
- **M3** is a screenshot of the menu compared with the same screen in Vita3K, plus a clean
  5-minute run summary.
- **M4** is side-by-side race frames and the differential tests passing.
- **M5** is a playthrough log with no stops, frame-time statistics, and a build from a clean
  checkout.

Finished means a full playthrough with zero unimplemented imports, zero missing blocks and zero
traps; the differential tests passing for everything implemented here; no runtime shader
compilation; and no game code in the deliverable.

---

## 5. Splitting the work

The useful split is **disjoint artifact against shared state**, not small task against large.

**Parallel** (separate files, a clear done-test, nothing shared):
- HLE for one library at a time, once the run reaches it. Done when the run summary shows 0 calls
  to the `-1` stub for that library.
- Renderer verification against the emulator's reference images (`W2048_REF_PPM`).
- Tools over data: the Unicorn harness, census improvements, filesystem breadth.

**Serial** (one owner):
- The walker, the emitter and the semantics in `guest.h`. A change regenerates the whole
  translation (about 3 minutes and 2 GB at `-j4`), and two editors invalidate each other's builds.
- The convergence loop (`make round`) and its artifacts in `<scratch>/`.
- Interface decisions: the HLE registration scheme, the thread ABI, the renderer seam.

**Mechanics:**
- The sources are in git, so each worker gets a worktree. A worktree cannot yet choose its own
  build directory (PLAN item 1), so workers that need a rebuild of the translation run one at a
  time; large inputs are shared read-only.
- Give every worker a verification command, not just a task.
- Keep deep debugging with one owner who holds the whole stack - decoder, lifter, runtime,
  renderer seam - in one head.

---

## 6. External references

- **Vita3K** (<https://github.com/Vita3K/Vita3K>): the behavioural reference for GXM, the shader
  recompiler, NGS and kernel semantics, and the source of the renderer port. GPL (A19).
- **dynarmic**: ARM/Thumb/VFP/NEON decoding and semantics (D04).
- **vitaslop** (<https://github.com/cretz/vitaslop>): an MIT, AI-written Vita emulator that translates
  ARM ahead of time to WebAssembly, with GXP-to-WGSL shaders, GXM on WebGPU, ATRAC9 and NGS. It
  lists WipEout 2048 as playable but buggy. A map of the problem, not a foundation (A03).
- **N64Recomp and XenonRecomp**: production static recompilers; how they handle function tables,
  jump-table configuration, mid-function hooks for patching, and splitting generated code.
- **vitasdk / vita-headers** (<https://vitasdk.org/>): public `sce*` signatures and NID databases.
- **Unicorn**: the planned decoder-independent oracle (D05). **LibAtrac9** (MIT): ATRAC9 decoding.
- **psdevwiki (Vita) and the HENkaku wiki**: hardware, executable format and module documentation.
- **wipeout-rewrite** (<https://github.com/phoboslab/wipeout-rewrite>): a reimplementation of the
  1995 original from a leaked partial PC source; not a decompilation, and unrelated to 2048's engine.
