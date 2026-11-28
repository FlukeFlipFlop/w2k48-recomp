// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors
// Parts derived from Vita3K (https://github.com/Vita3K/Vita3K), GPL-2.0-or-later.

/* SceAudiodec: the AAC decoder under the game's own movie player, on libavcodec.
 *
 * The player (recompiled guest code, approximately 0x813446c0-0x8134a322 in APP_VER 01.04; the older 0x81347000-0x81349200 was APP_VER 01.00) drives the movie as:
 *
 *   sceAudiodecInitLibrary(SCE_AUDIODEC_TYPE_AAC, &initParam)
 *   size = sceAudiodecGetContextSize(&ctrl, SCE_AUDIODEC_TYPE_AAC)   -> 0x18000
 *   ... allocate `size` bytes, fill ctrl.pInfo with {isAdts, ch, samplingRate, isSbr}
 *   sceAudiodecCreateDecoder(&ctrl, SCE_AUDIODEC_TYPE_AAC)           -> fills es/pcm maxima
 *   sceAudiodecDecode(&ctrl)                                          -> one access unit per call
 *   ... consume ctrl.outputPcmSize bytes of ctrl.pPcm
 *   sceAudiodecDeleteDecoder(&ctrl)
 *
 * The contract is `vita-headers`' psp2/audiodec.h (the 0x28-byte `SceAudiodecCtrl`, the info
 * unions, the 0x807Fxxxx error codes); Vita3K's `SceAudiodecUser.cpp` is the reference for the
 * maxima it publishes and for how it reports bytes consumed.
 *
 * What the guest passes as ES and how much of it is a unit is not in the ctrl. The player's own
 * decode call (0x81348524-0x81348530) fills two fields only - `pEs` from the queued unit's ES
 * pointer and `pPcm` from its own buffer - and never writes `inputEsSize`, so there is no length
 * to trust: the ES pointer is a slot in the player's ring buffer holding *this* access unit, and
 * everything after it is the next one. An AAC `raw_data_block` ends with an `ID_END` element, so
 * a decoder handed the window decodes the first unit and ignores the rest, which is what this
 * does: one packet per call, the whole window, one frame out. (An ADTS stream is the exception -
 * its sync word delimits units, so that case keeps the parser.) The AudioSpecificConfig libavcodec
 * wants is synthesised from the info the player read out of the container.
 */
#include "audiodec.h"

#include "video.h"

#include <libavcodec/avcodec.h>
#include <stdlib.h>
#include <string.h>

#define A0 (c->r[0])
#define A1 (c->r[1])
#define A2 (c->r[2])
#define A3 (c->r[3])

/* The error codes, from vita-headers psp2/audiodec.h. */
#define AUDIODEC_ERROR_API_FAIL 0x807F0000u
#define AUDIODEC_ERROR_INVALID_TYPE 0x807F0001u
#define AUDIODEC_ERROR_NOT_INITIALIZED 0x807F0005u
#define AUDIODEC_ERROR_OUT_OF_MEMORY 0x807F0004u
#define AUDIODEC_ERROR_INVALID_PTR 0x807F0008u
#define AUDIODEC_ERROR_INVALID_HANDLE 0x807F0009u
#define AUDIODEC_ERROR_NOT_HANDLE_IN_USE 0x807F000Au
#define AUDIODEC_ERROR_INVALID_SIZE 0x807F000Du
#define AUDIODEC_ERROR_UNSUPPORTED 0x807F000Eu
#define AUDIODEC_AT9_ERROR_INVALID_CONFIG 0x807F2000u

/* The codec types the header names. */
#define AUDIODEC_TYPE_AT9 0x1003u
#define AUDIODEC_TYPE_MP3 0x1004u
#define AUDIODEC_TYPE_AAC 0x1005u
#define AUDIODEC_TYPE_CELP 0x1006u

/* `SceAudiodecCtrl`, 0x28 bytes; the offsets are the header's field order. */
#define CTRL_SIZE 0x00u
#define CTRL_HANDLE 0x04u
#define CTRL_ES 0x08u
#define CTRL_ES_USED 0x0Cu
#define CTRL_ES_MAX 0x10u
#define CTRL_PCM 0x14u
#define CTRL_PCM_GIVEN 0x18u
#define CTRL_PCM_MAX 0x1Cu
#define CTRL_WORD_LENGTH 0x20u
#define CTRL_INFO 0x24u
#define CTRL_BYTES 0x28u

