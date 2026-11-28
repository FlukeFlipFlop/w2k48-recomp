# The HLE calling convention: what the layer must read, and what was wrong

The runtime answers an import by reading the guest context directly (`GuestCtx` in
[guest.h](../../src/runtime/guest.h)), so an HLE handler *is* the calling convention: there is no
compiler between the guest's call and the handler to place a `float` in the right register class or to
split a `u64` across a pair. Getting that wrong is silent - the handler returns 0 and the game carries
on with a wrong value.

It cost a round of renderer work. `sceGxmSetViewport` was reading its six floats out of `r1..r6`, and
for as long as the runtime had existed that produced a 0x0 viewport; the symptom surfaced as
`Game is using a viewport with negative width!` in the renderer's log, and was chased as a renderer
bug. The trace that named it:

```
gxm: set viewport r1..r6 0.000 -0.000 -0.000 0.000 0.000 0.000 | s0..s5 480.000 480.000 272.000 -272.000 0.500 0.500
```

480/272/-272/0.5 is the default viewport the emulator's own capture carries. The integer registers held
nothing the caller had passed. The same trace on libm (`W2048_TRACE_MATH`) showed `tanf` being called
with 0.567232 while the layer computed `tanf(-5.07e-38)`: **every float and double libm call had been
answering from garbage.**

## The rule

The Vita's code is **hard-float** (AAPCS with VFP argument passing):

| guest prototype says | the value is in | a handler must use |
| --- | --- | --- |
| `float` / `double` argument | `s0..s15` (a `double` in `d0..d7`) | `hle_farg(c, n)`, which reads `s<n>` |
| `float` / `double` return | `s0` / `d0` | write `c->ext[0]` |
| integer argument | `r0..r3`, then the stack at `[sp]` | `hle_arg(c, n)` |
| 64-bit integer argument | an **even** register pair (`r0:r1`, `r2:r3`), skipping one register when only one is left, then the 8-byte aligned stack slot (AAPCS double-word alignment) | `hle_arg64(c, even_index)`: the pair, not one index |
| pointer to anything | `r0..r3` / stack, as an integer | `hle_arg` |
| struct by value | split over the arguments, four bytes per register | unpack, do not use `hle_arg` |
| varargs tail | the stack, plus the VFP save area | not modelled: `snprintf`/`vsnprintf` have their own handler |

The recompiled code does not marshal anything into the integer registers before it calls an import,
which is why this matters: the import stub is a branch, and the handler sees the caller's registers
exactly as the guest left them.

## What is fixed

| import | what was wrong | how |
| --- | --- | --- |
| `sceGxmSetViewport` | six floats read from `r1..r6` | `hle_farg(c, 0..5)` |
| `sceGxmDepthStencilSurfaceSetBackgroundDepth` | `float depth` read from `r1` | `hle_farg(c, 0)` |
| `SceLibm` `sinf`/`cosf`/`tanf`/`asin`f/`acosf`/`atanf`/`sqrtf`/`fabsf`/`floorf`/`ceilf`/`expf`/`logf`/`log10f`, the two-argument `atan2f`/`powf`/`fmodf`, their `double` counterparts, and `_FSin`/`_FLog` | argument read from `r0`/`r1`, result written to `r0` | `HLE_MATH1`/`HLE_MATH2` take their arguments from the VFP registers and return in `s0`/`d0` |
| `_FSin` | treated as `sinf`: the tag in `r0` was ignored, so every cosine in the game was its sine (ANOM-026) | `tag == 1 ? cosf : sinf`, the selection Vita3K's `_FSinx` makes; see "`_FSin` takes a tag in `r0`" below |
| `_FLog` | the tag in `r0` was ignored, so every `log10f` (`_FLog(x, 1)`, the audio path's gain curve) was a natural log 2.303x too large | `0 -> logf`, `1 -> log10f`, `-1 -> log2f`, the tags the C library's own entry points pass; see "The fast libm family" below |
| `_Log`, `truncf`, `pow` | not in the table at all: each answered -1 in `r0` and left `s0`/`d0` at the argument, so the caller's `x - truncf(x)` was 0 and `pow(x, y)` returned `x` | `_Log` (`double`, with the same three tags), `truncf` (`HLE_MATH1`), `pow` (`HLE_MATH2`, `double`) |
| `_FDtest` | read `r0`'s *bits* as the float and used an inferred classification (NaN as 1), where `fpclassify` passes a **pointer** and its callers compare against 2 | `short _FDtest(float *)`: read the float through the pointer, answer `_NANCODE` 2, `_INFCODE` 1, `_FINITE` -1, `_DENORM` -2, 0 for zero |
| `sceTouchRead`/`sceTouchPeek` | answered 0, i.e. "no buffer was filled", and `sceTouchPeek` was not in the table at all (it answered -1). The SDK says the return is the number of **buffers** filled, "between 1 and nBufs", and Vita3K clamps it to at least 1: an untouched panel fills one buffer whose `reportNum` is 0, which is the only way a caller can tell "no touch" from "a touch I missed" | returns 1, zeroes every buffer it claims, and fills `report[0]` from the live port when the front panel is being touched. `SceTouchData` is 0x90 bytes (u64 timestamp, u32 status, u32 reportNum, 8 x {id, force, x, y, reserved[8], info}), statically asserted |
| `SceSystemGesture`: `sceSystemGestureCreateTouchRecognizer`, `...UpdateTouchRecognizer`, `...GetTouchEventsCount`, `...GetTouchEventByIndex`, `...ResetTouchRecognizer` | every one was `hle_zero`, and the create call answered a fabricated positive **handle** - the real API's answer is a *status* and its first argument is the caller's own opaque recognizer buffer (2456 bytes), which the call initialises. The frontend's input manager calls update 9x and count 9x per frame (45,288 of each by 500M blocks), so its tap/drag/swipe arrays stayed empty for the whole project: that is why no on-screen button could be pressed (ANOM-037) | state keyed by the caller's buffer address; a TAP is a press and a release with < 40 px of movement, reported on the release as a 0x90-byte touch event (event id, state END and gesture type TAP at +0/+4/+8, update time +0x10, then the tap property `{primitiveID, position, tappedCount}` at +0x18); every update replaces the recognizer's events, since the manager reads the count once per frame. DRAG is generated since task-79 (BEGIN after >4 px from the press, ACTIVE per update with the delta since the previous update, END on release, one eventID per drag; the drag property at +0x18: primitiveID, deltaVector +0x1A, currentPosition +0x1E, pressedPosition +0x22; layout as the game reads it, the real firmware library's thresholds are unknown). TAP_AND_HOLD / PINCH / ROTATION are still silent - each needs a gesture a mouse cannot make. `src/runtime/tests/test_gesture.c` pins the layout and the tap rule |
| `rand`/`srand` | `rand` was `hle_zero`: every draw returned 0, and `srand` was ignored, so the game's first random choice was always the same one. `rand()` answering 0 is exactly the plausible-but-wrong value rule 3 warns about - and the second answer, the host C library's generator, was also wrong: a different algorithm from the console's, shared with every other library in the process | `libc.elf`'s own generator, decompiled: Knuth's 64-bit MMIX LCG, `state = state * 0x5851f42d4c957f2d + 1`, return `(state >> 32) & 0x7fffffff`, initial state 1. `W2048_RAND_SEED=<n>`/`--rand-seed n` re-anchors every `srand` to a fixed seed so the guest's clock seed can be ignored; `W2048_TRACE_RAND=1` logs each call with its caller. See "`srand`/`rand` are the console's generator" below and docs/notes/deterministic-mode.md |
| the six `SceFios2` handlers that take a `SceFiosSize`/`SceFiosOffset` (`FHRead`, `FHReadSync`, `FHPread`, `FHPreadSync`, `FHWriteSync`, `FHSeek`) and `sceIoLseek` | the 64-bit count/offset was read from a single register (r3, or r1/r2), which AAPCS leaves as padding; `01.04`'s reads all failed with `BAD_PTR` or 0 bytes | `hle_arg64(c, 4)` for a stack-passed size, `hle_arg64(c, 2)` for `sceFiosFHSeek`'s offset with `whence` at `hle_arg(c, 4)`; see ANOM-032 |

## A 64-bit parameter is 8-byte aligned, and the register left behind is not the value

`SceFiosSize`, `SceFiosOffset` and `SceOff` are 64-bit. AAPCS gives a double-word type 8-byte
alignment: it travels in an **even** register pair, a register is *skipped* when only one is left,
and otherwise it goes in the first 8-byte aligned stack slot. So the two shapes that matter here
are:

| call | layout |
| --- | --- |
| `sceFiosFHReadSync(pAttr, fh, pBuf, length)` | `r0`/`r1`/`r2`, then `length` at `[sp + 0..7]` - **r3 is padding** |
| `sceFiosFHSeek(fh, offset, whence)` | `r0`, then `offset` in `r2:r3` (r1 skipped), then `whence` at `[sp + 0]` |
| `sceFiosFHPread(pAttr, fh, pBuf, length, offset)` | `length` at `[sp + 0..7]`, `offset` at `[sp + 8..15]` |

Reading three arguments with `hle_arg` and treating the fourth as a count is what broke `01.04`
(ANOM-032): its read-ahead buffer passes its own address in r3, so `buffer + length` left the
32-bit space and every read answered `BAD_PTR` before touching a byte. `01.00` had worked because
its wrapper left the count in r3 by luck.

**How to check one**, in this order:

1. the SDK prototype (`<scratch>/hle-prototypes.csv`, generated from vita-headers) - count the arguments
   and do the alignment arithmetic; a 64-bit value after an odd number of 32-bit words cannot be in
   the next register;
