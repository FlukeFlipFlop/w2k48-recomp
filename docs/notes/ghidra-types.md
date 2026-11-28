# Ghidra: SDK + C runtime types and import prototypes

Answers the open question from the Redux work: *the decompiler sees raw offsets
everywhere — is a "binary structure" step still missing?* It was, and both halves
of it are now done for both Ghidra projects. Read this with
[vitaloaderredux.md](vitaloaderredux.md) (the loader) and
[ghidra-analysis.md](ghidra-analysis.md) (the census).

## What was missing

Two different things are both called "types", and only the first was in place:

| Layer | Source | Status before | Status now |
|---|---|---|---|
| Vita **metadata** structures | VitaLoader Redux `scetypes/` (15 classes: module info, process param, kernel library stub/entry tables, libc params, SELF constants) | ✅ present and applied | ✅ unchanged |
| **SDK API** structures, enums, prototypes | `vita-headers/include` (`vitasdk.h` …) | ❌ absent | ✅ imported |
| **C runtime** prototypes and types | arm-vita-eabi newlib headers | ❌ absent | ✅ imported |

Redux applies `sceModuleInfo_prx2arm` at the module header and `SceProcessParam`
at the process param, but it has nothing for `SceGxm*`/`SceCtrl*`/`SceAudio*` or
for `printf`/`malloc`/`memcpy`, so every such argument decompiled as a raw offset.
Its source tree confirms the scope: `vitaloaderredux/scetypes/` holds 15 type
classes and a `libc/` sub-package, and nothing else.

## Result

Per program, in `<scratch>/ghidra-project-redux` (and the same pipeline on
`<scratch>/ghidra-project`, with fewer import stubs resolved):

| | before | after |
|---|---|---|
| `eboot.elf` data types | 93 (10 structs) | **6,104** (677 structs), 3,958 `Sce*`/`sce*` names |
| `libc.elf` / `libfios2.elf` / `libult.elf` | 93 | 6,078 / 6,074 / 6,069 (676 / 675 / 675 structs) |
| eboot import prototypes applied | 0 | **467 of 579** named function imports (80.7%) |

Per program prototype coverage (imports come from `<scratch>/imports-*.csv`):

| Program | Typed | No SDK/C prototype | No function at address (unresolved NIDs) |
|---|---|---|---|
| `eboot.elf` | 467 | 131 | 9 |
| `libfios2.elf` | 76 | 4 | 0 |
| `libc.elf` | 26 | 16 | 1 |
| `libult.elf` | 20 | 4 | 0 |

The 112-name residue is **all** undocumented SDK API (`sceNp*`, `sceMp4*`,
`sceFios*`, `sceCodec*`, `sceVideodec*`, `sceSystemGesture*`, `_sceGxm*`): no
public header declares them, and Vita3K only carries argument lists for 26 of
them. They are exactly the functions the Phase 4 HLE runtime has to *implement*,
so their signatures get defined there rather than recovered here.

## How it works

Two suites, both headless, both install-free apart from the toolchain the C
runtime suite needs. Ghidra's own *Parse C Source* action does the same parse,
just interactively; the difference is that CParser rejects code, so function
bodies have to be stripped first (see "Traps" below).

### Suite 1 — SDK API (`vita_headers_to_ghidra.sh`, private companion)

Preprocesses `vita-headers/include/vitasdk.h` with **host `gcc -E`** (the
arm-vita-eabi toolchain is not needed: we want declarations, never codegen) plus:

* `-P` — CParser rejects the `#` line markers;
* `-I <private>/shim` — minimal `stdint.h`/`stddef.h`/`stdarg.h`/`time.h` (ILP32
  widths) shadow host glibc, which otherwise drags in unrelated types;
* a `-D` block neutralising every qualifier spelling CParser cannot parse
  (`__attribute__`, `__restrict__`, `__asm__`, `static`, `inline`, …).

Output: `<scratch>/ghidra-headers/vitasdk.h`, 11,573 lines, 3,482 declarations,
30 function bodies dropped.

### Suite 2 — C runtime (`tools/analysis/c_runtime_headers_to_ghidra.sh`)

Preprocesses the curated include list in `tools/analysis/c-headers/c-runtime.h` with the
**real target preprocessor** (`$VITASDK/bin/arm-vita-eabi-gcc`), because here the point is to read newlib's
own headers rather than shims. Same `-D` neutralisation, plus:

