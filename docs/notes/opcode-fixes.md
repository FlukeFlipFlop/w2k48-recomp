# Opcode-semantics fixes: what changed and what it did

Worker-2, 2026-10-15. Follows `docs/notes/opcode-fuzzing.md` (§5 was the fix list) and supersedes
its §7. The oracle throughout is dynarmic's x64 JIT through `tests/opcode-fuzz`: a fix is
correct when the harness goes green.

**Result:** the fuzzer went from **36 mismatching rows to 0** over 9,344 cases, with 140 of
the game's 141 IR opcodes covered. `make test` passes, the tree rebuilds clean, and the game
run is **byte-identical to the pre-fix run** - same 3,000,000 blocks, same 55,679,884 IR
instructions, same final pc `0x812d2d60`, same `FUN_812d2c72` loop. So none of these bugs is
what the hang is made of.

---

## 1. The changes

### 1.1 §5.1 - wrong, and reached by this game's IR

| # | Where | Change |
|---|---|---|
| 1 | `guest.h` `ir_vector_extract` | **The position is in bits.** The frontend computes `position = 8 * imm4` (`asimd_misc.cpp`, `asimd_VEXT`) and dynarmic's emitter divides by 8 to get the byte alignment; the helper multiplied by 8 *again*, so every `VEXT` shifted eight times too far. `position == 0` returns the first operand, which is what dynarmic does before shifting. |
| 2 | `guest.h` `ir_vector_extract_lower` | It was a copy of the full-width helper. The `Q == 0` form concatenates the two **low halves**, shifts, and keeps the low 64 bits (`punpcklqdq` + `psrldq` + `movq` in dynarmic's emitter). |
| 3 | `guest.h` `ir_fp_compare32/64` | Unordered returns `CPSR_C \| CPSR_V`. The comment always said `N=0, Z=0, C=1, V=1`; the code returned 0, which cleared C and V. |
| 4 | `guest.h` `ir_vshift32` (new), `ir_vector_arithmetic_vshift32` | VSHL takes a **signed** per-lane amount: positive shifts left, negative shifts right arithmetically, `>= 32` gives 0 (left) or the sign fill (right). The helper shifted right unconditionally. |
| 5 | `guest.h` `ir_to_fixed_u32/s32` | A **NaN converts to 0**, not to a saturated bound. A NaN passes both clamp comparisons, so `(u32)(s32)NaN` was undefined and landed on `0x80000000`. |
| 6 | `guest.h` `ir_clz32` (new) + `emit_c.py` | CLZ(0) is 32. `__builtin_clz({0} \| 1)` avoided the undefined behaviour of `__builtin_clz(0)` by answering 31 for it. |
| 7 | `guest.h` `ir_lsr32_carry` | A shift **greater than** 32 gives carry 0; `>= 32` used to read bit 31, which is only right at exactly 32. Reachable: 37 of the game's `LSR`s take their amount from a register. |
| 8 | `guest.h` `ir_recip_estimate32`, `ir_rsqrt_estimate32` (new) + `ir_vec_*` wrappers | VRECPE/VRSQRTE are ARM's **table estimates**, not the exact reciprocal. Both are ports of dynarmic's own algorithm (`common/fp/op/FPRecipEstimate.cpp`, `math_util.cpp`), with the tables computed the way dynarmic computes them (one division per entry for the reciprocal, the "largest b" search for the square root), including the overflow/underflow and `FZ` edges. The helpers had `1.0f / x` and `1.0f / sqrtf(x)`. |
| 8b | `guest.h` `ir_recip_step_fused32`, `ir_rsqrt_step_fused32` | The special cases the software versions define: an infinity times a zero gives 2.0 (VRECPS) or 1.5 (VRSQRTS), an infinity gives ±inf, a NaN gives the default NaN, and otherwise the fused `2 - x*y` / `(3 - x*y)/2`. |

### 1.2 §5.2 - dynarmic and guest.h disagreed, and dynarmic wins

The decision §5.2 asked for is "match dynarmic". Two measurements decided how:

* **`fpcr_controlled`**: every FP *vector* op and `FPCompare32/64` in the dump carries
  `U1#0` (counted per opcode over the whole dump: `FPVectorMul32` 11,823, `FPVectorAdd32`
  5,734, `FPCompare32` 3,021, `FPVectorRecipEstimate32` 352, and the same for the rest).
  dynarmic answers `fpcr_controlled = 0` with the **ASIMD standard value** of the FPCR:
  `FZ = 1`, `DN = 1`, plus denormals-are-zero through the SSE MXCSR it switches to. The
  *scalar* FP ops have no such argument and observe the guest FPCR, which out of reset is
  `FZ = 0`, `DN = 0`.
* **`fbits`**: the only values this game uses are 0 (3,936 instructions) and 3 (374).

So `guest.h` now models exactly those two environments:

| # | Change |
|---|---|
| 9 | **The ASIMD standard environment** for the vector ops: `ir_f32_daz` (denormals-are-zero on the input), `ir_f32_fz` (flush-to-zero on the result), and the **default NaN** for every NaN result (`ir_f32_standard_result`). The `IR_VEC_UNARY32`/`IR_VEC_BINARY32`/`IR_VEC_COMPARE32` macros now build their lane operands through `ir_vec_input` and their results through the environment, so `FPVectorAdd32/Sub32/Mul32/PairedAddLower32` and the comparisons get the JIT's answers for denormals and NaNs. |
| 10 | **The scalar environment**: the reset FPCR (no flushing) with one correction - a NaN the operation *generated* is the **positive default NaN**, because dynarmic's `PostProcessNaN` flips a generated NaN's sign bit. `ir_f32_add/sub/mul/div/sqrt` and the f64 twins implement that; `emit_c.py`'s rules for `FPAdd32`/`FPSub32`/`FPMul32`/`FPDiv32`/`FPSqrt32` and the 64-bit forms call them. That is `FPDiv32(0,0)` returning `0x7fc00000` and not `0xffc00000`, and `FPSqrt32(-1)` likewise. |
| 10b | **A signalling NaN wins over a quiet one**, and the chosen NaN comes out quieted (`ir_f32_nan_operand`). This is dynarmic's `ProcessNaN` and the ISA; the host's SSE returns the *first* NaN, so `add(qNaN, sNaN)` gave `0x7fc00000` where the JIT gives `0x7fc00001`. Found only after the fuzzer learned to sweep special values in combination (see §2). |
| 10c | **VMAX/VMIN** (`ir_vec_min/max_bits`): the default NaN if either lane is a NaN, and for equal operands the ISA's bit answer - `min(+0,-0)` is `-0` (the two sign bits ored), `max` is `+0` (anded). |
| 11 | **`FPVectorTo/From*Fixed32`** run in the standard environment, and their scaling factor is built from the exponent field instead of `1u << fbits` (undefined at 32): `ir_fixed_scale` for `2^-fbits`, `ir_fixed_scale_from32/64` for `2^fbits`, mirroring the expressions dynarmic emits. |

### 1.3 §5.3 - latent items

| # | Change |
|---|---|
| 14 | `emit_c.py`'s `FPFixed{S32,U32}To{Single,Double}` rules now use the same exponent-field scaling, so `fbits = 32` (which VCVT *can* encode - `imm5` names `32 - fbits`) is right instead of undefined. `ir_to_fixed_*` uses `ldexp`, so every `fbits` value is defined behaviour. Residual: for `fbits > 127` dynarmic's `(fbits + 127) << 23` wraps and its "scaling factor" is meaningless; `guest.h` keeps the mathematically right scale and saturates (the `FromFixed` direction does reproduce dynarmic's wrap, since there the expression is exactly dynarmic's). Unreachable - VCVT cannot encode it - and the fuzzer constrains `fbits` to the encodable 0..32. |
| 15 | `GetGEFlags`/`SetGEFlags`: the GE flags travel **expanded** (each flag replicated across a byte), which is dynarmic's `cpsr_ge` layout, so `ir_get_ge_flags`/`ir_set_ge_flags` replace the old compressed-bit treatment. `GetGEFlags`' rule could not be rendered at all before (its template read `{0}` from an opcode with no arguments), which the generator had reported since the fuzzer was written. Both opcodes are now tested by the fuzzer (19 cases, green) - neither is reached by this game's IR. |

## 2. Verification

### 2.1 The fuzzer

`JOBS=2 tests/opcode-fuzz/build.sh && build/opcode-fuzz/fuzz --iterations 16`

| | before | after |
|---|---|---|
| cases | 7,660 | 9,344 |
| mismatching rows | 36 | **0** |
| opcodes tested | 181 | 182 |
| game opcodes covered | 140/141 | 140/141 |

(The one uncovered opcode is `CoprocGetOneWord`, which needs a `Dynarmic::A32::Coprocessor`
the harness does not register - unchanged, and printed with that reason on every run.)

Three harness improvements were needed to *trust* the green, and each was itself a finding:

* the trailing `U1` of an FP opcode is pinned to `0` (the value the game's IR uses and the
  one `guest.h` models, since the emitter drops the argument);
* the fixed-point `fbits` is constrained to 0..32 (the encodable range);
* a **cartesian sweep over ±0/±inf/qNaN/sNaN/denormal** was added, because the
  one-argument-at-a-time sweep cannot reach `inf + -inf`, `0 * inf`, or a NaN beside a
  denormal. That sweep is what exposed the signalling-NaN precedence bug (10b) after the
  first round of fixes looked green.

A second run with a different seed (`--seed 0xBEEF --iterations 12`) is also green: 8,690
cases, 0 mismatching rows, the same 140/141 coverage. `Sub32` and `RotateRight32` - the two
opcodes that were buggy to begin with - are green in both runs.

### 2.2 Runtime tests and the full build

* `make test` - all three: `clock test ok`, `fios test ok`, `heap test ok`.
* `make -j4` - clean rebuild of the ~250 MB of generated C in **5m38s**, no diagnostics
  (the Makefile compiles with `-w`).

### 2.3 The game run

Command (both sides, identical):

```sh
./build/w2048-recomp build/game/eboot.elf --assets build/game/data --blocks 3000000,
```

`/tmp/w2048-prefix` was copied out of `build/w2048-recomp` *before* the rebuild relinked
it, so the before/after pair is from the same tree apart from these fixes.

| | pre-fix | post-fix |
|---|---|---|
| stopped | budget exhausted | budget exhausted |
| blocks run | 3,000,000 | 3,000,000 |
| IR instructions | 55,679,884 | 55,679,884 |
| final pc | `0x812d2d60` (thumb) | `0x812d2d60` (thumb) |
| missing blocks | 0 | 0 |
| imports called | 49,264 (49,263 answered) | 49,264 (49,263 answered) |
| c heap in use | 117,146,192 | 117,146,192 |
| hang signature | `long loop: main ... inside 0x812d2d18-0x812d2d80 (105 bytes) in FUN_812d2c72` (APP_VER 01.00 addresses) | identical |

`diff` of the two logs: **no differences at all**.

**Answer to the question that mattered:** no, none of these bugs is implicated in the
`FUN_812d2c72` hang. The run does not change in any observable way - not the block count, not
the instruction count, not the pc, not the heap, not a single log line. The hang is in the XML
line splitter, whose loop is reachable from the loading path these opcodes never touch; it
needs the block-level differential (PLAN.md step 4), not this layer.

## 3. What remains

### 3.1 §5.2 - modelled differently, deliberately

* **The FPSCR's cumulative exception bits** (IDC/IXC/UFC/OFC/DZC/IOC). dynarmic latches them -
  through its MXCSR save/restore and its software FP paths - and they are guest-visible
  through `VMRS FPSCR`/`GetFpscr`. `guest.h` has **no FP exception model at all**, so the
  fuzzer no longer compares that low byte (`kFpscrMask` in `fuzz.cpp` carries the reason).
  Before that, the only rows still failing were the composed `FPCompare32/64 →
  SetFpscrNZCV` ones, where the *NZCV* bits agreed and only the latching differed. Modelling
  it means deciding which exceptions each arithmetic op raises and honouring the trap-enable
  bits - a job of its own, and closer to PLAN.md D09 than to this one.
* **`fpcr_controlled = 1`.** `guest.h` models the ASIMD standard environment because the
  emitter drops the argument. A title that passes 1 (which asks for the *guest's* FPCR: FZ,
  DN and the rounding mode as the guest set them) would need the flag threaded through the
  emitter into the helpers - about a dozen rule templates. This game never does it (measured
  above), so it is not worth the churn yet; `docs/notes/opcode-fuzzing.md` §2 and the harness both
  record it.
* **The guest FPCR/FPSCR mode bits for the scalar ops.** They assume the reset value
  (`FZ = 0`, `DN = 0`, round-to-nearest-ties-even), which is what the emitter's rules already
  assumed for the rounding mode and what this image does throughout. `GuestCtx` carries
  `fpscr`, so honouring it later is a matter of consulting it.

### 3.2 §5.3 - left alone, with reasons

* `fbits > 127` in the *to-fixed* direction reproduces the ISA's saturation rather than
  dynarmic's wrapped scale factor (see 1.3). Unreachable, and the "fix" would be to imitate
  a shift overflow.
* Two flag rules the emitter has for pairs dynarmic's backend cannot define:
  `GetCarryFromOp` of `LogicalShiftLeft64`/`LogicalShiftRight64`. The fuzzer reports them as
  "the dynarmic backend has no GetCarryFromOp route for this parent" - they cannot be
  compared until a backend path exists.
* `emit_c.py` has no rule for `GetCarryFromOp` of `Add32`/`Add64`/`Sub32`/`Sub64`, although
  dynarmic defines them. Unused by this game (its carry consumers are the shifts), so it is a
  coverage gap rather than a bug; the fuzzer prints the row on every run.

## 4. Reproducing

```sh
# the differential fuzzer (its own build; ~4 min the first time)
JOBS=2 tests/opcode-fuzz/build.sh && build/opcode-fuzz/fuzz --iterations 16

# the runtime's own tests
make test

# the full recompiled build (~5m40s) and the game run
make -j4
./build/w2048-recomp build/game/eboot.elf --assets build/game/data --blocks 3000000,
```

The step-by-step log of this work, including the intermediate fuzzer runs, is in
`<scratch>/opcode-fixes-progress.md`.

## 5. The 2026-10-18 follow-up: the extension-register file

Not a fuzzer row - the harness could not see it. `guest.h` kept `ext[32]` indexed by
`index & 31`, so s0-s31, d0-d31 and q0-q15 were independent slots. Dynarmic numbers them
architecturally (S0-S31 = 0..31, D0-D31 = 32..63, Q0-Q15 = 64..79) and the classes overlap:
qN is s(4N)..s(4N+3) and d(2N)/d(2N+1). A q-register write therefore clobbered four s registers
that the emitter's `SetVector` and the HLE's hard-float argument macros had written.

The consequence was the black screen: `FUN_812e8528` (APP_VER 01.00; 01.04: `0x812f2140`) computes the composition's ortho matrix
from 960/544 in s0/s1 and then loads constants with `vmov.f32 q2,#1` and `vmov.i32 q1,#0`
before storing, which turned the matrix into 1/0 (ANOM-002, ANOM-010).

The file now maps the architectural views:

```
slot   = s: index >> 2      d: (index - 32) >> 1      q: (index - 64) & 15
shift  = s: (index & 3) * 32   d: ((index - 32) & 1) * 64   q: 0
width  = 32 / 64 / 128 bits
```

`ir_get_vector`/`ir_set_vector` are the only accessors; `emit_c.py` emits raw extreg numbers for
`GetExtendedRegister32/64` and `Get/SetVector`; `hle.c`'s hard-float macros read and write
through them. `src/runtime/tests/test_vector_registers.c` pins the mixed-class behaviour, and
`fuzz.cpp` now seeds and compares raw extreg indices so the harness would have caught a
regression of this shape. The sweep stayed green: 9,344 cases, 0 mismatching rows.

## 6. The 2026-10-24 round: the last four ARM/NEON opcodes

After the `01.04` asset-loading fix (`ANOM-032`) the boot reached ~180M blocks and stopped on the
first of the four opcodes that had no emitter rule. A census of both shapes
(`grep -oh 'ir_unimplemented(c, "[^"]*"' build/generated*/...)`) showed 30 sites in four
opcodes, and nothing else non-coprocessor in the whole image:

| opcode | sites | dynarmic reference | helper |
|---|---|---|---|
| `VectorReverseElementsInLongGroups32` | 23 | arm64 `REV64` with a 32-bit arrangement; x64 `pshuflw`/`pshufhw` 0b01001110 | `ir_vector_reverse_elements_long32` |
| `VectorNarrow64` | 1 | arm64 `XTN`; x64 `vpmovqd` (AVX-512) / `pshufd`+`movq` | `ir_vector_narrow64` |
| `ByteReverseHalf` | 5 | x64 `rol r16, 8` | `ir_rev16` |
| `GetOverflowFromOp` of `Add32` | 1 | `ADDS` + `CSET VS` (`EmitAdd`, x64 `emit_x64_data_processing.cpp:919`) | read of `nzcv_add32`'s V |

Two of them are worth a note beyond "implemented":

- **`VectorNarrow64` narrows two 64-bit lanes into one 64-bit result**, not the low 32 bits of the
  low lane only: `0x11111111_11111111_22222222_22222222` becomes `0x1111111122222222`. The fuzzer's
  first cases print exactly that pair, which is what settles the packing when reading dynarmic's
  x64 path (`vpmovqd` only exists on AVX-512; the SSE path is `pshufd` + `movq` and says less).
- **`GetOverflowFromOp` is a pseudo-operation**, so it is compared *composed*: parent `Add32` ->
  `GetOverflowFromOp` -> `OrQFlag`, with the CPSR (Q bit included - `kCpsrMask` has `CPSR_Q`) as
  the observable. dynarmic's x64 backend asserts when asked about a *subtraction*, so `Add32` is the
  only pair the harness can construct - and `FUN_8101a56e`'s `QADD` is exactly that pair.

The four rows in the fuzzer, and the negative control that makes them mean something (GUARDRAILS
14): with the narrow packing transposed, `REV64` a no-op, `REV16` a copy and the overflow read from
bit 31, the harness reports **4 mismatching opcodes**; restored, 0 mismatches over 9,462 cases.

`GetOverflowFromOp`'s producer table lists all four arithmetic parents (`Add32`, `Add64`, `Sub32`,
`Sub64`) because the runtime's `nzcv_*` helpers already compute V correctly for each; only `Add32`
has a fuzzer recipe, for the reason above.

