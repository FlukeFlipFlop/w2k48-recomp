# Code generation quality: why the batch is large, and the plan to make it native-shaped

Layer: our emitter (`src/recompiler/emit_c.py`, `emit_fn_c.py`) and `src/runtime/guest.h`, as compiled
by gcc 13 `-O2 -ffp-contract=off` for x86-64. Measured 2026-11-06 on the function-level batch in
`build/generated-fn/` and the live binary of 2026-11-06 09:56. Status: **plan; phases 0-2 done
2026-11-06 (see "Task verdicts" below), phase 3 (register promotion) piloted with no gain, see "Task verdicts"** (PLAN.md P6). The staged plan, targets (Steam Deck primary, Raspberry Pi 4 stretch) and task briefs
are in the private notes; the phases below are its stage 2.

Two goals: generated code that the host compiler can optimise like ordinary C, and analyses that
leave behind facts a later decompilation can use (function signatures, ABI conformance, idioms).

## What a guest function becomes (measured)

`FUN_812fc59a` ("ComputeTransform", the animation code, ~3% of a race profile - docs/notes/performance.md):

| stage | size |
|---|---|
| guest code | 3,666 bytes of Thumb-2, 162 blocks |
| dynarmic IR | 18,983 IR ops (sum of `instructions_run +=` in the emitted function) |
| emitted C | 8,225 lines |
| x86-64 | 31,518 instructions (`gdb disassemble guest_fn_gen_812fc59a`) |

Most of the growth happens before gcc runs. In that one function:

| helper / pattern | uses |
|---|---|
| `ir_get_vector` (read of an S/D/Q view of `c->ext[]`) | 2,668 |
| `ir_write8_impl` | 1,447, nearly all fed by `ir_lsr64((u64)ir_get_vector(c, N), 0/8/.../56)` |
| `ir_lsr64` | 1,424 |
| `ir_set_vector` | 1,208 |
| `c->r[...]` | 2,004 |
| `ir_read8_impl` | 559 |

Across the whole batch (38,064 functions; emitted C was 6.94 M lines when this table was first
written - see "Line counts" below for the later numbers):

| pattern | count |
|---|---|
| byte store of one lane of a vector register (`ir_write8_impl(c, a, (u8)...ir_lsr64((u64)ir_get_vector...`) | 97,952 of 120,619 byte stores |
| `ir_get_vector(` / `ir_set_vector(` | 366,603 / 232,384 |
| `c->r[` | 2,522,415 |
| `c->cpsr = ` | 269,941 |
| `c->blocks_run += ` | 300,236 (one per block) |

### Cause 1: vector memory ops are split into bytes by the frontend

A `vst1.8 {d16-d17}, [r6]` reaches the emitter as 16 `WriteMemory8` ops, each with its own
`GetExtendedRegister64` and shift. Copies of 16-byte structs and matrices to the stack are compiled
this way. `vpush`/`vpop` arrive as one 32-bit store per S-register. This is the IR's shape, not
gcc's, and it can be fixed in the emitter: a run of byte stores to `a, a+1, ...` of the lanes of one
register is one 64-bit store.

### Cause 2: the register file and counters cannot stay in host registers

Every guest store is `*(u32_unaligned*)(c->mem + addr) = v` through a `may_alias` type, so gcc has to
assume it may have changed any field of `*c`. After each store it reloads `c->mem` (offset 0), the
registers it needs (`c->r[]`, offset 0x8) and `blocks_run`/`instructions_run` (0x368/0x388, checked
with `offsetof`), and stores the counters again. In `guest_fn_gen_812e3bd8` (the pool allocator)
roughly a third of the instructions have an operand relative to the context pointer; that count is a
regex over the disassembly, so read it as an order of magnitude.

The aliasing is impossible in fact: every `GuestCtx` lives in `threads[]`, a static array in host
`.bss` (`thread.c:28`), and guest memory is a separate 4 GiB `mmap` (`main.c:1771`, or the renderer's
region under `LIVE=1`). The compiler is simply never told.

### Cause 3: flags are committed every time

