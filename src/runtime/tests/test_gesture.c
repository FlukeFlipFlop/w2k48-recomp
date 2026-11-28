// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

/* Test for the touch-gesture layer: `SceSystemGesture`'s recognizers and their events.
 *
 * The frontend's input manager creates nine recognizers, updates each once per frame and then reads
 * its event count, and a *tap* on a `TouchButton` is the only way its buttons can be pressed. Until
 * 2026-10-25 every one of those calls answered 0 (create returned a fabricated handle and never
 * filled the caller's buffer), so the manager's tap arrays stayed empty and the GAME MODE screen was
 * inert whatever the input - ANOM-037. The contract this pins:
 *
 *   - the recognizer is an opaque caller-owned buffer: `create` validates it and the following calls
 *     name it, so the state has to survive between calls keyed by that address;
 *   - `SceSystemGestureTouchEvent` is 0x90 bytes with the event's id/state/type at +0/+4/+8, the
 *     update time at +0x10, and a tap's `{primitiveID, position, tappedCount}` at +0x18 - the caller
 *     reads `position` at +0x1A/+0x1C and `tappedCount` at +0x1E (Ghidra's locals in
 *     FUN_8122e126 confirm the offsets);
 *   - a tap is a press and a release with little movement, reported on the release, and the panel's
 *     release carries no coordinates - a recognizer that compares the release position with the press
 *     position sees (0,0) and calls every tap a 586-pixel drag (that was a real bug in this layer).
 *
 * Run it with `make test`. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>

#include "fios.h"
#include "guest.h"
#include "gxm_live.h"
#include "hle.h"
#include "memory.h"

static GuestCtx ctx;

/* A guest stack for the arguments after the fourth, the same shape the other HLE tests use. */
#define TEST_STACK 0x00090000u

static u32 run_stack(const char* library, const char* name, u32 r0, u32 r1, u32 r2, u32 r3,
                     u32 a4) {
    const HleEntry* entry = hle_lookup(library, name);
    assert(entry != NULL);
    memset(ctx.r, 0, sizeof ctx.r);
    ctx.r[0] = r0;
    ctx.r[1] = r1;
    ctx.r[2] = r2;
    ctx.r[3] = r3;
    ctx.r[13] = TEST_STACK;
    memcpy(ctx.mem + TEST_STACK, &a4, sizeof a4);
    entry->impl(&ctx);
    return ctx.r[0];
}

static u32 run(const char* library, const char* name, u32 r0, u32 r1, u32 r2, u32 r3) {
    return run_stack(library, name, r0, r1, r2, r3, 0);
}