/* `SceAudiodecInfoAac`: size, isAdts, ch, samplingRate, isSbr. */
#define AAC_INFO_SIZE 4
#define AAC_INFO_IS_ADTS 0x04u
#define AAC_INFO_CH 0x08u
#define AAC_INFO_RATE 0x0Cu
#define AAC_INFO_IS_SBR 0x10u

/* A context size the player rounds up to a memory block; Vita3K publishes the same number for AAC
 * and the guest's own allocation arithmetic (a 1 MB-aligned block) matches it. */
#define AAC_CONTEXT_SIZE 0x18000u

#define AAC_MAX_ES_SIZE 1536u
#define AAC_MAX_PCM_SIZE (2u * 1024u) /* per channel; a frame of 1024 samples, 16-bit */

static u8* ad_mem;

static int ad_ret(GuestCtx* c, u32 value) {
    c->r[0] = value;
    return 1;
}

static u32 ad_rd32(u32 address) {
    u32 value = 0;
    memcpy(&value, ad_mem + address, sizeof value);
    return value;
}

static void ad_wr32(u32 address, u32 value) { memcpy(ad_mem + address, &value, sizeof value); }

static int ad_span(u32 address, u32 size) {
    return address != 0 && (u64)address + (u64)size <= GUEST_MEMORY_SIZE;
}

static int ad_trace_state = -1;
static int ad_trace(void) {
    if (ad_trace_state < 0) {
        const char* value = getenv("W2048_TRACE_AUDIODEC");
        ad_trace_state = (value != NULL && value[0] != '\0' && value[0] != '0') ? 1 : 0;
    }
    return ad_trace_state;
}

/* ---------------------------------------------------------------- the decoders */

typedef struct AudioDecoder {
    int used;
    s32 handle;
    AVCodecContext* codec;
    AVCodecParserContext* parser;
    AVFrame* frame;
    int channels;
    int rate;
    int is_adts;
} AudioDecoder;

static AudioDecoder* ad_decoders;
static u32 ad_capacity;
static u32 ad_count;
static s32 ad_next_handle = 0x71;

/* The tally the run's report prints. */
static u64 ad_created;
static u64 ad_deleted;
static u64 ad_units;
static u64 ad_pcm_bytes;
static u64 ad_failures;

void audiodec_reset(void) {
    for (u32 index = 0; index < ad_capacity; index++) {
        AudioDecoder* decoder = &ad_decoders[index];
        if (!decoder->used) {
            continue;
        }
        if (decoder->frame != NULL) {
            av_frame_free(&decoder->frame);
        }
        if (decoder->parser != NULL) {
            av_parser_close(decoder->parser);
            decoder->parser = NULL;
        }
        if (decoder->codec != NULL) {
            avcodec_free_context(&decoder->codec);
        }
        decoder->used = 0;
    }
    free(ad_decoders);
    ad_decoders = NULL;
    ad_capacity = 0;
    ad_count = 0;
    ad_created = 0;
    ad_deleted = 0;
    ad_units = 0;
    ad_pcm_bytes = 0;
    ad_failures = 0;
    ad_next_handle = 0x71;
}

void audiodec_report(FILE* out) {
    if (ad_created == 0) {
        return;
    }
    fprintf(out, "audiodec        : %llu decoder(s), %llu access units, %llu PCM bytes, %llu failure(s)\n",
            (unsigned long long)ad_created, (unsigned long long)ad_units,
            (unsigned long long)ad_pcm_bytes, (unsigned long long)ad_failures);
}

u64 audiodec_get_units(void) { return ad_units; }
u64 audiodec_get_failures(void) { return ad_failures; }

/* The table grows: a movie needs two decoders, but a table that cannot is a failure the guest
 * stores as a handle (GUARDRAILS 88), and the cost of growing is one realloc. */
