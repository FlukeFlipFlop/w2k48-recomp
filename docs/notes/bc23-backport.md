# BC2/BC3 colour-form fix — backport

Worker-2, applying the latent defect that [ubc.md](ubc.md) §6 documented, and preparing it as an
upstream patch for Vita3K.

## The defect

BC2 and BC3 keep their alpha in the first eight bytes of every block, so their colour half must
always be read in the **four-colour** form: codes 2 and 3 mean `(2*c0 + c1)/3` and
`(c0 + 2*c1)/3`. Only BC1 chooses the form from the endpoint order, because there the fourth code
means transparent black.

`decompress_block_bc2` and `decompress_block_bc3` (`vita3k/renderer/src/texture/format.cpp`) call
`decompress_block_bc1` for that half, and that function picks the form from `n0 > n1`. So in any
BC2/BC3 block with `n0 <= n1` the decoder produced:

| code | should be | decoded as |
|---|---|---|
| 2 | `(2*c0 + c1)/3` | `(c0 + c1)/2` |
| 3 | `(c0 + 2*c1)/3` | transparent black (`0x00000000`; BC2/BC3 then put the explicit alpha back on top) |

## The fix

| file | change |
|---|---|
| `Vita3K/vita3k/renderer/src/texture/format.cpp` | 17 insertions, 4 deletions |
| `vita3k-bc23-fix.patch` (maintainer-only harness, not published) | the same change as a `git apply`-able patch, 61 lines |

* the existing body becomes `decompress_colour_block_bc1(block_storage, image, always_four_colour)`,
  with the mode test `if (n0 > n1 || always_four_colour)`;
* a new two-argument `decompress_block_bc1` wrapper passes `false`, so BC1's behaviour — and the
  function pointer the shared decoder holds — is untouched;
* `decompress_block_bc2` and `decompress_block_bc3` call the three-argument form with `true`.

Nothing else in the file changes: BC2/BC3 overwrite all sixteen alphas afterwards, so the changed
alpha of code 3 in the four-colour path cannot leak, and the patch is scoped to these three
functions (`decompress_colour_block_bc1` is called from exactly two places, both of them BC2/BC3).

### Why the flag is not simply a defaulted parameter

The fix as first written gave `decompress_block_bc1` a `bool always_four_colour = false`. That does
not compile:

```
format.cpp:715:65: error: too few arguments to function call, expected 3, have 2
                decompress_func(block_storage, temp_block_result);
```

The same function is handed as a *function pointer* to the shared `decompress_bcn` lambda
(`decompress_bcn(uint32_t(), decompress_block_bc1)`), and a default argument does not apply through
a function pointer. The lambda is shared with BC4 and BC5, whose decoders take two arguments, so the
flag cannot be threaded through it either. Splitting the body out and keeping a two-argument wrapper
is what resolves both constraints, and it is worth knowing before trying the smaller-looking edit.

## Verification

### The reproduction, before and after

`bc23-repro.py` (maintainer-only harness, not published) writes three synthetic 8x8
textures — one block each, endpoints blue then red so `n0 <= n1`, every pixel code 3 — runs the
port's `texture-batch` and the from-spec decoder over them, and checks both against the four-colour
answer `(c0 + 2*c1)/3` = (170, 0, 85). Measured by reverting `format.cpp` to `HEAD`, rebuilding,
running, then restoring:

```
BEFORE
texture  port               from-spec decoder  expected
ubc1     (0, 0, 0, 0)       (0, 0, 0, 0)       (0, 0, 0, 0)       ok
ubc2     (0, 0, 0, 255)     (170, 0, 85, 255)  (170, 0, 85, 255)  MISMATCH
ubc3     (0, 0, 0, 255)     (170, 0, 85, 255)  (170, 0, 85, 255)  MISMATCH

AFTER
ubc1     (0, 0, 0, 0)       (0, 0, 0, 0)       (0, 0, 0, 0)       ok
ubc2     (170, 0, 85, 255)  (170, 0, 85, 255)  (170, 0, 85, 255)  ok
ubc3     (170, 0, 85, 255)  (170, 0, 85, 255)  (170, 0, 85, 255)  ok
```

