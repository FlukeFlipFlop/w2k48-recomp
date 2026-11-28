// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

/* The S/D/Q register file's overlap. It is one architectural file: qN is s(4N)..s(4N+3)
 * and d(2N)/d(2N+1). A class-local layout let `vmov.f32 q2,#1` clobber s0/s1, which made
 * FUN_812e8528's ortho matrix read as ffffffff and kept the live window black. The opcode
 * fuzzer compares one class at a time, so this mixed-class property is checked here.
 * Run it with `make test`. */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "guest.h"

static u128 wide(u32 w3, u32 w2, u32 w1, u32 w0) {
    return ((u128)w3 << 96) | ((u128)w2 << 64) | ((u128)w1 << 32) | (u128)w0;
}

int main(void) {
    GuestCtx ctx;
    memset(&ctx, 0, sizeof ctx);

    const u128 q0 = wide(0x11223344, 0x55667788, 0x99aabbcc, 0xddeeff00);

    /* A q write sets all four s views and both d views. */
    ir_set_vector(&ctx, 64, q0);
    assert((u32)ir_get_vector(&ctx, 0) == 0xddeeff00u);
    assert((u32)ir_get_vector(&ctx, 1) == 0x99aabbccu);
    assert((u32)ir_get_vector(&ctx, 2) == 0x55667788u);
    assert((u32)ir_get_vector(&ctx, 3) == 0x11223344u);
    assert((u64)ir_get_vector(&ctx, 32) == 0x99aabbccddeeff00ull);
    assert((u64)ir_get_vector(&ctx, 33) == 0x1122334455667788ull);

    /* An s write changes that lane only. */
    ir_set_vector(&ctx, 1, 0xdeadbeefu);
    assert((u32)ir_get_vector(&ctx, 0) == 0xddeeff00u);
    assert((u32)ir_get_vector(&ctx, 1) == 0xdeadbeefu);
    assert((u32)ir_get_vector(&ctx, 2) == 0x55667788u);
    assert((u32)ir_get_vector(&ctx, 3) == 0x11223344u);
    assert((u64)ir_get_vector(&ctx, 32) == 0xdeadbeefddeeff00ull);

    /* A d write changes both s views in that half and preserves the other half. */
    ir_set_vector(&ctx, 33, 0x0123456789abcdefull);
    assert((u64)ir_get_vector(&ctx, 32) == 0xdeadbeefddeeff00ull);
    assert((u64)ir_get_vector(&ctx, 33) == 0x0123456789abcdefull);
    assert((u32)ir_get_vector(&ctx, 2) == 0x89abcdefu);
    assert((u32)ir_get_vector(&ctx, 3) == 0x01234567u);

    /* The regression: q2 and q1 are s8-s11 and s4-s7. Writing them must not touch
     * s0-s3, which is what FUN_812e8528 relies on after saving width/height in s0/s1. */
    ir_set_vector(&ctx, 0, 0x44700000u);   /* s0 = 960.0f */
    ir_set_vector(&ctx, 1, 0x44080000u);   /* s1 = 544.0f */
    ir_set_vector(&ctx, 2, 0x3f800000u);
    ir_set_vector(&ctx, 3, 0x40000000u);
    ir_set_vector(&ctx, 66, wide(0x3f800000, 0x3f800000, 0x3f800000, 0x3f800000));
    ir_set_vector(&ctx, 65, 0);
    assert((u32)ir_get_vector(&ctx, 0) == 0x44700000u);
    assert((u32)ir_get_vector(&ctx, 1) == 0x44080000u);
    assert((u32)ir_get_vector(&ctx, 2) == 0x3f800000u);
    assert((u32)ir_get_vector(&ctx, 3) == 0x40000000u);
    assert((u32)ir_get_vector(&ctx, 4) == 0);
    assert((u32)ir_get_vector(&ctx, 8) == 0x3f800000u);

    /* Boundaries of each class. q15 shares its slot with d30/d31, so read the d views
     * before the q write. */
    ir_set_vector(&ctx, 31, 0xa5a5a5a5u);  /* last s: slot 7, highest quarter */
    ir_set_vector(&ctx, 63, 0x5a5a5a5a5a5a5a5aull); /* last d: slot 15, high half */
    assert((u32)ir_get_vector(&ctx, 31) == 0xa5a5a5a5u);
    assert((u64)ir_get_vector(&ctx, 63) == 0x5a5a5a5a5a5a5a5aull);
    ir_set_vector(&ctx, 79, q0);           /* last q */
    assert(ir_get_vector(&ctx, 79) == q0);
    assert((u64)ir_get_vector(&ctx, 62) == 0x99aabbccddeeff00ull);
    assert((u64)ir_get_vector(&ctx, 63) == 0x1122334455667788ull);

    printf("vector register test ok\n");
    return 0;
}
