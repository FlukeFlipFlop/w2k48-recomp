// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

/* GXM error codes equal the SDK's SceGxmErrorCode values (ANOM-048).
 *
 * The literals below are copied from vita-headers psp2/gxm.h (and match Vita3K gxm/types.h): the
 * 0x805B.... range. The game compares sceGxmDrawPrecomputed's result with 0x805B0011 and retries,
 * so a wrong code is an ABI break. Also checks one failing call end to end: a NULL
 * shader-patcher release answers SCE_GXM_ERROR_INVALID_POINTER (0x805B0004). `make test`. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/mman.h>

#include "gxm.h"

int main(void) {
    assert(GXM_ERROR_UNINITIALIZED == 0x805B0000u);
    assert(GXM_ERROR_ALREADY_INITIALIZED == 0x805B0001u);
    assert(GXM_ERROR_OUT_OF_MEMORY == 0x805B0002u);
    assert(GXM_ERROR_INVALID_VALUE == 0x805B0003u);
    assert(GXM_ERROR_INVALID_POINTER == 0x805B0004u);
    assert(GXM_ERROR_INVALID_ALIGNMENT == 0x805B0005u);
    assert(GXM_ERROR_NULL_PROGRAM == 0x805B0008u);
    assert(GXM_ERROR_UNSUPPORTED == 0x805B0009u);
    assert(GXM_ERROR_UNIFORM_BUFFER_NOT_RESERVED == 0x805B0011u);

    uint8_t* const region = mmap(NULL, 0x100000000ull, PROT_READ | PROT_WRITE,
                                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    assert(region != MAP_FAILED);
    gxm_init(region);
    assert(gxm_shader_patcher_release_vertex_program(0, 0x1234) == 0x805B0004u);
    printf("gxm error codes test ok: the GXM_ERROR_* values equal the SDK 0x805B.... constants\n");
    return 0;
}
