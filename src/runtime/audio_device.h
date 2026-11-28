// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

/* The host audio device: one seam between the guest's PCM and whatever speaker this machine has.
 *
 * `sceAudioOutOutput` hands this layer the buffer the game mixed; this decides whether a speaker
 * hears it. The guest never sees this layer - it still gets the device's timing, which the SceAudio
 * import spends as guest time.
 *
 * The device is *extensible*: a backend is a name and three calls (`open`, a blocking `write`,
 * `close`), and the ones built here are
 *
 *   alsa       Linux, through `libasound.so.2` loaded at run time (no link dependency)
 *   pulse      Linux, through `libpulse-simple.so.0`, likewise
 *   sdl        any live build (`make LIVE=1`), through the port's SDL3 stream
 *   wasapi     Windows, through the system mixer (shared mode)
 *   coreaudio  macOS, through AudioQueue
 *   null       no device: counts what it was given and discards it, paced at the device rate
 *              (the default for a plain build and for a live run with no window; a host test
 *              that wants the unpaced sink asks for the internal name `null-unpaced`)
 *
 * `--audio-backend <name>` (env alias `W2048_AUDIO_BACKEND`) picks one; unset means "the first of alsa, pulse, sdl, wasapi,
 * coreaudio that opens". `W2048_AUDIO=0` keeps the device shut and `W2048_AUDIO=1` forces it open
 * for a plain (unpaced) build, where audio is off by default because the run is not in real time.
 *
 * The device is stereo signed 16-bit whatever the guest's port is (a mono port's buffers are
 * widened here, and a port whose rate differs from the device's is resampled), because that is
 * what every backend can play.
 */
#ifndef AUDIO_DEVICE_H
#define AUDIO_DEVICE_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

/* One backend. `write` is called from the pump thread and must block until the device has room
 * for `frames` stereo frames, or return 0 when the device has gone away. */
typedef struct AudioBackend {
    const char* name;
    int (*open)(uint32_t rate);                              /* 0 on failure */
    int (*write)(const int16_t* frames, uint32_t count);     /* blocking; 0 on failure */
    void (*close)(void);
} AudioBackend;

/* The backends this build carries, NULL-terminated, in the order `auto` tries them. */
const AudioBackend* const* audio_backends(void);

/* 1 when `name` is "auto" or a backend built into this binary; otherwise prints the built ones to stderr and returns 0.
 * (`--audio-backend`; `null` is the paced null sink, GUARDRAILS 52.) */
int audio_backend_name_valid(const char* name);

/* Opens the device at `rate` for the guest port that first asked. Returns 1 when frames will
 * reach a speaker (or the null backend is counting them), 0 when there is no device - a caller
 * never treats that as an error. A second call at a different rate reopens. */
int audio_device_open(uint32_t rate);

/* Queues `frames` interleaved s16 frames of `channels` channels at `rate`. Converted to the
 * device's stereo format; dropped (and counted) when the device is already further ahead than the
 * latency budget, because the guest clock is virtual and an unpaced run produces buffers faster
 * than real time. */
void audio_device_push(const int16_t* samples, uint32_t frames, uint32_t channels, uint32_t rate);
void audio_device_push_port(uint32_t port, const int16_t* samples, uint32_t frames, uint32_t channels, uint32_t rate);

/* The deepest the queue has been, in milliseconds: 0 when there is no device. */
uint32_t audio_device_queue_ms(void);
uint32_t audio_device_port_queue_ms(uint32_t port);

/* Registers port open/close state for multi-port mixer synchronization. */
void audio_device_port_open(uint32_t port);
void audio_device_port_close(uint32_t port);

/* Blocks until the queue is empty (what `sceAudioOutOutput(port, NULL)` waits for). Returns
 * immediately with no device. */
void audio_device_drain(void);
void audio_device_drain_port(uint32_t port);

/* 1 while a backend is open. */
int audio_device_active(void);

/* Closes the device and joins the pump thread. Safe with no device open. */
void audio_device_close(void);

/* The backend in use ("null", "alsa", ...) or "none" before one opened. */
const char* audio_device_name(void);

/* What the sink did: buffers accepted, dropped, the deepest queue seen and the rate it played at. */
void audio_device_report(FILE* out);

/* Host tests only: the device layer's own conversion is invisible from the outside (the backends
 * discard or play it), so with `W2048_AUDIO_TEST_CAPTURE=1` it keeps the frames it produced and
 * this takes them: the frames produced *since the previous call*, up to `max_frames`, clearing what
 * it hands over. Returns the number of stereo frames written to `out`; a test that asks without the
 * variable gets 0. */
uint32_t audio_device_test_capture(int16_t* out, uint32_t max_frames);

/* Host tests only: forget `W2048_AUDIO*` and the capture setting, so one process can try several
 * configurations (a run reads them once, at the first port). Closes the device first. */
void audio_device_test_reset(void);

#endif
