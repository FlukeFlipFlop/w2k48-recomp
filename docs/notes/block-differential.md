# The block-level differential (PLAN step 5), and the `FUN_812d2c72` "hang"

**Status: built and run. The answer to the question it was built for is that every block in
the hang matches dynarmic's JIT - no divergence, in the loop or anywhere else it was pointed.
And the "hang" is not a hang: it is a byte-at-a-time scan of a 1.3 MB single-line XML file
that this runtime pays about four blocks per byte for, and the spin detector ends the run
265,312 blocks - about 80 ms - before the loop's own exit.**

Two things follow, and they are the point of this note:

* the opcode/emitter layer is exonerated *for the spin*: the four blocks it runs say the same
  thing in the compiled C as in the JIT, over 60,000 steps of the real loop and ~4,900 more
  from fourteen other states across the run;
* the frontier moves. `docs/notes/recompiler-runtime.md` and `PLAN.md` treat
  `0x812d2d18-0x812d2d80` (APP_VER 01.00; the XML scanner for this loop was deleted in 21c9a49) as the thing blocking the run; it does not block anything, and the
  tool that says so (`--spin-limit`) is the same tool that made it look like it did.

---

## 1. What was built

### 1.1 The capture, in the runtime

`src/runtime/main.c` grew three options and one file format:

```
--snapshot-at HEX [--snapshot-span HEX] [--snapshot-skip N]   capture at this address,
                                                              or the (N+1)th time it is reached
--snapshot-on-spin [--snapshot-skip N]                        capture when the spin detector's
                                                              "long loop" warning fires
--snapshot-file PATH        where it goes (default build/snapshot.txt)
--snapshot-trail N          also record the state entering the next N blocks, then stop
```

The file holds the architectural state - r0-r15, cpsr, fpscr, the Thumb flag, the check bit,
the halt flag, the exclusive tag, the 32 extension-register slots - and every **resident,
non-zero** page of guest memory, found with `mincore`. The rest of the 4 GB region is a
`MAP_ANONYMOUS` zero page in the runtime and in the differential's fresh mapping alike, so a
sparse copy is exact: the capture of the spin is 2,054 pages (8.4 MB), not 4 GB.

The trail is what makes the capture usable as evidence rather than as a description: after
dumping, the runtime records the state each of the *next* N blocks is entered with, and then
stops. A chain that reproduces those states is a chain that is describing the same execution
the run had - which is the property the whole comparison rests on.

Deterministic mode is the enabler ([deterministic-mode.md](deterministic-mode.md)): with
the clock derived from retired instructions, "the state at block N" is a fact about the build
and not about the host, so a capture can be taken once and used for as long as the build
stands.

### 1.2 The tool

`tools/blockdiff/` (build with `JOBS=2 tools/blockdiff/build.sh`; it reuses the opcode
fuzzer's dynarmic objects and links the runtime's *own* generated block objects out of
`build/parts-32`, so it is comparing the C the game runs and not a rebuild of it).

For each block, from one state:

| step | what happens |
|---|---|
| translate | the block at that PC is translated by dynarmic's own A32 frontend (`A32::Translate`) and emitted once by the x64 backend (`A32EmitX64::Emit`) |
| JIT | `BlockOfCode::RunCode` runs it, loaded with the captured registers, flags, FPSCR and extension registers |
| C | the runtime's `guest_blocks` table gives the compiled function; it runs on the same state |
| compare | r0-r14, the CPSR bits the emitter models, the FPSCR, the extension registers, every byte either side wrote, and where the block goes next |

Design points that are not obvious, each of which was a wrong answer first:

* **One block per `RunCode`.** dynarmic's block linking and its return stack buffer both let
  a block jump into another one *inside* `RunCode`, which hides the state between two blocks
  and stops this from being a step. Both are off in `UserConfig::optimizations`; then every
  block ends by returning to the host, exactly as this runtime's dispatcher does. A
  consequence worth knowing: the backend writes the branch target into its own `Reg[15]` on
  a link terminal, while the generated C only *returns* the location and leaves r15 as the
  guest left it. r15 is therefore not compared - the control-flow question is compared where
  it matters, in the *next location* (PC, Thumb bit and IT state) both sides produce.