* `-std=gnu17` — gcc 15 defaults to C23, whose `stddef.h` defines `nullptr_t`
  through `__typeof__`, a GCC extension CParser lacks;
* `-D'__builtin_va_list=void *'` — gcc's builtin, unknown to CParser;
* `-D'restrict='` — the bare C99 keyword, which CParser also cannot parse (it
  otherwise treats it as a *parameter name*, giving duplicate `restrict`
  parameters that Ghidra later rejects);
* `<complex.h>` is deliberately excluded: CParser has no `_Complex`, and no
  import of this title is a complex-number entry point.

Output: `<scratch>/ghidra-headers/c-runtime.h`, 3,173 lines, 1,703 declarations
(1,702 of which CParser accepts — the one loss is `int getopt(int, char * const
[], const char *);`, whose unnamed array parameter CParser has no rule for).

`tools/analysis/c-headers/vita-runtime.h` adds what no header declares:

* the C++/libgcc runtime ABI (`__cxa_*`, `__aeabi_atexit`, `__sce_aeabi_idiv0`),
  including ten mangled libstdc++ helpers. CParser parses C, so C++ classes are
  out of reach, but the *mangled* names are legal C identifiers and can be
  declared directly; signatures follow the Itanium C++ ABI, cross-checked against
  Vita3K's exports where it implements them;
* Sony's libc/libm internals (`_Stod`, `_Stoll`, `_Stoul`, `_Log`, `_FLog`,
  `_FSin`, `_FDtest`). `vita-headers/db/360/SceLibc.yml` lists the whole family
  (`_Log`/`_FLog`/`_LLog`, `_Dtest`/`_FDtest`/`_LDtest`, …), which fixes the
  convention at no prefix = double, `F` = float, `L` = long double. **These
  signatures are inferred, not recovered** — the file says so, and they should be
  checked against the real `libc.suprx`/`libm.suprx` code if a call site ever
  looks wrong.

### Both suites — into Ghidra

`tools/analysis/ghidra/VitaParseCHeaders.java` reads a TU and commits it to a program's
data type manager, then `tools/analysis/ghidra/VitaApplyImportPrototypes.java` matches
the imports CSV against the imported prototypes by name and applies them
(`setVarArgs` + `setReturnType` + `replaceParameters(..., DYNAMIC_STORAGE_ALL_PARAMS, ...)`).
Import stubs are the one place where the prototype *is* known, so this is what
makes the import pay off.

## Effect on decompilation (verified)

`FUN_812ec628`, the `sceGxmBeginScene` call site. Before the prototypes the call showed its arguments as
raw integers and untyped pointers: a global holding the context, the flags masked with 3, then plain
words of the caller's second argument, an unresolved sync-object slot and the caller's last two arguments.
After them the function's own signature takes a colour surface and a depth/stencil surface, and the call shows
typed arguments: the render target and valid region are cast out of the second argument, and the fragment sync
object is read from `pbeEmitWords[0]` of the colour surface's second element - a real SDK field name (in
vita-headers), 0x10 bytes further along, recovered because the callee's parameter type is now known.

Other samples, same project, no manual work: a stack local passed to `sceGxmInitialize` takes the type
`SceGxmInitializeParams`; a colour surface global passed to `sceGxmColorSurfaceSetGammaMode` gets the typed
gamma constant; texture-array address arithmetic appears as a cast to `SceGxmTexture *`; `sceDisplaySetFrameBuf`
and `sceAudioOutOpenPort` arguments show their enum constants; libc calls (`fopen`, `malloc`, `strlen`) get
their return types (`FILE *`, `void *`, `size_t`); `sceGxmShaderPatcherCreate` gets typed parameter and
out-pointer arguments.

Struct types, SDK field names and enum constants now appear without touching the
code, and stack locals take the SDK type name.

## Commands

