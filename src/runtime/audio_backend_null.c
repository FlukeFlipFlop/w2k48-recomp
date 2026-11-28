// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

/* The `null` backend: a device with no speaker.
 *
 * It is always available, and it is what a plain build and the host tests play into: the sink
 * accepts every buffer, counts it, and discards it. Nothing about the guest changes - the drain
 * time `sceAudioOutOutput` spends is guest time, derived from the port, not from this layer.
 *
 * `W2048_AUDIO_TEST_STALL_US=<n>` makes the write take `n` microseconds per call, which is how the
 * queue's latency budget and its drop counter are exercised without a real device: the pump drains
 * slower than the guest pushes, exactly as an unpaced run outruns a real device.
 */
#include "audio_device.h"

#include <stdlib.h>
#include <time.h>

static uint32_t stall_us;

/* Set by audio_device.c before open: the paced null sink (`--audio-null`, and the default of a run with no window). It consumes at
 * the device rate like a real device, so the port queues, `sceAudioOutOutput`'s cushion pacing and the drop budget behave exactly
 * as with ALSA; an unpaced null drains instantly and would let the guest's audio thread run ahead of real time (GUARDRAILS 52). */
int w2048_audio_null_paced;
static uint32_t paced_rate;
static long long paced_deadline_ns;
#define NULL_PACED_LEAD_NS 60000000LL      /* as far ahead as the ALSA buffer (60 ms) lets the writer run */

static long long mono_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (long long)t.tv_sec * 1000000000LL + t.tv_nsec;
}

static int null_open(uint32_t rate) {
    paced_rate = rate;
    paced_deadline_ns = 0;
    stall_us = 0;
    const char* value = getenv("W2048_AUDIO_TEST_STALL_US");
    if (value != NULL) {
        const long parsed = strtol(value, NULL, 10);
        stall_us = parsed > 0 ? (uint32_t)parsed : 0;
    }
    return 1;
}

static int null_write(const int16_t* frames, uint32_t count) {
    (void)frames;
    if (w2048_audio_null_paced && paced_rate != 0) {
        const long long now = mono_ns();
        /* the device clock: the instant the frames written so far have all been played; an underrun restarts it */
        if (paced_deadline_ns < now) paced_deadline_ns = now;
        paced_deadline_ns += (long long)count * 1000000000LL / paced_rate;
        const long long wake = paced_deadline_ns - NULL_PACED_LEAD_NS;
        if (wake > now) {
            struct timespec until = { (time_t)(wake / 1000000000LL), (long)(wake % 1000000000LL) };
            while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &until, NULL) != 0) {}
        }
    }
    if (stall_us != 0) {
        struct timespec pause;
        pause.tv_sec = stall_us / 1000000u;
        pause.tv_nsec = (long)(stall_us % 1000000u) * 1000L;
        nanosleep(&pause, NULL);
    }
    return 1;
}

static void null_close(void) { stall_us = 0; }

const AudioBackend audio_backend_null = { "null", null_open, null_write, null_close };
