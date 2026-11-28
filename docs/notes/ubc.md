# UBC (block-compressed) verification — results

Worker-2, the R1 remainder: the 1,370 `UBC1`/`UBC2`/`UBC3` textures that
[r1-textures.md](r1-textures.md) §6.3 recorded as unverified, because the vendor ships no block
decoder in source (size arithmetic only).

**Verdict: the port's UBC path is correct.** All 1,370 textures decode to the same bytes as a
from-specification BC1/BC2/BC3 decoder, once the two implementation conventions in the arithmetic
are matched, and the block *ordering* is a plain Morton walk (§3). One latent
deviation from the specification exists in the code path and is documented in §6; it is
unobservable on this game's data.

| format | textures | levels | result |
|---|---|---|---|
| `UBC1` | 505 | 505 | **identical**, byte for byte |
| `UBC2` | 372 | 432 | **identical**, byte for byte |
| `UBC3` | 493 | 4,052 | **identical**, byte for byte |

## 1. What the port does

`renderer/src/texture/cache.cpp` sends a `SWIZZLED` block-compressed texture through
`resolve_z_order_compressed_texture` (8-byte blocks for UBC1, 16 for UBC2/UBC3) and then
`decompress_compressed_texture` → `decompress_bc_image` with format_id 1/2/3
(`renderer/src/texture/format.cpp`). The ordering is fed `pixels_per_stride = align(width, 4)` and
`memory_height = align(height, 4)`, so the block grid is `ceil(w/4) x ceil(h/4)`, and each block's
16 pixels are written row-major.

## 2. The reference

Two pieces, both independent of `format.cpp`:

| file | what it is |
|---|---|
| `ubc_batch.py` (maintainer-only harness, not published) | from-spec BC1/BC2/BC3 decoder: endpoint unpacking, the three-colour and four-colour palettes, BC2's explicit 4-bit alpha, BC3's 3-bit alpha with both interpolation modes, and the mip walk |
| `ubc_compare.py` (maintainer-only harness, not published) | runs both decoders over every UBC file and compares the RGBA8 level by level |

There is no vendor block decoder, so this is a second implementation rather than a vendor oracle.
That is a weaker check than the PVRTC one, and the two things it cannot catch are a shared
misreading of the *block format* (both sides would have to be wrong the same way) and the widening
and interpolation conventions of §4, which are visible as a one-count difference and are named
explicitly rather than tuned away silently.

## 3. Block ordering - a Morton walk

The blocks of a swizzled block-compressed level are stored in Morton order: for a 4x4 block grid, stored
blocks 0,1,2,3 go to raster (0,0), (0,1), (1,0), (1,1), i.e. **y from the even index bits, x from the odd ones**.

The port's `decode_morton2_y(code) = compact_one_by_one(code)` / `decode_morton2_x(code) =
compact_one_by_one(code >> 1)` are exactly that. The walk of `resolve_z_order_compressed_image` was
transcribed into a probe and compared with an independent linearisation of a payload whose block *i*
contains the number *i*:

| block grid | port == independent walk |
|---|---|
| 4x4, 8x8, 16x4, 4x16, 2x1, 1x2, 4x1, 1x8, 5x2 | yes |
| 3x3 | no — both walks are degenerate there and overwrite cells; no grid of that shape occurs |

So the ordering is validated independently, which is what makes the byte
comparison in §5 a test of the *block decode*.

## 4. Two arithmetic conventions, both legitimate

The first comparison of a 1024x1024 UBC1 texture (4 MB of RGBA) swung between 0.23 and 0.06 mean
absolute difference depending on two choices in the reference, neither of which is a defect:

* **Widening.** The formats define a 5-, 6-, 4- or 3-bit component widened to eight bits by
  *replicating* the high bits, so all-ones becomes 255 (`(v<<3)|(v>>2)`); scaling with `v*255/31`
  is a different convention that some tools use. The port replicates.
* **Interpolation.** The interior colours are `(2*c0 + c1)/3` and the interior alphas
  `(6*a0 + a1)/7`; the documented forms round to nearest before dividing (`+1` and `+3`), and a
  plain reading of the same formulas truncates. The port rounds.

With the reference using replication and truncation the two agree to within one count on 6 % of
bytes and never by more; with the reference using the port's own rounded forms the agreement is
exact. Both conventions exist in the wild and the difference is one LSB on interpolated codes, so
this is recorded rather than called a defect. `ubc_batch.py --interpolants truncate|round` selects
between them.

## 5. The comparison

```
1370 files, 4989 levels compared
  UBC1: identical 505
  UBC2: identical 432
  UBC3: identical 4052
