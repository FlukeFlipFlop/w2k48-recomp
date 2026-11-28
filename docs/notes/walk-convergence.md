# The spin detector, the rounds, and the new frontier

**Status: done, and the answer is larger than expected. The detector no longer calls a
long-but-finite loop a hang, the walk has converged (one round lifted the block that stopped the
run; the next round found nothing new), and the run now drives the engine's own frame loop to the
block budget - 40,000,000 blocks, 19,929 draw calls, 75 presented frames, **0 missing blocks**.
What is left is not a hang and not the translation: it is D12, the renderer's drawing half.**

---

## 1. The spin detector

### 1.1 What it was, and what it did

`--spin-limit N` warned when a thread ran N blocks inside one small stretch of code (<= 4 distinct
addresses in the last 32), and stopped the run at **25 x N** blocks of the same. The stop was a
fact about the block count, not about the loop, and the byte-at-a-time scan of `xml/SP.xml` in
`FUN_812d2c72` runs 5,265,312 blocks and then leaves: 25 x 200,000 = 5,000,000 stopped the run
265,312 blocks (about 80 ms) before its own exit, reporting the `0x812d2d60` pc that made the loop
look infinite ([block-differential.md](block-differential.md)).

### 1.2 The rule now

The stop asks the question that actually settles it: **is this thread getting anywhere?** At every
turn of the address ring (every 32 blocks, and only while the ring still holds <= 4 distinct
addresses - the gate that separates a loop from a hot function called from changing places), the
state is hashed and remembered for the last 64 turns. If a turn's state has been seen before, the
thread is back where it was; because execution here is deterministic, it will come back forever.
**Two such turns in a row stop the run**, with the registers, the address where the state first
repeated, and a message that says why.

The signature is r0-r15, cpsr, fpscr, the Thumb flag and the pc - plus the two things outside the
thread's own registers that a loop can still be making progress through:

* **`imports_called`**: a wait loop that asks the HLE layer something each time round. The
  display-queue thread polling `sceDisplayGetVcount` for the next vblank is exactly this shape -
  identical registers between iterations while it waits, and the wait ends when the clock behind
  the answer moves;
* **`context_switches`**: a thread waiting for another one has the same registers every time round
  too. If the scheduler is switching between turns, something else is running and the wait can
  end; if nothing else runs, what it is waiting for can never be published, and that *is* a hang.

`--spin-limit N` is still the warning threshold, `--spin-limit 0` still disables both rules, and a
backstop stop at 100 x N remains for a loop whose state repeats only after a very long cycle (the
history is 64 turns). The help text and both messages say which rule fired. What the rule still
cannot see: a loop whose only progress is in memory *and* whose registers come back to the same
values *and* which calls nothing and switches to nothing - there is no signal left to read, so the
backstop and the block budget bound it, and the differential is the tool for those.

### 1.3 Verified three ways

| the loop | before | now |
|---|---|---|
| `b .` at `0x812db1da` (a real infinite loop, entered by patching `e_entry` in a throwaway copy of the image) | `HANG` after 5,000,000 blocks | **`STUCK` after 95 blocks**, naming `0x812db1da` and the state that repeated |
| the `FUN_812d2c72` byte scan of a 1.3 MB XML line (5,265,312 blocks, then it leaves) | `HANG` at 5,000,000 blocks | a warning only ("a long loop is not a hang by itself"), and the run walks out of it |
| the display-queue vblank wait: `r0 = sceDisplayGetVcount(); if (r0 == r6) goto …` at `0x812ec2f6-0x812ec2fa` | `HANG` at 5,000,000 blocks (5 bytes) | **no stop at all** - the run polls that counter 1,345,379 times and carries on |

The third row is the one that cost a correction: with the state rule alone, the vblank wait was
stopped after 96 blocks - a false positive, and the only false one this rule has produced. It is
what added `imports_called` and `context_switches` to the signature, and it is why the corrected
rule is the one in the tree.

The differential was pointed at that loop too
(`--snapshot-at 0x812ec2fa --snapshot-trail 8`, then `blockdiff`): its blocks compute what the
compiled C computes (registers, flags and the branch taken all agree), and the chain then stops
where it has to - on the import stub `0x813efc18`, `SceDisplay::sceDisplayGetVcount`. That is the
honest limit of the tool and the reason this loop was diagnosed by reading its two blocks of IR
instead: **the thing that decides the loop is an HLE answer, and neither side of the differential
runs those.** Pointing it at this state also found and fixed a harness bug (the JIT's upper
location descriptor was never seeded, so an `If` terminal read a stale Thumb bit); after the fix
the loop matches block for block up to the call.

