# The recompiler runtime: IR to C, and what it takes to run it

Phase 3's second half. [docs/notes/recompiler-frontend.md](recompiler-frontend.md) proved dynarmic
decodes everything this game executes; this is what turns that IR into C that runs.

## The pipeline

```
build/game/eboot.elf ─┐
data/census.csv ─┤
                              ├─ frontend-coverage --ir-dump build/ir-eboot.txt   (dynarmic)
build/ir-eboot.txt ─────────────┴─ emit_c.py --out build/generated           (the lifter)
build/generated/guest_blocks_part*.c ─┬─ gcc ─ build/w2048-recomp      (the program)
src/runtime/*.{c,h} ────────────────────┘
```

The [Makefile](../../Makefile) is all four steps as one
incremental graph: `make -j4` builds the translation, `make run` runs it, and
`make round ROUNDS=n` feeds each run's missing blocks back into the next walk. It exists
because the lifted C is ~100 MB: the emitter splits it into translation units
(`--chunks`, 16 by default) so that `-j` can compile them on several cores, and so that a
round recompiles only the parts whose blocks changed.

## What the IR gives the lifter, and how each part is handled

Every block becomes one C function, `u64 guest_block_<location>(GuestCtx* c)`, whose return
value is the location of the next block (`0` means "dispatch from the PC register").

| IR concept | How it becomes C |
|---|---|
| values | one C local per IR value whose type comes from the IR (`U32` → `u32`, `U128` → `u128`, `NZCVFlags` → `u32` with the flag bits in their CPSR positions) |
| registers | `GetRegister r4` → `c->r[4]`; the register file is a field of the context struct (D02) |
| memory | `ReadMemory32(loc, vaddr, acc)` → `ir_read32_impl(c, vaddr)`; guest addresses are offsets into one flat 4 GB region (D06), never host pointers |
| a write to PC | `SetRegister r15`/`BXWritePC`/`BranchWritePC` → `c->r[15]`, from which the dispatcher computes the next location. This is why the block's return value is 0 for a return or an indirect branch |
| terminals | `link`/`linkfast` → `return <location>;` · `if <cond>` → `return ir_cond_<cond>(c->cpsr) ? A : B;` · `rsb`/`fast`/`ret` → `return 0;` (dispatch from the PC) · `checkbit` → `if (c->check_bit) A else B` |
| a block's location | PC plus the CPSR bits that change what the code means (Thumb, IT state). A target inside an IT block is a *different* block from the same PC outside one, so the IT state is carried through the emitter |
| nothing at all | `PushRSB` (return-stack buffer: a JIT optimization, never semantics) and `UpdateUpperLocationDescriptor` (JIT bookkeeping) are dropped |

### A block's entry condition is not in the instruction list

dynarmic translates a block whose *first* instruction is conditional into a block of
unconditional instructions plus three pieces of metadata:
`IR::Block::GetCondition()`, `SetConditionFailedLocation()` and `ConditionFailedCycleCount()`.
Its own backends test the condition before running anything and jump to the failed location when it
does not hold (`A32EmitX64::EmitCondPrelude`; `frontend/A32/translate/conditional_state.cpp` decides
when a block gets one). Nothing in the instruction list says "this is guarded".

Our dump did not record the metadata and the emitter did not emit it, so **1,306 of 282,476 blocks
executed their conditional instructions unconditionally** - every `it` block, in both instruction
sets (`+it` in the location hash is the tell, and in this image *all* conditional blocks are IT
blocks: no ARM-mode block carries one). That is silent corruption, not an error: `it lt / vmovlt.f32
s16, s2` becomes an unconditional "s16 = 0", and the frontend's frame delta came out as the constant
1/15 because the *second* guarded move (`it gt / vmovgt`) overwrote it every time (ANOM-022).

How it is handled now, in three places that have to agree:

- the walker writes `cond <name> <fail-location> failcycles=<n>` before the block's `term` line, and
  pushes `ConditionFailedLocation()` as a successor - the block it jumps to sits *inside* an IT
  block where no terminal points, so without that edge it is never lifted (+1,062 blocks);
- the emitter's `condition_guard()` puts `if (!ir_cond_<name>(c->cpsr)) { c->instructions_run +=
  <failcycles>; return <fail-hash>; }` before the block's own instruction count, because a skipped
  instruction does not execute;
- `location_hash()` builds the same hash dynarmic uses (`pc | thumb<<32 | it<<40`) for the failed
  location, so the guard's target is the block the walk lifted.

The emit report prints a count per condition, which is how "did this change anything" is answered
without a run.

### A rotate by zero is not a rotate by one

`UXTB`, `UXTH` and friends have no opcode of their own in dynarmic's IR: the frontend builds them
out of **`RotateRight32` with a shift amount of zero** plus a mask. That makes the shift-0 case of
`RotateRight32` mean *no rotation* — and our helper had it meaning **RRX** (rotate right extended:
`(value >> 1) | (carry << 31)`), because RRX is also a rotate-right of zero and this is the obvious
place to fold it in.

It is not the place. dynarmic gives RRX its own opcode, `RotateRightExtended`
(`Vita3K/external/dynarmic/.../ir_emitter.cpp`), so the two are distinguishable and must not share a
helper. With them folded together, **every byte and halfword extraction in the game came out
halved** — `(v >> 1) | (carry << 31)`, then masked to 8 or 16 bits — and the carry out of a plain
rotate was read from the wrong end of the value. A `ror` with a computed shift of zero had the same
problem.

The consequences were exactly as subtle as they sound: not a crash, not a wrong address, but wrong
*numbers* — parsed header fields, decoded pixel values, division results — in a program that
otherwise runs. It was found by following a hang to its cause:

1. the loading thread spun forever inside one 7-byte loop;
2. `--spin-limit` (see the tools table) named the address and the registers: an unsigned division
   in `FUN_813ad038` with a divisor of 1000 and a numerator of ~1.1 million, its shift count `lr`
   running off the bottom of its register instead of the loop terminating;
3. `W2048_TRACE_BLOCK=813ad07c,813ad0a0` showed the registers *entering* the block that computes
   the shift count, so the arithmetic could be reproduced by hand;
4. reproducing it in a four-line program that included `guest.h` showed `clz(1000) = 22` but the
   *extracted* value coming out as 11 — a rotate by one — and that named the helper.

Two lessons, both worth carrying:

* **A helper that serves two IR operations is a bug waiting for the right input.** The fix splits
  them (`ir_rrx32`/`ir_rrx32_carry` for `RotateRightExtended`, plain rotate in `ir_ror32`), and the
  emitter now maps both opcodes explicitly so neither can silently absorb the other again;
* **this is the class of bug D05 exists for.** Nothing in the run pointed at `uxtb`; the code was
  "translated" and the report was empty, and the symptom (a hang) was three steps away from the
  cause. A block-by-block differential against Unicorn — the same block, the same registers, the
  same flags — finds it in one run, and it is the only layer that can.

### The subtle part: flag queries are pseudo-operations

`GetNZCVFromOp`, `GetNZFromOp`, `GetCarryFromOp` are not operations. In dynarmic the JIT
backends have the *parent* instruction produce the flags as a side effect of its own
emitter, and the pseudo-operation reads that. A C emitter has no such side channel, so it
**recomputes** the flag from the parent's arguments: `SetCpsrNZCV(GetNZCVFromOp(Add32(a, b,
c)))` becomes `c->cpsr = ... nzcv_add32(a, b, c)`. That keeps the generated code pure and
lets the compiler fold it.

Only the pairs the game actually contains need a rule, and `emit_c.py` reports which ones it
used. For the eboot that is:

| Query | Asked of | Count |
|---|---|---|
| `GetNZCVFromOp` | `Add32`, `Sub32`, `Add64`, `Sub64` | 62,223 |
| `GetCarryFromOp` | `LogicalShiftLeft32`, `LogicalShiftRight32`, `ArithmeticShiftRight32`, `RotateRight32`, `MostSignificantWord` | 11,421 |
| `GetNZFromOp` | a value (dynarmic's generic "N/Z of the value, C and V clear") | 22,808 |

A query whose parent has no rule emits a *runtime trap* rather than silently computing the
wrong flags, and the emitter counts it in its report.

## Discovery: what else has to be lifted

The walk lifts what control flow reaches, and 54,236 blocks is what the census entries plus
their branch targets account for. That is not enough to run, for two reasons.

**Returns.** A call's terminal goes to the *callee*, so the caller's continuation is on no
successor edge at all. Lifting a function is therefore not enough to run it: the dispatcher
looks blocks up by exact location, so a return into the middle of a caller's block finds
nothing. The return location is in the IR - `PushRSB`'s argument, which is a whole
`LocationDescriptor` (PC plus the CPSR bits that decide what the code there means), emitted
for every call the frontend knows the return address of. Following it is recursive: the
region around the crt0 is a chain of `bl`-separated statements, and a walk that lifts one
link per pass needs one pass per link. This is a worklist to a fixed point now.

**Bytes no function claims.** `FUN_81000000` is sized `0x26`, and the crt0's `bl` at
`0x81000022` returns to `0x81000026` - past the end of the function Ghidra described. The
same IR reading covers it: whenever a block writes an immediate to LR or to the PC (a `BL`'s
return address, a `BX`/`BLX` target, `mov pc, #imm`), that is a code address. A root must be
inside an *executable* segment (the eboot's second segment is its data), aligned the way the
mode demands, and somewhere the census implies code lives: inside a function, or within the
16 bytes just past one. That last rule is what admits `0x81000026`.

Both are what `--follow-roots` turns on, and the walk now carries a **trust bit** per block
instead of running exactly two passes. A block reached from the census, or through a `PushRSB`
return location inside a trusted block, may contribute roots of its own; a block reached any
other way - an LR/PC immediate that might be data, an address a run asked for - is lifted but
contributes nothing. That keeps the property the two-pass split was there for (one guess
cannot cascade into a walk through a literal pool) while letting a chain of calls be followed
to the end of the chain. The two worklists are drained in order, trusted first: a location
contributes roots at most once, so it must not be visited as a guess before its real arrival
is known, or its call continuations are lost with it.

**The module's own pointer table.** A module that walks a table of function pointers at
startup is handing the walk a list of functions. This one does exactly that: `module_start`
reads `[0x81520000, 0x81530318)` four bytes at a time and `blx`es every non-zero entry, so
each word is either a function the module is about to call or data that happens to share the
segment. `blx` takes the instruction set from bit 0, and so does the walk (`--pointer-table
START END`), which makes both the address and the mode exact rather than guessed. That is 745
functions here - **335 of them in functions the census does not have at all**, which is where
the run's "missing block" reports kept landing, one per round. The other 11,805 entries are
data (string and structure pointers) and are counted and skipped.

Anything the walk still cannot find is reported by the *run*: `w2048-recomp` writes the
address to `build/missing-blocks.txt`, and `--roots FILE` seeds the next walk with it.
An address execution reached is code by definition, which no static heuristic can promise -
but only addresses inside the image are recorded, and only the first address of a stretch,
because after the first gap the run's state is knowingly wrong and stepping forward from a
bogus PC walks through an address space that holds no code (one run recorded 4000 such
addresses; they cost the next walk its time and bought nothing).

Numbers for the eboot:

| Walk | Blocks | Instructions | Undecodable |
|---|---|---|---|
| census entries + branch targets | 54,236 | 318,341 | 0 |
| + immediates written to LR/PC, two-pass (superseded) | 89,991 | 509,122 | 0 |
| + call continuations to a fixed point, with trust | 239,250 | 1,282,141 | 0 |
| (linear walk over census ranges, for scale) | - | 1,183,853 | 92 |

| + call continuations, trust, and the module's pointer table | 252,259 | 1,357,755 | 0 |

15,523 of those blocks are outside every census range - the places the census is short.

The walk also survives input that is not code at all. dynarmic's frontend assertions are
fatal (they were written for a JIT whose only caller executes real code), and junk bytes can
surprise the *analysis* as well as the translation, so the whole per-block body runs under a
trap: a fatal signal becomes "this is not code", the block is dropped and named, and the walk
carries on. One bad address in a list of thousands must not cost a translation run.

That raises the question the A13 gate cares about: which failures are the frontend's and
which are a guess that was not code? The walk tracks it per block. A block reached from the
census and its terminals is held to the strict standard; a block whose chain involved
anything else - a pointer table, an address a run asked for, an immediate written to LR/PC -
is `guessed`, and a `guessed` block that does not decode is a dropped guess, reported in its
own line, not a frontend gap. So the gate invocation (census walk, nothing else) keeps its
PASS/FAIL verdict and its exit code, a production walk reports the numbers and exits 0, and
`--strict` asks any invocation for the gate's answer.

## Running it

[src/runtime/main.c](../../src/runtime/main.c) maps the
flat memory, loads the ELF's `PT_LOAD` segments, and dispatches:

Since task-96 (D71 option B, step 1) the dispatch loop (scheduler, slice, signal grace, the fn-dispatch
chain, hang detector, watches, missing-block bookkeeping, stop reason) is `dispatch_run(DispatchState*)` in
`main.c`; `main()` does argument parsing, setup and the summary, and calls it once. `DispatchState` lists which
fields are per runner group and which are shared (comment above the struct).

* the entry point comes from the module info, not from `e_entry`. A SELF-derived ELF stores
  the module info's location *in* `e_entry` as `(load_segment_index << 30) | offset`, which
  is why it reads as nonsense (`0x003f2108` = segment 0 at `0x81000000` + `0x3f2108`, i.e.
  the module info at `0x813F2108`). Reading it (private tooling) gives:
  `module_start = 0x2E38B8` -> **`0x812E38B8`**, Thumb, and that is where a kernel would
  start the module. The lowest loaded address (`0x81000000`, a crt0 that returns
  immediately) was only the first approximation;
* the register state is the one a kernel hands a thread, as Vita3K's `ThreadState::start`
  sets it up: entry in the PC, the stack in SP, args in r0/r1, and **LR pointing at a halt
  address**. That last one matters: the crt0 ends in `pop {r4, pc}`, so with LR left at
  zero the first run jumped to PC 0. With LR at a halt address, the entry function
  returning *ends* the run cleanly, which is what "module_start returned" looks like;
* the block table is sorted by location and binary-searched; a location is dynarmic's own
  block identity, so a Thumb block and an ARM block at the same PC are different entries. The
  dispatcher reaches it through a direct-mapped cache (8192 slots, tagged with the whole location),
  because the search is 18 dependent probes through a 6.7 MB table and it ran once per block
  (2026-10-22, see "The dispatcher's per-block cost" below);
* the guest's 4 GB region is mapped with a **guard page past the top**
  (`GUEST_MEMORY_GUARD`). Guest addresses index the region directly (D06), so a pointer that
  came back from an unimplemented import - `-1`, i.e. `0xFFFFFFFF` - is four bytes past the
  last addressable byte, and the first run that reached one crashed the *driver* instead of
  the guest. What the guest should see there is a guest-side fault, which this runtime does
  not model yet;
* **imports are intercepted before blocks**: on hardware the loader patches each stub's
  address, so `0x813EF754`-style addresses are answered by the HLE layer instead of running
  the stub body. Every block asks whether its pc is a stub, and 99 % of the answer is no, so the
  question is one range compare over the table's own extremes (the 607 stubs span 21 KB);
  `SceDebugLed::sceKernelSetGPO` - over a million calls in the loader, and a no-op - has a
  dedicated branch that counts the call and returns to the link register. The runtime's own implementations live in
  [src/runtime/hle.c](../../src/runtime/hle.c) and are
  resolved once at startup; an import with no implementation gets `-1`, which is exactly what
  the stub in the image would return. The summary reports how many calls each kind answered;
* `--continue` turns the run into a survey: a block that is missing is stepped over (and
  recorded), so one run reports a whole stretch of missing blocks instead of only the first.
  The state is knowingly wrong after that point; it is a survey, not a run.

### The dispatcher's per-block cost (2026-10-22)

The loader phase - blocks 0 to ~158M, before the first clock poll - used to take 55 s for a
160M-block run. It is 37 s now, and the measurement of where those seconds were is worth keeping,
because the obvious suspects were not it:

* `W2048_TRACE_HOT=<n>` counts every lifted block and every guest function and prints the two lists
  at the end of a run. On the 160M run the table sums to 154,897,352 lifted blocks, so
  **5,102,648 of the run's 160M iterations are import dispatches** (3.2 %); the most-called import,
  the debug LED, is 1,062,835 of them (0.66 %). The hottest *functions* are C++ container and
  hash-table code (`FUN_812d91d8` 27.8 %, `FUN_812d910a` 12.2 %, ...), not the byte scanner
  `FUN_812d2c72` (4.8 %) that a block trace makes prominent. A long run's time is spread, and the
  only per-block constant is the dispatcher.
* What the dispatcher charged every block, and what it costs now: a binary search over 607 imports
  (now a range compare), a binary search over 281,414 blocks (now a cache), a 64-bit
  `blocks_run % 1000000` per block (now a boundary counter), two block-history stores and a 32-slot
  spin-ring update for diagnostics that were not on (now gated on the switches that can print them),
  and `W2048_TRACE_BLOCK`'s four-slot setup (now one flag).
* `FUN_812d2c72`'s inner loop - `0x812d2d18 -> 0x812d2d3c -> 0x812d2d80 -> 0x812d2d36`, one byte per
  turn, 1.85M turns - is consumed in a C loop (`xml_scan_blocks`, deleted in 21c9a49; addresses here are APP_VER 01.00) that performs exactly the four
  blocks' work, charges exactly their 22 instructions and consumes exactly four blocks per byte,
  handing every line break back to the lifted code. It is worth 0.18 s of 37.3: with the dispatcher
  cheap, a 4.8 %-of-blocks loop has little left to save. Chaining a hot *container* loop instead
  would mean reimplementing the container, which is not a trade this runtime should make.

The lesson generalises: measure the guard as well as the optimisation. The first version of the
chain tested its predicates on all 160M blocks with the expensive test first and made the run 0.7 s
*slower* than not having it at all.

Those numbers are all at the runtime's old `-O0`: the dispatcher is compiled `-O2` since 2026-10-22
(`RUNTIME_CFLAGS`, docs/notes/performance.md), which takes the same run from 20.89 s to 18.86 s and makes
the part000 fast paths worth more, not less - the cache and the range test are exactly what `-O2`
optimises.

## The HLE layer

Phase 4 arriving early, because it turned out to be the binding constraint. An implementation
reads its arguments through the guest's ABI (r0-r3, then `[sp]`; the result in r0) and
answers in the runtime instead of letting the image's `return -1` stub run.

Two parts of it are not just "call the host function":

* **`sprintf`/`snprintf`** walk the format string themselves. A guest variadic call has its
  arguments in guest registers and stack, and no host variadic function can be called with
  those, so each conversion pulls one argument through `hle_arg`. Only the conversions a game
  uses are implemented; an unknown one is copied out literally rather than losing the rest of
  the string.
* **the `v*` forms** are handed the caller's own argument array, not registers: on this ABI a
  `va_list` is a word holding the address of the next argument, so the walk starts there. See
  the printing bug below - reading the word itself is how a table of pointers gets printed as
  text.

### Guest memory: two allocators, because the guest has two

The runtime owns several regions of the guest's address space, all mapped NORESERVE (a page
the guest never touches costs nothing). They are listed in one place,
[memory.h](../../src/runtime/memory.h), after the print
scratch was found to be sitting *inside* the malloc heap - a game that allocated 32 MB would
have had its own data overwritten by the next `printf`.

| Region | Address | Purpose |
|---|---|---|
| image | 0x81000000 | the game's own segments and its module-info area |
| stacks | 0x81F00000 | the main thread's stack |
| C heap | 0x82000000, 256 MB | `malloc`/`free`/... and the runtime's own allocations |
| memory blocks | 0x92000000, 256 MB | `sceKernelAllocMemBlock` |
| print scratch | 0xA2000000, 64 KB | where `printf` formats before it reaches stdout |
| GXM objects | 0xA4000000, 1 MB | the opaque objects the graphics layer allocates |

Two allocators, because the guest sees two. `malloc` is a first-fit allocator with 16-byte
headers and merging on free ([memory.c](../../src/runtime/memory.c));
`sceKernelAllocMemBlock` is a separate region with names, types, alignments and
find-by-address, because everything the GPU reads - a framebuffer, a render target, a texture
- has to be a *block*, and the address it returns is what ends up on screen.

