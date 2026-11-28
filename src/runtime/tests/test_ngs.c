// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

/* Test for the NGS engine (src/runtime/ngs.c).
 *
 * The engine is what turns the game's sound system into PCM: a system, racks of voices, a patch
 * between them, a player module with guest buffers, and `SystemUpdate` mixing one granule into the
 * master buss, whose `GetStateData` is what the game's audio thread copies out. Checked here
 * without the game:
 *
 *   - the sizing calls answer a size the guest can allocate;
 *   - a rack of *more voices than the old fixed table held* (600) is fully handed out, so a
 *     bookkeeping table cannot silently refuse an id (GUARDRAILS 88);
 *   - a mono 48 kHz player patched into a master buss reaches the master's state data unchanged
 *     (the signal path, end to end, not just "some bytes moved");
 *   - a voice's player state counts source samples, and `GetInfo` reports it ACTIVE;
 *   - `VoiceKeyOff` on a voice without an envelope stops it;
 *   - `sceNgsAT9GetSectionDetails` answers the superframe range for a valid configuration and
 *     refuses an invalid one;
 *   - a NULL voice handle is an error, not a crash.
 *
 * The engine allocates its handle records in the guest heap, so `memory_init` has to have run.
 */
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#include "guest.h"
#include "gxm.h"
#include "hle.h"
#include "memory.h"
#include "thread.h"

static u8* region;
static GuestCtx ctx;

static const HleEntry* entry(const char* name) {
    const HleEntry* found = hle_lookup("SceNgs", name);
    assert(found != NULL);
    return found;
}

static u32 put32(u32 address, u32 value) {
    memcpy(region + address, &value, sizeof value);
    return address;
}

static u32 put16(u32 address, u16 value) {
    memcpy(region + address, &value, sizeof value);
    return address;
}

static u32 get32(u32 address) {
    u32 value = 0;
    memcpy(&value, region + address, sizeof value);
    return value;
}

static u32 get16(u32 address) {
    u16 value = 0;
    memcpy(&value, region + address, sizeof value);
    return value;
}

static void put_float(u32 address, float value) { memcpy(region + address, &value, sizeof value); }
static float get_float(u32 address) {
    float value = 0;
    memcpy(&value, region + address, sizeof value);
    return value;
}

/* SceNgsParamsDescriptor id for the PCM player's parameter block: MAKE_PARAMS_ID(0x5CE6, 1, 1) is
 * 0x01015CE6 (ngs/modules/pcm_player.h: SCE_NGS_PLAYER_PARAMS_STRUCT_ID). */
#define PLAYER_PARAMS_ID 0x01015CE6u

/* The player block's layout, from the SDK's `SceNgsPlayerParams` (pcm_player.h): a descriptor, four
 * 12-byte buffer records, then frequency, scalar, lead-in, limit, start byte, channels, the channel
 * map, the type and the start buffer. This test writes the *documented* offsets, not the ones the
 * engine happens to read, so a disagreement shows up as a silence rather than as agreement. */
#define PL_DESC 0
#define PL_BUF(index) (8 + 12 * (index))
#define PL_FREQUENCY 56
#define PL_SCALAR 60
#define PL_LEAD_IN 64
#define PL_LIMIT 68
#define PL_START_BYTE 72
#define PL_CHANNELS 76
#define PL_CHANNEL_MAP 77
#define PL_TYPE 79
#define PL_START_BUFFER 81