2. the call site in `build/ir-eboot.txt`: a stack-passed 64-bit argument is a `WriteMemory64` to
   `[sp + 0]` (or a `strd` in the original Thumb), and the register that got *skipped* often still
   holds the previous values;
3. the decompiled function (`0x<entry>.c`), which prints the call with an extra word where the skipped
   register is: `sceFiosFHReadSync(0, fh, buf, buf, length, 0)` is the same bug, visible.

`tools/hle_abi_audit.py` cannot see this class: Vita3K declares `sceFiosFHReadSync` as
`EXPORT(int, sceFiosFHReadSync)` with no parameter list, and the script's 64-bit regex does not know
`SceFiosSize`/`SceFiosOffset`/`SceOff` in any case. The sweep that does work is against the SDK
table - every imported function whose prototype has a 64-bit parameter, here 8 of them (the six
Fios handlers, `sceIoLseek`, and `sceNpTrophyCreateContext`, which ignores its `options`):

```sh
python3 - <<'EOF'
import csv, re
proto = {(r["library"], r["name"]): r["prototype"] for r in csv.DictReader(open("<scratch>/hle-prototypes.csv"))}
imp = {(r["library"], r["name"]) for r in csv.DictReader(open("data/imports-eboot.csv"))}
pat = re.compile(r"\b(int64_t|uint64_t|SceFiosSize|SceFiosOffset|SceOff|SceInt64|SceUInt64|long long)\b")
for k in sorted(imp & proto.keys()):
    p = proto[k]
    if pat.search(p[p.find("(")+1:]):
        print(k[0], k[1], "::", p)
EOF
```

`src/runtime/tests/test_fios.c` now asserts the layout through the HLE entry points (a count at
`[sp + 0]` with the buffer address left in r3, and a seek with the offset in `r2:r3` and `whence` at
`[sp + 0]`), and the assertion fails against the old reading - a test of a guest-address routine has
to place its data where the guest places it (GUARDRAILS 18), and the same is true of its arguments.

## The audit

[tools/hle_abi_audit.py](../../tools/hle_abi_audit.py) diffs the runtime's HLE table against
Vita3K's `EXPORT` prototypes and prints every import whose signature has a float/double, a 64-bit
value, a varargs tail, or an out-pointer (the last is not an ABI hazard, but it is where an argument
written through a wrong index shows up). Current result:

```
runtime answers 319 imports; 1185 Vita3K prototypes parsed
12 imports with a signature worth checking, 3 of them float/double
FLOAT sceGxmDepthStencilSurfaceSetBackgroundDepth  ...  takes float depth            - fixed
FLOAT sceGxmSetUniformDataF                        ...  takes float * sourceData     - pointer, nothing to fix
FLOAT sceGxmSetViewport                            ...  takes float xOffset, ...     - fixed
      sceGxmGetParameterBufferThreshold, sceGxmGetRenderTargetMemSize,
      sceGxmMapFragmentUsseMemory, sceGxmMapVertexUsseMemory,
      sceKernelGetProcessTime, sceKernelWaitThreadEnd,
      sceKernelLockMutex(-CB), sceKernelLockLwMutex(-CB)   - out-pointers, read with hle_arg
```

**The audit's blind spot is libm**, and it is worth knowing why: Vita3K declares those as
`EXPORT(int, sinf)` with no parameters (its bridge reads the arguments dynamically), so no prototype
exists to compare against. They were found by tracing a real call instead. Any import whose Vita3K
declaration has an empty parameter list has to be checked by hand.

**A second blind spot: `Ptr<T> *` out-pointers.** `classify()`'s pointer regex is
`\b(u?int32_t|unsigned int|int)\b\s*\*`, which does not match `Ptr<SceFiber> *fiber`, so
`sceFiberGetSelf`'s out-pointer was not flagged and had to be checked against Vita3K's source by hand
(HLE sweep chunk 1). A regex arm for `Ptr<...> *` would close it for the whole `Ptr<T>` family.

## `_FSin` takes a tag in `r0`, and the tag is the function

A libm import is not always "one float in `s0`, one float back". `_FSin` (NID `0x4a496bc0`, stub
`0x813f3c20`, 342 call sites in this binary) takes a **tag in `r0`** next to its angle in `s0`, and
the tag selects the function: 1 is the cosine, anything else the sine. Our handler answered `sinf`
for every tag, so every cosine in the game was its sine.

- **Where the contract comes from:** Vita3K's `_FSinx(float a, unsigned int tag, int c)` is
  `tag == 1 ? cosf(a) : sinf(a)` (`vita3k/modules/SceLibc/SceLibm.cpp`); the same family, the same
  selection. Vita3K's own `_FSin` is `UNIMPLEMENTED()`, so the emulator is **not** an oracle for this
  import - it returns -1 in `r0` and leaves `s0` untouched, and the emulator's 288-vertex grid is
  built from whatever the previous call left in `s0`.
- **Where the guest's shape comes from:** 329 of the 342 call sites store `r0 = 0` (184) or `r0 = 1`
  (145) in the block that calls; the binary imports no `_FSinx`, no `cosf` and no `_FCos` at all, so
  the tag is the only way it can ask for a cosine. The 13 sites that do not store a tag are
  `it`-guarded continuations; they inherit the enclosing value, and a non-1 tag falls back to `sinf`,
  which is the old answer.
- **What it cost:** the frontend's `BootFlowCanvas` ring - 32 segments of `pi/16`, inner radius 1.5,
  outer 2.15, centre y = -0.885 - was emitted as `(R sin t, C + R sin t)`. All 288 vertices landed on
  the line `y = x - 0.885`, every triangle had zero area, and the composite pass that is supposed to
  paint the boot screens' grid background rasterised nothing (ANOM-026).
- **After the fix** the same 2,000M-block window emits `(R sin t, C + R cos t)`: 65 distinct
  positions over x -2.15..2.15 and y -3.035..1.265, and the `x - y` residual takes 50 distinct
  values instead of 1. The 20M and 200M run summaries are byte-identical to the previous build (the
  ring is built at ~2B blocks), so the change is confined to the calls that ask for a cosine.

The lesson for the audit, not just this import: a `float` argument does not mean the *only* argument.
`_FSin`'s `r0` is invisible to `hle_abi_audit.py` (Vita3K declares no prototype to compare) and
invisible to a trace that prints only `s0`. A libm import's integer registers have to be read too.

## The fast libm family: the header's macros are the contract, not the prototype

`_FSin` turned out not to be the only member of that family with a selector in `r0`, and the whole
of it was audited (`callgraph-36`). The four imports this binary uses, and what each
one is:

| import | declaration | who sets the tag |
| --- | --- | --- |
| `_FSin` | `float _FSin(float, unsigned int)` | 0 sine, 1 cosine |
| `_FLog` | `float _FLog(float, int)` | 0 `logf`, 1 `log10f`, -1 `log2f` |
| `_Log` | `double _Log(double, int)` | the same three tags |
| `_FDtest` | `short _FDtest(float *)` | no tag: the argument is a **pointer**, and the answer is an fpclassify code |

- **The prototype only says "an int".** What the values *mean* is how the C library's own functions call
  these entry points: `logf` passes tag 0, `log10f` tag 1, `log2f` tag -1, `sinf` tag 0 and `cosf` tag 1
  (through `_FSinx`, with a second zero argument), and `log2` calls `_Log` with -1.
  Reading the prototype alone is how `_FLog` stayed `logf` for every tag.
- **`_FDtest`'s codes**: `fpclassify(f)` calls `_FDtest(&f)`, and the answers are 2 for NaN, 1 for infinity,
  -1 for a normal number, -2 for a subnormal and 0 for zero.
  The old handler carried a guess at the fdlibm convention (NaN 1, +Inf 2, -Inf -2) and read the
  value instead of the address. The guest's own use settles it: FUN_812e7e90 stores each lane of a
  `float4` to its own stack slot, passes that address and compares the answer against 2.
