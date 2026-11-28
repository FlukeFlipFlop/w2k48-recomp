# R1's PVRTC discrepancy — root cause

Worker-2, follow-up to [r1-textures.md](r1-textures.md) §6.2.

## Verdict

**The port's PVRTC decode is correct. The disagreement R1 reported was a defect in R1's own
reference harness, not in Vita3K's decoder — and therefore not in the port.** No change to
`src/renderer/` or to any vendored file is needed.

The reference called the Sony PVRTC decoder with a component count of 4 for every
texture. That decoder's component-count argument does not mean "copies of the alpha channel" — it selects
which of two *block layouts* colours A and B are stored in, and the game's files use both. For the
4,018 of 8,431 `PVRTII4BPP` textures that use the three-component layout, R1 compared the port's
(correct) decode against the SDK decoding the same bytes with the wrong layout, which is what
produced "mean |d| 87.5" on `env.gxt` and the flat-regions-only agreement elsewhere.

## The block format

The colour word of each 8-byte PVRTC block holds two 16-bit endpoints: A in bits 0..15 and B in
bits 16..31. Two configurations exist (the same two layouts are in Vita3K's `pvrt-dec.cpp`):

| config | colour A (bits 0..15) | colour B (bits 16..31) |
|---|---|---|
| three-component (opaque) | bit 0 mode flag, 4 bits blue, 5 green, 5 red, bit 15 mode flag: RGB 5:5:4 | 5 bits blue, 5 green, 5 red, bit 31 opaque flag: RGB 5:5:5 |
| four-component (alpha) | bit 0 mode flag, 3 bits blue, 4 green, 4 red, 3 alpha, bit 15 mode flag: ARGB 3:4:4:3 | 4 bits blue, 4 green, 4 red, 3 alpha, bit 31 opaque flag: ABGR 4:4:4:3 |

Bit 0 and bit 15 are the two bits of the modulation mode; bit 31 is the
block's "opaque" flag. A component count of 3 selects the first layout for the whole image, 4 selects the
second, and there is no third option — so the Sony codec cannot express an image whose
blocks differ, which is exactly the information bit 31 carries.

Vita3K's `getColorA`/`getColorB` (`Vita3K/vita3k/renderer/src/texture/pvrt-dec.cpp` lines 84-120)
contain those same two layouts, and select between them **per block** from bit 31:

```cpp
if ((u32ColorData & (uiII ? 0x80000000 : 0x8000)) != 0) {   // getColorA
if (u32ColorData & 0x80000000) {                            // getColorB
```

That is the same rule the data encodes, applied at the granularity the data actually has. So
Vita3K's reading is not the bug; calling the SDK codec with one fixed component count per run was.

## The corpus splits cleanly

Scanning every block's colour word in all 8,431 files:

| blocks with bit 31 | textures | meaning | SDK component count |
|---|---|---|---|
| set in every block | 4,018 | opaque blocks: RGB 5:5:4 / 5:5:5 | 3 |
| clear in every block | 4,413 | blocks with alpha: ARGB / ABGR | 4 |
| mixed | **0** | — | — |

No texture is mixed, so the per-block reading and a per-texture component count are
indistinguishable on this game's data — the two implementations agree wherever they are asked the
same question.

## Evidence

### 1. A synthetic payload probe

An 8×8 PVRTC-II payload whose four words are identical and whose modulation field is zero decodes
to one uniform colour, so the output shows what the colour word was *interpreted* to mean without
reading either decoder's code. Setting only bit 31:

| colour word | SDK decoder | port |
|---|---|---|
| `0x00007FFE` (bit 31 clear) | `255,255,255,238` | `255,255,255,238` |
| `0x80007FFE` (bit 31 set) | `255,255,255,238` | `255,255,255,255` |
| `0x000035CE` | `85,204,255,102` | `82,206,255,102` |
| `0x800035CE` | `85,204,255,102` | `107,115,115,255` |
| `0xE31835CE` (first colour word of `env.gxt`) | `85,204,255,102` | `107,115,115,255` |

Bit 31 changes the SDK decoder's answer **not at all**, and changes the port's completely — the
port is switching layout where the SDK, being told `comps=4`, cannot. A per-bit sweep over bits
0..15 also reproduces the field table above directly from the vendor decoder (bits 1..3 blue,
4..7 green, 8..11 red, 12..14 alpha).

### 2. The same texture, both readings

`build/game/data/FE/Rank/Textures/env.gxt` (256×256, 7 levels, every block with bit 31 set):

| SDK call | port vs SDK, mip 0 | |
|---|---|---|
| `comps=4` (what R1 did) | mean 87.50, 0.4 % of bytes equal | R1's "unrelated" result |
| `comps=3` (what the data says) | **mean 0.31, 91.8 % of bytes within 1, worst 4** | agrees at every mip (0.31–0.37) |

The port's decode is a clean greyscale seascape; the `comps=4` decode is saturated false colour.
The greyscale is the correct answer for a luminance environment map, and the port produces it.

### 3. The hypotheses that looked like fixes are wrong

`pvrt-experiment.sh` builds patched copies of the port's decoder (generated from the unmodified
vendored file by text substitution; the vendored file is never touched) for the three hypotheses
R1's framing suggested: **vA** colour A ignores bit 31, **vB** colour B ignores it, **vC** both.
Against the SDK called with `comps=4` — the wrong reference — **vC appeared to fix `env.gxt`**
(mean 87.5 → 1.42) and would have been reported as the bug in the port. Against the right
reference the same variants are all much worse:

