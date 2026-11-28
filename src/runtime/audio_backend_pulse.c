// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

/* The `pulse` backend: PulseAudio's simple API, through `libpulse-simple.so.0`.
 *
 * Loaded with `dlopen` for the same reasons as the ALSA backend: a run-time choice, no build
 * dependency, and a machine without PulseAudio simply tries the next backend. PulseAudio is the
 * usual Linux desktop sound server, and going through it is what lets the game's audio appear in
 * the desktop mixer with a name of its own.
 *
 * `pa_simple_write` blocks while the server's buffer is full, so it paces the pump thread.
 *
 * `W2048_AUDIO_DEVICE=<sink>` picks the sink ("@DEFAULT_SINK@" otherwise).
 */
#include "audio_device.h"

#include <stddef.h>
#include <stdlib.h>

#if defined(__linux__) || defined(__unix__) || defined(__APPLE__)

#include <dlfcn.h>

typedef struct pa_simple pa_simple;
typedef struct {
    int format;
    uint32_t rate;
    uint8_t channels;
} pa_sample_spec;

#define PA_SAMPLE_S16LE 3
#define PA_STREAM_PLAYBACK 1

typedef pa_simple* (*pa_simple_new_fn)(const char*, const char*, int, const char*, const char*,
                                       const pa_sample_spec*, const void*, const void*, int*);
typedef int (*pa_simple_write_fn)(pa_simple*, const void*, size_t, int*);
typedef int (*pa_simple_drain_fn)(pa_simple*, int*);
typedef void (*pa_simple_free_fn)(pa_simple*);
typedef const char* (*pa_strerror_fn)(int);

static struct {
    void* library;
    pa_simple* stream;
    pa_simple_new_fn create;
    pa_simple_write_fn write;
    pa_simple_drain_fn drain;
    pa_simple_free_fn destroy;
    pa_strerror_fn strerror;
} pulse;

static int pulse_load(void) {
    if (pulse.library != NULL) {
        return 1;
    }
    pulse.library = dlopen("libpulse-simple.so.0", RTLD_NOW);
    if (pulse.library == NULL) {
        pulse.library = dlopen("libpulse-simple.so", RTLD_NOW);
    }
    if (pulse.library == NULL) {
        return 0;
    }
    pulse.create = (pa_simple_new_fn)dlsym(pulse.library, "pa_simple_new");
    pulse.write = (pa_simple_write_fn)dlsym(pulse.library, "pa_simple_write");
    pulse.drain = (pa_simple_drain_fn)dlsym(pulse.library, "pa_simple_drain");
    pulse.destroy = (pa_simple_free_fn)dlsym(pulse.library, "pa_simple_free");
    pulse.strerror = (pa_strerror_fn)dlsym(pulse.library, "pa_strerror");
    if (pulse.create == NULL || pulse.write == NULL || pulse.destroy == NULL) {
        dlclose(pulse.library);
        pulse.library = NULL;
        return 0;
    }
    return 1;
}

static int pulse_open(uint32_t rate) {
    if (!pulse_load()) {
        return 0;
    }
    const char* sink = getenv("W2048_AUDIO_DEVICE");
    if (sink == NULL || sink[0] == '\0') {
        sink = "@DEFAULT_SINK@";
    }
    pa_sample_spec spec;
    spec.format = PA_SAMPLE_S16LE;
    spec.rate = rate;
    spec.channels = 2;
    int error = 0;
    pulse.stream = pulse.create(NULL /* default server */, "WipEout 2048", PA_STREAM_PLAYBACK, sink,
                                "audio out", &spec, NULL, NULL, &error);
    if (pulse.stream == NULL) {
        fprintf(stderr, "audio: pulse: pa_simple_new: %s\n",
                pulse.strerror != NULL ? pulse.strerror(error) : "failed");
        return 0;
    }
    return 1;
}

static int pulse_write(const int16_t* frames, uint32_t count) {
    if (pulse.stream == NULL || pulse.write == NULL) {
        return 0;
    }
    int error = 0;
    if (pulse.write(pulse.stream, frames, (size_t)count * 2 * sizeof(int16_t), &error) < 0) {
        fprintf(stderr, "audio: pulse: pa_simple_write: %s\n",
                pulse.strerror != NULL ? pulse.strerror(error) : "failed");
        return 0;
    }
    return 1;
}

static void pulse_close(void) {
    if (pulse.stream != NULL) {
        if (pulse.drain != NULL) {
            int error = 0;
            pulse.drain(pulse.stream, &error);
        }
        pulse.destroy(pulse.stream);
        pulse.stream = NULL;
    }
}

const AudioBackend audio_backend_pulse = { "pulse", pulse_open, pulse_write, pulse_close };

#else

static int pulse_open(uint32_t rate) {
    (void)rate;
    return 0;
}
static int pulse_write(const int16_t* frames, uint32_t count) {
    (void)frames;
    (void)count;
    return 0;
}
static void pulse_close(void) {}

const AudioBackend audio_backend_pulse = { "pulse", pulse_open, pulse_write, pulse_close };

#endif
