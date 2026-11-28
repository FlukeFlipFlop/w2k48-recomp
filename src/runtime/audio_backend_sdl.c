// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

/* The `sdl` backend: SDL3's audio stream, which is already in a live build for the window and the
 * gamepad.
 *
 * The device lives in the renderer port (`src/renderer/src/port_live.cpp`) because SDL is C++
 * side; this is the runtime's seam to it, and it exists only in a live build (`make LIVE=1`).
 * SDL3 is a good fallback on a platform whose native backend is not built here, and it picks the
 * system's own driver (PulseAudio, ALSA, WASAPI, CoreAudio) itself.
 *
 * `w2048_live_audio_write` blocks while SDL's stream is more than a quarter second ahead, so the
 * pump thread is paced by the device as it is with every other backend.
 */
#include "audio_device.h"

#ifdef W2048_HAVE_LIVE

extern int w2048_live_audio_open(unsigned frequency, unsigned channels, unsigned frames);
extern int w2048_live_audio_write(const short* samples, unsigned frames);
extern void w2048_live_audio_close(void);

static int sdl_open(uint32_t rate) {
    /* 512 frames per device write is the main port's granularity and is what the selftest uses. */
    return w2048_live_audio_open(rate, 2, 512);
}

static int sdl_write(const int16_t* frames, uint32_t count) {
    return w2048_live_audio_write(frames, count);
}

static void sdl_close(void) { w2048_live_audio_close(); }

const AudioBackend audio_backend_sdl = { "sdl", sdl_open, sdl_write, sdl_close };

#else

static int sdl_open(uint32_t rate) {
    (void)rate;
    return 0;
}
static int sdl_write(const int16_t* frames, uint32_t count) {
    (void)frames;
    (void)count;
    return 0;
}
static void sdl_close(void) {}

const AudioBackend audio_backend_sdl = { "sdl", sdl_open, sdl_write, sdl_close };

#endif
