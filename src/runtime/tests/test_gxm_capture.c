// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

/* The capture writer's page contract: a capture is a *snapshot*, so the bytes a page had when a
 * command first looked at it are the bytes the file carries - not whatever the page holds at
 * flush time.
 *
 * This is the runtime half of the defect the emulator's recorder had (`vita3k-recorder.patch`):
 * there the page was freed before the flush and the write faulted; here the memory stays mapped,
 * but with `W2048_CAPTURE_FRAMES > 1` the later frames overwrite it, and a capture replayed
 * against the wrong frame's bytes is a wrong picture that nothing reports. The test records a
 * page, overwrites it, flushes, and compares the file with the first pattern.
 *
 * Run it with `make test`. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gxm_capture.h"

#define GUEST_SIZE (2u * 1024u * 1024u)
#define PAGE_ADDR 0x00100000u /* one page inside GUEST_SIZE; gxm_capture_page takes any address */
#define PAGE_SIZE 4096u

static uint8_t guest[GUEST_SIZE];
static const char* const path = "/tmp/w2048-test-capture.bin";

static uint32_t read_le32(FILE* f) {
    uint8_t bytes[4];
    assert(fread(bytes, 1, 4, f) == 4);
    return (uint32_t)bytes[0] | ((uint32_t)bytes[1] << 8) | ((uint32_t)bytes[2] << 16) | ((uint32_t)bytes[3] << 24);
}

int main(void) {
    setenv("W2048_CAPTURE", path, 1);
    setenv("W2048_CAPTURE_START", "1", 1);
    setenv("W2048_CAPTURE_FRAMES", "1", 1);

    gxm_capture_init(guest);

    /* The frame that is recorded: a page whose first byte says which pattern it is. */
    memset(guest + PAGE_ADDR, 0xA5, PAGE_SIZE);
    guest[PAGE_ADDR] = 0x11;
    gxm_capture_page(PAGE_ADDR, 0);

    /* A later frame reuses the page. A writer that reads the page at flush time reports 0x22. */
    memset(guest + PAGE_ADDR, 0x5A, PAGE_SIZE);
    guest[PAGE_ADDR] = 0x22;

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
    (void)read_le32(f); /* commands */
    assert(pages >= 1);

    int found = 0;
    for (uint32_t i = 0; i < pages; i++) {
        const uint32_t address = read_le32(f);
        const uint32_t size = read_le32(f);
        static uint8_t bytes[PAGE_SIZE];
        assert(size <= sizeof(bytes));
        assert(fread(bytes, 1, size, f) == size);
        if (address != PAGE_ADDR) {
            continue;
        }
        found = 1;
        assert(size == PAGE_SIZE);
        assert(bytes[0] == 0x11);
        assert(bytes[1] == 0xA5);
        assert(bytes[PAGE_SIZE - 1] == 0xA5);
    }
    assert(found);
    fclose(f);
    remove(path);

    printf("gxm capture test ok: the recorded page keeps the bytes it had when it was looked at\n");
    return 0;
}
