# The recompiler's frontend: does dynarmic decode this game? (Phase 3, A13)

The recompiler is built on **dynarmic's A32 frontend** — the decoder and the semantics —
with our own C emitter. A13 was the gate on that commitment: *before* writing an emitter,
prove that the frontend has an answer for every instruction the game actually executes.

Answer: **yes.** Every instruction reachable by static control flow in all four binaries
decodes with semantics; the instructions the decoder rejects are literal data inside
function ranges that Ghidra's census claims is code, and nothing points at them.

| Binary | Linear walk (every claimed byte) | Reachable walk (recursive descent) | Verdict |
|---|---|---|---|
| `eboot.elf` | 1,183,853 instructions, **92 rejected** | 317,602 in 53,965 blocks, **0 rejected** | PASS |
| `libc.elf` | 64,672, **2 rejected** | 25,600 in 5,234 blocks, **0** | PASS |
| `libfios2.elf` | 38,263, **3 rejected** | 15,964 in 2,799 blocks, **0** | PASS |
| `libult.elf` | 24,314, **0 rejected** | 3,519 in 812 blocks, **0** | PASS |

The table above is the A13 baseline: terminals only, no heuristics. Following call
continuations as well (which is what the recompiler's walk does, see
[recompiler-runtime.md](recompiler-runtime.md)) covers 1,282,141 instructions in 239,250
blocks of the eboot, still with **0 rejected** - a strictly larger set, so the verdict
stands a fortiori.

## Which dynarmic

dynarmic's upstream repository names are gone (`merryhime/dynarmic`, `dynarmic/dynarmic`
both 404; `lioncash/dynarmic` is a stale 2024 fork). We use the fork Vita3K actually runs
this game with: [Vita3K/external/dynarmic](../../third_party/Vita3K/external/dynarmic),
commit `86458a0b` (2025-10-16, 0BSD). It is already in the workspace and pinned by
Vita3K's own submodule, so the decoder we validate is the decoder that boots the game.

Two properties of this revision matter downstream:

* **No interpreter fallback.** `Translate` and `TranslateSingleInstruction` have no
  "just interpret it" terminal for A32: an instruction with no allocated encoding reaches
  `arm_UDF()`/`thumb_UDF()` → `RaiseException(UndefinedInstruction)`, which emits IR
  `A32ExceptionRaised` and ends the block. A decoding gap is therefore not silent — it is
  a block that cannot be lifted, which is exactly what the harness counts.
* **`Exception` values other than the three failure kinds are normal instructions.**
  `Yield`, `SendEvent`, `WaitForInterrupt`/`WaitForEvent`, `Breakpoint` and `PreloadData*`
  are raised on purpose for hint/WFE/BKPT encodings. The harness counts them separately
  (`expected exceptions`) so they cannot be mistaken for a gap.

## How the harness decides

[src/recompiler/walker/main.cpp](../../src/recompiler/walker/main.cpp)
links only the frontend (`ir/`, `frontend/A32/`, `common/` helpers, [mcl] assertions — no
backend, no CPU, no memory model) and supplies its own `TranslateCallbacks` that read the
decrypted ELF's `PT_LOAD` segments. Two walks:

1. **Linear walk** — step through every byte of every function in the census CSV
   (`data/census.csv`), translating **each instruction from its own
   address**. Translating from the instruction's own address is what makes the blame
   exact: a block is only counted as failed if it raised for *this* PC, so a failure can
   never be attributed to a neighbour.
2. **Reachable walk** — a worklist from every function entry, following the block
   terminals (`LinkBlock`, `LinkBlockFast`, `Interpret`, and both arms of `If`/`CheckBit`/
   `CheckHalt`) *plus* the call continuations the IR carries (`PushRSB`'s argument is the
   return location), to a fixed point. Indirect branches (`ReturnToDispatch`, `PopRSBHint`,
   `FastDispatchHint`) have no static target and end a path, so this walk is a *lower
   bound* on what the game executes — see "What this does not prove". The call
   continuations are what make it more than a lower bound for anything that returns:
   89,991 of the eboot's blocks come from terminals alone, and 239,250 from terminals plus
   returns.

`Block::ConditionFailedLocation()` **is** one, when the block starts with a conditional
instruction: dynarmic tests the condition before running the block and jumps there when it does not
hold, and that location sits inside an IT block where no terminal points. It is the one successor
that is not a terminal and not a return, and it accounts for 1,062 of the current 282,476 blocks.
The dump writes it as a `cond <name> <fail-location> failcycles=<n>` line, which is also what the
emitter needs to guard the block (docs/notes/recompiler-runtime.md, DECISIONS D34).

`Block::EndLocation()` is **not** a successor: for a block ending in an unconditional
branch it is the sequential next PC, not the branch target (verified with
`--dump 0x810202ce`). Walking to it was the first version of the reachable walk and it
made all 92 data sites look reachable.

The two walks disagree only on data, and the harness prints the crossover explicitly:

```
=== verdict ===
linear-only gap sites  : 92 of 92 (the rest are unreachable bytes)
reachable gap sites    : 0
PASS: every reachable instruction has dynarmic semantics
```

