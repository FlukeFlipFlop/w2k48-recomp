// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

/* The host audio device: backend selection, the queue, and the thread that drains it.
 *
 * `sceAudioOutOutput` blocks until the device has taken the previous buffer, and the guest's clock
 * is virtual, so the *device* is what decides when the guest's audio thread runs. This file keeps
 * one queue of stereo frames, one pump thread, and a backend chosen at run time; everything above
 * it (hle.c) only says "here is PCM at this rate and channel count".
 *
 * Why the queue and not a direct write: a backend's write blocks, and the guest's audio thread may
 * not - the guest runs to its own clock and can produce several buffers in the time one takes to
 * play. The queue holds the difference; past a latency budget the difference is *dropped* and
 * counted rather than played late, because a deterministic run produces buffers about three times
 * faster than real time and queueing them would put the sound minutes behind the picture.
 */
#include "audio_device.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "memory.h"

/* A plain `make` build runs unpaced, so sound is off unless asked for; a live build is at real
 * time and plays. `W2048_AUDIO` overrides either way. */
#ifdef W2048_HAVE_LIVE
#define AUDIO_DEFAULT_ON 1
#else
#define AUDIO_DEFAULT_ON 0
#endif

/* The backends, defined by their own files. A backend whose platform is not this one still
 * defines its struct, with an `open` that refuses: the registry stays the same shape everywhere. */
extern const AudioBackend audio_backend_alsa;
extern const AudioBackend audio_backend_pulse;
extern const AudioBackend audio_backend_sdl;
extern const AudioBackend audio_backend_wasapi;
extern const AudioBackend audio_backend_coreaudio;
extern const AudioBackend audio_backend_null;

static const AudioBackend* const backend_order[] = {
    &audio_backend_alsa,
    &audio_backend_pulse,
    &audio_backend_sdl,
    &audio_backend_wasapi,
    &audio_backend_coreaudio,
    &audio_backend_null,          /* always opens: a counter with no speaker */
    NULL,
};

const AudioBackend* const* audio_backends(void) { return backend_order; }

#define AUDIO_PORT_MAX 16
/* Per-port ring buffer: 32768 stereo frames is ~682 ms @ 48 kHz. */
#define PORT_RING_FRAMES 32768u
/* The largest block a backend is asked to take at once (a guest granularity is 64..512 frames; a
 * BGM or voice port may ask for more). 1024 frames @ 48 kHz is ~21.3 ms, smoothing pump writes. */
#define AUDIO_WRITE_FRAMES 1024u

typedef struct {
    int open;
    int active;
    uint32_t starve_count;
    int16_t* ring;                      /* 2 * PORT_RING_FRAMES interleaved samples */
    uint32_t read, write, count;        /* frames */
    uint64_t pushed, dropped;
    struct {
        double position;
        uint32_t channels;
        uint32_t rate;
        int16_t previous[2];
        int have_previous;
    } converter;
} AudioPortState;

static AudioPortState ports[AUDIO_PORT_MAX];

static struct {
    int open;
    const AudioBackend* backend;
    uint32_t rate;
    pthread_t thread;
    pthread_mutex_t mutex;
    pthread_cond_t ready;               /* frames arrived, or quit */
    int quit;
    uint32_t latency_ms;
    uint32_t deepest_ms;
    uint64_t pushed, dropped, written;  /* buffers, and frames played */
} device = { .mutex = PTHREAD_MUTEX_INITIALIZER, .ready = PTHREAD_COND_INITIALIZER };

/* Host tests: the frames this layer produced, in the device's format, so the conversion (mono to
 * stereo, another rate) can be checked without a speaker. `W2048_AUDIO_TEST_CAPTURE=1` turns it on
 * and keeps the most recent 8192 frames. */
#define AUDIO_CAPTURE_FRAMES 8192u
static struct {
    int enabled;
    int checked;
    int16_t *frames;                    /* 2 * AUDIO_CAPTURE_FRAMES */
    uint32_t count;                     /* frames held */
} capture;

