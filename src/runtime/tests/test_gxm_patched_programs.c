// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

/* The patched-program tables must keep handing out slots.
 *
 * `sceGxmShaderPatcherCreateFragmentProgram` and `...CreateVertexProgram` register the object they
 * build in a table that `find_patched_*` reads back when the program is set on a context. A fixed
 * capacity does not fail loudly: both creates returned success when there was no free slot, the
 * find then missed, no `Program` state command was emitted, and the draw ran with whatever program
 * was bound before it - the wrong shader and the wrong blend record (ANOM-050).
 *
 * One navigation to the race makes 520 vertex and 253 fragment creates, so the table has to grow.
 * This test creates more programs than the old 128-entry capacity and asserts that the *last* one
 * still reaches the command stream, which is the only observable of the table: the capture carries
 * the `Program` state command naming the object.
 *
 * Run it with `make test`. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#include "gxm.h"

#define CONTEXT_ADDRESS 0x1000u
#define CONTEXT_PARAMS 0x2000u
#define PATCHER_PARAMS 0x3000u
#define PATCHER_ADDRESS 0x4000u
#define PROGRAM_ADDRESS 0x10000u
#define ID_OUT 0x20000u
#define OBJECT_OUT 0x30000u
#define CREATE_COUNT 400

static uint32_t le32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

int main(void) {
    const char* const path = "/tmp/w2048-test-patched-programs.bin";
    setenv("W2048_CAPTURE", path, 1);
    setenv("W2048_CAPTURE_START", "1", 1);
    setenv("W2048_CAPTURE_FRAMES", "1", 1);

    /* 4 GiB: `gxm_init` places its own object zone inside the guest address space, so a smaller
     * mapping faults on the first allocation. */
    uint8_t* region = mmap(NULL, 0x100000000ull, PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (region == MAP_FAILED) {
        perror("mmap");
    }
    assert(region != MAP_FAILED);
    gxm_init(region);
    gxm_capture_init(region);
    assert(gxm_initialize(CONTEXT_PARAMS) == 0);

    u32 context = 0;
    assert(gxm_create_context(CONTEXT_PARAMS, CONTEXT_ADDRESS) == 0);
    memcpy(&context, region + CONTEXT_ADDRESS, sizeof context);
    assert(context != 0);
    assert(gxm_shader_patcher_create(PATCHER_PARAMS, PATCHER_ADDRESS) == 0);
    u32 patcher = 0;
    memcpy(&patcher, region + PATCHER_ADDRESS, sizeof patcher);
    assert(patcher != 0);

    /* A minimal but valid GXP container: the magic, the size, and a header long enough for the
     * fields the code reads (offsets up to 0x88). */
    uint8_t* const gxp = region + PROGRAM_ADDRESS;
    memset(gxp, 0, 0x200);
    memcpy(gxp, "GXP\0", 4);
    gxp[4] = 1;
    gxp[5] = 5;
    const uint32_t gxp_size = 0x180;
    memcpy(gxp + 8, &gxp_size, 4);
    assert(gxm_shader_patcher_register_program(patcher, PROGRAM_ADDRESS, ID_OUT) == 0);
    u32 id = 0;
    memcpy(&id, region + ID_OUT, sizeof id);
    assert(id != 0);

    u32 last_object = 0;
    for (u32 index = 0; index < CREATE_COUNT; index++) {
        assert(gxm_shader_patcher_create_fragment_program(patcher, id, 0, 0, 0, 0, OBJECT_OUT) == 0);
        memcpy(&last_object, region + OBJECT_OUT, sizeof last_object);
        assert(last_object != 0);
    }

    /* Set the program created last and give the recorder the frame boundary that flushes it. */
    assert(gxm_set_fragment_program(context, last_object) == 0);
    gxm_capture_finish();

    FILE* file = fopen(path, "rb");
    assert(file != NULL);
    char magic[4];
    assert(fread(magic, 1, 4, file) == 4);
    assert(memcmp(magic, "W204", 4) == 0);
    uint8_t word[4];
    assert(fread(word, 1, 4, file) == 4);   /* version */
    assert(fread(word, 1, 4, file) == 4);   /* first frame */
    assert(fread(word, 1, 4, file) == 4);
    const uint32_t pages = le32(word);
    assert(fread(word, 1, 4, file) == 4);
    const uint32_t commands = le32(word);

    for (uint32_t page = 0; page < pages; page++) {
        assert(fread(word, 1, 4, file) == 4);   /* guest address */
        assert(fread(word, 1, 4, file) == 4);   /* size */
        const uint32_t size = le32(word);
        assert(fseek(file, (long)size, SEEK_CUR) == 0);
    }
    int found = 0;
    for (uint32_t index = 0; index < commands; index++) {
        uint8_t header[4];
        assert(fread(header, 1, 4, file) == 4);
        uint8_t data[32];
        assert(fread(data, 1, 32, file) == 32);
        assert(fread(word, 1, 4, file) == 4);
        const uint32_t aux = le32(word);
        assert(fseek(file, (long)aux, SEEK_CUR) == 0);
        /* SetState: u16 state (1 = Program), u32 program, u8 is_fragment. */
        const uint32_t state = (uint32_t)data[0] | ((uint32_t)data[1] << 8);
        const uint32_t program = le32(data + 2);
        if (header[0] == 9 && state == 1 && data[6] != 0 && program == last_object) {
            found = 1;
        }
    }
    fclose(file);
    assert(found && "the program created past the old capacity never reached the command stream");

    printf("gxm patched program test ok: %u fragment programs created, the last one still emits its "
           "Program state command\n", (unsigned)CREATE_COUNT);
    return 0;
}