static AudioDecoder* ad_slot(void) {
    for (u32 index = 0; index < ad_capacity; index++) {
        if (!ad_decoders[index].used) {
            memset(&ad_decoders[index], 0, sizeof ad_decoders[index]);
            ad_decoders[index].used = 1;
            ad_count++;
            return &ad_decoders[index];
        }
    }
    const u32 capacity = ad_capacity != 0 ? ad_capacity * 2 : 8;
    AudioDecoder* grown = realloc(ad_decoders, capacity * sizeof *grown);
    if (grown == NULL) {
        return NULL;
    }
    memset(grown + ad_capacity, 0, (capacity - ad_capacity) * sizeof *grown);
    ad_decoders = grown;
    AudioDecoder* slot = &ad_decoders[ad_capacity];
    ad_capacity = capacity;
    slot->used = 1;
    ad_count++;
    return slot;
}

static AudioDecoder* ad_find(s32 handle) {
    for (u32 index = 0; index < ad_capacity; index++) {
        if (ad_decoders[index].used && ad_decoders[index].handle == handle) {
            return &ad_decoders[index];
        }
    }
    return NULL;
}

static void ad_release(AudioDecoder* decoder) {
    if (decoder->frame != NULL) {
        av_frame_free(&decoder->frame);
    }
    if (decoder->parser != NULL) {
        av_parser_close(decoder->parser);
        decoder->parser = NULL;
    }
    if (decoder->codec != NULL) {
        avcodec_free_context(&decoder->codec);
    }
    decoder->used = 0;
    if (ad_count > 0) {
        ad_count--;
    }
    ad_deleted++;
}

/* The AudioSpecificConfig libavcodec needs for a raw (non-ADTS) stream, built from the info the
 * player read out of the container: AAC-LC (object type 2), the sampling frequency index, the
 * channel configuration, and an empty GASpecificConfig. */
static int ad_build_asc(int rate, int channels, u8* out) {
    static const int rates[] = {96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050,
                                16000, 12000, 11025, 8000, 7350};
    int index = -1;
    for (int candidate = 0; candidate < (int)(sizeof rates / sizeof rates[0]); candidate++) {
        if (rates[candidate] == rate) {
            index = candidate;
            break;
        }
    }
    if (index < 0) {
        return 0;
    }
    const int object_type = 2; /* AAC-LC */
    const u32 bits = ((u32)object_type << 11) | ((u32)index << 7) | ((u32)(channels & 0xF) << 3);
    out[0] = (u8)(bits >> 8);
    out[1] = (u8)(bits & 0xFF);
    if (ad_trace()) {
        fprintf(stderr, "audiodec: AudioSpecificConfig %02x %02x for %d Hz %d ch\n", out[0], out[1],
                rate, channels);
    }
    return 1;
}