The bump allocator that `malloc` used to be was a real bug, and it hid until the run asked for
108 MB after 8.8 MB was already out: the game allocates its big pools, frees them and
allocates again, so "never free" is not a viable simplification even for a boot. The same run
showed why the block allocator matters: with `sceKernelAllocMemBlock` unanswered, the
framebuffer the game presented was `0x003fc000` - a -1 that had been shifted around - and with
it, the same address is `0x923fc000`, inside a real block.

### Variable imports, and a bug that hid behind them

A *function* import is a stub the dispatcher intercepts. A *variable* import is the loader's
other half: `_Ctype` is a `const short *`, `_Stdout` is a `FILE *`, a C++ vtable import is the
vtable, and the guest *reads* the slot as data. The eboot imports nine of them, and with their
slots left holding the module format's unresolved records, a whole class of behaviour was
wrong:

* the game's locale-aware character classifier read a table of *library records* as if it were
  the ctype table. Characters it should never have matched compared equal and were rewritten,
  which is why the game asked for `app0:P/P2/data.p/ar/` instead of `app0:PSP2/data.psarc`,
  and why a printed exception message came out as a run of pointer bytes;
* the fix has **two** halves, and the second is the one that is easy to miss. Filling the slot
  with a usable address ([dataimports.c](../../src/runtime/dataimports.c))
  is not enough, because the image also contains *literals* that name the slot - the compiler's
  cached copies of the address - and a real loader rewrites those too (a variable relocation).
  Miss it and the guest takes the slot's *address* and indexes it. Exactly one literal per
  variable was rewritten, which is what a correct relocation looks like: nine variables, nine
  literals;
* the values themselves are derived, not invented: the class bits come from the SDK's own
  `ctype.h` (`_CTYPE_*`), so `table[c] & _DI` answers what the guest expects, and the tables
  are `short` tables because that is what `_Ctype_t` is.

The general lesson is worth keeping: when a game's *data* is subtly wrong while its *control
flow* is right, look for what the loader was supposed to leave in memory.

### File I/O: FIOS2, and two pieces of console behaviour

The game's assets come through FIOS2 ([fios.c](../../src/runtime/fios.c)),
which is a real file layer rather than a stub - open/read/write/seek/close, plus the
asynchronous forms, which complete synchronously and report the counts the game's loading state
machines advance on. Where the bytes come from is the extracted archive tree
(`tools/psarc.py`), which is what this project has; a deliverable points the same option at
the user's own decrypted package (`--assets`, `ASSETS=` for make).

Two things about *paths* are behaviour rather than plumbing, and both were needed before a
single asset could load:

* **mount points.** The game mounts `app0:PSP2/data.psarc` at `app0:PSP2/`, and after that every
  path under that prefix names a file *inside* the archive. The extracted tree already holds the
  archive's contents, so the mount prefix is dropped and the rest is looked up directly;
* **case.** The console's filesystems are FAT-based and therefore case-insensitive, which is why
  the game asks for `app0:PSP2/Data/Tex/photomode_dots.gxt` while the archive stores
  `data/Tex/photomode_dots.gxt`. The host lookup walks the path one component at a time, trying
  each as written and then matching the directory's entries without regard to case. A `..` is
  refused outright: the result is joined to a host directory, and a guest must not be able to
  walk out of it.

### GXM: the bookkeeping layer, and why it comes first

The renderer is split in two on purpose. [gxm.c](../../src/runtime/gxm.c)
answers the *API* - create a context, register a shader program, set state, begin a scene,
submit draws, present a buffer - and records what it was asked to do; it draws nothing. That
half is fixed: it has to exist exactly once, whether the picture eventually comes from a port
of an existing renderer (D12) or from one written here, and it is what lets the game's own
logic run to the point where a backend has something to consume.

What it does implement properly, because the *game* reads the answers back:

* **shader programs.** `.gxp` containers are parsed as the game's own data has them -
  `parameters = program + 40 + parameters_offset`, and a 16-byte parameter record whose name is
  at `record + name_offset`, whose category/type/component count/container index are the four
  nibbles of the word at +4, and whose resource index sits at +12 (a float offset into the
  uniform buffer for a uniform, a register index for a vertex attribute). The offsets came from
  parsing carved programs ([shader-translation-spike.md](shader-translation-spike.md)) and
  checking that the names come out as `position`, `world`, `viewProj`: a parameter table read
  with the wrong offsets does not produce those strings;
* **uniform writes.** `sceGxmSetUniformDataF` copies components into the buffer the game
  reserved, using the parameter's own type and component count for the stride, which is the
  one setter that is not a no-op;
* **memory blocks**, above;
* **the display queue.** `sceGxmDisplayQueueAddEntry` hands libgxm some callback data and the
  callback registered at `sceGxmInitialize` (here `0x812ec27b`, the same function
  [frame-pacing.md](frame-pacing.md) traced) runs when the buffer is displayed. It runs as a
  guest **thread** - it calls `sceDisplaySetFrameBuf` and then `sceDisplayWaitSetFrameBuf`, so
  it blocks and must not be on the caller's stack - and the thread is created once and reused,
  as libgxm reuses its display thread. A stack per frame would leak a stack per frame.

Everything else is recorded and reported: 67 programs registered, 1 context, 4 render targets,
11 surfaces, 45 textures, 3 sync objects, and a draw counter that is still zero because the
game has not reached its first scene yet.

### Threads, and the objects they synchronise on

[thread.h](../../src/runtime/thread.h) and
[thread.c](../../src/runtime/thread.c) are a cooperative
scheduler over guest contexts. A "thread" is a `GuestCtx` (registers, flags, PC) plus a stack;
they all share the one flat memory region. The scheduler runs on one host thread, with a time
slice (`--slice`, 100,000 blocks by default) and a switch whenever the current thread is not
runnable, and `--trace-threads` prints every switch, create and exit.

**Signal grace (`--signal-grace K`, `W2048_SIGNAL_GRACE=K`, default 3, 0 = off; task-93).** A *workaround for
DECISIONS.md D71* (thread separation, parked), which is the real fix. The Vita runs its threads in parallel on separate
cores, so a thread that has just woken another keeps running while the woken one starts; this scheduler is cooperative on
one host thread, so a slice that ended right after a wake used to hand the CPU to the woken thread ahead of its waker
(ANOM-092: main kicks the render thread, the slice ends before main queues the ship, the render thread flushes an empty
queue: the profile-screen ship blink). The rule, generic and not keyed to thread names: `wake()` (thread.c, the common
point of every lwcond/cond/sema/event-flag/mutex hand-off) sets `running->woke_other`; when a slice ends
(`slice_ended` in `dispatch_run`, main.c) and the running thread is still running with that flag set, it is cleared, the slice re-arms
(`slice_started = blocks_run`, GUARDRAILS "a slice that ends re-arms", so the fn-dispatch chain limit measures to the
new boundary) and the thread keeps the CPU, at most K times in a row (reset at every real scheduling decision; K=3
caps a waker that never blocks at 4 slices, while the ~1.3 ms gap to close is far below one slice). Blocking, yielding
and timeouts are unchanged. The block dispatcher and the function-level batch share the one check.

The important simplification comes from the dispatcher: imports are intercepted *between*
blocks, so a thread can only block or switch at an import. There is no asynchronous switch to
reason about - nothing can interrupt a lifted block - and a blocking HLE call does not have to
unwind anything. Three consequences:

* `sceKernelCreateThread`/`StartThread`/`ExitThread`, `sceKernelWaitThreadEnd` and
  `sceKernelDeleteThread` are straightforward: the entry in the PC, the argument block copied
  to the thread's own stack (the SDK says the kernel does this), and `lr` pointing at an
  address (`GUEST_THREAD_EXIT_ADDRESS`) that is not valid guest code, which is what makes the
  entry function returning visible to the scheduler as "this thread ended";
* sync objects - semaphores, lightweight mutexes and condition variables, heavyweight
  mutexes, event flags - are keyed by the *guest's own* handle: the work-area address for the
  lightweight objects (`sceKernelCreateLwMutex` writes the id the caller then passes back) or
  a generated id for the id-based ones. Nothing has to translate a handle to an internal
  object;
* a condition variable's wait releases the mutex and re-acquires it on the way out, and hands
  the mutex to the next waiter when the timeout expires, which is what stops the engine's
  render thread (lw mutex + two lw conds, see [frame-pacing.md](frame-pacing.md)) from
  deadlocking against the main thread.

What is deliberately *not* modelled: priorities (round robin instead), CPU affinity,
suspension by callback, and event flags beyond their bits and waiters. A thread's
`runClocks` is reported as its block count.

The clock is virtual: `sceKernelGetProcessTimeWide` and friends read the host's monotonic
clock, and the vblank counter advances by itself unless `--realtime-vblank` is given, in
which case a vblank is a real 1/60 s wait on the host clock. That is the switch between "boot
as fast as the host can go" and "the pacing the engine expects".

### Host fibers: a blocking import that yields inside a C call chain

The scheduler above exists because the dispatcher re-enters from the top for every block, so a
blocking import can simply mark the thread waiting and return. An emitted *call chain* - the
emitter's next form, `FUN_A -> FUN_B -> import` as plain C calls - cannot do that: returning to the
dispatcher would unwind the chain and lose it.

So each `GuestThread` can have its own host stack (`DECISIONS.md` D38):

* `guest_threads_enable_fibers(runner)` installs the runner (what the emitted chain calls) and
  arms the machinery; nothing else changes until it is called;
* the stack is 256 KB from `mmap` with a `PROT_NONE` page under it, allocated on the thread's first
  run, freed when the thread is deleted or its slot reused - and *not* freed for a thread that
  deletes itself (it is standing on it);
* `guest_thread_fiber_switch()` asks `guest_thread_schedule()` for the next runnable thread exactly
  as the dispatcher does and `swapcontext`s to it; the scheduler's own stack is the fallback, so the
  round robin, deadlines, the work-clock grants and the `switches` counter are all the same code;
* `fiber_host` is the thread whose stack is executing, and every swap sets it before swapping, so a
  fiber resumed by another fiber knows whose stack it is on.

Every path that blocks funnels through `block_current`, so one hook there covers semaphores,
mutexes, conditions, event flags, delays, vblank waits and thread-end waits; `guest_thread_yield`
and `guest_thread_exit` have their own. Called from the scheduler (nothing running),
`guest_thread_fiber_switch()` runs threads until nothing can run at all, which is how a call-chain
run starts and ends. The thread that is woken resumes *inside* the HLE call it blocked in, and its
C frames are intact.

Measured (`src/runtime/tests/test_clock.c`, cases 9-10): a semaphore wait three C frames deep,
resumed by another thread's nested chain with all three frames' locals intact; a delay with nothing
else runnable, which is the swap-back-to-itself path after a granted clock; and a thread-end wait
resumed by the exiting thread. With the switch disabled the test aborts, so it fails if the
mechanism does.

## Two bugs that stopped the frame loop, and what they looked like

Both were found by *watching the run*, and both are the kind of mistake that no amount of
reading the translator finds:

* **a `u32` where a location was needed.** `GuestThread::resume_location` was declared `u32`
  while the driver assigns a dynarmic *location* to it (PC in the low word, and the Thumb,
  IT and floating-point control bits above it). Every thread that was switched *out* and back
  *in* therefore lost its instruction set and resumed in ARM state - which the run reported as
  `no lifted block at 0x812e9190 (arm)` for an address that has a perfectly good Thumb block.
  The main thread was unaffected, because the first schedule happens without a saved location,
  which is exactly why the bug only showed once a *second* thread was switched between. The
  fix is one word, and the run went from "stops after 1.9M blocks" to "runs the frame loop";
* **a vblank counter that could not move.** The engine's display callback spins on
  `sceDisplayGetVcount` waiting for the frame it is pacing to arrive
  ([frame-pacing.md](frame-pacing.md)), and it presents *after* that spin. A counter that
  only advanced when the guest presented was therefore a deadlock. The counter is now a 60 Hz
  *clock* over the runtime's virtual time - which is what the console's own counter is - and,
  with a guest that can genuinely sleep, the scheduler learned to wait: when nothing is
  runnable but a thread has a deadline, it sleeps the host until the earliest one
  (`guest_threads_idle`) instead of declaring the run over.

With both in, the game does not stop at all: it loads, submits its scenes, presents, and
paces itself, until the block budget runs out.

## Tools the driver grew, because these bugs need them

Three of the driver's options exist because a wrong *value* is much harder to find than a wrong
*address*, and the run is the only place the evidence is:

| Option | What it answers |
|---|---|
| `--dump ADDR LEN` | what the guest's memory actually holds, right after loading (this is what ruled the image loader out when the paths came out wrong) |
| `--watch ADDR LEN` | which *block* or import changed a stretch of memory - checked after every block, so the answer is the code that did it. `W2048_WATCH_FROM=<block>` holds it silent until that block, `W2048_WATCH_MAX=<n>` changes the 24-change cap, and `W2048_WATCH_VALUE=<hex>` reports only the transition after which the range holds that value, uncapped - the instrument for "who wrote this one wrong value into this stack slot", where a window narrow enough for the cap can miss a write millions of blocks earlier (ANOM-042) |
| `W2048_TRACE_STR=1`, `W2048_TRACE_FIOS=1`, `W2048_TRACE_PRINT=1`, `W2048_TRACE_GXM=1` | the arguments of the string, file, print and display calls, and the caller's return address |
| `--trace-blocks N --trace-from M` | every block address from block M to N, with the owning function and (with `--trace-threads`) the thread - this is how a hang is told apart from a slow phase: the same two addresses alternating for 200 blocks is a loop, not work |
| `--attract-timeout SEC` (or `W2048_ATTRACT_TIMEOUT=SEC`) | the frontend's attract-mode wait is a value in its own XML (`<AttractModeController><Values timeout="60">`), parsed into the item at `+0xa0` by FUN_810764a2 and compared against the input manager's idle time (`+0x6204`) in FUN_810763d8; a 60 s wait is unusable in a test. The runtime rewrites the attribute **in the bytes the guest reads** (`fios_fh_read`, same length so no offset moves) rather than re-implementing the frontend's XML walk, which also makes it independent of the dispatch shape. Measured: the launch block (`0x8107647e`, `FUN_8106878e(..., "Launch 2048")`) runs once at that point with `--attract-timeout 5` and not at all in the same 600M-block budget without it |
| `--savedata DIR` (or `W2048_SAVEDATA_DIR=DIR`) | which directory `savedata0:` maps to. The default is `<assets>/../savedata`, so a boot without a save is reproducible by deleting it; pointing it at `~/.local/share/Vita3K/Vita3K/ux0/user/00/savedata/PCSA00015` hands the run a save another implementation wrote, which is how the save format is checked. See [hle-abi.md](hle-abi.md), "Who owns which field of a slot" |
| `--spin-limit N` | warn when N blocks run inside one small stretch of code, and stop only when the thread's *state* comes back round inside it (registers, flags, the HLE call count and the scheduler's switches are the signature) - a long walk is a warning, a loop it cannot leave is a stop. See [walk-convergence.md](walk-convergence.md); before this a long-but-finite scan was stopped 80 ms before its own exit |

Two more answer the *read* side, which `--watch` cannot (`callgraph-53`):

