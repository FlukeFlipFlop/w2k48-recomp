# Relocations (PT_SCE_RELA) and the "relocation/stub table" segment

Closes the item the plan called *the main gap for Phase 3*. Two separate things
were tangled together in it, and both turn out to be simpler than assumed:

1. the 0x3E00-byte segment at file offset 0x531320 is **not** a relocation table;
2. the eboot has no relocation segment at all, and the modules' relocations are
   already applied in the decrypted file.

## 1. The segment at 0x531320 is PT_SCE_VERSION, not PT_SCE_RELA

`docs/notes/ghidra-analysis.md` and the plan described it as "Sony's relocation/stub
table (`segment_2`, `PT_SCE_RELA`)". Its `p_type` is `0x6FFFFF01` =
**PT_SCE_VERSION** ("toolchain version segment", per VitaLoader Redux's
`ElfPhdr`); `PT_SCE_RELA` is `0x60000000`.
([docs/notes/ghidra-types.md](ghidra-types.md) has the neighbouring `PT_SCE_COMMENT`
= `0x6FFFFF00`.)

It is linker provenance metadata:

* `p_vaddr = 0`, `p_memsz = 0` — never loaded, so nothing can reference it;
* Vita3K skips it (`load_self.cpp`: *"Skipping special segment"*), Redux only
  maps it as a `NOACCESS` file-bytes block;
* its content is a table of **727 length-prefixed entries**:

  ```
  u8  payload_len;            /* = strlen(name) + 4 */
  char name[payload_len-4];   /* e.g. "crt0_main_snc:", "libSceGxm_stub:" */
  u8  trailer[4];             /* 01 03 00 71 in the eboot and libc/libult,
                                 01 03 01 11 in libfios2 */
  ```

  consuming the segment exactly (727 entries, 0x3E00 bytes, no slack).

The names are stub *libraries*, one entry per stub the linker emitted, and their
**order matches our import inventory exactly** (`libSceCtrl_stub` first, then
`libSceSysmodule_stub`, `libSceDisplay_stub`, `libSceCamera_stub`, …). The
per-library counts differ from ours, though — 727 entries against our 598
function stubs + 9 variable imports, with most libraries off by about +2 (and
`libSceNet` off by −3) — so it is not a straight 1:1 stub list. Since the segment
is never loaded, that discrepancy cannot affect the image; it is recorded here so
nobody re-opens it as a correctness question. The four trailing bytes' meaning is
likewise unknown; only their constancy within a file is established.

The modules' version segments are 0x20 bytes and hold one entry each
(`libc:`, `libfios2:`, `libult:`) in the same format — a second, independent
sample that confirms it. They also show the trailer is per-file data rather than
padding: libfios2 has `01 03 01 11` where libc/libult have `01 03 00 71`.

## 2. The eboot has nothing to relocate

| Binary | Sony `e_type` | PT_SCE_RELA |
|---|---|---|
| `eboot.bin` | 0xFE00 ET_SCE_EXEC | **none** |
| `libc.suprx`, `libfios2.suprx`, `libult.suprx`, `right.suprx` | 0xFE04 ET_SCE_RELEXEC | two each (code + data) |

Verified twice: our converted ELF has exactly the phdrs the original SELF's
embedded ELF has (3 for the eboot: 2 × PT_LOAD + PT_SCE_VERSION), so no segment
was dropped in conversion. The eboot is a fixed-address image, which is also why
all 598 import stubs have `0` in the slot at `stub+12` — that slot is a pointer to
a per-import reference table, and this title has none, so the loader patches the
stubs wholesale from the import table (which is what Vita3K does).

## 3. The module relocation format

Decoded from `vita3k/kernel/src/relocation.cpp` (which cites
`vitasdk/vita-toolchain/src/sce-elf.h`). A `PT_SCE_RELA` segment is a bare
sequence of entries; the segment ends after `p_filesz` bytes, and the entries
tile it exactly. Bitfields are LSB-first within each 32-bit word.