static int ad_create(GuestCtx* c, u32 ctrl, u32 codec_type) {
    if (!ad_span(ctrl, CTRL_BYTES)) {
        return ad_ret(c, AUDIODEC_ERROR_INVALID_PTR);
    }
    if (ad_rd32(ctrl + CTRL_SIZE) != CTRL_BYTES) {
        if (ad_trace()) {
            fprintf(stderr, "audiodec: create: ctrl.size = 0x%x, expected 0x%x\n",
                    ad_rd32(ctrl + CTRL_SIZE), CTRL_BYTES);
        }
        return ad_ret(c, AUDIODEC_ERROR_INVALID_SIZE);
    }
    if (codec_type != AUDIODEC_TYPE_AAC) {
        if (ad_trace()) {
            fprintf(stderr, "audiodec: create: codec type 0x%x is not implemented\n", codec_type);
        }
        return ad_ret(c, AUDIODEC_ERROR_INVALID_TYPE);
    }
    const u32 info = ad_rd32(ctrl + CTRL_INFO);
    if (!ad_span(info, 0x1C)) {
        return ad_ret(c, AUDIODEC_ERROR_INVALID_PTR);
    }

    int channels = (int)ad_rd32(info + AAC_INFO_CH);
    int rate = (int)ad_rd32(info + AAC_INFO_RATE);
    const int is_adts = (int)ad_rd32(info + AAC_INFO_IS_ADTS);
    const int is_sbr = (int)ad_rd32(info + AAC_INFO_IS_SBR);
    /* The stream's real parameters are the demuxer's; the info struct is the player's copy of what
     * this runtime told it through `sceMp4GetStreamInfo`. When the two disagree the copy is the
     * guess and the demuxer is the authority (GUARDRAILS 3): log the disagreement and open the
     * stream the container actually holds. */
    int movie_rate = 0;
    int movie_channels = 0;
    if (video_audio_params(&movie_rate, &movie_channels) &&
        (channels < 1 || channels > 2 || rate < 8000 || rate > 96000) &&
        (channels != movie_channels || rate != movie_rate)) {
        if (ad_trace()) {
            fprintf(stderr,
                    "audiodec: create: info says %d Hz %d ch, the movie's audio is %d Hz %d ch; "
                    "opening the movie's\n",
                    rate, channels, movie_rate, movie_channels);
        }
        rate = movie_rate;
        channels = movie_channels;
    }
    if (channels < 1 || channels > 2 || rate < 8000 || rate > 96000) {
        if (ad_trace()) {
            fprintf(stderr, "audiodec: create: %d Hz %d ch is not a configuration to open\n", rate,
                    channels);
        }
        return ad_ret(c, 0x807F3000u); /* SCE_AUDIODEC_AAC_ERROR_INVALID_CH */
    }

    AudioDecoder* decoder = ad_slot();
    if (decoder == NULL) {
        return ad_ret(c, AUDIODEC_ERROR_OUT_OF_MEMORY);
    }
    decoder->handle = ad_next_handle++;
    decoder->channels = channels;
    decoder->rate = rate;
    decoder->is_adts = is_adts;
    decoder->frame = av_frame_alloc();

    const AVCodec* codec = avcodec_find_decoder(AV_CODEC_ID_AAC);
    if (codec == NULL || decoder->frame == NULL) {
        ad_release(decoder);
        return ad_ret(c, AUDIODEC_ERROR_UNSUPPORTED);
    }
    decoder->codec = avcodec_alloc_context3(codec);
    if (decoder->codec == NULL) {
        ad_release(decoder);
        return ad_ret(c, AUDIODEC_ERROR_OUT_OF_MEMORY);
    }
    av_channel_layout_default(&decoder->codec->ch_layout, channels);
    decoder->codec->sample_rate = rate;
    if (!is_adts) {
        u8 asc[2];
        if (!ad_build_asc(rate, channels, asc)) {
            ad_release(decoder);
            return ad_ret(c, 0x807F3000u);
        }
        decoder->codec->extradata = av_mallocz(sizeof asc + AV_INPUT_BUFFER_PADDING_SIZE);
        if (decoder->codec->extradata == NULL) {
            ad_release(decoder);
            return ad_ret(c, AUDIODEC_ERROR_OUT_OF_MEMORY);
        }
        memcpy(decoder->codec->extradata, asc, sizeof asc);
        decoder->codec->extradata_size = (int)sizeof asc;
    }
    if (avcodec_open2(decoder->codec, codec, NULL) < 0) {
        ad_release(decoder);
        return ad_ret(c, AUDIODEC_ERROR_UNSUPPORTED);
    }
    /* Only an ADTS stream carries its own unit boundaries; a raw MP4 unit does not, and the
     * decoder is handed the player's whole window instead (see the header). */
    if (is_adts) {
        decoder->parser = av_parser_init(AV_CODEC_ID_AAC);
    }

    ad_wr32(ctrl + CTRL_HANDLE, (u32)decoder->handle);
    ad_wr32(ctrl + CTRL_ES_MAX, is_adts ? AAC_MAX_ES_SIZE + 0x100u : AAC_MAX_ES_SIZE);
    ad_wr32(ctrl + CTRL_PCM_MAX, (u32)(channels * AAC_MAX_PCM_SIZE * (is_sbr ? 2 : 1)));
    ad_created++;
    if (ad_trace()) {
        fprintf(stderr,
                "audiodec: create -> handle 0x%x, %d Hz %d ch, adts %d, sbr %d, es max 0x%x, pcm max 0x%x\n",
                (u32)decoder->handle, rate, channels, is_adts, is_sbr, ad_rd32(ctrl + CTRL_ES_MAX),
                ad_rd32(ctrl + CTRL_PCM_MAX));
    }
    return ad_ret(c, 0);
}