static uint32_t env_u32(const char* name, uint32_t fallback) {
    const char* value = getenv(name);
    if (value == NULL || value[0] == '\0') {
        return fallback;
    }
    const long parsed = strtol(value, NULL, 10);
    return parsed > 0 ? (uint32_t)parsed : fallback;
}

static int audio_enabled_value = -1;

static void audio_enabled_reset(void) {
    audio_enabled_value = -1;
}

static int audio_enabled(void) {
    int* const cache = &audio_enabled_value;
    if (*cache < 0) {
        const char* value = getenv("W2048_AUDIO");
        if (value != NULL && value[0] == '0') {
            *cache = 0;
        } else if (value != NULL && (value[0] == '1' || value[0] == 'y' || value[0] == 'Y' ||
                                     value[0] == 'o' || value[0] == 'O')) {
            *cache = 1;
        } else {
            *cache = AUDIO_DEFAULT_ON;
        }
    }
    return *cache;
}

/* -------------------------------------------------------------------- the queue and its thread */

static uint32_t queued_ms_locked(void) {
    if (device.rate == 0) {
        return 0;
    }
    uint32_t max_count = 0;
    for (uint32_t p = 0; p < AUDIO_PORT_MAX; p++) {
        if (ports[p].count > max_count) {
            max_count = ports[p].count;
        }
    }
    return (uint32_t)((uint64_t)max_count * 1000u / device.rate);
}