```sh
$PRIVATE_DIR/tools/vita_headers_to_ghidra.sh  # -> <scratch>/ghidra-headers/vitasdk.h (private companion)
tools/analysis/c_runtime_headers_to_ghidra.sh   # -> <scratch>/ghidra-headers/c-runtime.h  (needs $VITASDK)

export XDG_CONFIG_HOME=$PWD/work/ghidra-xdg XDG_CACHE_HOME=$PWD/work/ghidra-xdg/cache
GH=$GHIDRA_INSTALL_DIR/support/analyzeHeadless

# once per program, in either project; -replace clears prototypes first
for prog in eboot libc libfios2 libult; do
  $GH <scratch>/ghidra-project-redux W2048redux -process $prog.elf -noanalysis \
      -scriptPath tools/analysis/ghidra \
      -postScript VitaParseCHeaders.java <scratch>/ghidra-headers/vitasdk.h -replace \
      -postScript VitaParseCHeaders.java <scratch>/ghidra-headers/c-runtime.h \
      -postScript VitaApplyImportPrototypes.java <scratch>/imports-$prog.csv \
      -commit "vitasdk types + prototypes"
done
```

Re-running the whole sequence is safe: `VitaApplyImportPrototypes` compares the
function's current signature with the prototype and reports it under
`already user-typed` when they match.

On `01.04` the project holds one program (`eboot.elf`; the suprx modules were not imported), and the
dump is a third headless pass over the same project:

```sh
export XDG_CONFIG_HOME=$PWD/work/ghidra-xdg XDG_CACHE_HOME=$PWD/work/ghidra-xdg/cache
export VLR_DATABASE_PATH=$PWD/work/nid-db/combined HOME=$PWD/work/ghidra-home   # trap 11
$GH <scratch>/ghidra-project-redux W2048redux -process eboot.elf -noanalysis \
    -scriptPath tools/analysis/ghidra \
    -postScript VitaDumpDecomp.java data/callgraph/functions.csv \
        data/callgraph/edges.csv <decomp dir> -progress 500
```

`-all-census` widens it to every census function, `-no-create` refuses to add functions to the
project, and `-limit N` dumps only the first N selected (a smoke test).

## Traps (all cost a wrong or empty import at some point)

Everything below is a CParser or DataTypeManager behaviour that is not in the
docs; they are recorded because each one silently produced a *plausible but
wrong* result first.

1. **CParser never writes to the data type manager.** `parse()` only fills
   internal maps; Ghidra's GUI action adds them itself. The first attempt
   reported `declarations accepted: 1299/3482` with a delta of exactly `+0`.
2. **`getDeclarations()` omits plain typedefs** (`typedef unsigned int
   __uint32_t;`), so a later batch referring to such a name fails with
   "Undefined data type" — 573 declarations were lost that way. `getTypes()`
   carries the full table.
3. **It aborts the whole input on the first declaration it cannot parse** (and a
   missing `;` counts). Hence: parse in one piece first, then bisect batches,
   and keep signatures when stripping a body so a definition becomes a prototype.
4. **It reuses an existing same-named type instead of rebuilding it**, so a
   prototype imported by an earlier, buggier run of this pipeline survives a
   re-import untouched — visible as parameters still named `restrict`. Fixed by
   `-replace`, which deletes the program's prototypes before parsing.
5. **`setVarArgs` must come before `replaceParameters`**; setting it afterwards
   discards the parameters just assigned (that is how `sprintf`, `snprintf`,
   `sscanf`, `memcpy`, … all ended up as `int sprintf(void)`).
6. **`restrict` becomes a parameter name.** With the qualifier left in the
   declaration, several parameters end up named `restrict` and Ghidra refuses the
   signature with `DuplicateNameException` (10 imports failed this way). Handled
   at both ends: the preprocessor now removes the keyword, and the applier
   renames duplicate/blank parameters.
7. A few enums with alias members make Ghidra warn `Some values do not have
   unique names` (e.g. `SceGxmColorSurfaceGammaMode`). Harmless.
8. Types live in each program's own data type manager, so the loop is per
   program — not per project.
9. One wart: re-running the applier re-applies exactly one signature, `ldiv`
   (a struct-returning prototype whose hidden return-storage pointer Ghidra
   names itself). Harmless, but it means "re-run reports zero changes" is off by
   one.

## Coexistence check

Redux's metadata structs and the imported types do not collide — after the
import, `0x813F2108` is still `sceModuleInfo_prx2arm`, `0x8151B774` still
`SceProcessParam`, `0x813F2184` still `sceKernelLibraryStubTable_prx2arm`.
`SceGxmContext` and friends are opaque in the headers, so they import as 1-byte
types; only the game can tell us their real layout.