/* One access unit in, one frame of S16 interleaved PCM out. */
static int ad_decode_one(AudioDecoder* decoder, const u8* es, u32 es_size, u8* pcm, u32 pcm_room,
                         u32* es_used, u32* pcm_written) {
    *es_used = 0;
    *pcm_written = 0;
    const u8* unit = es;
    int unit_size = (int)es_size;
    if (decoder->parser != NULL && decoder->is_adts) {
        u8* parsed = NULL;
        const int consumed = av_parser_parse2(decoder->parser, decoder->codec, &parsed,
                                              &unit_size, es, (int)es_size, AV_NOPTS_VALUE,
                                              AV_NOPTS_VALUE, 0);
        if (consumed < 0) {
            return -1;
        }
        *es_used = (u32)consumed;
        if (parsed == NULL || unit_size <= 0) {
            return 0; /* the parser needs more bytes before it can name a unit */
        }
        unit = parsed;
    } else {
        *es_used = es_size;
    }

    AVPacket* packet = av_packet_alloc();
    if (packet == NULL) {
        return -1;
    }
    int result = av_new_packet(packet, unit_size);
    if (result == 0) {
        memcpy(packet->data, unit, (size_t)unit_size);
        result = avcodec_send_packet(decoder->codec, packet);
    }
    av_packet_free(&packet);
    if (result < 0) {
        /* A partial or damaged unit is not fatal: the next one is a fresh frame. */
        return 0;
    }
    result = avcodec_receive_frame(decoder->codec, decoder->frame);
    if (result < 0) {
        return 0;
    }
    const int channels = decoder->frame->ch_layout.nb_channels > 0
                             ? decoder->frame->ch_layout.nb_channels
                             : decoder->channels;
    const int samples = decoder->frame->nb_samples;
    const u32 bytes = (u32)samples * (u32)channels * 2u;
    if (bytes > pcm_room) {
        av_frame_unref(decoder->frame);
        return -1;
    }
    /* The format the player asks for is 16-bit interleaved; libavcodec hands AAC back as planar
     * float, so this is the conversion, and it is where a sample-fmt assumption would show. */
    for (int channel = 0; channel < channels; channel++) {
        const float* plane = (const float*)decoder->frame->extended_data[channel];
        s16* out = (s16*)(pcm + (size_t)channel * 2);
        for (int sample = 0; sample < samples; sample++) {
            float value = plane[sample];
            if (value > 1.0f) {
                value = 1.0f;
            } else if (value < -1.0f) {
                value = -1.0f;
            }
            *out = (s16)(value * 32767.0f);
            out += channels;
        }
    }
    av_frame_unref(decoder->frame);
    *pcm_written = bytes;
    return 1;
}

static int ad_decode(GuestCtx* c, u32 ctrl, s32 frames) {
    if (!ad_span(ctrl, CTRL_BYTES)) {
        return ad_ret(c, AUDIODEC_ERROR_INVALID_PTR);
    }
    if (ad_rd32(ctrl + CTRL_SIZE) != CTRL_BYTES) {
        return ad_ret(c, AUDIODEC_ERROR_INVALID_SIZE);
    }
    AudioDecoder* decoder = ad_find((s32)ad_rd32(ctrl + CTRL_HANDLE));
    if (decoder == NULL) {
        return ad_ret(c, AUDIODEC_ERROR_INVALID_HANDLE);
    }
    u32 es = ad_rd32(ctrl + CTRL_ES);
    /* On PS Vita hardware and in Vita3K, SceAudiodecCtrl.inputEsSize (CTRL_ES_USED) is an *output*
     * parameter filled by the decoder, not an input provided by the caller. Vita3K's decode_audio_frames
     * passes ctrl->es_size_max (CTRL_ES_MAX, 1536 bytes) to the decoder, which parses the frame length.
     * In this recomp, video_get_unit_size queries the demuxer's packet size cache for the exact AVPacket
     * size, falling back to CTRL_ES_MAX (1536) if not recorded or after ring wrap. */
    u32 es_size = video_get_unit_size(es);
    if (es_size == 0) {
        es_size = ad_rd32(ctrl + CTRL_ES_USED);
    }
    if (es_size == 0) {
        es_size = ad_rd32(ctrl + CTRL_ES_MAX);
    }
    const u32 pcm = ad_rd32(ctrl + CTRL_PCM);
    const u32 pcm_max = ad_rd32(ctrl + CTRL_PCM_MAX);
    if (!ad_span(es, es_size) || !ad_span(pcm, pcm_max)) {
        return ad_ret(c, AUDIODEC_ERROR_INVALID_PTR);
    }
    if (frames <= 0) {
        frames = 1;
    }
    if (ad_trace() && ad_pcm_bytes == 0) {
        const u8* const head = ad_mem + es;
        fprintf(stderr, "audiodec: es bytes %02x %02x %02x %02x %02x %02x %02x %02x\n", head[0],
                head[1], head[2], head[3], head[4], head[5], head[6], head[7]);
    }
    u32 es_used_total = 0;
    u32 pcm_total = 0;
    for (s32 frame = 0; frame < frames; frame++) {
        u32 es_used = 0;
        u32 pcm_written = 0;
        const int result = ad_decode_one(decoder, ad_mem + es + es_used_total,
                                         es_size > es_used_total ? es_size - es_used_total : 0,
                                         ad_mem + pcm + pcm_total, pcm_max - pcm_total, &es_used,
                                         &pcm_written);
        if (result < 0) {
            ad_failures++;
            return ad_ret(c, AUDIODEC_ERROR_API_FAIL);
        }
        es_used_total += es_used;
        pcm_total += pcm_written;
        if (pcm_written != 0) {
            ad_units++;
        }
    }
    ad_pcm_bytes += pcm_total;
    ad_wr32(ctrl + CTRL_ES_USED, es_used_total);
    ad_wr32(ctrl + CTRL_PCM_GIVEN, pcm_total);
    if (ad_trace()) {
        fprintf(stderr,
                "audiodec: decode -> ctrl 0x%x es 0x%x(input %u, max %u) used %u, "
                "pcm given %u of %u\n",
                ctrl, es, ad_rd32(ctrl + CTRL_ES_USED), ad_rd32(ctrl + CTRL_ES_MAX),
                es_used_total, pcm_total, pcm_max);
    }
    return ad_ret(c, 0);
}

