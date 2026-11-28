// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

/* The `wasapi` backend: the Windows audio session API, in shared mode.
 *
 * WASAPI is what a Vita game would meet as "the system mixer": the game's stream is mixed by
 * Windows with everything else, at the endpoint's own format and rate. Shared mode gives us the
 * mixer's mix format, which is often 32-bit float - so this converts the guest's s16 frames here
 * (the same place the other backends take s16 and hand the device what it wants).
 *
 * `write` blocks while the endpoint's buffer has no room, which paces the pump thread. There is no
 * event handle: a 1 ms sleep on the padding query is simpler and costs nothing next to a 512-frame
 * buffer (10.7 ms).
 *
 * `W2048_AUDIO_DEVICE=<endpoint id>` is not implemented; the default render endpoint is used.
 */
#include "audio_device.h"

#ifdef _WIN32

#define COBJMACROS
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <windows.h>

static struct {
    int com_initialised;
    IMMDeviceEnumerator* enumerator;
    IMMDevice* endpoint;
    IAudioClient* client;
    IAudioRenderClient* render;
    WAVEFORMATEX* format;
    UINT32 buffer_frames;
    int float_output;
    uint16_t channels;
    unsigned char* scratch;
    size_t scratch_bytes;
} wasapi;

static int wasapi_failed(const char* what, HRESULT hr) {
    fprintf(stderr, "audio: wasapi: %s failed (0x%08lx)\n", what, (unsigned long)hr);
    return 0;
}

/* WAVE_FORMAT_EXTENSIBLE keeps the real format in the first two bytes of the sub-format GUID. */
static int is_float_format(const WAVEFORMATEX* format) {
    if (format == NULL) {
        return 0;
    }
    if (format->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) {
        return 1;
    }
    if (format->wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
        format->cbSize >= 22) {
        const WAVEFORMATEXTENSIBLE* extended = (const WAVEFORMATEXTENSIBLE*)format;
        return extended->SubFormat.Data1 == WAVE_FORMAT_IEEE_FLOAT;
    }
    return 0;
}

static int wasapi_open(uint32_t rate) {
    (void)rate;                                  /* shared mode runs at the mixer's rate */
    HRESULT hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    if (hr == S_OK || hr == S_FALSE) {
        wasapi.com_initialised = 1;
    } else if (hr != RPC_E_CHANGED_MODE) {
        return wasapi_failed("CoInitializeEx", hr);
    }
    hr = CoCreateInstance(CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL, IID_IMMDeviceEnumerator,
                          (void**)&wasapi.enumerator);
    if (FAILED(hr)) {
        return wasapi_failed("CoCreateInstance(MMDeviceEnumerator)", hr);
    }
    hr = IMMDeviceEnumerator_GetDefaultAudioEndpoint(wasapi.enumerator, eRender, eConsole,
                                                     &wasapi.endpoint);
    if (FAILED(hr)) {
        return wasapi_failed("GetDefaultAudioEndpoint", hr);
    }
    hr = IMMDevice_Activate(wasapi.endpoint, IID_IAudioClient, CLSCTX_ALL, NULL,
                            (void**)&wasapi.client);
    if (FAILED(hr)) {
        return wasapi_failed("IMMDevice::Activate(IAudioClient)", hr);
    }
    hr = IAudioClient_GetMixFormat(wasapi.client, &wasapi.format);
    if (FAILED(hr)) {
        return wasapi_failed("GetMixFormat", hr);
    }
    /* 200 ms of endpoint buffer: long enough that a late pump thread does not underrun, short
     * enough that the queue's own latency budget (80 ms) is what decides what is played. */
    REFERENCE_TIME duration = 2000000;
    hr = IAudioClient_Initialize(wasapi.client, AUDCLNT_SHAREMODE_SHARED, 0, duration, 0,
                                 wasapi.format, NULL);
    if (FAILED(hr)) {
        return wasapi_failed("IAudioClient::Initialize", hr);
    }
    hr = IAudioClient_GetBufferSize(wasapi.client, &wasapi.buffer_frames);
    if (FAILED(hr)) {
        return wasapi_failed("GetBufferSize", hr);
    }
    hr = IAudioClient_GetService(wasapi.client, IID_IAudioRenderClient, (void**)&wasapi.render);
    if (FAILED(hr)) {
        return wasapi_failed("GetService(IAudioRenderClient)", hr);
    }
    hr = IAudioClient_Start(wasapi.client);
    if (FAILED(hr)) {
        return wasapi_failed("IAudioClient::Start", hr);
    }
    wasapi.float_output = is_float_format(wasapi.format);
    wasapi.channels = wasapi.format->nChannels;
    wasapi.scratch = NULL;
    wasapi.scratch_bytes = 0;
    return 1;
}

