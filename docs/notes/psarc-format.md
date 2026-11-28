# `data.psarc` format and extraction

**Verified 2026-10-14** with `tools/psarc.py` (all numbers below are checks the
tool asserts).

`<dump dir>/PCSA00015/PSP2/data.psarc` is 1,683,582,170 bytes, `PSAR` v1.4, `zlib`,
and holds **18,442 entries (3,350,857,012 bytes uncompressed)** — essentially the
whole game besides the executable.

## Layout

```
header (32 bytes)
  0x00 "PSAR"
  0x04 u32 version        0x00010004 (1.4)
  0x08 "zlib"
  0x0C u32 toc_length     == offset where the data area starts
  0x10 u32 toc_entry_size 30
  0x14 u32 toc_count      18442
  0x18 u32 block_size     65536 (uncompressed bytes per block)
  0x1C u32 archive_flags  1
toc_count entries of 30 bytes, from 0x20:
  +0x00 md5[16]           (0 for entry 0)
  +0x10 u32 zindex        index of the entry's first block in the block table
  +0x14 u40 length        uncompressed size
  +0x19 u40 offset        absolute file offset of the entry's first block
block length table: u16 per block, from 0x20 + toc_count*30 to toc_length
  0 means a full, stored 65536-byte block (65536 does not fit in u16)
```

Blocks are consecutive from `zindex`; each inflates to at most `block_size`
bytes and an entry ends once `length` bytes are produced.

**There is no name table.** Entry 0 is instead a plain-text file list: its
1,111,581 bytes are newline-separated paths, and **entry `i+1` is line `i`**.
This is what makes a useful extraction possible.

Checks baked into the tool: the block-length table sums to exactly
`archive_size - toc_length` (1,682,901,966), and `toc_length` == the offset of
the first zlib stream (`78 da`).

## Usage

```bash
python3 tools/psarc.py info    <dump dir>/PCSA00015/PSP2/data.psarc
python3 tools/psarc.py verify  <dump dir>/PCSA00015/PSP2/data.psarc   # block-table sum check
python3 tools/psarc.py list    <dump dir>/PCSA00015/PSP2/data.psarc   # index<TAB>length<TAB>name
python3 tools/psarc.py cat     <dump dir>/PCSA00015/PSP2/data.psarc 3
python3 tools/psarc.py extract <dump dir>/PCSA00015/PSP2/data.psarc <out dir>
python3 tools/psarc.py gxp     <dump dir>/PCSA00015/PSP2/data.psarc --out shader-census.csv
```

Extraction writes the real paths (plus `manifest.csv` with
index/name/md5/offset/length/sha256). Full run: 18,442 files, 3.2 GiB, a few
minutes in Python (single-threaded), output in `<scratch>/psarc/` (regenerable).

Answers Gemini plan 1.9: the container format is known and unpacked, so 1.8
(shader census) and later data work can run on loose files.
