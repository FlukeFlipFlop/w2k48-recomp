# Ghidra analysis (Gemini plan 1.5 / 1.7)

**Verified 2026-10-14.** Ghidra is driven **headless** (`analyzeHeadless`) — same
analysis engine as the GUI, but reproducible and scriptable. No extension was
installed and nothing under `$GHIDRA_INSTALL_DIR` was touched.

## Setup note: keep the user dir out of `$HOME`

Ghidra creates `~/.ghidra` on first run. To keep this project's runs
self-contained, the runs instead set `HOME` to a workspace directory, so all
Ghidra state lands in `<scratch>/ghidra-home/` (4 KB) rather than the real home:

```bash
cd <repo root>
HOME=$PWD/work/ghidra-home \
$GHIDRA_INSTALL_DIR/support/analyzeHeadless \
  <scratch>/ghidra-project W2048 \
  -import build/game/eboot.elf -overwrite \
  -processor ARM:LE:32:v7 \
  -scriptPath tools/analysis/ghidra \
  -preScript  VitaSeed.java  $PWD/data/imports-eboot.csv 0x812E38B8 \
  -postScript VitaCensus.java $PWD/work/ghidra-functions.csv \
  -analysisTimeoutPerFile 1800
```

Runtime ≈ 5 minutes; the project stays at `<scratch>/ghidra-project/W2048` and can be
opened in the GUI later (`ghidraRun`, then open that project).

## Why a seed script is needed

The eboot has **no section headers**, and `e_entry` is not a code address (it
encodes the module-info location), so Ghidra has no entry point. `VitaSeed.java`
(used as `-preScript`) therefore:

- sets `TMode = 1` (Thumb) over 0x200 bytes at `module_start` (`0x812E38B8`,
  taken from the module info) and creates the function there, so recursive
  descent starts in the right instruction set;
- labels all **607** import entry slots from `data/imports-eboot.csv` as
  `imp_<symbol>` / `impvar_<symbol>` — these are the addresses the HLE layer must
  fill at runtime, and the names make them recognisable in the listing.

`VitaCensus.java` (as `-postScript`) reports the Thumb/ARM census and writes a
function list for the recompiler.

