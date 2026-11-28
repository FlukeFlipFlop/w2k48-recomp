// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

/* Test for SceCtrl HLE imports.
 *
 * Checks that sceCtrlSetSamplingMode and sceCtrlReadBufferPositive behave according
 * to the imported functions' contract (Vita3K's SceCtrl module is the reference):
 *   - sceCtrlSetSamplingMode returns the *previous* mode, accepts 0/1/2 and rejects 3;
 *   - sceCtrlReadBufferPositive blocks for the next vblank, then returns the number of
 *     records it filled: one per vblank since the previous blocking read on the port, at
 *     most `count`. Each record is a 32-byte struct with centred sticks in digital mode,
 *     zeroed reserved bytes, and timestamps one vblank apart;
 *   - W2048_PAD scripts the button word, so a read reports a press at a known guest time;
 *   - invalid arguments (null data, count 0, absent port) are errors, not crashes.
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "guest.h"
#include "hle.h"
#include "thread.h"

int main(void) {
    u8* region = mmap(NULL, 0x100000000ull, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    assert(region != MAP_FAILED);
    guest_threads_init(region);

    /* Two scripted entries so the press can be read back: CROSS until 30 ms, then SQUARE.
     * The first read happens well before the switch, the second well after it. */
    setenv("W2048_PAD", "0x4000@0-30,0x8000@30-", 1);
    /* The blocking read advances guest time only when something can move the clock; without a
     * scheduler thread the test itself waits, so time has to come from the host. */
    guest_time_set_realtime_vblank(1);

    GuestCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.mem = region;

    const HleEntry* set_mode = hle_lookup("SceCtrl", "sceCtrlSetSamplingMode");
    assert(set_mode != NULL);

    const HleEntry* read_buf = hle_lookup("SceCtrl", "sceCtrlReadBufferPositive");
    assert(read_buf != NULL);

    /* 1. sceCtrlSetSamplingMode returns the previous mode, and rejects an invalid one */
    {
        const u32 expected_old[] = {0, 0, 1};
        for (int mode = 0; mode <= 2; mode++) {
            ctx.r[0] = (u32)mode;
            const int res = set_mode->impl(&ctx);
            assert(res == 1);
            assert(ctx.r[0] == expected_old[mode]);
        }
        ctx.r[0] = 3;
        assert(set_mode->impl(&ctx) == 1);
        assert((s32)ctx.r[0] == (s32)0x80340001); /* SCE_CTRL_ERROR_INVALID_ARG */
    }

    /* 2. invalid arguments are reported, not crashed on */
    ctx.r[0] = 0; /* port 0 */
    ctx.r[1] = 0; /* null pointer */
    ctx.r[2] = 1; /* count 1 */
    int res = read_buf->impl(&ctx);
    assert(res == 1);
    assert((s32)ctx.r[0] == (s32)0x80340001); /* SCE_CTRL_ERROR_INVALID_ARG */

    ctx.r[0] = 0;
    ctx.r[1] = 0x1000;
    ctx.r[2] = 0; /* count 0 */
    res = read_buf->impl(&ctx);
    assert(res == 1);
    assert((s32)ctx.r[0] == (s32)0x80340001);

    ctx.r[0] = 2; /* no second pad */
    ctx.r[1] = 0x1000;
    ctx.r[2] = 1;
    res = read_buf->impl(&ctx);
    assert(res == 1);
    assert((s32)ctx.r[0] == (s32)0x80340020); /* SCE_CTRL_ERROR_NO_DEVICE */

    /* 3. a blocking read returns one record per vblank since the last one, at most `count` */
    ctx.r[0] = 1; /* the 1-based port the game is most likely to name */
    ctx.r[1] = 0x1000;
    ctx.r[2] = 1;
    res = read_buf->impl(&ctx);
    assert(res == 1);
    assert(ctx.r[0] == 1);

    /* 4. the scripted press is in the button word */
    u32 pressed = 0;
    memcpy(&pressed, region + 0x1000 + 8, 4);
    assert(pressed == 0x4000); /* CROSS */

    /* 5. two missed vblanks fill two records, one vblank apart in time, and the script has
     *    moved on to the next entry */
    usleep(45000);
    ctx.r[0] = 0; /* back to digital, so the sticks must be centred */
    set_mode->impl(&ctx);
    const u32 target_addr = 0x2000;
    memset(region + target_addr, 0xAA, 96);
    ctx.r[0] = 0;
    ctx.r[1] = target_addr;
    ctx.r[2] = 2; /* two records, so the timestamp delta is checked too */
    res = read_buf->impl(&ctx);
    assert(res == 1);
    assert(ctx.r[0] == 2);

    u64 time_stamp = 0;
    memcpy(&time_stamp, region + target_addr, 8);
    /* The stamp is the guest clock at the call, which in realtime mode has moved on by a few
     * microseconds since. */
    assert(time_stamp <= guest_time_us());
    assert(time_stamp + 5000 >= guest_time_us());
    u64 older_stamp = 0;
    memcpy(&older_stamp, region + target_addr + 32, 8);
    assert(older_stamp == time_stamp - 16667);

    u32 buttons = 0;
    memcpy(&buttons, region + target_addr + 8, 4);
    assert(buttons == 0x8000); /* SQUARE */

    u8 lx = region[target_addr + 12];
    u8 ly = region[target_addr + 13];
    u8 rx = region[target_addr + 14];
    u8 ry = region[target_addr + 15];
    assert(lx == 128);
    assert(ly == 128);
    assert(rx == 128);
    assert(ry == 128);

    for (int i = 0; i < 16; i++) {
        assert(region[target_addr + 16 + i] == 0);
    }
    /* Beyond the two records (2 * 32 bytes) must be untouched */
    assert(region[target_addr + 64] == 0xAA);

    printf("ctrl test ok: sampling mode, blocking reads and the scripted pad verified\n");
    return 0;
}
