# eboot SELF → ELF (Phase 1.3–1.4)

Verified 2026-10-14. Addresses assumption **A08** (Gemini plan 1.3/1.4).
See [self-decryption.md](self-decryption.md) for why the dumped `eboot.bin`
is **not** usable as-is.

## The dump's `eboot.bin` is an encrypted SELF

`<dump dir>/PCSA00015/eboot.bin` starts with `SCE\0` (SELF v3) and its segments are
AES-128-CTR encrypted + zlib compressed, so:

```
$ readelf -h <dump dir>/PCSA00015/eboot.bin
readelf: Error: Not an ELF file - it has the wrong magic bytes at the start
$ PSVita-RE-tools/vita-unmake-fself/src/vita-unmake-fself <dump dir>/PCSA00015/eboot.bin
Warning: could not decompress segment N ... -3      # for every segment
```

That "warning" is fatal in effect: the tool then copies compressed-and-encrypted
bytes verbatim, producing a 5.4 MB ELF of ciphertext (no strings, no module
info, `e_entry` meaningless). An earlier revision of this note misread that
output as a successful conversion.

## Correct pipeline

```bash
python3 tools/decrypt_self.py <dump dir>/PCSA00015/eboot.bin --rif <title>.rif \
    -o eboot.dec.self --elf build/game/eboot.elf
```

`--elf` bypasses `vita-unmake-fself` (which segfaults on this SELF layout) and
writes the ELF image directly, with `e_type` stamped `ET_EXEC` so Ghidra/objdump
accept it. Same for `sce_module/{libc,libfios2,libult}.suprx` →
`<scratch>/decrypted/elf/{libc,libfios2,libult}.elf`.

## `readelf` sanity check (A08)

```
$ readelf -h -l build/game/eboot.elf
ELF32, little endian, ARM, EABI5 (0x05000000), e_entry 0x3f4250 (APP_VER 01.04; the 01.00 eboot has 0x3f2108)
Type:  EXEC (ET_EXEC)   [Sony's e_type is 0xFE00; see note below]
Phdrs: 3, no section headers (e_shoff = 0)
```

| Phdr | Type | Offset | VirtAddr | FileSiz | MemSiz | Flags |
|---|---|---|---|---|---|---|
| 0 | LOAD | 0x001000 | 0x81000000 | 0x504914 | 0x504914 | R E |
| 1 | LOAD | 0x506000 | 0x81505000 | 0x2b318 | 0x4d11f8 | RW |
| 2 | `0x6FFFFF01` | 0x531320 | 0 | 0x03e00 | 0 | — |

Findings:

- **A08 holds**: the executable is a Sony-specific relocatable
  (`e_type = 0xFE00`) that loads at **`0x81000000`**, exactly the conventional
  Vita address. All segments are already mapped at their runtime addresses, so
  Ghidra, the Vita3K run logs, and our future runtime can share one address
  space. (`decrypt_self.py` re-stamps `e_type` as ET_EXEC only to keep standard
  tooling happy; the address space is unchanged.)
- Text is 5.0 MB; the data segment is 0.17 MB on disk with **4.6 MB of BSS**
  (MemSiz − FileSiz = 0x4A5EE0).
- `readelf -r` reports *no* relocations, and the reason is simply that there are
  none: phdr 2 is Sony `PT_SCE_VERSION`, unloaded linker metadata, and the eboot
  has no `PT_SCE_RELA` segment at all. Plan step 1.4's "relocation sections
  should be present" does not apply to a fixed-address executable —
  [relocations.md](relocations.md).
- `e_entry = 0x3f4250` (APP_VER 01.04; 0x3f2108 in 01.00) is **not** a file offset or entry address: top 2 bits =
  segment index, low 30 bits = offset of the SCE module info inside that segment
  (Vita3K: `e_entry >> 30` / `& 0x3fffffff`). Module info therefore sits at
  `0x813F4250` (01.04; `0x813F2108` in 01.00).