/* ---------------------------------------------------------------- the imports */

static int h_audiodec_init(GuestCtx* c) {
    ad_mem = c->mem;
    if (ad_trace()) {
        fprintf(stderr, "audiodec: InitLibrary type 0x%x, param 0x%x\n", A0, A1);
    }
    return ad_ret(c, 0);
}

static int h_audiodec_term(GuestCtx* c) {
    ad_mem = c->mem;
    if (ad_trace()) {
        fprintf(stderr, "audiodec: TermLibrary type 0x%x\n", A0);
    }
    for (u32 index = 0; index < ad_capacity; index++) {
        if (ad_decoders[index].used) {
            ad_release(&ad_decoders[index]);
        }
    }
    return ad_ret(c, 0);
}

static int h_audiodec_get_context_size(GuestCtx* c) {
    ad_mem = c->mem;
    const u32 ctrl = A0;
    const u32 codec_type = A1;
    if (!ad_span(ctrl, CTRL_BYTES)) {
        return ad_ret(c, AUDIODEC_ERROR_INVALID_PTR);
    }
    if (ad_rd32(ctrl + CTRL_SIZE) != CTRL_BYTES) {
        if (ad_trace()) {
            fprintf(stderr, "audiodec: GetContextSize: ctrl.size = 0x%x\n", ad_rd32(ctrl + CTRL_SIZE));
        }
        return ad_ret(c, AUDIODEC_ERROR_INVALID_SIZE);
    }
    switch (codec_type) {
    case AUDIODEC_TYPE_AAC:
        if (ad_trace()) {
            fprintf(stderr, "audiodec: GetContextSize(AAC) -> 0x%x\n", AAC_CONTEXT_SIZE);
        }
        return ad_ret(c, AAC_CONTEXT_SIZE);
    case AUDIODEC_TYPE_MP3:
    case AUDIODEC_TYPE_CELP:
        return ad_ret(c, 0);
    case AUDIODEC_TYPE_AT9:
        /* ATRAC9 is not one of the movie's codecs; its size comes from the config word, and this
         * answers "not this configuration" rather than a size nobody checked (GUARDRAILS 3). */
        return ad_ret(c, AUDIODEC_AT9_ERROR_INVALID_CONFIG);
    default:
        if (ad_trace()) {
            fprintf(stderr, "audiodec: GetContextSize: codec type 0x%x is not implemented\n", codec_type);
        }
        return ad_ret(c, AUDIODEC_ERROR_INVALID_TYPE);
    }
}