Flag *computations* are per-value locals (D03), but every `SetCpsrNZCV` and friends stores to
`c->cpsr`, and every condition reads `c->cpsr` back. A30 ("flags as locals let the compiler drop
them") holds only for the computation, not for the commit.

## Task verdicts (native-perf stage 2, 2026-11-06)

Gate numbers are in
[performance.md](performance.md) ("Native-perf baseline and task 9").

- **Task 12 (register promotion, `FN_PROMOTE`): no gain, stays 0.** Pilot of the top 10 non-overlaid race
  functions: +3.7 % samples, static x86 +4 %, ctx operands -14 %. Cause 2 above was a static count, never a
  cycle measurement. Numbers and reasoning: [performance.md](performance.md) ("Register promotion pilot").

**Line counts.** The 6.94 M above is not reproduced. Task 4's census counts 6,529,383 lines of function
bodies (header line through the blank line before the alias, excluding the table and header files) on
`build/generated-fn/`; task 9's `gen-base` regeneration with the old arguments has 6,643,575 lines
over the whole directory. The 114 k difference is presumably the table, header and blank lines (not checked). The old 6.94 M is
probably from before `--elide-dead-flags` (which took 7.17 M to 6.81 M) or from a different counting
rule, and was not traced. Use the census number for per-function work and the directory total for
batch size. The other batch counts (lane stores 97,952, `c->r[` 2,522,415, `c->cpsr =` 269,941,
`blocks_run +=` 300,236) were reproduced exactly by the private codegen census tool.

**Task 9 - vector memory fusion: adopted, `FN_FUSE=1` is the default.** Fuses 8 byte stores/loads of
one D register into a 64-bit access, and `vpush`/`vpop` S-pairs into one 64-bit access
(`src/recompiler/emit_fn_c.py`, `fuse_vector_memory`; batch only). `instructions_run` still counts the
original IR ops (the pass works on a copy of the list), so the guest clock is unchanged. Whole batch:
lane stores 97,952 to 0, `write8` 120,619 to 22,667, `read8` 123,685 to 17,237, `ir_set_vector`
232,384 to 121,259, C text 276.5 MB to 247.1 MB. Census function `0x812fc59a`: 8,225 to 4,681 lines,
x86 31,518 to 22,736 instructions (-28 %). Fused: 12,244 byte-store runs, 13,306 byte-load runs (all
the zero form), 4,199 S-pair stores, 4,677 S-pair loads. Gates: 27 unit tests, the 5,438 changed real
blocks evaluate equal, G3/G4/G4b pass and the 9 B-block stderr is identical to the baseline. Knob
off (`FN_FUSE=0`) regenerates the old batch byte for byte. Known gap: fused 64-bit S-pair loads are
invisible to the read watch (ANOM-056, private notes). Leftover ideas: a typed store for D/S views
in `ir_set_vector` (121k sites remain), `vst1.32`/`vld1.32` lane runs and `vstm` with odd S starts,
scalar `LDRB`+`ORR` byte assembly into unaligned loads.

**Task 10 - dynarmic's IR passes: rejected.** The `jit` pipeline (polyfill, naming, GetSet elimination,
DCE, constmem, constprop, identity) removes 34.7 % of the IR ops (7.04 M to 4.59 M, almost all
`GetRegister`/`SetRegister`/`GetExtendedRegister64` pairs), but gcc `-O2` and `--fold-temps` already
remove those, so x86 moves by -2.5 % to +0.9 % on non-vector functions. Why it is rejected:
1. it breaks task 9's shapes: GetSet elimination drops 7 of the 8 per-byte `SetExtendedRegister64`
   of a load run and constprop folds the shift-by-0 of a store run, so load8 runs go 13,306 to 0 and
   store8 runs 12,244 to 5,154; on the census list the result is +7.6 % x86 instructions
   (59,862 to 64,428), `0x812fc59a` +24 %;
2. the emitter needs three additions first (it crashes on the `nzcv#empty` marker; `VectorZeroUpper`
   and `GetCFlagFromNZCV` are unmapped), and the batch emitter had not finished after 15 minutes of
   CPU on the optimised dump (raw: 2.5 minutes), cause undiagnosed;
