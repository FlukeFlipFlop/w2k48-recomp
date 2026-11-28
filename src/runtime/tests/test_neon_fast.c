// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

/* The SSE fast path of the NEON float add/sub/mul (guest.h) against the scalar path it falls back
 * to. The fast path claims to be bit-identical wherever it answers; it is only allowed to differ in
 * speed. So every case here compares `ir_vec_<op>32` (fast, with its fallback) against
 * `ir_vec_<op>32_scalar` (the lane-by-lane ASIMD-standard-FP code, the pre-existing answer), over
 * the values where the two could disagree: NaNs with payloads, denormals, infinities, signed zeros,
 * the min-normal and max-finite boundaries (an underflowing product, an overflowing sum), one odd
 * lane among three ordinary ones, and a few million random bit patterns. The fuzzer compares the
 * scalar path with dynarmic; this test compares the fast path with the scalar one.
 * Run it with `make test`. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "guest.h"

typedef u128 (*Op)(u128, u128);

static u128 pack(u32 l3, u32 l2, u32 l1, u32 l0) {
    return ((u128)l3 << 96) | ((u128)l2 << 64) | ((u128)l1 << 32) | (u128)l0;
}

static uint64_t rng_state = 0x9E3779B97F4A7C15ull;
static uint32_t rng(void) {
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 7;
    rng_state ^= rng_state << 17;
    return (uint32_t)(rng_state >> 16);
}

static const u32 special[] = {
    0x00000000, 0x80000000,                         /* +-0 */
    0x00000001, 0x80000001, 0x007FFFFF, 0x807FFFFF, /* denormals */
    0x00800000, 0x80800000,                         /* +-min normal */
    0x00800001, 0x3F800000, 0xBF800000, 0x40000000, /* tiny, 1, -1, 2 */
    0x7F7FFFFF, 0xFF7FFFFF,                         /* +-max finite */
    0x7F800000, 0xFF800000,                         /* +-inf */
    0x7FC00000, 0xFFC00000, 0x7F800001, 0xFF800001, /* NaNs: quiet, signalling, payloads */
    0x7FBFFFFF, 0x7FFFFFFF,
    0x1F800000, 0x20000000, 0x3F000000, 0x5F000000, 0x7E800000,   /* factors that underflow */
};
#define SPECIAL_COUNT (sizeof special / sizeof special[0])

static unsigned long compared;

static void check(Op fast, Op scalar, u128 a, u128 b, const char* name) {
    const u128 got = fast(a, b);
    const u128 want = scalar(a, b);
    if (got != want) {
        fprintf(stderr, "%s mismatch: a=%016llx%016llx b=%016llx%016llx got=%016llx%016llx want=%016llx%016llx\n",
                name, (unsigned long long)(a >> 64), (unsigned long long)a,
                (unsigned long long)(b >> 64), (unsigned long long)b,
                (unsigned long long)(got >> 64), (unsigned long long)got,
                (unsigned long long)(want >> 64), (unsigned long long)want);
        assert(0);
    }
    compared++;
}

static void sweep(Op fast, Op scalar, const char* name) {
    /* Every special value against every special value, in every lane position. */
    for (unsigned i = 0; i < SPECIAL_COUNT; i++) {
        for (unsigned j = 0; j < SPECIAL_COUNT; j++) {
            for (int lane = 0; lane < 4; lane++) {
                const u32 ordinary_a = 0x3FC00000u + (u32)lane;   /* 1.5 and its neighbours */
                const u32 ordinary_b = 0xC0200000u - (u32)lane;   /* -2.5 and its neighbours */
                u128 a = pack(ordinary_a, ordinary_a + 8, ordinary_a + 16, ordinary_a + 24);
                u128 b = pack(ordinary_b, ordinary_b - 8, ordinary_b - 16, ordinary_b - 24);
                a = (a & ~((u128)0xFFFFFFFFu << (32 * lane))) | ((u128)special[i] << (32 * lane));
                b = (b & ~((u128)0xFFFFFFFFu << (32 * lane))) | ((u128)special[j] << (32 * lane));
                check(fast, scalar, a, b, name);
                check(fast, scalar, b, a, name);
            }
            /* All four lanes the same pair. */
            check(fast, scalar, pack(special[i], special[i], special[i], special[i]),
                  pack(special[j], special[j], special[j], special[j]), name);
        }
    }
    /* Random bit patterns, including the exponent extremes: a quarter of the lanes get a forced
     * exponent of 0, 1, 254 or 255 so denormals, near-min, near-max, inf and NaN come up often. */
    for (int n = 0; n < 2000000; n++) {
        u32 la[4], lb[4];
        for (int k = 0; k < 4; k++) {
            la[k] = rng();
            lb[k] = rng();
            if ((rng() & 3) == 0) {
                static const u32 exps[] = {0, 1, 254, 255, 126, 127};
                la[k] = (la[k] & 0x807FFFFFu) | (exps[rng() % 6] << 23);
            }
            if ((rng() & 3) == 0) {
                static const u32 exps[] = {0, 1, 254, 255, 126, 127};
                lb[k] = (lb[k] & 0x807FFFFFu) | (exps[rng() % 6] << 23);
            }
        }
        check(fast, scalar, pack(la[3], la[2], la[1], la[0]), pack(lb[3], lb[2], lb[1], lb[0]), name);
    }
}