UBC1 is the control: for BC1 the endpoint order genuinely selects the form, so both readings agree,
and the fix must not move it — and does not.

### The game's data is unchanged

The defect is latent for this title, so the corpus must be unaffected by the fix. Re-running the
UBC comparison (`ubc_compare.py`, 1,370 files, all levels) after the change:

```
1370 files, 4989 levels compared
  UBC1: identical 505
  UBC2: identical 432
  UBC3: identical 4052
```

Every level still byte-identical to the from-spec decoder (`<scratch>/gxt-ubc/comparison-after-fix.csv`).
That is the expected result and it is worth stating why: 154,053 of 7,370,138 UBC2 blocks (2.09 %)
and 597,708 of 25,636,024 UBC3 blocks (2.33 %) have `n0 <= n1`, but **zero pixels** in those blocks
use code 2 or 3, so no pixel in this game was ever decoded wrongly and none can change now.

The renderer library and all its targets still build (`replay`, `shader-batch`, `texture-batch`).

## The patch for upstream

`<private>/gxt-reference/vita3k-bc23-fix.patch`, produced with
`git -C Vita3K diff -- vita3k/renderer/src/texture/format.cpp`, applies with `git apply` to the
vendored revision and reverses cleanly (checked). Commit message as prepared:

```
renderer: fix BC2/BC3 colour decode when the endpoint order is reversed

BC2 and BC3 store their alpha explicitly in the first half of each block, so their
colour half must always be read in the four-colour form: (2*c0 + c1)/3 and
(c0 + 2*c1)/3 for the two interior codes. decompress_block_bc2 and
decompress_block_bc3 call decompress_block_bc1 for that half, and
decompress_block_bc1 picks the form from `n0 > n1` - correct for BC1, whose fourth
code means transparent black, but wrong for BC2/BC3.

A BC2/BC3 block with `n0 <= n1` was therefore decoded with

    code 2: (c0 + c1)/2        instead of (2*c0 + c1)/3
    code 3: transparent black  instead of (c0 + 2*c1)/3

The condition is not rare in real assets - in one Vita title 2.1 % of BC2 blocks and
2.3 % of BC3 blocks have `n0 <= n1` - although that title's encoder happens not to use
codes 2 or 3 in those blocks, so nothing visible changes there.

Split the colour half out as
decompress_colour_block_bc1(block, image, always_four_colour) and have BC2/BC3 pass
true. decompress_block_bc1 stays as a two-argument wrapper passing false, so BC1's
behaviour and the function pointer held by decompress_bcn are unchanged. A bool
defaulted on decompress_block_bc1 does not work: the function is also called through
a function pointer, where default arguments do not apply, and decompress_bcn is
shared with BC4/BC5.

Checked with an 8x8 texture whose single block has the endpoints reversed and every
pixel on code 3: it decodes to (170, 0, 85) after the change and to (0, 0, 0) before,
while a BC1 block with the same bytes is unaffected by design.
```

## Reproducing

```bash
# apply / reverse
git -C Vita3K apply "$PWD/<private>/gxt-reference/vita3k-bc23-fix.patch"
git -C Vita3K apply -R "$PWD/<private>/gxt-reference/vita3k-bc23-fix.patch"

# the regression check (expects all three rows "ok")
cmake --build build/renderer -j2 --target texture-batch
python3 <private>/gxt-reference/bc23-repro.py

# the corpus, which the fix must not change
python3 <private>/gxt-reference/ubc_compare.py --interpolants round \
        --csv <scratch>/gxt-ubc/comparison-after-fix.csv
```

## Not in this patch

* `docs/notes/ubc.md` §6 still describes the fix in its first, non-compiling shape; the note here
  supersedes that paragraph's suggested shape (the defect and the reasoning are unchanged).
* BC4/BC5 and the BC2/BC3 *alpha* paths were not touched: the corpus comparison for UBC2/UBC3 is
  byte-identical both before and after, which exercises the colour and alpha halves together.