`--dump <addr>` prints the IR block dynarmic builds for the instruction at that address
(`DumpBlock`), which is how the frontend's view of any address can be inspected without
Ghidra.

## The 92 sites are data

`triage-gaps.py <elf> <harness-output>` gathers the two independent kinds of evidence:

```
  56  binutils: stmia
  18  binutils: rsb
   9  binutils: undefined
   6  binutils: illegal registers
   2  binutils: hlt
   1  binutils: cmp
   0  sites referenced by a word in the image
  92  sites total
```

* **Nothing points at them.** No 4-byte word anywhere in the image equals any of the 92
  addresses: no function pointer, no jump-table slot, no literal. Combined with the
  reachable walk (no direct branch reaches them either), there is no static path to them;
* **They look like data.** `0x7f7fffff` (FLT_MAX) and `0x7fffffff` (INT32_MAX) repeats,
  `0x55555556` (the magic constant for division by 3), `00 00` padding, and a
  four-byte-periodic table at `0x8117A0C8`;
* **binutils agrees where it matters.** Where binutils *does* decode something, it is
  decoding encodings the ARM ARM calls unpredictable, and dynarmic is simply strict about
  them where binutils' disassembler is lenient — the 75 dynarmic calls
  `UnpredictableInstruction` are 56 `stmia` (`0xC28F` is `stmia r2!, {... r2 ...}` — the
  base register in the list; `0xC000` is `stmia r0!, {}` — an empty list), 18 `rsb ... pc`
  (Thumb32 data-processing writing to PC outside an IT block) and 1 `cmp`. Of the 17 it
  calls `UndefinedInstruction`, binutils also rejects 9 (`undefined`), flags 6 as having
  illegal registers, and calls 2 `hlt` — an encoding the architecture relegates to
  debuggers, i.e. one dynarmic is right to leave as an undefined-instruction trap;

In other words the residual 92 are the census's linear size overrunning into literal
pools, which is the same class of finding as the ARM-flagged "functions" that average
8 bytes: Ghidra's function bodies are a superset of the code. It is *not* a frontend gap.

## Building and running

```
src/recompiler/walker/build.sh                      # -> build/frontend-coverage
tools/frontend-coverage/selftest.py build/frontend-coverage
build/frontend-coverage build/game/eboot.elf data/census.csv
```

The build takes its source list from dynarmic's own `src/dynarmic/CMakeLists.txt`, so it
cannot drift from the vendored revision; it excludes `backend/`, `frontend/A64/`, the
`a64_*` IR passes and the host-architecture leaves (xbyak/Zydis/oaknut/LLVM) that only
the CPU needs. 90 translation units, ~90 s.

`selftest.py` is the reason "0 gaps" can be believed. Three hand-built ELFs with
hand-written censuses:

| Fixture | What it proves |
|---|---|
| `udf` | an ARM and a Thumb instruction with no allocated encoding are both reported, at the right address and mode, with a non-zero exit status |
| `clean` | nothing is reported when there is nothing to report (both walks) |
| `pool` | a function that branches over two literal words: the linear walk reports 2, the reachable walk 0 — the distinction the whole verdict rests on |

## What this does not prove

* **Indirect-branch targets.** A block ending in `bx r3`, `pop {pc}` or a jump-table load
  has no static successor, so code reached only that way is outside the reachable walk. Three
  of the cases are recoverable and the walk now recovers them: a *call*'s continuation is in
  the IR (`PushRSB`); a table of function pointers in the image is read by `--pointer-table`,
  which the `DUMP` rule points at both the RW export table (`module_start` walks 745 of those)
  and the RX segment, where this module keeps its vtables (12,424 roots in total); and a
  `TBB`/`TBH` switch table is resolved from its encoding inside the census function that owns
  it (3,289 case roots). What is left are genuinely computed targets - `0x81256a08` and
  `0x81256a4e` are methods whose pointer exists nowhere in the image - and for those the run
  itself is the oracle (`--roots`, or `make round`). Measurements:
  [walk-convergence.md](walk-convergence.md), section 5.

  This is no longer hypothetical: the loading screen reaches a `switch`, a vtable method and a
  computed method pointer in its first 140M blocks, and each of them stopped the run before the
  mechanisms above existed.
* **UnpredictableInstruction is a decision, not a decode.** If one appears in reachable
  code we must define the behaviour ourselves (the enum exists so the host can). None
  appear today; the same is true of the hint instructions, which arrive as `Yield`/
  `SendEvent`/`WaitForInterrupt` and need a policy rather than a decoder.
* **`right.suprx`** has no census CSV (it is 12 KB of module glue); it was not walked.

## Why this is the right gate for Phase 3

The emitter only ever sees IR that dynarmic produced, so "the frontend covers the game"
is the precondition for "the emitter has nothing to special-case". A13 closes that: no
instruction in reachable code needs a hand-written decode, and the 92 outliers are data
the census should not have called code. The next Phase 3 steps — block discovery from the
eboot, the C emitter, flags-as-locals, 4 GB flat guest memory — can be written against
`IR::Block` without a fallback path for unknown encodings.
