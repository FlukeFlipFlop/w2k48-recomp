// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

/* ANOM-003: sceGxmProgramFindParameterBySemantic reads semantic @+6 and semantic_index @+7 of the
 * 16-byte SceGxmProgramParameter (Vita3K gxm/types.h), not array_size @+8. Two parameters with
 * different semantics, and a non-zero array_size that would have matched the old offsets. */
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
    const uint32_t table = 0x100;
    put32(g, 0x24, 2);
    put32(g, 0x28, table - 0x28);
    /* param 0: semantic 3, index 0, array_size 7; param 1: semantic 5, index 2, array_size 0 */
    g[table + 6] = 3;  g[table + 7] = 0;  put32(g, table + 8, 7);
    g[table + 16 + 6] = 5; g[table + 16 + 7] = 2;
    assert(gxm_program_find_parameter_by_semantic(PROGRAM, 3, 0) == PROGRAM + table);
    assert(gxm_program_find_parameter_by_semantic(PROGRAM, 5, 2) == PROGRAM + table + 16);
    assert(gxm_program_find_parameter_by_semantic(PROGRAM, 5, 0) == 0);
    assert(gxm_program_find_parameter_by_semantic(PROGRAM, 7, 0) == 0);   /* array_size low byte */
    printf("gxm find-by-semantic test ok\n");
    return 0;
}
