// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

/* Build and run (from the repo root):
 *   gcc -std=gnu11 -O2 -w -Isrc/runtime -o build/irv_diff src/runtime/tests/irv_diff.c -lm && build/irv_diff
 *   gcc -DW2048_NO_SIMD ... -o build/irv_diff_nosimd   (the portable fallback)
 * `make test` also builds and runs it (tests/*.c wildcard). */
/* E2: every irv_* helper against its u128 counterpart, on random vectors drawn from a pool of
 * special float patterns (NaNs, denormals, zeros, infinities, FLT_MIN neighbours) and random bits. */
#include <stdio.h>
#include <stdlib.h>
#include "guest.h"

static u64 rng = 88172645463325252ull;
static u64 rnd(void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; }
static const u32 pool[] = {
    0x00000000, 0x80000000, 0x00000001, 0x80000001, 0x007fffff, 0x807fffff, 0x00800000, 0x80800000,
    0x00800001, 0x7f7fffff, 0xff7fffff, 0x7f800000, 0xff800000, 0x7fc00000, 0xffc00000, 0x7f800001,
    0xff800001, 0x7fffffff, 0x3f800000, 0xbf800000, 0x40000000, 0x3f000000, 0x40490fdb, 0xc2c80000,
    0x34000000, 0x00400000, 0x80400000, 0x7f000000, 0x01000000, 0x3effffff, 0x3f800001,
};
static u32 lane(void) {
    switch (rnd() % 4) {
    case 0: return (u32)rnd();
    case 1: { u32 v = pool[rnd() % (sizeof pool / sizeof pool[0])]; return v; }
    case 2: return pool[rnd() % (sizeof pool / sizeof pool[0])] ^ (u32)(rnd() % 3);
    default: return ir_f32_bits((float)(s32)(rnd() % 2001 - 1000) / (float)(1 + rnd() % 64));
    }
}
static u128 vecr(void) {
    u128 v = 0;
    for (int i = 0; i < 4; i++) v |= (u128)lane() << (32 * i);
    if (rnd() % 8 == 0) v &= ~(u128)0 >> 64;          /* a d-register zero extended */
    return v;
}
static long bad;
#define CHECK(label, got, want, ...)                                                         \
    do { if ((got) != (want)) { if (bad++ < 40) { u128 g_ = (got), w_ = (want);              \
        fprintf(stderr, "MISMATCH %s: got %016llx%016llx want %016llx%016llx\n", label,       \
                (unsigned long long)(g_ >> 64), (unsigned long long)g_,                       \
                (unsigned long long)(w_ >> 64), (unsigned long long)w_);                      \
        fprintf(stderr, "   a=%016llx%016llx b=%016llx%016llx n=%u\n",                        \
                (unsigned long long)(a >> 64), (unsigned long long)a,                         \
                (unsigned long long)(b >> 64), (unsigned long long)b, n); } } } while (0)
#ifdef W2048_SSE
#define V(x) ir_u128_to_vec(x)
#define U(x) ir_vec_to_u128(x)
#else
#define V(x) (x)
#define U(x) (x)
#endif