static u32 make_pcm_player(u32 voice, u32 data, u32 bytes, u32 channels) {
    /* Lock the player module's parameter block (module 0), fill it, unlock it. */
    const u32 out = 0x82100000u;
    memset(region + out, 0, 16);
    ctx.r[0] = voice;
    ctx.r[1] = 0;
    ctx.r[2] = 0;
    ctx.r[3] = out;
    entry("sceNgsVoiceLockParams")->impl(&ctx);
    assert(ctx.r[0] == 0);
    const u32 block = get32(out);
    const u32 size = get32(out + 4);
    assert(block != 0 && size >= 84);

    memset(region + block, 0, size);
    put32(block + PL_DESC, PLAYER_PARAMS_ID);
    put32(block + PL_DESC + 4, 84);
    put32(block + PL_BUF(0), data);
    put32(block + PL_BUF(0) + 4, bytes);
    put16(block + PL_BUF(0) + 8, (u16)0xFFFF);     /* loop for ever: -1 */
    put16(block + PL_BUF(0) + 10, (u16)0xFFFF);    /* no next buffer: -1 */
    put_float(block + PL_FREQUENCY, 48000.0f);
    put_float(block + PL_SCALAR, 1.0f);
    region[block + PL_CHANNELS] = (u8)channels;
    region[block + PL_CHANNEL_MAP] = 0;
    region[block + PL_CHANNEL_MAP + 1] = (u8)(channels > 1 ? 1 : 0);
    region[block + PL_TYPE] = 0;                   /* PCM s16 */
    region[block + PL_START_BUFFER] = 0;

    ctx.r[0] = voice;
    ctx.r[1] = 0;
    entry("sceNgsVoiceUnlockParams")->impl(&ctx);
    assert(ctx.r[0] == 0);
    return block;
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

    /* ---- the system: sizing, init, and one rack more voices than the old fixed table held ---- */
    const u32 params = 0x82000000u;
    put32(params + 0, 8);          /* max racks */
    put32(params + 4, 640);        /* max voices */
    put32(params + 8, 512);        /* granularity, samples per update */
    put32(params + 12, 48000);     /* sample rate */
    put32(params + 16, 0);         /* reserved */

    const u32 size_out = 0x82000100u;
    memset(region + size_out, 0, 8);
    ctx.r[0] = params;
    ctx.r[1] = size_out;
    entry("sceNgsSystemGetRequiredMemorySize")->impl(&ctx);
    assert(ctx.r[0] == 0);
    const u32 system_bytes = get32(size_out);
    assert(system_bytes >= 0x1000);

    const u32 system_buffer = 0x82100000u;
    const u32 system_handle = 0x82000200u;
    memset(region + system_buffer, 0, system_bytes < 0x10000 ? system_bytes : 0x10000);
    put32(system_handle, 0);
    ctx.r[0] = system_buffer;
    ctx.r[1] = system_bytes;
    ctx.r[2] = params;
    ctx.r[3] = system_handle;
    entry("sceNgsSystemInit")->impl(&ctx);
    assert(ctx.r[0] == 0);
    const u32 system = get32(system_handle);
    assert(system != 0);

    /* A master buss: one voice, two channels per voice. */
    const u32 master_definition = 0x82000300u;
    ctx.r[0] = 0;
    entry("sceNgsVoiceDefGetMasterBuss")->impl(&ctx);
    put32(master_definition, ctx.r[0]);
    assert(get32(master_definition) != 0);

    const u32 rack_master = 0x82000310u;
    const u32 rack_buffer = 0x82110000u;
    memset(region + rack_buffer, 0, 0x1000);
    put32(master_definition + 4, 1);         /* voice count */
    put32(master_definition + 8, 2);         /* channels per voice */
    put32(master_definition + 12, 0);        /* max patches per input */
    put32(master_definition + 16, 4);        /* patches per output */
    ctx.r[0] = system;
    ctx.r[1] = rack_buffer;
    ctx.r[2] = master_definition;
    ctx.r[3] = rack_master;
    entry("sceNgsRackInit")->impl(&ctx);
    assert(ctx.r[0] == 0);
    const u32 master_rack = get32(rack_master);
    assert(master_rack != 0);

    const u32 voice_out = 0x82000320u;
    ctx.r[0] = master_rack;
    ctx.r[1] = 0;
    ctx.r[2] = voice_out;
    entry("sceNgsRackGetVoiceHandle")->impl(&ctx);
    assert(ctx.r[0] == 0);
    const u32 master_voice = get32(voice_out);
    assert(master_voice != 0);

    /* ---- 600 voices in one rack: the table grows, so every handle is real ---- */
    {
        const u32 definition = 0x82000400u;
        ctx.r[0] = 0;
        entry("sceNgsVoiceDefGetScreamVoice")->impl(&ctx);
        put32(definition, ctx.r[0]);
        put32(definition + 4, 600);
        put32(definition + 8, 2);
        put32(definition + 12, 0);
        put32(definition + 16, 1);
        const u32 rack_out = 0x82000410u;
        const u32 buffer = 0x82120000u;
        memset(region + buffer, 0, 0x4000);
        ctx.r[0] = system;
        ctx.r[1] = buffer;
        ctx.r[2] = definition;
        ctx.r[3] = rack_out;
        entry("sceNgsRackInit")->impl(&ctx);
        assert(ctx.r[0] == 0);
        const u32 rack = get32(rack_out);
        assert(rack != 0);
        u32 seen = 0;
        for (u32 index = 0; index < 600; index++) {
            const u32 handle_out = 0x82000500u;
            put32(handle_out, 0);
            ctx.r[0] = rack;
            ctx.r[1] = index;
            ctx.r[2] = handle_out;
            entry("sceNgsRackGetVoiceHandle")->impl(&ctx);
            assert(ctx.r[0] == 0);
            assert(get32(handle_out) != 0);
            seen++;
        }
        assert(seen == 600);
        /* Past the voice count is an error, not a crash and not a zero handle. */
        ctx.r[0] = rack;
        ctx.r[1] = 600;
        ctx.r[2] = 0x82000500u;
        entry("sceNgsRackGetVoiceHandle")->impl(&ctx);
        assert(ctx.r[0] == 0x804a0005u);
    }

    /* ---- the signal path: a mono player -> patch -> master buss ---- */
    const u32 player_rack_out = 0x82000600u;
    {
        const u32 definition = 0x82000610u;
        ctx.r[0] = 0;
        entry("sceNgsVoiceDefGetScreamVoice")->impl(&ctx);
        put32(definition, ctx.r[0]);
        put32(definition + 4, 1);
        put32(definition + 8, 2);
        put32(definition + 12, 0);
        put32(definition + 16, 4);
        const u32 buffer = 0x82130000u;
        memset(region + buffer, 0, 0x1000);
        ctx.r[0] = system;
        ctx.r[1] = buffer;
        ctx.r[2] = definition;
        ctx.r[3] = player_rack_out;
        entry("sceNgsRackInit")->impl(&ctx);
        assert(ctx.r[0] == 0);
    }
    const u32 player_rack = get32(player_rack_out);
    assert(player_rack != 0);
    const u32 player_voice_out = 0x82000620u;
    ctx.r[0] = player_rack;
    ctx.r[1] = 0;
    ctx.r[2] = player_voice_out;
    entry("sceNgsRackGetVoiceHandle")->impl(&ctx);
    assert(ctx.r[0] == 0);
    const u32 player_voice = get32(player_voice_out);
    assert(player_voice != 0);

    /* A constant 0.25 full scale, mono, 48 kHz: through a unity patch the master's granule must
     * carry exactly that value once the resampler's window has filled. */
    const u32 pcm = 0x82200000u;
    const u32 pcm_frames = 4096;
    for (u32 frame = 0; frame < pcm_frames; frame++) {
        put16(pcm + frame * 2, (u16)(s16)8192);
    }
    make_pcm_player(player_voice, pcm, pcm_frames * 2, 1);

    const u32 patch_info = 0x82000700u;
    put32(patch_info + 0, player_voice);    /* source voice */
    put32(patch_info + 4, 0);               /* source output index */
    put32(patch_info + 8, 0);               /* source output sub index */
    put32(patch_info + 12, master_voice);   /* destination voice */
    put32(patch_info + 16, 0);              /* destination input index */
    const u32 patch_out = 0x82000710u;
    ctx.r[0] = patch_info;
    ctx.r[1] = patch_out;
    entry("sceNgsPatchCreateRouting")->impl(&ctx);
    assert(ctx.r[0] == 0);
    const u32 patch = get32(patch_out);
    assert(patch != 0);

    {
        const u32 route = 0x82000720u;
        memset(region + route, 0xAA, 32);
        ctx.r[0] = patch;
        ctx.r[1] = route;
        entry("sceNgsPatchGetInfo")->impl(&ctx);
        assert(ctx.r[0] == 0);
        assert(get32(route) == 2);          /* output channels */
        assert(get32(route + 4) == 2);      /* input channels */
        assert(get_float(route + 8) == 1.0f);       /* matrix[0][0]: unity on the diagonal */
        assert(get_float(route + 12) == 0.0f);
        assert(get_float(route + 20) == 1.0f);
    }

    ctx.r[0] = player_voice;
    entry("sceNgsVoicePlay")->impl(&ctx);
    assert(ctx.r[0] == 0);

    const u32 granule = 0x82300000u;
    for (int update = 0; update < 4; update++) {
        memset(region + granule, 0, 512 * 4);
        ctx.r[0] = system;
        entry("sceNgsSystemUpdate")->impl(&ctx);
        assert(ctx.r[0] == 0);
        ctx.r[0] = master_voice;
        ctx.r[1] = 0;
        ctx.r[2] = granule;
        ctx.r[3] = 512 * 4;
        entry("sceNgsVoiceGetStateData")->impl(&ctx);
        assert(ctx.r[0] == 0);
    }

    /* The master's granule is stereo s16 at the system rate; every sample well inside the window
     * must be the player's constant. The first eight are the resampler's window filling. */
    {
        s32 loudest = 0;
        for (u32 sample = 0; sample < 512 * 2; sample++) {
            const s16 value = (s16)get16(granule + sample * 2);
            const s32 magnitude = value < 0 ? -value : value;
            if (magnitude > loudest) {
                loudest = magnitude;
            }
        }
        /* The engine scales by 32767 on the way out, so 0.25 full scale prints as 8191 or 8192
         * (and 8192 in is 0.25 exactly) - the +-1 is the engine's scaling, not a signal error. */
        assert(loudest >= 8191 && loudest <= 8192);
        for (u32 frame = 32; frame < 512; frame++) {
            const s16 left = (s16)get16(granule + frame * 4);
            const s16 right = (s16)get16(granule + frame * 4 + 2);
            assert(left >= 8191 && left <= 8192);
            assert(right == left);           /* a mono source reaches both channels */
        }
    }

    /* The player's own state counts what it consumed, and GetInfo says it is playing. */
    {
        const u32 states = 0x82400000u;
        memset(region + states, 0, 24);
        ctx.r[0] = player_voice;
        ctx.r[1] = 0;
        ctx.r[2] = states;
        ctx.r[3] = 24;
        entry("sceNgsVoiceGetStateData")->impl(&ctx);
        assert(ctx.r[0] == 0);
        assert(get32(states + 8) > 0);               /* samples generated since key on */
        assert(get32(states + 12) > 0);              /* bytes consumed since key on */

        const u32 info = 0x82400100u;
        memset(region + info, 0xAA, 24);
        ctx.r[0] = player_voice;
        ctx.r[1] = info;
        entry("sceNgsVoiceGetInfo")->impl(&ctx);
        assert(ctx.r[0] == 0);
        assert((get32(info) & 1u) != 0);             /* SCE_NGS_VOICE_STATE_ACTIVE */
        assert(get32(info + 20) > 0);                /* update calls active */
    }

    /* A parameter block reports no out-of-range values: an empty message. */
    {
        const u32 message = 0x82400200u;
        memset(region + message, 0xAA, 8);
        ctx.r[0] = player_voice;
        ctx.r[1] = 0;
        ctx.r[2] = message;
        entry("sceNgsVoiceGetParamsOutOfRange")->impl(&ctx);
        assert(ctx.r[0] == 0);
        assert(region[message] == 0);
    }

    /* Key-off on a voice with no envelope module stops it at once. */
    ctx.r[0] = player_voice;
    entry("sceNgsVoiceKeyOff")->impl(&ctx);
    assert(ctx.r[0] == 0);
    {
        const u32 info = 0x82400300u;
        memset(region + info, 0xAA, 24);
        ctx.r[0] = player_voice;
        ctx.r[1] = info;
        entry("sceNgsVoiceGetInfo")->impl(&ctx);
        assert((get32(info) & 1u) == 0);             /* no longer ACTIVE */
    }

    /* A stale handle is an error code, not a crash. */
    ctx.r[0] = 0xDEADBEEFu;
    ctx.r[1] = 0;
    ctx.r[2] = 0x82400400u;
    ctx.r[3] = 24;
    entry("sceNgsVoiceGetStateData")->impl(&ctx);
    assert(ctx.r[0] == 0x804a0005u);

    /* ---- ATRAC9 section details: the whole superframe range covering a sample interval ---- */
    {
        /* Byte 0 is the 0xFE marker; byte 1's high nibble is the sample-rate code (2 -> 128 samples
         * per frame); byte 2 gives the frame's size in bytes as ((b2 << 3) | (b3 >> 5)) + 1; byte
         * 3's bits 3-4 are the superframe's frame count (0 -> one frame). */
        const u32 config = 0x000000FEu | (0x20u << 8) | (0x0Fu << 16);
        const u32 samples_per_frame = 128;
        const u32 frame_bytes = (0x0Fu << 3) + 1;
        const u32 at9 = 0x82400500u;
        const u32 start_sample = 0, requested = 1000;
        memset(region + at9, 0xAA, 16);
        ctx.r[0] = start_sample;
        ctx.r[1] = requested;
        ctx.r[2] = config;
        ctx.r[3] = at9;
        entry("sceNgsAT9GetSectionDetails")->impl(&ctx);
        assert(ctx.r[0] == 0);
        const u32 start_byte = get32(at9);
        const u32 bytes = get32(at9 + 4);
        const s32 start_skip = (s16)get16(at9 + 8);
        const s32 end_skip = (s16)get16(at9 + 10);
        /* The answer must cover the interval exactly: the skips plus the request are the whole
         * range it returns, and the byte range is that many frames. This is the invariant a caller
         * relies on (it reads `bytes` and drops `start_skip` decoded samples), not a copy of the
         * implementation's arithmetic. */
        const u32 frames = bytes / frame_bytes;
        assert(frames >= 1);
        assert(bytes % frame_bytes == 0);
        assert(start_byte == (start_sample / samples_per_frame) * frame_bytes);
        assert(start_skip == (s32)(start_sample % samples_per_frame));
        assert((u32)(start_skip + (s32)requested + end_skip) == frames * samples_per_frame);
        assert(end_skip >= 0 && end_skip < (s32)samples_per_frame);
        assert(get32(at9 + 12) == 0);                 /* one frame per superframe */

        /* The low byte of a config word must be 0xFE. */
        ctx.r[0] = 0;
        ctx.r[1] = 0;
        ctx.r[2] = 0x00000012u;
        ctx.r[3] = at9;
        entry("sceNgsAT9GetSectionDetails")->impl(&ctx);
        assert(ctx.r[0] == 0x804a0005u);
    }

    /* ---- the system's own teardown and the run's tally ---- */
    ctx.r[0] = system;
    entry("sceNgsSystemRelease")->impl(&ctx);
    assert(ctx.r[0] == 0);
    ngs_report(stdout);

    printf("ngs test ok: system sizing, 600-voice rack growth, a mono player through a patch into "
           "the master buss (sample-exact), player state and voice info, key-off, AT9 section "
           "details and stale handles verified\n");
    return 0;
}