- **Where each one is used** (this binary): `_FLog` from the audio mix's gain helper FUN_81357f84
  (`movs r0, #1; blx _FLog`, then the result is multiplied by 20.0 - decibels); `_Log` and `pow`
  from FUN_8132a3a2 (`d0 = log((double)count)`, then two `pow`s, so `_Log`'s answer is the next
  `pow`'s argument); `truncf` from FUN_8135c8b0, which the audio fill callback FUN_813581e4 calls
  (the caller then computes `x - truncf(x)` and indexes a table by the integer part); `_FDtest` from
  FUN_812e7e90's finite-vector validation.
- **All four are latent at present.** A 600M-block offline run calls none of them: the census
  (`W2048_TRACE_IMPORT_CENSUS=400`) lists only `_FSin` 497,600, `floorf` 14,922, `tanf` 1,
  `ldexpf` 1 among `SceLibm`. The audio fill callback does run (200 block hits at block 151M in a
  200M run), but the resampler that calls `truncf` is downstream of an NGS voice that our stubs do
  not produce. That is a reason the bugs survived, not a reason they were harmless: the first boot
  that mixes real audio or positions 3D sound reaches them.
- **Vita3K is not an oracle for any of them**: `_FSin`, `_FLog`, `_Log` and `_FDtest` are all
  `UNIMPLEMENTED()` in `SceLibm.cpp`, and its `_FSinx` - the one implemented member - is the shape
  `_FSin`'s tag selection was checked against.

The eboot declares **19** `SceLibm` imports and all 19 were audited: four are the tagged/pointer
family above (`_FSin`, `_FLog`, `_Log`, `_FDtest`), two were missing from the table (`truncf`,
`pow`), and the other 13 - `acosf`, `asinf`, `atanf`, `atan2f`, `ceilf`, `expf`, `floor`, `floorf`,
`fmodf`, `ldexpf`, `modff`, `powf`, `tanf` - found nothing: `ldexpf` takes its exponent in `r0` and
`modff` its out-pointer in `r0` (both already handled), and the rest are the plain hard-float
shapes `HLE_MATH1`/`HLE_MATH2` generate. There is no `_FCos`, no `_FSincos`, no `_FTan`, no `_FExp`
and no `_FLn` in this binary at all.

## Kernel object tables are sized by memory, not by a number the kernel picked

`sceKernelCreateSema` and friends answer an id the kernel hands out, and an error code is one of
the answers. Those two facts together make a *table* a correctness question, not a resource one:
the guest stores whatever came back where it keeps the handle, and every later
`sceKernelWaitSemaCB(that value, ...)` is a miss.

That is what ANOM-033 was. The runtime had `GUEST_SYNC_MAX 64` slots for semaphores, mutexes,
lightweight mutexes, conditions and event flags together, and the game creates **205 `LwMutex`es**
and deletes 6 during the boot, so the table was full before block 20M. `hle_create_sema` then
answered `SCE_KERNEL_ERROR_NO_MEMORY` (`0x8002710B`), the guest stored it as the handle, and
`sceKernelWaitSemaCB(0x8002710b, ...)` answered `ILLEGAL_ID` and **returned without blocking** - a
worker thread's `do { wait } while (flag == 0)` became a spin that opened a file 52,397 times.

- Vita3K is the reference and keeps these in `std::map`s: no fixed count at all.
- The table now grows (`sync_reserve` in `src/runtime/thread.c`, doubling from 64 to 65,536) and
  every run summary prints `sync objects : N of M slots used (C created, F failed, D deleted)`,
  with a one-shot warning the first time a create cannot be satisfied. At 400M blocks the game uses
  208 of 256 slots and 0 creates fail.
- The measurement that named it was `W2048_TRACE_IMPORT_CALLS`, **not** the summary's import list:
  that list prints only the top 15 and `SignalSema` never made it, so "SignalSema is never called"
  looked true for a session. 53,832 `WaitSemaCB` calls with `r0 = 0x8002710b` (our own
  `NO_MEMORY`) and 2 `SignalSema` calls was the whole picture.

The audit entry for it: an import that *returns an id* is a contract in both directions - the value
it returns on failure must not be a value the guest can store, and the runtime must not run out of
the thing the guest asked for at a rate the guest cannot see.

## Shader patcher object lifetime, and `sceKernelExitDeleteThread` (ANOM-067, 2026-11-08)

Layer: SDK `psp2/gxm.h` + Vita3K `SceGxm.cpp` (verified against the code); our runtime `gxm.c` (verified by `test_gxm_object_zone` and the 20-load cycle run).
- `sceGxmShaderPatcherRelease{Vertex,Fragment}Program(patcher, program)`: **two** arguments. The HLE bound only `r0` (the patcher) and the runtime
  bodies were empty. NIDs were right (0xAC1FF2DA vertex, 0xBE2743D1 fragment). Contract: `--reference_count`; at zero erase the cache entry and free.
- `Create{Vertex,Fragment}Program` cache by (registered program, attribute/stream bytes) resp. (registered program, blend info; NULL = default) and return
  the same object with `++reference_count`. Ours does the same now (comparison on the bytes / translated blend record, not a hash). The fragment `vertexProgram`
  argument is not part of the key in the reference either.
- `UnregisterProgram` frees the id object; ours also frees its 64-byte key object. `RegisterProgram`/`Create*` return `SCE_GXM_ERROR_OUT_OF_MEMORY` when the
  zone is full (a successful return with id 0 made every later program share id 0).
- The object zone (`GUEST_GXM_OBJECT_BASE`, 4 MB) is a bump allocator with per-size FIFO free lists (16..256 B). A freed block is held back for 8 presented frames
  before reuse (the renderer thread and queued records name program objects by guest address). Freed program addresses are scrubbed from every context's
  `emitted_*_program` cache and the lookup cache.
- The game releases fragment objects through the vertex entry as well as its own (about one release per create); the runtime finds the object by address in
  either table. Measured: ~700 releases per track load, `object_zone_used` flat at ~0.54 MB from load 2.
- `sceKernelExitDeleteThread` is exit **plus delete**. It was mapped to plain exit: the two `LoadingScreenThread`s per load kept their slots and the 32-slot thread
  table was full at the 11th load (`CreateThread` -> NO_MEMORY, the game then spun on `WaitThreadEnd(error id)`: the "load-11 hang"). Now `delete_on_exit`; the
  slot is reaped by the next `thread_alloc` that needs one, so a waiter can still read the exit status. 
- Thread stacks (ANOM-068, 2026-11-08). Contract (Vita3K `ThreadState::init` allocs a stack `Block`, dropped with the thread object; `sceKernelDeleteThread`
  requires DORMANT, `kernel/src/thread.cpp`, `SceThreadmgr.cpp:1382`): the stack lives as long as the thread object. Ours: `GuestThread::stack_owned` marks a
  `heap_alloc`ed `stack_base` (set in `hle_create_thread` and the display-queue thread); `guest_thread_delete` `heap_free`s it when the thread is DORMANT (ended
  or never started, so no code can run on it; the host fiber stack is a separate mapping, released first). `sceKernelDeleteThread` now refuses a non-dormant thread as Vita3K does (ANOM-070), so a WAITING thread is no longer deleted that way.
  Reaping is lazy (next `thread_alloc` needing a slot), so up to 32 ended-unreaped stacks (8 MB) are held: the heap grows 0.5 MB per load until the table
  saturates (load 11), then is flat (`heap_used` 124,255,776 at loads 11-20; before: +0.53 MB per load, unbounded). Test: `src/runtime/tests/test_thread_stacks.c`.
  `[loadcensus] ... begin` now prints `heap_used`/`heap_blocks`.
- `sceKernelDeleteThread` (ANOM-070, task-46) follows Vita3K `SceThreadmgr.cpp:1382`: the calling thread -> ILLEGAL_THREAD_ID 0x80028022; unknown id ->
  UNKNOWN_THREAD_ID 0x80028021; not DORMANT (READY/RUNNING/WAITING/faulted) -> NOT_DORMANT 0x80028028; only a DORMANT thread is deleted (returns 0). Checked
  in that order. Each error return prints `hle: [ANOM-070] sceKernelDeleteThread thid=.. name=".." state=.. -> <ERROR> lr=..` and an atexit
  `[ANOM-070] summary` line; the game never calls it in the attract cycle (0 calls). Test: `src/runtime/tests/test_thread_stacks.c`.

## `[ANOM-074]` GXP sanity observer at shader-patcher register (task-37, 2026-11-09)

`gxm_shader_patcher_register_program` runs `gxp_program_check` (observer only: the return value and behaviour are unchanged)
and records an FNV-1a hash of `[program, program+size)` in the `GxmProgram` entry. Layout checked against Vita3K `SceGxmProgram`
(`gxm/include/gxm/types.h`): `size` @+8, `parameter_count` @+0x24, `parameters_offset` @+0x28 (relative to its own field),
`SceGxmProgramParameter` is 16 bytes, `name_offset` (s32) @+0 relative to the parameter. Checks: size in [0x40, 1 MiB]; table inside
`size`; each name offset inside the program, printable and NUL-terminated; no fully zeroed 16-byte parameter entry; trailing zero run
of `[program, program+size)` < 64 bytes. An unnamed parameter (`name_offset` 0 pointing at its own entry) is legitimate: 24 real
bridge-material programs have one, so "empty name" alone is not a fault.
Output (stderr, one line per program address):
- `gxm: [ANOM-074] truncated/invalid GXP at register: program=0x.. size=0x.. params=N why=... lr=0x..`
- on the first create per program id, if the bytes changed since register:
  `gxm: [ANOM-074] program bytes changed since register: program=0x.. (was <hash> now <hash>), check now <pass|why>`
  (separates "registered before the load finished" from corruption). The private long-run script counts these lines.
Test: `src/runtime/tests/test_gxp_check.c`.

## `sceGxmShaderPatcherCreate*` answers an object, and the object must stay findable

Same shape as the kernel tables, one layer up, and quieter: `sceGxmShaderPatcherCreateVertexProgram`
and `...CreateFragmentProgram` build an object and register it in a table that
`find_patched_vertex_program` / `find_patched_fragment_program` read back when the program is set on a
context. `GXM_MAX_PATCHED_PROGRAMS` was a fixed **128** slots for each, and both creates **returned
success when the table was full** - so the object existed, the find missed, `gxm_set_*_program` emitted
no `Program` state command, and the draw went out with the program bound before it: another material's
shader, and that shader's blend record.

- Measured: one navigation to the race makes **520** vertex and **253** fragment creates
  (`W2048_TRACE_IMPORT_CENSUS=4000`), i.e. 392 and 125 objects that could never be found again.
- Both tables now grow with `realloc` from 256, doubling, and a failed allocation is reported instead
  of handing back an object that no lookup can see (ANOM-050, GUARDRAILS 56, DECISIONS D64).
- Found by the race-frame differential, not by an instrument aimed at the patcher: four meshes were
  drawn with another material's fragment program and blending disabled, and the emulator's fragment
  programs for them appeared nowhere in our capture.

A create that answers an object is a promise that the *lookup* will answer the same object. When the
lookup is what the draw path consults, a capacity is an HLE contract, not a resource.


## Re-running it

```
tools/hle_abi_audit.py            # everything worth checking
tools/hle_abi_audit.py --float    # only float/double
tools/hle_abi_audit.py --name sceGxm
```

The address trace that found the two float bugs is env-guarded and still there:
`W2048_TRACE_GXM=1` prints both register sets for every `sceGxmSetViewport`, `W2048_TRACE_MATH=1`
prints the integer and VFP readings of every libm call.

## An argument order that is not malloc's: `sceClibMspace*`

The mspace family (vita-headers `psp2/kernel/clib.h`) is newlib's allocator over a block the caller
owns - Vita3K answers it with `mspace_malloc` on the guest base. Three of its signatures differ from
the C functions they look like, and the game passes them in the header's order:

| import | arguments |
|---|---|
| `sceClibMspaceCreate` | `(void* memblock, SceSize size)` -> handle |
| `sceClibMspaceMalloc` | `(mspace, SceSize size)` |
| `sceClibMspaceMemalign` | `(mspace, SceSize alignment, SceSize size)` - size **last** |
| `sceClibMspaceFree` | `(mspace, void* ptr)` - handle **first**, unlike `free` |
| `sceClibMspaceDestroy` | `(mspace)` |
| `sceClibMspaceMallocUsableSize` | `(void* ptr)` - the **pointer only**, no handle |

Both references agree, and the game's own call site confirms them: at `0x8133cdf4` it swaps its
`(size, base)` into `(r0, r1)` before `blx 0x813f1d08` (`sceClibMspaceCreate`), keeps the handle in
`0x8152baa0`, and calls `Malloc(handle, size)` then `memset(ptr, 0, size)`.

Two consequences worth remembering:

- the handle and every allocation are **guest addresses inside the caller's block**, so this cannot
  be aliased onto the runtime's own heap: the game reads and writes that memory directly;
- a missing implementation shows up as `memset: N bytes at 0xffffffff` - the -1 the stub returned,
  used as a pointer. An unimplemented import is not a quiet failure (rule 1 of GUARDRAILS).
  (`src/runtime/mspace.c`, `src/runtime/tests/test_mspace.c`)

## Save data: two APIs, one file table, and status codes that are part of the contract

### What the profile actually holds (measured 2026-10-25)

The template's *contents* decide what the frontend believes it owns. With an empty profile the
frontend shows only what needs no progress, and with Vita3K's own `PCSA00015` save (copied, read-only)
the same run enumerates **all eleven environment track stats and stringtables**
(`Data/art/published/environments/<track>/stats.xml`, altima/arena/bridge/cathedral/mall/park/sol/
square/subway/tower/zone, 5 requests each) - i.e. the track list is save-driven. It does *not* by
itself give the attract race a track: the race descriptor stayed NULL (ANOM-038).


The frontend's boot step after the logos is `Load Save Bootup` (`type="HDDBoot"`), and it drives two
different file APIs: `SceAppUtil` slot calls and the *classic* `sceIo*` family. Fios looks after the
game's assets; the profile goes through `sceIoOpen`/`Read`/`Write`/`Close`/`Lseek`, which no import
answered and which the boot reads as "the memory card is not there".

The contracts that are easy to get wrong:

| import | the part that matters |
|---|---|
| `sceAppUtilSaveDataSlotGetParam(slotId, param, mountPoint)` | a *fresh* run must answer `0x80100641` (`SCE_APPUTIL_ERROR_SAVEDATA_SLOT_NOT_FOUND`) - that is the branch that creates a profile. Any other error sends the frontend to its "no memory card, retry" state |
| `sceAppUtilSaveDataDataSave(slot, files, fileNum, mountPoint, requiredSizeKiB)` | `requiredSizeKiB` is **0 when there is enough space**; a non-zero value is a *request for more*, i.e. failure. `SceAppUtilSaveDataFile.filePath` is **relative to the save mount** (`-AUTO-/DATA.BIN`), not a `savedata0:` path - the frontend builds `savedata0:/%s/%s` only for its own checks |
| `sceAppUtilSaveDataGetQuota(quotaKiB, usedKiB, mountPoint)` | two out-pointers, quota first |
| `sceIoOpen(path, flags, mode)` | `SCE_O_*` (psp2common/kernel/iofilemgr.h) -> Fios flags: RDONLY 1 / WRONLY 2 / RDWR 3 / APPEND 0x100 / CREAT 0x200 / TRUNC 0x400 |
| `sceIoLseek(fd, offsetLo, offsetHi, whence)` | the offset is a 64-bit value **in two registers** and the result comes back in r0/r1 |
| `sceIoGetstat(path, SceIoStat*)` | `SceIoStat` is 0x58 bytes (mode, attr, size(64), ctime, atime, mtime, private[6]); the caller compares `st_size` against its own limit |
| `sceMsgDialogInit/GetStatus/GetResult` | GetStatus must reach `SCE_COMMON_DIALOG_STATUS_FINISHED` (2). Answering -1 left the boot polling it 1,943 times in one run: "none" is not a status it waits for |

Two file-layer consequences, both in `fios.c`:

- **a create has to name a file that is not there yet.** The case-insensitive component walk insists
  every component exists, so a create falls back to the resolved relative path as written;
- **the save tree is created on demand**: `savedata0:/-AUTO-/DATA.BIN` needs `-AUTO-` first, so an
  open that may create makes its parent directories under the save root. Without that, the write
  fails and the guest reads the failure as `NOT_MOUNTED` (status 0x11) and retries the whole step.

### Who owns which field of a slot

The save is two files per slot, and both are shared with Vita3K and with a console, so *each field
has an owner* - and a field this layer invents is a field no console writes:

| file | field | owner |
|---|---|---|
| `-AUTO-/DATA.BIN` | the payload | the guest (its own zlib blob) |
| `SlotParam_<id>.bin` (+0x0) | `status` | the system: `SlotGetParam` clears it, the guest sets it in `SlotCreate`/`SlotSetParam` |
| `SlotParam_<id>.bin` (+0x308) | `sizeKB` | **the guest** - `floor(bytes/1024)`; a 22,787-byte profile is 22, not 23 |
| `SlotParam_<id>.bin` (+0x30C) | `modifiedTime` | the system: `DataSave` stamps it, the guest leaves it 0 |
| `SlotParam_<id>.bin` (+0x4, +0x44, +0x84, +0x284) | `title`/`subTitle`/`detail`/`iconPath` | the guest |

`SceAppUtilSaveDataFileSlot` is `{id, slotParam*, reserved[32]}` (0x28) - the id at +0, the caller's
own param block at +4, which `DataSave` patches in place when it is given one. `SceAppUtilSaveDataFile`
is 0x40 with the path at +0, buf +4, bufSize +8, `SceOff offset` at +0xC (8 bytes) and `mode` at
+0x14; `SceAppUtilSaveDataRemoveItem` is 0x2C with the path at +0 and `mode` at +4
(`vita-headers/psp2/apputil.h`, which asserts all three sizes).

The **mode** says what the record does to the file, and it is not a proxy for the offset
(`psp2/apputil.h`): FILE (0) writes at the offset and leaves the rest of the file alone,
FILE_TRUNCATE (1) also cuts the file to `offset + bufSize`, DIRECTORY (2) makes the directory.
DataRemove with the default mode removes the slot's parameter file with the data, which is what
makes a deleted save *stay* deleted for the next boot.

**`--savedata DIR` / `W2048_SAVEDATA_DIR`** points `savedata0:` anywhere (`fios_init`), which is how
a save written by Vita3K is handed to a run:
`--savedata ~/.local/share/Vita3K/Vita3K/ux0/user/00/savedata/PCSA00015`. Both implementations write
the same two files at the same paths, so the layouts are interchangeable; the first boot with that
save finds `SlotParam_0.bin`, reads `-AUTO-/DATA.BIN` (22,787 bytes) once and *accepts* the payload -
a zeroed payload of the same size is re-opened in a retry loop instead (928 presented frames at a
300M-block budget, against 1,172), which is how we know the bytes are decoded and not just read.
`GetQuota` quotes 8,192 KiB, the `SAVEDATA_MAX_SIZE` in the game's own `sce_sys/param.sfo`;
`usedSizeKiB` is 0, a documented divergence (Vita3K measures the directory; nothing in the boot
reads it).

Save data lives in `<assets>/../savedata` - the only directory this runtime writes - so deleting it
reproduces a first boot. `W2048_TRACE_SAVE=1` prints every call, its arguments and its answer, which
is what turned "the boot hangs" into "status 17 means DataSave answered NOT_MOUNTED".
(`src/runtime/tests/test_savedata.c`)

## `srand`/`rand` are the console's generator, not the host's

`rand` (`C0883865`, stub `0x813f3a60`) and `srand` (`3AAD41B0`, stub `0x813f3830`) belong to
`SceLibc`, and the runtime answered them with the **host** C library. That is a different algorithm
from the one the console runs, and it is shared with everything else in the process, which no guest
function should be. It matters because the frontend picks the attract-mode race's track and ship from
`rand()`: two producers drawing different numbers can never show the same content, however their
clocks agree (D63).

**The contract is the console's own code, not the SDK header.** `int rand(void)` says nothing about
the algorithm; `<scratch>/decrypted/elf/libc.elf` does (segment 0 at vaddr 0x81000000 / file offset 0x1000):

| `srand` (0x81003274) | `rand` (0x81002e9c) |
|---|---|
| `movw r2,#0xd0a8; movt r2,#0x8103; movs r1,#0; stmia.w r2,{r0,r1}` - a zero-extended 32-bit store into the 64-bit state at **0x8103d0a8** | `ldmia.w` the state, `umull`/`mla` with `0x5851f42d4c957f2d` (built from `movw ip,#0xf42d; movt ip,#0x5851` and `movw r1,#0x7f2d; movt r1,#0x4c95`), `adds r2,#1`/`adc r3`, `stmia.w` back |
| | `adds r0,r3,#0; ubfx r0,r0,#0,#31` - return `(uint32_t)(state >> 32) & 0x7fffffff` |

The `.data` word at 0x8103d0a8 is `01 00 00 00 00 00 00 00`, i.e. the initial state is **1**: Knuth's
64-bit MMIX LCG, `state = state * 0x5851f42d4c957f2d + 1`. `src/runtime/hle.c` now implements
exactly that (`sce_libc_rand_state`), and `src/runtime/tests/test_rand.c` pins the first draws of
seeds 1, 0, 42 and 12345 with values computed from that formula *outside* the runtime.

Two things about the *caller* are part of the contract too:

- **The game does seed it** - once, from the clock, in the boot (`FUN_81003dd2`:
  `srand(sceKernelGetProcessTimeWide() / 1000)`), after drawing 16 values from the initial state.
  D63's "the game never calls `srand`" was an artefact of a trace that could not see LLE calls, and
  this is the second correction to the same finding.
- **The attract-mode picks are two named call sites**: `lr=0x812bd0cf` is `rand() % event_count` in
  `FUN_812bccd8` (the track/event descriptor copied to `this + 0x104`) and `lr=0x812bd32f` is
  `rand() % ship_count` in `FUN_812bd270` (the ship descriptor). `W2048_TRACE_RAND=1` prints them.

**`W2048_RAND_SEED=<uint32>`** (CLI `--rand-seed N`) is the opt-in lever (no default; refused with `--online`; D63 update
2026-11-24): the state starts at that seed and the boot clock `srand` (lr 0x81003dd2-0x81003ea0) is replaced by it, so the guest's clock
reading is ignored and the sequence is the same in every run; every other `srand(x)` (the event lookup `srand(event_id)`) keeps x. `W2048_TRACE_RAND=1` logs each call with the caller's `lr`. Measured on our side: one
`srand`, and the track pick is `rand #20` - the third draw of the anchored seed - so the choice is
reproducible; the emulator's side of the same change is in
`src/renderer/patches/vita3k-libc-rand.patch` (its `SceLibc.cpp` carries the LCG, and `load_self.cpp`
leaves `libc.suprx`'s two exports unregistered while either variable is set so the eboot's stubs stay
`svc #0`). `docs/notes/deterministic-mode.md`, "The guest RNG", has the numbers and the open question.

## `sceAudioOutOutput`: the contract, and what the runtime did when behind (2026-11-07)

Layers: SDK header (`audioout.h`, authority), Vita3K (`SceAudio.cpp`, `audio.cpp`, second reference), our runtime
(`hle_audio_out_output` in `src/runtime/hle.c`). Verified by reading; the effect on the stall is a hypothesis
until the long run (ANOM-066).

- **SDK.** `int sceAudioOutOutput(int port, const void *ptr)` is the blocking output call (in vita-headers): `0` on
  success, `<0` an error code; a NULL `ptr` waits for what is queued. The call is the audio thread's clock: it
  does not return until the port can take the buffer.
- **Vita3K.** `sceAudioOutOutput` (SceAudio.cpp:191) pushes the buffer through `AudioState::audio_output`
  (audio.cpp:94), which then sleeps for half of the buffer period measured from the previous output (`to_wait /= 2`)
  unless a full period has already passed. It never returns early in a loop: a thread calling it back-to-back is
  paced to at least half a period per call. It returns `prt->len` (>= 0, the SDK only promises 0).
- **Ours before today.** Returns `0` (fine). With a non-silent buffer the call waited for the cadence deadline
  (`guest_thread_delay_until`) only while *ahead* of it. Once the caller was *behind* (deadline already past, but
  less than 500 ms, the re-anchor threshold) it neither delayed nor yielded: `else if (loud == 0) yield`. A loud audio
  thread that fell behind (the 200 ms stall of any other thread, a slow `sceNgsSystemUpdate`) therefore called back
  at once, mixed the next granule, and so on for up to 47 calls (500 ms / 10.67 ms), each slice ending only at the
  next blocking import; in a cooperative scheduler that is exactly reading (b) of STATUS item 4 (starvation: the
  frame loop does not get the CPU while the audio thread catches up). The real device cannot be called faster than
  it consumes: the contract (blocking) forbids the burst; Vita3K does not have one either.
- **Verdict.** A deviation from the contract and the likely root of reading (b) of the original stall, not proven.
  Fix (default; `W2048_AUDIO_OUT_LEGACY=1` restores the old behaviour for the A/B): a caller that is *less than one
  buffer* late yields (`guest_thread_yield`) like a silent one, so the other threads run; a caller *more than one
  buffer* late has underrun the device, which carries on from now (Vita3K sets `last_output = now` after a late call
  and waits from there): the cadence is re-anchored at `now` and the call waits one period - one call instead of a
  burst of up to ~19 (a 200 ms stall) or ~47 (the 500 ms re-anchor bound). `W2048_TEST_AUDIO_LAG_AT` shows it: `alag`
  +200 ms for one row, `abeh` +1, `aur` +1 (the legacy path: `abeh` +9, no yield). Audio after a long stall therefore has
  a gap instead of a fast-forward burst. Only the realtime clock path is affected (`--deterministic` takes the other
  branch), so G3 and the frame-hash gate are unchanged.
- **Not changed.** The return value stays `0` (SDK) rather than Vita3K's `len`.
- **Instruments.** The flight log's `alag` / `alagmax` columns (lag past the cadence deadline, last / max since the
  previous row, in us; negative = the call waited), `abeh` (late loud calls so far), `aur` (underruns: re-anchored); the stall report prints the same plus whether a `sceNgsSystemUpdate` is in progress and for how long (`ngs_update_inflight_us`: a hung update cannot report itself after it returns).
  Test switch (compiled out of the release profile): `W2048_TEST_AUDIO_LAG_AT=<frame>` moves the deadline 200 ms
  into the past once (the column shows ~+200 ms for a frame); `W2048_TEST_STALL_AT=<frame>` [`W2048_TEST_STALL_SECS`, default 12] makes the audio thread spin on the host,
  without yielding, to fire the watchdog.

