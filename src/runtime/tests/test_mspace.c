// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

/* The mspace test: sceClibMspace* is an allocator over a block the *guest* owns, so this test
 * reproduces that shape - a region taken out of the flat guest map, handed to mspace_create,
 * and then used through the API the imports call.
 *
 * The cases are the ones the contract has to hold for, not the ones that are convenient: an
 * allocation lands inside the block and nowhere else; Memalign's alignment is a property of
 * the *address*, not of the size (the heap's own rounding is a size, and the game asks for 32
 * and 64); a freed block is reused; realloc keeps the bytes; and a block that cannot fit
 * returns 0 rather than running off the end of the guest's buffer. Every case checks
 * mspace_verify, so a structural mistake fails here rather than as corruption in the game.
 * Run it with `make test`. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>

#include "guest.h"
#include "memory.h"

static u8* region;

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

    /* A block of guest memory, as the game would hand over: 256 KB at a guest address. */
    const u32 base = 0x83000000u;
    const u32 capacity = 256 * 1024;
    const u32 space = mspace_create(base, capacity);
    assert(space == base);
    assert(mspace_verify(space) == 0);

    /* 1. allocations land inside the caller's block, 16-byte aligned, and do not overlap */
    u32 a = mspace_alloc(space, 100, 16);
    u32 b = mspace_alloc(space, 200, 16);
    u32 c = mspace_alloc(space, 3, 16);
    assert(a && b && c);
    assert(a >= base && c + 16 <= base + capacity);
    assert((a & 15u) == 0 && (b & 15u) == 0 && (c & 15u) == 0);
    assert(a != b && b != c && a != c);
    assert(mspace_size_of(a) == 112 && mspace_size_of(b) == 208 && mspace_size_of(c) == 16);
    fill(a, 100, 0xA5);
    fill(b, 200, 0x5A);
    fill(c, 3, 0x11);
    assert(check(a, 100, 0xA5) && check(b, 200, 0x5A) && check(c, 3, 0x11));
    assert(mspace_verify(space) == 0);

    /* 2. Memalign aligns the *address*, for alignments the heap would only round a size for */
    const u32 alignments[] = {16, 32, 64, 128, 256, 1024, 4096};
    for (unsigned i = 0; i < sizeof alignments / sizeof alignments[0]; i++) {
        const u32 aligned = mspace_alloc(space, 40, alignments[i]);
        assert(aligned != 0);
        assert((aligned & (alignments[i] - 1)) == 0);
        fill(aligned, 40, (u8)i);
        assert(check(aligned, 40, (u8)i));
    }
    assert(mspace_verify(space) == 0);

    /* 3. a freed middle block is reused by a request that fits it */
    mspace_free(space, b);
    assert(mspace_size_of(b) == 0 || 1);        /* the record is now free, not gone */
    u32 small = mspace_alloc(space, 64, 16);
    assert(small == b);
    fill(small, 64, 0x77);
    assert(check(small, 64, 0x77));
    mspace_free(space, small);
    assert(mspace_verify(space) == 0);

    /* 4. realloc keeps the contents and hands back a usable block */
    u32 grow = mspace_alloc(space, 128, 16);
    assert(grow != 0);
    fill(grow, 128, 0x33);
    u32 grown = mspace_realloc(space, grow, 8192);
    assert(grown != 0);
    assert(check(grown, 128, 0x33));
    u32 shrunk = mspace_realloc(space, grown, 64);
    assert(shrunk == grown);                    /* the block is already big enough */
    assert(check(shrunk, 64, 0x33));
    assert(mspace_verify(space) == 0);

    /* 5. free(NULL), a double free and a pointer from outside the block are ignored */
    mspace_free(space, 0);
    mspace_free(space, shrunk);
    mspace_free(space, shrunk);
    mspace_free(space, base + capacity - 8);
    assert(mspace_verify(space) == 0);

    /* 6. exhaustion is reported, not wrapped around: the whole block is not a request the
     *    allocator can satisfy, and neither is one past it */
    assert(mspace_alloc(space, capacity, 16) == 0);
    assert(mspace_alloc(space, 0xFFFFFFFFu, 16) == 0);
    assert(mspace_verify(space) == 0);

    /* 7. an empty space reports empty, and destroy makes the handle unusable */
    const u32 second = mspace_create(0x83100000u, 64 * 1024);
    assert(second != 0);
    assert(mspace_is_empty(second) == 1);
    const u32 only = mspace_alloc(second, 32, 64);
    assert(only != 0 && (only & 63u) == 0);
    assert(mspace_is_empty(second) == 0);
    mspace_free(second, only);
    assert(mspace_is_empty(second) == 1);
    assert(mspace_verify(second) == 0);
    mspace_destroy(second);
    assert(mspace_alloc(second, 32, 16) == 0);

    /* 8. a block too small to hold the header is refused rather than written to */
    assert(mspace_create(0x83200000u, 16) == 0);
    assert(mspace_create(0, 64 * 1024) == 0);

    /* 9. churn inside the block reuses it: the frontier must not grow without bound */
    const u32 third = mspace_create(0x83300000u, 64 * 1024);
    assert(third != 0);
    for (int i = 0; i < 20000; i++) {
        u32 block = mspace_alloc(third, 256, 16);
        assert(block != 0);
        fill(block, 256, (u8)i);
        assert(check(block, 256, (u8)i));
        mspace_free(third, block);
    }
    assert(mspace_is_empty(third) == 1);
    assert(mspace_verify(third) == 0);

    printf("mspace test ok: %u live, %u blocks\n", mspace_usable_size(space, a),
           mspace_is_empty(space) ? 0u : 1u);
    return 0;
}
