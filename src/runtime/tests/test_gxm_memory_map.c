// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

/* Unmap must undo a map in this runtime's own region table, not only in the renderer's.
 *
 * `sceGxmMapMemory` is forwarded to the renderer as `MemoryMap` (opcode 2) once per *range*, and
 * `sceGxmUnmapMemory` as `MemoryUnmap` (opcode 3). The renderer keys its `mapped_memories` by the
 * exact address, so an unmap erases that entry - but this runtime's `gpu_regions[]` kept its copy,
 * and the next map at the same address was dropped as "already declared" while the renderer had
 * nothing left to resolve vertex streams against. The test maps, unmaps, maps again, and counts the
 * commands: a suppressed second `MemoryMap` is the defect, and an unmap of a range this runtime
 * never declared is not forwarded (the renderer answers that with "Could not find mapped memory to
 * erase").
 *
 * Run it with `make test`. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#include "gxm.h"
#include "gxm_capture.h"

#define BASE 0x00100000u
#define SIZE 0x00040000u
#define NEVER_MAPPED 0x00180000u

static uint8_t* guest;
static const char* const path = "/tmp/w2048-test-memory-map.bin";

static uint32_t read_le32(FILE* f) {
    uint8_t bytes[4];
    assert(fread(bytes, 1, 4, f) == 4);
    return (uint32_t)bytes[0] | ((uint32_t)bytes[1] << 8) | ((uint32_t)bytes[2] << 16) | ((uint32_t)bytes[3] << 24);
}

int main(void) {
    setenv("W2048_CAPTURE", path, 1);
    setenv("W2048_CAPTURE_START", "1", 1);
    setenv("W2048_CAPTURE_FRAMES", "1", 1);

    guest = mmap(NULL, 0x100000000ull, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    assert(guest != MAP_FAILED);

    gxm_capture_init(guest);
    gxm_init(guest);

    assert(gxm_map_memory(BASE, SIZE, 0) == 0);
    assert(gxm_gpu_region_covers(BASE, SIZE) == 1);
    assert(gxm_unmap_memory(BASE) == 0);
    assert(gxm_gpu_region_covers(BASE, SIZE) == 0);
    assert(gxm_map_memory(BASE, SIZE, 0) == 0);
    assert(gxm_gpu_region_covers(BASE, SIZE) == 1);
    /* A range this runtime never declared: the guest may unmap anything, but the renderer would
     * report a missing mapping, so nothing is forwarded. */
    assert(gxm_unmap_memory(NEVER_MAPPED) == 0);

    gxm_capture_finish();

    FILE* f = fopen(path, "rb");
    assert(f != NULL);
    char magic[4];
    assert(fread(magic, 1, 4, f) == 4);
    assert(memcmp(magic, "W204", 4) == 0);
    const uint32_t version = read_le32(f);
    assert(version == 3);
    (void)read_le32(f); /* first_frame */
    const uint32_t pages = read_le32(f);
    const uint32_t commands = read_le32(f);

    static uint8_t bytes[65536];
    for (uint32_t i = 0; i < pages; i++) {
        const uint32_t address = read_le32(f);
        const uint32_t size = read_le32(f);
        (void)address;
        assert(size <= sizeof(bytes));
        assert(fread(bytes, 1, size, f) == size);
    }

    uint32_t maps = 0;
    uint32_t unmaps = 0;
    for (uint32_t i = 0; i < commands; i++) {
        uint8_t header[4];
        uint8_t data[32];
        assert(fread(header, 1, sizeof header, f) == sizeof header);
        assert(fread(data, 1, sizeof data, f) == sizeof data);
        const uint32_t aux_size = read_le32(f);
        for (uint32_t skip = 0; skip < aux_size; skip += sizeof bytes) {
            const size_t chunk = aux_size - skip < sizeof bytes ? aux_size - skip : sizeof bytes;
            assert(fread(bytes, 1, chunk, f) == chunk);
        }
        uint32_t address = 0;
        memcpy(&address, data, 4);
        if (header[0] == 2) {
            assert(address == BASE);
            maps++;
        } else if (header[0] == 3) {
            assert(address == BASE); /* the never-declared unmap was not forwarded */
            unmaps++;
        }
    }
    assert(maps == 2);
    assert(unmaps == 1);

    fclose(f);
    remove(path);
    printf("gxm memory map test ok: an unmap lets the same range be mapped again\n");
    return 0;
}