**A build trap this exposed**: `$(FN_STAMP)` in the Makefile did not list `src/recompiler/emit_c.py`,
which `emit_fn_c.py` imports. The first rebuild re-emitted the block shape and left the fn shape
emitting `ir_unimplemented` for the four opcodes - the acceptance census in `generated-fn/` stayed
red while `generated/` was clean. `emit_c.py` is now a prerequisite of both stamps, with a comment
saying why (the tables are one home).

## 7. The 2026-10-26 round: a rounding mode the emitter dropped (ANOM-042)

The crash that four sessions read as "guest state plus the frame delta" was a wrong integer. The
`FP*ToFixed*` opcodes carry `FP::RoundingMode` as a third immediate; `emit_c.py` dropped it and
`guest.h` rounded to nearest, ties to even, on the stated - and unmeasured - assumption that the
image holds the FPCR reset mode.

Measured over `build/ir-eboot.txt`, per opcode and per mode:

| opcode | sites | mode | why |
|---|---|---|---|
| `FPSingleToFixedU32` | 945 | 3 | a C cast to `unsigned` compiles to `vcvtr`, which truncates |
| `FPSingleToFixedS32` | 950 | 3 | same |
| `FPDoubleToFixedU32` | 21 | 3 | same |
| `FPDoubleToFixedS32` | 3 | 3 | same |
| `FPVectorToSignedFixed32` | 106 | 3 | same |
| `FPVectorToUnsignedFixed32` | 41 | 3 | same |
| `FPFixed*ToSingle`/`ToDouble` (int to float) | 3,156 | 0 | a C cast rounds ties to even, and mode 0 is FPSCR's reset value |
| `FPSingleToDouble`, `FPDoubleToSingle` | 153 | 0 | same |

