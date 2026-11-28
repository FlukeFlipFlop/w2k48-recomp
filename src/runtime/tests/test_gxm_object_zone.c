// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

/* The GXM object zone must not leak across shader-patcher lifetimes (ANOM-067).
 *
 * Contract (SDK psp2/gxm.h; Vita3K SceGxm.cpp sceGxmShaderPatcher*):
 *  - Create{Vertex,Fragment}Program with the same registered program and the same attributes/streams
 *    (blend info) returns the same object with ++reference_count;
 *  - sceGxmShaderPatcherRelease{Vertex,Fragment}Program(patcher, program) does --reference_count and frees
 *    the object at zero (either entry frees either kind: the object is found by address);
 *  - UnregisterProgram frees what RegisterProgram allocated;
 *  - an allocation failure is reported as SCE_GXM_ERROR_OUT_OF_MEMORY, never as a success with id 0.
 * The observable is the zone's occupancy (gxm_object_zone_used): after N register/create/release/
 * unregister cycles it must be flat, not N times a per-cycle cost.
 *
 * Run it with `make test`. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#include "gxm.h"

#define PATCHER_PARAMS 0x3000u
#define PATCHER_ADDRESS 0x4000u
#define PROGRAM_ADDRESS 0x10000u
#define ID_OUT 0x20000u
#define OBJECT_OUT 0x30000u
#define ATTRS 0x40000u
#define STREAMS 0x41000u
#define CYCLES 3000u

static uint8_t* region;
static uint32_t rd(uint32_t a) { uint32_t v; memcpy(&v, region + a, 4); return v; }

int main(void) {
    region = mmap(NULL, 0x100000000ull, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    assert(region != MAP_FAILED);
    gxm_init(region);
    gxm_capture_init(region);
    gxm_object_set_quarantine(0);
    assert(gxm_shader_patcher_create(PATCHER_PARAMS, PATCHER_ADDRESS) == 0);
    const uint32_t patcher = rd(PATCHER_ADDRESS);
    assert(patcher != 0);

    uint8_t* const gxp = region + PROGRAM_ADDRESS;
    memset(gxp, 0, 0x200);
    memcpy(gxp, "GXP\0", 4);
    gxp[4] = 1; gxp[5] = 5;
    const uint32_t gxp_size = 0x180;
    memcpy(gxp + 8, &gxp_size, 4);

    /* NULL arguments are INVALID_POINTER, as in the reference. */
    assert(gxm_shader_patcher_release_vertex_program(0, 0x1234) == GXM_ERROR_INVALID_POINTER);
    assert(gxm_shader_patcher_release_fragment_program(patcher, 0) == GXM_ERROR_INVALID_POINTER);

    /* Dedupe and reference counting. */
    assert(gxm_shader_patcher_register_program(patcher, PROGRAM_ADDRESS, ID_OUT) == 0);
    const uint32_t id = rd(ID_OUT);
    assert(id != 0);
    memset(region + ATTRS, 0, 16);
    memset(region + STREAMS, 0, 8);
    assert(gxm_shader_patcher_create_vertex_program(patcher, id, ATTRS, 2, STREAMS, 1, OBJECT_OUT) == 0);
    const uint32_t v1 = rd(OBJECT_OUT);
    assert(v1 != 0 && rd(v1) == 1);
    assert(gxm_shader_patcher_create_vertex_program(patcher, id, ATTRS, 2, STREAMS, 1, OBJECT_OUT) == 0);
    assert(rd(OBJECT_OUT) == v1 && rd(v1) == 2);
    region[STREAMS] = 4; /* different stream stride -> a different program */
    assert(gxm_shader_patcher_create_vertex_program(patcher, id, ATTRS, 2, STREAMS, 1, OBJECT_OUT) == 0);
    const uint32_t v2 = rd(OBJECT_OUT);
    assert(v2 != v1 && rd(v2) == 1);
    assert(gxm_shader_patcher_create_fragment_program(patcher, id, 0, 0, 0, 0, OBJECT_OUT) == 0);
    const uint32_t f1 = rd(OBJECT_OUT);
    assert(f1 != 0 && f1 != v1 && f1 != v2);
    assert(gxm_shader_patcher_create_fragment_program(patcher, id, 0, 0, 0, 0, OBJECT_OUT) == 0);
    assert(rd(OBJECT_OUT) == f1 && rd(f1) == 2);

    assert(gxm_shader_patcher_release_vertex_program(patcher, v1) == 0);
    assert(rd(v1) == 1);                                   /* still live */
    assert(gxm_shader_patcher_release_vertex_program(patcher, v1) == 0);
    /* v1 is freed: releasing it again must be ignored, not corrupt the free list */
    assert(gxm_shader_patcher_release_vertex_program(patcher, v1) == 0);
    /* a fragment object released through the vertex entry still frees (found by address) */
    assert(gxm_shader_patcher_release_vertex_program(patcher, f1) == 0);
    assert(rd(f1) == 1);
    assert(gxm_shader_patcher_release_vertex_program(patcher, f1) == 0);
    assert(gxm_shader_patcher_release_fragment_program(patcher, v2) == 0);
    assert(gxm_shader_patcher_unregister_program(patcher, id) == 0);

    /* Net occupancy: many cycles cost no more zone than one. */
    const uint32_t before = gxm_object_zone_used();
    uint32_t after_first = 0;
    for (uint32_t i = 0; i < CYCLES; i++) {
        assert(gxm_shader_patcher_register_program(patcher, PROGRAM_ADDRESS, ID_OUT) == 0);
        const uint32_t pid = rd(ID_OUT);
        assert(pid != 0);
        for (uint32_t k = 0; k < 3; k++) {
            region[STREAMS] = (uint8_t)k;
            assert(gxm_shader_patcher_create_vertex_program(patcher, pid, ATTRS, 2, STREAMS, 1, OBJECT_OUT) == 0);
            const uint32_t vo = rd(OBJECT_OUT);
            assert(gxm_shader_patcher_create_fragment_program(patcher, pid, 0, 0, 0, 0, OBJECT_OUT) == 0);
            const uint32_t fo = rd(OBJECT_OUT);
            assert(gxm_shader_patcher_release_vertex_program(patcher, vo) == 0);
            assert(gxm_shader_patcher_release_fragment_program(patcher, fo) == 0);
        }
        assert(gxm_shader_patcher_unregister_program(patcher, pid) == 0);
        if (i == 0) after_first = gxm_object_zone_used();
    }
    const uint32_t after = gxm_object_zone_used();
    printf("object zone: before=%u after_first_cycle=%u after_%u_cycles=%u free_blocks=%u\n", before, after_first,
           CYCLES, after, gxm_object_zone_free_blocks());
    assert(after == after_first);                          /* flat: later cycles reuse freed blocks */
    assert(after - before < 2048);

    /* Exhaustion is an error, never id 0 with success. */
    uint32_t registered = 0;
    uint32_t rc = 0;
    for (uint32_t i = 0; i < 100000; i++) {
        rc = gxm_shader_patcher_register_program(patcher, PROGRAM_ADDRESS, ID_OUT);
        if (rc != 0) break;
        assert(rd(ID_OUT) != 0);
        registered++;
    }
    assert(rc == GXM_ERROR_OUT_OF_MEMORY);
    assert(registered > 1000);
    printf("gxm object zone test ok: exhaustion after %u extra registrations answers OUT_OF_MEMORY\n", registered);
    return 0;
}