static void* pump(void* unused) {
    (void)unused;
    const uint32_t block = AUDIO_WRITE_FRAMES;
    int16_t* chunk = (int16_t*)malloc((size_t)block * 2 * sizeof(int16_t));
    if (chunk == NULL) {
        return NULL;
    }
    for (;;) {
        pthread_mutex_lock(&device.mutex);
        for (;;) {
            if (device.quit) {
                break;
            }
            uint32_t active_count = 0;
            uint32_t min_count = UINT32_MAX;
            uint32_t max_count = 0;
            for (uint32_t p = 0; p < AUDIO_PORT_MAX; p++) {
                if (ports[p].open && ports[p].active) {
                    active_count++;
                    if (ports[p].count < min_count) {
                        min_count = ports[p].count;
                    }
                    if (ports[p].count > max_count) {
                        max_count = ports[p].count;
                    }
                }
            }
            if (active_count == 0) {
                for (uint32_t p = 0; p < AUDIO_PORT_MAX; p++) {
                    if (ports[p].count > max_count) {
                        max_count = ports[p].count;
                    }
                }
                if (max_count > 0) {
                    break;
                }
                pthread_cond_wait(&device.ready, &device.mutex);
            } else if (active_count == 1) {
                if (max_count > 0) {
                    break;
                }
                pthread_cond_wait(&device.ready, &device.mutex);
            } else {
                /* Multiple active ports: if every active port has data, or backlog reaches block size, proceed. */
                if (min_count > 0 || max_count >= block) {
                    break;
                }
                struct timespec ts;
                clock_gettime(CLOCK_REALTIME, &ts);
                ts.tv_nsec += 4000000L; /* 4 ms timeout */
                if (ts.tv_nsec >= 1000000000L) {
                    ts.tv_sec += 1;
                    ts.tv_nsec -= 1000000000L;
                }
                int err = pthread_cond_timedwait(&device.ready, &device.mutex, &ts);
                if (err != 0 && max_count > 0) {
                    break;
                }
            }
        }
        if (device.quit) {
            pthread_mutex_unlock(&device.mutex);
            break;
        }

        uint32_t active_count = 0;
        uint32_t min_count = UINT32_MAX;
        uint32_t max_count = 0;
        for (uint32_t p = 0; p < AUDIO_PORT_MAX; p++) {
            if (ports[p].open && ports[p].active) {
                active_count++;
                if (ports[p].count < min_count) {
                    min_count = ports[p].count;
                }
                if (ports[p].count > max_count) {
                    max_count = ports[p].count;
                }
            }
        }

        uint32_t take = 0;
        if (active_count > 1 && min_count > 0) {
            take = min_count < block ? min_count : block;
        } else {
            if (max_count == 0) {
                for (uint32_t p = 0; p < AUDIO_PORT_MAX; p++) {
                    if (ports[p].count > max_count) {
                        max_count = ports[p].count;
                    }
                }
            }
            take = max_count < block ? max_count : block;
        }

        if (take == 0) {
            pthread_mutex_unlock(&device.mutex);
            continue;
        }

        memset(chunk, 0, (size_t)take * 2 * sizeof(int16_t));
        for (uint32_t p = 0; p < AUDIO_PORT_MAX; p++) {
            AudioPortState* const port = &ports[p];
            if (port->count == 0 || port->ring == NULL) {
                if (port->open && port->active) {
                    port->starve_count++;
                    if (port->starve_count >= 10) {
                        port->active = 0;
                    }
                }
                continue;
            }
            port->starve_count = 0;
            const uint32_t n = port->count < take ? port->count : take;
            for (uint32_t f = 0; f < n; f++) {
                const uint32_t slot = (port->read + f) % PORT_RING_FRAMES;
                int32_t l = (int32_t)chunk[f * 2] + (int32_t)port->ring[slot * 2];
                int32_t r = (int32_t)chunk[f * 2 + 1] + (int32_t)port->ring[slot * 2 + 1];
                if (l > 32767) l = 32767;
                else if (l < -32768) l = -32768;
                if (r > 32767) r = 32767;
                else if (r < -32768) r = -32768;
                chunk[f * 2] = (int16_t)l;
                chunk[f * 2 + 1] = (int16_t)r;
            }
            port->read = (port->read + n) % PORT_RING_FRAMES;
            port->count -= n;
        }
        pthread_mutex_unlock(&device.mutex);

        if (device.backend != NULL && device.backend->write != NULL &&
            !device.backend->write(chunk, take)) {
            /* The device went away (a closed pipe, a removed headset). Stop; the pump thread ends
             * and `audio_device_active` reports the device shut. The guest is unaffected - it still
             * spends the drain time it would have. */
            pthread_mutex_lock(&device.mutex);
            device.quit = 1;
            pthread_mutex_unlock(&device.mutex);
            break;
        }
        pthread_mutex_lock(&device.mutex);
        device.written += take;
        pthread_mutex_unlock(&device.mutex);
    }
    free(chunk);
    return NULL;
}

static void device_shutdown_locked(void) {
    if (device.thread != 0) {
        pthread_mutex_lock(&device.mutex);
        device.quit = 1;
        pthread_cond_broadcast(&device.ready);
        pthread_mutex_unlock(&device.mutex);
        pthread_join(device.thread, NULL);
        device.thread = 0;
    }
    if (device.backend != NULL && device.backend->close != NULL) {
        device.backend->close();
    }
    device.backend = NULL;
    device.open = 0;
    device.rate = 0;
    for (uint32_t p = 0; p < AUDIO_PORT_MAX; p++) {
        ports[p].read = ports[p].write = ports[p].count = 0;
        ports[p].open = ports[p].active = 0;
        ports[p].starve_count = 0;
        ports[p].converter.position = 0;
        ports[p].converter.have_previous = 0;
    }
}

/* Whether a backend's platform code is compiled into this binary (the registry carries a refusing stub for the others). */
static int backend_built(const char* name) {
    if (strcmp(name, "null") == 0) return 1;
#if defined(__linux__) || defined(__unix__) || defined(__APPLE__)
    if (strcmp(name, "alsa") == 0 || strcmp(name, "pulse") == 0) return 1;
#endif
#ifdef W2048_HAVE_LIVE
    if (strcmp(name, "sdl") == 0) return 1;
#endif
#ifdef _WIN32
    if (strcmp(name, "wasapi") == 0) return 1;
#endif
#ifdef __APPLE__
    if (strcmp(name, "coreaudio") == 0) return 1;
#endif
    return 0;
}