### NGS update instruments (`src/runtime/ngs.c`)

Log-only. Per `sceNgsSystemUpdate`: the count (`ngs_update_count`), the wall duration including the wait for the
NGS lock (last, longest since the previous flight row, longest ever; voices playing), exposed by
`ngs_update_stats`. Guards that name the culprit without changing the output: `[ngs-guard] voice ...` when one voice's
render takes longer than `W2048_NGS_GUARD_MS` (default 25 ms); `[ngs-guard] reverb_run ...` when a reverb pass does,
with a count of denormal and non-finite floats in its feedback state (the original stall was sampled in the reverb
comb loop, and an unflushed feedback tail is a candidate for "slow, not hung"); `[ngs-guard] render_at9 ...` when one
granule needs more than `granularity*64 + 4096` source fetches (the `while (v->frac >= 1.0)` loop), with the voice's
frequency, scalar, step and fractional position; and a whole-update line above twice the bound. `reverb_run` itself
has no unbounded loop (the frame loop is clamped by `gn <= 4096`, comb indices wrap at fixed lengths).

- `W2048_TRACE_NET=1`: one stderr line per SceNetCtl callback/state call and SceCommonDialog NetCheck call (`[net] ...`, hle.c); `W2048_ADHOC_ADDR=a.b.c.d` sets the single-instance `sceNetCtlAdhocGetInAddr` (default 127.0.0.1).
- `W2048_TRACE_NET=1` also traces every SceNet socket call (net.c: sid, type, folded host port, peer, length, first 16 bytes, result) and prints a `[net] summary` at exit. Addressing (task-72): `--adhoc-addr A[/N]` (env `W2048_ADHOC_ADDR`) makes every P2P socket the guest binds to INADDR_ANY bind A:port, adds receive-only twins on the subnet broadcast address (inferred from the interface containing A, or /N: 127.0.0.2 -> lo /8 -> 127.255.255.255; Linux), and sends 255.255.255.255 to the subnet broadcast (to 255.255.255.255 itself when SO_ONESBCAST is set, as Vita3K SceNet.cpp:585); without A the socket binds INADDR_ANY and broadcasts to 255.255.255.255. Two instances use 127.0.0.2 / 127.0.0.3; a duplicate address fails the second bind with EADDRINUSE and an `[adhoc]` hint (SO_REUSEADDR is withheld in that mode so the duplicate is detected). Always-on `[adhoc]` info lines on stderr (mode, binds, failures, connect, first packet per peer, 5 s silence).
- `--online-username NAME` (default `W2048`; PSN online-ID rules, 3-16 of `A-Za-z0-9_-`, invalid is a fatal error, never truncated; `W2048_USERNAME` is a deprecated harness alias, the flag wins, one stderr note): the console user name (`sceAppUtilSystemParamGetString` id 3) and the online ID in `sceNpManagerGetNpId` (task-68).
- `--adhoc-peers X,Y` (CLI only; task-72, replaces `W2048_ADHOC_PEERS` and `W2048_ADHOC_COEXIST`, which now print one deprecation warning each and are ignored): for peers outside our subnet, e.g. a patched Vita3K (`vita3k-adhoc-reuseaddr.patch`) on `192.0.2.10` while we are on 127.0.0.2. Every broadcast is also sent as unicast to each peer, a twin is added for each peer's subnet broadcast, P2P sockets get `SO_REUSEADDR`, the own-source filter drops only (own address, own port), and a loopback-source unicast is reported from the first peer address. `W2048_ADHOC_IMITATE_VITA3K=1` (test only): wildcard bind, `SO_REUSEADDR`, drop packets whose source is `W2048_ADHOC_ADDR` (task-71/72).
- `W2048_TRACE_NET_BYTES=n` (default 16, max 1024): how many payload bytes each `[net]` socket trace line prints in hex (task-68).
- `W2048_TRACE_BOOT_TASKS=1` (online-37, src/overlays/boot_tasks.c; off by default, one switch): the frontend's boot online-task list. Overlay wrappers on the task DONE (0x8110ce22) / FAIL (0x8110ce14) functions and on the dispatcher 0x8110e64e print `[task] DONE|FAIL f=<frame> obj idx name "..." +1e4 +1c8 +1e8 lr=<caller>` per transition and `[task] CURRENT f idx name` at most once per wall-clock second while the dispatcher is polled; while a task is current (dispatcher seen within 120 frames) an import that answers -1 or has no implementation prints `[task-import] <task>: <lib>::<name> -> -1 (answered|UNMAPPED) lr f` once per (import, task) (main.c `boot_tasks_note_import`, one int test when off). Caveats: the dispatcher (0x8110e64e) only runs for the name-dispatched tasks (WaitForTicket, TrophyInit, InitAvatar, CheckAgeRestrictions), so for Muis/RetrieveURIStore the "current" name is the last one the dispatcher or a DONE/FAIL saw (a DONE line names the task that just finished, before the index advances); no `[task-import]` line is evidence that no -1 import ran in the window, only when the window is attributed correctly. `nm build/w2048-recomp-live` shows `guest_fn_8110ce22/ce14/e64e` as `T` and `boot_tasks_trace_on` as `B` (GUARDRAILS 49/51). Pair it with `W2048_ENGINE_LOGS=1`: the guest's own log (`MediusConnect failed: [MediusErrorOutOfConnections]`, `Failed to retrieve universe list [-941]`, `kUnityResult_SvoErrorCode -- Command[36] -- Reason = 0xc0220003`) is what named the Muis and RetrieveURIStore failures.
- `W2048_TRACE_LOBBY=1` (online-46, src/overlays/lobby_trace.c; off by default, one switch; interposes `guest_fn_810ea7c2/81247260/812470ba/81253266/812573ac/8124783a/812ff946/812472b6/81247002` at link time, GUARDRAILS 49/51, entry traces only, `nm` shows them `T`): the online lobby's start chain, all lines prefixed `[lobby] f=<frame> t=<thread>`: `update#N ...` (the host per-frame tuple, only when it changes: online byte, local DME index cache, mgr, `[mgr+0x10c]`, `[mgr+0xf0]`, host flag, `[lobby+0x90]` countdown float bits, NetPlayerObj count, `[lobby+0x94/0x95]`), `START-COUNTDOWN`, `EVENT-REPUSH-CHECK`, `EVENT-SEND` / `EVENT-APPLY` (first 12 bytes of the event block), `COUNTDOWN-CANCEL`, `COUNTDOWN-CHECK` (the all-client check, on change), `RACE-START`, `CLIENTINFO` (sender index, `[net mgr]+0xf0`). docs/notes/multiplayer-online.md "online-46".
- Online DNS (online-37, net.c `net_dns_reply`, `dns_loopback`): the game resolves `wipeout2048.muis.online.scee.com` itself (the guest's own DNS client: `sceNetCtlInetGetInfo(18)` from 0x8138e8bd, then a 50-byte query for the 34-byte name sent from a UDP socket bound to an ephemeral port; FUN_81300eda/FUN_81300dfc skip it for a dotted literal), not through sceNetResolver: a UDP query (id, RD, one A question) to the primary DNS that `sceNetCtlInetGetInfo(code 18)` reports (the `--online` address, port 53; the retail console used the DNS from the access point). With `--online` a `sceNetSendto` of a standard query to port 53 never leaves the host: the reply (A record for the `--online` address, TTL 60; AAAA and other types: empty NOERROR) is looped back through the socket's own host fd (so recv/poll/epoll see it) and `recv_common` restores the source to `<--online>:53` (`NetSock::dns_pending`). The same rule as `sceNetResolverStartNtoa` (every name -> the `--online` address, no host DNS). Test: `src/runtime/tests/test_netres.c` (RFC 1035 byte layout and the socket round trip). `[online] DNS query on sid=N answered locally` with `W2048_TRACE_ONLINE=1`.
- `_Stoll` (SceLibc, online-40, hle.c `hle_stoll`): was unmapped (-1 in r0, r1 untouched). `long long _Stoll(const char*, char** endptr, int base)`, ISO strtoll semantics, 64-bit result returned as r0 (low) : r1 (high) per AAPCS, endptr optional, errno not written. The eboot's libcurl Content-Length parse (FUN_8133b918, call at 0x8133bdc8, also 0x8133c4ac Content-Range; other callers FUN_813362c0, FUN_8133db14) got -1 so no Content-Length reply ever ended (curl 18, ANOM-106 cause 6). `src/runtime/tests/test_libc.c` pins it. Unmapped SceLibc imports still without an HLE table entry by name (grep of the runtime, online-40): abs, _Ctype, __cxa_atexit, fclose, ferror, fflush, fgets, fopen, fputc, fread, fscanf, fseek, ftell, mbstowcs, rewind, _sceLdTlsRegisterModuleInfo, _Stderr/_Stdin/_Stdout, strerror, strtok_r, _Tolotab/_Touptab, wcslen (the run's own `80 unanswered` counts imports not answered at run time; some of these are data imports or handled elsewhere - re-check by census before implementing).
- `strtol` (SceLibc, online-37, hle.c `hle_strtol`): was unmapped (the stub answered -1). ISO C semantics, 32-bit long (clamped to 0x80000000/0x7fffffff), endptr optional, errno not written. The Medius request correlator FUN_8137dcbc matches a reply to its request by `strtol(MessageID, NULL, 10)` against the request id at `req+0x50`; with -1 the MUIS universe reply (4/0x11, two PacketFragment frames) was parsed, handled by 0x813823dc and dropped, so the universe-list callback only fired on the 10 s Medius timeout as `-941`/`MediusErrorOutOfConnections` and the boot task `Muis` FAILed. `atoi` is mapped to `hle_zero` (hle.c, not in the import list, never called; wrong if it ever is). `src/runtime/tests/test_libc.c` pins strtol.
- `W2048_IME_TEXT=text` (UTF-8): the text the auto-accepted IME dialog (ad-hoc room name) returns instead of the guest's initialText; `W2048_TRACE_DIALOG=1` logs sceImeDialogInit and the returned text (task-68).