3. `A32GetSetElimination` treats registers as observable only at block end, so mid-block observers
   (`W2048_WATCH`, fault reports) would see stale `c->r[]`, and the IR op count that drives the guest
   clock (3.75 ns per op) would drop 35 %.
If it is ever revisited: emit the original op count as a constant carried by the dump (an `ops N`
header line), run fusion before the passes, and only then run G3 with `--slice 0`. The register and
flag part of the gain belongs to phase 3, which does it across blocks. The walker keeps
`--ir-opt` / `--ir-opt-dump` / `--ir-opt-stats` (default output unchanged, `cmp` identical).

**Task 11 - `restrict` and a local `c->mem`: `FN_RESTRICT` stays 0.** With `restrict` alone gcc output is
unchanged; `restrict` plus `u8* const m = c->mem` removes 1.1-4.4 % of x86 instructions and 9-11 % of
the context-relative operands in the two larger functions, and adds 2.6 % to the small one. The
remaining context traffic is `c->r[]`, `cpsr` and the counters, which is phase 3. The knob and the
`ir_{read,write}{8,16,32,64}_m` helpers in `guest.h` stay in the tree, off (`-r1` only in the
stamp when on).
**Audit hazard, carried to phase 3:** `restrict` is valid in practice, not by the letter of ISO C.
`thread.c` writes `running->ctx.r[0]` (and `r[13,0,14,15,t,faulted]` at thread start, and
`ctx.r[0]` of waiters in wake, timeout and signal-all) through `threads[]`, a pointer not based on
`c`, while the caller's `c` is live. This is safe only because those writes happen inside
`hle_call_import` / `hle_call_indirect`, out of line in another translation unit, so gcc must assume
the call changes `*c`. LTO or inlining of the HLE would turn it into a miscompile. For promoted
locals the same fact means: spill before and reload after every call that can yield or reach the
scheduler, and never rely on `restrict` or on whole-program analysis.

**Task 4 - the census tool** (private tooling) measures the nm/objdump of the
`guest_fn_gen_<addr>` weak alias, which still holds the emitted body when an overlay owns
`guest_fn_<addr>`. Its x86 counts exclude gcc's `.cold` split parts, and its `ctx_ops` figure is a
heuristic (operands based on the register that received `rdi`).

## Compile cost

A full batch rebuild is one-time per emitter change: about 12 minutes at `-j4`, with a peak of
~10 GB of 15. This plan changes the emitter repeatedly, so the pilot uses an allowlist to keep
iteration fast. The real risk is not time but memory: if promotion grows gcc's per-unit footprint
(functions of 30k instructions, many locals live across a large CFG), `-j4` fails with OOM rather
than slowing down. Record `/usr/bin/time -v` peak RSS per unit in every phase. If it grows, raise
the number of units (`chunk_texts`) before lowering `-j`.

## Plan

Each phase ends with the same gate unless stated otherwise:

- `make test`;
- the opcode fuzzer (`bash tests/opcode-fuzz/build.sh`), with output identical to the baseline;
- the D39 equivalence check (20M-block `01.04` boot, byte-identical stderr with
  `W2048_FN_DISPATCH=1` and without);
- the 9 B-block offline run (`W2048_FN_DISPATCH=1 --rand-seed 43`), byte-identical to the baseline;
- the seed-43 attract race (`python3 tools/nav.py run recipe_attract_loop --attract-timeout 5
  --rand-seed 43`), with guest ms read from the pacing log and checked by eye.

Throughput: 100M blocks offline, `W2048_FN_DISPATCH=1` (the 2026-11-02 baseline in
docs/notes/performance.md).

### Phase 0 - baseline and census (no code change)

- The census tool (private tooling): for the top 50 functions of a `W2048_PROFILE_FN=1` race profile, print
  guest bytes, blocks, IR ops, C lines and x86 bytes (from `nm -S`), plus the pattern counts above.
  Re-run it after every phase; it is the instrument that says whether a change landed.
- Baseline: race guest ms (two runs), 100M-block throughput, batch build time and per-unit peak RSS.
- Stop: numbers recorded here.

### Phase 1 - tell the compiler the truth (cheap probe, ~1 day)

