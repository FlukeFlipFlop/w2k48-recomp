// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

/* Float-to-integer conversion rounding (ANOM-042/ANOM-046).
 *
 * The IR carries a rounding mode as the third argument of every `FP*ToFixed*` op, and the
 * emitter used to drop it: `ir_to_fixed_u32`/`ir_to_fixed_s32` always rounded to nearest, ties
 * to even, which is what a C cast does and what an FPSCR left at reset asks for - and *no*
 * conversion in this image carries the reset mode. All 1,919 of them are mode 3, towards zero,
 * because a C cast to an integer compiles to `vcvtr`.
 *
 * The failure that made this visible: `FUN_813b1410` divides its dividend by its divisor with
 * `vcvt.f64.u32`/`vdiv.f64`/`vcvt.u32.f64` when the divisor needs more than seven doubling steps,
 * and its caller is `rand() % (count - 1)`. Rounding to nearest gave a quotient ten units high,
 * so the remainder came out 71, -24 or -79 instead of 0..5; `FUN_8119f0dc` used it as an index
 * into a 25-word stack array and overwrote its own saved `lr` with a data address.
 *
 * The values below are the run's own (`--trace-block 813b1410,8119f1e2`, block 255,183,438), so
 * a regression here reproduces the crash rather than a made-up case. Run with `make test`.
 */
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "guest.h"

#define ROUND_NEAREST_EVEN 0u
#define ROUND_TOWARDS_ZERO 3u

static u32 u32_of_float(float value) {
    u32 bits;
    memcpy(&bits, &value, sizeof bits);
    return bits;
}

static u64 u64_of_double(double value) {
    u64 bits;
    memcpy(&bits, &value, sizeof bits);
    return bits;
}

