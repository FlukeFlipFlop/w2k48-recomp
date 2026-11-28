// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

/* The guest heap's test. It runs on the host, against the real memory.c, with the same flat
 * region the runtime maps.
 *
 * The cases are the patterns the game actually shows - a large pool allocated, freed and
 * allocated again; small blocks churned; a buffer that grows - plus the failure modes that
 * must not corrupt anything: a double free, a free of NULL, and requests that cannot fit.
 * `heap_verify` is checked throughout, so a structural mistake fails here rather than as an
 * unrelated corruption later. Run it with `make test`. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>

#include "guest.h"
#include "memory.h"

static u8* region;

/* The test knows the allocator's header layout on purpose: it is the thing being tested. */
typedef struct { u32 size; u32 free; u32 next; u32 magic; } Header;
__attribute__((unused)) static void dump(const char* label) {
    printf("heap %s:\n", label);
    for (u32 at = GUEST_HLE_HEAP_BASE; at != 0;) {
        Header* h = (Header*)(region + at);
        printf("  block 0x%08x size %7u %s next 0x%08x\n", at, h->size,
                h->free ? "free" : "USED", h->next);
        if (h->next == 0) break;
        at = h->next;
    }
}

static void fill(u32 address, u32 size, u8 value) { memset(region + address, value, size); }
static int check(u32 address, u32 size, u8 value) {
    for (u32 i = 0; i < size; i++) {
        if (region[address + i] != value) return 0;
    }
    return 1;
}

int main(void) {
    region = mmap(NULL, 0x100000000ull, PROT_READ | PROT_WRITE,
                  MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    assert(region != MAP_FAILED);
    memory_init(region);

    /* 1. a big pool, freed and re-allocated - what the run needed and the bump allocator
     *    could not do */
    u32 pool = heap_alloc(108003328, 16);
    assert(pool != 0);
    fill(pool, 108003328, 0xA5);
    assert(check(pool, 108003328, 0xA5));
    heap_free(pool);
    u32 pool2 = heap_alloc(108003328, 16);
    assert(pool2 == pool);
    fill(pool2, 108003328, 0x5A);
    assert(check(pool2, 108003328, 0x5A));
    heap_free(pool2);

    /* 2. a freed middle block is reused, and splitting works */
    u32 a = heap_alloc(1024, 16), b = heap_alloc(1024, 16), c = heap_alloc(1024, 16);
    assert(a && b && c && a < b && b < c);
    fill(b, 1024, 0x11);
    heap_free(b);
    u32 small = heap_alloc(512, 16);
    assert(small != 0);
    fill(small, 512, 0x22);
    assert(check(small, 512, 0x22));
    heap_free(small);
    heap_free(a);
    heap_free(c);
    /* after freeing in allocation order, one big allocation must fit where three lived */
    assert(heap_verify() == 0);
    u32 merged = heap_alloc(1024 * 3 - 32, 16);
    assert(merged == a);

    /* 3. churn: the same size allocated and freed many times must not grow the heap */
    u32 baseline = heap_used();
    for (int i = 0; i < 200000; i++) {
        u32 block = heap_alloc(256, 16);
        assert(block != 0);
        fill(block, 256, (u8)i);
        assert(check(block, 256, (u8)i));
        heap_free(block);
    }
    assert(heap_used() == baseline);
    assert(heap_verify() == 0);

    /* 4. realloc grows in place when the neighbour is free (the common case for a growing
     *    buffer), and moves when it is not */
    u32 grow = heap_alloc(1024, 16);
    assert(grow != 0);
    fill(grow, 1024, 0x33);
    u32 grown = heap_realloc(grow, 64 * 1024);
    assert(grown == grow && check(grown, 1024, 0x33));

    u32 taken = heap_alloc(1024, 16);
    u32 guard = heap_alloc(64, 16);
    assert(taken != 0 && guard != 0);
    fill(taken, 1024, 0x55);
    u32 moved = heap_realloc(taken, 1 << 20);
    assert(moved != 0 && moved != taken && check(moved, 1024, 0x55));
    assert(heap_verify() == 0);

    /* 4b. growing into a free neighbour at the boundary: the request needs all of the neighbour
     *     or leaves a remainder too small for a header. Both used to corrupt the heap. */
    static const u32 targets[] = {144, 128, 112, 96};   /* 64 + 16 + 64 minus 0, 16, 32, 48 */
    for (unsigned t = 0; t < sizeof targets / sizeof targets[0]; t++) {
        u32 x = heap_alloc(64, 16), y = heap_alloc(64, 16), g = heap_alloc(16, 16);
        assert(x && y && g);
        fill(x, 64, 0x77);
        fill(g, 16, 0x99);
        heap_free(y);
        u32 r = heap_realloc(x, targets[t]);
        assert(r != 0 && check(r, 64, 0x77));
        assert(check(g, 16, 0x99));
        assert(heap_verify() == 0);
        heap_free(r);
        heap_free(g);
        assert(heap_verify() == 0);
    }

    /* 5. free(NULL) and a double free are ignored, not acted on */
    heap_free(0);
    heap_free(moved);
    heap_free(moved);
    assert(heap_verify() == 0);

    /* 6. exhaustion is reported, not wrapped around */
    u32 huge = heap_alloc(0xFFFFFFFFu, 16);
    assert(huge == 0);
    u32 all = heap_alloc(GUEST_HLE_HEAP_SIZE, 16);
    assert(all == 0);

    printf("heap test ok: %u bytes in use, %u peak, %u blocks\n", heap_used(), heap_peak(),
           heap_block_count());
    return 0;
}