- Emit `GuestCtx* restrict c` on every `guest_fn_*`, and load `c->mem` into a `u8* const` local at
  function entry. The ISO C `restrict` rule fits: a pointer computed from `c->mem` is not "based on"
  `c`, and it never aliases `*c` (see Cause 2).
- Check: re-disassemble `812e3bd8`, `812fc59a` and `812e7d54` and count context-relative operands
  against Phase 0.
- Stop: if gcc does not drop the reloads, keep the change only if it is neutral, and go to
  Phase 3, which does not depend on alias analysis.

### Phase 2 - fuse split vector memory ops (emitter peephole)

- A pass over each block's IR before C emission. It fuses a run of `WriteMemory8`/`ReadMemory8` on
  consecutive addresses, whose values are the lanes of one extended register in order, into one
  `WriteMemory64`/`ReadMemory64` (or 2x64 for a Q register). It does the same for 32-bit S-register
  runs (`vpush`/`vpop`).
- Conditions: no other memory op, call or import between the ops; addresses provably consecutive
  (same base temporary + constant). Flat memory has no faults part-way through, and `--watch`
  samples after each block, so the guest cannot see the difference.
- It lives in the shared op translation, so the block emitter and the batch both get it, and the
  fuzzer covers `VST1`/`VLD1` single instructions.
- Stop: the census shows the 97,952 lane-byte stores (and their loads) gone, and the gate passes.

### Phase 3 - register promotion (`FN_PROMOTE=1`, the main item)

- **3a. Core registers and flags.** In each emitted function, `r0..r14` (only those the function
  touches), the NZCV word and `c->mem` become C locals, loaded once at the top. That is enough,
  because every entry location goes through the one `switch (entry_loc)`. They are written back
  (only the ones the function writes) and reloaded (only the ones used afterwards) around every
  sync point:
  - direct calls to other `guest_fn_*`;
  - `hle_call_import` / `hle_call_indirect`;
  - the yield/unwind path;
  - every `return`.
  `r15` stays in `c` because the dispatcher reads it.
- **3b. Counters.** `blocks_run`/`instructions_run` are accumulated in locals and flushed at the
  same sync points and before each hoisted `ir_chain_full`, which compares against
  `blocks_run + import_blocks`. The stop block of a chain must not move: that is what D39's
  equivalence checks.
- **3c. Pilot, then all.** `FN_PROMOTE_LIST=<file>` takes the top functions from the Phase 0 profile.
  Measure the race, compile time and peak RSS, then turn it on for the whole batch.
- **3d. Vector registers.** `c->ext[]` as `u128` locals with the S/D/Q view arithmetic on locals.
  This is a separate step with its own fuzzer pass, taken only if the census still shows
  `ir_get_vector` traffic after 3a.
- **3e. ABI-aware call boundaries (optional).** Assume AAPCS at direct calls: only
  `r0-r3, r12, lr, cpsr` are clobbered, and `r4-r11, sp` survive. Then callee-saved locals need
  neither a write-back nor a reload. This is an assumption about the game's code, so it ships
  with an invariant: a checking build (`W2048_CHECK_ABI=1`) compares `r4-r11, sp` before and after
  every call and names each callee that breaks it. Callees that break it stay on the
  conservative path.
- Stop: the race's guest ms and the 100M-block throughput are recorded with the pilot and with
  the whole batch. If the pilot shows < 10% on its own functions, stop after 3a and record why.

### Phase 4 - by-products for decompilation

The analyses Phase 3 needs are function facts that decompilation also needs. Emit them instead of
discarding them:

- per function: the registers read before they are written at entry (arguments), the registers
  live at return (`r0`/`r1`, `s0`/`d0` - hard-float, GUARDRAILS rule 2), the callee-saved set from
  the prologue push, the stack frame size, and whether 3e's checking build saw it break AAPCS;
- written to `build/fn-signatures.csv`, then cross-checked against Ghidra's prototypes
  (`data/census.csv`). A disagreement is a lead for the private decompilation notes, not a
  fact (D18);
- idioms named in the emitter where Phase 2's pass already matches them (struct copy, 4x4
  multiply), so emitted code calls a named helper an overlay author can recognise;