* **The Thumb bit of the CPSR is not compared either**, for the same reason from the other
  side: dynarmic's `Cpsr()` is composed from the location the JIT is about to run, so a block
  that branches to ARM leaves its T bit clear, while this runtime keeps "the mode the guest
  set" in `ctx.cpsr`/`ctx.t` and carries the target's mode in the returned location. One
  representation of one fact, compared once.
* **Memory: two mappings, not one.** The JIT and the C block each get their own copy of the
  captured pages, so neither sees the other's writes; then the pages either side touched are
  compared byte for byte. Which pages the C side touched comes from the kernel's soft-dirty
  bit (`/proc/self/clear_refs`, then bit 55 of `/proc/self/pagemap`), which is exact and
  needs no interception of `guest.h`'s inlined stores. Both the JIT's write log and the
  scan are limited to the ranges the capture has anything in - the whole 4 GB pagemap costs
  more per block than the block does.
* **Extension registers are compared per class, and seeded per class.** dynarmic's register
  file is the architecture's (D_k at byte 8k, S_k at 4k, Q_k at 16k - so S2 and D1 really
  are the same bytes), while `guest.h` keeps one 128-bit slot per register *number* (D_k in
  slot k, S_k in slot k as well). The two agree inside a class and cannot agree across
  classes, so the block's own use of them - read out of its IR - decides which view is
  seeded, and only those registers are compared. See [section 3](#3-what-the-differential-cannot-see).
* **The JIT's upper location descriptor is seeded from the location being run.** It is where
  dynarmic keeps the Thumb flag and the IT state of the block it is executing (the runtime keeps
  the same facts in `ctx.t` and in its location), and in a real run *its dispatcher* is what sets
  it. Without seeding it a block whose terminal does not rewrite it - an `If`, whose two targets
  are branched to statically - reads a stale zero, and the tool reports the Thumb bit as differing
  when nothing does. Found by pointing the tool at the display-queue thread's vblank wait (see
  [walk-convergence.md](walk-convergence.md) §1.3), which is now the one capture that also stops
  at an import on its first step - `sceDisplayGetVcount`, which is exactly what that loop is.
* **The chain follows the runtime's own dispatcher rule** - a block's return value is the
  next location, and 0 means "read the PC" - and stops when that location is an import stub,
  because there the two implementations are not doing the same thing at all: the dispatcher
  answers with the HLE layer while the JIT would run the image's own stub. That stop is what
  ends most chains, and it is why "blocks matched" is the number to read, not "the address
  was reached".

### 1.3 Running it

```sh
# capture the state the run is stuck in (the spin detector's own warning is the trigger)
./build/w2048-recomp build/game/eboot.elf --assets build/game/data \
    --blocks 3000000 --spin-limit 40000 --snapshot-on-spin \
    --snapshot-file build/spin-snapshot.txt --snapshot-trail 64

# compare, one block at a time, from that state
JOBS=2 tools/blockdiff/build.sh
./build/blockdiff/blockdiff build/spin-snapshot.txt --blocks 60000
./build/blockdiff/blockdiff build/exit-snapshot.txt --trace --blocks 60

# sample the differential at a list of addresses across the run
RUN_BLOCKS=8000000 tools/blockdiff/sweep.sh 812d2d18 812d2d60 812155b4 ...  # addresses are APP_VER 01.00 (scanner deleted in 21c9a49)
```

---

## 2. The finding: no block diverges

### 2.1 The spin itself

```sh
./build/w2048-recomp ... --spin-limit 40000 --snapshot-on-spin --snapshot-trail 64
```

captured block 1,833,304 of the run, at `0x812d2d18 (APP_VER 01.00; scanner deleted in 21c9a49)`, thread `main`, with `r10` (the scan
pointer) 10,030 bytes into the buffer at `r9`. From there:

| chain | result |
|---|---|
| 60,000 steps over the loop's four blocks | **0 diverged**, and all 64 trail states matched the chain step for step |
| 400 steps from the loop's own exit (`--snapshot-at 0x812d2d3a --snapshot-skip 1`) | 7 blocks matched, then it stopped at `sceKernelLockLwMutex` |
| 20,000 steps from a string-handling state (`0x812155b4`) | 4,365 blocks matched, then it stopped at `SceLibc::sprintf` |
| 12 sampled states across the run (`tools/blockdiff/sweep.sh`) | all matched; 14 of 15 addresses were reached |

Total: **~64,900 block steps compared, no divergence**, in registers, flags, FPSCR,
extension registers, written memory or control flow. The 60,000-step chain is four blocks
repeated 15,000 times, so it is repetition rather than breadth - but repetition of *this*
loop is exactly what the hang is made of, and the sampled states are what provides the
breadth.

Every chain also reports whether its steps still reproduce the run's own trail; every one
did. That is the check that says the comparison is about the real execution.

### 2.2 What the loop is

* The loop is four blocks: `0x812d2d18 (APP_VER 01.00; scanner deleted in 21c9a49) -> 0x812d2d3c -> 0x812d2d80 -> 0x812d2d36 -> 0x812d2d18`
  - 22 IR instructions and 4 dispatches per iteration, advancing the scan pointer by one byte.
* `arm-vita-eabi-objdump` on the image agrees with the lift of every instruction in
  `0x812d2d18-0x812d2d88`, including the `[r11+1]` and `[r11+2]` loads that look wrong until
  you notice `mov r11, r10` at `0x812d2d18` runs *before* `r10` advances.
* What it is scanning is `xml/SP.xml`: **1,316,363 bytes with exactly two line breaks** (one
  after the `<?xml version="1.0"?>` header, one at the end), so the whole body is one line
  and the splitter has to walk it byte by byte to find the end of it.
* The bytes it walks are the file's own: the buffer at `r9` in the capture is byte-identical
  to `build/game/data/xml/SP.xml`, with the NUL terminator written immediately after it.

### 2.3 Why it looked like a hang, and why it is not one

| measurement | number |
|---|---|
| the loop's exit (`--snapshot-at 0x812d2d3a`) | block **7,058,644**, with the spin detector counting **5,265,312 blocks inside the loop** |
| bytes scanned | 1,316,340 (one per iteration, four blocks each) = 5,265,360 blocks - the detector's own count to within 0.1% |
| the scan pointer at the exit | `r10 - r9` = `0x14160b` = 1,316,363 = the file's size exactly |
| the byte that ends it | `r1 = 0`, the terminator the loader wrote after the data |
| the default `--spin-limit 200000` | prints `HANG ... ran 5000000 blocks without leaving 0x812d2d18 (APP_VER 01.00; scanner deleted in 21c9a49)-0x812d2d80` and stops the run |
| how much sooner that is than the loop's own end | **265,312 blocks, about 80 ms** |
| the run's own final pc in that stopped run | `0x812d2d60` - the same pc every earlier investigation recorded |
| the same run with `--spin-limit 0 --blocks 8000000` | 8,000,000 blocks in **2.5 s**, final pc `0x812d2d08`: *out of the loop* |

So the "hang" is this: a byte-at-a-time scan that takes 5,265,312 blocks, and a detector
whose stop threshold (25 x the 200,000-block warning) fires inside it. The default
`--blocks` budget of 3,000,000 fills up even earlier, which is why a plain run ends inside
the loop too - and why the scan pointer looked like it was "not moving": it moves one byte
per four blocks, and the 1.8 million blocks before the big scan (the loader and the other
file) sit in the same `r10` reading.

The cost, measured: this loop is ~77% of an 8M-block run's blocks (1,549,867 entries to
`0x812d2d18 (APP_VER 01.00; scanner deleted in 21c9a49)` x 4), about 1.9 s of the run's 2.5 s, for one XML file. The guest's own code is
what is byte-at-a-time; a machine that executes it natively would spend a few milliseconds. Nothing here
is wrong, but nothing here is fast either, and *that*, not a semantics bug, is what the
frontier was.

---

## 3. What the differential cannot see