static int h_audiodec_create(GuestCtx* c) {
    ad_mem = c->mem;
    if (ad_trace()) {
        fprintf(stderr, "audiodec: CreateDecoder ctrl 0x%x type 0x%x\n", A0, A1);
    }
    return ad_create(c, A0, A1);
}

static int h_audiodec_create_external(GuestCtx* c) {
    ad_mem = c->mem;
    if (ad_trace()) {
        fprintf(stderr, "audiodec: CreateDecoderExternal ctrl 0x%x type 0x%x va 0x%x size 0x%x\n", A0,
                A1, A2, A3);
    }
    return ad_create(c, A0, A1);
}

static int h_audiodec_delete(GuestCtx* c) {
    ad_mem = c->mem;
    const u32 ctrl = A0;
    if (!ad_span(ctrl, CTRL_BYTES)) {
        return ad_ret(c, AUDIODEC_ERROR_INVALID_PTR);
    }
    AudioDecoder* decoder = ad_find((s32)ad_rd32(ctrl + CTRL_HANDLE));
    if (decoder == NULL) {
        return ad_ret(c, AUDIODEC_ERROR_NOT_HANDLE_IN_USE);
    }
    if (ad_trace()) {
        fprintf(stderr, "audiodec: DeleteDecoder handle 0x%x\n", (u32)decoder->handle);
    }
    const s32 handle = decoder->handle;
    ad_release(decoder);
    ad_wr32(ctrl + CTRL_HANDLE, (u32)handle);
    return ad_ret(c, 0);
}

static int h_audiodec_delete_external(GuestCtx* c) {
    ad_mem = c->mem;
    return h_audiodec_delete(c);
}

static int h_audiodec_decode(GuestCtx* c) {
    ad_mem = c->mem;
    return ad_decode(c, A0, 1);
}

static int h_audiodec_decode_nframes(GuestCtx* c) {
    ad_mem = c->mem;
    return ad_decode(c, A0, (s32)A1);
}

static int h_audiodec_clear_context(GuestCtx* c) {
    ad_mem = c->mem;
    AudioDecoder* decoder = ad_find((s32)ad_rd32(A0 + CTRL_HANDLE));
    if (decoder != NULL && decoder->codec != NULL) {
        avcodec_flush_buffers(decoder->codec);
    }
    return ad_ret(c, 0);
}

const HleEntry audiodec_entries[] = {
    {"SceAudiodec", "sceAudiodecInitLibrary", h_audiodec_init},
    {"SceAudiodec", "sceAudiodecTermLibrary", h_audiodec_term},
    {"SceAudiodec", "sceAudiodecGetContextSize", h_audiodec_get_context_size},
    {"SceAudiodec", "sceAudiodecCreateDecoder", h_audiodec_create},
    {"SceAudiodec", "sceAudiodecCreateDecoderExternal", h_audiodec_create_external},
    {"SceAudiodec", "sceAudiodecDeleteDecoder", h_audiodec_delete},
    {"SceAudiodec", "sceAudiodecDeleteDecoderExternal", h_audiodec_delete_external},
    {"SceAudiodec", "sceAudiodecDecode", h_audiodec_decode},
    {"SceAudiodec", "sceAudiodecDecodeNFrames", h_audiodec_decode_nframes},
    {"SceAudiodec", "sceAudiodecClearContext", h_audiodec_clear_context},
    {"SceAudiodecUser", "sceAudiodecInitLibrary", h_audiodec_init},
    {"SceAudiodecUser", "sceAudiodecTermLibrary", h_audiodec_term},
    {"SceAudiodecUser", "sceAudiodecGetContextSize", h_audiodec_get_context_size},
    {"SceAudiodecUser", "sceAudiodecCreateDecoder", h_audiodec_create},
    {"SceAudiodecUser", "sceAudiodecCreateDecoderExternal", h_audiodec_create_external},
    {"SceAudiodecUser", "sceAudiodecDeleteDecoder", h_audiodec_delete},
    {"SceAudiodecUser", "sceAudiodecDeleteDecoderExternal", h_audiodec_delete_external},
    {"SceAudiodecUser", "sceAudiodecDecode", h_audiodec_decode},
    {"SceAudiodecUser", "sceAudiodecDecodeNFrames", h_audiodec_decode_nframes},
    {"SceAudiodecUser", "sceAudiodecClearContext", h_audiodec_clear_context},
    {NULL, NULL, NULL},
};
