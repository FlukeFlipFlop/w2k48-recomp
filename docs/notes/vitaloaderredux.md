# Ghidra analysis with VitaLoader Redux (comparison)

**Verified 2026-10-14.** Two independent Ghidra setups now exist for the same
binaries, both driven headless and both kept **inside the workspace** — nothing
was installed into `~/.ghidra` or the Ghidra install directory.

## Setup (no installs, no Gradle)

1. Cloned into the workspace: `VitaLoaderRedux/` (CreepNT's maintained fork,
   Ghidra 12 support added Dec 2025) and `vita-headers/` (vitasdk NID databases).
2. Built Redux with plain `javac` against Ghidra's own jars — Gradle is *not*
   needed for this extension:

   ```bash
   G=$GHIDRA_INSTALL_DIR/Ghidra
   CP=$(find $G/Framework $G/Features $G/Processors $G/Debug -name '*.jar' | tr '\n' ':')VitaLoaderRedux/lib/yamlbeans-1.15.jar
   javac -nowarn -cp "$CP" -d build/classes $(find src/main/java -name '*.java')
   jar cf <ext>/lib/VitaLoaderRedux.jar -C build/classes .
   ```

   (`yamlbeans-1.15.jar` is vendored in the repo's `lib/`.)
3. Packaged the extension layout manually (`extension.properties`,
   `Module.manifest`, `lib/`, `data/`, `ghidra_scripts/`) into
   `<scratch>/ghidra-ext/VitaLoaderRedux/`.
4. **Isolation is only partial — worth knowing before the next run.** Ghidra 12
   honours `XDG_CONFIG_HOME` for the *settings* dir (which is why the extension
   is discovered from the workspace copy), but some artefacts are still written
   under `user.home` / `~/.config/ghidra/ghidra_12.1.4_PUBLIC/` regardless:
   `application.log`, `script.log`, `java_home.save`, `preferences` and the
   `osgi/` bundle + compiled-script cache. So a first Ghidra run creates a
   ~440 KB `~/.config/ghidra/…` directory; that is standard Ghidra behaviour
   (every user gets one on first launch), it holds no game data, and it can be
   deleted safely — but it is *not* zero-footprint, and redirecting `HOME` alone
   does not change it either.

   The extension itself lives workspace-locally at

   ```
   <scratch>/ghidra-xdg/ghidra/ghidra_12.1.4_PUBLIC/Extensions/VitaLoaderRedux/
   ```

   and the run log confirms it is loaded: `Using Loader: ARM ELF-PRX for
   PlayStation®Vita`.

   ```bash
   XDG_CONFIG_HOME=$PWD/work/ghidra-xdg XDG_CACHE_HOME=$PWD/work/ghidra-xdg/cache \
   VLR_DATABASE_PATH=$PWD/work/nid-db/combined \
   analyzeHeadless <scratch>/ghidra-project-redux W2048redux \
     -import <scratch>/decrypted/elf-raw/eboot.elf -overwrite -processor ARM:LE:32:v7 \
     -scriptPath tools/analysis/ghidra \
     -postScript VitaRunNID.java 12 \
     -postScript VitaCensus.java $PWD/data/census.csv \
     -analysisTimeoutPerFile 1800
   ```

5. Redux's loader only accepts PRX-format ELFs, so the input is the ELF with
   Sony's original `e_type` (`decrypt_self.py --elf-etype raw`):
   `e_type 0xFE00` (eboot) / `0xFE04` (modules) — both supported.
6. Redux's `NID Resolution` analyzer is **not enabled by default**, so headless
   auto-analysis skips it; `tools/analysis/ghidra/VitaRunNID.java` invokes it directly.

## Loader comparison — eboot

| | Ghidra ELF loader + our scripts | VitaLoader Redux |
|---|---|---|
| Input `e_type` | `ET_EXEC` (stamped) | `0xFE00` native |
| Memory blocks | `segment_0/1`, relocation segment in its own address space | `.text`, `.data`, **`VarImport [FFF00000-FFF7FFFF]`**, relocation segment |
| Functions | 11,588 | 11,645 |
| Thumb / ARM | 11,026 / 562 | 11,047 / 598 |
| Symbols | 51,048 | 194,506 (195,093 after NID run) |
| Relocations | not applied | **applied** (variable imports get their own block, so
code reading `imp_*` addresses resolves there) |
| Import names | our `imp_<name>` labels on the 607 entry slots | proper libstub/libent tables + 587 names from the NID analyzer |
| Extras | — | module info / process param / libc param markup, entrypoint marking, GNU demangling, typed structs, MeP-c5 |

**Cross-validation:** Redux's resolved import addresses are *identical* to the
addresses our independent inventory computed — e.g. `sceCtrlReadBufferPositive`
at `0x813EFBA8`, `sceGxmInitialize` at `0x813F04B8`, matching
`data/imports-eboot.csv`. Two unrelated implementations agreeing address-for-
address is good evidence both are right.

## NID database comparison (private tooling)

| Source | Format | NIDs |
|---|---|---|
| Vita3K `nids.inc` | generated table | 7,360 |
| vitasdk `vita-headers/db/360` | YAML v2, one file per module (156 files) | 9,464 |
| combined folder (`<scratch>/nid-db/combined/`) | both, loaded together | 16,000+ |

Against the game's **607 imports**:

| Metric | Count |
|---|---|
| resolved by both | 565 |
| only Vita3K (all `SceMp4`) | 14 |
| only vitasdk (C runtime data vars `_Stdout`/`_Ctype`/`_Touptab`, C++ vtables like `_ZTVSt12length_error`) | 9 |
| resolved by neither | 19 (`SceNearUtil` 12, `SceMp4` 5, `SceGxm` 1, …) |
| name disagreements | **0** |

So the two databases are complementary rather than conflicting: the best
coverage is **both together, 588/607 = 96.9%**. Redux applied 587 names with the
combined DB (matches within one).

A private script converts Vita3K's table into Redux's
scheme-v3 YAML, so the combined DB is fully reproducible from the workspace.

Caveat: the combined DB makes the analyzer log ~500 *name conflict* messages
(same NID claimed by different names in different databases/firmware variants).
For anything where a wrong name would mislead, run the analyzer once per database
and diff — the `Clear old names` option is off-by-default is what makes
successive application possible.

## Modules

All three `sce_module/*.suprx` were also imported into
`<scratch>/ghidra-project-redux/W2048redux` with the same settings
(`e_type 0xFE04`, ET_SCE_RELEXEC). Redux's analyzer names **exports** as well as
imports, which is where most of the gain is for the modules:

| Module | Symbols before → after NID run | Names applied |
|---|---|---|
| `libc` | 11,398 → 12,815 | 1,417 |
| `libfios2` | 4,764 → 4,991 | 227 |
| `libult` | 3,385 → 3,459 | 74 |

Matches expectation: `libc` exports `SceLibc`/`SceLibm`/`SceLibstdcxx`
(269 + 198 + 379 functions plus hundreds of variable exports), `libfios2` exports
149 `SceFios2` functions, `libult` 53 `SceUlt` functions.

Logs: `<scratch>/ghidra-redux-modules.log`,
`<scratch>/ghidra-functions-redux-{libc,libfios2,libult}.csv`.

## Which to use

- **Redux is the better *analysis* environment** (relocations, Vita-aware markup,
  import tables, NID naming) — it is now the default for looking at code.
- **Our Python scripts remain the reproducible *inventory* path**: they produce
  the HLE work list (`<scratch>/imports-*.csv`) and the shader census without needing
  Ghidra, and they are what the runtime/Phase 4 work consumes. `VitaCensus.java`
  works on either project, which keeps the two comparable.
- Both setups are kept in the workspace, so we can A/B any future finding.

## Still open

- The 19 NIDs no database knows (`SceNearUtil` 12, `SceMp4` 5, `SceGxm` 1, …) —
  late-firmware/undocumented; name them by hand if the HLE runtime needs them.
- Redux labels the eboot's third segment `seg02_SCE_VERSION` — which is exactly
  right: it is `PT_SCE_VERSION`, unloaded metadata, not a relocation table. Redux
  never reads a `PT_SCE_RELA` segment (it only applies per-import reference
  tables), so the module images in its project are unrelocated, but this title's
  relocations are no-ops anyway — see [relocations.md](relocations.md).
- The SDK type layer Redux does *not* provide (structures, enums, prototypes for
  `SceGxm`/`SceCtrl`/…) is now imported from `vita-headers` and applied to the
  import stubs — see [ghidra-types.md](ghidra-types.md).