* **The decoder.** Both sides share dynarmic's frontend, so a *lift* that reads the wrong
  instruction, register or immediate is invisible here - it would be wrong on both sides.
  This is the same limitation the per-opcode fuzzer documents, and the same answer applies:
  [the 2026-10-15 review](../DECISIONS.md)'s Unicorn differential is the only decoder-
  independent check, and it is now the next semantic tool worth building, not this one.
  (For this loop the lift was checked by hand against the disassembly, above.)
* **The HLE layer and the loader.** They are not in either side: when the chain reaches an
  import stub it stops. So this tool exonerates the translation, not the runtime's answers to
  `sceKernelLockLwMutex` or `memmove`. For the specific question "is the splitter scanning
  the right bytes", the answer is in the capture itself: the buffer is byte-identical to the
  file and the run reports 0 failed file reads, so the data path into this loop is right too.
* **Cross-class extension registers.** `guest.h` stores one 128-bit slot per register number
  while the architecture aliases S/D/Q, so a block that uses, say, `D1` and `S2` as two
  different registers would read in this runtime what the architecture (and dynarmic) call
  one register. The tool cannot compare that honestly - it seeds and compares per class, and
  says so - and the spin does not touch floating point at all. It is worth knowing about
  before the D09/D05 floating-point work: a block that mixes the classes is where this would
  show up first, and `docs/notes/opcode-fuzzing.md` §limits already notes that the opcode fuzzer
  never mixed them either.
* **FPSCR cumulative exception flags** are modelled by neither side, so they are excluded from
  the comparison ([opcode-fixes.md](opcode-fixes.md) §1.3 records the same gap).

## 4. Where this leaves the frontier

1. ~~**The detector, first, because it is actively misleading.**~~ ✅ **Done**
   ([walk-convergence.md](walk-convergence.md)): the stop is no longer a block count but a
   repeated *state* - the same registers and flags at a turn of the address ring, twice in a
   row, with the HLE's call count and the scheduler's switches in the signature so a
   wait loop (the display-queue thread polling `sceDisplayGetVcount`) is not mistaken for one.
   The `b .` loop at `0x812db1da` is caught in 95 blocks instead of 5,000,000, and the scan that
   this note is about is now a warning the run walks past.
2. **Boot cost, if boot matters.** ~1.9 s of the run is four blocks per input byte in
   `FUN_812d2c72`, and the run has more XML files than this one. This is the case for the
   performance work in `docs/notes/performance.md`, with a much better profile than "the frame
   loop is slow": one loop, one shape (tiny blocks, one branch each), one number.
3. **Unicorn**, for decoder independence, per the 2026-10-15 review.
4. The cross-class extension-register mismatch above, before the floating-point work.

## 5. Coverage, command by command

| capture | chain | result |
|---|---|---|
| `--snapshot-on-spin` (`0x812d2d18 (APP_VER 01.00; scanner deleted in 21c9a49)`, block 1,833,304) | 60,000 steps | 0 diverged; 64/64 trail states matched |
| `--snapshot-at 0x812d2d3a --snapshot-skip 1` (the loop exit, block 7,058,644) | 7 blocks | 0 diverged, stopped at `sceKernelLockLwMutex` |
| `--snapshot-at 0x812d2d60` (the pc the stopped run reported) | 129 blocks | 0 diverged |
| `--snapshot-at 0x812155b4` (string handling) | 4,365 blocks | 0 diverged, stopped at `sprintf` |
| `--snapshot-at 0x812d2c72` (the function entry) | 4 blocks | 0 diverged |
| `--snapshot-at 0x812efb62`, `0x81062ed0`, `0x812475d8`, `0x810a15bc`, `0x81003ad4`, `0x81225334`, `0x812e38b8`, `0x81000000`, `0x812db4c4` (loader, string, libc call sites) | 1-15 blocks each | 0 diverged |
| totals | **~64,900 block steps** | **0 divergences** |

The tool's own output for a clean run, and the two notes it prints about the state it does
not compare, look like this:

```
blocks compared   : 60000 matched, 0 diverged
run trace checked : 64 of 64 captured block states
                    every one matched the chain, so the chain is the run
r15               : differs on branch blocks, and only because dynarmic's JIT writes the
                    branch target into its own Reg[15] while the generated C returns the
                    location instead of storing it
verdict           : every block matched dynarmic's JIT
```