/* `--audio-backend NAME` validation: "auto" or a backend built into this binary. On failure writes the built ones to stderr. */
int audio_backend_name_valid(const char* name) {
    if (name == NULL || name[0] == '\0' || strcmp(name, "auto") == 0) {
        return 1;
    }
    for (const AudioBackend* const* entry = backend_order; *entry != NULL; entry++) {
        if (strcmp((*entry)->name, name) == 0 && backend_built(name)) {
            return 1;
        }
    }
    fprintf(stderr, "error: --audio-backend \"%s\" is not built into this binary; the ones that are: auto", name);
    for (const AudioBackend* const* entry = backend_order; *entry != NULL; entry++) {
        if (backend_built((*entry)->name)) {
            fprintf(stderr, " %s", (*entry)->name);
        }
    }
    fprintf(stderr, "\n");
    return 0;
}

/* The paced null sink is what the name `null` means everywhere (it consumes at the device rate, GUARDRAILS 52). The unpaced one
 * stays internal: the unit tests ask for it as `null-unpaced`, which is not a user-visible name and not listed. */
extern int w2048_audio_null_paced;

static const AudioBackend* pick_backend(const char* wanted) {
    if (wanted != NULL && wanted[0] != '\0' && strcmp(wanted, "auto") != 0) {
        w2048_audio_null_paced = 0;
        if (strcmp(wanted, "null") == 0) {
            w2048_audio_null_paced = 1;
            return &audio_backend_null;
        }
        if (strcmp(wanted, "null-unpaced") == 0) {
            return &audio_backend_null;
        }
        for (const AudioBackend* const* entry = backend_order; *entry != NULL; entry++) {
            if (strcmp((*entry)->name, wanted) == 0) {
                return *entry;
            }
        }
        fprintf(stderr, "audio: no backend named \"%s\"; the ones built here are", wanted);
        for (const AudioBackend* const* entry = backend_order; *entry != NULL; entry++) {
            fprintf(stderr, " %s", (*entry)->name);
        }
        fprintf(stderr, "\n");
        return NULL;
    }
    return NULL;                     /* "auto": try them in order */
}

/* With the backend left on auto, a live build with no window uses the paced null sink (nobody is there to listen, and a headless
 * instance next to a windowed one must not open a second playback stream); a windowed run plays. `--audio-backend NAME` overrides. */
static int audio_null_default(void) {
#ifdef W2048_HAVE_LIVE
    const char* window = getenv("W2048_LIVE_WINDOW");
    return window == NULL || window[0] == '\0' || window[0] == '0';
#else
    return 0;
#endif
}

/* `--audio-device NAME` names an ALSA PCM or a Pulse sink; no other backend takes one. Warn once. */
static void warn_device_ignored(const char* backend) {
    static int warned;
    const char* device = getenv("W2048_AUDIO_DEVICE");
    if (device == NULL || device[0] == '\0' || warned) {
        return;
    }
    if (strcmp(backend, "alsa") != 0 && strcmp(backend, "pulse") != 0) {
        warned = 1;
        fprintf(stderr, "audio: --audio-device \"%s\" is ignored: the %s backend has no device selection\n", device, backend);
    }
}

