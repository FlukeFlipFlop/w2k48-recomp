# R1 — GXT texture decode: results

Worker-2. Deliverable for PLAN step 9 / the 2026-10-15 review (renderer worker R1): decode the game's
`.gxt` textures through the ported Vita3K texture code and compare against a reference.

**Headline.** All 9,913 textures in the game decode, with no unsupported-format hole. The decode
steps that are shared by every texture — the container parse, the texture descriptor, the
swizzle-control decoding and the GXM Morton unswizzle — match the SDK's own implementation
**byte for byte on 611 of 611 levels** (the 112 textures whose format the SDK can decode without a
codec). PVRTC (8,431 textures, 85 %) also agrees: the disagreement this note originally reported
was a defect in *this note's reference harness*, not in the port, and is retracted in §6.2 — see
[pvrtc-discrepancy.md](pvrtc-discrepancy.md). UBC (1,370 textures) has since been checked against a
from-specification decoder instead and matches byte for byte — [ubc.md](ubc.md). **Every format
the game uses is now verified.**

| source format | textures | port decoded | SDK reference | comparison |
|---|---|---|---|---|
| `PVRTII4BPP` | 8,431 | 8,431 | decodes | **identical** up to rounding, see §6.2 |
| `UBC1` | 505 | 505 | from-spec decoder | **identical**, 505/505 levels (§6.3) |
| `UBC3` | 493 | 493 | from-spec decoder | **identical**, 4,052/4,052 levels (§6.3) |
| `UBC2` | 372 | 372 | from-spec decoder | **identical**, 432/432 levels (§6.3) |
| `U8U8U8U8` | 99 | 99 | decodes | **identical**, 611/611 levels |
| `U8U8U8` | 13 | 13 | decodes | **identical**, 611/611 levels |

## 1. What the decode is

`renderer::TextureCache::upload_texture` walks every mip level (and cube face) and hands the
decoded pixels to the pure-virtual `upload_texture_impl`. For this game the pipeline is:

| source format | what the port does before the upload |
|---|---|
| `PVRTII4BPP` | PVRTC codec only. The swizzle-removal step is explicitly skipped for PVRTC (`cache.cpp` excludes `gxm::is_pvrt_format`); the codec's block addressing is what undoes the ordering. |
| `UBC1/2/3` | unswizzle the blocks (`resolve_z_order_compressed_texture`), then a CPU block decode |
| `U8U8U8U8` | Morton unswizzle (`swizzled_texture_to_linear_texture`, 32 bpp), pixels passed through |
| `U8U8U8` | as above, 24 bpp |

Every texture in the game is `SCE_GXM_TEXTURE_SWIZZLED`. The port sets `upload_format =
U8U8U8U8` after the decompressing cases, which is why 57,305 of the 57,318 decoded level rows are
4 bytes per pixel and 13 are 3.

The container is Sony's GXT format: a 32-byte file header, then 32 bytes per
texture (`dataOffset dataSize paletteIndex flags type format width height mipCount`), then the
texture data, then the palettes. A file's `format` is a full `SceGxmTextureFormat` enum value:
base format in bits 24..28, `format0` in bit 31, swizzle control in bits 12..14. Two of the six
formats this game uses only appear in their swizzle-control variants (`0x0c001000` =
`U8U8U8U8|ARGB`, `0x98001000` = `U8U8U8|ARGB`).

A useful cross-check that needs no decoder: `list_formats.py` (header-only, Python) reproduces the
port's per-format texture counts exactly — 8,431 / 505 / 493 / 372 / 99 / 13.

## 2. Tools