static int wasapi_write(const int16_t* frames, uint32_t count) {
    if (wasapi.client == NULL || wasapi.render == NULL || count == 0) {
        return 0;
    }
    const size_t needed = (size_t)count * wasapi.channels *
                          (wasapi.float_output ? sizeof(float) : sizeof(int16_t));
    if (needed > wasapi.scratch_bytes) {
        unsigned char* grown = (unsigned char*)realloc(wasapi.scratch, needed);
        if (grown == NULL) {
            return 0;
        }
        wasapi.scratch = grown;
        wasapi.scratch_bytes = needed;
    }
    uint32_t done = 0;
    while (done < count) {
        UINT32 padding = 0;
        if (FAILED(IAudioClient_GetCurrentPadding(wasapi.client, &padding))) {
            return 0;
        }
        /* One buffer at a time; the endpoint gives at most `buffer_frames` of room. */
        uint32_t room = wasapi.buffer_frames > padding ? wasapi.buffer_frames - padding : 0;
        if (room == 0) {
            Sleep(1);
            continue;
        }
        uint32_t take = count - done < room ? count - done : room;
        BYTE* target = NULL;
        if (FAILED(IAudioRenderClient_GetBuffer(wasapi.render, take, &target)) ||
            target == NULL) {
            return 0;
        }
        for (uint32_t frame = 0; frame < take; frame++) {
            for (uint16_t channel = 0; channel < wasapi.channels; channel++) {
                /* The guest's frame is stereo; a mono endpoint takes the left channel and a
                 * wider one repeats the pair across it (the endpoint is the system mixer's, not
                 * the game's, so this is "make it audible", not a mix decision). */
                const int16_t sample =
                    frames[(size_t)(done + frame) * 2 + (channel == 0 ? 0 : 1)];
                const size_t slot = (size_t)frame * wasapi.channels + channel;
                if (wasapi.float_output) {
                    ((float*)target)[slot] = (float)sample / 32768.0f;
                } else {
                    ((int16_t*)target)[slot] = sample;
                }
            }
        }
        if (FAILED(IAudioRenderClient_ReleaseBuffer(wasapi.render, take, 0))) {
            return 0;
        }
        done += take;
    }
    return 1;
}

static void wasapi_close(void) {
    if (wasapi.client != NULL) {
        IAudioClient_Stop(wasapi.client);
    }
    if (wasapi.format != NULL) {
        CoTaskMemFree(wasapi.format);
        wasapi.format = NULL;
    }
    if (wasapi.render != NULL) {
        IAudioRenderClient_Release(wasapi.render);
        wasapi.render = NULL;
    }
    if (wasapi.client != NULL) {
        IAudioClient_Release(wasapi.client);
        wasapi.client = NULL;
    }
    if (wasapi.endpoint != NULL) {
        IMMDevice_Release(wasapi.endpoint);
        wasapi.endpoint = NULL;
    }
    if (wasapi.enumerator != NULL) {
        IMMDeviceEnumerator_Release(wasapi.enumerator);
        wasapi.enumerator = NULL;
    }
    free(wasapi.scratch);
    wasapi.scratch = NULL;
    wasapi.scratch_bytes = 0;
    if (wasapi.com_initialised) {
        CoUninitialize();
        wasapi.com_initialised = 0;
    }
}

const AudioBackend audio_backend_wasapi = { "wasapi", wasapi_open, wasapi_write, wasapi_close };

#else

static int wasapi_open(uint32_t rate) {
    (void)rate;
    return 0;
}
static int wasapi_write(const int16_t* frames, uint32_t count) {
    (void)frames;
    (void)count;
    return 0;
}
static void wasapi_close(void) {}

const AudioBackend audio_backend_wasapi = { "wasapi", wasapi_open, wasapi_write, wasapi_close };

#endif