int audio_device_open(uint32_t rate) {
    if (!audio_enabled()) {
        return 0;
    }
    if (device.open) {
        if (device.rate == rate) {
            return 1;
        }
        audio_device_close();        /* a port at a different rate: the device follows it */
    }
    const char* wanted = getenv("W2048_AUDIO_BACKEND");
    w2048_audio_null_paced = 0;
    const AudioBackend* chosen = pick_backend(wanted);
    if ((wanted == NULL || wanted[0] == '\0' || strcmp(wanted, "auto") == 0) && audio_null_default()) {
        chosen = &audio_backend_null;
        w2048_audio_null_paced = 1;
    }
    device.rate = rate;
    device.latency_ms = env_u32("W2048_AUDIO_LATENCY_MS", 160);
    for (uint32_t p = 0; p < AUDIO_PORT_MAX; p++) {
        if (ports[p].ring == NULL) {
            ports[p].ring = (int16_t*)calloc((size_t)PORT_RING_FRAMES * 2, sizeof(int16_t));
            if (ports[p].ring == NULL) {
                return 0;
            }
        }
        ports[p].read = ports[p].write = ports[p].count = 0;
        ports[p].open = ports[p].active = 0;
        ports[p].starve_count = 0;
        ports[p].pushed = ports[p].dropped = 0;
        ports[p].converter.position = 0;
        ports[p].converter.have_previous = 0;
    }
    if (chosen != NULL) {
        if (chosen->open != NULL && !chosen->open(rate)) {
            fprintf(stderr, "audio: backend %s would not open a device\n", chosen->name);
            device.rate = 0;
            return 0;
        }
        device.backend = chosen;
    } else {
        for (const AudioBackend* const* entry = backend_order; *entry != NULL; entry++) {
            if ((*entry)->open != NULL && (*entry)->open(rate)) {
                device.backend = *entry;
                break;
            }
        }
        if (device.backend == NULL) {
            device.rate = 0;
            return 0;
        }
    }
    device.quit = 0;
    device.pushed = device.dropped = device.written = 0;
    device.deepest_ms = 0;
    if (capture.frames != NULL) {
        capture.count = 0;
    }
    /* The mutex and condition are statically initialised and live as long as the process: a
     * re-init on a reopen would be undefined behaviour on an already-used mutex. */
    if (pthread_create(&device.thread, NULL, pump, NULL) != 0) {
        if (device.backend->close != NULL) {
            device.backend->close();
        }
        device.backend = NULL;
        device.rate = 0;
        return 0;
    }
    device.open = 1;
    warn_device_ignored(device.backend->name);
    fprintf(stderr, "audio: %s%s, %u Hz stereo\n", device.backend->name,
            (device.backend == &audio_backend_null && w2048_audio_null_paced) ? " (paced null)" : "", rate);
    return 1;
}

/* Convert `frames` interleaved samples of `channels` channels at `rate` to the device's stereo
 * stream at its rate, and queue them for port `port_id`. Linear resampling: sources are 22-48 kHz
 * and the device is at the main port's rate, so the ratio is close to one and a linear read is inaudible. */