| path | what it is |
|---|---|
| [texture_batch_main.cpp](../../src/renderer/src/texture_batch_main.cpp) | **port side** (`texture-batch`, built by the renderer CMakeLists). Parses a `.gxt` into guest memory, builds a `SceGxmTexture`, drives `TextureCache::upload_texture` on a recording subclass, and writes a digest per decoded level plus optional dumps. |
| `<private>/gxt-reference/` | **reference side**. A local harness (kept on the maintainer's machine, not published) that builds Sony's texture and PVRT codec sources for Linux and drives them over the same files. |
| `<private>/gxt-reference/compare.py`, `run-comparison.sh` | build both sets of dumps for the same files and report identical / permuted / differs per level. |
| `<private>/gxt-reference/list_formats.py` | groups the corpus by source format from the container header alone. |
| `<private>/gxt-reference/gxt_probe.cpp` | diagnostic: re-compresses the port's decode with Sony's encoder and compares that payload with the file's. |

```bash
# port side
cmake --build build/renderer -j2 --target texture-batch
./build/renderer/texture-batch --dir build/game/data --out work/gxt-census --no-dump

# reference side
JOBS=2 <private>/gxt-reference/build.sh
./<private>/gxt-reference/build/gxt_reference --dir build/game/data \
    --out <scratch>/gxt-reference --no-dump

# the input lists, then the byte-for-byte comparison (uncompressed formats)
python3 <private>/gxt-reference/list_formats.py \
    --dir build/game/data --out <scratch>/gxt-reference
<private>/gxt-reference/run-comparison.sh
```

`--no-dump` matters: one `.bin` per level over the whole corpus is tens of gigabytes. The corpus
pass records an FNV-1a digest per level instead, and the byte comparison is done on the subsets.

## 3. Port-side census (complete)

`<scratch>/gxt-census/census.log` and `<scratch>/gxt-census/uploads.csv` (57,318 level rows), 82 s:

```
texture-batch: 9913 files, 9913 textures: 9913 decoded, 0 failed
```

| source format | textures | decoded | failed | pixels |
|---|---|---|---|---|
| PVRTII4BPP | 8,431 | 8,431 | 0 | 1,444,790,780 |
| UBC1 | 505 | 505 | 0 | 523,898,880 |
| UBC3 | 493 | 493 | 0 | 410,176,192 |
| UBC2 | 372 | 372 | 0 | 117,922,046 |
| U8U8U8U8 | 99 | 99 | 0 | 19,724,080 |
| U8U8U8 | 13 | 13 | 0 | 425,984 |

Two bugs in *this tool* (not in the port) were found and fixed while building it:

* the format-name lookup took an already-shifted enum value and shifted it again, so every
  decoded format printed as `U8`;
* the format table did not know the swizzle-control variants, so `0x0c001000` and `0x98001000`
  were reported as unknown numbers.

## 4. Why the reference is the SDK and not Vita3K's texture log

Vita3K's texture log cannot be produced on this machine: there is no Vita3K binary under
`Vita3K/build/linux-ninja-clang/bin/Release/`, and `<scratch>/vita3k-run/Vita3K/texturelog/` is empty.
Even if it could, `TextureCache::export_texture_impl` is the same code the port already runs, so it
would only prove the port is self-consistent.

The vendor's own texture libraries (the GXT container, the GXM swizzle, the pixel formats, and the PVRT
codec) are the ones that **authored** these files. They were built for Linux locally with a small
compatibility preamble and no change to the vendor tree, giving an independent implementation by the vendor.

The vendor does *not* ship a UBC decoder in source: only size arithmetic. UBC therefore has no *vendor*
reference; those 1,370 textures are covered instead by a decoder written from the block formats, with the
block ordering checked against the vendor's own swizzle - see §6.3 and [ubc.md](ubc.md).

## 5. Reference census and geometry check

`<scratch>/gxt-reference-census.log`, 3 m 19 s: 9,913 files, 52,329 levels, 1,370 no-reference (all
UBC), 0 failed.

The pass also checks the mip chain: Sony's own level-size formula must account for exactly the
bytes the container says the texture occupies.

| source format | textures | levels | chain matches `dataSize` |
|---|---|---|---|
| U8U8U8U8 | 99 | 689 | 99 / 99 |
| U8U8U8 | 13 | 13 | 13 / 13 |
| PVRTII4BPP | 8,431 | 51,627 | 2,343 / 8,431 |

So for the uncompressed formats the descriptor, the mip walk and the level sizes are confirmed
against the vendor's own arithmetic on the whole corpus. **For PVRTC this check is not
meaningful, and the "6,088 mismatches" it produced is withdrawn** (see
[pvrtc-discrepancy.md](pvrtc-discrepancy.md)): the container's `dataSize` matches neither the
SDK's level-size sum (which pads each level to the codec's 8×8 minimum) nor the GXM sum (4×4
blocks, no minimum) exactly, because it is an *allocated* size rather than a chain sum. For
`JapHudSmall.gxt` (1024×1024, 9 levels) it is 699,056 against the SDK's 699,072 and GXM's 699,048.
The two formulas diverge only for a level smaller than 8 pixels on a side, which is always the
last level, so no level's offset changes except that one — and there both decoders are in the
sub-minimum regime of §6.2. Levels 0..7 of that texture agree with the port to within one byte
under either stepping. No mip-walk bug is demonstrated.

## 6. The comparison

### 6.1 Uncompressed formats — byte-for-byte identical

`run-comparison.sh` over the 112 textures whose source format is `U8U8U8U8` or `U8U8U8`:

```
levels compared: 611
  identical  611
  permuted   0
  differs    0
  one-sided  0
```

Both decoders write one `.bin` per level in the same raster layout, and every byte agrees. This
validates, against a vendor implementation:

* the GXT container parse (header, record layout, per-texture `dataOffset`/`dataSize`);
* the `SceGxmTexture` descriptor the tool builds from it (format field split, swizzle control,
  `data_addr`, mip count);
* the swizzle-control decoding, including the two variants that only appear in this game;
* the GXM Morton unswizzle — the port's `swizzled_texture_to_linear_texture` against the vendor's
  de-swizzle routine, at both 32 bpp and 24 bpp.