| Option | What it answers |
|---|---|
| `W2048_TRACE_PARSE=1` (in `hle.c`, `hle_stoul`) | every integer the guest's XML attribute parser converts: the text, the value, the caller's `lr` and `r4..r7`. The destination is `r4`, so this names the field an attribute lands in without a Ghidra round trip (`StringWidthLimit` -> `item+0xBC`) |
| `W2048_TRACE_PIPE=1` (in `thread.c`; `=0x<base>` moves the context, `=all` prints every lwmutex/lwcond op) | thread-separation step 0: `[pipe] <CLOCK_MONOTONIC ns> <EV> <kind> <key> actor= acum= target= tcum= lr=` for LOCK/LOCKBLK/UNLOCK/CONDWAIT/SIGNAL/WAKE on the render hand-off objects (`0x816ae290`+0x20/0x30/0x50/0x60), and a `[pipe] <ns> FRAME <n> <thread>#<id>=<cum ns>...` line per frame from `tt_frame`. `acum`/`tcum` are the thread's cumulative non-idle host ns from the `[thread-time]` accounting, so it needs `W2048_TRACE_THREAD_TIME=1`. Result: |
| `W2048_WATCH_READ=ADDR[:LEN]` (in `guest.h`/`memory.c`, hooked into `ir_read32_impl` and the HLE's `memcpy`/`memmove`) | which blocks *read* a stretch of memory, with the guest pc, the host backtrace and a running hit count. Each *(guest pc, offset, size)* is reported **once** - a capped list reports the object's constructor and the pool allocator's free-list walk and hides every real reader, which is 24 useless lines on a struct watch. It also needs the `size == 0` guard: `memmove(dst, src, 0)` matches every range |
| `W2048_TRACE_MODE_REGISTRY=FROM[-TO]` (in `main.c`) | the game-mode factory singleton at `0x81965b28`: every write of `globals+0xe4` (`0x8153fd24`) with the current mode pointer and the name at `mode+0xc4`, and a full dump of the mode vector (`+0x24`/`+0x28`, counted by `FUN_812d9344`, indexed by `FUN_812d9354`) whenever its bounds change. The name is the *bytes at* `mode+0xc4`, not a pointer: it is a `std::string`-like field, so a short name lives inline and reading a word there yields `"2050"` as `0x30353032` |
| `W2048_TRACE_DEFERRED=1` (overlay wrappers in `src/overlays/scene_trace.c`, strong `guest_fn_8101ef64` / `8101f800` / `8103d924`) | the deferred model queue and render hand-off (ANOM-092): `[deferred] #seq t=<guest us> f=<frame> T<id>:<name> <EV> q=<DAT_81519600> st=<ctx+0x84>` for ENQ (only calls with deferred != 0), FLUSH and KICK, one `-in`/`-out` pair per function *segment* (a function returns to the dispatcher on a slice end or yield and is re-entered through the same symbol: `~resume` events; an `-out` is not the function exit, the line under it gives `yielded`/`r15`). Combine with `--trace-threads` + `W2048_TRACE_THREADS_AT=1` to see which switch separates KICK from ENQ. Result: |

The variable-import bug above was found with exactly these: `--watch` showed the string being
built correctly one byte at a time and then read as garbage, the print trace named the function
(`FUN_812dd6ac`, a locale-aware `strchr`-style replacement), and disassembling it showed a
256-entry table lookup - which is what led to the imported `_Ctype`/`_Touptab` slots.

## Bugs that only *running* the translation could find

These were all found by the run, not by reading code, and they are the kind of thing PLAN.md
D05 (differential testing against Unicorn) is meant to catch systematically:

* **`Sub32`'s third argument is the carry flag, not zero.** `Add32(a,b,c)` is `a+b+c`, but
  `Sub32(a,b,c)` is `a-b-(1-c)`. The emitter wrote `a-b-c`, so *every* `cmp` and `sub` was
  off by one, and the crt0 looped forever in a `strlen` scan. Credit to dynarmic's own
  `EmitSub` for being readable enough to spot it;
* the guard page above: a real mis-modelled `-1` from an unimplemented import turned into a
  host-side out-of-bounds access, which is a class of bug worth expecting while the state is
  wrong;
* **the printing family was mapped by name, not by signature.** `fprintf` was pointed at the
  implementation of `printf` (which reads its format from r0), and `puts` was pointed at it
  too (a string that is not a format string, and no newline). The symptom was a line of
  nonsense in the boot log - bytes that were a *table of pointers* printed as text, because
  `fprintf(stream, fmt, ...)` was formatting the stream object itself. Two lessons, both now
  enforced in the code: a mapping is a claim about the *ABI* as well as the name, and guest
  output needs a way to be attributed (`W2048_TRACE_PRINT=1` prints each call's format string
  and the caller's return address). The same crash course applies to the `v*` forms: on this
  ABI a `va_list` is a word holding the address of the next argument, so walking it linearly
  is right and reading the word itself is not.

* **`args_from_list` drifted from that model and stayed wrong for two sessions.** The note above
  has always said a `va_list` is a plain pointer, but the ANOM-014 "fix" rewrote `args_from_list` to
  read the list as the AAPCS64 five-word struct `{__ap, __gr_top, __vr_top, __gr_offs, __vr_offs}`,
  taking the first argument word as `__ap`. A 32-bit guest never builds that, so every `v*printf`
  `%s` printed the bytes of its own argument as a pointer - the frontend's resource path printed
  empty (`Cannot resolve the path for the resource .`) and the empty String was chased for a whole
  investigation (ANOM-020). The unit test that should have caught it built the same wrong struct
  (the rule 14 trap: the test mirrored the code's assumption). Fixed by restoring the plain-pointer
  walk and rewriting the test to build the list the guest's own logger builds (`push {r0-r3}`, pass
  `&arg0`); verified against `FUN_812e5782`'s disassembly and Vita3K's `module::vargs::next`.

* **`sceFiosFHOpenSync` returned a file handle where the API returns a status.** This one is
  worth its own entry because of *what it looked like*. The signature (from the SDK's own
  `fios2_api.h`) is `int sceFiosFHOpenSync(const SceFiosOpAttr*, SceFiosFH *pOutFH, const char
  *pPath, const SceFiosOpenParams*)` - the handle comes back through `pOutFH` and the return
  value is `SCE_FIOS_OK` (0) or an error. We returned the *handle*. The game therefore saw a
  non-zero status for every file it opened and reported
  `[ErrorFileNotFound] Cannot resolve the path for the resource .` - while our own counter said
  "4 opened, 0 failed", because from the file layer's point of view every open had succeeded.
  Two loggers, disagreeing, and no crash: the game punished the mistake by doing nothing.

  What it cost: **the game sat on its loading screen forever**, presenting frames and drawing
  nothing, with zero file reads in a 100M-block run. What found it: `W2048_TRACE_FIOS=1` showed
  the four paths it asked for, and the import trace showed the exact shape - `sceFiosFHOpenSync`
  immediately followed by `vsnprintf`/`printf` (the error message) at three of the four calls.
  The fix is four lines, and the run went from *0 reads in 100M blocks* to *reading a file
  within 1.8M blocks*.

  The general lesson, and it is the same one the printf family taught: **a mapping is a claim
  about the ABI - arguments *and* return value *and* out-parameters.** A function that returns
  a status where the console returns a value (or the reverse) is not a subtle failure; it is a
  silent one, because the guest's error path is usually "log it and give up". Checking each
  entry against the SDK header is cheap, and the SDK is in the workspace. The rest of the FIOS
  family was checked in the same pass and is correct: `sceFiosFHReadSync`/`PreadSync` return a
  `SceFiosSize`, `sceFiosFHSeek`/`FHGetSize` take the handle in `r0` with no attribute word,
  `sceFiosFHCloseSync` returns a status, and `sceFiosArchiveMountSync(pAttr, pOutFH, pArchive,
  pMountPoint, buffer, openParams)` matches what we read.

  Two related holes came out of the same investigation: a NULL or empty path resolved to the
  asset *root*, which the host happily `fopen`s as a directory (so the guest saw an open
  succeed and every later read fail), and a directory passed a plain file open. Both are
  refused now.

## State of the opcode runtime

`emit_c.py` maps **every** IR opcode the eboot's blocks use: as of 2026-10-25 the census
`grep -oh 'ir_unimplemented(c, "[^"]*"' build/generated*/guest_*.c` finds only the 13
coprocessor instructions, which are unreachable here (`CoprocGetOneWord`'s 19 reads are the only
coprocessor *read* in the image and are answered; the 13 unimplemented ones are a `cdp`, two
`CoprocStoreWords`/seven `CoprocLoadWords` pairs and two `CoprocSend*` in code the run never
reaches), and **0 ARM/Thumb/NEON** opcodes. `ir_unimplemented` is the trap that names an opcode the runtime has no rule for; the last
four sites to fall were `VectorReverseElementsInLongGroups32`, `VectorNarrow64`, `ByteReverseHalf`
and the `GetOverflowFromOp` of `Add32`, and they are what had been stopping `01.04` at ~180M blocks
(docs/notes/opcode-fixes.md §6). The
last batch to land was the AdvSIMD one (28,312 IR instructions in the 1.28M lifted, 2.2%):
20 `FPVector*` element-wise operations, the two 64-bit exclusives, `FPNeg64` and
`FPDoubleToFixedS32`. dynarmic's IR has one opcode per element-wise operation with a single
SSE/NEON instruction behind it in the JIT backends; with no CPU here they are loops over the
four f32 lanes, written to the ISA's rules rather than the host's where they differ - a
comparison is false if either operand is NaN, and `FMAX`/`FMIN` return the operand that is
not NaN.

Two things in [guest.h](../../src/runtime/guest.h) are
deliberately provisional and marked as such there:

* **floating point** uses host `float`/`double` arithmetic. PLAN.md D09 says FP semantics
  need validating against Unicorn (D05) before they can be trusted; dynarmic's own
  `common/fp/*` helpers are the reference to adopt when that happens. Concretely, what is
  *not* modelled is the FPCR's ambient state: no flush-to-zero and no FPSR flag updates (the
  pseudocode's `fpcr_controlled` argument is accepted and dropped), and nothing in this image
  writes FPSCR's control bits. **The rounding mode is a different matter and must not be
  confused with the FPCR**: the conversions carry their own `FP::RoundingMode` argument, and
  dropping it made every `vcvtr` in the game round instead of truncate (ANOM-042, below).
  The lane-wise primitives and the `FPVector*` operations are exactly the structure dynarmic's
  own fallbacks use, so switching to its helpers later is a local change;
* **exclusives** are single-threaded: one tag records the address of the live exclusive
  access, for both widths, which is enough for the compare-and-swap idioms but not for the
  threading litmus tests of PLAN.md D10.

The 16 `ext` slots are **not** class-local. Dynarmic's extreg numbers are architectural - S0-S31
are 0..31, D0-D31 are 32..63, Q0-Q15 are 64..79 - and the three views alias: qN is
s(4N)..s(4N+3) and d(2N)/d(2N+1). `ir_ext_slot`/`ir_ext_shift`/`ir_ext_width` implement the
mapping and `ir_get_vector`/`ir_set_vector` are the only accessors, so a q write keeps the s
registers it contains. The first version indexed `ext[index & 31]` with full-width writes, which
let a `vmov.f32 q2,#1` in the ortho-matrix builder destroy s0/s1 and kept the live window black
(ANOM-010). `src/runtime/tests/test_vector_registers.c` covers the mixed-class overlap and the
fuzzer now compares raw extreg numbers.

### A conversion's rounding mode is an argument, not FPCR state (ANOM-042)

Every `FP*ToFixed*` opcode carries `FP::RoundingMode` as an immediate (dynarmic's
`common/fp/rounding_mode.h`: 0 tie-even, 1 +inf, 2 -inf, 3 towards zero, 4 tie-away,
5 `ToOdd`, which `FPToFixed` asserts away). The emission dropped it and `guest.h` rounded to
nearest *on the stated assumption* that the image holds the FPCR reset state. Measured over
`build/ir-eboot.txt`, the assumption is right for the int-to-float and float-to-double
conversions (all 3,156 sites are mode 0) and **wrong for every float-to-int one**: 945
`FPSingleToFixedU32`, 950 `FPSingleToFixedS32`, 21 `FPDoubleToFixedU32`, 3
`FPDoubleToFixedS32` and the 147 `FPVectorTo*Fixed32` are all mode **3**, because a C cast to
an integer compiles to `vcvtr`.

The damage was not a last-digit difference. `FUN_813b1410` (the guest's `%` for a divisor that
needs more than seven doubling steps) computes `dividend / divisor` with `vcvt.f64.u32`,
`vdiv.f64`, `vcvt.u32.f64`; the quotient of a value near 2^31 is ~2.7e8, and

* rounding to nearest instead of towards zero moves it by up to 1, and
* the old `FPDoubleToFixed*` emission was `ir_to_fixed_*((float)ir_f64(x), fbits)`, so the
  quotient was narrowed to a 24-bit mantissa *before* rounding: up to 16 more.

`rand() % 6` therefore returned 7, 71, 22, -24, -79 instead of 0..5. Modelling
`nearbyint((float)(x/6))` reproduces all nine remainders the crashing run logged; the fixed
helpers produce `< 6` for all nine. The consumer was `FUN_8119f0dc`'s Fisher-Yates shuffle
(a local array indexed by `rand() % (count-1) + 8`), which wrote 22 words past the array and overwrote the
function's own saved `r9`/`lr` - the "return through a corrupted frame" that ANOM-042 recorded.

`guest.h`'s helpers now take the mode as a third argument (the value as `double`, so the f32
path widens exactly and the f64 path keeps its precision) and `emit_c.py` passes it. The
opcode fuzzer's own pin was the reason this survived a project: it held the rounding argument
at 0 for every conversion, "since every block has the reset one" - the one argument that was
wrong is the one the harness fixed. `test_fp_conversions.c` pins the semantics with the run's
own values.

### The thread pointer: `MRC p15, 0, rX, c13, c0, 3` is TPIDRURO, not the FPSCR

The eboot's only coprocessor *read* is this instruction, 19 times, in functions spread over the whole
image (`FUN_812f0cd4`'s SchemaBinaryLoader path, `0x8118d4c6`, `0x8129610c`, ...). dynarmic translates
it as `CoprocGetOneWord(coproc, two, opc1, CRn, CRm, opc2)` and leaves the answer to the embedder;
Vita3K implements `ArmDynarmicCP15` for exactly this (`vita3k/cpu/src/dynarmic_cpu.cpp`), reading a
`tpidruro` member.

The runtime used to answer it with `c->fpscr` - a placeholder that looked harmless (the note even
claimed these were "19 reads of the FPSCR") and was not: the guest stores through the value
(a store of a global's value to the returned address), so when FPSCR's N flag was set the store went to `0x80000000`, the base
of user RAM, and a live run's page protection turned that into a SIGTRAP (ANOM-036).

What the value has to be, per the SELF module info and Vita3K's thread setup:

| field (module info +0x38/0x3C/0x40) | this game | meaning |
|---|---|---|
| `tls_start` | 0x5181e4 | offset from the first segment base of the TLS init image |
| `tls_filesz` | 4 | bytes of that image copied into a new thread's block |
| `tls_memsz` | 4 | the thread's TLS area |

Vita3K allocates `KERNEL_TLS_SIZE + tls_msize` per thread, fills a kernel area (thread id, stack
top/bottom, stack-check guard, priority, affinity) *below* the thread pointer and points TPIDRURO at
the user area (`kernel/src/thread.cpp`). This runtime needs none of the kernel fields - the guest only
ever addresses its own 4-byte variable - so `thread.c` hands each thread a 64 KB block from
`GUEST_TLS_BASE` (0xA3000000, 32 slots in `memory.h`, asserted against its neighbours), zeroes it,
copies the init image over the front, and stores the address in `GuestCtx.tls`. The emitter now passes
the packed coprocessor encoding through (`render_arg` used to render it as `0`), so
`ir_coproc_get_one_word` can answer TPIDRURO with `c->tls` and anything else with 0 - "not modelled"
rather than "something plausible".

Two consequences worth keeping: the zone has to be `gxm_live_reserve`d like every other zone the
runtime owns (a real thread pointer is guest memory the guest writes), and the opcode fuzzer cannot
check this one - the harness registers no coprocessor - so the contract rests on the SDK module info,
Vita3K's reader, and the measurement that the store lands at 0xA3000000.

**Completeness is not correctness**, and this is the most expensive lesson the section has:
`RotateRight32` was *mapped* from the first day and was still wrong for a whole class of inputs -
see [A rotate by zero is not a rotate by one](#a-rotate-by-zero-is-not-a-rotate-by-one) below. An
empty issues list says every opcode has a rule; only the D05 differential can say the rules are
right.

## Where a run stops now

A stop for a missing block prints more than the reason since 2026-10-25: the last eight block
addresses, then `r0..r12`, `sp` and `lr`, then sixteen words at `sp`. That is the cheapest way to
tell a *static* gap (a block the walk never lifted, whose predecessors are all code) from a *value*
the guest computed - a jump into the heap or into a float. It is how ANOM-039 was read: the stop
`no lifted block at 0x3d888888` came with `lr=0x812218d9` and `0x3d888889` (the float 0.0666667)
three times in the stack words, i.e. a call through a pointer that was never code.


```
$ ./build/w2048-recomp build/game/eboot.elf --trace-threads --blocks 12000000
imports: 607 declared, 242 answered by the HLE layer, 365 unanswered
guest: entry 0x812e38b8 (thumb), sp 0x81f00000, 252535 blocks, 607 imports
  ... 1000000 blocks, pc 0x8111a302, 39278 imports
  thread switch -> Auto-Load/Save (id 0x00080002, running)
MemStickUtilPSP2: Update thread starting
  thread switch -> main (id 0x00080001, running)
3...2...1...Welcome to WipEout
wwsPlatformNetworkTranslateError: Unknown error -1 <middleware source path>:180
gxm: display queue callback at 0x812ec27b, 20 bytes of callback data
[ErrorFileNotFound] Cannot resolve the path for the resource .
  thread switch -> Graphics::RenderThread (id 0x00080003, running)
  thread switch -> display-queue (id 0x00080004, running)
  thread exit display-queue (id 0x00080004) after 13 blocks

  ... 4000000 blocks, pc 0x812ec2fa, 270751 imports
  ... 8000000 blocks, pc 0x813ad038, 559652 imports
  ... 12000000 blocks, pc 0x813ad038, 806878 imports

stopped: budget exhausted
blocks run      : 12000000
IR instructions : 275997288
imports called  : 806878 (806873 answered by the HLE layer, 5 by the image's own stub)
guest heap      : 119702096 bytes in use, 119702096 peak
display         : 50 frame buffers presented
vblanks         : 120
gxm             : 67 programs registered, 5244 scenes, 5308 draws, 49 display callbacks
gxm objects     : 1 contexts, 4 render targets, 67 programs, 11 surfaces, 45 textures, ...
files           : 1 opened, 0 failed
```

**This is the engine's frame loop running, and not stopping.** `Graphics::RenderThread` is the
render thread the pacing work in [frame-pacing.md](frame-pacing.md) traced; the run loads its
data, submits 5,308 draw calls across 5,244 scenes, presents 50 frame buffers, and paces itself
- 120 vblanks of its own 60 Hz clock - until the block budget runs out. Nothing is drawn: the
second half of the renderer is the D12 decision, and the only import the run still cannot
answer is `sceNetInit`.

Two known gaps on the path ahead:

* the **opcode runtime is complete for this image**: all 141 IR opcodes the eboot's blocks
  use have a rule (the last batch was 20 NEON `FPVector*` operations, the 64-bit exclusives,
  `FPNeg64` and `FPDoubleToFixedS32` - 28,312 IR instructions of the 1.28M lifted, 2.2%).
  What remains unmodelled rather than unimplemented is the FPCR's ambient state (flush-to-zero,
  FPSR flags), which is D09/D05 work. The per-conversion rounding mode *is* modelled since
  ANOM-042 - it is an IR argument, not FPCR state, and dropping it was a defect;
* the **survey** (`--continue`) reaches 688M IR instructions in 3M blocks, i.e. the run is
  no longer limited by the lifter at all but by how far its state can be trusted - after the
  first gap it steps over, the state is knowingly wrong, and eventually the PC leaves the
  image;
* the **budget** is now the thing that ends a run, not a missing block. `--blocks 12000000`
  is twelve million blocks of the game's own frame loop, and the frontier has moved on to
  whatever the next round lifts.

## The hang that is still there

> **Resolved - it is not a hang.** The block-level differential
> ([block-differential.md](block-differential.md)) ran this loop's four blocks through
> dynarmic's JIT and through the compiled C from the run's own captured state, 60,000 steps of
> it, and found no divergence at all. What the section below describes as spinning forever is a
> byte-at-a-time scan that *ends*: the loop's exit is block 7,058,644, the spin detector counts
> 5,265,312 blocks inside it, and the default `--spin-limit 200000` stops the run at 5,000,000 -
> 265,312 blocks, about 80 ms, before the loop would have left it, with the `0x812d2d60`
> final pc recorded below. `SP.xml` is 1,316,363 bytes with two line breaks in it, so the scan is
> 1,316,340 iterations at four blocks each. Raise `--spin-limit` (or the budget) and the run
> walks out of the loop. The account that follows is kept because it is what the loop looks like
> from the outside, and because the tool it was measured with is the tool that made it look
> infinite.

`FUN_812d2c72` - a string splitter that walks a buffer byte by byte, breaking it on `\n`/`\r` and
appending the segments - spins forever over `xml/SP.xml` (1,316,363 bytes, which the loader has just
read in full). `main` is the thread, five million blocks go by inside a 105-byte span, and the
caller at `0x812d197d` is a copy-then-terminate routine that *does* write the string's NUL:

```
812d1978: blx 0x813f1898        ; the copy, an import (memmove)
812d197c: ldr   r0, [r4, #0]    ; the buffer
812d197e: adds.w r1, r0, r8     ; base + length
812d1982: str.w  r8, [r0]       ; the length, stored in the header
812d1988: strb  r0, [r1, #8]    ; the terminator, written after the data
```

So the terminator exists, which means the loop is not simply running off the end of a string. What
is known, and what a next session should start from:

* it is reproducible and deterministic: the same address, the same registers, every run;
* the scan pointer's progress is far slower than one byte per iteration, so either the caller calls
  this function repeatedly over the same data, or the loop is taking the append path more often
  than the data warrants - both would point at the *split* being wrong rather than the *scan*;
* zeroing the allocator changed nothing (tried and reverted), so this is not an
  uninitialised-memory problem;
* the tools for it now exist: `--spin-limit` (the warning threshold, then a stop at 25x),
  `--trace-from` (steady state, not boot), and `W2048_TRACE_BLOCK=addr[,addr...]` (the registers
  *entering* a block, which is what turned the last hang into a four-line reproduction).

An XML reader that cannot split its own file is exactly the kind of bug D05's differential would
localise in one run - compare this function's output block by block against Unicorn on the same
input and the divergence names itself.

## Where this leaves the plan

Phase 3's goal - a translation that runs - is met, and Phase 4's HLE work has gone far enough
that the game runs its own frame loop *continuously*: the render thread, the load, 5,308 draw
calls, 50 presentations and its own pacing, bounded only by the block budget. Of the 607
imports it declares, 270 are answered; of the calls it actually makes, 806,873 of 806,878.

What is left is in three named places, none of them a surprise:

* **the frontier.** Each `make round` lifts the next function the run asked for. It has
  converged to a handful of addresses per round, and the rounds are cheap;
* **file I/O** is in and working: the game mounts its archive, opens the files it asks for and
  finds them (0 failures, where before every path was nonsense). What is left here is breadth -
  the asynchronous API, save data, and whatever the next loading stage asks for - not a
  missing layer;
* **the drawing.** The GXM layer records 5,308 draws and produces nothing. That is D12: port
  an existing `.gxp`-to-SPIR-V/renderer stack or write one. The API half is done - programs,
  state, surfaces, uniforms, the display queue - which is what makes this a decision about a
  *backend* rather than about the game.

## The loading screen's imports

Once the walk reaches the loading screen (PLAN item 15) a 250M-block run reports 309 frames, 634
vblanks, 186 files opened and 250 reads - and a much longer list of unanswered imports than the
four the warning screen had. Counts from that run, most called first:

| Import | Calls | First from |
| --- | --- | --- |
| `SceLibc::_Stod` | 2,983 | `0x81224069` |
| `SceLibc::_Stoul` | 1,162 | `0x81224055` |
| `SceNgs::sceNgsVoiceBypassModule` | 544 | `0x81351e27` |
| `SceNgs::sceNgsPatchGetInfo`, `...VoicePatchSetVolumesMatrix`, `...PatchCreateRouting` | 275 each | `0x81351bb3`, `0x81351bdb`, `0x81351b99` |
| `SceLibc::sscanf` | 261 | `0x812ef949` |
| `SceNgs::sceNgsRackGetVoiceHandle`, `...VoiceSetFinishedCallback` | 140, 136 | `0x81351419`, `0x81351dfd` |
| `SceGxm::sceGxmTextureSetLodBias`, `SceFiber::sceFiberGetSelf` | 99 each | `0x812e751f`, `0x812e64dd` |
| `SceLibc::ldiv` | 15 | `0x813c0ced` |
| `SceSystemGesture::*` | 9 each | `0x81221295` and up |

The four libc conversions are the ones to answer first: they are pure functions, they are on the
path that parses the 186 files this screen opens, and returning `-1` from `_Stod`/`_Stoul`/`sscanf`
turns a parsed value into a failure the game cannot see. The table is also why "four unanswered
imports" is a phase-dependent number - it was four at the warning screen and sixteen here.

Answered on 2026-10-18 (`src/runtime/hle.c`, locked by `src/runtime/tests/test_libc.c`):

- `_Stod` is `strtod` plus Dinkumware's `pten` scale (`strtod` passes 0), returned in `d0`;
- `_Stoul` is `strtoul`, in `r0`;
- `ldiv` returns `{quot, rem}` in `r0`/`r1`, truncating toward zero, `{0,0}` on a zero divisor and
  `INT32_MIN / -1` handled so the host does not raise SIGFPE;
- `sscanf` walks the format and pulls variadic arguments through `hle_arg`, so `r2`, `r3`, then
  `[sp]`. Its `%f` stores a **4-byte float** (scanf semantics), unlike `printf`; `%lf` stores a
  double, `%hd` two bytes and `%lld` eight, because silently dropping the length modifier is the
  same class of ABI bug the printing family had. The game's only format at this frontier is `"%f"`
  (the string at `0x814d6ae4`, called from `0x812ef944` with a `float` array element as the target).

The run's *shape* is unchanged by this - same 309 frames, same final pc, same 186 files - while
the import accounting moves by exactly the four conversion counts (4,421 calls: 41,062,235 answered
by the HLE layer against 41,057,794 before). So the wiring is proven and the parsed values have no
effect on this window's control flow; the next thing that would show them is the menu.

Separately, 24 `stringtable.xml` paths are reported not found
(`app0:PSP2/Data/Plugins/languages/American/stringtable.xml` and its siblings). Checked
2026-10-18: `<scratch>/psarc/manifest.csv` (18,443 entries) has no `stringtable` entry at all and the
extracted tree has none either, so the paths are not wrong - the game asks for files its own data
does not ship (an editor-side artefact of the localization lookup) and carries on. Not a bug to
chase.

## The stub decisions at the loading screen

Three of the loading screen's unanswered imports were looked at on 2026-10-18, after the libc work.

- **`sceGxmTextureSetLodBias`** is answered: `gxm_texture_set_lod_bias` already existed (it writes
  the texture's 6-bit bias field and rejects linear-strided textures) and only the import entry was
  missing, so this is one line in `hle_entries[]`.
- **`sceFiberGetSelf`** is answered with nothing, on purpose. It writes the address of the running
  fiber and succeeds; this runtime has no fiber scheduler, so there is no honest address to write.
  The guest's own stub returns `-1`, its 99 call sites treat that as "not on a fiber" and take the
  ordinary-thread path - which is what the runtime is. Fabricating a success here would tell the
  game to switch to a fiber that does not exist.
- **`SceNgs` and `SceAudioOut`** are not answered yet, and the run says why that is safe for now.
  The guest logs its own failures - `sceNgsVoicePlay( s_masterVoice ) failed (returned -1)`,
  `Error: sceAudioOutOpenPort() ffffffff`, `Error: sceAudioOutReleasePort() ffffffff` - and then
  continues: `# Audio out thread finished`, `Create speech manager...done`, `Create sound
  manager...done`, `Setting languages : American`. The status is tested and logged
  (`0x81351e26`/`0x81351e4a` `adds r2, r0, #0; beq`), never branched on into a different path. So
  audio is dead but not blocking, and `audio_out_thread` exits after 10 blocks.

What the run does *not* do is leave the warning screen: 600M blocks, 739 frames, and every counter
(67 programs, 22 surfaces, 148 textures, 186 files) frozen after 250M while 8.07 draws per frame
keep the same screen up. That is ANOM-012 (in the project\'s archived anomaly list), and the main thread's pc
sits inside `FUN_813c0cc8` - a `0xdeadbeef` hash loop that calls `ldiv` - for two thirds of the
samples. Naming that loop is the next check, not another import.

The stalled screen is a NULL table, not a stored `-1`: blocks `0x813c112e`/`0x813c1134` in
`FUN_813c0cc8` probe a hash table backwards with "capacity - 1" as the count, and a capacity of 0
makes that `0xFFFFFFFF` - a 4.29-billion-step loop that starts at `0xfffffff8`. The new
`W2048_TRACE_LOOKUP=1` instrument (in `main.c`, next to the matrix trace; re-keyed to 01.04 in 21c9a49: `FUN_813c0cc8` is `0x813c3f34`, `FUN_81069f72` is `0x8106b86e`, `0x81508fc0` is `0x8151d20c`, `0x81508b64` is `0x8151cdb0`; the addresses in this section are APP_VER 01.00) prints the caller, table,
key and header words at every entry to `FUN_813c0cc8`, which is how the healthy calls on table
`0x820950c8` were separated from the one on `table = 0x00000048`. The caller is
`FUN_81069f72(object, name)`, with `name` a technique string (`"ONL_CRJ_GLIST"`) and the table
reached through `[object + 0x80]`, which is NULL. See ANOM-012 (in the project\'s archived anomaly list).

Following the registry thread on 2026-10-18: the object behind the failing lookup is `0x82092930`,
the heap object the global at `0x81508b64` names, and the call is made from that object's own
constructor (`FUN_810a0444` at `0x810a0514`, itself called from `0x813c5c42`) while it registers the
technique name `"ONL_CRJ_GLIST"`. `--watch 820929b0 8` - the `+0x80` field the lookup uses as its
table - is silent for a whole 200M-block run, and the constructor has no store to offset `0x80` in
its 436 bytes. What it does have is a guard on another global: `FUN_81069f72` reads
`[0x81508fc0]` and skips its work when that is zero, and in our run the flag is set while the table
is NULL. An initialiser that sets a flag before the thing it guards exists is the shape to look for,
so the next step is `--watch 81508fc0 4` to name the writer. Details:
ANOM-012 (in the project\'s archived anomaly list).

The guard the lookup checks (`0x81508fc0`) is a linked-list head, appended once by `FUN_81069d14`
at `0x81069d84`, and it is healthy: the node is `0x82095080`, a normal heap pointer. The earlier
claim that it held `0x502E` came from reading the `--watch` dump as hex when it prints characters -
`.P......` is `80 50 09 82` (GUARDRAILS rule 15), and it cost a session chasing an innocent
allocator. What the trace then showed: the node is created and stored at `[object + 0x88]`
(`0x8106a5f2`), while the lookup reads `[object + 0x80]` (`0x81069f9a`); the `+0x80` slot of
`0x82092930` is never written. So the open question is whether those two functions share an object,
and whether the registry has a second table that nothing creates.
ANOM-012 (in the project\'s archived anomaly list).

### The live trap was ours, not the renderer's

A live run died on `SIGTRAP` at ~137M blocks with `Unhandled access to 0x49890D000`. The port's
handler can be made to explain itself: `W2048_TRACE_TRAP=1` installs a `SIGTRAP` handler in
`port_live.cpp` that prints `backtrace_symbols_fd` and re-raises, and the backtrace resolves to

```
gsignal -> mem.cpp:649 signal_handler -> fread -> fios_fh_read -> hle_fios_fh_read_sync -> main
```

So the fault is inside a FIOS read. The first theory - that the guest buffer was unbacked memory -
was **refuted by its own fix**: guarding `fios_fh_read`/`fios_fh_write` with the port's
`is_valid_addr_range` rejected legitimate buffers within 80M blocks
(`fios: read of 212 bytes at 0x8208e690` is the heap, `64 bytes at 0x81effc44` is the stack), because
that predicate knows only the port's capture allocations while the live session maps the whole 4 GB
`PROT_READ|PROT_WRITE` and the runtime allocates the heap and stacks itself. The guard is reverted;
the boundary tests written for it stayed, because they pin the pre-existing "inside the address
space" contract (`test_fios.c`). The port's handler catches every SIGSEGV in the process, libc's
included, so `0x49890D000` looking like base + guest address may be a coincidence and the wild
pointer may be a *host* one. Next: trace `fios_fh_read`'s handle/buffer/length/host pointer and read
the last call before the trap. ANOM-011 (in the project\'s archived anomaly list).

A note on finding xrefs without Ghidra: scanning the disassembly for `movw rX,#0x8b64` followed by
`movt rX,#0x8150` (the literal-pool-free way an address is materialised) returns **525** hits for
the registry's global `0x81508b64`, because the same low/high halves occur in unrelated constant
pairs. The instruction-level scan is fine for a *branch* target (a `bl` immediate is unambiguous)
and useless for a data address; Ghidra's reference index, or a watch at run time, is the tool for
that question.

### A kernel `read` does not fault on a write-protected guest page (ANOM-052)

`fios_fh_read` used to call `fread(memory + buffer, ...)`. For requests of `BUFSIZ` (8192) bytes or
more, glibc hands the guest pointer straight to `read(2)` - and the renderer's page traps are built
on *signals*: `TextureCache::cache_and_bind_texture` (textures >= 16 KB) and
`BufferTrapping::access_buffer` (buffers >= 12 KB) call `MemState::add_protect`, which
`mprotect`s the range `PROT_READ` and waits for `handle_access_violation` to mark it dirty and make
it writable again. That handler runs from `SIGSEGV`, which a page fault *in user mode* raises. A
`read(2)` faults in kernel mode, where `copy_to_user`'s exception table turns the same fault into
an `-EFAULT` return: no signal, no handler, no `dirty` flag. `fread` returns a short count and the
rest of the destination keeps whatever was there.

The visible cost was the title screen's rainbow mosaic after a race (ANOM-051): the game streams the
second menu's textures into a guest arena the first race had protected, so every `.gxt` larger than
8 KB arrived as its unprotected prefix plus the previous race's pixels, and the renderer kept its
cached GPU copy because nothing had told it the CPU changed anything. The fix is to stage the read
through a host buffer and `memcpy` it in, which is a user-space store and faults exactly as the
guest's own copy would; the guest's real dearchiver (`libfios2.suprx`) decompresses in user space
and has the same shape. `ferror` after the loop is now reported rather than dropped.

The general rule is GUARDRAILS 74: any HLE path that *writes* guest memory must do it with a store,
not by handing the address to the kernel (`read`, `write`, `recv`, `ioctl` payloads, `mmap` fills).
Two corollaries from the same session:

- `gxm_unmap_memory` forwarded `MemoryUnmap` to the renderer but left the range in `gpu_regions[]`,
  and `gpu_region_declare` suppresses a map whose range is "already declared". A guest that unmaps
  and re-maps an address therefore had no mapping and no declaration - and every vertex stream in
  it was dropped. The table now forgets the exact aligned base and only forwards an unmap it can
  match; both are pinned by `test_gxm_memory_map.c`.
- A texture that is *plausible but wrong* is a question about its buffer's last writer. The surface
  cache was the wrong layer for two sessions: the guard it grew (`SURF_CACHE_REFUSED`) printed 0 in
  the failing run, and the answer was a copy that never happened.

### The live trap's actual transfer

`W2048_TRACE_FIOS=1` (in `fios.c`: handle, guest buffer, length, the file's size, the host pointer,
the path) shows what the failing call is:

```
fios-read: handle=8 ... length=349520 size=349584 path=.../boot_epilepsy_US.gxt
fios-read: handle=9 ... length=98304  size=98368  path=.../scepresents/scee_presents_ENG.gxt
           -> SIGTRAP, fault address live base + 0x9890D000 (= buffer + 0x8A0)
```

Both reads use the *same* guest buffer, `0x9890C760`. The fault address `0x49890D000` is 2,208 bytes
into the second read, i.e. the first page past `0x9890D000` - and the *previous* read had already
written 349,520 bytes from that same address, so that page was writable a moment before. The second
request is smaller, so no arithmetic on the length explains it either. A wild guest pointer is out;
what is left is that the range **stopped being writable between the two reads**: a memblock freed and
re-used (or unmapped and expected back) while the guest kept the pointer. The next instrument is a
watch on `0x9890C760` and a trace of kernel memblock free/alloc traffic, not more FIOS logging - the
FIOS layer is doing exactly what it was asked.
ANOM-011 (in the project\'s archived anomaly list).

A note on finding xrefs without Ghidra: scanning the disassembly for `movw rX,#0x8b64` followed by
`movt rX,#0x8150` (the literal-pool-free way an address is materialised) returns **525** hits for
the registry's global `0x81508b64`, because the same low/high halves occur in unrelated constant
pairs. The instruction-level scan is fine for a *branch* target (a `bl` immediate is unambiguous)
and useless for a data address; Ghidra's reference index, or a watch at run time, is the tool for
that question.

### Why the localized-string lookup has no table (item 18)

(Addresses in this section are APP_VER 01.00; 01.04: `FUN_81069d8e` = `0x8106b690`, `FUN_8106a298` = `0x8106bb6e`, `FUN_81069f72` = `0x8106b86e`, `DAT_81508b64` = `0x8151cdb0`, `DAT_81508fc0` = `0x8151d20c`; `W2048_TRACE_STRINGTABLE` re-keyed in 21c9a49.)

The registry is `DAT_81508b64`, a `StringTable` from `Frontend/General/StringTable.cpp` - the string
says so itself, in the constructor `FUN_81069d8e`, which also stores `this` into that global and
zeroes fields `+0x04`..`+0x80`. `[registry + 0x80]` is therefore **null by construction** until
something assigns it, and exactly one function does:

`FUN_8106a298(registry, language)` (`StringTable::setLanguage`) copies the language name to
`registry + 0x3c`, hashes it with `FUN_8121550a` (case-insensitive CRC32 over the upper-cased text) and stores the
hash at `registry + 0x7c`. It then walks the list headed at global `0x81508fc0`; the first node whose word 1
equals the hash is stored at `registry + 0x80` (the only writer of that field). Last it stores the result of
`FUN_8106a15c(registry, "Default", 0)` at `registry + 0x84`.

The list it scans (`DAT_81508fc0`) is built by the XML `Entry` handler `FUN_8106a51e`: it reads each
`<Entry>`'s `<Language>` text, reuses or creates a table node named by that text
(`FUN_81069d14(node, language)` sets `node[1] = FUN_8121550a(language)` and appends), and stores the
node at `[xml-context + 0x88]`. So:

* the **name hash of a loaded table** comes from the XML's `<Language>` element;
* the **hash it is matched against** comes from `FUN_81221dbc`, the language *setting* (a global,
  else `sceAppUtilSystemParamGetInt(SCE_SYSTEM_PARAM_LANGUAGE)`, defaulting to `"English"`).

If no loaded table carries the requested language's name, `[registry + 0x80]` stays null and every
later `FUN_81069f72(registry, id, 0)` builds a hash table at `0 + 0x48` - a capacity-0 structure
with a `0xFFFFFFFF` probe length, which is the 4.29-billion-step walk of ANOM-012. The two hashes
are the things to print at run time (`W2048_TRACE_STRINGTABLE=1`, main.c), not more disassembly: the
question is now which language the game asked for and which one its string-table XML provides.

At run time the mismatch is sharper than that: `setLanguage(registry, "American")` *is* called, and
the loaded table list *does* hold a node named "American" (hash `0xce9418bc`), and the XML entries
*do* reach that node's table (`lookup-trace: caller=0x8106a621 table=0x820950c8`, i.e.
`node + 0x48`). What is missing is the registry's own half: at the following
`FUN_81069f72(registry, "ONL_CRJ_GLIST")` the fields `+0x3c` (language), `+0x7c` (its hash), `+0x80`
(the current table) and `+0x84` ("Default") are **all zero**, so the probe is built at `0 + 0x48`
(`caller=0x81069fc3 table=0x00000048`) and the insert walks 4.29 billion slots, which is where the
160M-block run disappears. Since those four fields are exactly the ones `FUN_81069d8e` zeroes, the
question to answer next is whether the registry is constructed more than once (the heap handing the
same address back would erase `setLanguage` while the table nodes stay in `DAT_81508fc0`).
`W2048_TRACE_STRINGTABLE=1` prints each construction - and it shows exactly one, so that hypothesis
is out: the registry is built once, before `setLanguage`, and never again.

What the run does say is stranger. `FUN_8106a298` takes its **else** branch: block `0x8106a2ba`
(only `+0x84 = get("Default")`) is entered, `0x8106a2d0` and the `strcpy` block `0x8106a394` never
are, and it is entered with `r0 = 0` - the comparison reported the two strings *equal* - while the
registers at that point are `r6 = registry + 0x3c` (the empty language) and `r10 = 0x8149ecfc`, which
is `"American"` in the image. The comparison is `bl 0x813f1688`, and the census lists `0x813f1688` as
`strcmp`, `arm`, **8 bytes**, whose entire body is `mvn r0,#0; bx lr` - a stub that returns -1
without reading its arguments. Meanwhile `r0` arrives at the branch as 0, which is what a *correct*
`strcmp` would return for two equal strings and what the stub cannot return at all. And the answer, which is the bug: `hle_strcmp` bounded the **guest address** by `HLE_STRING_LIMIT`
(16 MB) instead of bounding the offset into the string, and a guest string lives at `0x81xxxxxx` and
up. Both sides therefore read as empty and the comparison answered "equal" - 248,376 times in a run.
`hle_strstr` used the same expression as its loop condition, so it answered "not found" without
reading a byte. That single expression explains the whole stall: the guest's `StringTable` was told
its language had not changed, took its "no work to do" branch, and every later lookup built a probe
table at `0 + 0x48`.

The fix is a bound on the offset plus a 4 GiB address guard (`hle_guest_byte_ok`), and the unit test
now places its strings at `0x8209296c` - the address the registry's language field really has -
because the old test put them at address 0, where a 16 MB limit looks generous. Verified live: the
registry holds `language="American"`, `table[+0x80]=0x825f0f20`, `default[+0x84]=0x825ef330`, and the
lookups that follow ask for real ids (`ONL_CRJ_GLIST`, `FE_START_RACE`). The run that used to die in
a 4-billion-step probe at 160M blocks now reaches 322M blocks, 917 vblanks, 67 programs, 1,260
scenes and 1,687 draws before stopping on the next unlifted block. A string helper that answers
"equal" to everything is not a small bug: it silently removes every branch the game takes on text.

### The zone that two allocators claimed (ANOM-013)

`W2048_TRACE_GXM_PROGRAMS=1` prints every program object the patcher creates, every one the game
sets, and the object's first two words. For 300M blocks it reads like a healthy log:

```
gxm: created vertex program   object=0x94003ba0 id=0x94001800 gxp=0x8152ada0
gxm: set vertex program     object=0x94003ba0 refcount=1 gxp=0x8152ada0
...
gxm: set vertex program     object=0x94003ba0 refcount=0 gxp=0x00000000   <- 896 of these follow
```

The same object, created and set correctly many times, coming back zero. Nothing had invalidated it:
it had been *erased*, in bulk, at one moment. `0x94000000` is where `gxm.c` kept its objects - and it
is also the 32 MB mark of the kernel's memory-block region (`0x92000000` + 256 MB in `memory.h`).
The frontend is the first part of the game to allocate that much: it asked for a block that covered
the object zone and zeroed it, exactly as `sceKernelAllocMemBlock` promises to.

The lesson is not "pick a different constant" - `memory.h` already declared the right one
(`GUEST_GXM_OBJECT_BASE 0xA4000000`) and `gxm.c` had its own copy that drifted. The zones are now
referenced from one place and the layout is asserted:

```
_Static_assert(GUEST_MEMBLOCK_BASE + GUEST_MEMBLOCK_SIZE <= GUEST_HLE_SCRATCH_BASE, ...);
_Static_assert(GUEST_HLE_SCRATCH_BASE + GUEST_HLE_SCRATCH_SIZE <= GUEST_GXM_OBJECT_BASE, ...);
```

The visible symptom was three layers away from the cause: zeroed program objects made
`prepare_program_object` refuse a program state, which made the port skip 4,700 draws, which made the
run stop on an *unlifted block* - and that missing root was recorded as "path discovery" for two
sessions. Two of those roots were symptoms of this corruption; with the zone fixed the run completes
its entire 400M-block budget with 0 missing blocks (ANOM-013 (in the project\'s archived anomaly list)).

### The device and network imports, answered (2026-10-20)

Twelve imports the game calls every run returned the generic -1. Each is now answered with the
behaviour its SDK header describes, and the panel structure is the SDK's own (`SceTouchPanelInfo`,
asserted at 0x30 bytes and `_Static_assert`-checked in the runtime):

- `sceTouchGetPanelInfo` fills the real panel geometry (1919x1087 active, 1..128 force), so the
  game's touch-to-screen mapping is configured even with no touch device.
- `sceTouchSetSamplingState`, the motion trio (`StartSampling`, `SetDeadband`, `SetTiltCorrection`)
  validate their arguments and succeed; the motion state stays the "lying still" baseline that
  `sceMotionGetState` already reports.
- `sceSystemGestureCreateTouchRecognizer` returns a monotonically increasing positive handle: the
  frontend creates one recogniser per screen, and -1 made it log an error each time.
- `sceNetInit`/`sceNetCtlInit`/`Term` succeed; `sceNetCtlInetGetInfo` reports
  `SCE_NETCTL_STATE_DISCONNECTED` (0). `sceNpInit` succeeds and `sceNpGetServiceState` reports 0.
  The reference emulator behaves the same way and the game proceeds offline.

The rule the earlier device work established holds: an error return is not silence, and a plausible
value is not a correct one - which is why the panel size came from the header rather than from a guess.

### Two libm imports that are not HLE_MATH2 (2026-10-20)

`ldexpf(float x, int exp)` and `modff(float x, float *intpart)` cannot use the `HLE_MATH2` macro,
because AAPCS hard-float puts the *float* in `s0` and the *other* argument - an integer exponent, or an
out-pointer - in `r0`. `HLE_MATH2` reads both from the VFP file, which for `ldexpf` silently computes
`ldexpf(x, <whatever s1 held>)`. Both now have their own handler, and the unit test seeds **s1 with a
different value** so a wrong read fails the assertion rather than passing by luck.

`modff` also writes the integral part through a guest pointer, after the same bounds check every other
out-parameter handler makes. Neither import was on any critical path (8 and 1 calls a run); they were
answered because an unanswered import is a lie in the import report, not because the game needed them.

### Tracing the call list, for a differential with the emulator (Phase B)

`W2048_TRACE_IMPORT_CALLS=<n>` prints one line per import call - answered or not - for the first *n*
calls, in call order (and `W2048_TRACE_IMPORT_CENSUS=<n>` widens the end-of-run import lists from
the top 15 to the top *n* of each kind, which is how "was this import ever called" is answered -
a missing implementation that is never called is not a bug to fix):

```
import 0x1 SceLibc::__cxa_set_dso_handle_main [nid=0xbfe02b3a] r0=0x819d61dc r1=0x00000000 r2=0x819d61dc r3=0x00000000 lr=0x812e38e1
```

The bracketed `nid=` comes from the import inventory (`GuestImport.nid`, emitted by `emit_c.py`), so a
line names the import the same way the emulator's trace does without a CSV lookup. The B3 aligners
(private tooling) accept both the old and the new line.

It lives in `main.c`'s import dispatch, before the handler runs (or the stub returns -1), so the
arguments are the ones the handler received and `lr` is the guest caller's return address. Unset means
one branch on a static integer and no output. The point is not debugging one call: it is to diff this
ordered list against the *same trace from Vita3K* and find the first divergence, which names the layer
(PLAN Phase B). A returned value that is plausibly wrong - this project's most expensive class of bug -
shows up here as an argument or a caller that differs, not as a missing block or a counter that moved.

The emulator half is `src/renderer/patches/vita3k-calltrace.patch` (`call_import` in Vita3K's
`modules/module_parent.cpp`), which prints the same shape with `nid=0x...` in place of the name and
`lr=` from `read_lr(cpu)` - so both traces now carry the NID and a diff needs no name mapping.

**B3's lesson - align by caller origin, not by NID.** The first diff (2026-10-20) failed because the
two lists are not comparable as captured: the runtime logs only the eboot's own calls, while the
emulator logs every import in the process - Vita3K's module-loader calls and firmware-module calls
(`vs0:sys/external/libscemp4.suprx` among them) that share nids with the eboot (`sceClibMemcmp` alone
is 75,448 of the emulator's first 100,000 calls, all firmware, none eboot). The fix is to filter both
sides to calls whose `lr` is inside the eboot image `[0x81000000, 0x81F00000)`: the game's code is
`0x81xxxxxx`, loader and firmware are `0x80xxxxxx`. The aligner is private tooling.

**B3-v2's second lesson - the emulator's `call_import` only sees the fallback path.** The LR filter
narrowed the comparison but exposed a deeper asymmetry: Vita3K resolves an import to a *direct branch*
to the C++ function when the nid is registered at load time (`load_func_imports` in
`Vita3K/vita3k/kernel/src/load_self.cpp` patches `movw/movt/branch` when the nid is in
`export_nids`), and only patches `svc #0` (which reaches `call_import`) when it is not. SceLibc,
SceLibm, SceLibstdcxx and SceFios2 are all `EXPORT`ed, so the eboot's imports of them never pass
through `call_import` - which is why the emulator's 19,464 eboot-origin calls contain **zero** SceLibc
nids (0 `sprintf` `0x7449b359`, 0 `strlen`, 0 `memcpy`, ...) while the runtime's 100,000 contain all of
them. The "first divergence" is therefore an instrument artifact, not a behaviour difference. What is
real in the same run: within the 20 nids both sides see (SceLibKernel, SceDebugLed, SceAppUtil,
SceThreadmgr), the emulator's first eboot-origin call - `sceKernelSetGPO` at `lr=0x812dabe1` - is
byte-identical to the runtime's call `0x3b` (same r0..r3, same lr), and the argument mismatches that
remain are stack pointers in r3, which differ because the two guests place stacks in different regions.
A valid B3 needs either the comparison restricted to the shared nid set, or a trace added to Vita3K's
HLE export path (the direct branch is patched at load time and has no call-time hook as it stands).

**B3-v3 - the shared set agrees, so the import layer is cleared over the comparable set.** Restricted
to the 20 nids both instruments see (private tooling), a per-API argument
comparison of 19,464 paired eboot-origin calls finds **zero scalar-argument divergences**. Every
difference is a guest address the two allocators placed differently (e.g. the first
`sceKernelCreateLwMutex`: r0 `0x82000128` vs `0x81a00128` - the mutex's work memory - while r1, the
mutex name, is the identical `0x814d25e0`, and lr is the identical `0x812db4ab`) or a kernel-issued
handle (SceUID). So the two implementations make the same calls from the same guest code with the same
arguments; what they cannot share is the addresses and handles each guest hands out. The flat frame
(ANOM-018) is therefore not an import-argument divergence over this set - the next upstream check is
B4, a memory hash at a common call ordinal.




### Devices this runtime lacks

With the frontend running, the unimplemented-import list is short enough to work through, and most
of it is devices: `sceTouchRead` 632 times, `sceSystemGestureGetTouchEventsCount` and
`sceSystemGestureUpdateTouchRecognizer` 2,844 each, `sceMotionGetState` and
`_sceAppMgrGetAppState` 316 each - 7,268 calls a run that returned -1 and, in the app-state case,
printed `sceAppMgrGetAppState() failed: 0xffffffff` on every poll.

They are now answered with what the hardware reports when nothing is attached: no touch records,
zero gesture events, a zeroed `SceMotionState` (a device lying still), a zeroed
`SceAppMgrAppState` (nothing queued, no overlay). That is a decision, not a placeholder - D26 records
why zeros and not invented data - and it is visible in the code next to the imports themselves.
What is left in the list is the honest remainder: `SceNgs` (audio synthesis), `sceFiberGetSelf` (the
runtime has no fibers) and `qsort` - and `qsort` is the interesting one: its comparator is *guest
code* that has to return a value, while everything the runtime can currently do with guest code is
start a thread and yield (`guest_thread_start_with_arg`). A synchronous "call this guest function and
give me its result" primitive is the missing piece, and it would serve more than sorting: the audio
and video callbacks will want the same thing (PLAN item 21).

The NP/trophy family (`SceNpCommon::sceNpAuth*`, `SceNpTrophy::sceNpTrophy*`, `SceNpBasic`,
`SceNpUtility::sceNpLookup*`, and `SceCommonDialog::sceNpTrophySetupDialog*`) was answered 2026-10-20
the same way the devices were: the game reads a -1 from the image's own stub as a fatal init failure,
so the answers are Vita3K's own offline returns - 0 for the UNIMPLEMENTED() stubs, a stub handle 1
from `sceNpTrophyCreateContext`/`CreateHandle`, and the trophy setup dialog immediately finished with
"user canceled". The game no longer logs the NP/trophy failures (ANOM-021); the opening video still
does not start, so the next blocker is upstream of the codec imports.

### What a long run spends its time on

A 1.2-billion-block non-live run now finishes with 0 missing blocks and a healthy end state (main
thread waiting on a delay, 3,619 vblanks, 9,366 scenes, 15,222 draws, 1,560 frame buffers presented),
so the lift covers everything this path executes. The surprise is in the file report: 493 opens
succeeded and **295,402 failed** - and the per-path retry counter added to `fios.c` shows 295,375 of
them asking for the same path in a row, `app0:PSP2/0`. The 24 distinct misses that report has always
listed (`stringtable.xml` under each data directory) are one-off lookups; this is a loop.

That counter exists because the old report could not say it: the miss table holds the first 24
*distinct* paths, so a run that asks for many different missing files fills it early and the path it
actually keeps retrying is not even in the list. `files not found` now reports the attempts as well as
the distinct count, sorts by attempts, and names the longest consecutive streak - which is the shape a
retry loop has (ANOM-015).

### A frame series, and what "white" turned out to be (ANOM-016)

One frame number per run cannot tell a transition from a defect, so `W2048_LIVE_DUMP_FRAME` now takes
a comma list and a single 400M-block live run measured seven frames:

| frame | swapchain | what it is |
|---|---|---|
| 10 | 12.43 % non-black, max 85 | the epilepsy warning, fading in |
| 20 | 14.41 %, max 210 | still fading |
| 40, 80, 160 | 15.07 %, mean 23.6, max 255 | static; the frame-160 PPM is pixel-perfect text |
| 240, 300 | 100 %, mean 254.4 / 255.0 | uniform white |

The frame-160 dump, converted to PNG, is the warning screen exactly as it should look - so the
renderer is *right* while it has something to draw, and the earlier reading ("frontend frames are
uniform white") was really "the frontend's first *frame* measured happened to be a white one".
What changed at 160 -> 240 is the presented buffer: `0x921fe000` before, `0x92000000` after, and at
240 every offscreen surface (960x544 RGBA16F, 480x272, three 240x136) is 0.00 % - the game switched
frame buffers, filled the new one white and drew into nothing afterwards.

That is the shape of "a transition to a screen that never loads", and the same run has ANOM-015's
storm (74,740 consecutive failed opens of `app0:PSP2/0`) from a guest thread that is not `main`. The
two are probably one cause, which is why the next step is ANOM-015's caller rather than the renderer.

### Naming the caller of a missing file (ANOM-015)

`W2048_TRACE_MISS` prints, once per distinct path, the import that asked, the guest return address
and the stack words that look like image addresses; `W2048_TRACE_MISS=<text>` filters to paths that
contain the text (the 24 known `stringtable.xml` misses fill a list otherwise) and also prints the
format that produced a matching string. What it found:

```
miss: sceFiosFHOpenSync("app0:PSP2/0") from 0x810143cb thread=NEW THREAD
```

so the storm is an **open** (not an existence check) made by a guest thread, from inside
`FUN_81014360` - a 120-byte wrapper that translates `SceFiosOpenParams` flags and calls
`sceFiosFHOpenSync(0, &handle, path, params)`. Ghidra finds no direct caller for that wrapper and the
stack scan found no return addresses, so it is dispatched through a pointer; the path is not built by
an HLE format call either (the format trace printed nothing), which leaves the guest's own code - and
the image does carry its own `strcpy` at `0x813f17e8`, so a static libc copy inside the eboot is
plausible. Following the indirect dispatch is the open end.

The caller chain, one link at a time: `W2048_TRACE_BLOCK=81014360` prints `lr` at the wrapper's
entry (the indirect call still leaves a return address), which named `FUN_81013d88`; the miss line now
carries the thread id and entry, which named `0x0008000a` / `FUN_813ee550` - a 36-byte worker that
calls a virtual method (`*(*job + 8)`) and exits, i.e. a *job thread*. So the storm is one game job
that keeps opening a path it cannot get, and the next instrument is the job object itself: print
the thread's second argument at thread start and its vtable, then read that `run()`.

### An error return is not silence (D27)

The frontend's audio-out thread printed `Error: sceAudioOutOpenPort() ffffffff` and exited, and the
game never finished initialising its frontend: the log stopped at `Create music manager...done`.
Answering `sceAudioOutOpenPort` (validate type/rate/mode/granularity as the SDK does, return port 0),
`sceAudioOutOutput` (accept and discard), `ReleasePort`, `SetVolume` and `GetAdopt` changed the run
measurably in four independent counters:

| | before | after |
|---|---|---|
| presented frames | 324 | 375 |
| GXM scenes | 1,944 | 2,250 |
| GXM draws | 2,768 | 3,412 |
| `app0:PSP2/0` retry streak | 74,747 | 31,443 |

and the guest prints what it could not reach before: `Create speech manager...done`,
`Create sound manager...done`, `Setting languages : American`, `Create g_pFEScreenManager for skin`.

The lesson is the mirror image of GUARDRAILS rule 3: a subsystem that answers "error" is not the same
as one that is absent. Here the *absence* of audio made a thread die, and the thread's death stopped
a state machine three layers away from anything audio-related.

Answering the `SceNgs` imports the same way (the reference emulator's "audio off" semantics: report
success, do nothing, size 1) changed **nothing** - every counter identical - which is a useful
negative result: the synthesizer is not on the frontend's critical path, the output port is.

The white frame of ANOM-016 survived all of it (frames 200, 260 and 320 still mean 253.5-255.0), so
the previous session's guess that the retry storm *was* the white screen is refuted: the storm is
partly audio-driven work, and the frontend draws - it just does not end up on screen.

### What a white frame submits (ANOM-016)

Two cheap instruments turned the white-screen question from a guess into a census.

**A capture is a per-frame record list.** `W2048_CAPTURE=/tmp/cap.gxm W2048_CAPTURE_START=199
W2048_CAPTURE_FRAMES=4` on a *non-live* 300M-block run writes the frame's commands, and the file is
simple enough to read with twenty lines of Python (magic `W204`, version, first frame, page count,
command count, then pages, then records of `opcode/flags/kind/reserved`, 32 bytes of payload and an
aux blob). Frame 199 - white on screen - contains:

| opcode | meaning | count |
|---|---|---|
| 4 | `Draw` | 6 |
| 9, kind 6/7 | `SetState` program (vertex/fragment) | 11 + 11 |
| 9, other kinds | `SetState` | 55 |
| 1 | `CreateRenderTarget` | 14 |
| 10 | `SetContext` | 6 |
| 11 | `SyncSurfaceData` | 6 |

So the game draws six times per white frame: the frontend is not waiting, and the white is the
renderer's output. The census also shows two things that are *our* bookkeeping rather than the
game's: fourteen render targets created inside one frame, and a `SetContext` before each of the six
draws.

**A capture of the warning screen comes back empty** (frames 1 and 8: 0 commands), which is its own
puzzle: the screen that renders correctly emits nothing under this instrumentation, while the white
one emits 114 records. That difference is worth understanding before trusting the census as a
comparison - the capture's frame numbering starts at the first `NewFrame`, and the warning screen's
draws may all happen before it.

**The `app0:PSP2/0` experiment.** The storm of ANOM-015 is a job streaming a resource named `0`. With
an empty file placed at `build/game/data/0` the storm vanishes (31,470 failed opens -> 27) and the job
reads that file 21,394 times instead - and not one rendering counter moves (2,238 scenes / 3,368
draws / 373 frames against 2,250 / 3,412 / 375). That is the cheapest possible refutation of "the
storm is why the screen is white", and it cost one `touch`.

### Who presents which frame buffer (ANOM-016)

Three instruments in one session turned "the screen is white" into "the wrong buffer is on screen".

1. `W2048_TRACE_LIVE_FRAME=<n>` now prints each record's first four payload words as well as its
   opcode and kind. Frame 200 of a live run is six scenes: five small passes (3, 3, 6, 6, 6 vertices
   into the 960x544 RGBA16F, the 480x272 and the three 240x136 surfaces) and a **composition pass of
   288 vertices**.
2. `W2048_TRACE_SURFACES=1` prints every colour surface with the **guest buffer it names**. The
   960x544 ones are `0x92000000`, `0x921fe000` and `0x923fc000` - three frame buffers - plus the
   RGBA16F offscreen at `0x92604aa0`.
3. `W2048_TRACE_GXM=1` now also prints each scene's target buffer, which is how the two meet: the
   composition renders into `0x92000000`, and the frame the port *measures and presents* is
   `0x923fc000`, holding nothing but its clear.

The port cannot know better. The descriptor the game queues for the display carries no address
(`00000000 00000000 000003c0 00000220 00000001 81508630 ...` - the base word is zero), and the
runtime pushes its `NewFrame` record with `info_size = 0` and `context_id = 0`, so the port's
NewFrame handler builds no `DisplayFrameInfo` and the renderer presents whatever its `DisplayState`
holds. Meanwhile `sceDisplaySetFrameBuf` reads the base into `framebuf_base` in hle.c and never tells
anyone.

That is the shape of the fix: the runtime fills the `NewFrame` record's `DisplayFrameInfo` from what
it already knows (the display-queue callback data and `framebuf_base`), and the port presents the
surface whose data address matches instead of a default. Nothing about the guest's rendering needs to
change - it has been drawing the whole time.

#### The fix, and the second bug that hid it

The runtime now builds a real `DisplayFrameInfo` for every `NewFrame`: `gxm_begin_scene` remembers the
colour surface of the scene it is opening (`last_scene_data/stride/width/height`), and
`gxm_display_queue_add_entry` copies that into the record's aux - `base`, `pitch` in *pixels*,
`pixelformat` `A8B8G8R8`, `image_size`. The composition pass is the frame's last scene, so the
remembered surface is the buffer the frame was composed into. The display-entry trace prints it
(`frame base=0x92000000 ...`), cycling through the three frame buffers as the game rotates them.

The port's `present_frame` then prefers that over `resources.last_color_surface` (the surface the last
`SetContext` named, which on a white frame is the one the game *cleared*). Two details were load
bearing:

- **`pitch` is pixels, not bytes.** The renderer compares it against a colour surface's `stride_bytes`
  as `pitch * 4` and uses it as a row length for both the staging copy and the buffer-to-image copy.
  Passing the byte stride (3840) made the comparison fail, dropped every frame into the staging
  fallback, and asked the GPU to copy 3840 * 544 * 4 bytes into a buffer sized 1024 * 720 * 4 - which
  it answers with `VK_ERROR_DEVICE_LOST`.
- **The first version of the fix silently discarded its own input.** `present_frame` still carried
  `info.base = surface.data` from the old code, one line above the `if (info.base.address() == 0)`
  fallback. The runtime's base was overwritten before anything read it, so the fallback could never
  run and the port kept presenting the cleared buffer. The symptom was identical to "the runtime is
  not sending a frame": only the `frame base=` trace in the *runtime* showed the right address
  arriving. When a value seems not to arrive at its destination, trace both ends before believing
  either.

#### What the picture turned out to be

With the composed buffer presented, frames 200-300 of a live run are the **"Sony Computer
Entertainment presents"** screen, pixel-perfect through the PPM dump. Six sessions of "the frame is
uniformly white, mean 253.5" had been measuring a real screen: white background, black text, and the
mean of a mostly-white image. The readings that were *exactly* `255.0` with `100.00 % non-black` were
the only genuinely blank frames - the fades between screens. A pixel-statistic is not a picture;
convert the dump before concluding anything from a mean.

The counters are also a control: the pre-fix and post-fix runs of the same budget produce identical
numbers (67 programs, 2,250 scenes, 3,412 draws, 375 frames, 0 missing blocks). The fix changed only
which buffer reached the screen, which is what it was supposed to do.

**The blank frames are a stall, and the budget is not the reason.** A 1B-block live run dumps frames
380, 420, 500 and 600: every one is *exactly* `255.0` in all 522,240 pixels, with the frame's other
five surfaces empty. Meanwhile the counters climb the whole way (500M blocks: 3,438 scenes, 6,141
draws, 572 display callbacks, against 2,250 / 3,412 / 375 at 400M) and `sceDisplayGetVcount` is
called 25.7M times - the game is alive, pacing at 60 Hz, and drawing. So "the screen is white" has
become two different faults in two days: the wrong buffer (fixed) and now a frame whose six scenes
put nothing in the buffer that reaches the screen.

The picture from a long run is worth exactly one thing - telling "ended" from "stalled". For the
*cause*, switch to the capture and replay instruments (they can name the target of each draw and
digest each image); a 1B-block live run costs an hour and cannot name the cause.

### Who keeps asking (ANOM-015, second pass)

`W2048_TRACE_THREAD_START=1` (thread.c) prints every thread start with its argument block and every
pointer in that block as an object with its vtable, marking vtable entries that land in code. The
storm thread had resisted two earlier attempts - a stack scan (the chain is indirect, so there was no
return address) and a static xref search (the path is a field, so nothing builds it per iteration).

What the dump said: thread `0x0008000a`, name `NEW THREAD`, entry `0x813ee551`, one argument word
pointing at a heap object whose vtable slot 2 is `FUN_81258c44`. That function is a `do { } while`
poll over `FUN_8125351e(&DAT_818b2ae8, job + 0x27)`, and `FUN_8125351e` opens `job + 0x27` with flags
`0x2001` and reads 16 bytes. So the path lives in the object, and the loop is a *stream pump*, not a
retry: with the file present it opens and reads it 21,394 times instead of failing 31,443.

The lesson worth keeping: when a caller cannot be found, look for the *object* rather than the code
that might build the argument. A job thread's argument block is its job, and its vtable names the
work - two dumps and one decompile from the thread id to the line that opens the file.

And the second half: the path names `app0:PSP2/...`, and `PSP2/` is where the *app installation*
keeps its 1.68 GB `data.psarc` (`app/PCSA00015/PSP2/data.psarc`). fios.c already models that as a
mount point - `app0:PSP2/data.psarc` is mounted at `app0:PSP2/`, the prefix is dropped and the rest
is looked up in the extracted tree - so `app0:PSP2/0` resolves to `0` at the archive root, which is
why an empty file at `build/game/data/0` once silenced the storm. The archive's own file list has no
entry named `0` and no numeric names at all: what is wrong is the **name**, not where it resolves.

### The music stream, and a field that is not a field (ANOM-015, third pass)

`SoundStream::play` (`FUN_81258e12`) copies a path to `stream + 0x27` under a mutex and signals
`+0x428`, which wakes the worker above. The vtable at `0x81501034` has three slots - both destructors
and `run()` - and `play` is not virtual. The path is a **`.fft` cache file**: the frontend's music
start (`FUN_8125449e`) takes `"Data/audio/music/FEMusic/frontend_stereo.at9"`, truncates at the last
dot, appends `".fft"` and calls `play()`. A well-formed path here has no `app0:PSP2/` prefix, which is
what made it worth watching the field rather than trusting the decompilation.

`--watch <object + 0x27> 64` on a 400M-block run writes into that region from `sceFiosFHReadSync`
(caller `0x810143f5`) and from the blocks at `0x812245d8` and `0x812d9728` - stream data, not a path.
So either the object doubles as a read buffer once the file is open, or the thread's argument object
is not the one the storm opens from. The discriminating experiment is a first-change-only watch on a
four-byte window at `+0x27`.

Two instrument lessons from the same hour: `--watch` reports *every* change and gives up
("too many changes") on a busy buffer, so choose the window and the duration deliberately; and a
delegated "find the writer" answer is only half the question - the other half is whether the field
stays what the writer put there.

### What the boot looks like, and why it matters (2026-10-19, from the user)

The game's own sequence, in order:

1. epilepsy warning
2. Sony logo, "Sony presents" - white background
3. Studio Liverpool logo - white background. Steps 2 and 3 take about ten seconds together
4. the opening video, about **1 m 35 s**, full-screen and colourful
5. auto-save disclaimer - white background
6. "press any button to start" - white background

Two things follow that the earlier sessions could only guess at.

**The "blank white" frames are steps 2-3, not an error state in themselves.** Both are white
backgrounds; the difference between "right" and "wrong" is whether the logo is drawn on them. The
run presents white from about frame 320 (5.3 s of guest time) onward - inside the ten seconds steps 2
and 3 occupy - so the question is whether the second logo is missing or the transition has stalled.

**And step 4 is a hard dependency nobody had costed.** The menu cannot be reached without playing a
95-second video, and this runtime answers *nothing* of `SceMp4` (19 imports) or `SceVideodec` (9) (all of them
return -1). Neither library had ever been *called* in any run to date - the unimplemented-import
lists at 400M and 500M blocks do not mention them - which is itself evidence that the game has not
yet reached step 4.

**Guest-time calibration** (useful for every future budget choice): 500M blocks was 28 virtual
seconds at the end of the run, so about 18M blocks per guest second. The boot above is roughly 115 s
of guest time, i.e. **~2 billion blocks** to reach "press any button". A live run does about 1B
blocks in 55 minutes, so a full boot with video is a two-hour live run - and without a video
implementation it is unbounded, unless the game treats the failed decode as "skip".

**What ffmpeg is for, precisely:** `Vita3K/vita3k/codec/` decodes with libavcodec (H.264, MJPEG,
AAC, MP3; ATRAC9 is Vita3K's own) and `codec/src/player.cpp` demuxes with libavformat - that file is
`SceAvPlayer`'s backend. The renderer port links only `libswscale` and `libavutil` (its
YUV-to-RGBA path), so the codec layer is not in this build.

**How the intro actually plays** (the user confirms Vita3K plays it, and the code agrees):
`sceAvcdecDecode(decoder, SceAvcdecAu *au, SceAvcdecArrayPicture *pictures)` takes one H.264
**access unit** - an elementary-stream frame with no file handle anywhere in the signature. So the
game demuxes the MP4 itself, in guest code this project already recompiles, and all the runtime has
to provide is the decoder: `SceVideodec`. Vita3K implements precisely that side (619 lines over
`codec/src/h264.cpp` and libavcodec), and its `SceMp4` module - 74 lines, all `UNIMPLEMENTED()` -
never matters for this game even though the imports are there. Imports are not calls.

So the video work is a decoder port plus a link against libavcodec, not a demuxer to write.

### The replay's deadlock, and what a stack sample is worth (ANOM-017)

The replay tool hung on a captured frontend frame for a whole session, and two explanations were
written down before the right one: "1.3 s per command" (there was no such rate) and "the pass exceeds
25 minutes" (it never finished at all). A single `gdb` stack sample ended it: the main thread sat in
`Queue<CommandList>::push`, every other thread idled inside lavapipe.

The tool is the producer *and* the consumer of the renderer's command queue, and the queue holds 30
lists (`maxPendingCount_`, set in the renderer's context creation because the emulator has a separate
render thread). One list - the `WaitSyncObject` at command 202, carrying this runtime's fabricated
sync object - never became `is_cmd_ready`, so nothing behind it drained, and the 31st push blocked
with no consumer left.

Two lessons. First, a *plausible rate* is as dangerous as a plausible value: a run that prints
nothing for ten minutes produced "1.3 s per command" from the 232 commands that did complete, and that
number was then used to size timeouts. An instrument that shows the *queue* (or any monotone depth)
answers "stuck" where timing answers "slow". Second, `gdb`/`perf` were missing on this machine, and
that absence shaped two sessions of guessing; installing gdb was worth more than any instrument added
in that time.

### The boot screen hierarchy (`Definition.xml`, `Bootup_Definition_US.xml`, `Intro_Definition_US.xml`)

Static inspection of `build/game/data/plugins/frontend/NEWGUI/` explains the entire post-SCE sequence:

1. `Definition.xml` embeds `Bootup_Definition.xml` and `Intro_Definition.xml` with `localised="true"`,
   which loads `Bootup_Definition_US.xml` and `Intro_Definition_US.xml`.
2. **Screen `Boot Connect`** (`Bootup_Definition_US.xml`):
   ```xml
   <Screen name="Boot Connect">
     <Image enabletransition="0.2" disableTransition="0.2">
       <Values x="0" y="0" width="960" height="544" Color="0xffffffff"></Values>
     </Image>
     <UnityConBasic>
       <Connection checkNP="true" allowFailure="true" lan="false"></Connection>
       <MoveTo success="Boot Studio Logo" failure="Boot Studio Logo"></MoveTo>
     </UnityConBasic>
   </Screen>
   ```
   This is the flat white screen after the SCE screen: a 960x544 white quad (`0xffffffff`), hosting
   `<UnityConBasic>` with `<MoveTo success="Boot Studio Logo" failure="Boot Studio Logo">`. The game sits
   in this screen waiting for `UnityConBasic` to signal completion.
3. **Screen `Boot Studio Logo`** (`Intro_Definition_US.xml`):
   ```xml
   <Screen name="Boot Studio Logo">
     <BootFlowCanvas><Values BootFlowStart="true"></Values></BootFlowCanvas>
     <Image enabletransition="0.2" disableTransition="0.2">
       <Values x="480" y="272" width="960" height="128" Centred="true"
               Color="0xffffffff" src="Data\FE\Images\StudioLogo.gtf"></Values>
     </Image>
     <Redirect name="Redirect" delay="4.0"><Default goto="Boot Intro Movie"></Default></Redirect>
     <Redirect name="Redirectbutton"><Values backward="none" forward="cross"></Values>
       <Default goto="Boot Intro Movie"></Default></Redirect>
   </Screen>
   ```
   `Boot Studio Logo` displays the Studio Liverpool logo card (B6 verified) and carries
   `BootFlowStart="true"`, which is the trigger for the music start `FUN_8125449e`.
4. **Screen `Boot Intro Movie`** (`Intro_Definition_US.xml`):
   Contains `<Movie name="LogoMovie" src="data/Videos/intro.mp4">` and `<Redirect name="AutoRedirect"
   StartEnabled="false"><Default goto="Load Save Bootup"></Default></Redirect>`.
5. **Screen `Load Save Bootup` & `TitleScreen`**:
   `Load Save Bootup` shows the autosave disclaimer (`VITA_AUTO_MSG`) and redirects to `TitleScreen`,
   which loads `Data\FE\NewImages\Title_Screen.gtf` and waits for `BOOT_PRESS_ANY` to redirect to
   `GameModeChoice`.

This resolves the relationship between ANOM-015, ANOM-018, and the music start:
- The flat white frame after SCE is not a rendering defect; it is screen `Boot Connect`.
- `UnityConBasic` never signals completion, so `MoveTo` never executes.
- `Boot Studio Logo` is never entered, so `BootFlowStart="true"` never fires, `FUN_8125449e` runs 0
  blocks, and the SoundStream at `stream + 0x27` remains uninitialized garbage (`app0:PSP2/0`).

## The observed call graph (`W2048_TRACE_CALLGRAPH`)

`W2048_TRACE_CALLGRAPH=<path>` records the function-to-function transitions a run actually makes
and writes them as CSV when the run ends. Its reason to exist is the one edge class no static
analysis can resolve: a `blx rN` (or `ldr ip, [r1, #imm]; blx ip`) call has its callee in a
register, so `tools/build_callgraph.py` can only write `indirect_call` with no target. At run time
the callee is simply the next block's PC.

**The join.** An edge is keyed on the block pc it leaves and the entry it arrives at, and the static
graph emits one row per block at that block's pc, so `(site_pc, target_addr)` names the same edge on
both sides. `tools/build_callgraph.py --dynamic [CSV]` therefore merges by key, not by name:

- an observed edge the static graph has gets its `dynamic_count` (it was taken that many times);
- a static `indirect_call` row is given the target the run landed on and becomes `dynamic_call`; a
  second target at the same site is a second row (one call site, several virtual methods);
- a call from a block no census function claims becomes a `dynamic_call` row of its own. The static
  graph emits no edges at all for those blocks - 13.6 % of the walk - so this is the only way they
  enter the graph.

**The `kind` in the CSV is a hint, and it is measured rather than trusted.** The runtime labels a
transition `call` when the block wrote r14 to an in-image Thumb address and did not go there,
`tail_or_branch` otherwise. On this image that is close but not exact: r14 is also a general
register (`mov lr, r11` appears in ordinary code, `implausible lr` counts those), and a return is
often `pop {pc}`, which leaves r14 alone. The merge re-labels from the site block's terminal, and
the 20M-block `01.04` trace agrees with the static graph on 17,006 of 17,024 matched call sites;
the rest are returns and indirect branches. (An earlier attempt to make the runtime the authority -
a shadow return-address stack pushed from r14 - is why the hint is not trusted.)

**Cost.** One integer test per block when the switch is off. Measured on 3M blocks: 0.44 s off,
0.46 s on, with the guest's own counters byte-identical (20M blocks: 396,191,001 IR instructions,
409,337 imports, 0 missing blocks, both ways).

**20M-block `01.04` boot measurement** (a run artifact, not in this repo):

| measure | value |
|---|---|
| observed (site, target) pairs | 38,420 |
| call / tail_or_branch edges | 35,354 / 3,066 |
| call edges landing on a census entry | 34,988 (99.0 %) |
| call sites with more than one target | 150 (largest: `0x812ed96c` in the loader, 678) |
| static `indirect_call` rows the run resolved | 94 (4,859 more lie past the 20M frontier) |
| `dynamic_call` rows added from outside blocks | 16,594 |
| functions with `executed_calls > 0` | 798 |

The 678 targets at one site are `FUN_812ed860`'s `blx` into the module's own pointer table: the
loader calls every entry of it, which is the same table the walk seeds as `table_roots`.

## The hybrid dispatcher (`W2048_FN_DISPATCH=1`)

`src/recompiler/emit_fn_c.py` can emit a guest function as *one* C function -
`u64 guest_fn_<entry>(GuestCtx* c, u64 entry_loc)` - whose interior branches are `goto`s, plus
`guest_fn_table.c`, an index from every block location those functions own to its function. The
Makefile builds a batch of them beside the lifted blocks; `W2048_FN_DISPATCH=1` runs them.

**Why one binary and a run-time switch.** The block-by-block path is the reference: it is what
every other instrument in this project assumes, and it is what a run gets unless it asks. A second
shape is worth having only if it can be *compared* against the first on the same binary, which is
also how the two bugs below were found.

**The batch (`--acyclic-batch --include-cyclic`).** *Every* function in the call graph - cycles,
indirect callers and functions that can block included: 38,064 functions, 300,236 block locations
(100 % of the walk), 7.17 M lines, 287 MB, compiled at `-O2 -ffp-contract=off` in 24 units. Nothing
is left out, and the two shapes are still mixed freely (a location the batch does not hold is
dispatched block by block). A static cycle is safe because the emitter refuses an edge whose callee
can reach its caller, per call site; an *indirect* call cannot be refused statically, so
`hle_call_indirect` bounds it at run time with `c->fn_depth` (`IR_FN_DEPTH_MAX` = 32).

The batch was grown in three steps, each gated on a measurement rather than an argument.
`callgraph-6` shipped `--max-leaf-depth 2 --non-yielding-only` (27,007 functions, 29.0 % of executed
blocks, 9.6 % faster) because a function that can block exercises `c->yielded`, a path no run had
taken. `callgraph-8` counted it: the yield path fires **10,946 times per 20M blocks** and leaves the
counters identical, so the filter came off - 81.6 % coverage, 47.8 % faster. `callgraph-9` then
added the remaining 2,882 cyclic functions **and** chained the indirect call, which turned out to be
the half that mattered: coverage 88.4 %, average chain length 38 -> **300 blocks**, 53.7 % faster.

**Four invariants the block dispatcher gets for free, and how the chain keeps them.** The
acceptance for all four is one number: byte-identical stderr from a 20M-block boot.

| the dispatcher does | the chain does |
|---|---|
| `blocks_run++` per block | `c->blocks_run += 1` at the top of every emitted block |
| checks the budget and the slice between blocks | `ir_chain_full(c)` at the top of every block: returns *that block's own location*, so the stop lands on the same block instead of a few past it. Checking only on back edges is not enough - a straight-line run steps over the boundary |
| counts an import stub as one block of the budget but not of a thread's block count | `c->import_blocks` (the global budget counts both, a thread's `blocks_run` counts only lifted blocks: a 20M-block baseline's per-thread counts sum to 19,590,663, the 409,337 imports making up the rest) |
| stops *between* the block that calls an import and the stub that answers it | `ir_chain_full` before `hle_call_import`, returning the stub's location |
| schedules after an import that blocked or yielded | `hle_call_import` sets `c->yielded` when the thread is no longer `RUNNING`, and every call continuation checks it before taking the return location |
| dispatches an indirect call (`blx rN`) from the PC | `hle_call_indirect` runs the callee named by `c->r[15]` *inside the same chain* - import stub, emitted function, or hand the location back - and the call site's continuation is the `PushRSB` return location. Bounded by `c->fn_depth < IR_FN_DEPTH_MAX` (32), because no static check can refuse an indirect cycle. Without it every virtual call ended the chain: average chain length was 38 blocks, and is 300 with it |

`hle_call_import` is the dispatcher's own import path moved into a function - the same
`calls++`/`first_caller`/`imports_called`/`imports_by_hle`/`r0`/`r15`/`t` accounting - with
`c->import_blocks` standing in for `blocks_run`. Those three counters are file-statics for that
reason.

**What it refuses.** The switch is off (with one line saying so) whenever a run asks for something
that inspects the run one block at a time: `--trace-mode`/`--trace-blocks`, `W2048_WATCH`, a
snapshot, `W2048_TRACE_HOT`, `W2048_TRACE_CALLGRAPH`, an import trace, `--halt`, or survey mode. A
chain also never steps over the million-block progress print or a `--trace-time` boundary.

**The hang detector works in both shapes, at chain granularity.** `main.c` samples one address per
dispatch into a per-thread ring and reads the ring when it turns over: no more than four distinct
addresses in 32 samples, and the whole architectural state at the turn already recorded, means the
thread cannot leave (`docs/notes/walk-convergence.md`). A chain runs hundreds of blocks between two
dispatches, so it contributes two samples - its entry (weight 1) and its exit (weight
`ran + imports - 1`) - and `spin_sample` adds the *weight* to `spin[].blocks` instead of one per
sample, which keeps `spin_limit` meaning blocks in both shapes. A patched-entry image whose entry is
the lifted self-loop at `0x812e554a` reports `STUCK` at 95 blocks on the block path and at 100,070
on the fn path: the same verdict, one chain (`W2048_FN_CHAIN`, 4096) later, because a chain cannot
be interrupted to ask.

**`W2048_TRACE_FN=1`** also reports import stubs answered inside chains and how many chains were
unwound by a yield - the two numbers that say whether the yield path is being exercised at all.

**`W2048_FN_LIMIT=<hex>`** chains only into functions entered below that address, which is how a
divergence is bisected: the lowest limit at which the counters stop matching names the function.
**`W2048_FN_CHAIN=<n>`** caps a chain (default 4096), which separates per-chain overhead from
per-block cost. **`W2048_TRACE_FN=1`** reports the batch size, the chain count and, with
`W2048_TRACE_FN_FROM/TO`, a window of `chain at <block>: <in>-><out> ran=.. imports=..` lines.

**Measurement** (20M-block `01.04` boot, `--spin-limit 0 --quiet`, min of 4 runs, same binary):

| shape | best | vs block path |
|---|---|---|
| block-by-block | 1.13 s | - |
| Batch 1 (`leaf_depth == 0`, 7,548 functions, 23,339 blocks, 20.0 % of executed blocks) | 1.05 s | -6 % |
| Batch 1+2 (`leaf_depth <= 2`, no yielding, 27,007 functions, 81,824 blocks, 29.0 %) | 0.98-1.03 s | -10 % |
| every acyclic function (35,182 functions, 221,967 blocks, 81.6 %, 429,377 chains) | 0.59 s | -48 % |
| **every function, indirect calls chained** (38,064 / 300,236 blocks, 88.4 %, 58,812 chains, 300 blocks each) | **0.50 s** | **-54 %** |

All three produce byte-identical stderr (`diff -u` empty): 20,000,000 blocks, 396,191,001 IR
instructions, 409,337 imports, 0 missing blocks, same final PC and the same per-thread counts.

**The saving grows with the run, because a chain does.** Same binary on the 200M-block boot
(min of 3, `--spin-limit 0 --quiet`):

| budget | block path | `W2048_FN_DISPATCH=1` | |
|---|---|---|---|
| 20M blocks | 1.08 s | 0.49 s | **2.24x** |
| 200M blocks | 8.08 s | 1.21 s | **6.7x** |

Both `diff -u` empty. Over the first 20M the batch answers 58,812 chains averaging 300 blocks
(88.4 % of blocks, 338,946 import stubs, 11,172 chains unwound on a yield) - that window is the
loader - and over the whole 200M it is 398,264 chains averaging 496 blocks, 98.8 % of blocks,
3,557,718 import stubs and 12,981 unwound. Past the loader the run is a handful of long guest
loops, which is the shape this emission is for.

#### The budget edge: compare the two paths at `--slice 0` (task 5b, 2026-11-06)

"Byte-identical stderr" above held when the hoisted budget check (`FN_HOIST_BUDGET=1`, the default) did
not exist or the run was short. With it, `tools/perf_bench.sh equiv` found the block path stopping at
exactly 20,000,000 blocks and the fn path at 20,000,001. The cause: the hoisted check tests the limit
only at function entries and loop headers, so a chain ends up to **16 blocks late** (observed 0-8), and
the dispatcher then re-arms `slice_started = blocks_run`, which moves every later slice boundary.
At the default slice (100,000 blocks) the two paths agree except for the edge lines up to about 148M
blocks; from 149M they diverge for real (an import and a deadline at 149M, -4 imports and a 2 ms clock
offset at 150M, 503 vs 505 frames and different thread states at 200M). This is a schedule shift caused
by the hoisting, not a semantic divergence: with `--slice 0` the paths are identical at 20, 50, 100, 150,
200, 300 and 500M blocks, apart from the edge fields.

Rules for comparing the paths: use `--slice 0` (G3 does), normalise only the fields the edge perturbs
(`blocks run`, `IR instructions`, `final pc`, the running thread's block count and pc, every `now=`),
and bound the overshoot (block path 0, fn path 0..16). To compare at the default slice exactly, build with
`make FN_HOIST_BUDGET=0`.

**G4b (`perf_bench.sh race-offline --baseline`) normalises what an overlay changes.** An overlay legitimately
alters the dispatcher statistics (fewer `guest_fn_*` chains, e.g. 42.5 M -> 29.7 M for the 813bac40 overlay) and
the overlay table (a new row, `calls`/`delegated` counts). The baseline comparison therefore drops, on both sides,
the `function chains` line, the `overlays` summary line and every `  overlay 0x...` row; `blocks run`, `IR
instructions`, imports called and every guest-visible line stay strict. Checked on the task 26-1 logs
(`<scratch>/perf-bench/t26-g4b-base` vs `t26-g4b-final`): identical after the normalisation, DIFFERENT before it.

#### Dead flag writes (`--elide-dead-flags`, `FN_ELIDE=1` by default)

Thumb-2 sets NZCV on nearly every data-processing instruction, so two arithmetic instructions in a
row leave the first flag set with no reader. A per-block forward scan drops a `SetCpsrNZCV` /
`SetCpsrNZCVRaw` / `SetCpsrNZC` whose bits a **later write in the same block** covers completely,
with no `GetCpsr`/`GetCFlag`/`CarryFromCpsr` in between. Two properties matter:

- the last flag write of a block is never elided (elision needs a later write in the same block), so
  the flags its terminal reads are untouched - and so are the flags read by a condition dynarmic
  keeps outside the instruction list (rule 35);
- the accounting is `remaining &= ~mask(later)`, not "the later write wins", because `SetCpsrNZ`
  and `SetCpsrNZC` carry the bits they do not name over from the current value.

The dump's `uses` is a static count, so the pass also walks the argument graph and drops the
orphaned flag query (`GetNZCVFromOp`) and the values feeding it, staying inside flag opcodes so a
non-flag value with no reader is left to the compiler. Image-wide: **126,093 of 395,998 `SetCpsr*`
writes** (31.8 %) and 129,664 queries go, in 79,255 of 300,236 blocks; the batch shrinks from
7,168,493 to 6,807,720 lines (-5.0 %, 287 MB -> 273 MB) and the 200M fn-path run from 1.35 s (one
run, before) to 1.21 s (min of 3, after), the two being different builds of the batch. The block-by-block emission does not take it: that shape is the differential's reference.

**The first version of this shape was 17 % slower, and the reason was not the shape.** A chain
length sweep (`W2048_FN_CHAIN` = 1/8/64/512/4096 -> 1.50/1.32/1.30/1.29/1.29 s) put the cost per
*chain*, and `W2048_FN_LIMIT=81000000` (batch linked, nothing chained) was as fast as the block
path, which ruled out code footprint. `guest_fn_lookup` was a binary search over 81,824 rows: ~17
scattered probes per chain where the block dispatcher pays one hash per *block*. A direct-mapped
4,096-entry cache over the same key - negative answers cached too, since "not in the batch" is the
common case - is the whole of the difference (1.31 s -> 1.06 s on Batch 1).

**Two bugs the differential found, both of which only running could find:**

- **`--fold-temps` was unsound.** `GetNZCVFromOp i5` does not read `i5`; it re-renders `i5`'s
  *operands* at the flag query's own position (`emit_c.Emitter.flag_expression`). A value folded
  into one of those operands is therefore emitted twice, and the second copy can sit after a
  `SetRegister` that overwrote it. Block `0x812e3a8a` of `FUN_812e3a70` re-read its loop counter
  after decrementing it, so the loop ran a third of its iterations - and nothing else in the run
  looked wrong, because the counters it moved were only ever compared against themselves. The
  fix (`FnEmitter.reread_values`) refuses to fold any value a flag query re-reads. It was found by
  comparing the *per-block* `instructions_run` sums of the two shapes (`--trace-time 1`) and then
  the block-location sequences at the first differing index.
- **A block's budget check has to be at the block, not at its branches.** The first version checked
  only on back edges, so a chain could run several blocks past the boundary; the run then stopped on
  a different block than the block path did, and every counter after that shifted.

#### Semantic overlays: hand-written C for one function, swapped in by the linker

Phase 2 replaces the mechanical emission of a function with readable C that says what it means,
one function at a time (`src/overlays/`, contract in `src/overlays/overlays.h`). The hook is
the **linker**, not the dispatcher:

- the emitter gives every function `__attribute__((weak)) u64 guest_fn_<entry>` plus
  `u64 guest_fn_gen_<entry> __attribute__((weak, alias("guest_fn_<entry>")))` - a second *name* for
  the same code, which costs a symbol-table entry and no instructions;
- an overlay defines `guest_fn_<entry>` **strong**, so it wins at link time for the dispatcher's
  table, for every direct call inside another emitted function and for every indirect call that
  lands on it. `nm` shows `T guest_fn_812e5824` (overlaid) and `W` at the *same* address for both
  names of a function with no overlay;
- the strong definition is a six-line wrapper that reads `W2048_OVERLAY_LIMIT`, so which overlays
  are live is a **run-time** decision (`0` = none, default = all) and a bisect is a run rather than
  a rebuild. When the limit says no, it calls `guest_fn_gen_<entry>`, the mechanical body.

`src/overlays/overlays.c` holds the table (entry address, name, block count, counters) that
`W2048_TRACE_FN=1` prints, one line per entry with its count even when zero - a registered overlay
that has not run yet will first run on some later screen.

**A dispatcher-side hook only sees the dispatches.** The first version put the overlay lookup in
`fn_lookup`, and a 20M-block run made **three** overlay calls: a chained call is emitted as a
*direct* call to `guest_fn_<entry>`, so 92,948 executions of the heap lock never went near the
dispatcher (the same shape as GUARDRAILS rule 25 - ask which paths reach the hook before believing
it covers an interface). The link-time hook covers all of them, and costs nothing when no overlay
is linked.

**The budget check inside an overlay must be per block.** An import stub spends a unit of
`block_limit` as well, so "room for two blocks" at the entry is not room for the function: at a
chain boundary the second block still ran, one block past where the mechanical shape stopped, which
moved a block from one thread to another and changed the run's instruction total by 18. Each block
therefore repeats the emission's own test (`if (ir_chain_full(c)) return <that block>`), and the
dispatcher continues from the block the overlay handed back. The two overlays that exist are
`FUN_812e5824`/`FUN_812e5832` (the heap's lwmutex pair, 92,948 executions each in a 20M-block
boot): 185,900 semantic calls and 7 delegations, `diff -u` empty, and the fn-path time unchanged
(0.48 s with them off or on).

Wave B1 added 19 more in
`sdk_containers.c` (private companion repo, PRIVATE_DIR) - the hot leaves, the forwarding thunks, the small containers and
two GXM state helpers the loader touches - for **342,971 semantic calls and 40 delegations** over the
same budget, still `diff -u` empty. Two things that wave established: `fn_hash` groups are worth
computing before writing anything (one thunk shape has **94** members, so a shape is worth more than
a function), and the gate earns its keep on *flags* - an overlay that skipped a `subs` in a clamp
block took the wrong branch and deadlocked the boot at 5.4M blocks, which is a bug no amount of
reading the C would have shown.

Wave B2 (`callgraph-14-phase2-gxm-render`) shows the limit of that method: the GXM/display wrapper
layer is 142 functions, 29 of them executed, and 15-105 blocks each - every one a reading plus a
transcription, so the wave overlaid one (`FUN_812f5fe8`, `sceGxmCreateContext`) and left the rest as
a named queue with a reading of the two that matter (`FUN_812f59b2`, the display-queue flip, and
`FUN_81036a4e`, the frame tick; B2b later landed the tick). Its other contribution is a warning with a receipt: a first
transcription of `FUN_81036a4e` *looked* complete, had an inverted null-test, and was removed rather
than shipped - the gate is what says an overlay is right, and an overlay the gate never executes is
only a transcription.

Wave B2b landed that frame tick,
`FUN_81036a4e` (15 blocks, 248 instructions, `frame tick + depth`): the per-frame clock update
(`*(0x8151c5c4)`, tick constant `0x81036b18`), the flush/present pair, and the two depth-state
imports, in 369 calls by 200M in the fn shape with 183 of them interior entries the overlay
delegates. Two traps, both worth keeping:

- **A 20M gate can compare nothing at all.** This function first runs at block ~145.6M, so the 20M
  `diff -u` is empty because the overlay is never entered - the row reads `calls 0`. Read the
  counter before believing a parity result; the gate that means something is 200M with `--slice 0`,
  and it is where every other overlay is exercised too. The same wave found six of the nine
  addresses the brief named are not functions in this image at all (RESULT.md has the table), which
  is the other half of the same lesson: check the address against the dump before reading code.
- **A call block ends with a `goto`, it does not fall through.** The emission's call blocks finish
  with `if (next == 0 && ...) goto <successor>; return next;`, so a transcription that lays the
  blocks out in address order and lets them fall through runs the *next address's* block after a
  call that was supposed to rejoin further on. The first version did that on two paths - each ran
  the following flush block twice - and surfaced at 200M as 8,445 fewer IR instructions, four fewer
  imports and a different final pc. Keep every rejoin an explicit `goto`, and keep the writes the
  mechanical block makes to guest IR state even when this function does not read them back
  (`c->check_bit` here).

Wave B3 (`callgraph-15-phase2-frontend`, `fe_engine.c` (private companion repo, PRIVATE_DIR)) is the executed
`Game_W2048`/`WWS_SDK` set: 33 functions, 22 of them single blocks. 18 are overlaid - the 16
one-block registration stubs (a screen or a game mode announcing itself to the frontend, one table
plus one shared body) and the two constructors `0x8106476a` and `0x810654b8` - and one more, the
screen registry `0x810646d6`, is transcribed and readable but **not linked**, because it fails the
gate (ANOM-030).

Two findings worth more than the overlays:

- **The acceptance run does not enter any of them.** `W2048_TRACE_FN=1` reads `calls 0` for every
  B3 row at 20M, 200M and 600M *with the default slice*, while `W2048_TRACE_BLOCK=810646d6` puts the
  first entry at block 1,181,943: the code runs, but never as a function. The chain branch clamps
  `chain` to 0 once `blocks_run >= slice_started + thread_slice`, and `slice_started` is only
  re-armed when a *thread switch* happens - so a thread that keeps running after its slice expired
  stays on the block path indefinitely, and the frontend's registration burst (152 calls in a
  12,000-block window) sits inside such a stretch. `--slice 0` removes the clamp and every overlay
  is entered and gated (20M and 600M, `diff -u` empty; 40 registered, 1,357,235 semantic calls,
  36 delegated).
- **A definition is not live until it is linked.** The first version of `fe_engine.c` defined
  `overlay_fn_<entry>` and registered the rows, but had no `OV_HOOK` naming `guest_fn_<entry>`.
  `nm` still showed the weak mechanical symbol winning, every counter stayed 0, and the gate was
  empty *because nothing had changed*. The counter is the only proof an overlay ran; a row reading
  `calls 0` means the differential compared nothing (GUARDRAILS rule 49).

Wave B3b added the three remaining
executed functions of the `Frontend/General/Screen.*` group: the `FEScreen` constructor *and* its
registration in the screen table (`0x8106778c`, 7 blocks - it walks `0x816c8ecc`, 8-byte entries
`{name, screen}` terminated by a null name, with `strcasecmp` and the one-shot latch
`DAT_8151cda8`), the thunk every registration goes through (`0x81067850`, 2 blocks) and a guarded
vtable refresh (`0x81066c1c`, 5 blocks). **45 overlays**, 2,596,971 semantic calls and 917
delegations at 250M with `--slice 0`, `diff -u` empty. Two things worth keeping:

- **The brief's list was stale in a way only the census shows.** Two of the four items were already
  live overlays from wave B3 and two addresses were not function entries at all
  (`0x81066558` is a block inside `FUN_8106651e`; `0x810664ac` has no record). The census
  (`executed_calls`, `block_count`) plus `build/ir-eboot.txt` answer "does this exist, is it a
  function, did it run" in a minute, and no reading of code should start before that.
- **A mechanical extraction is the right way to ship a body you have no reading for.** These three
  are field-by-field constructors; the value is the *addresses and offsets named*, not a new
  reading, so the bodies were generated from the emission with the `movw`/`movt` pairs merged
  arithmetically (`blocks_run` -> `ov_block`, nothing else touched). ANOM-030 was two hand-copied
  constants; a script cannot make that mistake, and the gate still decides whether the result is
  right.
- `0x81066c1c` reads **0 calls at 20M and 2 at 250M**: a row that is zero at the 20M gate is not
  evidence of anything (rule 53), and the wave had to be gated at 250M to validate it at all.

**An overlay must guard the import stub, and a transcription is not an optimisation.** Two results
from the investigation log (private):

- The emission checks `ir_chain_full(c)` before **every** import stub, because a stub spends a unit of
  the budget itself. Two wave-B1 overlays omitted that check; at 20M the run was byte-identical, at
  200M it differed by 326,429 IR instructions (ANOM-035). The gate that catches this is a large one,
  and `W2048_OVERLAY_LIMIT` bisecting names the row directly.
- Transcribing the *hottest* loader function (`FUN_812e3bd8`, the heap's block-list walk, 30.8% of the
  loading phase) into an overlay measured **no change** (446-453 ms vs 435-489 ms at 100M). The
  mechanical function is already `-O2` C with the same statements, so a faithful copy cannot be
  faster; the win has to come from code that differs, which changes `blocks_run`/`instructions_run`
  and belongs behind a `W2048_FAST_LOAD`-style switch. The profile (`W2048_TRACE_HOT=40`) and the
  dispatch shape (6.7x, fn vs block at 100M) are in docs/notes/performance.md.

**A slice that ends must re-arm, and an import that models no time spins.** Two runtime fixes in
A startup fix removed the fn dispatcher's stall and the audio
thread's spin (ANOM-034):

- `slice_started` was re-armed only when the scheduler switched threads. The boot has one runnable
  thread for its first ~180M blocks, so its first slice never ended as far as the code was concerned:
  `blocks_run >= slice_started + thread_slice` stayed true, `chain` was pinned at 0 on every block,
  and the whole boot ran the block path with a `guest_thread_schedule()` per block. Re-arming on
  *every* slice end gives 37,026 chains covering 100% of a 20M run, 196,401 overlay calls, and
  239,258,427 IR instructions - identical to the block shape - with the default slice.
- `hle_audio_out_output` returned instantly; the audio thread then owned the CPU (211M of a 400M
  budget, 1.8B of 2B). It now spends `length * 1e6 / frequency` in `guest_thread_delay`, which costs
  no wall time. The main thread goes from a frozen 180,193,356 blocks to 261,742,311 at 400M and
  1,179,082,762 at 2B.
- What that bought on the live path: 200M blocks in **3 s** and 2,000M in **23 s** (task 17 measured
  10 m 31 s for 400M), with **14,061 frames presented** instead of 0 - but every frame is still
  0.00% non-black, because the sink never receives a program state. That half is ANOM-031, and the
  black screen therefore has two independent causes.

**The two shapes agree at 20M and diverge at 400M in *guest progress*, not just in speed.** A
fn-shape run (`W2048_FN_DISPATCH=1 --slice 0 --spin-limit 0`) stalls the main thread at exactly
180,193,356 blocks: 400M and 2,000M budgets end in the same state, with `audio_out_thread` holding
211M of the 400M and 1,800M of the 2,000M budget, while the block shape on 400M has the main thread
at 237,238,196 and still moving (ANOM-034). Two consequences for how overlays are gated: an empty
`diff -u` above ~180M in the fn shape compares a *stalled* run, so the 20M gate and the block shape
are what carry the parity claim; and a function that only runs on a title screen can never be
reached in the fn shape, which is why `src/overlays/anom026_mesh.c` stays a reading - its family
logs zero executions at 400M and at 2B.

**How to tell the two shapes apart when they disagree.** `--trace-time 1` makes the per-block clock
print; with `W2048_FN_LIMIT` bisecting to a single function and `W2048_TRACE_FN` printing that
function's chains, the first divergent block index is a minute of work. Compare *both* the sums
(instructions) and the sequences (locations): a sum that matches while the sequence does not means
the same number of instructions in a different shape.

## E1: dispatcher round-trips of the function batch, and `FN_RECURSE` (2026-11-07)

Layer: our runtime and emitter, measured here (reference profile, `--rand-seed 43 --attract-timeout 5`
attract race). Full numbers and the per-hop census: private investigation log;
summary in docs/notes/performance.md "E1".

**The census** (`W2048_TRACE_HOPS=1`, reference profile only; `W2048_TRACE_HOPS_FROM=<blocks>` and
`W2048_TRACE_HOPS_FROM_FRAME=<n>` open the window, `W2048_TRACE_HOPS_OUT=<file>` names the dump, written
once at the end of the run; `W2048_TRACE_THREADS_AT=1` adds `[block N from T]` to `--trace-threads`
lines). One row per chain end the dispatcher sees: entered pc, next pc (the returned call target, or r15
for `return 0`), r14, flags (yielded / chain full / returned 0), count, blocks. The classifier is
it reuses `emit_fn_c.py`'s own rules for which call
sites are left as dispatches, so "self-recursion" and "cycle" mean exactly what the emitter means.
In the live headless race (frames 2000..6699, 4,699 display frames) the batch took **8,963 chain starts
per frame** (42.1 M); self-recursion call + return were 72.5 %, call-graph cycles 3.8 %, tail/cross-function
jumps 2.8 %, indirect 3.5 %, import/yield 0.1 %, chain-bound 0.9 %. Dispatcher symbols in a live race
`perf`: `main` 1.0 %, `spin_sample` 0.7 %, `fn_lookup` 0.7 %, `guest_fn_lookup` 0.1 % of all samples
(2.6 %; guest code is 41 %, so ~6 % of guest time), i.e. about 40-45 ns per hop.

**Why the emitter refused these calls** (`emit_guest_call`, the docstring's "Recursion is not inlined"):
a guest recursion turned into a C recursion could grow the host stack without bound. Findings that
bound it: the batch runs on the main host stack or on a 256 KiB fiber stack (thread.c
`FIBER_STACK_BYTES`); there is no `longjmp`/`setjmp` in the runtime (a chain always unwinds by
returning, so `c->fn_depth` cannot leak); yields unwind by returning (`c->yielded`). The deepest
`guest_fn_gen_*` frame among the 177 self-recursive and 39 cycle functions is 384 bytes (prologue
`push`es + `sub rsp`, from `objdump`), so the existing `IR_FN_DEPTH_MAX` = 32 bounds the recursion at
about 12 KiB on top of the acyclic depth a chain already nests. `fn_depth` is shared with indirect
calls (`hle_call_indirect`): an indirect call inside a recursion hits the cap earlier, which only
costs speed (the cap hands the target to the dispatcher).

**`FN_RECURSE=1|2`** (Makefile; `emit_fn_c.py --recurse N`; key and stamp suffix `-rc<N>` only when on,
so `FN_RECURSE=0` is byte-identical C, checked with `perf_bench.sh gencheck`). 1 = direct
self-recursion, 2 = also calls whose callee can reach the caller. The call becomes

```
if (c->fn_depth < IR_FN_DEPTH_MAX) {
    c->fn_depth++; const u64 next = guest_fn_X(c, target); c->fn_depth--;
    if (next == 0 && !c->yielded && r15 == ret && t == t) {
        if (ir_chain_full(c)) { return ret_loc; }  goto loc_ret;
    }
    return next;
}
return target;                    /* past the cap: the dispatcher, as before */
```

The `ir_chain_full` before the continuation reproduces the entry check the dispatcher round-trip
would have run at the return location. Unit test: src/recompiler/tests/test_recurse.py.

**What it does not keep exact.** With the default 100,000-block slice the strict G4b comparison fails
(first difference: the main -> Render thread switch at block 198,901,705 instead of 198,901,706).
Reason: an outer frame (the caller of the outermost recursive frame, and its callers up to the chain
root) is lost when the recursion hops in the old emission, so its continuation is re-entered through
the dispatcher with a fresh entry check; with the recursion compiled as a C call those frames
return inline without that check. The overshoot of a chain past a slice end (hoisted checks: loop
headers and function entries only, G3 edge note) therefore lands on a different block. Making it
exact would need a call-depth count at every inlined call (about 105 k sites), which costs more
than it saves. Under `--slice 0` there is no slice end and the run is identical: blocks, IR
instructions, imports, display count, every guest-visible line (stderr with the `function chains` and
overlay lines removed) for 1.5 G blocks, with 29.9 M -> 7.6 M `guest_fn_*` calls. Any schedule is a
legal schedule, but the frame hash oracle (framehash 10560..12000) differs from the knob-off one
(repeatable run to run). Use `--slice 0` (or a binary built with the same `FN_RECURSE`) to compare.

## Thread safety (D71)

Layer: our runtime (DECISIONS D71 option B, step 3a, task-97). The group count is still one: everything
below is uncontended and changes no behaviour; it exists so that a second host thread (the render thread,
runner group 1) can call the same code. Codegen (CAS exclusives, `-fno-strict-aliasing`, loop barriers) is
step 3b (task-98), below. Measured and verified: the gates are in the investigation log (private).

**Locks and their order** (outer to inner): the BKL, then the gxm mutex, then one mutex per allocator (C
heap, kernel memory blocks, mspace). `thread.h` ("locks") has the API.
- The BKL and the gxm mutex are spin locks (one atomic exchange to take, a release store to drop, `sched_yield` after 2000 spins; a pthread mutex cost ~4 % throughput at 31 M imports per G blocks) with a per-host-thread depth, so they are re-entrant and
  `guest_lock_release_all()` can drop everything the host thread holds. Taking the BKL while holding only
  the gxm mutex, or the gxm mutex without the BKL, aborts with a message (a deadlock found at the first
  call instead of the thousandth).
- The allocator locks are re-entrant pthread mutexes (a realloc calls alloc), innermost. Nothing is called
  out of an allocator while its lock is held: the free hook (gxm drops the texture descriptors of a freed
  block, which needs BKL + gxm) runs between a look-up and the real free, with no allocator lock held.
- **Never held across guest code or a host wait.** `guest_call_sync` (qsort comparator, NGS and net
  callbacks), `guest_threads_idle`'s sleep, the gxm renderer waits (`gxm_blocking_barrier`,
  `gxm_blocking_notification_wait`, `gxm_blocking_wait`, the display gate) and the frame callback in
  `gxm_live_frame` release the BKL and gxm mutex before they run or wait and take them again after. A
  cooperative block (`block_current`) only marks the thread waiting and returns (GUARDRAILS 12), so the
  lock is dropped when the HLE handler returns, before the dispatcher runs the next block.

**Where the BKL is taken.**
- At HLE entry, by library (`import_lock_class`, main.c; both the dispatcher's import path and
  `hle_call_import` go through `hle_run_locked`): BKL for SceLibKernel, SceThreadmgr, SceFios2,
  SceIofilemgr, SceAppUtil (save data), SceSysmem, SceProcessmgr, SceFiber, SceSysmodule, SceAppMgrUser
  and every SceLibc function except the pure string/memory ones, malloc/free and qsort; BKL then gxm mutex
  for SceGxm, SceDisplay, SceDisplayUser. Every other library (SceNgs, SceNet, audio, video decoders, input,
  dialogs ...) takes no lock: their state is private to one thread of control today, and the render thread
  does not call them (re-audit in step 4).
- Inside thread.c: every public entry point that touches the thread table, the sync tables or the spin
  state takes the BKL itself (`GUEST_BKL_SCOPE`, cleanup-attribute scope), so a library with no lock class
  (video's file reads, NGS) is still safe when it calls them. Inside fios.c likewise (handle table, op
  table, `fios_get_nav_state`). `main.c` takes BKL + gxm around `gxm_display_thread_exited`.
- `guest_sync_dump` (watchdog thread) waits 2 s for the BKL and, failing that, reads unlocked and names the
  holder (GUARDRAILS 5/79).

**Per host thread:** `running` (the current guest thread) is `_Thread_local`; with one runner it has the
value it had as a global. `guest_thread_current_any()` is the most recent store from any host thread, for
the diagnostics that run on another thread (watchdog, `w2048_guest_diag`, corrupt.c's thread dump).

**Sync tables never move.** The sync-object table is an array of 64-slot chunks, never reallocated or freed
(`SYNC_AT(index)`): a `GuestSyncObject*` stays valid for the run. The reported capacity still doubles, so the
run summary's "N of M slots" is unchanged. Waiters are `GuestThread*` into the static thread table, and a
blocked thread re-finds its object by key, so no pointer into a table crosses a block (GUARDRAILS 77).

**Unit test:** `src/runtime/tests/test_thread_locks.c` (two host threads: semaphore, mutex plus plain counter, table
growth, C heap through the HLE malloc/free, mspace, memory blocks, free hook, `release_all` hand-over). It
runs in `make test`, and `make test-tsan` builds it with `-fsanitize=thread` (runtime objects too, never the
generated code).

**Left single on purpose** (per-group or atomic in step 4): the spin detector (`spin`, `spin_polls`,
`spin_grants`), `consecutive_idles`, `clock_skipped_us`, `g_vblank_wait_ms`, the file-scope counters in
main.c (`blocks_run`, `imports_called`, `imports_by_hle`, `fn_*`, `ImportState::calls/errs`), the dispatcher's
shared-mutable `DispatchState` fields, `hle_caller_lr`, the gxm census counters, `W2048_TRACE_*` state and
`tt_*` accounting (already behind `tt_mu`).


**Generated code (step 3b, task-98; gates in the investigation log, private).**
- *Exclusives* (`guest.h`): LDREX records `{tag = addr+1, size, value}` in the ctx (`exclusive_size`/`exclusive_val`
  sit at the END of `GuestCtx`, so no field moves); STREX does `__atomic_compare_exchange_n` of the recorded value
  (8/32/64 bit; the eboot has no 16-bit exclusive and the emitter maps none), returns 0 on success and 1 on a
  changed word, a missing record, a different address, or after CLREX, and always clears the record. The
  load is `__ATOMIC_ACQUIRE`, the CAS `ACQ_REL`. ABA is accepted (value comparison, as Vita3K's callbacks). A
  width mismatch between the pair (UNPREDICTABLE, never produced) keeps the old plain-store behaviour. CLREX was
  an ignored op; it is now `ir_clear_exclusive` (no CLREX in the eboot). Always on, no build flag.
  Known gap: an LDREX/STREX pair split across two blocks by a cooperative slice end could, with another
  runner writing in the gap, fail where the old tag succeeded; the guest retries (correct on hardware too).
- *Aliasing*: `GEN_ALIAS_CFLAGS ?= -fno-strict-aliasing` on the lifted-block units and the fn batch (Makefile).
  The memory helpers already use `may_alias` types; the flag stops the compiler from treating a guest access as
  disjoint from a differently typed ctx field or spill (design 5.2). Make does not see a flag change: delete
  the object dirs for a measurement build.
- *Loop edges*: `emit_fn_c.py` emits `IR_LOOP_EDGE();` (`asm volatile("" ::: "memory")`, `guest.h`) at the head of
  every block that is the target of a backward edge (21,955 in the batch), after the hoisted budget test, so a
  guest spin on memory another host thread writes cannot be hoisted into a register. Block units need none (each
  block returns to the dispatcher). `-DW2048_NO_LOOP_EDGE` makes it a no-op (a measurement build).
- *Tests*: `src/runtime/tests/test_exclusives.c` (single-thread semantics of the pair/CLREX/mismatch cases, and the litmus:
  two host threads each increment one guest word 300,000 times through the retry loop, 32- and 64-bit, final must
  be 2N); `make test` runs it and `make test-tsan` builds it under ThreadSanitizer.

**Flag changes are not tracked by make:** `GEN_ALIAS_CFLAGS` (default `-fno-strict-aliasing`) and `-DW2048_NO_LOOP_EDGE` change the generated objects but no stamp depends on them; delete `build/parts-*` and `build/fn-parts-*` (a full rebuild) after changing either (task-98).


### Runner groups (D71 option B step 4a, task-99)

Layer: our runtime; measured in the investigation log (private). **Default ON in the live binary since 2026-11-22 (step 5b, task-102):** the live binary runs threaded unless `--threads off` / `W2048_THREADS=off|0` (`rt` still accepted). The plain build
(`build/w2048-recomp`) is always the cooperative single runner, byte-identical to before. `W2048_THREADS=rt` (`--threads rt`) runs the guest thread named `Graphics::RenderThread` (matched by name in `guest_thread_create`, logged) as **group 1** on a
second host thread (`w2048-grp1`, 16 MB stack, SIGINT/SIGTERM blocked) executing the same `dispatch_run` over a copy of the main runner's `DispatchState`; every other guest
thread is group 0 on the main host thread.
- **Scheduler** (`thread.c`): `GuestThread.group`; `guest_thread_schedule` expires deadlines and picks only threads of the calling host thread's group (`_Thread_local my_group`).
  A wake or start of a thread (`wake`, `guest_thread_start*`) calls `group_kick(group)`: if that runner is asleep it bumps the group's generation under its mutex and signals
  its condvar. A runner with nothing runnable (`idle_threaded`, replacing `guest_threads_idle` when threaded) reads the generation under the BKL, drops the BKL and sleeps on the condvar
  while it is unchanged, to the earliest deadline of its group (capped at 50 ms so quit/stop tests run): no lost wake, no spin. "No thread can run" = every group asleep
  with no deadline (decided under the BKL; group 1 counts as asleep until its first wake) or a stop request (`guest_threads_request_stop`, any runner; the main runner joins group 1
  for 3 s after its loop ends). Signal grace (D74) is set only for a wake inside one group.
- **Per host thread** in `main.c`: `blocks_run`, `imports_called`, `imports_by_hle`, `fn_*`, the `fn_cache` and `block_cache` lazy caches (an entry is written field by field), `hle.c`'s `caller_lr`.
  The summary adds group 1's totals. The spin detector is off in threaded mode (a spin on memory the other runner writes is not a hang); the watchdog replaces it.
- **Refusals and fallbacks** (one line, run continues cooperative; `threads_refusal` in `main.c`, one chain). With threads NOT asked for (the default), a refusal is a fallback: one info line
  `threads: runner groups not used for this run (<reason>); running cooperative` (never printed by the plain build). With an explicit `--threads rt` / `W2048_THREADS=rt` it is the old refusal message.
  The reasons: plain build, `--deterministic`/non-realtime clock, no window/`--headless`, no live renderer,
  async submit off (capture and synchronous-sink instruments), `W2048_CAPTURE`/replay, a block budget, per-block traces (`--trace-blocks/--trace-from/--trace-mode`, `W2048_TRACE_BLOCK`),
  watches, callgraph, `W2048_TRACE_HOT`, snapshots, import traces, `--trace-time`, `W2048_PROFILE_FN`, `W2048_TRACE_THREAD_TIME`, `--halt`, `--continue`. `W2048_TRACE_DEFERRED` is allowed
  (its `#seq` is not a total order across runners; the `q=` at each FLUSH is exact). A banner line is printed when threaded mode is on.
- **Watchdog** (`guest_threads_start_watchdog`, `W2048_THREADS_WATCHDOG_S`, default 15): progress = schedule calls of both groups + host waits that ended (`guest_lock_reacquire`, `guest_clock_resume`);
  none for N s prints `guest_threads_dump_all` (groups, every guest thread with group/state/wait kind and key/deadline/in_hle, the BKL holder, then `guest_sync_dump`). Prints only.
- **Frame callback and the window thread** (task-100): in a threaded run `gxm_live_frame` (nav socket, input, pacing wait) still runs on the render thread, i.e. group 1's host thread (logged once),
  but SDL event pumping and `SDL_SetWindowTitle` do not: `poll_live_events` / `title_apply_pending` in `port_live.cpp` return at once unless the caller is the thread that created the window
  (`g_main_thread_id`, set in `w2048_live_start`). The main runner pumps instead: `w2048_live_should_quit` (every 65,536 blocks, and whenever it has nothing to run) and the touch read call the poll.
  Nav input does not use SDL events, so scripted runs were never affected; keyboard, mouse, close button and the window title are. Cooperative mode has one host thread, so the check is always true there.
- **Lock classes of the dialogs** (task-100): the whole `SceCommonDialog` family is BKL (its state lives in statics shared by Init/GetStatus/Update/Term, and `sceImeDialogGetStatus` writes the guest's text buffer).
  `sceKernelSetGPO` stays lock-free on purpose (`hle_zero`, answered inline in the dispatcher; no state). Group 1 called no other lock-free import (task-99 census).
- **Measured**: threads off vs on, paced race at 60 and 120 Hz: docs/notes/performance.md "Threads off vs on (task-100)".
- **Signal grace default per mode** (D74): 0 when runner groups are on, 3 in cooperative mode; `--signal-grace K` / `W2048_SIGNAL_GRACE` overrides either. The banner prints the value in force.
- **Tests**: `src/runtime/tests/test_thread_crash.c` (fatal-signal report, below); `src/runtime/tests/test_thread_groups.c` (100,000 cross-group ping-pongs, kick latency, a timed sleep, all-asleep detection, stop); in `make test` and `make test-tsan`.

**Error reports (always on, task-102; cost nothing until something goes wrong).** No hot path (block dispatch, import entry, lock fast path) does any work for these; no `W2048_TRACE_` switch.
- **Fatal-signal report** (`thread.c` `guest_crash_install`, called in `main.c` after the renderer session exists, `guest_crash_thread_init` gives each runner an alternate signal stack):
  on SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT, SIGTRAP it writes with `write(2)` only (no stdio, malloc or locks) a block starting `[fatal] ==== signal N (...) fault address ... on host thread group G, guest thread "..."`,
  then `[fatal] BKL held|free, holder <guest thread> [inside HLE <import>]; gxm mutex ...; lock waits: ...`, then per runner group the guest threads in state RUNNING (id, name, pc, lr, sp, the last 6 block addresses,
  the HLE import it is inside), then the host backtrace (`backtrace_symbols_fd`; libgcc is loaded at install time) and `[fatal] end of report`. Then the signal is handed on (default action; a core or the shell's status as before).
  Guest registers are those last stored in the thread's context (a little stale). **SIGSEGV chaining**: Vita3K's `mem.cpp` handler (the renderer's dirty-page trap) replaces any SIGSEGV handler installed before it and does not chain, so ours is installed after it,
  keeps the previous action and calls it first; if it returns, the fault was a trap fault and nothing is printed. A fault it cannot resolve makes it raise SIGTRAP ("Unhandled access"), which our SIGTRAP handler reports
  (and passes to the previous SIGTRAP handler, `W2048_TRACE_TRAP`'s, if any). The end-of-run line says whether a SIGSEGV handler was chained.
- **Lock slow paths** (`spin_lock_slow`, entered only when the lock was held): counts contended acquisitions, those that outlasted the 2000-pause spin and yielded, and those that waited over 1 s; the first three of the last print
  `[lock] BKL|gxm mutex waited over 1 s by <thread>; BKL holder: <thread> [in HLE <import>] (last blocks ...)`.
- **Watchdog**: already started whenever runner groups are on (`W2048_THREADS_WATCHDOG_S`, default 15 s, 1 s poll, prints nothing while healthy); its dumps are counted.
- **End-of-run line** (printed when runner groups were on or any counter is non-zero, so a cooperative deterministic run is unchanged): `diagnostics     : lock contended N, spin yielded N, waited over 1 s N, watchdog dumps N, fatal reports N (SIGSEGV chained ...)`.
  Healthy threaded runs show `waited over 1 s 0, watchdog dumps 0, fatal reports 0`; contended/yielded are expected non-zero (task-99: 0.1-0.2 % of acquisitions).
- **Test aids**: `W2048_TEST_CRASH=<frame>[:segv]` (live binary) raises SIGABRT, or a null-pointer SIGSEGV with `:segv`, from the thread that carries the frame callback (the render group when threaded) at that frame.
  `src/runtime/tests/test_thread_crash.c` forks children: SIGABRT report and re-raise; a SIGSEGV resolved by a previously installed handler is chained, run on and silent; an unresolved one is reported.
- Not added (cost rule or no need): a per-import call ring (an entry-path write), a heartbeat per group (the watchdog's schedule counters already are one), a SIGSEGV report for faults Vita3K's handler resolves.

**BKL hold time (`W2048_TRACE_BKL=1`, part 0).** A table per HLE family and per import (hold p50/p99/max from the outermost lock/`reacquire` to the outermost unlock/`release_all`,
taker's wait, per-group call counts, and the imports group 1 called) is printed at exit and every ~30 s. The first race measurement showed holds across host I/O and a long fill; fixed so no
family has p99 above ~100 us except where noted in RESULT.md: `fios_fh_read` (three phases: pin under the BKL, host seek/read/copy with every lock dropped and a per-slot mutex, counters after),
`fios_fh_open` and `fios_stat` (the host path walk, `fopen`, `stat` run with the locks dropped), `sceKernelAllocMemBlock` (lock class none: `memory.c`'s own lock, the zero fill after `blocks_mu`
is dropped). A close that arrives during a read is deferred to the last reader (`busy`/`closing`).

**Before step 4 (two runners):** the BKL and gxm locks spin ~2,000 pauses, then `sched_yield` in a loop. That is cheap only while holds are short; an HLE entry that holds the BKL across host I/O (SceFios2/SceIofilemgr reads) would make the other runner yield-spin for the read's duration. Measure BKL hold times per family (or move host I/O outside the lock) before group 1 runs, and add a futex fallback if holds are long (lead review of task-97).