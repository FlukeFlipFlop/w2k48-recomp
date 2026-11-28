# Game metadata & decryption status

WipEout 2048 (PS Vita), NTSC release (`PCSA00015`), **re-keyed to `APP_VER 01.04` on 2026-10-23**
(DECISIONS.md D22).

## Identification (`APP_VER 01.04` active target)

| Field | `01.04` Patch (`PCSA00015_patch.zip`) | `01.00` Base (`PCSA00015.zip`) |
|---|---|---|
| TITLE_ID | `PCSA00015` | `PCSA00015` |
| TITLE / STITLE | `WipEout(R) 2048` | `WipEout(R) 2048` |
| APP_VER | **`01.04`** | `01.00` |
| PSP2_SYSTEM_VER | `0x01670000` (firmware 01.670) | `0x01060000` (firmware 01.060) |
| PSP2_DISP_VER | `01.670` | `01.060` |
| CONTENT_ID | `UP9000-PCSA00015_00-WIPEOUT2048BASE0` | `UP9000-PCSA00015_00-WIPEOUT2048BASE0` |
| NP_COMMUNICATION_ID | `NPWR02333_00` | `NPWR02333_00` |
| CATEGORY | `gp` (game patch) | `gd` (game) |
| PUBTOOLINFO | `c_date=20120606` | `c_date=20111210` |
| SAVEDATA_MAX_SIZE | `8192` KB | `8192` KB |

## ROM archives (`roms/`)

All source dumps live in `roms/` (git-ignored):

| Archive | Contents | Notes |
|---|---|---|
| `roms/wipeout2048-mai-patch-dlc/PCSA00015_patch.zip` | **`APP_VER 01.04` update** (`mai_moe/eboot_origin.bin`, `PSP2/data1.psarc` 31.9 MB, `PSP2/data2.psarc` 109.8 MB, `sce_module/*.suprx`) | Active binary and patch asset source |
| `roms/wipeout2048-mai-patch-dlc/PCSA00015.zip` | `APP_VER 01.00` MaiDump base (`PSP2/data.psarc` 1.68 GB, `mai_moe/eboot_origin.bin`) | Base `data.psarc` source; `mai_moe/eboot_origin.bin` verified 100% byte-identical in both `PT_LOAD` segments to our offline decryption of the NoNpDrm `01.00` SELF (`A05` confirmed) |
| `roms/wipeout2048-mai-patch-dlc/PCSA00015_addc.zip` | Optional HD (`dlc1.psarc` 311.4 MB) and Fury (`dlc2.psarc` 278.2 MB) DLC packs | Optional `addcont0:` packs. The game reads their tracks through `app0:PSP2/Data/art/published/DLC1/environments/...`, so `tools/merge_dlc.py` merges them (add-only; the patch wins) into `build/game/data`. Without that the Fury campaign (Talons_Junction etc.) races on a black screen with no track (<scratch>/fury-dlc-race-black-screen/FINDINGS.md) |

**What the DLC packs change in the game (user, 2026-11-09; game knowledge, not yet measured here).** The packs only *add*
content: their own campaigns, events, tracks and ships, in a separate environment (`DLC1/environments/...`, `hdships/...`). They
do not modify the base game's races: a base track, a base attract race or a base campaign event loads the same assets with or
without the DLC merged. Consequences:
- a regression seen in a base attract race is not explained by the DLC merge;
- DLC content (for example the Fury event on Talons_Junction, which loads `hdships/<ship>/livery1/...`) is a different workload from a base race;
- a framehash baseline can still change with the merge, through menus or the attract pick, so GUARDRAILS 85 still applies.

Check when it matters: a base race with `W2048_TRACE_FIOS=1` opens no `DLC1/` or `hdships/` path (task-62 records whether it does).
| `roms/WipEout 2048 (PCSA00015) (NTSC).zip` | Original NoNpDrm `01.00` dump | Archived; superseded by `01.04` |

**Important MaiDump note:** In MaiDumpTool archives, top-level `eboot.bin` has an 8-byte hook patched
into segment 0 to load `mai.suprx`, whereas **`mai_moe/eboot_origin.bin` is the unmodified on-console
decrypted FSELF** (`compression=1` uncompressed, `encryption=2` plaintext). Always use
`mai_moe/eboot_origin.bin` (copied to `<dump dir>/PCSA00015/eboot.bin`).

## `APP_VER 01.04` executable layout (`eboot_origin.bin`)

| Property | `01.04` Value | (`01.00` Value, retired) |
|---|---|---|
| FSELF SHA-256 | `f68bcfa1b9bfce6f3e8c2a13d7cb0d0f5da22c63e17a2e9694ac6ec72f661f14` | `f4a7846f32ca93a3...` (encrypted SELF) |
| `e_entry` (module info) | `0x003f4250` -> `0x813f4250` (`WO_Game`) | `0x003f2108` -> `0x813f2108` |
| `module_start` | **`0x812ed858`** (Thumb) | `0x812e38b8` (Thumb) |
| Segment 0 (`RX`) | `0x81000000..0x815181e8` (`filesz = 0x5181e8`, SHA-256 `52620ac3b5db3384...`) | `0x81000000..0x81504914` (`filesz = 0x504914`) |
| Segment 1 (`RW`) | `0x81519000..0x8153fae0` (`filesz = 0x26ae0`, `memsz = 0x4ce7c0`, SHA-256 `89923ccd8be19729...`) | `0x81505000..0x81530318` (`filesz = 0x2b318`) |
| Exports / Imports | `0x813f42ac..0x813f42cc` / `0x813f42cc..0x813f4c58` | `0x813f2164..0x813f2184` / `0x813f2184..0x813f2b10` |
| Imported symbols (`data/imports-eboot.csv`) | `607` (598 func, 9 var; 5 unresolved NIDs) | `607` (5 unresolved NIDs) |
| Ghidra VitaLoader Redux census (`data/census.csv`) | `11,822` functions (11,224 Thumb, 598 ARM), `48,614` symbols | `11,645` functions |
| Lifted basic blocks (`build/ir-eboot.txt`) | `300,236` blocks (0 refused; 359 MB IR dump) | `286,937` blocks |
| Static call graph (`data/callgraph/`) | `119,395` edges (`96,393` call, `15,970` import, `2,073` cross-branch, `4,959` indirect), `9,591` distinct `fn_hash` | `120,541` edges |

## Decrypted `01.04` module payloads (`<scratch>/decrypted/elf/`)

| Binary | Segment sizes (bytes) | Module info name |
|---|---|---|
| `eboot.elf` | `0x5181e8 + 0x26ae0` | `WO_Game` |
| `libc.elf` | `0x3c7dc + 0x15a4 + 0xe70c + 0x414` | `SceLibc` |
| `libfios2.elf` | `0x221b0 + 0x48b0 + 0xcd2c + 0x42c` | `SceLibFios2` |
| `libult.elf` | `0x1406c + 0x800 + 0xba30 + 0x48` | `SceUlt` |

## Game data containers (`build/game/data`)

In `01.04`, `System_Fios.cpp` mounts `data.psarc`, `data1.psarc`, and `data2.psarc` at `app0:PSP2/`.
Extracting `data.psarc` (base) followed by `data1.psarc` (855 entries) and `data2.psarc` (1,527 entries,
1,810 total patched files written) into `<scratch>/psarc` produces the merged `01.04` asset tree in
`build/game/data` (base manifest preserved as `<scratch>/psarc/manifest-base-0100.csv`).
