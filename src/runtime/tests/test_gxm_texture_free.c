// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

/* The texture table's entries die with the guest memory that holds the descriptor (ANOM-069).
 *
 * Contract: `sceGxmTextureInit*` fills a 16-byte descriptor in the caller's memory and nothing else
 * (Vita3K SceGxm.cpp init_texture_base); there is no destroy call, so the descriptor lives exactly as long as the
 * game's allocation. Our host mirror therefore must not outlive a freed C-heap block: init at the same address
 * reuses the entry, freeing the block drops the entries inside it (and only those), and churn is bounded.
 *
 * Run it with `make test`. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>

#include "guest.h"
#include "gxm.h"
#include "hle.h"
#include "memory.h"

int main(void) {
    u8* region = mmap(NULL, 0x100000000ull, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    assert(region != MAP_FAILED);
    memory_init(region);
    gxm_init(region);
    const u32 base = gxm_texture_entry_count();

    u32 block = heap_alloc(256, 16);
    u32 other = heap_alloc(256, 16);
    assert(block != 0 && other != 0);
    for (int i = 0; i < 4; i++) {
        assert(gxm_texture_init_linear(block + i * 16, 0x1000, 0x12000000u, 8, 8, 1) == 0);
    }
    assert(gxm_texture_init_linear(other, 0x1000, 0x12000000u, 8, 8, 1) == 0);
    assert(gxm_texture_entry_count() == base + 5);
    /* A re-init at the same address reuses its entry. */
    assert(gxm_texture_init_linear(block, 0x2000, 0x12000000u, 16, 16, 1) == 0);
    assert(gxm_texture_entry_count() == base + 5);
    assert(gxm_texture_get_data(block) == 0x2000);

    heap_free(block);
    assert(gxm_texture_entry_count() == base + 1);       /* the 4 inside are gone, the neighbour's stays */
    assert(gxm_texture_get_data(other) == 0x1000);

    /* Churn: allocate, init 8 descriptors, free - the table does not grow. */
    for (int round = 0; round < 1000; round++) {
        u32 b = heap_alloc(512, 16);
        for (int i = 0; i < 8; i++) {
            assert(gxm_texture_init_linear(b + i * 16, 0x1000, 0x12000000u, 8, 8, 1) == 0);
        }
        heap_free(b);
    }
    assert(gxm_texture_entry_count() == base + 1);
    /* A dropped entry must not change what the getters answer: the guest descriptor decides. */
    {
        u32 d = heap_alloc(256, 16);
        assert(gxm_texture_init_cube(d, 0x4000, 0x12000000u, 8, 1) == 0);
        assert(gxm_texture_set_normalize_mode(d, 0) == 0);
        assert(gxm_texture_set_gamma_mode(d, 0x08000000u) == 0);
        const u32 type = gxm_texture_get_type(d), norm = gxm_texture_get_normalize_mode(d);
        const u32 gamma = gxm_texture_get_gamma_mode(d);
        assert(type != 0x60000000u && norm == 0);
        u8 saved[16];
        memcpy(saved, region + d, 16);
        const u32 before = gxm_texture_entry_count();
        heap_free(d);                                   /* drops the entry (and the memory is "reused") */
        assert(gxm_texture_entry_count() == before - 1);
        memcpy(region + d, saved, 16);                  /* the descriptor is live again, without an entry */
        assert(gxm_texture_get_type(d) == type);
        assert(gxm_texture_get_normalize_mode(d) == norm);
        assert(gxm_texture_get_gamma_mode(d) == gamma);
        assert(gxm_texture_get_data(d) == 0x4000);
    }

    /* The game's own pool: descriptors in an mspace block die with its sceClibMspaceFree. */
    u32 arena = heap_alloc(0x10000, 4096);
    u32 space = mspace_create(arena, 0x10000);
    assert(space != 0);
    u32 m1 = mspace_alloc(space, 64, 16);
    u32 m2 = mspace_alloc(space, 64, 16);
    assert(m1 != 0 && m2 != 0);
    assert(gxm_texture_init_linear(m1, 0x1000, 0x12000000u, 8, 8, 1) == 0);
    assert(gxm_texture_init_linear(m2, 0x1000, 0x12000000u, 8, 8, 1) == 0);
    assert(gxm_texture_entry_count() == base + 3);
    mspace_free(space, m1);
    assert(gxm_texture_entry_count() == base + 2);
    assert(gxm_texture_get_data(m2) == 0x1000);
    mspace_destroy(space);
    assert(gxm_texture_entry_count() == base + 1);
    printf("test_gxm_texture_free ok\n");
    return 0;
}