void audio_device_push_port(uint32_t port_id, const int16_t* samples, uint32_t frames, uint32_t channels, uint32_t rate) {
    if (samples == NULL || frames == 0 || channels == 0 || !device.open) {
        return;
    }
    if (port_id >= AUDIO_PORT_MAX) {
        port_id = 0;
    }
    AudioPortState* const port = &ports[port_id];
    if (channels != port->converter.channels || rate != port->converter.rate) {
        port->converter.channels = channels;
        port->converter.rate = rate;
        port->converter.position = 0;
        port->converter.have_previous = 0;
    }
    const double step = (double)rate / (double)device.rate;
    const uint32_t most = (uint32_t)((double)frames / step) + 2u;
    int16_t* converted = (int16_t*)malloc((size_t)most * 2 * sizeof(int16_t));
    if (converted == NULL) {
        return;
    }
    uint32_t produced = 0;
    for (;;) {
        const double position = port->converter.position;
        if (position >= (double)frames) {
            break;
        }
        const uint32_t low = (uint32_t)position;
        const double fraction = position - (double)low;
        int16_t left, right;
        if (low + 1 < frames) {
            const int16_t* a = &samples[(size_t)low * channels];
            const int16_t* b = &samples[(size_t)(low + 1) * channels];
            const double a_l = a[0], a_r = channels > 1 ? a[1] : a[0];
            const double b_l = b[0], b_r = channels > 1 ? b[1] : b[0];
            left = (int16_t)(a_l + (b_l - a_l) * fraction);
            right = (int16_t)(a_r + (b_r - a_r) * fraction);
        } else {
            const int16_t* a = &samples[(size_t)low * channels];
            left = a[0];
            right = channels > 1 ? a[1] : a[0];
        }
        converted[produced * 2] = left;
        converted[produced * 2 + 1] = right;
        produced++;
        port->converter.position += step;
        if (produced >= most) {
            break;
        }
    }
    if (!capture.checked) {
        capture.checked = 1;
        const char* value = getenv("W2048_AUDIO_TEST_CAPTURE");
        capture.enabled = value != NULL && value[0] != '\0' && value[0] != '0';
        if (capture.enabled) {
            capture.frames = (int16_t*)calloc((size_t)AUDIO_CAPTURE_FRAMES * 2, sizeof(int16_t));
        }
    }
    if (capture.enabled && capture.frames != NULL) {
        for (uint32_t frame = 0; frame < produced; frame++) {
            const uint32_t slot = capture.count % AUDIO_CAPTURE_FRAMES;
            capture.frames[slot * 2] = converted[frame * 2];
            capture.frames[slot * 2 + 1] = converted[frame * 2 + 1];
            capture.count++;
        }
    }
    port->converter.position -= (double)frames;
    if (port->converter.position < 0) {
        port->converter.position = 0;
    }
    /* The port's queue is the truth about how far ahead it is; past the budget the buffer is
     * dropped, not played late. */
    pthread_mutex_lock(&device.mutex);
    port->open = 1;
    port->active = 1;
    port->starve_count = 0;
    if (port->ring == NULL) {
        port->ring = (int16_t*)calloc((size_t)PORT_RING_FRAMES * 2, sizeof(int16_t));
        if (port->ring == NULL) {
            pthread_mutex_unlock(&device.mutex);
            free(converted);
            return;
        }
    }
    const uint32_t port_ahead_ms = (uint32_t)((uint64_t)port->count * 1000u / device.rate);
    const int too_late = port_ahead_ms >= device.latency_ms ||
                         port->count + produced > PORT_RING_FRAMES;
    if (too_late) {
        port->dropped++;
        device.dropped++;
        pthread_mutex_unlock(&device.mutex);
        free(converted);
        return;
    }
    for (uint32_t frame = 0; frame < produced; frame++) {
        const uint32_t slot = (port->write + frame) % PORT_RING_FRAMES;
        port->ring[slot * 2] = converted[frame * 2];
        port->ring[slot * 2 + 1] = converted[frame * 2 + 1];
    }
    port->write = (port->write + produced) % PORT_RING_FRAMES;
    port->count += produced;
    port->pushed++;
    device.pushed++;
    const uint32_t depth = (uint32_t)((uint64_t)port->count * 1000u / device.rate);
    if (depth > device.deepest_ms) {
        device.deepest_ms = depth;
    }
    pthread_cond_signal(&device.ready);
    pthread_mutex_unlock(&device.mutex);
    free(converted);
}

void audio_device_push(const int16_t* samples, uint32_t frames, uint32_t channels, uint32_t rate) {
    audio_device_push_port(0, samples, frames, channels, rate);
}

void audio_device_test_reset(void) {
    audio_device_close();
    audio_enabled_reset();
    capture.checked = 0;
    capture.count = 0;
    for (uint32_t p = 0; p < AUDIO_PORT_MAX; p++) {
        if (ports[p].ring != NULL) {
            free(ports[p].ring);
            ports[p].ring = NULL;
        }
        memset(&ports[p], 0, sizeof(AudioPortState));
    }
}