## Online mode (online-30)

Layer: our runtime; answers compared with Vita3K source (not run) and the SDK enums. Verified live 2026-11-23.

- Off by default. `--online` (no argument; net.c `net_online_enable`, `online_enabled()`) turns it on. Endpoints (online-56, user ruling 2026-11-24): `--online-muis ENDPOINT` is where `wipeout2048.muis.online.scee.com` goes, `--online-svo ENDPOINT` where `wipeout2048.online.scee.com` goes. ENDPOINT = a dotted IPv4 address, optional `:port` (`192.0.2.50`, `192.0.2.50:10071`). A HOST NAME is refused at startup (exit 1, clear message), as are IPv6, `/N`, a port outside 1-65535, 0.0.0.0 and 255.255.255.255. Current limitation: custom server host names are not supported - the game's libcurl sends the official name (`wipeout2048.online.scee.com`: Host header, TLS SNI) taken from the URLs it uses, so a server must accept that name as its virtual host and present a certificate the game accepts for it (the game skips verification: E18), or hand out URLs with its own IP. A name WITHOUT its flag resolves through the host DNS (the real Sony name: how a DNS-redirect revival works). Rule summary: (1) an official name -> its endpoint, or without the flag the host DNS (getaddrinfo, IPv4); (2) any OTHER name is refused and one always-on line `[online] warning: lookup of "<name>" refused ...` is printed. Both lookup paths use `net_online_lookup` (net.c): the guest's own UDP DNS client to port 53 (answered locally, never sent; a refused name gets NXDOMAIN, rcode 3) and `sceNetResolverStartNtoa` (refused: `SCE_NET_ERROR_RESOLVER_ENOHOST`, address zeroed); each decision prints `[online] <name> -> <ip> (--online-muis X | host DNS)`. Port override: `sceNetConnect` to the endpoint's resolved address with the game's default port (MUIS 10071, SVO 10062 as PSH serves it) connects to the endpoint's port instead (`net_online_connect_port`). Limits: only `sceNetConnect` (not sendto), only that default port (the SVO URL comes from the MUIS reply; another port in it is not rewritten), and if both endpoints share an address the default ports tell them apart (a MUIS port equal to 10062 on that address is rewritten as MUIS first). The netctl primary/secondary DNS answer is the first endpoint's address (127.0.0.1 if none; no packet is sent to it). Old syntax `--online ADDR` / `--online=ADDR` exits 1 naming the new flags. `W2048_ONLINE=X` stays as a harness alias for `--online --online-muis X --online-svo X` (deprecation line; flags win). Endpoint flags without `--online` warn and do nothing. Unit tests: `src/runtime/tests/test_netres.c` (syntax incl. refused host names; an IPv4 endpoint = no host DNS; SVO without a flag = exactly one getaddrinfo call with the SVO name; other names never reach it).
- Test switches (online-51, docs/notes/multiplayer-online.md "online-51"): `--online-event ID[:SEED]` / `W2048_ONLINE_EVENT` fixes the lobby event id and seed (needs `--online`; ignored with a warning otherwise); `W2048_ONLINE_EVENT_SWEEP=ID,..:PERIOD` (mapping instrument, needs `W2048_SYNC_CALL_STEPS=2000000`); `W2048_SYNC_CALL_STEPS=N` raises the synchronous guest call cap (default 4096 blocks; a call that hits it prints `[sync-call] ... did not return`); `W2048_LIVE_NO_GAMEPAD=1` never opens a real gamepad (extra instances of a multi-instance test).
- `sceAppUtilDrmOpen(SceAppUtilDrmAddcontId*)` (hle.c `hle_apputil_drm_open`): `W2048NETWORKPASS` -> `0x80010002` (SCE_ERROR_ERRNO_ENOENT, Vita3K io.h:20, returned for a missing add-on at SceAppUtil.cpp:183-187) offline, 0 with `--online`; `DLC1W2048PACKAGE`, `DLC2W2048PACKAGE`, `W2048DLC3PACKAGE` stay 0 (installed in build/game/data). `sceAppUtilDrmClose` of the pass offline -> `0x80100604` (SCE_APPUTIL_ERROR_NOT_MOUNTED, Vita3K app_util.h:161). With `W2048_TRACE_ONLINE=1` each open prints one `[online] sceAppUtilDrmOpen("<name>") -> 0x... (lr ...)` line on stderr and `sceNpGetServiceState` one `[online]` line (since online-33; before, they were always on) (boot census: opens at 0x81003afd/b37/b6b/b9f, state at 0x8110e7e1).
- `sceNpGetServiceState` (`hle_np_get_service_state`): enum UNKNOWN 0, SIGNED_OUT 1, SIGNED_IN 2, ONLINE 3 (Vita3K np/state.h:69-72). Offline 1 (was 0); online 3 (B21). Returns 0 either way.
- Observed offline (run 2026-11-23, headless nav, seed 43): the GAME MODE grid greys the ONLINE CAMPAIGN and CROSS-PLAY tiles (before: all coloured); a tap on the greyed tile does nothing visible, and no dialog appeared in 2150 frames. The game's `ONLINE_PASS` dialog sits in the login-list task handler (0x8110f4c2, guarded by a once-flag at 0x81888e34), which the greyed tile never starts. Not isolated: which of the two answers (pass or state) greys the tiles. With `--online 127.0.0.1` the tiles are coloured and the flow ends where online-29 saw it (`sceNpAuthCreateStartRequest` -1).
- Ad-hoc does not depend on either answer: `recipe_adhoc_host` offline reaches the lobby and the hosted room (`[adhoc]` connect lines).
- Diagnostic: `W2048_NP_STATE=0..3` forces the sceNpGetServiceState answer (test only; online-30 runs 6/7: states 2 and 3 with the pass missing give pixel-identical dumps to state 1: the pass alone greys the tiles, no prompt).

