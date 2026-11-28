# scripts

Run every script from the repository root. Name a script after what it does, put it in a subfolder
when a group grows, and add it here.

## Build and setup

The build and `make setup` call these; you normally do not run them by hand.

| Script | What it does |
|---|---|
| `setup_game.py` | the import driver (`make setup`, and the Flatpak build's first module): runs `src/importer`'s `w2k48-import` on the user's inputs (zips, a Vita3K data directory, ...), which writes the checked `build/game/eboot.elf`, extracts the data layers and merges the DLC, then validates `build/game/data` against `data/game-data.sha256` |
| `decrypt_self.py` | Decrypt a SELF (`eboot.bin`, `*.suprx`) and write a plain ELF (analysis; the import tool does the eboot itself) |
| `merge_dlc.py` | Merge the HD/Fury DLC archives into `build/game/data`, add-only and idempotent. Used by `setup_game.py` |
| `psarc.py` | List or extract a `.psarc` archive, and run the GXP shader census. Used by `setup_game.py` |
| `fetch_deps.sh` | The one networked build step: download and verify Vita3K's prebuilt FFmpeg (`--check` only verifies; `make` runs that) |
| `vita3k_prepare.sh` | Make `third_party/Vita3K` ready to build: check its nested submodules and apply `src/renderer/patches/series` in order. Idempotent, stamped |
| `hooks/pre-commit` | `git config core.hooksPath tools/hooks`. Runs the private leak guard when it is present, warns otherwise |

## Testing and measuring

| Script | What it does |
|---|---|
| `nav.py [run\|record\|replay\|convert\|list] [recipe]` | The navigation harness: drives the live binary over a socket, injects pad and touch input at state gates, dumps screenshots. `list` shows the recipes and segments, `--selftest` runs the offline unit tests. Unknown flags go to the live binary. `--rand-seed` defaults to 42 here (not for online runs). [docs/notes/navigation_harness.md](../docs/notes/navigation_harness.md) |
| `navigation/nav_dsl.py` | The harness's DSL: `Key`, `Touch`, `Pad`, `Mark`, `Gate`, `Capture`, `Segment`, `Recipe` |
| `navigation/recording.py` | `nav.py record` / `replay`: a recorded session (inputs, jitter marks, frames) and its replay with dumps around each mark |
| `navigation/segments/*.py` | Reusable steps (`boot_to_title`, `title_enter_menu`, `race_abandon`, ...) |
| `navigation/recipes/*.py` | End-to-end recipes built from segments (`recipe_attract_loop`, `recipe_first_event_race_start`, ...) |
| `perf_bench.sh MODE --out DIR` | The performance and equivalence gates: `equiv`, `long`, `race-offline`, `tput`, `race`, `profile`, `race-paced`, `framehash`, `fuzz`, `buildcost`, `gencheck A B`. Each writes raw outputs and `summary.txt`; the header defines each mode. Baselines: [docs/notes/performance.md](../docs/notes/performance.md) |
| `frame_hash_diff.py A B` | Compare two `W2048_FRAME_HASH` files: first divergent frame, divergent runs, differing surfaces. Exit 1 when they differ. Used by `perf_bench.sh framehash` |
| `attract_cycle_run.sh OUTDIR RECIPE FRAMES TIMEOUT [K=V ...]` | One bounded windowed `nav.py` run with the long-run instruments (flight log, shots, memory census). With `recipe_attract_cycle` it cycles attract race loads. [docs/notes/deterministic-mode.md](../docs/notes/deterministic-mode.md) |
| `online/hold4.sh [EVENT]` | Four online instances in a 2x2 window layout on one event, held for a long piloted (optionally recorded) race. `MANUAL=1` for four plain windows you drive yourself. Usage and options in its header and [docs/notes/multiplayer-online.md](../docs/notes/multiplayer-online.md) |

## Maintenance

| Script | What it does |
|---|---|
| `build_callgraph.py` | Rebuild `data/callgraph/` (`functions.csv`, `edges.csv`, `block_owners.csv`, `summary.md`) from `build/ir-eboot.txt`, the census, the imports and the ELF; `--dynamic CSV` merges the edges a run took (`W2048_TRACE_CALLGRAPH`). `functions.csv` is a build input: editing it re-emits every function (about 17 minutes) |
| `hle_abi_audit.py` | Diff the runtime's HLE table against Vita3K's prototypes; flag float/double, 64-bit, varargs and out-pointer signatures (`--float`, `--name`). Run it when adding or changing an HLE import |
| `shader_manifest.py merge\|stats\|check` | Merge, count or validate shader manifests (format in [docs/notes/renderer-port.md](../docs/notes/renderer-port.md), "Shader manifest") |

## Analysis (`analysis/`)

Reverse-engineering tools. The build does not need them: their results (the function census, the
import table) are shipped in `data/`. Most need Ghidra, vita-headers or `$VITASDK`.

| Script | What it does |
|---|---|
| `analysis/vita_imports.py` | Build the import inventory from a decrypted ELF, resolving NIDs |
| `analysis/parse_sfo.py` | Print the key/value pairs of a `param.sfo` (TITLE_ID, APP_VER) |
| `analysis/decode_relocations.py` | Decode `PT_SCE_RELA` tables (`--stats`, `--verify`, `--csv`, `--apply`) |
| `analysis/c_runtime_headers_to_ghidra.sh` | Preprocess newlib plus `analysis/c-headers/` (the hand-written ABI supplement); needs `$VITASDK` |
| `analysis/ghidra_header_tu.py` | Helper of the above (and of the private `vita_headers_to_ghidra.sh`): strip function bodies so the parser sees declarations only |
| `analysis/ghidra/VitaSeed.java` | Pre-script: seed Thumb `module_start` and label the import slots |
| `analysis/ghidra/VitaCensus.java` | Post-script: Thumb/ARM census and function-list CSV (what `data/census.csv` came from) |
| `analysis/ghidra/VitaRunNID.java` | Post-script: run VitaLoader Redux's NID resolution analyzer |
| `analysis/ghidra/VitaParseCHeaders.java` | Post-script: commit a header unit into the data type manager (`-replace` repairs a stale one) |
| `analysis/ghidra/VitaApplyImportPrototypes.java` | Post-script: apply the imported prototypes to the import stubs |
| `analysis/ghidra/VitaAddFunctions.java` | Post-script: create functions reached only through pointers, then decompile them |
| `analysis/ghidra/VitaXref.java` | Post-script: list and decompile every caller of given addresses |
| `analysis/ghidra/VitaDecompile.java` | Post-script: decompile the functions whose entries are the given addresses (never creates functions) |
| `analysis/ghidra/c49Decomp.java` | Post-script: decompile the function containing each given address into `<outdir>/0x<entry>.c`; the quick way to read a hotspot from `W2048_TRACE_HOT` |
| `analysis/ghidra/c53Refs.java` | Post-script: list the references to given addresses |
| `analysis/ghidra/VitaTypes.java` | Post-script: report data-type counts and the type at given addresses |
| `analysis/ghidra/VitaDumpDecomp.java` | Post-script: dump typed C pseudocode for the executed code and the draw path, plus `index.csv` |

Ghidra scripts run headless with `-scriptPath tools/analysis/ghidra`. Their output is decompiler
output: it stays on your machine and is never committed (GUARDRAILS.md).
