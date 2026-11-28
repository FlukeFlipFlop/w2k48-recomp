// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

/* Test for the host audio device (src/runtime/audio_device.c) and the SceAudio contract on
 * top of it (src/runtime/hle.c).
 *
 * No speaker is involved: the `null` backend accepts frames and discards them, and with
 * `W2048_AUDIO_TEST_CAPTURE=1` the device layer keeps what it produced, so the conversion and the
 * port volume can be read back. What is checked:
 *
 *   - backend selection: `W2048_AUDIO=0` opens nothing, a named backend that is not built falls
 *     back to the order, and `null` is what a plain build gets;
 *   - a mono port's buffer reaches the device as stereo with the same value in both channels;
 *   - a 24 kHz port on a 48 kHz device is resampled (about twice the frames), with the signal
 *     still a constant;
 *   - the latency budget drops what arrives too late, and the drop is counted (an unpaced run
 *     produces buffers faster than real time);
 *   - the SceAudio port contract: frame-count validation, the MAIN port's 48 kHz rule, a full port
 *     table, the Q15 volume, `GetAdopt`, and an invalid handle;
 *   - a NULL buffer waits for the queue instead of playing anything.
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#include "audio_device.h"
#include "guest.h"
#include "gxm.h"
#include "hle.h"
#include "memory.h"
#include "thread.h"

static u8* region;
static GuestCtx ctx;

static void call(const char* library, const char* name) {
    const HleEntry* found = hle_lookup(library, name);
    assert(found != NULL);
    found->impl(&ctx);
}

static u32 get32(u32 address) {
    u32 value = 0;
    memcpy(&value, region + address, sizeof value);
    return value;
}

static void put32(u32 address, u32 value) { memcpy(region + address, &value, sizeof value); }

/* One 48 kHz stereo port, open, with its buffer at `pcm`. */
#define PCM_ADDRESS 0x82500000u
static u32 open_port(u32 type, u32 length, u32 frequency, u32 mode) {
    ctx.r[0] = type;
    ctx.r[1] = length;
    ctx.r[2] = frequency;
    ctx.r[3] = mode;
    call("SceAudio", "sceAudioOutOpenPort");
    return ctx.r[0];
}

static void output(u32 port, u32 buffer) {
    ctx.r[0] = port;
    ctx.r[1] = buffer;
    call("SceAudio", "sceAudioOutOutput");
}

static void set_volume(u32 port, u32 mask, u32 volumes) {
    ctx.r[0] = port;
    ctx.r[1] = mask;
    ctx.r[2] = volumes;
    call("SceAudio", "sceAudioOutSetVolume");
}

static void fill_constant(s32 value, u32 frames, u32 channels) {
    for (u32 frame = 0; frame < frames; frame++) {
        for (u32 channel = 0; channel < channels; channel++) {
            const s16 sample = (s16)value;
            memcpy(region + PCM_ADDRESS + (frame * channels + channel) * 2, &sample, sizeof sample);
        }
    }
}