The self-loop test needs an entry *into* that block, and `--entry` does not survive `load_elf` (the
image's own entry overwrites it, and the mode fixup that follows is skipped when it is given), so
the test patched `e_entry` in a copy under `/tmp`. That pre-existing `--entry` bug is left alone.

## 2. The rounds: one to lift the frontier, one to see that it has converged

`make round` walks the census plus the roots the last run asked for, re-emits, rebuilds, relinks
and then surveys.

| round | walk | survey run | roots file |
|---|---|---|---|
| 1 (`BLOCKS=16000000`) | 90 extra roots, **252,563 -> 252,564 blocks**: `0x813ed5bc` lifted | stopped at 9,840,616 blocks on the false-positive `STUCK` above (a run bug, not a game bug) | 90 entries, `missing blocks: 0` |
| 2 (`BLOCKS=40000000`) | nothing to lift (the roots had not changed) | 40,000,000 blocks, budget exhausted, `missing blocks: 0` | **still 90 entries** |

The roots file stopping is the convergence criterion, and it has: the run asks for no block the
walk does not already have. The newly lifted block is real and on the path: a run with
`W2048_TRACE_BLOCK=0x813ed5bc` shows it executing once, called from `0x812d4e8e`, after which the
run continues instead of stopping with "no lifted block".

## 3. The new frontier

```sh
./build/w2048-recomp build/game/eboot.elf --assets build/game/data --blocks 40000000
```

```
stopped         : budget exhausted
blocks run      : 40000000          (8.1 s wall)
IR instructions : 728506328
missing blocks  : 0
display         : 75 frame buffers presented, last 0x00000000
vblanks         : 165
gxm             : 67 programs registered, 19476 scenes, 19929 draws, 75 display callbacks
gxm objects     : 1 contexts, 4 render targets, 67 programs, 11 surfaces, 48 textures, ...
files           : 7 opened, 0 failed, 10 reads (2210200 bytes)
imports called  : 4123922 (4123914 answered by the HLE layer, 8 by the image's own stub)
threads         : 32 created, 27 ended, 908 context switches
final pc        : 0x812ec2fa (thumb)
```

What that says:

* **the engine's frame loop runs, continuously, to whatever budget it is given.** `Graphics::
  RenderThread` and the display-queue threads do their work, the guest submits **19,929 draw
  calls across 19,476 scenes**, registers 67 GXM programs, presents 75 frame buffers and paces
  itself through 165 vblanks of its own clock. The earlier 12,000,000-block run showed the same
  loop at the same rate (5,308 draws / 50 frames), so this is the loop, not a phase of it.
* **the run no longer stops on anything the translation is missing**: 0 missing blocks, and the
  only stop is the budget. The `long loop` line in the log is the XML scan's warning - a warning,
  and the run walks past it.
* **what it stops on is the renderer.** 19,929 draws are *recorded* and nothing is rasterised:
  the GXM layer is bookkeeping, and the drawing half is D12 (port or write a `.gxp` ->
  SPIR-V/renderer stack).
* **the HLE surface is down to four unanswered functions**: `sceGxmTextureSetLodBias` (3 calls),
  `sceFiberGetSelf` (3), `sceNetInit` (1) and `ldexpf` (1) - 8 calls of 4,123,922. None of them
  stops the run; the first two are the ones worth answering next, since they are on the GXM path.

## 4. What this means for the plan

The order in the maintainers' plan (not in this repo) had step 6 as "lift the code past the scan, fix the detector,
reach the frame loop". All three are done, and the interesting part is what they *were*: the
"hang" was a detector bug, and the block past it was one block of a function that was otherwise
lifted. The frontier is now:

1. **D12, the drawing half.** The API layer is complete enough to record 19,929 draws; nothing
   comes out of it. This is the decision [the 2026-10-15 review](../DECISIONS.md) put
   first, and it is now the only thing between this run and a picture.
2. **The four unanswered imports**, `sceGxmTextureSetLodBias` and `sceFiberGetSelf` first.
3. **The review's §2 alternative** (lift `libc`/`libfios2`/`libult` instead of answering them
   import-by-import) is still the cheaper route to *more* HLE surface, and the run's 2,009,776
   `memcpy` calls are measured evidence for how much of the run is in those libraries.
4. Nothing in this note changes the opcode and block differentials: both are green
   ([opcode-fixes.md](opcode-fixes.md), [block-differential.md](block-differential.md)), and
   the run reaching the frame loop is the same translation those tools verified.

## 5. The 2026-10-18 frontier: table branches

With the live window lit (PLAN item 8 (b2.1)) the run was taken past the warning screen for the
first time, and it stops on the first block the walk never lifted:

- `--blocks 200000000 --spin-limit 0` (non-live): 176 frame buffers presented, 370 vblanks,
  137,849,334 blocks, then `stopped: no lifted block at 0x812ef46e (thumb)`. The display callback
  spins on `sceKernelGetProcessTime`, so guest time is expensive in blocks here - about 20M blocks
  per guest second - which is why a budget in blocks has to be generous.
- The code before it is `... 0x812ef43c 0x812ef448 0x812ef45a 0x812ef46e`, and the disassembly at
  `0x812ef45a` is `e8df f011 tbh [pc, r1, lsl #1]` - a Thumb table branch. The table is at
  `0x812ef45e` (`pc + 4`) and its first entry is `0x0008`, so the first case is
  `0x812ef45e + 2 * 8 = 0x812ef46e`, exactly the block the run asked for.
- The walk follows dynarmic's terminals, and a table branch is an indirect dispatch: the frontend
  does not know the targets, so neither does the walk, and the census has no function starting at a
  case label. The runtime's feedback loop closes that gap today - a run records the address it
  reached in `build/missing-blocks.txt`, and the next `make` lifts it as a root.
- That loop is one case at a time. Lifting `0x812ef46e` moved the stop to `0x812ef716`, another
  case of the same function. `--continue --missing-budget 300` (discovery mode; the state is
  knowingly wrong after the first gap) then ran 150M blocks, reported 260 missing blocks and
  recorded two more roots - the expected shape, since the first gap is real and the rest is junk
  from a wrong PC.

Lifting all eight cases of that table by hand (decoded from the image at `0x812ef45e`) moved the
stop again: 139,919,001 blocks, 178 frames, then `no lifted block at 0x81220810`, reached from
`0x81003ea0` - `ldr.w ip, [r1, #12]; blx ip`, a call through a method pointer. So the same layer
has two shapes: a table branch, and a virtual dispatch through data.

Next: resolve indirect targets in the walker instead of by hand. The harness has the image, so a
lifted block can be scanned for the `e8df f000`/`e8df f010` encodings (and for the
`ldr ip, [reg, #imm]; blx ip` shape), the table read from the image, and every target added as a
trusted root - the mechanism the pointer tables at `0x81520000` already use. That lifts every case
of every `switch` and every method pointer in one build instead of one address per round trip, and
it is also the honest answer to "does the census cover the module": the census has no entry for
`0x81220810`, so a Ghidra-side gap and a walk-side gap look the same from here.

### The virtual-call half: scan the text segment for pointers

`0x81220810` is a real function - `push {r4, r5, r6, lr}; vpush {s16-s17}` - that the census does
not have (VitaLoader Redux's 11,645 functions include neither it nor `FUN_81220514`'s tail), and
its only reference is a vtable slot: the word `0x81220811` sits at `0x814fe7f4`, inside the
executable segment because this module's rodata is merged into it. A walk that only reads the RW
pointer table at `0x81520000` therefore never sees it.

`--pointer-table` already reads any word range for Thumb code pointers, so this needed no code
change to test - only a wider range:

| Range seeded | Roots | Blocks | `0x81220810` lifted |
| --- | --- | --- | --- |
| `0x81520000-0x81530318` (RW table) | 745 | 252,622 | no |
| plus `0x81000000-0x81504914` (RX segment) | 12,424 | 268,657 (+6.3 %) | yes |

Undecodable seeds rise 39 -> 53 and refused blocks 41 -> 43, so the extra 11,679 pointer-shaped
words are mostly real code pointers; the 16,035 extra blocks are what "every virtual method in the
module" costs. Both runs used the same roots file and the same census, so the delta is the range.
The `DUMP` rule now passes both ranges (Makefile, with the measurement in the comment).

### The table-branch half: resolve TBB/TBH in the harness

The other shape is resolved in `src/recompiler/walker/main.cpp`. Thumb-2 encodes a `switch` as
`TBB` (`e8df f00m`) or `TBH` (`e8df f01m`), a PC-relative table of offsets: the base is the
instruction's PC value (`p + 4`) and each entry is an offset in units of two bytes. The harness now
scans the executable segments for both encodings and seeds every case target as a root, the same
seeding the pointer tables use.

The first version scanned every halfword and accepted entries until the target left executable
memory. That is far too loose: rodata shares the segment, a false match near a table of small
numbers resolves to a long run of addresses that all happen to decode, and the walk grew from
252,622 to 330,215 blocks with 115,968 seeded case roots and 1,727 undecodable seeds - a 30 %
build-size increase for nothing. The bound that fixes it is one every compiler guarantees: **a
switch's cases are emitted inside the function that owns the branch**, so a match counts only
inside a census function and its entries only while the target stays in that function's range.

| Configuration | Case roots | Blocks | Undecodable seeds |
| --- | --- | --- | --- |
| bare byte scan | 115,968 | 330,215 | 1,727 |
| bounded to the owning function | 3,289 | 281,141 | 54 |

Both rows also seed the RX pointer range above (12,424 roots), so 281,141 is the current total:
252,622 (census + roots) + 16,035 (RX pointers) + 12,484 (switch cases). 3,289 case roots for
11,645 functions is the plausible order for a module this size, and the junk indicators (undecodable
seeds 53 -> 54, refused blocks 41 -> 43) stay flat, which is what "these are real case labels" looks
like from here.

The test case that pins it: the `TBH` at `0x812ef45a`, table at `0x812ef45e`, eight halfword entries,
all eight targets inside `FUN_812ef22a` (`0x812ef22a-0x812efa4a`). Five of the eight are absent from
the roots file, so `--ir-dump` containing `pc=812ef52a` is the acceptance check that the mechanism,
not the feedback loop, found them.

### Survey mode does not converge this screen

`make round` runs with `--continue`, which steps over a gap and keeps going so one run reports a
whole contiguous stretch. Past the loading screen that is a poor trade: after the first gap the
guest's state is wrong, so the next 4000 "missing" addresses are computed from junk. Measured on
this module: one survey round (`--blocks 200000000 --spin-limit 0 --missing-budget 4000`) ran
140.6M blocks, reported 4000 missing blocks and added **2** roots to the file. The same budget in
a plain run finds exactly the one address that matters and stops.

Two consequences, both recorded here rather than in the Makefile recipe:

- `round` gains `--spin-limit 0` (the display callback's `sceKernelGetProcessTime` spin is
  legitimate, and at ~20M blocks per guest second the default backstop stopped the survey at 42M
  blocks, on the warning screen, never reaching a gap at all).
- Convergence from here is one address per rebuild. That is the loop the runtime's feedback file
  was designed for; what changed on 2026-10-18 is that the *static* mechanisms now remove the two
  families that were reachable, so the loop only has to pay for genuinely computed pointers.

## 6. The 2026-10-22 frontier: pointers computed at run time (ANOM-024)

After the `Boot Connect` fix the run reaches the FE/trophy init at ~231M blocks and stops, every
<1,000 blocks, on a small block whose address appears **nowhere in the image as a word**. Examples:
`0x81305e9a`, `0x813079aa`, `0x81250cb8`, `0x811163d2`, `0x8111672c`. They are virtual-dispatch
thunks and leaf methods; a constructor computes their addresses with `add rX, pc, #imm`, which this
walk cannot evaluate, so none of the static mechanisms in section 5 sees them.

Two shapes were common enough to find by scanning the image, and both are legitimate code (each ends
in a return and is entered at an instruction boundary):

- **virtual-dispatch forwarders**, 7 in the image (0x81302014, 0x81302354, 0x813046a0, 0x81305e9a,
  0x81305eb0, 0x813079aa, 0x81307a1c): `push {r4,lr}; adds r4,r0,#0; bl <helper>; ldr r1,[r0];
  movs r2,#4; ldr.w ip,[r1,#imm]; adds r1,r4,#0; blx ip; pop {r4,pc}`;
- **static-pointer getters**, 17 in 0x8122ac68..0x8122ad08 stepping 0xa bytes:
  `movw r0,#imm; movt r0,#0x814a; pop {r4,pc}` (2/3/4/6-register `pop` variants carry the same
  imm16/register pattern).

Both are now roots in `build/missing-blocks.txt`. A shape scan is a *finding aid*, not a
mechanism: it only helps for the shapes it knows.

Two mechanisms would generalise, and the choice belongs in this note before it belongs in code:

1. **Scan for the computation.** Walk the text for `addw rX, pc, #imm` / `add rX, pc, #imm` /
   `movw`+`movt`, evaluate each syntactically (PC = instruction + 4, aligned), and treat a value
   that lands in the image as a root. Cheap, no run needed, but it will also produce data addresses
   in literal-pool-heavy code - which is what the `guessed` flag already exists for.
2. **Interpret a missing block.** Keep a small dynarmic-backed interpreter in the runtime and fall
   back to it when a block is missing, so a run never stops on one. Expensive and a second
   semantics to keep in step with the emitter, but it removes the whole class.

What was tried and does **not** work: survey mode resuming at `lr` (treating the miss as a call that
returned) instead of `pc + 2`. It keeps the survey in real code, but a miss inside a loop is stepped
over for ever (0x8122ad70/0x8122ad74/0x8122add2, 7.3 GB of log in 14 minutes), and limiting it to
first visits records data addresses (`0x81505004`) and wrong modes (`0x810001de arm`) as code.

### Resolved for this image (2026-10-22): read the tables offline

The family above was the whole remaining frontier after the `Boot Connect` fix, and it is finite:
**453 `tbb`/`tbh` sites, 3,650 distinct case targets**. Rather than iterate one case per rebuild,
every table was resolved directly, with the rule dynarmic's own semantics imply:

```
table  = Align(pc + 4, 4)          # TBH indexes halfwords, TBB bytes
entry  = table[n]                   (n = 0, 1, ...)
target = table + 2 * entry          # both forms double the entry
stop   = entry == 0, or target outside the image, or |target - pc| > 0x4000
```

The validation that matters: for `tbh` at `0x811163b8` (the `Load Save Bootup` item's state
machine) the rule reproduces exactly the eleven case blocks the run had discovered one rebuild at a
time - `0x811163d2 0x81116664 0x8111672c 0x81116568 0x811164e6 0x81116554 0x8111652c 0x81116464
0x81116462 0x81116500 0x811164a2` - which is also the set the walk had been stopping on.

3,621 roots (all but 29 new) took the walk from 282,536 to **286,937 blocks**, and the 600M-block
run from `stopped: no lifted block` to `stopped: budget exhausted` - no gap in the whole run.

Two things this is not:

- **not a mechanism**: the resolver ran over the decrypted image in the investigation, and the roots
  it found live in `build/missing-blocks.txt`. A different build (another APP_VER, another
  table shape) needs the resolver again. The honest forms are still the two in section 6.1/6.2
  above, and a table scan belongs in the walker because the *pattern* is exact: `tbb`/`tbh` with
  `Rn = pc` names its own table, and a walk that evaluated it would never need a root again;
- **not a licence to scan for anything**: the shape scans that found the forwarders and the getters
  (section 6) are finding aids; a table is different because the instruction *names* the data it
  indexes.

## 7. The 2026-10-23 frontier: `01.04` converges in the harness (ANOM-028)

The re-key to `APP_VER 01.04` (DECISIONS.md D22) re-opened block discovery: the 20M-block run
stopped at 2,114,716 blocks on `0x812b4c8a`. Two mechanisms, both now in
`src/recompiler/walker/main.cpp`, and one root set, were needed. Measured on the `01.04` eboot.

### 7.1 MOVW/MOVT pairs, paired per register

The `.init_array` static initialisers build function pointers from `MOVW Rd, #low` +
`MOVT Rd, #high`, and the compiler interleaves the registers:

```
MOVW r1, #0x6954 / MOVW r2, #0x9373 / MOVW r3, #0x9369
MOVT r1, #0x814e / MOVT r2, #0x812d / MOVT r3, #0x812d
```

`seed_movw_movt_code_pointers` scans the executable segments halfword by halfword, keeps
`low16[Rd]`/`low_off[Rd]` per register (skipping SP and PC), and completes a register when a
`MOVT Rd` arrives within 64 bytes of its `MOVW`. A completed value is a root when bit 0 is set (a
Thumb pointer) and `value & ~1` is executable. **2,279 distinct Thumb pointers** come out of the
`01.04` text segment, including all four targets the run had stopped on (`0x812d9372`, `0x812b4c8a`,
`0x812c4aac`, `0x812d93f2`). The walk reports 4,343 pairings (one address can be rebuilt by more
than one site) for those 2,279 addresses.

### 7.2 TBB/TBH, not clipped to the census function

`seed_table_branches` no longer requires the table's targets to stay inside
`owner->address + owner->size`. Ghidra frequently ends a function at the `TBB`/`TBH` instruction
itself (`function_end == p + 4`), which rejected every case target - and switch helpers outside the
census had no owner at all. The bound is now the entry: `entry != 0`, `entry <= 0x2000` for `TBH`
(0x4000 bytes), `image.executable(target)`, `image.read_word(target & ~3u)`.
**463 sites, 3,927 distinct case targets**; the walk counts 6,594 entries (several tables share
targets, and a target can appear in more than one table).

The base is `p + 4` **un-aligned**, which is what the `01.00` resolver validated (section 6.4).
Aligning it to 4 as the ARM ARM states would have found only 252 sites / 2,204 targets: the
compiler places these tables at `pc + 4` for a `TBB` at `p == 2 (mod 4)` too, and aligning moves the
base off the first entry.

### 7.3 Computed continuations: four roots, not a mechanism

Four more stops came from one compiler idiom - an unrolled SHA-256 round chain at `0x8134abb0`:

```
0x8134abbe: addw ip, pc, #0x4d     ; ip = the variant slice's address
            ...
0x8134abd2: blx ip                  ; <-- call the slice picked by ip
            ...
0x8134ac06: add.w ip, ip, #16       ; next link of the chain
0x8134ac0a: bx ip
0x8134ac1c: movw sl, ...            ; link 2 sets its own ip and branches back in
```

The chain links are entered by `bx ip` at `ip + 16`, an address no terminal names, so the walk
cannot follow them. There are exactly **4** `addw ip, pc, #imm` sites in the `01.04` image
(objdump over the text segment), all in this function; their slice addresses are `0x8134ac0c`,
`0x8134ac2e`, `0x8134ac50`, `0x8134ac72` and the chain links are each of those `+16`
(`0x8134ac1c`, `0x8134ac3e`, `0x8134ac60`, `0x8134ac82`). All eight are roots in
`build/missing-blocks.txt`. With four sites, roots are cheaper than a mechanism; a scan for
`addw ip, pc, #imm` is the mechanism if another image shows more.

### 7.4 Result

| Stop (20M-block `01.04` run) | Block | Root added |
|---|---|---|
| `0x810215e0` (fall-through of `cmp; mvn; beq`) | 2,337,007 | `0x810215e0` |
| `0x813dcf44` (loop head, `bne` from `0x813dcf64`) | 3,235,901 | `0x813dcf44`, `0x8134ac1c` |
| `0x8134ac2e` (SHA slice) | 3,237,121 | the four slice addresses |
| `0x8134ac3e` (SHA chain link) | 3,237,169 | the three remaining links |
| `stopped: budget exhausted` | 20,000,000 | - |

The walk went from 292,282 to **300,236 blocks** (+7,954); the 20M-block run completes with
**0 missing blocks**, `make test` 8/8 and the harness selftest passes.

Why `0x810215e0` and `0x813dcf44` initially missed even though their predecessor blocks (`0x810215d8`
and `0x813dcef0`) were in the IR dump (ANOM-029, fixed): both predecessor blocks (and 20 others — the
22 `blocks refused` in the walk summary) write `0xffffffff` or `0xfffffffc` to `lr` (`reg14`). When
the immediate-root scanner passed `target & ~3u = 0xfffffffc` to `Image::read_word`, `vaddr + 4`
overflowed 32-bit unsigned arithmetic to `0`, bypassed `vaddr + 4 > seg.vaddr + seg.filesz`, and
segfaulted `seg.data[0x7efffffc]`. Because `translating = 1` was still set, `siglongjmp` aborted the
block *after* `dump_ir_block` had written it to `build/ir-eboot.txt` and *before* pushing its
`successors`. Changing `vaddr + N > seg.vaddr + seg.filesz` to `vaddr - seg.vaddr + N > seg.filesz`
in `read_byte`/`read_halfword`/`read_word` dropped `blocks refused` from **22 to 0** and lifted 466
more blocks automatically (including `0x810215e0`, `0x810215e6`, and `0x813dcf44` without needing
them in `missing-blocks.txt`).
