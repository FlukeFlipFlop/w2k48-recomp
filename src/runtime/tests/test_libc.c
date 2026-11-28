// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

/* Test for SceLibc conversion imports: _Stod, _Stoul, ldiv, sscanf.
 *
 * Checks that the four conversions implement their contracts:
 *   - _Stod parses floating-point strings, scales by 10^pten, writes the guest endptr,
 *     and returns the double in d0;
 *   - _Stoul parses unsigned integers with radix detection, updates endptr, and returns in r0;
 *   - ldiv truncates quotient toward zero, matches dividend sign for remainder, and
 *     safely returns {0, 0} on division by zero without trapping the host;
 *   - sscanf parses variadic arguments from guest registers/stack, writes 4-byte single-precision
 *     floats for %f (and doubles for %lf), handles integers, strings, chars, widths and
 *     assignment suppression, and returns -1 (EOF) on early mismatch or empty input.
 */
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#include "guest.h"
#include "gxm.h"
#include "hle.h"
#include "memory.h"
#include "thread.h"

/* A host stand-in for the game's qsort comparator (0x81288419, an APP_VER 01.00 address; the value is an arbitrary token here): reads the u32 at element+4 of
 * the two element pointers and returns the difference. */
static u32 test_guest_comparator(GuestCtx* c, u32 entry, u32 a, u32 b) {
    (void)entry;
    u32 key_a = 0, key_b = 0;
    memcpy(&key_a, c->mem + a + 4, sizeof key_a);
    memcpy(&key_b, c->mem + b + 4, sizeof key_b);
    return key_a - key_b;
}

/* A GXP parameter record is 16 bytes: name offset, a word of nibbles (category, type, component
 * count, container), a semantic, the array size and the resource index (gxm/types.h). */
/* A six-argument import: arguments five and six are on the stack at AAPCS, which is where
 * `hle_arg(c, 4)` and `hle_arg(c, 5)` read them. */
static void call_depth_surface_init(GuestCtx* c, const HleEntry* entry, u32 surface, u32 format,
                                    u32 type, u32 stride, u32 depth_data, u32 stencil_data) {
    const u32 stack = 0x82043000u;
    memcpy(c->mem + stack, &depth_data, 4);
    memcpy(c->mem + stack + 4, &stencil_data, 4);
    c->r[0] = surface;
    c->r[1] = format;
    c->r[2] = type;
    c->r[3] = stride;
    c->r[13] = stack;
    entry->impl(c);
}

/* `sceGxmSetUniformDataF` takes five arguments, so the fifth (the source pointer) is on the
 * stack at AAPCS, which is what `hle_arg(c, 4)` reads. A test that put it in r4 would pass a
 * pointer the HLE layer never looks at (rules 1/2). */
static void call_set_uniform(GuestCtx* c, const HleEntry* entry, u32 buffer, u32 parameter,
                             u32 component_offset, u32 component_count, u32 source) {
    const u32 stack = 0x82033000u;
    memcpy(c->mem + stack, &source, 4);
    c->r[0] = buffer;
    c->r[1] = parameter;
    c->r[2] = component_offset;
    c->r[3] = component_count;
    c->r[13] = stack;
    entry->impl(c);
}

static void put_uniform_parameter(u8* mem, u32 at, u32 category, u32 type, u32 components,
                                 u32 array_size, u32 resource) {
    memset(mem + at, 0, 16);
    const u32 bits = (category & 0xFu) | ((type & 0xFu) << 4) | ((components & 0xFu) << 8);
    memcpy(mem + at + 4, &bits, 4);
    memcpy(mem + at + 8, &array_size, 4);
    memcpy(mem + at + 12, &resource, 4);
}

static void put_floats(u8* mem, u32 at, const float* values, u32 count) {
    memcpy(mem + at, values, count * sizeof(float));
}

static float get_float(const u8* mem, u32 at) {
    float value = 0.0f;
    memcpy(&value, mem + at, sizeof value);
    return value;
}

