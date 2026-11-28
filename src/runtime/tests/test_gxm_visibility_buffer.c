// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

/* sceGxmSetVisibilityBuffer alignment is 16 bytes (SDK gxm/defs.h, Vita3K types.h:41), not 1024
 * (ANOM-078). A 16-aligned buffer is accepted and filled with 0xFF over 4 cores * stride bytes
 * (the reference's "set all visible"); an 8-aligned one answers SCE_GXM_ERROR_INVALID_ALIGNMENT.
 * `make test`. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>

#include "gxm.h"

int main(void) {
    uint8_t* const region = mmap(NULL, 0x100000000ull, PROT_READ | PROT_WRITE,
                                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    assert(region != MAP_FAILED);
    gxm_init(region);

    const uint32_t stride = 0x60;
    const uint32_t ok = 0x98000a60u; /* 16-aligned, not 1024-aligned (a real game value) */
    assert((ok & 15u) == 0 && (ok & 0x3ffu) != 0);
    memset(region + ok - 16, 0, 4 * stride + 32);
    assert(gxm_set_visibility_buffer(0xa4001000u, ok, stride) == 0);
    for (uint32_t i = 0; i < 4 * stride; i++) {
        assert(region[ok + i] == 0xFF);
    }
    assert(region[ok - 1] == 0 && region[ok + 4 * stride] == 0); /* nothing outside is touched */

    const uint32_t bad = 0x98001008u; /* 8-aligned only */
    memset(region + bad, 0, 4 * stride);
    assert(gxm_set_visibility_buffer(0xa4001000u, bad, stride) == GXM_ERROR_INVALID_ALIGNMENT);
    assert(GXM_ERROR_INVALID_ALIGNMENT == 0x805B0005u);
    assert(region[bad] == 0);

    assert(gxm_set_visibility_buffer(0xa4001000u, ok, 0) == GXM_ERROR_INVALID_VALUE);
    printf("gxm visibility buffer test ok: 16-byte alignment, 0xFF fill\n");
    return 0;
}
