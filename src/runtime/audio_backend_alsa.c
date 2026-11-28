// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

/* The `alsa` backend: the Linux kernel's own PCM interface, through `libasound.so.2`.
 *
 * Loaded with `dlopen` rather than linked: the device is a run-time choice, a machine without
 * ALSA should still run the game (the next backend is tried), and the plain build must not carry
 * an audio library dependency it never uses. The three calls this needs are stable ABI and have
 * been part of libasound for twenty years.
 *
 * `snd_pcm_writei` blocks while the buffer is full, so it *is* the pacing: the pump thread spends
 * its time there and the queue in audio_device.c stays short.
 *
 * `W2048_AUDIO_DEVICE=<name>` picks the PCM ("default" otherwise); `W2048_AUDIO_ALSA_LATENCY_US`
 * sets the device buffer (default 60 ms).
 */
#include "audio_device.h"

#include <stdlib.h>

#if defined(__linux__) || defined(__unix__) || defined(__APPLE__)

#include <dlfcn.h>

typedef struct _snd_pcm snd_pcm_t;

#define SND_PCM_STREAM_PLAYBACK 0
#define SND_PCM_FORMAT_S16_LE 2
#define SND_PCM_ACCESS_RW_INTERLEAVED 3

typedef int (*snd_pcm_open_fn)(snd_pcm_t**, const char*, int, int);
typedef int (*snd_pcm_set_params_fn)(snd_pcm_t*, int, int, unsigned, unsigned, int, unsigned);
typedef long (*snd_pcm_writei_fn)(snd_pcm_t*, const void*, unsigned long);
typedef int (*snd_pcm_recover_fn)(snd_pcm_t*, int, int);
typedef int (*snd_pcm_drain_fn)(snd_pcm_t*);
typedef int (*snd_pcm_close_fn)(snd_pcm_t*);
typedef const char* (*snd_strerror_fn)(int);

static struct {
    void* library;
    snd_pcm_t* pcm;
    snd_pcm_open_fn open;
    snd_pcm_set_params_fn set_params;
    snd_pcm_writei_fn writei;
    snd_pcm_recover_fn recover;
    snd_pcm_drain_fn drain;
    snd_pcm_close_fn close;
    snd_strerror_fn strerror;
    int said_short_write;
} alsa;

static int alsa_load(void) {
    if (alsa.library != NULL) {
        return 1;
    }
    alsa.library = dlopen("libasound.so.2", RTLD_NOW);
    if (alsa.library == NULL) {
        alsa.library = dlopen("libasound.so", RTLD_NOW);
    }
    if (alsa.library == NULL) {
        return 0;
    }
    alsa.open = (snd_pcm_open_fn)dlsym(alsa.library, "snd_pcm_open");
    alsa.set_params = (snd_pcm_set_params_fn)dlsym(alsa.library, "snd_pcm_set_params");
    alsa.writei = (snd_pcm_writei_fn)dlsym(alsa.library, "snd_pcm_writei");
    alsa.recover = (snd_pcm_recover_fn)dlsym(alsa.library, "snd_pcm_recover");
    alsa.drain = (snd_pcm_drain_fn)dlsym(alsa.library, "snd_pcm_drain");
    alsa.close = (snd_pcm_close_fn)dlsym(alsa.library, "snd_pcm_close");
    alsa.strerror = (snd_strerror_fn)dlsym(alsa.library, "snd_strerror");
    if (alsa.open == NULL || alsa.set_params == NULL || alsa.writei == NULL || alsa.close == NULL) {
        dlclose(alsa.library);
        alsa.library = NULL;
        return 0;
    }
    return 1;
}

static int alsa_write(const int16_t* frames, uint32_t count);

static int alsa_open(uint32_t rate) {
    if (!alsa_load()) {
        return 0;
    }
    const char* device = getenv("W2048_AUDIO_DEVICE");
    if (device == NULL || device[0] == '\0') {
        device = "default";
    }
    const char* latency_env = getenv("W2048_AUDIO_ALSA_LATENCY_US");
    const long latency_us = latency_env != NULL ? strtol(latency_env, NULL, 10) : 60000;
    int error = alsa.open(&alsa.pcm, device, SND_PCM_STREAM_PLAYBACK, 0);
    if (error < 0) {
        fprintf(stderr, "audio: alsa: snd_pcm_open(\"%s\"): %s\n", device,
                alsa.strerror != NULL ? alsa.strerror(error) : "failed");
        alsa.pcm = NULL;
        return 0;
    }
    error = alsa.set_params(alsa.pcm, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED, 2,
                            rate, 1 /* soft resample, for a device at another rate */,
                            latency_us > 0 ? (unsigned)latency_us : 60000u);
    if (error < 0) {
        fprintf(stderr, "audio: alsa: %u Hz stereo: %s\n", rate,
                alsa.strerror != NULL ? alsa.strerror(error) : "set_params failed");
        alsa.close(alsa.pcm);
        alsa.pcm = NULL;
        return 0;
    }
    alsa.said_short_write = 0;
    /* Prime ALSA's ring buffer with 30 ms of silence to cushion initial playback jitter. */
    const uint32_t preroll_frames = rate * 30u / 1000u;
    int16_t* silence = (int16_t*)calloc((size_t)preroll_frames * 2, sizeof(int16_t));
    if (silence != NULL) {
        alsa_write(silence, preroll_frames);
        free(silence);
    }
    return 1;
}

static uint64_t alsa_underruns = 0;

static int alsa_write(const int16_t* frames, uint32_t count) {
    if (alsa.pcm == NULL || alsa.writei == NULL) {
        return 0;
    }
    uint32_t done = 0;
    while (done < count) {
        const long written = alsa.writei(alsa.pcm, frames + (size_t)done * 2, count - done);
        if (written < 0) {
            alsa_underruns++;
            if (alsa.recover != NULL && alsa.recover(alsa.pcm, (int)written, 1) >= 0) {
                continue;                    /* an underrun or a suspend: the device recovered */
            }
            fprintf(stderr, "audio: alsa: write: %s\n",
                    alsa.strerror != NULL ? alsa.strerror((int)written) : "failed");
            return 0;
        }
        if (written == 0) {
            return 1;
        }
        done += (uint32_t)written;
        if ((uint32_t)written != count - done && !alsa.said_short_write) {
            alsa.said_short_write = 1;
        }
    }
    return 1;
}

static void alsa_close(void) {
    if (alsa_underruns != 0) {
        fprintf(stderr, "audio: alsa: %llu buffer underrun%s recovered\n",
                (unsigned long long)alsa_underruns, alsa_underruns == 1 ? "" : "s");
    }
    if (alsa.pcm != NULL) {
        if (alsa.drain != NULL) {
            alsa.drain(alsa.pcm);
        }
        alsa.close(alsa.pcm);
        alsa.pcm = NULL;
    }
}

const AudioBackend audio_backend_alsa = { "alsa", alsa_open, alsa_write, alsa_close };

#else  /* not a POSIX host: the backend exists, and refuses */

static int alsa_open(uint32_t rate) {
    (void)rate;
    return 0;
}
static int alsa_write(const int16_t* frames, uint32_t count) {
    (void)frames;
    (void)count;
    return 0;
}
static void alsa_close(void) {}

const AudioBackend audio_backend_alsa = { "alsa", alsa_open, alsa_write, alsa_close };

#endif