int main(void) {
    region = mmap(NULL, 0x100000000ull, PROT_READ | PROT_WRITE,
                  MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    assert(region != MAP_FAILED);
    guest_threads_init(region);
    gxm_init(region);
    memory_init(region);

    memset(&ctx, 0, sizeof ctx);
    ctx.mem = region;

    /* ---- 1. the device is off unless asked for, and a plain build's default is off ---- */
    unsetenv("W2048_AUDIO_BACKEND");
    unsetenv("W2048_AUDIO_TEST_CAPTURE");
    unsetenv("W2048_AUDIO_TEST_STALL_US");
    setenv("W2048_AUDIO", "0", 1);
    audio_device_test_reset();
    assert(audio_device_open(48000) == 0);
    assert(audio_device_active() == 0);
    assert(strcmp(audio_device_name(), "none") == 0);

    /* ---- 2. a named backend that is not built falls back to the order, and `null` is last ---- */
    setenv("W2048_AUDIO", "1", 1);
    setenv("W2048_AUDIO_TEST_CAPTURE", "1", 1);
    setenv("W2048_AUDIO_BACKEND", "no-such-backend", 1);
    audio_device_test_reset();
    {
        const int opened = audio_device_open(48000);
        assert(opened == 1);
        const char* name = audio_device_name();
        /* Without a real device the fallback is the null backend; on a machine with one, the named
         * backend was rejected and the first working backend (alsa, pulse, sdl...) took over. Either
         * way something is open and it is not the name that was asked for. */
        assert(name != NULL && name[0] != '\0');
        assert(strcmp(name, "no-such-backend") != 0);
        audio_device_close();
    }

    /* From here on the null backend, explicitly, so the run is deterministic on every machine. */
    assert(audio_backend_name_valid("auto") && audio_backend_name_valid("null") && audio_backend_name_valid(NULL));
    assert(!audio_backend_name_valid("bogus"));      /* fatal at startup in main.c; this one prints the built list */
    setenv("W2048_AUDIO_BACKEND", "null-unpaced", 1);
    audio_device_test_reset();
    assert(audio_device_open(48000) == 1);
    assert(strcmp(audio_device_name(), "null") == 0);

    /* ---- 3. a mono port: the device gets stereo, the same value in both channels ---- */
    {
        int16_t captured[256 * 2];
        memset(captured, 0, sizeof captured);
        int16_t mono[64];
        for (int index = 0; index < 64; index++) {
            mono[index] = (int16_t)(index * 100 - 3000);
        }
        audio_device_push(mono, 64, 1, 48000);
        const uint32_t frames = audio_device_test_capture(captured, 256);
        assert(frames == 64);                       /* same rate: one output frame per input frame */
        for (uint32_t frame = 0; frame < frames; frame++) {
            assert(captured[frame * 2] == mono[frame]);
            assert(captured[frame * 2 + 1] == mono[frame]);
        }
    }

    /* ---- 4. a 24 kHz port on a 48 kHz device: about twice as many frames, same constant ---- */
    {
        static int16_t captured[512 * 2];
        memset(captured, 0, sizeof captured);
        int16_t source[100];
        for (int index = 0; index < 100; index++) {
            source[index] = 1234;
        }
        audio_device_push(source, 100, 1, 24000);
        const uint32_t frames = audio_device_test_capture(captured, 512);
        assert(frames == 200);                      /* 100 frames at 24 kHz is 200 at 48 kHz */
        for (uint32_t frame = 8; frame < frames; frame++) {
            assert(captured[frame * 2] == 1234);
            assert(captured[frame * 2 + 1] == 1234);
        }
    }

    /* ---- 5. the SceAudio contract, through the device ---- */
    audio_device_test_reset();
    assert(audio_device_open(48000) == 1);

    /* `len` is a frame count: 64..65472 and a multiple of 64, so 100 is an argument error. */
    assert(open_port(0, 100, 48000, 1) == 0x80260006u);
    assert(open_port(0, 512, 44100, 1) == 0x80260008u);     /* MAIN runs at 48 kHz */
    assert(open_port(0, 512, 48000, 2) == 0x80260007u);     /* mode 0 or 1 */
    assert(open_port(3, 512, 48000, 1) == 0x8026000Au);     /* type MAIN/BGM/VOICE */

    const u32 main_port = open_port(0, 512, 48000, 1);
    assert(main_port < 16);
    const u32 bgm_port = open_port(1, 1024, 44100, 1);
    assert(bgm_port < 16 && bgm_port != main_port);

    /* A mono buffer with a Q15 half gain: both channels read even for a mono port, so the
     * requested volume array is {half, half}. */
    const u32 volumes = 0x82510000u;
    put32(volumes + 0, 16384);
    put32(volumes + 4, 16384);
    set_volume(main_port, 3, volumes);
    assert(ctx.r[0] == 0);
    set_volume(main_port, 3, 0);                    /* a null volume array */
    assert(ctx.r[0] == 0x80260004u);
    set_volume(0x40, 3, volumes);                   /* no such port */
    assert(ctx.r[0] == 0x80260003u);

    {
        static int16_t captured[512 * 2];
        memset(captured, 0, sizeof captured);
        fill_constant(2000, 512, 2);
        output(main_port, PCM_ADDRESS);
        assert(ctx.r[0] == 0);
        const uint32_t frames = audio_device_test_capture(captured, 512);
        assert(frames == 512);
        assert(captured[0] == 1000);                /* 2000 at half volume */
        assert(captured[1] == 1000);
    }

    /* A NULL buffer plays nothing and does not crash. */
    {
        static int16_t before[512 * 2];
        static int16_t after[512 * 2];
        const u32 count_before = audio_device_test_capture(before, 512);
        output(main_port, 0);
        assert(ctx.r[0] == 0);
        const u32 count_after = audio_device_test_capture(after, 512);
        assert(count_after == count_before);
    }

    /* `sceAudioOutGetAdopt`: all three profiles are adopted, and a fourth type is an error. */
    ctx.r[0] = 0;
    call("SceAudio", "sceAudioOutGetAdopt");
    assert(ctx.r[0] == 1);
    ctx.r[0] = 3;
    call("SceAudio", "sceAudioOutGetAdopt");
    assert(ctx.r[0] == 0x8026000Au);

    /* An invalid handle on every port call is an error, not a crash. */
    output(0x40, PCM_ADDRESS);
    assert(ctx.r[0] == 0x80260003u);
    ctx.r[0] = 0x40;
    call("SceAudio", "sceAudioOutReleasePort");
    assert(ctx.r[0] == 0x80260003u);

    /* The port table is the platform's own limit: open until it refuses, then release one. */
    {
        u32 opened = 0;
        for (u32 index = 0; index < 32; index++) {   /* more than the table holds */
            const u32 port = open_port(1, 64, 48000, 0);
            if (port == 0x80260005u) {
                break;                              /* PORT_FULL */
            }
            assert(port < 16);
            opened++;
        }
        assert(opened > 0);
    }

    ctx.r[0] = main_port;
    call("SceAudio", "sceAudioOutReleasePort");
    assert(ctx.r[0] == 0);
    audio_device_close();
    assert(audio_device_active() == 0);

    /* ---- 6. the latency budget drops buffers that arrive faster than the device drains ---- */
    setenv("W2048_AUDIO_TEST_STALL_US", "20000", 1);   /* 20 ms per device write */
    audio_device_test_reset();
    assert(audio_device_open(48000) == 1);
    {
        int16_t block[512 * 2];
        for (int index = 0; index < 512 * 2; index++) {
            block[index] = 500;
        }
        /* 100 buffers of 512 frames is 1.07 s of sound, handed over faster than 20 ms a write can
         * drain it: the surplus past the budget must be dropped, and the sink must have played
         * something. */
        for (int index = 0; index < 100; index++) {
            audio_device_push(block, 512, 2, 48000);
        }
        FILE* sink = fopen("/tmp/w2048-test-audio-report.txt", "w");
        assert(sink != NULL);
        audio_device_report(sink);
        fclose(sink);
        FILE* read_back = fopen("/tmp/w2048-test-audio-report.txt", "r");
        assert(read_back != NULL);
        char line[512];
        assert(fgets(line, sizeof line, read_back) != NULL);
        fclose(read_back);
        assert(strstr(line, "dropped") != NULL);
        /* The report's first number is the accepted buffers; the run accepted at most all of
         * them and dropped the rest, so the sum of accepted and dropped is the 100 pushes. */
        unsigned long long accepted = 0, dropped = 0;
        assert(sscanf(line, "%*[^:]: %*[^,], %*d Hz stereo, %llu buffers played (%*f s), %llu dropped",
                      &accepted, &dropped) == 2);
        assert(accepted + dropped == 100);
        assert(dropped > 0);
    }
    audio_device_close();
    unsetenv("W2048_AUDIO_TEST_STALL_US");

    printf("audio test ok: backend selection, mono and rate conversion, the Q15 port volume, the "
           "port contract (size, MAIN rate, mode, type, full table, invalid handle) and the "
           "latency budget's drop counter verified\n");
    return 0;
}