- emitted code reads as `r4 = ...` instead of `c->r[4] = ...`, which is closer to Ghidra's output
  and to what an overlay (D40) is written against.

This is still L0 in the terms of the private decompilation estimate (machine-only, provable by trace). It makes
L1/L2 cheaper but does not start them.

## Portability

Nothing in this plan is x86-specific. Promotion helps more on AArch64, which has 31
general-purpose registers to x86-64's 16. The generated C and `guest.h` are GNU C11 (`__int128`,
attributes) that gcc and clang build for AArch64. What is host-specific today:

| item | where | on another host |
|---|---|---|
| SSE fast path for NEON float add/sub/mul | `guest.h`, behind `#if defined(__SSE2__)` | the scalar fallback is correct but slower. An AArch64 fast path can be simpler: AArch64 NEON with FPCR.FZ/DN set matches ARMv7 ASIMD's standard FP environment |
| `ucontext` fibers | `thread.c` | glibc AArch64: fine. macOS: deprecated but present. Android bionic: absent, needs a small hand-written context switch |
| 4096-byte page constants | `gxm_capture.c`, `main.c:213`, `FIBER_GUARD_BYTES` | Apple Silicon and some AArch64 kernels use 16 KB pages; read `sysconf(_SC_PAGESIZE)` |
| `mmap`, `SIGSEGV` page-protection dirty tracking | runtime and the ported renderer | OS-specific, not architecture-specific (Windows needs `VirtualAlloc` and a vectored handler; Vita3K already has both) |

Rule for this work: every intrinsic goes behind an `#if` with a portable fallback, and every page
size comes from the OS. Nothing has been built for AArch64 yet. D17 keeps Linux x86-64 first, and a
cross-compiler is not installed (ask before adding one).

## Sources

- Prior art, not yet checked against its source: XenonRecomp (Xbox 360 PowerPC -> C++) has config
  switches that keep groups of registers in locals instead of the context struct, including an
  ABI-based "non-volatile as local" variant. That is the same transform as 3a/3e. Check its
  README and generator before relying on details.
- N64Recomp, from memory and also unchecked: it keeps registers in a context struct (`ctx->r4`)
  and relies on the compiler. That is the shape we have now.

## Task 14' verdict (2026-11-07)

Vector op cost was the `u128 <-> __m128i` memcpy (store-forward failure) plus a seven-instruction integer guard, not the `c->ext`
slots; fixed in `guest.h` (register conversions, float-compare guard). Guest bucket -10 % in the race, semantics identical
(G2, G3, framehash). Task 14 (promotion of `c->ext`) stays unneeded. Numbers: docs/notes/performance.md "Task 14'".

## E2: 128-bit vector values (`--vec`, `FN_VEC=1`; task E2, 2026-11-07)

- Problem: a `u128` IR value is a GPR pair. Every SSE helper split and rebuilt it (movq, punpcklqdq, movhlps), `ir_set_vector` of a q register was
  two 8-byte stores, values spilled as two halves and reloaded as one 16-byte vector (failed store forwarding), and the lane helpers were GPR loops.
- Design: `vec128` (= `__m128i`) is the C type of a U128 IR value under `--vec`; `irv_*` in guest.h are the opcode helpers on it (SSE2 native where exact
  and cheap, otherwise convert and call the u128 helper). `irv_get/irv_set` keep the register file in `ctx->ext` (S/D views untouched): a Q read is two
  8-byte loads, a Q write one 16-byte store. Why not vector locals for the slots (26-1): S/D-view writes into a vector local cost a store/merge/reload each.
  The emitter forwards `SetVector qN, vK; ...; GetVector qN` inside a block when no S/D/Q write to the slot intervenes (`plan_vec_forwarding`).
- Without SSE2 (or with `-DW2048_NO_SIMD`) `vec128` is `u128` and `irv_*` are the u128 helpers, so the same generated C compiles on AArch64.
- Tests: `src/recompiler/tests/test_vec.py`; src/runtime/tests/irv_diff.c and tests/opcode-fuzz/{gen_rules_vec.py, build_vec.sh, build_nosimd.sh} (the opcode
  fuzzer from the --vec tables). Overlays are not regenerated and do not benefit until re-transcribed.