| decoder | `env.gxt` mip 0 vs SDK(comps=3) |
|---|---|
| port as shipped | **mean 0.308, worst 4** |
| vA (A ignores bit 31) | mean 44.65, worst 255 |
| vB (B ignores bit 31) | mean 45.95, worst 204 |
| vC (both) | mean 87.91, worst 255 |

This is also the answer to "which side is wrong": the two are not different conventions. There is
one encoding, bit 31 selects it, and the port implements it.

### 4. Whole corpus

`pvrt_diff` over all 8,431 `PVRTII4BPP` textures (8,396 compared, mip 0; the rest skipped by the
tool's own sanity checks on payload size), component count chosen from the data:

| outcome | textures | |
|---|---|---|
| identical | 80 | 0.95 % |
| rounding only (worst byte difference ≤ 8) | **8,281** | **98.63 %** |
| structural (worst > 8) | 35 | 0.42 % |

Mean |d| over textures: 1.06, median 0.40, p95 2.00; the worst per-texture mean in the rounding
class is 3.25 of 255.

### 5. Sanity check that the decode and channel order are right

The port's decode of `FE/Images/Controls_PS3.gxt` is a legible line drawing of a controller with
readable `L`, `R`, `SELECT`, `START` labels and the four face buttons — i.e. an image a human can
confirm. That texture's blocks all have bit 31 clear, and it matches the SDK at `comps=4`.

### 6. An independent community decoder agrees

The community campaign editor for this game
([Nepalmn/wipeout2048-campaign-editor](https://github.com/Nepalmn/wipeout2048-campaign-editor),
`herramientas/gxt.py`) carries its own PVRTC-II decoder - Morton-ordered blocks, per-block
`opaque` bit choosing the 5:5:4 / 4:4:4:3 layout, bilinear endpoint upsampling, punch-through in
mip mode 1 - written from the game's data alone. Decoding
`art/published/environments/bridge/textures/tower_panel1.gxt` (256x256, `0x83000000`) with it and
with the port's `texture-batch --one ... --rgba8` gives the same image: same structure, same
orientation, same grey panel with dark markings. The residual (mean |d| 32.7 of 255) sits on edge
detail, not on hue.

That comparison first read as "the port is wrong", which was a channel-order error on our side,
not a decode difference: the `.rgba8` dump writes `A8B8G8R8` little-endian per texel, i.e. bytes
A,B,G,R (GUARDRAILS 57). Reordered, the two agree.

This is weaker evidence than the SDK differential above - an outside decoder carries no authority,
and it could share a mistake with the port by copying it - but it was free, and two decoders
written independently from the same data producing one image leaves "our decoder is the odd one
out" with nothing to stand on for the live world textures.

## What is left, and it is not a bug

* **Rounding (98.6 %).** The port interpolates in integer fixed point, the SDK in float. The
  differences are 0–8 of 255, median mean 0.40. Nothing to fix.
* **35 textures (0.42 %) differ structurally, and every one of them has a side ≤ 8 pixels**:
  `2x2`, `4x4`, `4x16`, `4x32`, `4x64`, `4x128`, `4x256`, `8x1`, `32x1`, `64x1`, `128x1`. These
  are below PVRTC's 8×8 codec minimum, and the two implementations pad the missing block
  differently — Vita3K decodes into a temporary 8×8 buffer and copies the top-left corner back,
  the SDK decodes a sub-matrix. These are thin gradient strips and 1-pixel lines, not content the
  game displays at size. Worth knowing, not worth changing.

## Corrections to `docs/notes/r1-textures.md`

* **§6.2 is retracted.** "The SDK codec and the port disagree" was a property of the reference
  call, not of the port. The eight hypotheses ruled out there were all ruled out against the
  wrong reference; the useful conclusion (bit 31 is not a layout convention but the block's
  opacity, which the port reads correctly) replaces it.
* **§5's "the port and the SDK disagree about the PVRTC mip walk for 6,088 textures" is not
  supported.** The container's `dataSize` matches neither Sony's sum (which pads levels to 8×8)
  nor the GXM sum (4×4 blocks with no minimum) exactly for those textures — it is an allocated
  size, e.g. `JapHudSmall.gxt` 1024×1024 9 levels: `dataSize` 699,056, Sony 699,072, GXM 699,048.
  The two formulas only differ for a level below 8 pixels on a side, which is always the last
  level, so no level's *offset* changes except that last one — where both decoders are in the
  sub-minimum regime of the previous paragraph anyway. Levels 0..7 of that texture agree to within
  1 byte with either stepping. No mip-walk bug is demonstrated.
* §6.1 (the 611 identical uncompressed levels) is unaffected: those textures have no codec in the
  path.

## What UBC still needs

`UBC1`/`UBC2`/`UBC3` (1,370 textures) remain unverified, and the reason is now precise: the vendor
reference available here covers only the UBC size arithmetic; the block decode lives in a
binary that is not in this workspace, so compiling the vendor's sources cannot reach it. There is no third UBC implementation in the tree either (`pvrt-dec.cpp` is the only one).

So the next worker needs a *reference*, and the cheapest honest one is a from-specification
BC1/BC2/BC3 decoder (UBC1/2/3 are the DXT1/2/3 block layouts), written independently of
`renderer/src/texture/format.cpp`'s `decompress_bc_image`. Two things make it cheap:

* the block layouts are small and public, and the comparison is byte-for-byte on the decoded
  pixels, exactly as `run-comparison.sh` already does for the uncompressed formats;
* the step *before* the block decode — the block order in guest memory — can be checked
  separately: the vendor's de-swizzle routine treats the bits-per-block of a compressed texture as its
  element size, so it can linearise the blocks (as the port's `resolve_z_order_compressed_texture` does) and
  the two orderings be compared byte-for-byte even without a vendor block decoder. That is the same trick
  that validated the Morton walk for the uncompressed formats in R1 §6.1, and it isolates the ordering
  from the block decode.

## Reproducing

The differential was run with a local harness (a Sony-decoder build kept on the maintainer's machine, not
published). Its modes were: decode one texture's mips with both decoders and report mean |d|; force the
component count (4: R1's call, mean 87.5 on `env.gxt`; 3: the data's layout, 0.31); probe which field
of a colour word means what by single-bit sweeps; run the corpus one texture at a time into a CSV; dump
every decoder's mip 0 for inspection; and size the mip chain by GXM level sizes instead of the codec's
padded ones.