int main(void) {
    u8* region = mmap(NULL, 0x100000000ull, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    assert(region != MAP_FAILED);
    memory_init(region);
    guest_threads_init(region);

    memset(&ctx, 0, sizeof ctx);
    ctx.mem = region;

    /* The recognizer buffers and the event the caller reads back. */
    const u32 tap_one = 0x00100000;      /* a one-tap recognizer on the front panel */
    const u32 tap_two = 0x00101000;      /* a two-tap one (the game registers both) */
    const u32 drag = 0x00102000;         /* a drag recognizer: a tap must not reach it */
    const u32 tap_param = 0x00103000;
    const u32 tap_two_param = 0x00103010;
    const u32 rectangle = 0x00103020;
    const u32 event = 0x00104000;
    const u32 event_size = 0x90;

    s16 rect[4] = {0, 0, 1919, 1087};
    memcpy(region + rectangle, rect, sizeof rect);
    region[tap_param] = 1;
    region[tap_two_param] = 2;

    /* 1. create validates its arguments: a bad port, a zero type or an unmapped buffer is refused,
     *    and the recognizer the game actually registers is accepted. */
    assert(run_stack("SceSystemGesture", "sceSystemGestureCreateTouchRecognizer", tap_one,
                     1 /* TAP */, 2 /* no such port */, rectangle, tap_param) == 0x80890001u);
    assert(run_stack("SceSystemGesture", "sceSystemGestureCreateTouchRecognizer", tap_one,
                     0 /* no gesture */, 0, rectangle, tap_param) == 0x80890001u);
    assert(run_stack("SceSystemGesture", "sceSystemGestureCreateTouchRecognizer", 0,
                     1, 0, rectangle, tap_param) == 0x80890001u);
    assert(run_stack("SceSystemGesture", "sceSystemGestureCreateTouchRecognizer", tap_one,
                     1 /* TAP */, 0 /* front */, rectangle, tap_param) == 0);
    assert(run_stack("SceSystemGesture", "sceSystemGestureCreateTouchRecognizer", tap_two,
                     1, 0, rectangle, tap_two_param) == 0);
    assert(run_stack("SceSystemGesture", "sceSystemGestureCreateTouchRecognizer", drag,
                     2 /* DRAG */, 0, rectangle, tap_param) == 0);

    /* 2. With the panel untouched an update leaves no events. */
    assert(run("SceSystemGesture", "sceSystemGestureUpdateTouchRecognizer", tap_one, 0, 0, 0) == 0);
    assert(run("SceSystemGesture", "sceSystemGestureGetTouchEventsCount", tap_one, 0, 0, 0) == 0);

    /* 3. A press and a release in the same place is a tap, reported on the release. The panel's
     *    release has no coordinates, so the recognizer has to remember where the finger was. */
    gxm_live_test_touch(1, 586, 304);
    assert(run("SceSystemGesture", "sceSystemGestureUpdateTouchRecognizer", tap_one, 0, 0, 0) == 0);
    assert(run("SceSystemGesture", "sceSystemGestureUpdateTouchRecognizer", tap_two, 0, 0, 0) == 0);
    assert(run("SceSystemGesture", "sceSystemGestureUpdateTouchRecognizer", drag, 0, 0, 0) == 0);
    assert(run("SceSystemGesture", "sceSystemGestureGetTouchEventsCount", tap_one, 0, 0, 0) == 0);
    gxm_live_test_touch(0, 0, 0);
    assert(run("SceSystemGesture", "sceSystemGestureUpdateTouchRecognizer", tap_one, 0, 0, 0) == 0);
    assert(run("SceSystemGesture", "sceSystemGestureUpdateTouchRecognizer", tap_two, 0, 0, 0) == 0);
    assert(run("SceSystemGesture", "sceSystemGestureUpdateTouchRecognizer", drag, 0, 0, 0) == 0);
    assert(run("SceSystemGesture", "sceSystemGestureGetTouchEventsCount", tap_one, 0, 0, 0) == 1);
    assert(run("SceSystemGesture", "sceSystemGestureGetTouchEventsCount", drag, 0, 0, 0) == 0);

    /* 4. The event carries the SDK's layout: state END, type TAP, the tapped position and the count.
     *    `tappedCount` is how many taps this event reports, which is what the caller branches on. */
    memset(region + event, 0xA5, event_size);
    assert(run("SceSystemGesture", "sceSystemGestureGetTouchEventByIndex", tap_one, 0, event, 0) == 0);
    u32 event_id = 0;
    u32 event_state = 0;
    u32 gesture_type = 0;
    u64 updated = 0;
    s16 tap_x = 0;
    s16 tap_y = 0;
    u8 tapped = 0;
    memcpy(&event_id, region + event + 0x00, sizeof event_id);
    memcpy(&event_state, region + event + 0x04, sizeof event_state);
    memcpy(&gesture_type, region + event + 0x08, sizeof gesture_type);
    memcpy(&updated, region + event + 0x10, sizeof updated);
    memcpy(&tap_x, region + event + 0x1A, sizeof tap_x);
    memcpy(&tap_y, region + event + 0x1C, sizeof tap_y);
    memcpy(&tapped, region + event + 0x1E, sizeof tapped);
    assert(event_id == 1);
    assert(event_state == 3);              /* SCE_SYSTEM_GESTURE_TOUCH_STATE_END */
    assert(gesture_type == 1);             /* SCE_SYSTEM_GESTURE_TYPE_TAP */
    assert(tap_x == 586 && tap_y == 304);
    assert(tapped == 1);
    assert(region[event + event_size - 1] == 0);    /* the rest of the struct is zeroed */

    /* 5. An index past the event (or a recognizer that was never created) is an error, and the
     *    caller must not read an event that is not there. */
    assert(run("SceSystemGesture", "sceSystemGestureGetTouchEventByIndex", tap_one, 1, event, 0) ==
           0x80890004u);
    assert(run("SceSystemGesture", "sceSystemGestureGetTouchEventByIndex", 0x0010f000, 0, event,
               0) == 0x80890004u);

    /* 6. A recognizer that was never created cannot be updated, and a second update clears the
     *    events so a tap is reported once and not every frame. */
    assert(run("SceSystemGesture", "sceSystemGestureUpdateTouchRecognizer", 0x0010f000, 0, 0, 0) ==
           0x80890001u);
    assert(run("SceSystemGesture", "sceSystemGestureUpdateTouchRecognizer", tap_one, 0, 0, 0) == 0);
    assert(run("SceSystemGesture", "sceSystemGestureGetTouchEventsCount", tap_one, 0, 0, 0) == 0);

    /* 7. A second tap inside the double-tap window is reported with tappedCount = 2 by the two-tap
     *    recognizer, which is the one the frontend watches for its two-tap UI. */
    gxm_live_test_touch(1, 300, 200);
    assert(run("SceSystemGesture", "sceSystemGestureUpdateTouchRecognizer", tap_two, 0, 0, 0) == 0);
    gxm_live_test_touch(0, 0, 0);
    assert(run("SceSystemGesture", "sceSystemGestureUpdateTouchRecognizer", tap_two, 0, 0, 0) == 0);
    assert(run("SceSystemGesture", "sceSystemGestureGetTouchEventsCount", tap_two, 0, 0, 0) == 1);
    assert(run("SceSystemGesture", "sceSystemGestureGetTouchEventByIndex", tap_two, 0, event, 0) == 0);
    memcpy(&tapped, region + event + 0x1E, sizeof tapped);
    assert(tapped == 2);

    /* 8. Reset forgets the events. */
    assert(run("SceSystemGesture", "sceSystemGestureResetTouchRecognizer", tap_two, 0, 0, 0) == 0);
    assert(run("SceSystemGesture", "sceSystemGestureGetTouchEventsCount", tap_two, 0, 0, 0) == 0);

    /* 9. A drag: BEGIN once the finger has moved past the slop, ACTIVE with the move since the
     *    previous update, END on the release; one eventID for the run, DragEventProperty at +0x18
     *    (primitiveID, deltaVector +0x1A, currentPosition +0x1E, pressedPosition +0x22). A recognizer
     *    that is TAP-only sees nothing of it. */
#define UPDATE_DRAG() run("SceSystemGesture", "sceSystemGestureUpdateTouchRecognizer", drag, 0, 0, 0)
#define DRAG_EVENT() do { assert(run("SceSystemGesture", "sceSystemGestureGetTouchEventsCount", drag, 0, 0, 0) == 1); \
    assert(run("SceSystemGesture", "sceSystemGestureGetTouchEventByIndex", drag, 0, event, 0) == 0); } while (0)
    s16 v[6];
    u32 id0, state, type;
    gxm_live_test_touch(1, 800, 500);
    UPDATE_DRAG();
    assert(run("SceSystemGesture", "sceSystemGestureGetTouchEventsCount", drag, 0, 0, 0) == 0);
    gxm_live_test_touch(1, 790, 500);
    UPDATE_DRAG();
    DRAG_EVENT();
    memcpy(&id0, region + event, 4);
    memcpy(&state, region + event + 4, 4);
    memcpy(&type, region + event + 8, 4);
    memcpy(v, region + event + 0x1A, sizeof v);
    assert(state == 1 && type == 2);
    assert(v[0] == -10 && v[1] == 0 && v[2] == 790 && v[3] == 500 && v[4] == 800 && v[5] == 500);
    gxm_live_test_touch(1, 770, 510);
    UPDATE_DRAG();
    DRAG_EVENT();
    memcpy(&state, region + event + 4, 4);
    memcpy(&type, region + event, 4);
    memcpy(v, region + event + 0x1A, sizeof v);
    assert(state == 2 && type == id0);
    assert(v[0] == -20 && v[1] == 10 && v[2] == 770 && v[3] == 510 && v[4] == 800);
    gxm_live_test_touch(0, 0, 0);
    UPDATE_DRAG();
    DRAG_EVENT();
    memcpy(&state, region + event + 4, 4);
    memcpy(&type, region + event, 4);
    assert(state == 3 && type == id0);
    /* the tap-only recognizer saw a long move, not a tap */
    assert(run("SceSystemGesture", "sceSystemGestureGetTouchEventsCount", tap_one, 0, 0, 0) == 0);

    printf("gesture test ok: recognizers created and keyed by the caller's buffer, a tap reported "
           "once with position (%d,%d) and tappedCount 1, a second tap as 2, a drag as BEGIN/ACTIVE/END\n",
           (int)tap_x, (int)tap_y);
    return 0;
}