## NP ticket chain and online gates (online-33)

Layer: our runtime (`src/runtime/np.c`, `np.h`, hle.c, main.c), vita-headers (`kernel/openpsid.h`, `kernel/error.h`), Vita3K (`SceNpManager.cpp:70-100`, `SceNpCommon.cpp:41-93`, `SceNetCtl.cpp:562`). READ for every ABI claim; the
game side was run live against these answers (run 5, see the investigation in the maintainers' online-server notes (`<private>/online-server/docs/notes/recomp-online-plan.md`), "online-33").

- **Gate.** Everything here answers only with `--online <IPv4>`. Offline each import in `np_entries` returns -1 (the image stub's answer), `sceNetCtlInetGetInfo`
  keeps writing four zero bytes, `sceNetCtlCheckCallback` keeps its one DISCONNECTED, `sceNetCheckDialogGetResult` keeps `psnModeSucceeded` 0 (`src/runtime/tests/test_np.c` pins all of it).
- **Tracing.** One switch, `W2048_TRACE_ONLINE=1`, for every `[online]` stderr line (the online-30 lines were always on).
- **Delivery of the ticket callback.** `sceNpAuthCreateStartRequest` (SDK `SceNpAuthRequestParameter`, 0x24 bytes: size u32, version u16.u16, serviceId ptr @8, cookie, cookieSize,
  entitlementId, consumedCount, ticketCb @0x1c, cbArg @0x20) returns an id from 1 and builds the ticket; the callback `cb(id, ticketLength, cbArg)` runs from the next `sceNpCheckCallback`
  on the calling guest thread (the game polls it from 0x813059c8 every tick; Vita3K does the same, with length 1). **`hle_guest_call_sync` cannot run a callback that calls imports**:
  it executes the block table, whose entry for an import stub is the image's own `mov r0,-1; bx lr`, so `sceNpAuthGetTicket` inside the callback silently returned -1 (found in
  runs 1-4). New `hle_guest_call3(c, entry, a0, a1, a2)` (main.c `guest_call_sync3`) answers imports through `hle_call_import`, takes three arguments, and is used only by the online paths (NP callback,
  NetCtl IPOBTAINED); since online-34 (ANOM-105) both entries share `guest_call_sync_impl`, so qsort/NGS/NetCtl callbacks answer imports too (the offline callbacks are leaf functions that reach none; `W2048_TRACE_SYNC_CALL=1` logs each distinct callback target and every import a callee reaches).
- **The ticket** (np.c `np_ticket_build`): the version 4.0 layout by default (online-61; 2.1 with `W2048_NP_TICKET_VERSION=2.1`) of `<private>/online-server/tools/client/ticket.py` (248 bytes; 2.1 = 258; test vectors `python3 ticket.py --id w2048test01 --now 1700000000000 --version 2.1|4.0`
  compared byte for byte). Online id = `hle_user_name()` (`--online-username`, the same string `sceNpManagerGetNpId` answers; one source of truth), account id = `np_user_id` (FNV-1a of the id, 40 bits),
  service id = the string the game passes (`UP9000-PCSA00015_00`, B22) if it has the SDK shape, else that default, issued = host clock, expiry = + 1 h (milliseconds, as the ticket carries them; was issued = now - 1 h until online-60),
  country "gb", age 20, DOB 2000-01-01, the same invalid fixed signature as ticket.py (PSH does not check it, V15).
- **Ticket timestamps, layouts and debug knobs (online-60, default changed online-61).** A third-party server rejected our tickets in both layouts (user runs: every 2.1 ticket, whatever its validity, -> `Ticket is expired`; every 4.0 ticket -> `Failed ticket signature validation`), so its parser reads the dates at the 4.0 offsets and the layout was the first defect; the signature of a ticket Sony signed cannot be produced here and is outside our control (ANOM-111, explained). User ruling 2026-11-24: **version 4.0 (what a PS Vita sends) is the default** (`NP_TICKET_DEFAULT_VERSION`, np.h); 2.1 stays selectable. Default times: issued = now, expiry = now + 3600 s (`NP_TICKET_ISSUED_OFFSET_S`/`NP_TICKET_VALIDITY_S`; the 3600 s validity is INFERRED, no source found for a real validity). Knobs (debug-only env): `W2048_NP_TICKET_ISSUED_OFFSET_S` (signed s added to now), `W2048_NP_TICKET_VALIDITY_S`, `W2048_NP_TICKET_VERSION` (`4.0` default or `2.1`; anything else is ignored with a message). Every ticket build prints `[online] NP ticket: version X issued <utc> expires <utc> (N bytes)`. Layouts (`np_ticket_build_at`): 4.0 (248 bytes) = `40 00`, u32 0, **u32** length, 0x3000 body with a leading u16, the nine fields (serial, issuer, issued, expiry, account, online id, region, domain, service id; times are big-endian u64 Unix milliseconds in DT_TIME fields), a 0x3011 DOB section, status header/age/status, a 0x3010 age section, then a 0x3002 footer of exactly 0x30 bytes (ident + 32 bytes of placeholder signature); 2.1 (258 bytes) = 8-byte header (`21 01`, u32 0, u16 length), body with the nine fields then the 16-byte status block, 0x3002 footer. The 4.0 layout is built from PSH's `ParseTicketV4_0` (INFERRED, not compared with a real Vita ticket); online-61 re-checked it field by field (header read, leading u16, nine fields, DOB `30 11` section, status header/age/status, `30 10` section peek, `Length - Position - 0x30` extra data, footer) and it parses in PSH. np_ticket_param reads both; unit test: ids 0..11 read back identically from a 4.0 and a 2.1 ticket (only STATUS_DURATION differs: 4.0 carries none, 0), and the C 4.0 builder is byte-identical to `<private>/online-server/tools/client/ticket.py --version 4.0`.
  Verified here: unit tests (offsets, knobs, param read-back, both vectors), one recomp login against PSH with the 4.0 default (`recipe_online_login`: `[online] NP ticket: version 4.0 ...`, TicketLogin accepted, account `<name>+Vita`, boot list and login list pass, lobby screen reached). PSH needed `patches/0011` ($S) because its default enabled-version mask is V20|V21|V30 (`ticket version 4.0 while being banned`). Sources: PSH `XI5Ticket.cs` (local, header/body/footer parse, `ReadTime` = Unix ms, timestamp-only check for 4.0); psdevwiki "NP Ticket" (403 to our fetch), RPCS3/RPCN source (not retrievable through the fetch tool; two searches found nothing public on validity): nothing found on real validity or age policy, so the default stays INFERRED.
- **Param ids** (`sceNpAuthGetTicketParam(ticket, size, id, out)`, a 256-byte union, written whole): 0 serial (binary), 1 issuer u32, 2 issued u64, 3 expiry u64, 4 account id u64, 5 online id string,
  6 region binary ("gb\0\0"), 7 domain string, 8 service id string, 9 status u32 = age<<24 | flags (age is the top byte), 10 status duration u64, 11 date {u16 year, u8 month, u8 day};
  other ids -> error `0x80550303` (invalid argument). The time for 2/3 is returned as the ticket's milliseconds (INFERRED unit: the game only logs/uses it opaquely so far).
  The game's frame at 0x8130519a keeps a full 256-byte buffer at sp+8, so the whole-union write is safe.
- **Other answers:** `sceNpAuthGetTicket(id, buf, len)` -> ticket length (user-space memcpy; short buffer 0x8055030b, unknown id 0x80550305); `sceNpAuthGetEntitlementIdList` -> 0 (no entitlements);
  `sceNpAuthGetEntitlementById` -> 0x8055030a; `sceNpAuthDestroyRequest`, `sceNpAuthTerm`, `sceNpTerm`, `sceNpBasicInit/Term/CheckCallback`, `sceHttpInit/Term`, `sceSslInit/Term`, `sceNetTerm` -> 0;
  `sceNpBasicGetFriendListEntryCount(int*)` -> 0 and *count = 0; `sceNetCtlInetGetResult(event, int*)` -> 0, *err = 0; `sceKernelGetOpenPsId(SceKernelOpenPsId*)` -> 16 bytes derived from the user name (np_open_psid, FNV-1a; the TicketLogin
  `signature` parameter is their Base64, B14).
- **NetCtl** (online): `sceNetCtlInetGetInfo` fills the SceNetCtlInfo member for the code (sizes exact; IP = the source address the kernel picks towards the server, 127.0.0.1 / 255.0.0.0 for loopback, DNS = the `--online` address, MAC a locally
  administered 02:xx from the user name, link CONNECTED, device WIRELESS; unknown code -> 0x80412106); `sceNetCtlCheckCallback` sends IPOBTAINED (3) once to each registered inet callback (never DISCONNECTED);
  `sceNetCheckDialogGetResult` mode 3 sets `psnModeSucceeded = 1` (+4).
- **Not implemented here (next task):** `sceNetResolver*`, `sceNetEpoll*`, `_sceLibcErrnoLoc` (SceLibc, still -1: the guest's resolver-failure path at 0x81318436 stores errno through its result, `str r4,[0xFFFFFFFF]` when the stub answers -1,
  which INFERRED (static read plus run 5's trap at 0x500000000 with the main thread at 0x813184ce, not isolated) is the crash seen, see ANOM-014's signature). Implement it (and Vita3K's `__errno`-style per-thread cell) together with the resolver.

## Resolver, epoll, libc errno, RTC ticks (online-35)

Layer: our runtime (`src/runtime/net.c`, `np.c`), vita-headers (`psp2/net/net.h`, `psp2common/net.h`, `psp2/rtc.h`, `psp2common/types.h`), Vita3K (`SceNet.cpp:204-260, 506-545`, `net/src/epoll.cpp`,
`SceRtc.cpp`). Unit tests `src/runtime/tests/test_netres.c`, `src/runtime/tests/test_np.c`. None of these was reached live yet except `_sceLibcErrnoLoc` and the two RTC calls (once each, at boot).

- **`_sceLibcErrnoLoc()`** (SceLibc): returns `tls + 0x10000 - 8` of the calling thread's TLS slot (net.c `h_libc_errno_loc`); a 4-byte cell, zeroed with the slot, so one cell per guest thread. `sceNetErrnoLoc` keeps its own word at `-16`
  (gmtime's `struct tm` sits below both and its ninth int overlaps the net errno word: pre-existing, harmless as that int is 0). No other SceLibc call sets errno, so there is no second source of truth. Offline census: not called at 100M blocks (headless summary unchanged).
- **Resolver ruling (online-56; replaces "every name forced to one address, never host DNS").** With `--online`, `sceNetResolverStartNtoa` resolves the two Sony names to `--online-muis` / `--online-svo` or the host DNS and answers every other name ENOHOST (see "Off by default" above); the address is written as the 4 network-order bytes of `SceNetInAddr`; ports stay as given except the connect rule above. `sceNetResolverCreate(name, param, flags)`
  answers an id from `0x7000` (non-zero: libcurl treats 0 as failure; the base keeps resolver ids apart from socket ids so both can sit in one epoll set, as the game's `doResolverAton/Ntoa` do), `Destroy`/`GetError(rid, int*)` (the last result, 0 after success),
  `StartAton` answers `SCE_NET_ERROR_RESOLVER_ENOHOST` (0x804101E6; there are no reverse names). Unknown id: EBADF (0x80410109). Offline (no `--online`) `StartNtoa`/`StartAton` fail with `SCE_NET_ERROR_RESOLVER_ENODNS` (0x804101E1,
  psp2common/net.h; INFERRED as the code a console without a link returns, Vita3K asks the host instead) and write 0 to the address; `Create` still answers an id. `W2048_TRACE_ONLINE=1` logs `[online] sceNetResolverStartNtoa("<host>") -> <addr>`.
- **Epoll** (always on, host sockets are net.c's own): `Create(name, flags)` -> eid from 1; `Control(eid, 1 ADD / 2 MOD / 3 DEL, id, SceNetEpollEvent*)` reads `events` @0 and the 8-byte `data` @0x18 of the 0x20-byte event; errors EBADF 9 (unknown eid or id), EEXIST 17
  (add twice), ENOENT 2, EINVAL 22 as `0x80410100 + errno` with the BSD errno at `sceNetErrnoLoc`. A resolver id may be added (never ready: our answers are synchronous). `Wait(eid, events*, maxevents, timeout_us)` -> count: level-triggered `poll()` over the member
  sockets (IN 1, OUT 2, ERR 8, HUP 0x10; ERR and HUP are always reported), event records staged in host memory and copied with `memcpy`. **Never blocks the host thread:** poll(0); if nothing is ready and the timeout is not 0 the guest thread sleeps 1 ms slices with
  `guest_thread_delay` (like `sceKernelDelayThread`) and re-polls until the deadline (-1 = forever). Where the scheduler runs threads block by block (no fibers) the sleep ends the import and the guest sees 0 events early (a spurious timeout; callers loop on their own
  deadline). With no guest thread (unit tests) a host poll of at most 200 ms is used. ERR/HUP reporting differs from Vita3K's select-based wait (only requested bits) on purpose: a failed non-blocking connect must wake the waiter.
- **SceRtc ticks.** `sceRtcGetCurrentTick(SceRtcTick*)` writes a u64 of microseconds since 0001-01-01 (Unix time + 62135596800 s): online the host wall clock, offline 2025-01-01T00:00:00Z + the guest clock (deterministic). `sceRtcSetTick(SceDateTime*, const SceRtcTick*)` converts to
  the 16-byte SceDateTime (6 x u16 + u32 microsecond). Null/short pointer: `0x80251001` (SCE_RTC_ERROR_INVALID_POINTER, Vita3K rtc.h). Always on (previously -1; not called offline at 100M blocks). The libcurl time wrapper FUN_81318436 calls both.
- **Parental-control flags** (np.c, online only, offline -1 as before): `sceNpManagerGetChatRestrictionFlag(int*)` -> 0 / not restricted; `sceNpManagerGetContentRatingFlag(int* restricted, int* age)` -> 0, 21 (Vita3K values). See ANOM-106.


## sceNpLookup poll and teardown (online-36)
`sceNpLookupPollAsync(SceInt32 reqId, SceInt32* result)`, `sceNpLookupDeleteRequest(reqId)`, `sceNpLookupDeleteTitleCtx(titleCtxId)`, `sceNpLookupTerm()` (np_lookup.h; the header does not state the poll return value - INFERRED from the caller 0x812438a2: 0 = finished with `*result` valid, other non-negative = pending, negative = error).
Online (`--online`): PollAsync -> 0 with `*result = 0` (NULL result pointer -> 0x80550001), the other three -> 0. Offline: -1 as the image's own stub (np.c `np_entries`, src/runtime/tests/test_np.c offline-unchanged list). `Init`, `CreateTitleCtx`, `CreateRequest`, `UserProfileAsync` stay the hle.c `hle_np_zero` stubs (UserProfileAsync leaves the outputs untouched: no avatar, size 0). Caller: profile loader 0x81009600 (boot task `InitAvatar`), the private notes "online-36 additions". Not verified live.

- `sscanf` scanset and `%n` (online-38, hle.c `hle_sscanf`, offline too): `%[set]`, `%[^set]`, a leading `]`, `a-z` ranges, width, `*` suppress, no whitespace skip; `%n` stores the consumed count. The eboot's libcurl parses every URL with `sscanf(url, "%15[^?&/:]://%c", ...)` and `"%[^\n/?]%[^\n]"`; before this every request failed with CURLE_URL_MALFORMAT (`SvoErrorCode 0xc0220003`). The return convention (-1 when nothing was stored) is unchanged. `src/runtime/tests/test_libc.c` pins it. Next online blocker is the server's TLS cipher policy (ANOMALIES ANOM-106, online-38).

## Login-list path (online-41)
With `recipe_online_login` the imports on the login-list path (sceNetSocket/Connect (EINPROGRESS = err_bsd36 then epoll)/Sendmsg/Recv/SocketClose, sceKernelGetOpenPsId for DnasSignaturePost, sceNpGetServiceState, sceNetCtlInetGetState) answer and no `-1`/unmapped import was seen between the EULA accept and the MatchMake failure; no HLE change was needed. Run summary of the live binary: 527 answered / 80 unanswered imports (unchanged). Note: `[adhoc] peer 0.0.0.0 is talking again` is printed for TCP recv on the Medius sockets (cosmetic, from the ad-hoc peer tracker).