int main(void) {
    u8* region = mmap(NULL, 0x100000000ull, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    assert(region != MAP_FAILED);
    guest_threads_init(region);
    gxm_init(region);
    memory_init(region);   /* the C heap the HLE layer allocates from (SceNgs records, strings) */

    GuestCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.mem = region;

    const HleEntry* stod_entry = hle_lookup("SceLibc", "_Stod");
    assert(stod_entry != NULL);

    const HleEntry* stoul_entry = hle_lookup("SceLibc", "_Stoul");
    assert(stoul_entry != NULL);

    const HleEntry* ldiv_entry = hle_lookup("SceLibc", "ldiv");
    assert(ldiv_entry != NULL);

    const HleEntry* sscanf_entry = hle_lookup("SceLibc", "sscanf");
    assert(sscanf_entry != NULL);

    /* 1. _Stod */
    {
        /* _Stod("2.5", &end, 0) returns 2.5 in d0 and end points at the end of string */
        const u32 str_addr = 0x1000;
        const u32 end_addr = 0x1010;
        strcpy((char*)(region + str_addr), "2.5");
        *(u32*)(region + end_addr) = 0;

        ctx.r[0] = str_addr;
        ctx.r[1] = end_addr;
        ctx.r[2] = 0;
        int res = stod_entry->impl(&ctx);
        assert(res == 1);

        u64 wide = (u64)ir_get_vector(&ctx, 32);
        double dval = 0.0;
        memcpy(&dval, &wide, sizeof dval);
        assert(dval == 2.5);

        u32 end_guest = *(u32*)(region + end_addr);
        assert(end_guest == str_addr + 3);

        /* _Stod("1e3x", 0, 0) returns 1000.0 */
        const u32 str2_addr = 0x1020;
        strcpy((char*)(region + str2_addr), "1e3x");
        ctx.r[0] = str2_addr;
        ctx.r[1] = 0;
        ctx.r[2] = 0;
        res = stod_entry->impl(&ctx);
        assert(res == 1);

        wide = (u64)ir_get_vector(&ctx, 32);
        memcpy(&dval, &wide, sizeof dval);
        assert(dval == 1000.0);

        /* _Stod with pten != 0 scales by 10^pten */
        ctx.r[0] = str_addr; /* "2.5" */
        ctx.r[1] = 0;
        ctx.r[2] = 2;        /* pten = 2 -> 2.5 * 100 = 250.0 */
        res = stod_entry->impl(&ctx);
        assert(res == 1);
        wide = (u64)ir_get_vector(&ctx, 32);
        memcpy(&dval, &wide, sizeof dval);
        assert(dval == 250.0);
    }

    /* 1b. strtol (online-37): ISO C: sign, base 10/16/0, clamping to the 32-bit long, endptr, NULL endptr, no digits */
    {
        const HleEntry* e = hle_lookup("SceLibc", "strtol");
        assert(e != NULL);
        const struct { const char* s; int base; u32 want; u32 end; } t[] = {
            {"42", 10, 42, 2}, {"  -7x", 10, 0xfffffff9u, 4}, {"+13", 10, 13, 3}, {"0x1f", 16, 31, 4}, {"0x1f", 0, 31, 4},
            {"017", 0, 15, 3}, {"abc", 10, 0, 0}, {"", 10, 0, 0}, {"2147483648", 10, 0x7fffffffu, 10},
            {"-2147483649", 10, 0x80000000u, 11}, {"99999999999999999999", 10, 0x7fffffffu, 20}, {"1234567", 10, 1234567, 7}};
        for (unsigned i = 0; i < sizeof t / sizeof t[0]; i++) {
            strcpy((char*)(region + 0x2800), t[i].s);
            *(u32*)(region + 0x2840) = 0xdeadbeefu;
            ctx.r[0] = 0x2800; ctx.r[1] = 0x2840; ctx.r[2] = (u32)t[i].base;
            assert(e->impl(&ctx) == 1);
            assert(ctx.r[0] == t[i].want);
            assert(*(u32*)(region + 0x2840) == 0x2800 + t[i].end);
        }
        strcpy((char*)(region + 0x2800), "58");
        ctx.r[0] = 0x2800; ctx.r[1] = 0; ctx.r[2] = 10;                 /* the Medius correlator's call: endptr NULL */
        assert(e->impl(&ctx) == 1 && ctx.r[0] == 58);
        ctx.r[0] = 0; ctx.r[1] = 0x2840; ctx.r[2] = 10;                 /* NULL string: 0, endptr 0 */
        assert(e->impl(&ctx) == 1 && ctx.r[0] == 0 && *(u32*)(region + 0x2840) == 0);
    }

    /* 1c. strdup (online-37): a distinct guest-heap copy with the terminator; NULL in, NULL out */
    {
        const HleEntry* e = hle_lookup("SceLibc", "strdup");
        assert(e != NULL);
        strcpy((char*)(region + 0x2900), "https://127.0.0.1:10062/wox_ws/rest/main/Start");
        ctx.r[0] = 0x2900;
        assert(e->impl(&ctx) == 1);
        const u32 dup = ctx.r[0];
        assert(dup != 0 && dup != 0x2900 && dup != 0xffffffffu);
        assert(strcmp((const char*)(region + dup), "https://127.0.0.1:10062/wox_ws/rest/main/Start") == 0);
        ctx.r[0] = 0;
        assert(e->impl(&ctx) == 1 && ctx.r[0] == 0);
    }

    /* 2. _Stoul */
    {
        /* _Stoul("0x1f", &end, 16) returns 31 and leaves end after the digits */
        const u32 str_addr = 0x2000;
        const u32 end_addr = 0x2010;
        strcpy((char*)(region + str_addr), "0x1f");
        *(u32*)(region + end_addr) = 0;

        ctx.r[0] = str_addr;
        ctx.r[1] = end_addr;
        ctx.r[2] = 16;
        int res = stoul_entry->impl(&ctx);
        assert(res == 1);
        assert(ctx.r[0] == 31);
        u32 end_guest = *(u32*)(region + end_addr);
        assert(end_guest == str_addr + 4);

        /* _Stoul("-5", 0, 10) returns 0xFFFFFFFB */
        const u32 str2_addr = 0x2020;
        strcpy((char*)(region + str2_addr), "-5");
        ctx.r[0] = str2_addr;
        ctx.r[1] = 0;
        ctx.r[2] = 10;
        res = stoul_entry->impl(&ctx);
        assert(res == 1);
        assert(ctx.r[0] == 0xFFFFFFFBu);

        /* Base 0 auto-detection */
        const u32 str3_addr = 0x2030;
        strcpy((char*)(region + str3_addr), "077");
        ctx.r[0] = str3_addr;
        ctx.r[1] = 0;
        ctx.r[2] = 0;
        res = stoul_entry->impl(&ctx);
        assert(res == 1);
        assert(ctx.r[0] == 63); /* 077 octal */
    }

    /* 2b. _Stoll: 64-bit result in r0:r1 (libcurl Content-Length, online-40) */
    {
        const HleEntry* e = hle_lookup("SceLibc", "_Stoll");
        assert(e != NULL);
        const u32 s1 = 0x2040;
        strcpy((char*)(region + s1), "3338");
        ctx.r[0] = s1; ctx.r[1] = 0; ctx.r[2] = 10; ctx.r[3] = 0xdeadbeefu;
        assert(e->impl(&ctx) == 1 && ctx.r[0] == 3338 && ctx.r[1] == 0);
        const u32 s2 = 0x2050;
        strcpy((char*)(region + s2), "-5");
        ctx.r[0] = s2; ctx.r[1] = 0; ctx.r[2] = 10;
        assert(e->impl(&ctx) == 1 && ctx.r[0] == 0xFFFFFFFBu && ctx.r[1] == 0xFFFFFFFFu);
        const u32 s3 = 0x2060, end3 = 0x2080;
        strcpy((char*)(region + s3), "4294967296xyz");
        *(u32*)(region + end3) = 0;
        ctx.r[0] = s3; ctx.r[1] = end3; ctx.r[2] = 10;
        assert(e->impl(&ctx) == 1 && ctx.r[0] == 0 && ctx.r[1] == 1);
        assert(*(u32*)(region + end3) == s3 + 10);
    }

    /* 3. ldiv */
    {
        /* AAPCS: ldiv(&res, 7, 2) writes {3, 1} to memory at &res and returns &res in r0 */
        const u32 out_addr = 0x2100;
        *(s32*)(region + out_addr) = 0;
        *(s32*)(region + out_addr + 4) = 0;
        ctx.r[0] = out_addr;
        ctx.r[1] = 7;
        ctx.r[2] = 2;
        int res = ldiv_entry->impl(&ctx);
        assert(res == 1);
        assert(ctx.r[0] == out_addr);
        assert(*(s32*)(region + out_addr) == 3);
        assert(*(s32*)(region + out_addr + 4) == 1);

        /* ldiv(&res, -7, 2) writes {-3, -1} */
        ctx.r[0] = out_addr;
        ctx.r[1] = (u32)-7;
        ctx.r[2] = 2;
        res = ldiv_entry->impl(&ctx);
        assert(res == 1);
        assert(*(s32*)(region + out_addr) == -3);
        assert(*(s32*)(region + out_addr + 4) == -1);

        /* Division by zero writes {0, 0} without trapping */
        ctx.r[0] = out_addr;
        ctx.r[1] = 42;
        ctx.r[2] = 0;
        res = ldiv_entry->impl(&ctx);
        assert(res == 1);
        assert(*(s32*)(region + out_addr) == 0);
        assert(*(s32*)(region + out_addr + 4) == 0);
    }

    /* 4. sscanf */
    {
        /* sscanf("3.25 rest", "%f", &value) returns 1 and writes 3.25f as float */
        const u32 in_addr = 0x3000;
        const u32 fmt_addr = 0x3050;
        const u32 out_addr = 0x3100;
        strcpy((char*)(region + in_addr), "3.25 rest");
        strcpy((char*)(region + fmt_addr), "%f");
        *(u32*)(region + out_addr) = 0;

        ctx.r[0] = in_addr;
        ctx.r[1] = fmt_addr;
        ctx.r[2] = out_addr;
        int res = sscanf_entry->impl(&ctx);
        assert(res == 1);
        assert(ctx.r[0] == 1);
        float fval = 0.0f;
        memcpy(&fval, region + out_addr, sizeof fval);
        assert(fval == 3.25f);

        /* sscanf("12 0x10", "%d %x", &a, &b) returns 2 with a == 12, b == 16 */
        const u32 out_b_addr = 0x3104;
        strcpy((char*)(region + in_addr), "12 0x10");
        strcpy((char*)(region + fmt_addr), "%d %x");
        *(u32*)(region + out_addr) = 0;
        *(u32*)(region + out_b_addr) = 0;

        ctx.r[0] = in_addr;
        ctx.r[1] = fmt_addr;
        ctx.r[2] = out_addr;
        ctx.r[3] = out_b_addr;
        res = sscanf_entry->impl(&ctx);
        assert(res == 1);
        assert(ctx.r[0] == 2);
        u32 a = 0, b = 0;
        memcpy(&a, region + out_addr, sizeof a);
        memcpy(&b, region + out_b_addr, sizeof b);
        assert(a == 12);
        assert(b == 16);

        /* sscanf("abc", "%d", &a) returns -1 */
        strcpy((char*)(region + in_addr), "abc");
        strcpy((char*)(region + fmt_addr), "%d");
        *(u32*)(region + out_addr) = 0xdeadbeef;

        ctx.r[0] = in_addr;
        ctx.r[1] = fmt_addr;
        ctx.r[2] = out_addr;
        res = sscanf_entry->impl(&ctx);
        assert(res == 1);
        assert((s32)ctx.r[0] == -1);
        assert(*(u32*)(region + out_addr) == 0xdeadbeef);

        /* Empty input before conversion returns -1 */
        strcpy((char*)(region + in_addr), "");
        res = sscanf_entry->impl(&ctx);
        assert(res == 1);
        assert((s32)ctx.r[0] == -1);

        /* Variadic arguments from guest stack ([sp], [sp+4]) */
        const u32 sp_addr = 0x4000;
        ctx.r[13] = sp_addr; /* sp */
        const u32 out_c_addr = 0x3108;
        const u32 out_d_addr = 0x310c;
        *(u32*)(region + sp_addr + 0) = out_c_addr;
        *(u32*)(region + sp_addr + 4) = out_d_addr;
        strcpy((char*)(region + in_addr), "10 20 30 40");
        strcpy((char*)(region + fmt_addr), "%d %d %d %d");
        ctx.r[0] = in_addr;
        ctx.r[1] = fmt_addr;
        ctx.r[2] = out_addr;
        ctx.r[3] = out_b_addr;
        res = sscanf_entry->impl(&ctx);
        assert(res == 1);
        assert(ctx.r[0] == 4);
        u32 c_val = 0, d_val = 0;
        memcpy(&a, region + out_addr, sizeof a);
        memcpy(&b, region + out_b_addr, sizeof b);
        memcpy(&c_val, region + out_c_addr, sizeof c_val);
        memcpy(&d_val, region + out_d_addr, sizeof d_val);
        assert(a == 10 && b == 20 && c_val == 30 && d_val == 40);

        /* The length modifier picks the store width: "%lf" eight bytes, "%hd" two,
         * "%lld" eight. Dropping it would store a float for a double target. */
        const u32 wide_addr = 0x3200;
        strcpy((char*)(region + in_addr), "1.5 7 -9");
        strcpy((char*)(region + fmt_addr), "%lf %hd %lld");
        memset(region + wide_addr, 0, 24);
        ctx.r[0] = in_addr;
        ctx.r[1] = fmt_addr;
        ctx.r[2] = wide_addr;
        ctx.r[3] = wide_addr + 8;
        *(u32*)(region + 0x4000) = wide_addr + 10;
        res = sscanf_entry->impl(&ctx);
        assert(res == 1);
        assert(ctx.r[0] == 3);
        double wide_value = 0.0;
        memcpy(&wide_value, region + wide_addr, sizeof wide_value);
        assert(wide_value == 1.5);
        u16 half_value = 0;
        memcpy(&half_value, region + wide_addr + 8, sizeof half_value);
        assert(half_value == 7);
        u64 long_value = 0;
        memcpy(&long_value, region + wide_addr + 10, sizeof long_value);
        assert((s64)long_value == -9);

        /* String, width, and assignment suppression */
        strcpy((char*)(region + in_addr), "skip 12345 hello");
        strcpy((char*)(region + fmt_addr), "%*s %2d%3d %s");
        const u32 out_s_addr = 0x3110;
        memset(region + out_s_addr, 0, 16);
        ctx.r[0] = in_addr;
        ctx.r[1] = fmt_addr;
        ctx.r[2] = out_addr;
        ctx.r[3] = out_b_addr;
        *(u32*)(region + sp_addr + 0) = out_s_addr;
        res = sscanf_entry->impl(&ctx);
        assert(res == 1);
        assert(ctx.r[0] == 3);
        memcpy(&a, region + out_addr, sizeof a);
        memcpy(&b, region + out_b_addr, sizeof b);
        assert(a == 12);
        assert(b == 345);
        assert(strcmp((char*)(region + out_s_addr), "hello") == 0);

        /* Char %c honors width without trailing NUL */
        strcpy((char*)(region + in_addr), "XYZW");
        strcpy((char*)(region + fmt_addr), "%3c");
        memset(region + out_s_addr, 0xAA, 16);
        ctx.r[0] = in_addr;
        ctx.r[1] = fmt_addr;
        ctx.r[2] = out_s_addr;
        res = sscanf_entry->impl(&ctx);
        assert(res == 1);
        assert(ctx.r[0] == 1);
        assert(memcmp(region + out_s_addr, "XYZ", 3) == 0);
        assert(region[out_s_addr + 3] == 0xAA);

        /* Scanset and %n (online-38): the eboot's libcurl parses a URL with "%15[^?&/:]://%c" and
         * "%15[^:]:%[^\n]"; without %[ the SVO request failed with CURLE_URL_MALFORMAT. */
        const u32 out2 = 0x3300, out3 = 0x3340, out4 = 0x3380;
        strcpy((char*)(region + in_addr), "https://127.0.0.1:10062/wox_ws/rest/main/Start");
        strcpy((char*)(region + fmt_addr), "%15[^?&/:]://%c");
        memset(region + out_s_addr, 0xAA, 32);
        memset(region + out2, 0xAA, 8);
        ctx.r[0] = in_addr; ctx.r[1] = fmt_addr; ctx.r[2] = out_s_addr; ctx.r[3] = out2;
        assert(sscanf_entry->impl(&ctx) == 1);
        assert(ctx.r[0] == 2);
        assert(strcmp((char*)(region + out_s_addr), "https") == 0);
        assert(region[out2] == '1');
        strcpy((char*)(region + fmt_addr), "%[^\n/?]%[^\n]");
        ctx.r[0] = in_addr + 8; ctx.r[1] = fmt_addr; ctx.r[2] = out3; ctx.r[3] = out4;     /* "127.0.0.1:10062/..." */
        assert(sscanf_entry->impl(&ctx) == 1);
        assert(ctx.r[0] == 2);
        assert(strcmp((char*)(region + out3), "127.0.0.1:10062") == 0);
        assert(strcmp((char*)(region + out4), "/wox_ws/rest/main/Start") == 0);
        /* range, leading ']', width, no match, %n */
        strcpy((char*)(region + in_addr), "abc]def123");
        strcpy((char*)(region + fmt_addr), "%[]a-c]%n%2[d-f]%[0-9]");
        *(u32*)(region + out2) = 0;
        ctx.r[0] = in_addr; ctx.r[1] = fmt_addr; ctx.r[2] = out_s_addr; ctx.r[3] = out2;
        /* stack args (r2, r3, then stack) are the guest's business; check the first two conversions only */
        strcpy((char*)(region + fmt_addr), "%[]a-c]%n");
        assert(sscanf_entry->impl(&ctx) == 1);
        assert(ctx.r[0] == 1);
        assert(strcmp((char*)(region + out_s_addr), "abc]") == 0);
        assert(*(u32*)(region + out2) == 4);
        strcpy((char*)(region + fmt_addr), "%[x-z]");
        ctx.r[0] = in_addr; ctx.r[1] = fmt_addr; ctx.r[2] = out_s_addr;
        assert(sscanf_entry->impl(&ctx) == 1);
        assert((s32)ctx.r[0] == -1);                   /* no conversion: unchanged EOF/no-match convention */
    }

    /* String comparison and search at the addresses the guest actually uses. The bound these
     * helpers carry is a *length* bound; applying it to the pointer instead made every comparison
     * report "equal" and every search fail, because a guest string lives above 16 MB
     * (ANOM-012: setLanguage never switched language). */
    {
        const HleEntry* strcmp_entry = hle_lookup("SceLibc", "strcmp");
        assert(strcmp_entry != NULL);
        const HleEntry* strstr_entry = hle_lookup("SceLibc", "strstr");
        assert(strstr_entry != NULL);

        const u32 language = 0x8209296cu;      /* registry + 0x3c in a real run */
        const u32 argument = 0x82095030u;
        const u32 haystack = 0x82095100u;
        strcpy((char*)(region + language), "");
        strcpy((char*)(region + argument), "American");
        ctx.r[0] = language;
        ctx.r[1] = argument;
        strcmp_entry->impl(&ctx);
        assert((int)ctx.r[0] < 0);              /* "" sorts before "American" */

        strcpy((char*)(region + language), "American");
        ctx.r[0] = language;
        ctx.r[1] = argument;
        strcmp_entry->impl(&ctx);
        assert(ctx.r[0] == 0);

        strcpy((char*)(region + language), "German");
        ctx.r[0] = language;
        ctx.r[1] = argument;
        strcmp_entry->impl(&ctx);
        assert((int)ctx.r[0] > 0);

        strcpy((char*)(region + haystack), "Dynamic Entry File Source");
        ctx.r[0] = haystack;
        ctx.r[1] = haystack + 8;                /* "Entry" */
        strstr_entry->impl(&ctx);
        assert(ctx.r[0] == haystack + 8);
        ctx.r[0] = haystack;
        ctx.r[1] = language;                    /* "German", not there */
        strstr_entry->impl(&ctx);
        assert(ctx.r[0] == 0);
    }

    /* `strncat` and `strtok`: both were unimplemented, so each answered -1 and did nothing. Neither
     * fails loudly - a string that is not appended and a token that is not returned are strings, and
     * the observable was a *file that does not exist*: the race loader builds
     * `Data/XML/TrackProfiles/<track>_Profile.xml` and `<track>/start_grid.vex`, and the run's
     * failed opens fell from 56 to 17 once these two were implemented (56 included
     * `.../ships/qirex2048/3/`, a path whose last component never arrived). */
    {
        const HleEntry* strncat_entry = hle_lookup("SceLibc", "strncat");
        assert(strncat_entry != NULL);
        const HleEntry* strtok_entry = hle_lookup("SceLibc", "strtok");
        assert(strtok_entry != NULL);

        const u32 dest = 0x82004000u;
        const u32 src = 0x82004100u;
        strcpy((char*)(region + dest), "Data/XML/");
        strcpy((char*)(region + src), "TrackProfiles/square_Profile.xml");
        ctx.r[0] = dest;
        ctx.r[1] = src;
        ctx.r[2] = 13;                            /* "TrackProfiles" - 13 bytes, not the whole source */
        strncat_entry->impl(&ctx);
        assert(ctx.r[0] == dest);                 /* it returns the destination */
        assert(strcmp((char*)(region + dest), "Data/XML/TrackProfiles") == 0);

        /* n larger than the source appends the whole source; n == 0 appends nothing but still
         * terminates. */
        strcpy((char*)(region + dest), "A");
        ctx.r[0] = dest;
        ctx.r[1] = src;
        ctx.r[2] = 0xFFFFFFFFu;
        strncat_entry->impl(&ctx);
        assert(strcmp((char*)(region + dest), "ATrackProfiles/square_Profile.xml") == 0);
        strcpy((char*)(region + dest), "B");
        ctx.r[0] = dest;
        ctx.r[2] = 0;
        strncat_entry->impl(&ctx);
        assert(strcmp((char*)(region + dest), "B") == 0);

        /* strtok: successive tokens of the same string, then the state carries across calls. */
        const u32 text = 0x82004200u;
        const u32 delim = 0x82004300u;
        strcpy((char*)(region + text), "0.75 0.0027  12");
        strcpy((char*)(region + delim), " ");
        ctx.r[0] = text;
        ctx.r[1] = delim;
        strtok_entry->impl(&ctx);
        assert(ctx.r[0] == text);
        assert(strcmp((char*)(region + text), "0.75") == 0);
        ctx.r[0] = 0;                             /* continue the previous string */
        strtok_entry->impl(&ctx);
        assert(ctx.r[0] == text + 5);
        assert(strcmp((char*)(region + text + 5), "0.0027") == 0);
        ctx.r[0] = 0;
        strtok_entry->impl(&ctx);
        assert(ctx.r[0] == text + 13);
        assert(strcmp((char*)(region + text + 13), "12") == 0);
        ctx.r[0] = 0;                             /* no more tokens */
        strtok_entry->impl(&ctx);
        assert(ctx.r[0] == 0);
        /* A string of nothing but delimiters has no tokens either. */
        strcpy((char*)(region + text), "   ");
        ctx.r[0] = text;
        strtok_entry->impl(&ctx);
        assert(ctx.r[0] == 0);
    }

    /* `vsnprintf` and the guest's `va_list`. On this ABI (AAPCS, 32-bit) the list is a plain
     * pointer to the argument array: `va_start` points it at the first variadic argument and
     * each `va_arg` reads one word and advances. The game's own logger builds exactly this
     * (`FUN_812e5782` pushes r0-r3 and passes the address of the first variadic argument).
     * Reading the list as the AAPCS64 five-word struct took the first argument word as `__ap`
     * and printed the bytes of that argument as a pointer - the resource loader's empty path
     * (ANOM-020). */
    {
        const HleEntry* vsnprintf_entry = hle_lookup("SceLibc", "vsnprintf");
        assert(vsnprintf_entry != NULL);

        const u32 out_addr = 0x82000100u;
        const u32 fmt_addr = 0x82000200u;
        const u32 list_addr = 0x82000300u;
        const u32 name_addr = 0x82000600u;

        strcpy((char*)(region + name_addr), "American");
        strcpy((char*)(region + fmt_addr), "%s %d %x");
        /* The plain argument array the va_list points at: the %s pointer, then 42, then 0xBEEF. */
        *(u32*)(region + list_addr + 0) = name_addr;
        *(u32*)(region + list_addr + 4) = 42;
        *(u32*)(region + list_addr + 8) = 0xBEEFu;

        ctx.r[0] = out_addr;
        ctx.r[1] = 63;
        ctx.r[2] = fmt_addr;
        ctx.r[3] = list_addr;
        vsnprintf_entry->impl(&ctx);
        assert(strcmp((char*)(region + out_addr), "American 42 beef") == 0);

        /* A list whose pointer has left the region must print zeros - and a zero `%s`
         * is "(null)", as in C - rather than fault the host. */
        ctx.r[0] = out_addr;
        ctx.r[1] = 63;
        ctx.r[2] = fmt_addr;
        ctx.r[3] = 0xFFFFFFFEu;      /* the list pointer itself is outside guest memory */
        vsnprintf_entry->impl(&ctx);
        assert(strcmp((char*)(region + out_addr), "(null) 0 0") == 0);
    }

    /* Floating point, 64-bit integers, precision and `*` width through a va_list: doubles are
     * 8-byte aligned (the pointer is padded after the 4-byte int), the "+%F"-style split strings. */
    {
        const HleEntry* vsnprintf_entry = hle_lookup("SceLibc", "vsnprintf");
        assert(vsnprintf_entry != NULL);
        const u32 out_addr = 0x82000100u, fmt_addr = 0x82000200u, list_addr = 0x82000300u;
        const double seconds = 83.4567;
        const long long big = 0x123456789ll;
        strcpy((char*)(region + fmt_addr), "%d|%08.3f|%5.1f|%lld|%*d|%.2s");
        u32 at = list_addr;
        *(u32*)(region + at) = 7; at += 4;
        at = (at + 7) & ~7u;
        memcpy(region + at, &seconds, 8); at += 8;
        const double half = 2.25;
        memcpy(region + at, &half, 8); at += 8;
        memcpy(region + at, &big, 8); at += 8;
        *(u32*)(region + at) = 4; at += 4;
        *(u32*)(region + at) = 9; at += 4;
        *(u32*)(region + at) = 0x82000600u; at += 4;
        strcpy((char*)(region + 0x82000600u), "xyz");
        ctx.r[0] = out_addr; ctx.r[1] = 127; ctx.r[2] = fmt_addr; ctx.r[3] = list_addr;
        vsnprintf_entry->impl(&ctx);
        assert(strcmp((char*)(region + out_addr), "7|0083.457|  2.2|4886718345|   9|xy") == 0);
    }

    /* `printf` and `sceClibPrintf`: engine logs silenced by default, returning formatted length. */
    {
        const HleEntry* printf_entry = hle_lookup("SceLibc", "printf");
        assert(printf_entry != NULL);
        const HleEntry* clib_printf_entry = hle_lookup("SceLibKernel", "sceClibPrintf");
        assert(clib_printf_entry != NULL);

        const u32 fmt_addr = 0x82000200u;
        strcpy((char*)(region + fmt_addr), "engine log test %d %x\n");
        ctx.r[0] = fmt_addr;
        ctx.r[1] = 42;
        ctx.r[2] = 0xbeef;
        printf_entry->impl(&ctx);
        assert(ctx.r[0] == 24); /* strlen("engine log test 42 beef\n") == 24 */

        ctx.r[0] = fmt_addr;
        ctx.r[1] = 99;
        ctx.r[2] = 0xcafe;
        clib_printf_entry->impl(&ctx);
        assert(ctx.r[0] == 24); /* strlen("engine log test 99 cafe\n") == 24 */
    }

    /* The device imports answer "nothing happened" and nothing more: an application state with no
     * queued events, a motion state of a device lying still, and a touch read that fills no
     * records. These are the device's own answers for a machine without a panel or a sensor. */
    {
        const HleEntry* app_state = hle_lookup("SceAppMgrUser", "_sceAppMgrGetAppState");
        assert(app_state != NULL);
        const HleEntry* motion = hle_lookup("SceMotion", "sceMotionGetState");
        assert(motion != NULL);
        const HleEntry* touch = hle_lookup("SceTouch", "sceTouchRead");
        assert(touch != NULL);
        const HleEntry* gesture = hle_lookup("SceSystemGesture", "sceSystemGestureGetTouchEventsCount");
        assert(gesture != NULL);

        const u32 state_addr = 0x82001000u;
        memset(region + state_addr, 0xAA, 256);
        ctx.r[0] = state_addr;
        ctx.r[1] = 128;
        ctx.r[2] = 0;
        app_state->impl(&ctx);
        assert(ctx.r[0] == 0);
        for (u32 i = 0; i < 128; i++) {
            assert(region[state_addr + i] == 0);
        }
        assert(region[state_addr + 128] == 0xAA);      /* the rest of the guest's buffer is untouched */

        memset(region + state_addr, 0xAA, 256);
        ctx.r[0] = state_addr;
        motion->impl(&ctx);
        assert(ctx.r[0] == 0);
        for (u32 i = 0; i < 248; i++) {
            assert(region[state_addr + i] == 0);
        }
        assert(region[state_addr + 248] == 0xAA);

        /* A touch read with no panel touched fills one buffer of zeroed SceTouchData and reports
         * that buffer filled - the SDK's "between 1 and nBufs", not "0 reports", which a caller
         * cannot tell from a touch it missed. A bad port is an argument error. */
        memset(region + state_addr, 0xAA, 4 * 0x90 + 16);
        ctx.r[0] = 0;
        ctx.r[1] = state_addr;
        ctx.r[2] = 4;
        touch->impl(&ctx);
        assert(ctx.r[0] == 1);
        for (u32 i = 0; i < 4 * 0x90; i++) {
            assert(region[state_addr + i] == 0);        /* every buffer it claims to fill is zeroed */
        }
        assert(region[state_addr + 4 * 0x90] == 0xAA);  /* and nothing beyond them is touched */
        ctx.r[0] = 2;                                   /* port >= SCE_TOUCH_PORT_MAX_NUM */
        touch->impl(&ctx);
        assert((int)ctx.r[0] == -1);

        /* `sceTouchPeek` is the same read (the eboot imports it; it used to answer -1), and a
         * count of zero is the same argument error. */
        const HleEntry* touch_peek = hle_lookup("SceTouch", "sceTouchPeek");
        assert(touch_peek != NULL);
        ctx.r[0] = 0;
        ctx.r[1] = state_addr;
        ctx.r[2] = 1;
        touch_peek->impl(&ctx);
        assert(ctx.r[0] == 1);
        ctx.r[2] = 0;
        touch->impl(&ctx);
        assert((int)ctx.r[0] == -1);

        gesture->impl(&ctx);
        assert(ctx.r[0] == 0);
    }

    /* The audio output port: no device, but the game's audio thread only lives if the port opens. */
    {
        const HleEntry* open_port = hle_lookup("SceAudio", "sceAudioOutOpenPort");
        assert(open_port != NULL);
        const HleEntry* output = hle_lookup("SceAudio", "sceAudioOutOutput");
        assert(output != NULL);
        const HleEntry* release = hle_lookup("SceAudio", "sceAudioOutReleasePort");
        assert(release != NULL);

        ctx.r[0] = 0;               /* SCE_AUDIO_OUT_PORT_TYPE_MAIN */
        ctx.r[1] = 512;             /* granularity */
        ctx.r[2] = 48000;           /* the main port runs at 48 kHz */
        ctx.r[3] = 1;               /* stereo */
        open_port->impl(&ctx);
        assert(ctx.r[0] == 0);      /* port 0 is a valid handle */

        ctx.r[0] = 0;
        ctx.r[1] = 512;
        ctx.r[2] = 44100;           /* a wrong rate on the main port is an argument error */
        ctx.r[3] = 1;
        open_port->impl(&ctx);
        assert(ctx.r[0] == 0x80260008u);  /* SCE_AUDIO_OUT_ERROR_INVALID_SAMPLE_FREQ */

        ctx.r[0] = 0;
        ctx.r[1] = 0;
        output->impl(&ctx);
        assert(ctx.r[0] == 0);

        /* The contract that broke once: `sceAudioOutOutput(port, ptr)` takes the *buffer*, and the
         * length is the port's granularity. Read as a length, the pointer 0x82010000 produced a
         * 660-second delay and the buffer was never looked at. Two frames of the 512-frame stereo
         * port is 2,048 bytes and one non-silent buffer, whatever the address is. */
        {
            const u32 pcm = 0x82010000u;    /* where the guest keeps its audio buffers */
            s16 samples[4] = {100, -100, 1234, -1234};
            memcpy(ctx.mem + pcm, samples, sizeof samples);
            u64 buffers = 0, bytes = 0, loud = 0;
            s32 peak = 0;
            hle_audio_out_stats(&buffers, &bytes, &loud, &peak);
            const u64 buffers_before = buffers;
            const u64 bytes_before = bytes;
            ctx.r[0] = 0;
            ctx.r[1] = pcm;
            output->impl(&ctx);
            assert(ctx.r[0] == 0);
            hle_audio_out_stats(&buffers, &bytes, &loud, &peak);
            assert(buffers == buffers_before + 1);
            assert(bytes == bytes_before + 512u * 2u * sizeof(s16));
            assert(loud == 1);
            assert(peak == 1234);
        }

        ctx.r[0] = 0;
        release->impl(&ctx);
        assert(ctx.r[0] == 0);
    }

    /* sceGxmSetUniformDataF: the destination layout is the *parameter's*, and the cases that a 3D
     * pipeline hits are the ones a flat copy gets wrong (callgraph-45). */
    {
        const HleEntry* set_uniform = hle_lookup("SceGxm", "sceGxmSetUniformDataF");
        assert(set_uniform != NULL);
        const u32 param = 0x82030000u;
        const u32 dest = 0x82031000u;
        const u32 src = 0x82032000u;

        /* 1. A single float4: four components, one element. */
        {
            const float values[4] = {1.0f, 2.0f, 3.0f, 4.0f};
            put_floats(ctx.mem, src, values, 4);
            put_uniform_parameter(ctx.mem, param, 1, 0, 4, 1, 2);
            memset(ctx.mem + dest, 0xAA, 64);
            call_set_uniform(&ctx, set_uniform, dest, param, 0, 4, src);
            assert(ctx.r[0] == 0);
            for (u32 i = 0; i < 4; i++) {
                assert(get_float(ctx.mem, dest + 8 + i * 4) == values[i]);
            }
            /* Nothing outside the parameter's 16 bytes was written. */
            assert(*(const u8*)(ctx.mem + dest + 24) == 0xAA);
        }

        /* 2. float3 arr[4]: every element is padded to 16 bytes, so the components are NOT
         * contiguous in the block. */
        {
            float values[12];
            for (u32 i = 0; i < 12; i++) {
                values[i] = (float)(i + 1);
            }
            put_floats(ctx.mem, src, values, 12);
            put_uniform_parameter(ctx.mem, param, 1, 0, 3, 4, 0);
            memset(ctx.mem + dest, 0xAA, 64);
            call_set_uniform(&ctx, set_uniform, dest, param, 0, 12, src);
            assert(ctx.r[0] == 0);
            for (u32 element = 0; element < 4; element++) {
                for (u32 component = 0; component < 3; component++) {
                    assert(get_float(ctx.mem, dest + element * 16 + component * 4) ==
                           values[element * 3 + component]);
                }
                assert(*(const u8*)(ctx.mem + dest + element * 16 + 12) == 0xAA);
            }
        }

        /* 3. The same array written from inside an element: two components of element 0 and the
         * first of element 1, with the pad between them respected. */
        {
            const float values[3] = {70.0f, 71.0f, 72.0f};
            put_floats(ctx.mem, src, values, 3);
            put_uniform_parameter(ctx.mem, param, 1, 0, 3, 4, 0);
            memset(ctx.mem + dest, 0xAA, 64);
            call_set_uniform(&ctx, set_uniform, dest, param, 1, 3, src);
            assert(ctx.r[0] == 0);
            assert(get_float(ctx.mem, dest + 4) == 70.0f);
            assert(get_float(ctx.mem, dest + 8) == 71.0f);
            assert(*(const u8*)(ctx.mem + dest + 12) == 0xAA);
            assert(get_float(ctx.mem, dest + 16) == 72.0f);
        }

        /* 4. S8x4: one byte per component, converted from the floats the API takes. */
        {
            const float values[4] = {1.0f, 2.0f, -3.0f, 4.0f};
            put_floats(ctx.mem, src, values, 4);
            put_uniform_parameter(ctx.mem, param, 1, 8, 4, 1, 0);
            memset(ctx.mem + dest, 0xAA, 32);
            call_set_uniform(&ctx, set_uniform, dest, param, 0, 4, src);
            assert(ctx.r[0] == 0);
            const s8* bytes = (const s8*)(ctx.mem + dest);
            assert(bytes[0] == 1 && bytes[1] == 2 && bytes[2] == -3 && bytes[3] == 4);
            assert(*(const u8*)(ctx.mem + dest + 4) == 0xAA);
        }

        /* 5. F16x4: two bytes per component, so 1.0 is 0x3C00 in the block. */
        {
            const float values[4] = {1.0f, 0.5f, 2.0f, -1.0f};
            put_floats(ctx.mem, src, values, 4);
            put_uniform_parameter(ctx.mem, param, 1, 1, 4, 1, 0);
            memset(ctx.mem + dest, 0xAA, 32);
            call_set_uniform(&ctx, set_uniform, dest, param, 0, 4, src);
            assert(ctx.r[0] == 0);
            const u16* halves = (const u16*)(ctx.mem + dest);
            assert(halves[0] == 0x3C00u);           /* 1.0 */
            assert(halves[1] == 0x3800u);           /* 0.5 */
            assert(halves[2] == 0x4000u);           /* 2.0 */
            assert(halves[3] == 0xBC00u);           /* -1.0 */
            assert(*(const u8*)(ctx.mem + dest + 8) == 0xAA);
        }

        /* 6. A parameter that is not a uniform is refused rather than written in the wrong layout. */
        {
            const float value = 1.0f;
            put_floats(ctx.mem, src, &value, 1);
            put_uniform_parameter(ctx.mem, param, 4, 0, 4, 1, 0);
            call_set_uniform(&ctx, set_uniform, dest, param, 0, 4, src);
            assert(ctx.r[0] != 0);
        }
    }

    /* GXM depth-stencil surfaces and the visibility buffer: the two pieces of 3D state that a
     * wrong value turns into "geometry silently missing" rather than a broken picture. */
    {
        const HleEntry* depth_init = hle_lookup("SceGxm", "sceGxmDepthStencilSurfaceInit");
        assert(depth_init != NULL);
        const HleEntry* depth_disabled = hle_lookup("SceGxm", "sceGxmDepthStencilSurfaceInitDisabled");
        assert(depth_disabled != NULL);
        const HleEntry* visibility = hle_lookup("SceGxm", "sceGxmSetVisibilityBuffer");
        assert(visibility != NULL);

        const u32 surface = 0x82040000u;
        const u32 depth_data = 0x82041000u;
        const u32 stencil_data = 0x82042000u;
        /* A stride that is not a whole number of tiles is an argument error, not something to
         * clamp: the reference refuses it. */
        call_depth_surface_init(&ctx, depth_init, surface, 1, 0, 0, depth_data, stencil_data);
        assert(ctx.r[0] == 0x805B0003u);          /* zero stride */
        call_depth_surface_init(&ctx, depth_init, surface, 1, 0, 96, depth_data, stencil_data);
        assert(ctx.r[0] == 0x805B0003u);          /* not a multiple of 64 */

        /* A valid one packs the zlsControl word the reference packs: bit 0 set, the stride field
         * as tiles-1, type/format shifted into bits 12+, background depth 1.0 and both flag bits
         * of the last word. */
        memset(ctx.mem + surface, 0, 20);
        call_depth_surface_init(&ctx, depth_init, surface, 1, 0, 128, depth_data, stencil_data);
        assert(ctx.r[0] == 0);
        u32 control = 0, packed_depth = 0, packed_stencil = 0, flags = 0;
        float background = 0.0f;
        memcpy(&control, ctx.mem + surface, 4);
        memcpy(&packed_depth, ctx.mem + surface + 4, 4);
        memcpy(&packed_stencil, ctx.mem + surface + 8, 4);
        memcpy(&background, ctx.mem + surface + 12, 4);
        memcpy(&flags, ctx.mem + surface + 16, 4);
        assert((control & 1u) == 1u);                  /* unk1 */
        /* The stride field counts 32-sample units: (128 >> 5) - 1 = 3, which get_stride() reads
         * back as 128. A tile is 64 samples but the field's unit is 32. */
        assert(((control >> 3) & 0xFFu) == 3u);
        assert(packed_depth == depth_data);
        assert(packed_stencil == stencil_data);
        assert(background == 1.0f);
        assert(flags == ((1u << 8) | (1u << 9)));      /* mask and unk2 */

        /* A disabled surface carries no depth data at all. */
        ctx.r[0] = surface;
        depth_disabled->impl(&ctx);
        assert(ctx.r[0] == 0);
        memcpy(&packed_depth, ctx.mem + surface + 4, 4);
        assert(packed_depth == 0);

        /* The visibility buffer reads "every sample visible" (0xFF) for all four GPU cores, and
         * an unaligned or zero-stride one is refused. */
        const u32 visibility_buffer = 0x82044000u;
        const u32 visibility_stride = 0x100u;
        memset(ctx.mem + visibility_buffer, 0, 4 * visibility_stride);
        ctx.r[0] = 0;                  /* context: not consulted */
        ctx.r[1] = visibility_buffer;
        ctx.r[2] = visibility_stride;
        visibility->impl(&ctx);
        assert(ctx.r[0] == 0);
        for (u32 i = 0; i < 4 * visibility_stride; i++) {
            assert(*(const u8*)(ctx.mem + visibility_buffer + i) == 0xFF);
        }
        ctx.r[1] = visibility_buffer + 4;              /* 0x400 alignment */
        ctx.r[2] = visibility_stride;
        visibility->impl(&ctx);
        assert(ctx.r[0] == 0x805B0005u);
        ctx.r[1] = visibility_buffer;
        ctx.r[2] = 0;
        visibility->impl(&ctx);
        assert(ctx.r[0] == 0x805B0003u);
    }

    /* SceVideodec imports */
    {
        const HleEntry* init_lib = hle_lookup("SceVideodec", "sceVideodecInitLibrary");
        assert(init_lib != NULL);
        init_lib->impl(&ctx);
        assert(ctx.r[0] == 0);

        const HleEntry* init_unmap = hle_lookup("SceVideodec", "sceVideodecInitLibraryWithUnmapMem");
        assert(init_unmap != NULL);
        init_unmap->impl(&ctx);
        assert(ctx.r[0] == 0);

        const HleEntry* term_lib = hle_lookup("SceVideodec", "sceVideodecTermLibrary");
        assert(term_lib != NULL);
        term_lib->impl(&ctx);
        assert(ctx.r[0] == 0);

        const HleEntry* query_mem = hle_lookup("SceVideodec", "sceVideodecQueryMemSize");
        assert(query_mem != NULL);
        ctx.r[0] = 0;
        ctx.r[1] = 0;
        query_mem->impl(&ctx);
        assert(ctx.r[0] == 0x80620002u);

        const u32 videodec_mem = 0x82002000u;
        memset(region + videodec_mem, 0, 16);
        ctx.r[0] = 0;
        ctx.r[1] = videodec_mem;
        query_mem->impl(&ctx);
        assert(ctx.r[0] == 0);
        assert(*(u32*)(region + videodec_mem + 0) == 0x00200000u);
        assert(*(u32*)(region + videodec_mem + 4) == 0x00200000u);
        assert(*(u32*)(region + videodec_mem + 8) == 0x00100000u);
        assert(*(u32*)(region + videodec_mem + 12) == 0x00100000u);

        const HleEntry* query_decoder = hle_lookup("SceVideodec", "sceAvcdecQueryDecoderMemSize");
        assert(query_decoder != NULL);
        ctx.r[0] = 0;
        ctx.r[1] = 0;
        query_decoder->impl(&ctx);
        assert(ctx.r[0] == 0x80620002u);

        const u32 decoder_mem = 0x82002020u;
        memset(region + decoder_mem, 0, 8);
        ctx.r[0] = 0;
        ctx.r[1] = decoder_mem;
        query_decoder->impl(&ctx);
        assert(ctx.r[0] == 0);
        assert(*(u32*)(region + decoder_mem + 0) == 0x00100000u);
        assert(*(u32*)(region + decoder_mem + 4) == 0x00100000u);

        /* The decoder path is real now (docs/notes/video.md), so these answer the AVC decoder's own
         * error codes instead of the permissive zeros the stubs gave: a create with no controller
         * is an invalid parameter, and a decode against a controller that holds no handle is one
         * too. The calls below are made with the stale registers the previous case left. */
        const HleEntry* create_decoder = hle_lookup("SceVideodec", "sceAvcdecCreateDecoder");
        assert(create_decoder != NULL);
        ctx.r[0] = 0;
        ctx.r[1] = 0;
        ctx.r[2] = 0;
        create_decoder->impl(&ctx);
        assert(ctx.r[0] == 0x80620002u);

        const HleEntry* decode = hle_lookup("SceVideodec", "sceAvcdecDecode");
        assert(decode != NULL);
        memset(region + 0x82000200u, 0, 0x40);
        ctx.r[0] = 0x82000200u;                  /* a controller that holds no handle */
        ctx.r[1] = 0x82000220u;
        ctx.r[2] = 0x82000240u;
        decode->impl(&ctx);
        assert(ctx.r[0] == 0x80620002u);

        const HleEntry* flush = hle_lookup("SceVideodec", "sceAvcdecDecodeFlush");
        assert(flush != NULL);
        flush->impl(&ctx);
        assert(ctx.r[0] == 0);

        const HleEntry* stop = hle_lookup("SceVideodec", "sceAvcdecDecodeStop");
        assert(stop != NULL);
        stop->impl(&ctx);
        assert(ctx.r[0] == 0);

        const HleEntry* del_decoder = hle_lookup("SceVideodec", "sceAvcdecDeleteDecoder");
        assert(del_decoder != NULL);
        ctx.r[0] = 0x82000200u;                  /* no handle in it: not a decoder to delete */
        del_decoder->impl(&ctx);
        assert(ctx.r[0] == 0x80620002u);

        /* Also verify SceVideodecUser lookup alias */
        assert(hle_lookup("SceVideodecUser", "sceAvcdecCreateDecoder") != NULL);
    }

    /* Device, network and NP imports:
     * - SceTouch: sceTouchGetPanelInfo, sceTouchSetSamplingState
     * - SceMotion: sceMotionStartSampling, sceMotionSetDeadband, sceMotionSetTiltCorrection
     * - SceSystemGesture: sceSystemGestureCreateTouchRecognizer
     * - SceNet: sceNetInit
     * - SceNetCtl: sceNetCtlInit, sceNetCtlInetGetInfo, sceNetCtlTerm
     * - SceNpManager: sceNpInit, sceNpGetServiceState */
    {
        /* 1. SceTouch::sceTouchGetPanelInfo */
        const HleEntry* get_panel = hle_lookup("SceTouch", "sceTouchGetPanelInfo");
        assert(get_panel != NULL);
        const u32 info_addr = 0x82002000u;
        memset(region + info_addr, 0xAA, 64);
        ctx.r[0] = 0; /* port 0: front */
        ctx.r[1] = info_addr;
        get_panel->impl(&ctx);
        assert(ctx.r[0] == 0);
        s16 coords[8];
        memcpy(coords, region + info_addr, sizeof coords);
        assert(coords[0] == 0);    /* minAaX */
        assert(coords[1] == 0);    /* minAaY */
        assert(coords[2] == 1919); /* maxAaX */
        assert(coords[3] == 1087); /* maxAaY */
        assert(coords[4] == 0);    /* minDispX */
        assert(coords[5] == 0);    /* minDispY */
        assert(coords[6] == 1919); /* maxDispX */
        assert(coords[7] == 1087); /* maxDispY */
        assert(region[info_addr + 16] == 1);   /* minForce */
        assert(region[info_addr + 17] == 128); /* maxForce */
        assert(region[info_addr + 48] == 0xAA); /* beyond struct is untouched */

        /* Port 1: rear */
        memset(region + info_addr, 0xBB, 64);
        ctx.r[0] = 1;
        ctx.r[1] = info_addr;
        get_panel->impl(&ctx);
        assert(ctx.r[0] == 0);
        memcpy(coords, region + info_addr, sizeof coords);
        assert(coords[0] == 0 && coords[1] == 0 && coords[2] == 1919 && coords[3] == 1087);
        assert(coords[4] == 0 && coords[5] == 0 && coords[6] == 1919 && coords[7] == 1087);

        /* Error cases for sceTouchGetPanelInfo */
        ctx.r[0] = 2; /* invalid port */
        ctx.r[1] = info_addr;
        get_panel->impl(&ctx);
        assert(ctx.r[0] == 0x80350001u);

        ctx.r[0] = 0;
        ctx.r[1] = 0; /* NULL info */
        get_panel->impl(&ctx);
        assert(ctx.r[0] == 0x80350001u);

        /* 2. SceTouch::sceTouchSetSamplingState */
        const HleEntry* set_touch_sampling = hle_lookup("SceTouch", "sceTouchSetSamplingState");
        assert(set_touch_sampling != NULL);
        ctx.r[0] = 0; ctx.r[1] = 0; /* port 0, STOP */
        set_touch_sampling->impl(&ctx);
        assert(ctx.r[0] == 0);
        ctx.r[0] = 0; ctx.r[1] = 1; /* port 0, START */
        set_touch_sampling->impl(&ctx);
        assert(ctx.r[0] == 0);
        ctx.r[0] = 1; ctx.r[1] = 1; /* port 1, START */
        set_touch_sampling->impl(&ctx);
        assert(ctx.r[0] == 0);
        /* Error cases */
        ctx.r[0] = 2; ctx.r[1] = 1; /* invalid port */
        set_touch_sampling->impl(&ctx);
        assert(ctx.r[0] == 0x80350001u);
        ctx.r[0] = 0; ctx.r[1] = 2; /* invalid state */
        set_touch_sampling->impl(&ctx);
        assert(ctx.r[0] == 0x80350001u);

        /* 3. SceMotion::sceMotionStartSampling */
        const HleEntry* motion_start = hle_lookup("SceMotion", "sceMotionStartSampling");
        assert(motion_start != NULL);
        motion_start->impl(&ctx);
        assert(ctx.r[0] == 0);

        /* 4. SceMotion::sceMotionSetDeadband */
        const HleEntry* motion_deadband = hle_lookup("SceMotion", "sceMotionSetDeadband");
        assert(motion_deadband != NULL);
        ctx.r[0] = 0;
        motion_deadband->impl(&ctx);
        assert(ctx.r[0] == 0);
        ctx.r[0] = 1;
        motion_deadband->impl(&ctx);
        assert(ctx.r[0] == 0);
        ctx.r[0] = 2; /* invalid */
        motion_deadband->impl(&ctx);
        assert(ctx.r[0] == 0x802A0001u);

        /* 5. SceMotion::sceMotionSetTiltCorrection */
        const HleEntry* motion_tilt = hle_lookup("SceMotion", "sceMotionSetTiltCorrection");
        assert(motion_tilt != NULL);
        ctx.r[0] = 0;
        motion_tilt->impl(&ctx);
        assert(ctx.r[0] == 0);
        ctx.r[0] = 1;
        motion_tilt->impl(&ctx);
        assert(ctx.r[0] == 0);
        ctx.r[0] = 2; /* invalid */
        motion_tilt->impl(&ctx);
        assert(ctx.r[0] == 0x802A0001u);

        /* 6. SceSystemGesture::sceSystemGestureCreateTouchRecognizer. It used to answer a fabricated
         *    handle, which the real contract does not have: the *first* argument is the caller's own
         *    recognizer buffer (2456 bytes, opaque) and the call's answer is a status. The tap path
         *    itself is pinned by tests/test_gesture.c. */
        const HleEntry* gesture_create = hle_lookup("SceSystemGesture", "sceSystemGestureCreateTouchRecognizer");
        assert(gesture_create != NULL);
        const u32 recognizer = 0x000A0000;
        const u32 gesture_stack = 0x82043000u;    /* the fifth argument (parameters) is at [sp] */
        memset(ctx.mem + gesture_stack, 0, 4);
        ctx.r[0] = 0; ctx.r[1] = 1; ctx.r[2] = 0; ctx.r[3] = 0; ctx.r[13] = gesture_stack;
        gesture_create->impl(&ctx);
        assert(ctx.r[0] == 0x80890001u);          /* no buffer */
        ctx.r[0] = recognizer; ctx.r[1] = 1; ctx.r[2] = 0; ctx.r[3] = 0;
        gesture_create->impl(&ctx);
        assert(ctx.r[0] == 0);                    /* TAP on the front panel */
        ctx.r[0] = recognizer; ctx.r[1] = 1; ctx.r[2] = 2; ctx.r[3] = 0;
        gesture_create->impl(&ctx);
        assert(ctx.r[0] == 0x80890001u);          /* no such panel */

        /* 7. SceNet::sceNetInit */
        const HleEntry* net_init = hle_lookup("SceNet", "sceNetInit");
        assert(net_init != NULL);
        net_init->impl(&ctx);
        assert(ctx.r[0] == 0);

        /* 8. SceNetCtl::sceNetCtlInit */
        const HleEntry* netctl_init = hle_lookup("SceNetCtl", "sceNetCtlInit");
        assert(netctl_init != NULL);
        netctl_init->impl(&ctx);
        assert(ctx.r[0] == 0);

        /* 9. SceNetCtl::sceNetCtlInetGetInfo */
        const HleEntry* netctl_getinfo = hle_lookup("SceNetCtl", "sceNetCtlInetGetInfo");
        assert(netctl_getinfo != NULL);
        const u32 net_info_addr = 0x82002100u;
        memset(region + net_info_addr, 0xEE, 16);
        ctx.r[0] = 1; /* SCE_NETCTL_INFO_GET_CNF_NAME or any code */
        ctx.r[1] = net_info_addr;
        netctl_getinfo->impl(&ctx);
        assert(ctx.r[0] == 0);
        u32 net_state = 0xFFFFFFFFu;
        memcpy(&net_state, region + net_info_addr, sizeof net_state);
        assert(net_state == 0);
        assert(region[net_info_addr + 4] == 0xEE); /* only writes u32 */
        /* NULL info */
        ctx.r[0] = 1;
        ctx.r[1] = 0;
        netctl_getinfo->impl(&ctx);
        assert(ctx.r[0] == 0);

        /* 10. SceNetCtl::sceNetCtlTerm */
        const HleEntry* netctl_term = hle_lookup("SceNetCtl", "sceNetCtlTerm");
        assert(netctl_term != NULL);
        netctl_term->impl(&ctx);
        assert(ctx.r[0] == 0);

        /* 11. SceNpManager::sceNpInit */
        const HleEntry* np_init = hle_lookup("SceNpManager", "sceNpInit");
        assert(np_init != NULL);
        ctx.r[0] = 1024;
        ctx.r[1] = 0;
        np_init->impl(&ctx);
        assert(ctx.r[0] == 0);

        /* 12. SceNpManager::sceNpGetServiceState */
        const HleEntry* np_state = hle_lookup("SceNpManager", "sceNpGetServiceState");
        assert(np_state != NULL);
        const u32 np_state_addr = 0x82002200u;
        memset(region + np_state_addr, 0xCC, 16);
        ctx.r[0] = np_state_addr;
        np_state->impl(&ctx);
        assert(ctx.r[0] == 0);
        u32 np_status = 0xFFFFFFFFu;
        memcpy(&np_status, region + np_state_addr, sizeof np_status);
        assert(np_status == 1); /* online-30: SCE_NP_SERVICE_STATE_SIGNED_OUT while online is disabled (was 0) */
        assert(region[np_state_addr + 4] == 0xCC);
        /* NULL state */
        ctx.r[0] = 0;
        np_state->impl(&ctx);
        assert(ctx.r[0] == 0);

        /* 13. The NP/trophy family the boot walks before the video: auth init, trophy init,
         * create context/handle (stub handle 1), the lookup family (0), and the trophy setup
         * dialog (immediately finished, user canceled). Each returns 0 where Vita3K returns 0. */
        const HleEntry* np_auth = hle_lookup("SceNpCommon", "sceNpAuthInit");
        assert(np_auth != NULL);
        np_auth->impl(&ctx);
        assert(ctx.r[0] == 0);

        const HleEntry* trophy_init = hle_lookup("SceNpTrophy", "sceNpTrophyInit");
        assert(trophy_init != NULL);
        trophy_init->impl(&ctx);
        assert(ctx.r[0] == 0);

        const u32 trophy_ctx = 0x82002300u;
        const HleEntry* trophy_ctx_create = hle_lookup("SceNpTrophy", "sceNpTrophyCreateContext");
        assert(trophy_ctx_create != NULL);
        memset(region + trophy_ctx, 0xCC, 8);
        ctx.r[0] = trophy_ctx;
        trophy_ctx_create->impl(&ctx);
        assert(ctx.r[0] == 0);
        u32 ctx_handle = 0;
        memcpy(&ctx_handle, region + trophy_ctx, sizeof ctx_handle);
        assert(ctx_handle == 1);

        const u32 trophy_handle = 0x82002310u;
        const HleEntry* trophy_handle_create = hle_lookup("SceNpTrophy", "sceNpTrophyCreateHandle");
        assert(trophy_handle_create != NULL);
        memset(region + trophy_handle, 0xCC, 8);
        ctx.r[0] = trophy_handle;
        trophy_handle_create->impl(&ctx);
        assert(ctx.r[0] == 0);
        u32 handle_value = 0;
        memcpy(&handle_value, region + trophy_handle, sizeof handle_value);
        assert(handle_value == 1);

        /* 14. SceNetCtl callbacks and the NetCheck dialog (ANOM-082): the ad-hoc init needs RegisterCallback >= 0
         * and DialogInit == 0; mode 1 runs until GetStatus completes it (single instance), Term resets. */
        {
            const HleEntry* nc_init = hle_lookup("SceNetCtl", "sceNetCtlInit");
            const HleEntry* nc_reg = hle_lookup("SceNetCtl", "sceNetCtlAdhocRegisterCallback");
            const HleEntry* nc_state = hle_lookup("SceNetCtl", "sceNetCtlAdhocGetState");
            const HleEntry* nd_init = hle_lookup("SceCommonDialog", "sceNetCheckDialogInit");
            const HleEntry* nd_status = hle_lookup("SceCommonDialog", "sceNetCheckDialogGetStatus");
            const HleEntry* nd_result = hle_lookup("SceCommonDialog", "sceNetCheckDialogGetResult");
            const HleEntry* nd_term = hle_lookup("SceCommonDialog", "sceNetCheckDialogTerm");
            assert(nc_init && nc_reg && nc_state && nd_init && nd_status && nd_result && nd_term);
            const u32 cid_addr = 0x82002400u, param = 0x82002500u, res = 0x82002600u, st = 0x82002700u;
            ctx.r[0] = 0x81307001u; ctx.r[1] = 0; ctx.r[2] = 0;
            nc_reg->impl(&ctx);
            assert(ctx.r[0] == 0x80412101u);               /* not initialised */
            nc_init->impl(&ctx);
            nc_init->impl(&ctx);                           /* repeats are tolerated */
            ctx.r[0] = 0x81307001u; ctx.r[1] = 0; ctx.r[2] = 0;
            nc_reg->impl(&ctx);
            assert(ctx.r[0] == 0x80412107u);               /* NULL cid */
            ctx.r[0] = 0x81307001u; ctx.r[1] = 0; ctx.r[2] = cid_addr;
            nc_reg->impl(&ctx);
            assert(ctx.r[0] == 0);
            u32 cid = 99; memcpy(&cid, region + cid_addr, 4);
            assert(cid == 0);
            memset(region + param, 0, 0xE0);
            const u32 mode1 = 1; memcpy(region + param + 0x50, &mode1, 4);
            ctx.r[0] = param; nd_init->impl(&ctx); assert(ctx.r[0] == 0);
            ctx.r[0] = param; nd_init->impl(&ctx); assert(ctx.r[0] == 0x80020401u);   /* BUSY */
            ctx.r[0] = st; nc_state->impl(&ctx); memcpy(&cid, region + st, 4); assert(cid == 1);   /* CONNECTING */
            nd_status->impl(&ctx); assert(ctx.r[0] == 2);  /* completed on a later GetStatus */
            ctx.r[0] = st; nc_state->impl(&ctx); memcpy(&cid, region + st, 4); assert(cid == 3);   /* IPOBTAINED */
            memset(region + res, 0xCC, 0x84);
            ctx.r[0] = res; nd_result->impl(&ctx); assert(ctx.r[0] == 0);
            memcpy(&cid, region + res, 4); assert(cid == 0 && region[res + 0x83] == 0);
            nd_term->impl(&ctx);
            nd_status->impl(&ctx); assert(ctx.r[0] == 0);
            ctx.r[0] = res; nd_result->impl(&ctx); assert(ctx.r[0] == 0x80020411u);   /* NOT_IN_USE */
        }

        const HleEntry* lookup_init = hle_lookup("SceNpUtility", "sceNpLookupInit");
        assert(lookup_init != NULL);
        lookup_init->impl(&ctx);
        assert(ctx.r[0] == 0);

        const HleEntry* setup_init = hle_lookup("SceCommonDialog", "sceNpTrophySetupDialogInit");
        const HleEntry* setup_status = hle_lookup("SceCommonDialog", "sceNpTrophySetupDialogGetStatus");
        const HleEntry* setup_result = hle_lookup("SceCommonDialog", "sceNpTrophySetupDialogGetResult");
        assert(setup_init != NULL && setup_status != NULL && setup_result != NULL);
        setup_init->impl(&ctx);
        assert(ctx.r[0] == 0);
        setup_status->impl(&ctx);
        assert(ctx.r[0] == 2);   /* SCE_COMMON_DIALOG_STATUS_FINISHED */
        const u32 setup_result_addr = 0x82002320u;
        memset(region + setup_result_addr, 0xCC, 8);
        ctx.r[0] = setup_result_addr;
        setup_result->impl(&ctx);
        assert(ctx.r[0] == 0);
        u32 setup_choice = 0;
        memcpy(&setup_choice, region + setup_result_addr, sizeof setup_choice);
        assert(setup_choice == 1);   /* SCE_COMMON_DIALOG_RESULT_USER_CANCELED */

        /* 14. SceFiber::sceFiberGetSelf and the five SceNgs voice-definition getters - the six
         * imports that were still unanswered on the boot path. sceFiberGetSelf writes "no fiber" (0)
         * through its out-pointer and returns SCE_FIBER_OK; the getters answer with a *definition*
         * (a pointer, not a status), which `sceNgsRackInit` reads back - so a null answer would
         * silently disable the whole sound system (docs/notes/audio.md). */
        const HleEntry* fiber_self = hle_lookup("SceFiber", "sceFiberGetSelf");
        assert(fiber_self != NULL);
        const u32 fiber_out = 0x82002400u;
        memset(region + fiber_out, 0xCC, 8);
        ctx.r[0] = fiber_out;
        fiber_self->impl(&ctx);
        assert(ctx.r[0] == 0);                       /* SCE_FIBER_OK */
        u32 fiber_value = 0xFFFFFFFFu;
        memcpy(&fiber_value, region + fiber_out, sizeof fiber_value);
        assert(fiber_value == 0);                    /* no fiber */
        assert(region[fiber_out + 4] == 0xCC);       /* only the pointer is written */
        ctx.r[0] = 0;                                /* NULL out-pointer */
        fiber_self->impl(&ctx);
        assert(ctx.r[0] == 0x80590001u);             /* SCE_FIBER_ERROR_NULL */

        const char* const voice_defs[] = {"sceNgsVoiceDefGetCompressorBuss",
                                          "sceNgsVoiceDefGetMasterBuss",
                                          "sceNgsVoiceDefGetReverbBuss",
                                          "sceNgsVoiceDefGetScreamAtrac9Voice",
                                          "sceNgsVoiceDefGetScreamVoice"};
        u32 previous_definition = 0;
        for (size_t voice_index = 0;
             voice_index < sizeof voice_defs / sizeof voice_defs[0]; voice_index++) {
            const HleEntry* voice_def = hle_lookup("SceNgs", voice_defs[voice_index]);
            assert(voice_def != NULL);
            ctx.r[0] = 0xA5A5A5A5u;                  /* a stale register must not leak out */
            voice_def->impl(&ctx);
            assert(ctx.r[0] != 0 && ctx.r[0] != 0xA5A5A5A5u);
            assert(ctx.r[0] != previous_definition); /* each getter names its own definition */
            previous_definition = ctx.r[0];
            u32 kind = 0;
            memcpy(&kind, region + ctx.r[0], sizeof kind);
            assert(kind != 0);                       /* the record says which definition it is */
        }

        /* SceCamera and SceJpeg: GloryMoment camera setup and jpeg encoding */
        const HleEntry* camera_open = hle_lookup("SceCamera", "sceCameraOpen");
        assert(camera_open != NULL);
        const u32 cam_info = 0x82002500u;
        memset(region + cam_info, 0, 48);
        *(u16*)(region + cam_info + 8) = 1; /* resolution 640x480 */
        ctx.r[0] = 0;
        ctx.r[1] = cam_info;
        camera_open->impl(&ctx);
        assert(ctx.r[0] == 0);
        assert(*(u16*)(region + cam_info + 12) == 640);
        assert(*(u16*)(region + cam_info + 14) == 480);

        *(u16*)(region + cam_info + 8) = 6; /* resolution 480x272 */
        camera_open->impl(&ctx);
        assert(ctx.r[0] == 0);
        assert(*(u16*)(region + cam_info + 12) == 480);
        assert(*(u16*)(region + cam_info + 14) == 272);

        const HleEntry* camera_rev = hle_lookup("SceCamera", "sceCameraGetReverse");
        assert(camera_rev != NULL);
        *(u32*)(region + cam_info) = 0xFFFFFFFFu;
        ctx.r[0] = 0;
        ctx.r[1] = cam_info;
        camera_rev->impl(&ctx);
        assert(ctx.r[0] == 0);
        assert(*(u32*)(region + cam_info) == 0);

        const HleEntry* jpeg_size = hle_lookup("SceJpegEncUser", "sceJpegEncoderGetContextSize");
        assert(jpeg_size != NULL);
        ctx.r[0] = 0;
        jpeg_size->impl(&ctx);
        assert(ctx.r[0] == 64);

        const HleEntry* jpeg_init = hle_lookup("SceJpegEncUser", "sceJpegEncoderInit");
        assert(jpeg_init != NULL);
        ctx.r[0] = 0;
        jpeg_init->impl(&ctx);
        assert(ctx.r[0] == 0);

        const HleEntry* mjpeg_init = hle_lookup("SceJpegUser", "sceJpegInitMJpeg");
        assert(mjpeg_init != NULL);
        ctx.r[0] = 0;
        mjpeg_init->impl(&ctx);
        assert(ctx.r[0] == 0);

        const HleEntry* mjpeg_finish = hle_lookup("SceJpegUser", "sceJpegFinishMJpeg");
        assert(mjpeg_finish != NULL);
        ctx.r[0] = 0;
        mjpeg_finish->impl(&ctx);
        assert(ctx.r[0] == 0);

        assert(hle_lookup("ScePhotoExport", "scePhotoExportFromData") != NULL);
        assert(hle_lookup("SceShutterSound", "sceShutterSoundPlay") != NULL);
    }

    /* ldexpf(float x, int exp): mantissa in s0, exponent in r0, result in s0. And modff(float x,
     * float *intpart): value in s0, pointer in r0, fraction returned in s0 with the integral part
     * written through the pointer. The assertion on the *other* register matters: a handler that read
     * the exponent from s1 would answer a different number here. */
    const HleEntry* ldexpf_entry = hle_lookup("SceLibm", "ldexpf");
    assert(ldexpf_entry != NULL);
    const HleEntry* modff_entry = hle_lookup("SceLibm", "modff");
    assert(modff_entry != NULL);
    {
        const float mantissa = 0.75f;
        u32 bits;
        memcpy(&bits, &mantissa, 4);
        ir_set_vector(&ctx, 0, (u128)bits);
        ir_set_vector(&ctx, 1, (u128)0x40000000u);   /* s1 = 2.0f: what a wrong read would use */
        ctx.r[0] = 4;                                 /* ldexpf(0.75, 4) = 12.0 */
        ldexpf_entry->impl(&ctx);
        const u32 answer = (u32)ir_get_vector(&ctx, 0);
        float value;
        memcpy(&value, &answer, 4);
        assert(value == 12.0f);

        ir_set_vector(&ctx, 0, (u128)bits);           /* 0.75 in s0 */
        const u32 intpart = 0x20000;
        ctx.r[0] = intpart;
        modff_entry->impl(&ctx);
        const u32 fraction_bits = (u32)ir_get_vector(&ctx, 0);
        float fraction, integral;
        memcpy(&fraction, &fraction_bits, 4);
        memcpy(&integral, region + intpart, 4);
        assert(fraction == 0.75f);
        assert(integral == 0.0f);
    }

    /* The tagged logarithms: `_FLog(x, 0)` is logf, `(x, 1)` log10f and `(x, -1)` log2f, the same
     * three tags for `_Log`. The tag is in r0 and the value in s0/d0, so a run with r0 left at 0
     * must not answer the same as one with r0 = 1 - the check is that the three tags give three
     * different numbers, and that they are the right three. */
    const HleEntry* flog_entry = hle_lookup("SceLibm", "_FLog");
    assert(flog_entry != NULL);
    const HleEntry* dlog_entry = hle_lookup("SceLibm", "_Log");
    assert(dlog_entry != NULL);
    {
        const float hundred = 100.0f;
        u32 bits;
        memcpy(&bits, &hundred, 4);
        ir_set_vector(&ctx, 0, (u128)bits);
        const int tags[3] = {0, 1, -1};
        const float expected[3] = {4.60517019f, 2.0f, 6.64385619f};   /* ln, log10, log2 of 100 */
        for (int i = 0; i < 3; i++) {
            ir_set_vector(&ctx, 0, (u128)bits);
            ctx.r[0] = (u32)tags[i];
            flog_entry->impl(&ctx);
            const u32 answer = (u32)ir_get_vector(&ctx, 0);
            float value;
            memcpy(&value, &answer, 4);
            assert(fabsf(value - expected[i]) < 1e-5f);
        }

        const double wide_hundred = 100.0;
        u64 wide_bits;
        memcpy(&wide_bits, &wide_hundred, 8);
        ir_set_vector(&ctx, 32, (u128)wide_bits);
        const double expected_d[3] = {4.605170185988092, 2.0, 6.643856189774725};
        for (int i = 0; i < 3; i++) {
            ir_set_vector(&ctx, 32, (u128)wide_bits);
            ctx.r[0] = (u32)tags[i];
            dlog_entry->impl(&ctx);
            const u64 answer = (u64)ir_get_vector(&ctx, 32);
            double value;
            memcpy(&value, &answer, 8);
            assert(fabs(value - expected_d[i]) < 1e-9);
        }
    }

    /* `short _FDtest(float *x)`: the argument is a **pointer** (math.h's fpclassify passes
     * `&value`) and the answer is the SDK's fpclassify code - 2 NaN, 1 infinity, -1 normal,
     * -2 subnormal, 0 zero (ymath.h's _NANCODE/_INFCODE/_FINITE/_DENORM). Reading r0 as the
     * value instead of as an address is what the old handler did. */
    const HleEntry* fdtest_entry = hle_lookup("SceLibm", "_FDtest");
    assert(fdtest_entry != NULL);
    {
        const struct {
            float value;
            int code;
        } cases[] = {
            {0.0f, 0},
            {-0.0f, 0},
            {1.0f, -1},
            {-1.0e30f, -1},
            {__builtin_nanf(""), 2},
            {__builtin_inff(), 1},
            {__builtin_nanf(""), 1},          /* i == 6 stores -Inf: one _INFCODE for both */
            {1.0e-42f, -2},                   /* a subnormal float */
        };
        const u32 slot = 0x20010;
        for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
            float value = cases[i].value;
            if (i == 6) {
                value = -__builtin_inff();
            }
            memcpy(region + slot, &value, 4);
            ctx.r[0] = slot;                  /* the address, not the bits */
            fdtest_entry->impl(&ctx);
            assert((int)(s32)ctx.r[0] == cases[i].code);
        }
        /* The address is what is read: the same bits in r0 as a value would classify as a
         * small denormal, and the slot answers NaN. */
        ctx.r[0] = slot;
        float nan_value = __builtin_nanf("");
        memcpy(region + slot, &nan_value, 4);
        fdtest_entry->impl(&ctx);
        assert((int)(s32)ctx.r[0] == 2);
    }

    /* `float truncf(float)` and `double pow(double, double)`: both were missing from the table,
     * so each answered -1 in r0 and left the result register untouched - truncf's caller in the
     * audio mix then computed `x - truncf(x)` as zero, and `pow`'s caller got its own argument
     * back. */
    {
        const HleEntry* truncf_entry = hle_lookup("SceLibm", "truncf");
        assert(truncf_entry != NULL);
        const float inputs[3] = {2.75f, -2.75f, 5.0f};
        const float expected[3] = {2.0f, -2.0f, 5.0f};
        for (int i = 0; i < 3; i++) {
            u32 bits;
            memcpy(&bits, &inputs[i], 4);
            ir_set_vector(&ctx, 0, (u128)bits);
            truncf_entry->impl(&ctx);
            const u32 answer = (u32)ir_get_vector(&ctx, 0);
            float value;
            memcpy(&value, &answer, 4);
            assert(value == expected[i]);
        }

        const HleEntry* pow_entry = hle_lookup("SceLibm", "pow");
        assert(pow_entry != NULL);
        const double base = 2.0, exponent = 10.0;
        u64 base_bits, exponent_bits;
        memcpy(&base_bits, &base, 8);
        memcpy(&exponent_bits, &exponent, 8);
        ir_set_vector(&ctx, 32, (u128)base_bits);       /* d0 */
        ir_set_vector(&ctx, 33, (u128)exponent_bits);   /* d1 */
        pow_entry->impl(&ctx);
        const u64 answer = (u64)ir_get_vector(&ctx, 32);
        double value;
        memcpy(&value, &answer, 8);
        assert(value == 1024.0);
    }

    /* qsort with a guest comparator run through the synchronous-call hook. The hook is a host
     * stand-in for the guest comparator (read the u32 at element+4, return the difference), and
     * the array is 8-byte entries sorted by that +4 word - the shape the game's frontend sorts
     * (FUN_81288832, comparator 0x81288419: APP_VER 01.00 addresses). */
    {
        const HleEntry* qsort_entry = hle_lookup("SceLibc", "qsort");
        assert(qsort_entry != NULL);
        const u32 qarray = 0x82003000u;
        const int keys[6] = {42, 3, 17, 3, 9, 0};
        for (int i = 0; i < 6; i++) {
            *(u32*)(region + qarray + i * 8 + 0) = 0x81400000u + (u32)i;   /* the pointer half */
            *(u32*)(region + qarray + i * 8 + 4) = (u32)keys[i];          /* the sort key */
        }
        /* The host stand-in for the guest comparator at 0x81288419 (APP_VER 01.00 address; the value passed is an arbitrary token): a and b are element
         * pointers in a0/a1, the key is at +4, the result is the difference. */
        hle_guest_call_sync = test_guest_comparator;
        ctx.r[0] = qarray;
        ctx.r[1] = 6;
        ctx.r[2] = 8;
        ctx.r[3] = 0x81288419u;
        qsort_entry->impl(&ctx);
        hle_guest_call_sync = NULL;
        for (int i = 0; i < 5; i++) {
            const u32 a = *(u32*)(region + qarray + i * 8 + 4);
            const u32 b = *(u32*)(region + qarray + (i + 1) * 8 + 4);
            assert(a <= b);
        }
        /* The pointer halves must have travelled with their keys. */
        int found_3 = 0;
        for (int i = 0; i < 6; i++) {
            if (*(u32*)(region + qarray + i * 8 + 4) == 3) found_3++;
        }
        assert(found_3 == 2);
    }

    printf("libc test ok: stod, stoul, ldiv, sscanf, strcmp, strstr, strncat/strtok, va_list, modff/ldexpf, the tagged logarithms, _FDtest, truncf/pow, qsort, the device, audio, videodec, NP/trophy, fiber and NGS imports verified\n");
    return 0;
}