uint32_t audio_device_test_capture(int16_t* out, uint32_t max_frames) {
    if (out == NULL || capture.frames == NULL || capture.count == 0) {
        return 0;
    }
    const uint32_t held = capture.count < AUDIO_CAPTURE_FRAMES ? capture.count : AUDIO_CAPTURE_FRAMES;
    const uint32_t wanted = held < max_frames ? held : max_frames;
    /* The ring wraps, so the oldest of the `wanted` frames is where count - wanted starts. */
    const uint32_t first = (capture.count - wanted) % AUDIO_CAPTURE_FRAMES;
    for (uint32_t frame = 0; frame < wanted; frame++) {
        const uint32_t slot = (first + frame) % AUDIO_CAPTURE_FRAMES;
        out[frame * 2] = capture.frames[slot * 2];
        out[frame * 2 + 1] = capture.frames[slot * 2 + 1];
    }
    capture.count = 0;                    /* a take: what comes next is what was produced since */
    return wanted;
}

uint32_t audio_device_port_queue_ms(uint32_t port_id) {
    if (!device.open || device.rate == 0 || port_id >= AUDIO_PORT_MAX) {
        return 0;
    }
    pthread_mutex_lock(&device.mutex);
    const uint32_t depth = (uint32_t)((uint64_t)ports[port_id].count * 1000u / device.rate);
    pthread_mutex_unlock(&device.mutex);
    return depth;
}

uint32_t audio_device_queue_ms(void) {
    if (!device.open || device.rate == 0) {
        return 0;
    }
    pthread_mutex_lock(&device.mutex);
    const uint32_t depth = queued_ms_locked();
    pthread_mutex_unlock(&device.mutex);
    return depth;
}

void audio_device_port_open(uint32_t port_id) {
    if (port_id >= AUDIO_PORT_MAX) {
        return;
    }
    pthread_mutex_lock(&device.mutex);
    ports[port_id].open = 1;
    ports[port_id].active = 0;
    ports[port_id].starve_count = 0;
    ports[port_id].read = ports[port_id].write = ports[port_id].count = 0;
    pthread_mutex_unlock(&device.mutex);
}

void audio_device_port_close(uint32_t port_id) {
    if (port_id >= AUDIO_PORT_MAX) {
        return;
    }
    pthread_mutex_lock(&device.mutex);
    ports[port_id].open = 0;
    ports[port_id].active = 0;
    ports[port_id].starve_count = 0;
    ports[port_id].read = ports[port_id].write = ports[port_id].count = 0;
    pthread_cond_signal(&device.ready);
    pthread_mutex_unlock(&device.mutex);
}

void audio_device_drain_port(uint32_t port_id) {
    if (!device.open) {
        return;
    }
    uint64_t waited_us = 0;
    while (audio_device_port_queue_ms(port_id) != 0 && waited_us < 500000u) {
        struct timespec pause = { 0, 1000000 };      /* 1 ms */
        nanosleep(&pause, NULL);
        waited_us += 1000;
    }
}

void audio_device_drain(void) {
    if (!device.open) {
        return;
    }
    /* Bounded: a device that has stopped consuming must not hang the guest's audio thread. */
    uint64_t waited_us = 0;
    while (audio_device_queue_ms() != 0 && waited_us < 500000u) {
        struct timespec pause = { 0, 1000000 };      /* 1 ms */
        nanosleep(&pause, NULL);
        waited_us += 1000;
    }
}

int audio_device_active(void) { return device.open; }

const char* audio_device_name(void) {
    return device.open && device.backend != NULL ? device.backend->name : "none";
}

void audio_device_close(void) {
    if (!device.open) {
        return;
    }
    device_shutdown_locked();
}

void audio_device_report(FILE* out) {
    if (out == NULL || (device.pushed == 0 && device.dropped == 0 && !device.open)) {
        return;
    }
    const char* name = device.backend != NULL ? device.backend->name : "closed";
    fprintf(out, "audio device    : %s, %u Hz stereo, %llu buffers played (%.2f s), %llu dropped, "
                 "deepest queue %u ms, %u ms now\n",
            name, device.rate, (unsigned long long)device.pushed,
            device.rate != 0 ? (double)device.written / (double)device.rate : 0.0,
            (unsigned long long)device.dropped, device.deepest_ms, device.open ? audio_device_queue_ms() : 0);
}
