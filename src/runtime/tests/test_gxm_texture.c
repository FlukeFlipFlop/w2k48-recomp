// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

/* `sceGxmTextureSetNormalizeMode` and the descriptor bit the renderer reads.
 *
 * The mode argument is a *word*, not a boolean: the SDK's own header defines the unnormalized mode
 * as `0` and the normalized one as `0x80000000`, and both Vita3K and the SDK store `mode >> 31`. A
 * port that read the argument as a flag would turn `SetNormalizeMode(texture, 0)` into "normalized"
 * - the opposite of what the game asked for - and would turn `1` into "normalized" too.
 *
 * What matters beyond the API is *where* the flag lives: the ported renderer builds its sampler from
 * the `SceGxmTexture` in guest memory, so a setter that only updated a host-side entry would be a
 * value nothing consumes (GUARDRAILS rule 3). The test therefore checks the guest descriptor's
 * control word 3 bit 31, not just the getter.
 *
 * Run it with `make test`. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>

#include "guest.h"
#include "gxm.h"
#include "hle.h"

#define TEXTURE_ADDRESS 0x1000u
#define TEXTURE_DATA 0x2000u

/* Control word 3 of the 16-byte descriptor is the fourth word; `normalize_mode` is its bit 31 (the
 * last field of `SceGxmTexture` in gxm/types.h). */
static unsigned normalize_bit(const u8* region, u32 texture) {
    u32 word = 0;
    memcpy(&word, region + texture + 12, sizeof word);
    return word >> 31;
}

int main(void) {
    u8* region = mmap(NULL, 0x100000000ull, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    assert(region != MAP_FAILED);
    gxm_init(region);

    /* A freshly initialised texture is normalized, which is what every earlier run depended on. */
    assert(gxm_texture_init_linear(TEXTURE_ADDRESS, TEXTURE_DATA, 0x12000000u, 8, 8, 1) == 0);
    assert(normalize_bit(region, TEXTURE_ADDRESS) == 1);
    assert(gxm_texture_get_normalize_mode(TEXTURE_ADDRESS) == 0x80000000u);

    /* The game's unnormalized request: mode 0 clears the bit, in the descriptor the renderer reads. */
    assert(gxm_texture_set_normalize_mode(TEXTURE_ADDRESS, 0) == 0);
    assert(normalize_bit(region, TEXTURE_ADDRESS) == 0);
    assert(gxm_texture_get_normalize_mode(TEXTURE_ADDRESS) == 0);

    /* ...and the normalized one sets it again. */
    assert(gxm_texture_set_normalize_mode(TEXTURE_ADDRESS, 0x80000000u) == 0);
    assert(normalize_bit(region, TEXTURE_ADDRESS) == 1);
    assert(gxm_texture_get_normalize_mode(TEXTURE_ADDRESS) == 0x80000000u);

    /* The trap: `1` is *not* "on". Bit 31 decides, exactly as the SDK and Vita3K read it. */
    assert(gxm_texture_set_normalize_mode(TEXTURE_ADDRESS, 1) == 0);
    assert(normalize_bit(region, TEXTURE_ADDRESS) == 0);
    assert(gxm_texture_get_normalize_mode(TEXTURE_ADDRESS) == 0);

    /* The imports the guest actually calls have to be registered; a missing one answers -1 and the
     * descriptor would keep the value `gxm_texture_init_linear` gave it. */
    assert(hle_lookup("SceGxm", "sceGxmTextureSetNormalizeMode") != NULL);
    assert(hle_lookup("SceGxm", "sceGxmTextureGetNormalizeMode") != NULL);

    /* The texture table grows dynamically past its initial capacity (512 entries). */
    for (u32 i = 0; i < 600; i++) {
        const u32 addr = 0x10000u + i * 0x20u;
        const u32 data = 0x80000000u + i * 0x100u;
        assert(gxm_texture_init_linear(addr, data, 0x12000000u, 16, 16, 1) == 0);
        assert(gxm_texture_get_data(addr) == data);
        assert(gxm_texture_get_width(addr) == 16);
    }

    printf("gxm texture test ok: normalize_mode is control word 3 bit 31, mode 0 is unnormalized, "
           "0x80000000 is normalized, 1 is not \"on\", dynamic growth past 512 entries verified, and both imports are registered\n");
    return 0;
}