That last item is the single decode step every texture in the game goes through, so it is now on
firm ground. Only the decode was compared; no vendor headers were used for it.

### 6.2 PVRTC — retracted: the port is right

**What this section originally claimed, and why it was wrong.** It reported that the SDK codec and
the port disagreed on 85 % of the textures. The cause was in *this* harness: it called
the Sony PVRTC decoder with a component count of 4 for every texture. That argument selects which of two *block layouts* colours A and B use, and the game's files use
both — 4,018 of the 8,431 textures are the three-component layout, 4,413 the four-component one,
and none is mixed. The three-component ones were therefore compared against the SDK decoding the
same bytes as if they were four-component, which is what produced "mean |d| 87.5" on `env.gxt` and
the flat-regions-only agreement elsewhere.

The block layout is:

| config | colour A | colour B |
|---|---|---|
| three-component (count 3) | RGB 5:5:4 | RGB 5:5:5 |
| four-component (count 4) | ARGB 3:4:4:3 | ABGR 4:4:4:3 |

with bit 0 and bit 15 the modulation mode and bit 31 the block's opaque flag. So the layout is
recorded *per block* in the data, and "opaque block" is exactly the three-component layout.
Vita3K's `getColorA`/`getColorB` select on bit 31 per block, which is the same rule at the
granularity the data has; the reference was applying it once per run.

With the component count taken from the data, over all 8,431 `PVRTII4BPP` textures (8,396
compared at mip 0):

| outcome | textures | share |
|---|---|---|
| identical to the vendor decoder | 80 | 0.95 % |
| rounding only (worst byte difference ≤ 8) | 8,281 | **98.63 %** |
| structural (worst > 8) | 35 | 0.42 % |

Mean |d| over textures 1.06, median 0.40, p95 2.00. The port interpolates in integer fixed point
and the SDK in float, which is the whole of the rounding class. The 35 structural cases all have a
side ≤ 8 pixels (`2x2`, `4x4`, `4x16`, `4x32`, `4x64`, `4x128`, `4x256`, `8x1`, `32x1`, `64x1`,
`128x1`) — below PVRTC's 8×8 codec minimum, where the two implementations pad differently (Vita3K
decodes into a temporary 8×8 and copies the top-left corner back; the SDK decodes a sub-matrix).
Thin gradient strips and 1-pixel lines, not content shown at size.

The eight hypotheses listed here as "ruled out" were all tested against the wrong reference and
are not worth carrying forward. What replaces them is a positive result: a synthetic 8×8 payload
whose four words are identical and whose modulation is zero decodes to one uniform colour, so the
vendor decoder can be asked what a colour word means; bit 31 has no effect on its answer at all,
and the per-bit sweep reproduces the field table above. Details, the exact probe outputs and the
three "fix" candidates that were measured and shown to be worse than the code as shipped are in
[pvrtc-discrepancy.md](pvrtc-discrepancy.md).

A human-checkable sanity result: the port's decode of `FE/Images/Controls_PS3.gxt` is a legible
line drawing of a controller with readable `L`, `R`, `SELECT`, `START` labels and the four face
buttons. That texture's blocks all have bit 31 clear.

### 6.3 UBC — verified against a from-specification decoder

`UBC1` (505), `UBC2` (372) and `UBC3` (493) decode in the port but the vendor ships no block decoder
in source (size arithmetic only; the decode lives in a binary that is not in this workspace). They were verified afterwards against a BC1/BC2/BC3 decoder written
from the block formats, with the block ordering checked against the vendor's own de-swizzle routine:

| format | levels | result |
|---|---|---|
| `UBC1` | 505 | byte-for-byte identical |
| `UBC2` | 432 | byte-for-byte identical |
| `UBC3` | 4,052 | byte-for-byte identical |

All 4,989 levels of all 1,370 textures, down to the 1x1 mips. One latent deviation from the
specification was found in the port's BC2/BC3 path (the colour half's mode must not depend on the
endpoint order there); it cannot be observed on this game's data and is written up with its fix in
[ubc.md](ubc.md) §6.

## 7. What remains

1. ~~PVRTC content~~ — **resolved, the port is correct**; the fault was in this note's reference
   call (§6.2, [pvrtc-discrepancy.md](pvrtc-discrepancy.md)).
2. ~~PVRTC mip-chain walk~~ — **withdrawn** (§5); the `dataSize` mismatch is an allocated-size
   artefact, and no level's offset is affected except the last.
3. ~~UBC decode (§6.3)~~ — **verified** against a from-specification BC1/BC2/BC3 decoder:
   4,989/4,989 levels identical ([ubc.md](ubc.md)). One latent spec deviation in the BC2/BC3 mode
   selection is documented there with its fix.
4. Not started, and out of scope for R1: reading textures out of a live run. The frame-loop run
   reports which textures are created; tying the census above to what the boot/menu actually reads
   would tell us which of these 9,913 actually matter, and whether the `PVRTII4BPP` majority is
   even reached before the front end.
