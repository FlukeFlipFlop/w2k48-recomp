# SELF decryption (corrects A05)

**Verified 2026-10-14.** This file explains why the old "Vita3K already decrypted
everything" conclusion was wrong, and how to get decrypted code.

## What is actually on disk

Vita3K's installer decrypts the **NoNpDrm PFS layer** only. The `eboot.bin` it
writes out is still a real SELF with **AES-128-CTR-encrypted, zlib-compressed
segments**:

| | |
|---|---|
| Container | `SCE\0` v3, header_type 1, `header_len` 0x1000 |
| `sce_type` | 1 (SELF) |
| `key_revision` | 1 |
| `self_type` | 8 (APP) |
| `sys_version` | `0x0001000000000000` |
| Segments (seg info @ 0x140) | `{offset, length, compression=2, encryption=1}` |

Segment flags mean: `compression = 2` zlib, `encryption = 1` **encrypted**
(2 = plain). `zlib.decompress` on the segment bytes fails with
`incorrect header check` for every segment, and none of the on-disk segments
contain ASCII: the emulator decrypts them in memory at load time
(`vita3k/modules/module_parent.cpp` → `decrypt_fself`).

Implication: `vita-unmake-fself` on the dumped `eboot.bin` silently produces
**5 MB of ciphertext** — an ELF that looks plausible but has no strings, no
code, and no module info. That is why `readelf`-only checks looked fine while the
result was garbage.

## How to decrypt it here

The app's license is installed by Vita3K at

```
~/.local/share/Vita3K/Vita3K/ux0/license/PCSA00015/UP9000-PCSA00015_00-WIPEOUT2048BASE0.rif
```

The `key` field (offset 0x50, 16 bytes) is the **klicensee**. With it:

```bash
python3 tools/decrypt_self.py <dump dir>/PCSA00015/eboot.bin \
    --rif ~/.local/share/Vita3K/Vita3K/ux0/license/PCSA00015/UP9000-PCSA00015_00-WIPEOUT2048BASE0.rif \
    -o <scratch>/decrypted/eboot.dec.self \
    --elf build/game/eboot.elf
```

Same for `sce_module/{libc,libfios2,libult}.suprx`. The script is a faithful
port of Vita3K's `decrypt_fself`/`get_segments` (keys are parsed from
`Vita3K/vita3k/packages/src/sce_utils.cpp` so it tracks the emulator):

1. `predec = AES-128-CBC(klic, NPDRM key/iv)` — NPDRM key for `key_revision < 2`
   and its all-zero IV are in `sce_utils.cpp` (not repeated here).
2. `dec_in = AES-128-CBC(metadata[0:64], predec, NPDRM iv)`.
3. `metadata_info = AES-256-CBC(dec_in, METADATA key/iv)` → `key[0:16]`,
   `iv[32:48]`; for this title the METADATA key and IV are the
   SELF/APP revision 1 entry in `sce_utils.cpp`.
4. `dec1 = AES-128-CBC(rest of metadata, metadata_info.key/iv)` → `MetadataHeader`
   (section/key counts), then `MetadataSection`s and a 16-byte key vault.
5. Each AES-128-CTR section gives a segment's `key`, `iv`, `offset`, `size`, and
   whether it is deflated; decrypt then `zlib.decompress`.

Verification: all three eboot segments inflate to exactly their `p_filesz`
(`0x504914`, `0x2b318`, `0x3e00`) and the payload contains `WO_Game`,
`SceGxm`, `SceLibKernel` — matching the names Vita3K logs when it loads the
game.

## Artefacts

| Path | What |
|---|---|
| `<scratch>/decrypted/eboot.dec.self` | decrypted fake SELF (what `vita-unmake-fself` expects) |
| `build/game/eboot.elf` | standalone ELF for Ghidra/objdump (`e_type` stamped ET_EXEC) |
| `<scratch>/decrypted/{libc,libfios2,libult}.dec.suprx`, `<scratch>/decrypted/elf/*.elf` | same for the bundled modules |

`<scratch>/` is scratch space for derived, git-ignored game data; it can be
regenerated from the dump with the commands above.

## Scripted setup from the user's dumps (2026-11-13)