## The `01.04` re-import (2026-10-24)

`rekey-104` rebuilt `<scratch>/ghidra-project-redux` for `APP_VER 01.04` and ran `VitaRunNID` +
`VitaCensus` only, so the fresh program had Ghidra's own 91 types and no SDK prototypes. The same
two suites were applied to it; the TUs regenerate byte-identically from the same inputs
(`sha256 2b2b09a2...` `vitasdk.h`, `14798969...` `c-runtime.h`), so nothing in the pipeline changed
between the two versions.

| | `01.00` | `01.04` |
|---|---|---|
| data types before | 93 (10 structs) | 91 (10 structs, 6 enums) |
| data types after | 6,104 (677 structs) | **6,100 (677 structs, 392 enums, 3,650 funcdefs)** |
| import symbols in `data/imports-eboot.csv` | 607 | 607 |
| prototypes applied | 467 | **468** |
| no SDK prototype | 131 | 130 |
| no function at the address (data imports) | 9 | 9 |

Census unchanged by any of it: 11,822 functions (11,224 Thumb, 598 ARM), and the address/name pairs
match `data/census.csv` exactly - which is the check to run after any rebuild, see
the trap below.

### The typed dump: `tools/analysis/ghidra/VitaDumpDecomp.java`

The systematic version of "Effect on decompilation" above: it decompiles a *selection* of the
walk's 38,064 functions into `<decomp dir>/0x<entry>.c` with an `index.csv`, so the pseudocode
of any function the recompiler knows can be read beside its IR.

**The selection** is the draw path and the executed code, not the whole image:
`executed_calls > 0` (the 20M-block dynamic trace), `category` in `Game_W2048`/`WWS_SDK`, or -
transitively - a function from which a `sceGxm*` import is reachable (1,000 functions; one hop
covers only 138, and the ANOM-026 mesh builder `FUN_81022496` sits two calls above
`sceGxmSetVertexProgram`). 18,096 functions, of which 598 import stubs are excluded: a stub's
pseudocode is a jump, and including it would make any search for `SceGxm` in the output succeed for
the wrong reason.

| | |
|---|---|
| selected | 18,096 |
| created in Ghidra (`SYN_*` the census never had) | **16,474** |
| already there (census) | 1,481 |
| .c files | 17,955 (78 MB) |
| walk entry inside another Ghidra function | 141 (reported `inside-<name>`, left alone) |
| decompiler failures | 5 (1 timeout, 4 "overlapping input varnodes") |
| wall time | 10 min including the project rebuild, 5.5 min for the dump alone |

Two things the selection buys, that the note's earlier samples only hinted at: a GXM caller's
parameter types now propagate from the stub (the vertex program argument of `sceGxmSetVertexProgram` takes
the type `SceGxmVertexProgram *`), and `FUN_81022496` decompiles with four leading `float` parameters - the
`(u0, v0, du, dv)` reading `src/overlays/anom026_mesh.c` established by hand, recovered
independently by the decompiler (ANOM-026).

### Traps this added

10. **`createFunction` follows the flow it finds, so a body has to be *forced*.** Decompiling the
    `SYN_*` gaps created one 14-byte, one-block function that grew over its next sixty neighbours
    (`SYN_81016226` swallowed `0x81016234`-`0x81016798`), and every one of those sixty then reported
    "inside another function". The script now clears the walk's extent, decodes exactly that range
    with `DisassembleCommand(range, null, false)` in the walk's mode, and calls `setBody(range)`
    after `createFunction`. That also makes the dump idempotent: a second run finds the function and
    its body already right.
11. **A rebuild that forgets `VLR_DATABASE_PATH` loses every NID-resolved name, silently.** The
    first `01.04` rebuild set neither `VLR_DATABASE_PATH=<scratch>/nid-db/combined` nor
    `HOME=<scratch>/ghidra-home` (both are in `rekey-104/TASK.md`), so all 592 stubs came back as
    `SceCtrl_67E7AB83` instead of `sceCtrlReadBufferPositive`. **The census count was still 11,822
    and the prototypes still applied by address**, so nothing complained - only a name-by-name diff
    against `data/census.csv` showed it (0 differences when correct, 592 when not).
    Run that diff after any rebuild of this project.
