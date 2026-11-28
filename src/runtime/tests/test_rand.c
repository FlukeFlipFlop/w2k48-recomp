// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

/* Test for the `SceLibc` `srand`/`rand` generator the HLE answers with.
 *
 * The authority is `work/decrypted/elf/libc.elf`, not this runtime: `srand` at `0x81003274` stores
 * `(uint64_t)seed` into the 64-bit state at `0x8103d0a8` (whose `.data` value is 1), and `rand` at
 * `0x81002e9c` steps it with `state = state * 0x5851f42d4c957f2d + 1` and returns
 * `(uint32_t)(state >> 32) & 0x7fffffff`. The expected values below were produced by that formula
 * outside this runtime (a differential that computes its expectation the way the code under test
 * does agrees with itself - GUARDRAILS 14), so they pin the algorithm *and* the 31-bit mask.
 *
 * The three questions a wrong answer here would hide:
 *   - the initial state is Sony's 1, not something the host library chose;
 *   - `srand(seed)` is a plain zero-extended store, so `srand(0)` gives 0 then the seed-1 stream;
 *   - `W2048_RAND_SEED` (opt-in) re-anchors only the boot clock `srand` (lr in FUN_81003dd2) to the environment
 *     seed, which is what lets the title screen's clock-derived seed be ignored for a repeatable run; any other
 *     `srand(x)` keeps x (D63, 2026-11-24).
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#include "guest.h"
#include "hle.h"

/* First draws of the `libc.elf` LCG, computed from the decompiled instruction sequence. */
static const u32 expected_seed1[6] = {1481765933u, 1085377743u, 1270216262u,
                                      1191391529u, 812669700u,  553475508u};
static const u32 expected_seed0[6] = {0u,         1481765933u, 1085377743u,
                                      1270216262u, 1191391529u, 812669700u};
static const u32 expected_seed42[3] = {2104627054u, 2013331137u, 258660947u};
static const u32 expected_seed12345[3] = {134732914u, 37310602u, 141776306u};

static const HleEntry* g_srand;
static const HleEntry* g_rand;

static void call_srand(GuestCtx* c, u32 seed, u32 lr) {
    c->r[0] = seed;
    c->r[14] = lr;
    g_srand->impl(c);
}

/* One `rand()`, returning the guest's r0. The caller's link register is set so a trace (if one is
 * enabled in the environment) names a call site rather than 0. */
static u32 call_rand(GuestCtx* c) {
    c->r[14] = 0x812bd0cfu;
    g_rand->impl(c);
    assert(c->r[0] < 0x80000000u);        /* the console masks the result to 31 bits */
    return c->r[0];
}

static void expect_draws(GuestCtx* c, const u32* expected, int count, const char* what) {
    for (int i = 0; i < count; i++) {
        const u32 got = call_rand(c);
        if (got != expected[i]) {
            fprintf(stderr, "%s: draw %d is %u, expected %u\n", what, i, got, expected[i]);
            assert(0);
        }
    }
}

int main(void) {
    u8* region = mmap(NULL, 0x100000000ull, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    assert(region != MAP_FAILED);

    GuestCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.mem = region;

    g_srand = hle_lookup("SceLibc", "srand");
    g_rand = hle_lookup("SceLibc", "rand");
    assert(g_srand != NULL && g_rand != NULL);

    unsetenv("W2048_RAND_SEED");
    unsetenv("W2048_TRACE_RAND");

    /* 1. Before any `srand`, the state is the `.data` initial value 1 - the seed-1 stream. */
    hle_rand_state_reset();
    expect_draws(&ctx, expected_seed1, 6, "initial state");

    /* 2. `srand(1)` re-anchors to the same stream; five draws as the brief specifies. */
    hle_rand_state_reset();
    call_srand(&ctx, 1, 0x81003e93u);
    expect_draws(&ctx, expected_seed1, 5, "srand(1)");

    /* 3. `srand(0)`: a zero-extended store, so the first draw is 0 and the state becomes 1. */
    hle_rand_state_reset();
    call_srand(&ctx, 0, 0x8124727eu);
    expect_draws(&ctx, expected_seed0, 6, "srand(0)");

    /* 4. Without `W2048_RAND_SEED`, the guest's own seed is used (the boot's clock reading). */
    hle_rand_state_reset();
    call_srand(&ctx, 42, 0x81003e93u);
    expect_draws(&ctx, expected_seed42, 3, "srand(42)");

    /* 5. `W2048_RAND_SEED=12345`: the state starts at 12345 and the boot clock `srand(999999)` (lr in
     * FUN_81003dd2) is ignored, which is what makes a run reproducible when the guest seeds from the clock. */
    setenv("W2048_RAND_SEED", "12345", 1);
    hle_rand_state_reset();
    expect_draws(&ctx, expected_seed12345, 1, "W2048_RAND_SEED initial state");
    hle_rand_state_reset();
    call_srand(&ctx, 999999, 0x81003e93u);
    expect_draws(&ctx, expected_seed12345, 3, "W2048_RAND_SEED ignores the clock srand()");

    /* 5b. Any other call site keeps its own argument: `srand(42)` from the event lookup (lr 0x812ba9b6 area)
     * is not pinned, with or without a seed in the environment. */
    hle_rand_state_reset();
    call_srand(&ctx, 42, 0x812baa00u);
    expect_draws(&ctx, expected_seed42, 3, "W2048_RAND_SEED leaves a non-clock srand(42)");
    hle_rand_state_reset();
    call_srand(&ctx, 1, 0x81003ea0u);   /* one past the clock site's range */
    expect_draws(&ctx, expected_seed1, 3, "lr just outside the clock site");

    /* 6. A malformed `W2048_RAND_SEED` is ignored rather than seeding from a truncated number. */
    setenv("W2048_RAND_SEED", "12zz", 1);
    hle_rand_state_reset();
    call_srand(&ctx, 42, 0x81003e93u);
    expect_draws(&ctx, expected_seed42, 3, "malformed W2048_RAND_SEED");

    /* 7. An out-of-range seed is ignored too (the generator's state is 64-bit but `srand` takes a
     * 32-bit seed, and the reference emulator is given the same 32 bits). */
    setenv("W2048_RAND_SEED", "0x100000000", 1);
    hle_rand_state_reset();
    call_srand(&ctx, 42, 0x81003e93u);
    expect_draws(&ctx, expected_seed42, 3, "out-of-range W2048_RAND_SEED");

    unsetenv("W2048_RAND_SEED");
    hle_rand_state_reset();

    printf("test_rand: OK\n");
    return 0;
}
