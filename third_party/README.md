# Vendored third-party code

Code that this project ships but does not own. Each entry names its origin, its licence and whether
it is modified - nothing here is edited, so a later version can be dropped in by replacing the
directory.

| Directory | What | Origin | Licence | Modified |
|---|---|---|---|---|
| `libatrac9/` | The ATRAC9 decoder the Vita's music is encoded with, used by `SceNgs`' `ScreamAtrac9` voice player | [LibAtrac9](https://github.com/Thealexbarney/LibAtrac9), `C/src` at commit `efca2e3af35562a09a9bb6deed90e45b4b824dc4` (copied from `nativ/third_party/libatrac9`, which carries the same pin) | MIT (`libatrac9/LICENSE`) | no |
| `Vita3K/` | The reference emulator: dynarmic's A32 frontend, the externals the renderer port links, the sources the port is built from | git submodule of [Vita3K](https://github.com/Vita3K/Vita3K), pinned; our patch series is `src/renderer/patches/series`, applied to the checkout by `tools/vita3k_prepare.sh` | GPL-2.0-or-later (its own tree) | patched in place at build time; the submodule's commit is unchanged |
| `hevag/hevag_coefs.h` | Sony's HE-VAG ADPCM prediction coefficients, 128 filters over four history samples | vgmstream's `psv_decoder.c` (reverse engineered from Sony's PC tools) | ISC (stated in the file's header) | no |

Both are compiled from their own sources by the `Makefile` (`ATRAC9_OBJ`), not copied into the
runtime, so their flags and headers stay separate from this project's.