| Format | Size | Fields |
|---|---|---|
| 0 | 12 | format:4, symbol_segment:4, code:8, patch_segment:4, code2:8, dist2:4, addend:u32, offset:u32 |
| 1 | 8 | format:4, symbol_segment:4, code:8, patch_segment:4, offset_lo:12, offset_hi:10, addend:22 |
| 2 | 8 | format:4, symbol_segment:4, code:8, offset:16 (**delta**), addend:u32 |
| 3 | 8 | format:4, symbol_segment:4, mode:1, offset:18, dist2:5, addend:22 — a MOVW/MOVT pair in one entry |
| 4 | 4 | format:4, offset:23, dist2:5 — reuses the previous entry's code/symbol/addend |
| 5 | 4 | format:4, dist1:9, dist2:5, dist3:9, dist4:5 — four sites from the previous entry |
| 6 | 4 | format:4, offset:28 — ABS32 whose addend is the word already at the site |
| 7/8/9 | 4 | format:4, offsets:28 — 4×7 / 7×4 / 14×2 packed deltas (×4 bytes), same as format 6 |

Formats 4–9 inherit `patch_segment`, `symbol_segment`, `code` and `addend` from
the preceding entry, and `symbol_segment == 0xF` means "symbol value 0".
`PF_DATA_RELA` (0x10000) in **p_flags** marks the data-relocation segment.
Redux tests that bit in `p_filesz` instead; it is set there on the large code
segments of libc/libfios2 too, so its block comment lands on the wrong segment.
It only uses the value for a label, but the test should not be copied.

## 4. Result: the modules are already relocated

`tools/analysis/decode_relocations.py <elf> [--stats] [--verify] [--csv] [--apply]`
(run it once per binary):

| Binary | entries | patches | codes | segment tiling |
|---|---|---|---|---|
| `libc.elf` | 5,957 + 87 | 6,044 | ABS32 2,562; Thumb MOVW/MOVT 1,741 + 1,741 | 5957×12 = 0x1173C **exactly** |
| `libfios2.elf` | 5,464 + 89 | 5,553 | Thumb MOVW/MOVT 2,598 + 2,598; ABS32 357 | 5464×12 = 0x10020 **exactly** |
| `libult.elf` | 3,965 + 6 | 3,971 | Thumb MOVW/MOVT 1,933 + 1,933; ABS32 105 | 3965×12 = 0xB9DC **exactly** |
| `right.elf` | 51 + 1 | 52 | Thumb MOVW/MOVT 22 + 22; ABS32 8 | 51×12 = 0x264 **exactly** |
| `eboot.elf` | — | — | no PT_SCE_RELA | — |

Every entry in this title is format 0; formats 1–9 are implemented in the decoder
but unexercised here. The MOVW/MOVT counts pair perfectly, and each segment's
entry sizes tile it exactly — both are structural checks that would fail loudly
on a misparsed entry.

Then, the strong one: **`--verify` recomputes every patch from the table and
compares it with the word already in the image — 15,620 / 15,620 sites match**
(`libc` 6,044, `libfios2` 5,553, `libult` 3,971, `right` 52), and `--apply`
produces a **byte-identical file** for all four modules.

Two conclusions:

* **The relocation layer needs no work for Phase 3.** These tables exist to
  adjust a module for a load address other than its link address; at the link
  address every one of them is a no-op. Placing each module at its `p_vaddr` (as
  the plan does) is enough.
* It is also a 15,620-point check on everything upstream: the SELF decryption,
  the segment table, and the ELF conversion. The relocation tables act as a
  checksum on the image, and the image agrees with them everywhere.

Module images for analysis are in `<scratch>/elf-reloc/` and the decoded tables in
`<scratch>/relocations-*.csv` (per-patch: entry offset, format, code, symbol
segment/value, addend, patch segment/offset/VMA).

## 5. What Redux does and does not do here

Redux's `ArmRelocator` processes **per-import reference tables** only: it is
called from `ILibstub` for each imported function (`stub+12`) and imported
variable (the entry-table value). It never reads a `PT_SCE_RELA` segment, so the
module images in the Ghidra projects are *not* relocated — which is harmless
here, because the relocations are no-ops (above). Worth remembering if the
project ever relocates a module or hits an entry format Redux rejects.

## 6. Reproducing

```sh
tools/analysis/decode_relocations.py <scratch>/decrypted/elf/libc.elf --stats --verify
```