int main(int argc, char** argv) {
    long iters = argc > 1 ? atol(argv[1]) : 2000000;
    static GuestCtx ctx;
    GuestCtx* c = &ctx;
    for (long i = 0; i < iters; i++) {
        u128 a = vecr(), b = vecr();
        u32 n = (u32)(rnd() % 80);
        vec128 va = V(a), vb = V(b);
        CHECK("roundtrip", U(va), a);
        CHECK("add32", U(irv_vec_add32(va, vb)), ir_vec_add32(a, b));
        CHECK("sub32", U(irv_vec_sub32(va, vb)), ir_vec_sub32(a, b));
        CHECK("mul32", U(irv_vec_mul32(va, vb)), ir_vec_mul32(a, b));
        CHECK("greater32", U(irv_vec_greater32(va, vb)), ir_vec_greater32(a, b));
        CHECK("greaterequal32", U(irv_vec_greaterequal32(va, vb)), ir_vec_greaterequal32(a, b));
        CHECK("equal32", U(irv_vec_equal32(va, vb)), ir_vec_equal32(a, b));
        CHECK("paired_add_lower32", U(irv_vec_paired_add_lower32(va, vb)), ir_vec_paired_add_lower32(a, b));
        CHECK("neg32", U(irv_vec_neg32(va)), ir_vec_neg32(a));
        CHECK("abs32", U(irv_vec_abs32(va)), ir_vec_abs32(a));
        CHECK("max32", U(irv_vec_max32(va, vb)), ir_vec_max32(a, b));
        CHECK("min32", U(irv_vec_min32(va, vb)), ir_vec_min32(a, b));
        CHECK("recip_est", U(irv_vec_recip_estimate32(va)), ir_vec_recip_estimate32(a));
        CHECK("rsqrt_est", U(irv_vec_rsqrt_estimate32(va)), ir_vec_rsqrt_estimate32(a));
        CHECK("recip_step", U(irv_vec_recip_step_fused32(va, vb)), ir_vec_recip_step_fused32(a, b));
        CHECK("rsqrt_step", U(irv_vec_rsqrt_step_fused32(va, vb)), ir_vec_rsqrt_step_fused32(a, b));
        CHECK("to_s_fixed", U(irv_vec_to_signed_fixed32(va, n % 33, n & 7)), ir_vec_to_signed_fixed32(a, n % 33, n & 7));
        CHECK("to_u_fixed", U(irv_vec_to_unsigned_fixed32(va, n % 33, n & 7)), ir_vec_to_unsigned_fixed32(a, n % 33, n & 7));
        CHECK("from_s_fixed", U(irv_vec_from_signed_fixed32(va, n % 33)), ir_vec_from_signed_fixed32(a, n % 33));
        CHECK("from_u_fixed", U(irv_vec_from_unsigned_fixed32(va, n % 33)), ir_vec_from_unsigned_fixed32(a, n % 33));
        CHECK("v_add32", U(irv_add32(va, vb)), ir_vector_add32(a, b));
        CHECK("v_sub32", U(irv_sub32(va, vb)), ir_vector_sub32(a, b));
        CHECK("v_mul32", U(irv_multiply32(va, vb)), ir_vector_multiply32(a, b));
        CHECK("v_eq32", U(irv_equal32(va, vb)), ir_vector_equal32(a, b));
        CHECK("v_gt_s32", U(irv_greater_s32(va, vb)), ir_vector_greater_s32(a, b));
        CHECK("v_min_u32", U(irv_min_u32(va, vb)), ir_vector_min_u32(a, b));
        CHECK("v_max_u32", U(irv_max_u32(va, vb)), ir_vector_max_u32(a, b));
        CHECK("shl32", U(irv_shift_left32(va, n)), ir_vector_shift_left32(a, n));
        CHECK("shr32", U(irv_shift_right32(va, n)), ir_vector_shift_right32(a, n));
        CHECK("asr32", U(irv_shift_asr32(va, n)), ir_vector_shift_asr32(a, n));
        CHECK("vshift32", U(irv_arithmetic_vshift32(va, vb)), ir_vector_arithmetic_vshift32(a, b));
        CHECK("shl64", U(irv_shift_left64(va, n * 2)), ir_vector_shift_left64(a, n * 2));
        CHECK("shr64", U(irv_shift_right64(va, n * 2)), ir_vector_shift_right64(a, n * 2));
        CHECK("shl64b", U(irv_shift_left64(va, n)), ir_vector_shift_left64(a, n));
        CHECK("narrow64", U(irv_narrow64(va)), ir_vector_narrow64(a));
        CHECK("reverse_long32", U(irv_reverse_elements_long32(va)), ir_vector_reverse_elements_long32(a));
        CHECK("transpose0", U(irv_transpose32(va, vb, 0)), ir_vector_transpose32(a, b, 0));
        CHECK("transpose1", U(irv_transpose32(va, vb, 1)), ir_vector_transpose32(a, b, 1));
        for (u32 pos = 0; pos < 128; pos += (pos < 64 ? 8 : 16)) {
            CHECK("extract", U(irv_extract(va, vb, pos)), pos == 0 ? a : ir_vector_extract(a, b, pos));
            CHECK("extract_lower", U(irv_extract_lower(va, vb, pos)), ir_vector_extract_lower(a, b, pos % 128));
        }
        CHECK("bcast8", U(irv_broadcast8(n * 7)), ir_vector_broadcast8(n * 7));
        CHECK("bcast16", U(irv_broadcast16(n * 1237)), ir_vector_broadcast16(n * 1237));
        CHECK("bcast32", U(irv_broadcast32((u32)a)), ir_vector_broadcast32((u32)a));
        CHECK("bcast64", U(irv_broadcast64((u64)a)), ir_vector_broadcast64((u64)a));
        for (u32 l = 0; l < 4; l++) {
            CHECK("element32", (u128)irv_element32(va, l), (u128)ir_vector_element32(a, l));
            CHECK("bcast_elem32", U(irv_broadcast_element32(va, l)), ir_vector_broadcast32(ir_vector_element32(a, l)));
            CHECK("set_elem32", U(irv_set_element32(va, l, (u32)b)), ir_vector_set_element32(a, l, (u32)b));
        }
        for (u32 l = 0; l < 16; l++) CHECK("get_elem8", (u128)irv_get_element8(va, l), (u128)ir_vector_get_element8(a, l));
        for (u32 l = 0; l < 8; l++) CHECK("get_elem16", (u128)irv_get_element16(va, l), (u128)ir_vector_get_element16(a, l));
        /* register file: irv_get/irv_set against ir_get_vector/ir_set_vector, every class and index */
        for (int r = 0; r < 32; r++) ctx.ext[r] = ((u128)rnd() << 64) | rnd();
        GuestCtx copy = ctx;
        u32 idx = (u32)(rnd() % 80);
        CHECK("get", U(irv_get(c, idx)), ir_get_vector(&copy, idx));
        irv_set(c, idx, va);
        ir_set_vector(&copy, idx, a);
        for (int r = 0; r < 32; r++) CHECK("set slot", ctx.ext[r], copy.ext[r]);
    }
    printf("irv_diff: %ld iterations, %ld mismatches\n", iters, bad);
    return bad != 0;
}