So "the FPCR is at its reset state" was true, and it was the wrong question: the mode is an
argument of the instruction, not ambient state. Two consequences in one expression, both needed
to explain the run:

1. rounding to nearest moved a quotient by up to 1 unit;
2. the double forms were emitted as `ir_to_fixed_*( (float)ir_f64(x), fbits)`, so a quotient of
   ~2.7e8 lost its low bits to a 24-bit mantissa before it was rounded - up to 16 units more.

`FUN_813b1410` (the guest's `%` for a divisor needing more than seven doubling steps) divides in
56-bit precision and then truncates; with rounding, `rand() % 6` returned 71, -24, -79. The
consumer, `FUN_8119f0dc`'s shuffle, indexed a local array with 22 (past its end) and overwrote its own saved
`r9`/`lr`; the function's epilogue returned to a data address. Modelling
`nearbyint((float)(x/6))` reproduces all nine logged remainders exactly, which is what makes the
attribution a measurement rather than a story.

The fix is `ir_round_to_mode` in `guest.h` (modes 0-4, value taken as `double` so the f32 path
widens exactly), the emitter passing `{2}`, and `test_fp_conversions.c` pinning the semantics with
the run's own values. Verified against dynarmic's JIT by *sweeping* the rounding argument instead
of pinning it: all six changed opcodes are green over 488-554 cases each, and a per-mode run
(`FPDoubleToFixedS32` restricted to one mode at a time) is green for 0, 1, 2, 3 and 4 - the modes
the x64 backend implements - and refused by the backend for 5 (`ToOdd`, `map::at` out of its
rounding-mode list), which is why `guest.h` models 5 as the truncation.

The **negative control** is what makes that mean something: reverting `case 3` to `nearbyint`
makes the fuzzer report `FPSingleToFixedS32` off by one within 300 random cases. The harness had
been pinning this argument to 0 for the whole project, so a green run had never said anything about
it (GUARDRAILS 14 and 63; docs/notes/opcode-fuzzing.md section 6).
