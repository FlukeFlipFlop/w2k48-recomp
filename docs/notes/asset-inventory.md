# Asset inventory and shader census (Gemini plan 1.7-1.9)

Produced by `tools/psarc.py stats` / `gxp` and a private magic-scan tool. Covers the
whole game: `PSP2/data.psarc` (18,442 entries) plus the decrypted executables.

## File types in `data.psarc` (uncompressed sizes)

| Ext | Files | Bytes | Notes |
|---|---|---|---|
| `.gxt` | 9,913 | 1,593,302,768 | PS Vita "GXT" textures (`GXT\0` v3.00) |
| `.at9` | 4,561 | 251,569,512 | ATRAC9 audio |
| `.rcsmodel` | 953 | 791,809,723 | level/vehicle geometry |
| `.vex` | 1,059 | 16,413,824 | vertex data |
| `.rcsmaterial` | 698 | 63,174,412 | materials — **these embed the GXP shaders** |
| `.xml` | 699 | 8,262,967 | config (e.g. `AudioConfig.xml`) |
| `.bnk` | 40 | 128,346,770 | audio banks (engine/UI sound) |
| `.mp4` | 27 | 355,273,091 | intro/menu video |
| `.probes` | 28 | 59,181,264 | light probes (1 embeds shaders) |
| `.pvs` | 28 | 16,091,660 | precomputed visibility |
| `.col` | 17 | 14,668,889 | collision |
| `.rcsanimclip` / `.rcsskeleton` | 49 / 49 | 32.8 MB | animation |
| `.png` / `.fnt` / `.txt` / misc | ~120 | small | |

Building-path strings leak through in some assets, e.g. a `.vex` header contains
`E:/WorkNGP/Games/Branches/Wipeout/Wipeout/Data/...` — useful for correlating
assets with the game's original tree.

## Shader census (assumption A20)

`GXP\0` programs found by scanning decompressed data + executables:

| Source | Instances | Unique SHA-256 |
|---|---|---|
| `data.psarc` (698 `.rcsmaterial` + 1 `.probes`) | 44,666 | 10,573 |
| `eboot.elf` (111, at file offsets 0x511f58+) | 111 | 106 |
| `libc` / `libfios2` / `libult` | 0 | 0 |
| **Total** | **44,777** | **10,679** |

Interpretation for A20: every shader the game can use appears to exist as static
data (nothing is generated at runtime by the executable), so ahead-of-time
translation is viable (D13). The remaining uncertainty is whether the *runtime*
set is a subset — answered in Phase 4 by hashing programs at
`sceGxmShaderPatcherRegisterProgram` and diffing against
`<scratch>/shader-census.csv`.

Note the numbers: ~10.7k unique programs is a large shader set. The `.rcsmaterial`
files carry ~64 programs each (variants per environment/lighting combination),
which is why `SHA-256` counts are much lower than instance counts. Per-file
counts are in `<scratch>/shader-census.csv`.

## Instruction-set census (assumption A09) — estimate

Ghidra's `TMode`-based census (plan 1.7) still needs the Ghidra step, but a raw
pattern count over the eboot's 5.26 MB text segment already points one way:

| Pattern | Count |
|---|---|
| Thumb `push {..,lr}` (`0xB5xx`) | 31,511 |
| Thumb-2 `push.w` (`0xE92D` at 2-byte alignment) | 3,722 |
| ARM `push {..,lr}` (`0xE92D4xxx`) | 265 |
| Thumb `bl`/`blx` prefixes | 681,712 |
| ARM `bl` (`0xEBxxxxxx`) | 29,263 |

Most function prologues are Thumb, consistent with A09 ("most game code is
Thumb-2"); the ARM `bl` hits are likely mostly misread Thumb-2 32-bit
instructions. Treat as directional until the Ghidra census runs.

## Executables

| Module | Kind | Load address | Notes |
|---|---|---|---|
| `eboot.bin` / `WO_Game` | APP, module NID `0x5063D7C9` | `0x81000000` (text), `0x81505000` (data) | entry `0x812E38B8`, 4.6 MB BSS |
| `libc.suprx` | PRX | `0x81000000` | Sony C runtime |
| `libfios2.suprx` | PRX | `0x81000000` | Fios2 file I/O |
| `libult.suprx` | PRX | `0x81000000` | Sony "ult" threading/util |

No `.suprx`/`.prx` path strings exist in the eboot: extra system modules come
from `vs0:sys/external/` via `sceSysmoduleLoadModule`, not from the app
directory (relevant to A29).