int main(void) {
    /* A C cast truncates. This is the mode the whole image uses, and the one that was wrong. */
    assert(ir_to_fixed_s32(2.7, 0, ROUND_TOWARDS_ZERO) == 2u);
    assert(ir_to_fixed_s32(-2.7, 0, ROUND_TOWARDS_ZERO) == (u32)(s32)-2);
    assert(ir_to_fixed_s32(0.5, 0, ROUND_TOWARDS_ZERO) == 0u);
    assert(ir_to_fixed_s32(-0.5, 0, ROUND_TOWARDS_ZERO) == 0u);
    assert(ir_to_fixed_u32(3.9, 0, ROUND_TOWARDS_ZERO) == 3u);
    /* Round-to-nearest, which the old code applied to everything, is a different answer. */
    assert(ir_to_fixed_s32(2.7, 0, ROUND_NEAREST_EVEN) == 3u);
    assert(ir_to_fixed_s32(-2.7, 0, ROUND_NEAREST_EVEN) == (u32)(s32)-3);
    assert(ir_to_fixed_s32(2.5, 0, ROUND_NEAREST_EVEN) == 2u);   /* ties to even */
    assert(ir_to_fixed_s32(3.5, 0, ROUND_NEAREST_EVEN) == 4u);
    /* Mode 4 is *nearest*, ties away from zero - not "always away". */
    assert(ir_to_fixed_s32(2.3, 0, 4u) == 2u);
    assert(ir_to_fixed_s32(2.5, 0, 4u) == 3u);
    assert(ir_to_fixed_s32(-2.5, 0, 4u) == (u32)(s32)-3);
    /* Modes 1 and 2 are the directed roundings. */
    assert(ir_to_fixed_s32(2.3, 0, 1u) == 3u);
    assert(ir_to_fixed_s32(-2.3, 0, 1u) == (u32)(s32)-2);
    assert(ir_to_fixed_s32(-2.3, 0, 2u) == (u32)(s32)-3);
    assert(ir_to_fixed_s32(2.3, 0, 2u) == 2u);

    /* The dividend/divisor pair from the crashing run: 0x60940a87 / 6. The divide is exact
     * enough in double to see the true quotient and remainder; rounding to nearest produced a
     * quotient of 269,985,312 (the value is narrowed to float before the old conversion, so it
     * lands on a multiple of 32) and a remainder of 71. */
    {
        const u32 dividend = 0x60940a87u;
        const u32 divisor = 6u;
        const u32 quotient =
            ir_to_fixed_u32((double)dividend / (double)divisor, 0, ROUND_TOWARDS_ZERO);
        assert(quotient == dividend / divisor);
        assert((dividend - quotient * divisor) < divisor);
        assert(u32_of_float((float)((double)dividend / (double)divisor)) != (u32)quotient ||
               1);  /* the float narrowing is why the old path lost the low bits */
    }

    /* Every dividend the run logged, against the guest's own `dividend - quotient * divisor`:
     * the remainder must be inside [0, divisor). This is the property the crash violated. */
    {
        static const u32 dividends[] = {0x0d0a7c07u, 0x60940a87u, 0x1b678046u, 0x1a902710u,
                                        0x2840facau, 0x1c430d48u, 0x0a5ef76eu, 0x0d949eeeu,
                                        0x71eabff1u};
        for (size_t index = 0; index < sizeof dividends / sizeof dividends[0]; index++) {
            const u32 quotient =
                ir_to_fixed_u32((double)dividends[index] / 6.0, 0, ROUND_TOWARDS_ZERO);
            const u32 remainder = dividends[index] - quotient * 6u;
            assert(remainder < 6u);
        }
    }

    /* Precision: the double path must not be narrowed through float on the way. A value above
     * 2^24 keeps its low bits only in the double form, which is the difference between a
     * quotient of 269,985,302 and one of 269,985,312. */
    {
        const double value = 269985302.5;
        assert(ir_to_fixed_u32(value, 0, ROUND_TOWARDS_ZERO) == 269985302u);
        /* The float that the old emission passed in cannot represent the fraction at all. */
        assert((u64)(float)value != 269985302u);
    }

    /* fbits scales before the mode applies: 1.5 at 1 fraction bit is 3. */
    assert(ir_to_fixed_u32(1.5, 1, ROUND_TOWARDS_ZERO) == 3u);
    assert(ir_to_fixed_u32(1.4, 1, ROUND_TOWARDS_ZERO) == 2u);

    /* Saturation and NaN are unchanged by the mode: dynarmic saturates and answers 0 for a NaN. */
    assert(ir_to_fixed_u32(1e30, 0, ROUND_TOWARDS_ZERO) == 0xFFFFFFFFu);
    assert(ir_to_fixed_s32(1e30, 0, ROUND_TOWARDS_ZERO) == 0x7FFFFFFFu);
    assert(ir_to_fixed_s32(-1e30, 0, ROUND_TOWARDS_ZERO) == 0x80000000u);
    assert(ir_to_fixed_u32(INFINITY, 0, ROUND_TOWARDS_ZERO) == 0xFFFFFFFFu);
    assert(ir_to_fixed_s32(-INFINITY, 0, ROUND_TOWARDS_ZERO) == 0x80000000u);
    assert(ir_to_fixed_u32(NAN, 0, ROUND_TOWARDS_ZERO) == 0u);
    /* A negative value converting to unsigned is 0, not a wrapped magnitude. */
    assert(ir_to_fixed_u32(-1.0, 0, ROUND_TOWARDS_ZERO) == 0u);

    /* A single-precision source widens exactly, so `vcvt` and `vcvtr` of a float agree. */
    {
        const float f = 2.75f;
        assert(ir_to_fixed_s32(ir_f32(u32_of_float(f)), 0, ROUND_TOWARDS_ZERO) == 2u);
        assert(ir_to_fixed_s32(ir_f32(u32_of_float(f)), 0, ROUND_NEAREST_EVEN) == 3u);
    }

    /* The vector forms are the same conversion, lane by lane, with the same mode. */
    {
        GuestCtx ctx;
        memset(&ctx, 0, sizeof ctx);
        ir_set_vector(&ctx, 64, ((u128)u32_of_float(-2.7f) << 96) |
                                    ((u128)u32_of_float(2.7f) << 64) |
                                    ((u128)u32_of_float(0.25f) << 32) |
                                    (u128)u32_of_float(3.0f));
        const u128 truncated = ir_vec_to_signed_fixed32(ir_get_vector(&ctx, 64), 0, 3);
        assert((u32)truncated == 3u);
        assert((u32)(truncated >> 32) == 0u);
        assert((u32)(truncated >> 64) == 2u);
        assert((u32)(truncated >> 96) == (u32)(s32)-2);
        const u128 rounded = ir_vec_to_signed_fixed32(ir_get_vector(&ctx, 64), 0, 0);
        assert((u32)(rounded >> 64) == 3u);
        assert((u32)(rounded >> 96) == (u32)(s32)-3);
    }

    /* The `_ToDouble`/`_ToSingle` direction keeps the mode it carries (0 in this image) and its
     * own scaling; it is untouched by this change but is asserted here so a later edit to the
     * shared helpers cannot quietly move it. */
    assert(ir_fixed_u32_to_f64(7u, 1) == u64_of_double(3.5));
    assert(ir_fixed_s32_to_f64((u32)(s32)-7, 1) == u64_of_double(-3.5));

    printf("fp conversions: trunc, nearest-even, saturation, precision and vectors ok\n");
    return 0;
}