Note: Ghidra's *built-in* ELF loader accepts the file as-is (language
`ARM:LE:32:v7`). No `GhidraVitaLoader` extension is required for this step, and
the NID naming that extension would provide is already covered by
`tools/analysis/vita_imports.py` + `VitaSeed.java` (96.9% of NIDs resolved from
Vita3K's database).

## Results — instruction-set census (assumption A09)

| Binary | Thumb (TMode=1) | ARM (TMode=0) | total functions | ARM avg size |
|---|---|---|---|---|
| `eboot.elf` | **11,026** (95.2%) | 562 (4.8%) | 11,588 | 8 bytes |
| `libc.elf` | 834 (95.2%) | 42 (4.8%) | 876 | 10 bytes |
| `libfios2.elf` | 466 (87.1%) | 69 (12.9%) | 535 | 10 bytes |
| `libult.elf` | 116 (82.9%) | 24 (17.1%) | 140 | 8 bytes |
| **total** | **12,442** (94.7%) | **697** (5.3%) | **13,139** | 8 bytes |

**A09 is confirmed: essentially all game and module code is Thumb-2.** The
ARM-flagged functions are tiny (8-10 bytes on average), i.e. almost certainly
data or aggressive-disassembly artefacts rather than real ARM functions — worth a
spot check in the GUI, but the conclusion is not in doubt (compare the
pre-Ghidra pattern count: 31.5k Thumb prologues vs 265 ARM).

Sanity checks: `module_start` is recovered at `0x812E38B8` in the eboot (8-byte
Thumb thunk that branches to the real init), only 104 eboot functions (0.9%) are
shorter than 4 bytes, and the largest functions are 12-16 KB. Import slots
labelled: 607/607 (eboot), 43/43 (libc), 80/80 (libfios2), 24/24 (libult).
`libfios2` has `module_start = 0` (nothing to seed) yet auto-analysis still
recovered 535 functions.

Memory blocks (eboot): `segment_0 [81000000-81504913]`,
`segment_1 [81505000-819d61f7]`, the ELF header/phdr pseudo-blocks, and
`segment_2` (Sony `PT_SCE_VERSION`, i.e. linker metadata — not relocations, see
[relocations.md](relocations.md)) which Ghidra places in its own address space
so it cannot pollute the ARM image.

## Artefacts

| Path | What |
|---|---|
| `<scratch>/ghidra-project/W2048` | Ghidra project with all four programs (openable in the GUI) |
| `<scratch>/ghidra-functions.csv` | 11,588 eboot functions: address, name, mode, size, thunk, source |
| `<scratch>/ghidra-functions-{libc,libfios2,libult}.csv` | same for the modules (876 / 535 / 140) |
| `<scratch>/imports-{libc,libfios2,libult}.csv` | module import inventories (43 / 80 / 24 symbols) |
| `<scratch>/ghidra-run.log` | full headless run log (analysis timings, script output) |
| `tools/analysis/ghidra/VitaSeed.java`, `tools/analysis/ghidra/VitaCensus.java` | the two scripts |
| `tools/analysis/ghidra/VitaXref.java`, `tools/analysis/ghidra/VitaDecompile.java` | reference walker / decompiler for named addresses |

## Still open here

- Check the 562 ARM-flagged functions in the GUI (likely data).
- Import the three `sce_module/*.suprx` the same way (same command, different
  file/module_start) and diff their imports against the eboot's — the eboot's
  P4 function/stub lists must resolve there.
- ~~Decode Sony's relocation table (`segment_2`, `PT_SCE_RELA`, 0x3E00 bytes at
  file offset 0x531320)~~ — **resolved, and the premise was wrong**: that segment
  is `PT_SCE_VERSION` per its `p_type` (0x6FFFFF01), a table of 727 stub-library
  names that is never loaded, and the eboot has *no* relocation segment. The
  modules do, and their relocations are already satisfied by the image. See
  [relocations.md](relocations.md).
- Done since this note was written: the SDK **structure/enum/prototype** layer is
  now imported as well, so SDK pointers decompile as typed structures with field
  names - see [ghidra-types.md](ghidra-types.md). Its typed pseudocode for 18,096 functions
  (the executed code and the whole draw path) is dumped to `<decomp dir>/` by
  `tools/analysis/ghidra/VitaDumpDecomp.java`, which also creates the `SYN_*` functions the census never
  had.

## Reading an existing function (VitaDecompile)

`VitaXref` answers "who touches this address" and writes the decompiled C of the functions it finds.
The next question is usually "and what does *that* function do", for an address the walk did not
reach - the two are separated on purpose, because the xref index is what narrows 923 references down
to a handful of candidates:

```bash
XDG_CONFIG_HOME=$PWD/work/ghidra-xdg XDG_CACHE_HOME=$PWD/work/ghidra-xdg/cache \
VLR_DATABASE_PATH=$PWD/work/nid-db/combined HOME=$PWD/work/ghidra-home \
  $GHIDRA_INSTALL_DIR/support/analyzeHeadless \
  <scratch>/ghidra-project-redux W2048redux -process eboot.elf -noanalysis \
  -scriptPath tools/analysis/ghidra \
  -postScript VitaDecompile.java $PWD/work/decompile/<topic> 0x81069f72 0x8106a51e
```

`-process <name> -noanalysis` opens the already-analysed program and skips re-analysis, so a run is
seconds rather than the five minutes a full import costs. `-import` with `-noanalysis` looks the same
but is not: the script then runs with no `currentProgram` and fails with a `NullPointerException`
from `DecompInterface.openProgram`. `VitaDecompile` never *creates* a function - an address that is
not inside an existing one is reported and skipped - so what it writes is always the analysis Ghidra
believes in.