static double time_op(Op op) {
    u128 acc = pack(0x3F800000, 0x3F800001, 0x3F800002, 0x3F800003);
    const u128 step = pack(0x3F800000, 0x3F800000, 0x3F800000, 0x3F800000);
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (int n = 0; n < 20000000; n++) {
        acc = op(acc, step);
        __asm__ volatile("" : "+r"(acc));      /* keep the chain, stop the loop being folded */
    }
    clock_gettime(CLOCK_MONOTONIC, &t1);
    (void)acc;
    return (double)(t1.tv_sec - t0.tv_sec) * 1e9 + (double)(t1.tv_nsec - t0.tv_nsec);
}

static u128 neg_ref(u128 a) {
    u128 r = 0;
    for (int lane = 0; lane < 4; lane++) {
        r = ir_put_lane_bits(r, lane, ir_lane_bits32(a, lane) ^ 0x80000000u);
    }
    return r;
}
static u128 abs_ref(u128 a) {
    u128 r = 0;
    for (int lane = 0; lane < 4; lane++) {
        r = ir_put_lane_bits(r, lane, ir_lane_bits32(a, lane) & 0x7FFFFFFFu);
    }
    return r;
}

int main(void) {
    sweep(ir_vec_add32, ir_vec_add32_scalar, "add");
    sweep(ir_vec_sub32, ir_vec_sub32_scalar, "sub");
    sweep(ir_vec_mul32, ir_vec_mul32_scalar, "mul");

    /* neg/abs are bit masks now; they must equal the lane loops they replaced. */
    for (int n = 0; n < 1000000; n++) {
        const u128 a = pack(rng(), rng(), rng(), rng());
        assert(ir_vec_neg32(a) == neg_ref(a));
        assert(ir_vec_abs32(a) == abs_ref(a));
    }
    for (unsigned i = 0; i < SPECIAL_COUNT; i++) {
        const u128 a = pack(special[i], special[(i + 1) % SPECIAL_COUNT], special[(i + 2) % SPECIAL_COUNT], special[i]);
        assert(ir_vec_neg32(a) == neg_ref(a));
        assert(ir_vec_abs32(a) == abs_ref(a));
    }

    /* The estimate lookup tables equal the functions they replaced, for every input. */
    for (u32 a = 0; a < 512; a++) {
        assert(ir_recip_estimate_table(a) == ir_recip_estimate_table_compute(a));
        assert(ir_rsqrt_estimate_table(a) == ir_rsqrt_estimate_table_compute(a));
    }
    for (u32 a = 512; a < 4096; a++) {
        assert(ir_recip_estimate_table(a) == ir_recip_estimate_table_compute(a));
        assert(ir_rsqrt_estimate_table(a) == ir_rsqrt_estimate_table_compute(a));
    }
    /* Not asserted: how much faster the fast path is on ordinary values. */
    const double fast_ns = time_op(ir_vec_mul32);
    const double scalar_ns = time_op(ir_vec_mul32_scalar);
    printf("neon fast test ok: %lu fast-vs-scalar comparisons identical; mul chain of 20M: fast %.1f ms, "
           "scalar %.1f ms (%.1fx)\n", compared, fast_ns / 1e6, scalar_ns / 1e6,
           fast_ns > 0 ? scalar_ns / fast_ns : 0.0);
    return 0;
}
