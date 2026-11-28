// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

/* The `coreaudio` backend: AudioQueue, which is macOS's simplest blocking-friendly output API.
 *
 * A queue of small buffers, each filled by `write` and handed to the system; the queue's own
 * callback marks a buffer free and wakes a waiter. `write` therefore blocks until the queue has a
 * free buffer, which is what paces the pump thread - the same contract as every other backend.
 *
 * The format is the guest's: 16-bit signed integer, interleaved, stereo, at the port's rate. The
 * system resamples to the output device as it does for every other application.
 */
#include "audio_device.h"

#ifdef __APPLE__

#include <AudioToolbox/AudioToolbox.h>
#include <stdlib.h>
#include <string.h>

#define CA_BUFFERS 4
#define CA_FRAMES 1024             /* per queue buffer, ~21 ms at 48 kHz */

static struct {
    AudioQueueRef queue;
    AudioQueueBufferRef buffers[CA_BUFFERS];
    int free_buffer[CA_BUFFERS];
    uint32_t rate;
    uint32_t waiting;              /* buffers that have been handed to the system */
} ca;

static void ca_callback(void* user, AudioQueueRef queue, AudioQueueBufferRef buffer) {
    (void)user;
    (void)queue;
    for (int index = 0; index < CA_BUFFERS; index++) {
        if (ca.buffers[index] == buffer) {
            ca.free_buffer[index] = 1;
            if (ca.waiting > 0) {
                ca.waiting--;
            }
            break;
        }
    }
}

static int ca_open(uint32_t rate) {
    AudioStreamBasicDescription format;
    memset(&format, 0, sizeof format);
    format.mSampleRate = rate;
    format.mFormatID = kAudioFormatLinearPCM;
    format.mFormatFlags = kAudioFormatFlagIsSignedInteger | kAudioFormatFlagIsPacked;
    format.mChannelsPerFrame = 2;
    format.mBitsPerChannel = 16;
    format.mFramesPerPacket = 1;
    format.mBytesPerFrame = 4;
    format.mBytesPerPacket = 4;
    OSStatus status = AudioQueueNewOutput(&format, ca_callback, NULL, NULL, NULL, 0, &ca.queue);
    if (status != noErr) {
        fprintf(stderr, "audio: coreaudio: AudioQueueNewOutput failed (%d)\n", (int)status);
        ca.queue = NULL;
        return 0;
    }
    for (int index = 0; index < CA_BUFFERS; index++) {
        status = AudioQueueAllocateBuffer(ca.queue, CA_FRAMES * format.mBytesPerFrame,
                                          &ca.buffers[index]);
        if (status != noErr) {
            fprintf(stderr, "audio: coreaudio: AudioQueueAllocateBuffer failed (%d)\n", (int)status);
            AudioQueueDispose(ca.queue, true);
            ca.queue = NULL;
            return 0;
        }
        memset(ca.buffers[index]->mAudioData, 0, CA_FRAMES * format.mBytesPerFrame);
        ca.buffers[index]->mAudioDataByteSize = CA_FRAMES * format.mBytesPerFrame;
        AudioQueueEnqueueBuffer(ca.queue, ca.buffers[index], 0, NULL);
        ca.free_buffer[index] = 1;
    }
    /* The queue runs while we fill; a buffer the system is playing is not free, and `write`
     * hands over only free ones - so the first `CA_BUFFERS` writes are silence-then-sound. */
    status = AudioQueueStart(ca.queue, NULL);
    if (status != noErr) {
        fprintf(stderr, "audio: coreaudio: AudioQueueStart failed (%d)\n", (int)status);
        AudioQueueDispose(ca.queue, true);
        ca.queue = NULL;
        return 0;
    }
    ca.rate = rate;
    ca.waiting = 0;
    return 1;
}

static int ca_write(const int16_t* frames, uint32_t count) {
    if (ca.queue == NULL || count == 0) {
        return 0;
    }
    uint32_t done = 0;
    while (done < count) {
        /* Find a free buffer; the callback returns them in the order they were played. */
        int slot = -1;
        while (slot < 0) {
            for (int index = 0; index < CA_BUFFERS; index++) {
                if (ca.free_buffer[index]) {
                    slot = index;
                    break;
                }
            }
            if (slot < 0) {
                /* Idle until the system has played something: 500 us is one twentieth of the
                 * smallest buffer, so this cannot starve the queue. */
                struct timespec pause = { 0, 500000 };
                nanosleep(&pause, NULL);
            }
        }
        const uint32_t take = count - done < CA_FRAMES ? count - done : CA_FRAMES;
        AudioQueueBufferRef buffer = ca.buffers[slot];
        const uint32_t bytes = take * 2 * (uint32_t)sizeof(int16_t);
        memcpy(buffer->mAudioData, frames + (size_t)done * 2, bytes);
        if (take < CA_FRAMES) {
            memset((unsigned char*)buffer->mAudioData + bytes, 0,
                   (size_t)(CA_FRAMES - take) * 2 * sizeof(int16_t));
        }
        buffer->mAudioDataByteSize = CA_FRAMES * 2 * (uint32_t)sizeof(int16_t);
        ca.free_buffer[slot] = 0;
        if (AudioQueueEnqueueBuffer(ca.queue, buffer, 0, NULL) != noErr) {
            ca.free_buffer[slot] = 1;
            return 0;
        }
        ca.waiting++;
        done += take;
    }
    return 1;
}

static void ca_close(void) {
    if (ca.queue != NULL) {
        AudioQueueStop(ca.queue, true);
        AudioQueueDispose(ca.queue, true);
        ca.queue = NULL;
    }
    memset(ca.free_buffer, 0, sizeof ca.free_buffer);
    ca.waiting = 0;
}

const AudioBackend audio_backend_coreaudio = { "coreaudio", ca_open, ca_write, ca_close };

#else

static int ca_open(uint32_t rate) {
    (void)rate;
    return 0;
}
static int ca_write(const int16_t* frames, uint32_t count) {
    (void)frames;
    (void)count;
    return 0;
}
static void ca_close(void) {}

const AudioBackend audio_backend_coreaudio = { "coreaudio", ca_open, ca_write, ca_close };

#endif