```

Every level of every UBC texture in the game is byte-for-byte equal to the from-specification
decoder — with the reference set to the port's own rounding convention from §4, so this is a
statement about the block decode and the ordering rather than about which of the two interpolation
roundings is right. With the reference left truncating instead, the same corpus differs by at most
one count on 6 % of bytes and never by more. `<scratch>/gxt-ubc/comparison.csv` carries the per-level
rows; `equal_bytes` equals `bytes` on every one of them, and `worst` and `sum_delta` are zero
throughout.

The 4,989 levels are every level the port uploads for these 1,370 textures (505 + 432 + 4,052),
including all the sub-block mips down to 1x1.

Three things had to be fixed to get there, and all three were in the *harness*, each of which
looked like a port defect before it was chased down:

1. **my Morton walk was transposed** (x from the even bits instead of y), which misplaced 62 % of
   blocks and made the first texture compare at 48 % of bytes equal;
2. **stale dumps** — both tools name their output after the file stem and the game has many
   `001.gxt`, so a later file was compared against an earlier one's dump until every dump directory
   was cleared per iteration;
3. **the stride of a sub-block level** — the port hands `upload_texture_impl` a buffer whose rows
   are `pixels_per_stride` wide, which for a level smaller than a block (a 2x2 or 1x1 mip of a
   block-compressed texture) is the 4-pixel alignment and not the level's own width. The recorder
   took the first `width*height` pixels, which reads the wrong pixels for exactly those levels and
   produced 6 "differences" in the `skyBoxCameraGroup_*` cube faces. Fixed by honouring
   `pixels_per_stride`; those levels are identical afterwards.

## 6. One latent deviation from the specification

**BC2 and BC3 must read the colour half in the four-colour form regardless of the order of the two
endpoint colours**, because their alpha is stored explicitly and the three-colour form's fourth
code means transparent black. The port calls `decompress_block_bc1` for that half
(`format.cpp`, `decompress_block_bc2` and `decompress_block_bc3`), and `decompress_block_bc1`
chooses the mode from `n0 > n1`. So in a BC2/BC3 block with `n0 <= n1`:

* code 2 becomes `(c0 + c1)/2` instead of `(2*c0 + c1)/3`, and
* code 3 becomes black (`0x00000000`, and BC2/BC3 then put the explicit alpha back on top) instead
  of `(c0 + 2*c1)/3`.

UBC1 is unaffected: there the endpoint order genuinely does select the mode.

A 128-byte repro, three synthetic 8x8 textures each holding one block with the endpoints given in
the order that makes `n0 <= n1` and every pixel code 3 (`/tmp/ubc2-reversed.gxt`, built by the
snippet in §7):

| texture | port | from-spec reference |
|---|---|---|
| `UBC1`, c0 = blue, c1 = red | `(0,0,0,0)` | `(0,0,0,0)` — agrees; for BC1 the order *does* select the mode |
| `UBC2`, same endpoints | `(0,0,0,255)` | `(170,0,85,255)` |
| `UBC3`, same endpoints | `(0,0,0,255)` | `(170,0,85,255)` |

**It is latent, not active.** In the game's data such blocks exist but never use the codes that
differ:

| format | blocks | with `n0 <= n1` | pixels in those blocks with code 2 or 3 |
|---|---|---|---|
| UBC2 | 7,370,138 | 154,053 (2.09 %) | **0** |
| UBC3 | 25,636,024 | 597,708 (2.33 %) | **0** |

The encoder that produced these files only used codes 0 and 1 in those blocks (the two endpoints,
which both readings agree on), so no pixel in the game is decoded wrongly and the corpus comparison
in §5 is exact. A future texture — or an asset tool that emits the four-colour form with
`n0 <= n1` — would decode wrong.

**Fixed.** The change is in the vendored tree now, with its upstream patch and verification in
[bc23-backport.md](bc23-backport.md). The shape is one step different from what this section first
suggested, and the difference is worth knowing: a `bool always_four_colour = false` **defaulted on
`decompress_block_bc1` does not compile**, because the same function is passed as a *function
pointer* into the shared `decompress_bcn` lambda where default arguments do not apply (and that
lambda is shared with BC4/BC5, whose decoders take two arguments). The working shape splits the body
out as `decompress_colour_block_bc1(block, image, always_four_colour)`, keeps a two-argument
`decompress_block_bc1` wrapper passing `false`, and has BC2/BC3 call the three-argument form with
`true` — 17 insertions and 4 deletions in `renderer/src/texture/format.cpp`. Nothing else in the path
needs to change: BC2/BC3 overwrite every alpha afterwards, so the changed alpha of code 3 does not
leak. The verifications that follow in this note were all taken before the fix; the corpus was
re-checked after it and is unchanged (§5 stands).

## 7. Reproducing

```bash
JOBS=2 <private>/gxt-reference/build.sh
cmake --build build/renderer -j2 --target texture-batch

# the whole corpus, per level
python3 <private>/gxt-reference/ubc_compare.py --interpolants round \
        --csv <scratch>/gxt-ubc/comparison.csv

# one texture, both sides, dumped
./build/renderer/texture-batch --one FILE --out /tmp/port --quiet
python3 <private>/gxt-reference/ubc_batch.py --one FILE --out /tmp/ref --dump

# the §6 repro
python3 - <<'EOF'
import struct
c0, c1 = 0x001F, 0xF800                      # blue then red: n0 <= n1
block = b'\xff' * 8 + struct.pack('<HHI', c0, c1, 0xFFFFFFFF)   # BC2: alpha, then colour
payload = block * 4
open('/tmp/ubc2-reversed.gxt','wb').write(
    struct.pack('<8I', 0x00545847, 0x10000003, 1, 0x40, len(payload), 0, 0, 0) +
    struct.pack('<6I2HB3x', 0x40, len(payload), 0xFFFFFFFF, 0, 0, 0x86000000, 8, 8, 1) + payload)
EOF
```

## 8. What this leaves

Nothing unverified in R1's texture decode: 9,913 of 9,913 textures, in all six formats the game
uses, now compare against an independent decoder — byte for byte for the 611 uncompressed levels
and the 4,989 UBC levels, and within ±1 for PVRTC with that one convention in
[pvrtc-discrepancy.md](pvrtc-discrepancy.md) accounted for.

Open, and out of R1's scope:

* the latent BC2/BC3 mode selection of §6, now fixed and prepared for upstream
  ([bc23-backport.md](bc23-backport.md));
* R3's pixels, which is the only check that would catch a convention *shared* by both
  implementations (for instance if the game's data were authored expecting a different widening);
  the byte comparisons above cannot see that by construction.