`make setup ROMS=<dir>` (`tools/setup_game.py`) does the eboot and asset steps in one go, for the
**01.04** binary only: it reads `mai_moe/eboot_origin.bin` out of `PCSA00015_patch.zip` (not the hooked
top-level `eboot.bin`), refuses it unless its sha256 is the one in `data/eboot.sha256`
(`f68bcfa1...661f14`), and decrypts it with `tools/decrypt_self.py` to `build/game/eboot.elf`. That eboot is
a plain FSELF (segments not encrypted), so no `.rif` or key is needed; the key table comes from
Vita3K's `sce_utils.cpp` when a tree is present and from the script's built-in copy otherwise. It then
extracts `data.psarc` (base zip), `data1.psarc`, `data2.psarc` (patch zip) into `build/game/data` in that
order, merges the DLC (`tools/merge_dlc.py`), and writes `build/game/.setup-stamp` (sha256 of each input zip);
a repeat run with the same inputs is a no-op. The text below describes the older 01.00 RIF route, which
is still how the other SELFs (libc, libfios2, libult) were decrypted.

## Independent verification

Two checks, run with a private verification script:

1. **Second AES implementation.** Every segment is re-decrypted through the
   **OpenSSL CLI** and compared with the pyca/cryptography result, so cipher
   usage and key derivation are verified end-to-end rather than by structure.
2. **Byte-for-byte against the emulator itself.** Vita3K's GUI
   *Decrypt all selfs* action (`decrypt_selfs` → the same `decrypt_fself` used at
   load time) writes its own decrypted SELFs to
   `<cache>/decrypted_selfs/<TITLE_ID>/`. Those were copied into
   `<scratch>/vita3k-decrypted/PCSA00015/` and our output is compared with them
   byte-for-byte.

Result 2026-10-14 — **PASS on all five SELFs, all byte-identical**:

| SELF | Module | Size | SHA-256 (ours == Vita3K) |
|---|---|---|---|
| `eboot.bin` | `WO_Game` | 5,464,352 | `a6b3654a371f85b0…` |
| `sce_module/libc.suprx` | `SceLibc` | 332,068 | `9926e6a91d9881e7…` |
| `sce_module/libfios2.suprx` | `SceLibFios2` | 232,860 | `b8b7d87735b7eb29…` |
| `sce_module/libult.suprx` | `SceUlt` | 143,944 | `8801aa6e39a78f95…` |
| `sce_sys/about/right.suprx` | `SceGameRightPlugin` | 17,036 | `17cde4b72bbe7ea4…` |

Earlier cross-checks (Vita3K's load log naming `WO_Game`/NID `0x5063D7C9` at
`0x813F2108`; VitaLoader Redux resolving imports at exactly our addresses) are
now superseded by this: our container and payload are bit-identical to the
emulator's own decryption.

Two things this flushed out:

- The container header the decryptor writes had its fields in the wrong slots
  (elf/self size, self_offset, appinfo/elf/phdr/section offsets were shifted by
  one field) and was missing the version/control-info blocks. Fixed to match
  Vita3K's `decrypt_fself` layout exactly — which is what makes the byte
  comparison pass.
- `right.suprx` is a **USER**-type SELF (`self_type 0x0D`, `sysver
  0x10000000000`), not an APP one; the key lookup must use the module's real self
  type (the `SELF_TYPE_IDS` map). It has no `sce_module/`-style peers: it is the
  app's "right/legal" plugin.

Level 3: Vita3K can also dump the ELF it *loads* (decrypted and relocated) via
Settings → Debug → **ELF Dumping** (`kernel.debugger.dump_elfs`, GUI-only) into
`<log path>/elfdumps/PCSA00015/`. For the relocation half this is now moot: the
tables are decoded and verified directly against the image
([relocations.md](relocations.md)), and the eboot has none to apply.

## Notes / gotchas

- `vita-unmake-fself` **segfaults** on these SELFs. Its `SCE_header` /
  `segment_info` offsets disagree with the real SELF v3 layout (it reads
  `appinfo_offset` where the file has `shdr_offset`, and its segment-info stride
  is wrong for a 3-entry table), so it walks off the table. The decrypted SELFs
  are therefore converted with `decrypt_self.py --elf` instead, which writes the
  ELF image directly. Keep the tool around only for SELFs whose layout it
  matches — note our *output* follows Vita3K's own `decrypt_fself` layout
  (verified byte-identical above), not the layout this tool expects.
- In the fake SELF/ELF, `e_entry = 0x3f2108` is **not** a file offset: the top
  two bits select the program-header index of the segment holding the module
  info and the low 30 bits are the offset inside that segment
  (`load_self.cpp`: `e_entry >> 30`, `e_entry & 0x3fffffff`). For this eboot the
  module info is at `0x81000000 + 0x3f2108 = 0x813F2108`, i.e. file offset
  `0x3F3108` in the ELF (segment 0 file offset 0x1000). Vita3K's log confirms
  `NID_MODULE_INFO at 0x813F2108`.
- Inside the module info, pointers are **segment-relative offsets**; inside the
  import/export entries they are **absolute guest addresses**.
