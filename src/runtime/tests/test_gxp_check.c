// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

/* ANOM-074 observer: gxp_program_check accepts a well-formed GXP and rejects one whose tail is zeroed.
 * The container is built from the external layout (Vita3K SceGxmProgram): size @+8, parameter_count
 * @+0x24, parameters_offset @+0x28 relative to its own field, 16-byte parameters, name_offset
 * relative to the parameter. Run it with `make test`. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>

#include "gxm.h"

#define PROGRAM 0x81200000u

static void put32(uint8_t* base, uint32_t off, uint32_t v) { memcpy(base + off, &v, 4); }

int main(void) {
    uint8_t* region = mmap(NULL, 0x100000000ull, PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    assert(region != MAP_FAILED);
    gxm_init(region);
    uint8_t* g = region + PROGRAM;
    memset(g, 0, 0x400);
    memcpy(g, "GXP\0", 4);
    g[4] = 1; g[5] = 5;
    const uint32_t size = 0x200, count = 3, table = 0x100;
    put32(g, 8, size);
    put32(g, 0x24, count);
    put32(g, 0x28, table - 0x28);
    /* instruction-like non-zero filler up to the table, then 3 params, then names */
    for (uint32_t i = 0x40; i < table; i++) g[i] = (uint8_t)(0x11 + i);
    const char* names[3] = {"wvp", "uTexture0", "aPosition"};
    uint32_t name_at = table + count * 16;
    for (uint32_t i = 0; i < count; i++) {
        const uint32_t param = table + i * 16;
        put32(g, param, name_at - param);
        g[param + 4] = 1;
        strcpy((char*)g + name_at, names[i]);
        name_at += (uint32_t)strlen(names[i]) + 1;
    }
    for (uint32_t i = name_at; i < size; i++) g[i] = 0x5a;   /* program data after the names */
    char why[160];
    assert(gxp_program_check(PROGRAM, why, sizeof why) == 0);

    /* Truncation: zero everything from 16 bytes into the parameter table. */
    memset(g + table + 16, 0, size - (table + 16));
    assert(gxp_program_check(PROGRAM, why, sizeof why) == 1);
    assert(strstr(why, "zero-tail") != NULL);
    printf("gxp check test ok: valid passes, truncated fails (%s)\n", why);
    return 0;
}
