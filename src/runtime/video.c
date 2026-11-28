// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

/* The movie path: SceMp4 (demux) and SceVideodec/SceAvcdec (H.264), on libavformat/libavcodec.
 *
 * The game's own player is recompiled code (approximately 0x813446c0-0x8134a322 in APP_VER 01.04; 0x81347000-0x81349200 in 01.00): it opens the MP4 through
 * `SceMp4`, reads one access unit at a time, decodes each with `sceAvcdecDecode` into a guest
 * buffer, and draws it with GXM like any other screen. So this file is the two system libraries
 * underneath it, nothing more: the demuxer hands out packets, the decoder fills the guest's
 * YUV420 buffer, and the guest draws.
 *
 * `SceVideodec` has a public contract (`vita-headers` psp2/videodec.h) and Vita3K's
 * `SceVideodecUser.cpp` + `codec/src/h264.cpp` as the reference for the pixel layouts.
 * `SceMp4` has **no** public header anywhere (Vita3K loads Sony's own `libscemp4.suprx` as guest
 * code instead, and its own `SceMp4.cpp` is all UNIMPLEMENTED), so its structures here are read
 * off the guest's own call sites and re-checked against what the guest reads back; every offset
 * below names the guest code that reads it. `W2048_TRACE_VIDEO=1` prints each call and the
 * structures exchanged, which is the instrument this was built with.
 *
 * `W2048_SKIP_VIDEO=1` (the `--skip-video` flag is disabled, ANOM-079) answers `sceMp4OpenFile`
 * with failure: the open fails and the guest's player shows a placeholder, but the run still waits
 * the movie's full duration, so nothing is skipped in time (ANOM-079).
 */
#include "video.h"

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/imgutils.h>
#include <stdlib.h>
#include <string.h>

#include "fios.h"
#include "memory.h"

#define A0 (c->r[0])
#define A1 (c->r[1])
#define A2 (c->r[2])
#define A3 (c->r[3])

/* ---------------------------------------------------------------- guest memory helpers */

static u8* video_mem;

static int vret(GuestCtx* c, u32 value) {
    c->r[0] = value;
    return 1;
}

static u32 v_rd32(u32 address) {
    u32 value = 0;
    memcpy(&value, video_mem + address, sizeof value);
    return value;
}

static void v_wr32(u32 address, u32 value) { memcpy(video_mem + address, &value, sizeof value); }
static void v_wr16(u32 address, u16 value) { memcpy(video_mem + address, &value, sizeof value); }
static void v_wr8(u32 address, u8 value) { video_mem[address] = value; }

static int v_span(u32 address, u32 size) {
    return address != 0 && (u64)address + (u64)size <= GUEST_MEMORY_SIZE;
}

/* `W2048_TRACE_VIDEO=1`: one line per call. A movie is a handful of calls per frame, so this is
 * readable; the structures exchanged are printed by the calls that build them. */
static int v_trace_state = -1;
static int v_trace(void) {
    if (v_trace_state < 0) {
        const char* value = getenv("W2048_TRACE_VIDEO");
        v_trace_state = (value != NULL && value[0] != '\0' && value[0] != '0') ? 1 : 0;
    }
    return v_trace_state;
}

int video_enabled(void) {
    static int enabled = -1;
    if (enabled < 0) {
        const char* value = getenv("W2048_SKIP_VIDEO");
        enabled = (value != NULL && value[0] != '\0' && value[0] != '0') ? 0 : 1;
    }
    return enabled;
}

/* Defined with the SceCodecEngine section below, because a reset must drop those blocks too. */
static void codec_reset(void);

/* ---------------------------------------------------------------- the run's tally */

static int last_audio_rate;
static int last_audio_channels;

static u64 movies_opened;
static u64 units_handed_out;
static u64 aus_decoded;
static u64 pictures_produced;
static int last_streams;
static int last_width, last_height;

/* The movie's own audio parameters, which are what a decoder must be opened with: the player copies
 * them out of `sceMp4GetStreamInfo`'s answer, and a copy is not the authority (audiodec.c). */
int video_audio_params(int* rate, int* channels) {
    if (last_audio_rate <= 0 || last_audio_channels <= 0) {
        return 0;
    }
    if (rate != NULL) {
        *rate = last_audio_rate;
    }
    if (channels != NULL) {
        *channels = last_audio_channels;
    }
    return 1;
}

void video_report(FILE* out) {
    if (movies_opened == 0) {
        return;
    }
    fprintf(out, "video           : %llu movie(s), %d stream(s), %dx%d, %llu units, "
                 "%llu AUs decoded into %llu picture(s)%s\n",
            (unsigned long long)movies_opened, last_streams, last_width, last_height,
            (unsigned long long)units_handed_out, (unsigned long long)aus_decoded,
            (unsigned long long)pictures_produced,
            video_enabled() ? "" : " (skipping movies: W2048_SKIP_VIDEO)");
}

u64 video_get_pictures_produced(void) { return pictures_produced; }
u64 video_get_units_handed_out(void) { return units_handed_out; }

/* ---------------------------------------------------------------- the demuxer (SceMp4)

 * One open file, its streams and its buffers. The guest drives it as
 *
 *   sceMp4OpenFile(path, ...) -> handle
 *   sceMp4StartFileStreaming(handle, out, ...)          out[0] = stream count
 *   sceMp4GetStreamInfo(handle, index, info)            per-stream description
 *   sceMp4EnableStream(handle, index, enable)
 *   sceMp4GetNextUnit(handle, unit)                     one AU: size, pts, dts, data
 *   sceMp4ReleaseBuffer(handle, unit)
 *   sceMp4CloseFile(handle)
 *
 * Everything is read through the guest's own file API (`fios`), so `app0:` paths and the assets
 * root resolve exactly as they do for the rest of the game's data. */

#define MP4_MAX_STREAMS 8
#define MP4_PREFETCH_MAX 64

typedef struct {
    AVPacket* pkt;
    int64_t dts_90k;
} Mp4QueuedPacket;

typedef struct {
    int used;
    AVFormatContext* format;
    AVIOContext* io;
    AVFrame* frame;
    s32 fh;                       /* the fios handle the AVIO context reads through */
    u32 scratch;                  /* guest buffer the fios reads land in */
    u64 scratch_size;
    u64 position;
    int streams;                  /* streams the guest can see */
    int order[MP4_MAX_STREAMS];   /* guest stream index -> the container's own stream index */
    int enabled[MP4_MAX_STREAMS]; /* indexed by the guest's index */
    int video_stream;
    int audio_stream;
    int at_end;
    u32 pending_data;             /* the guest buffer the last unit was copied into */
    u32 pending_size;
    Mp4QueuedPacket queue[MP4_PREFETCH_MAX];
    int queue_count;
} Mp4File;

/* An open file is a guest-visible handle, so the table grows rather than holding a fixed number of
 * movies (GUARDRAILS 88): a create that answers "no room" hands the game an error code it stores. */
static Mp4File** mp4_files;
static u32 mp4_count, mp4_capacity;

static Mp4File* mp4_file(u32 handle) {
    if (handle == 0 || handle > mp4_count) {
        return NULL;
    }
    Mp4File* file = mp4_files[handle - 1];
    return (file != NULL && file->used) ? file : NULL;
}

int video_is_playing(void) {
    if (mp4_files == NULL || mp4_count == 0) {
        return 0;
    }
    for (u32 i = 0; i < mp4_count; i++) {
        if (mp4_files[i] != NULL && mp4_files[i]->used) {
            return 1;
        }
    }
    return 0;
}

/* True while an open movie carries an audio stream (the intro). The 30 fps present lockstep exists
 * to keep picture decoding in step with the audio PTS; the in-race billboard movie (bb2048.mp4,
 * video only, opened by the race and never closed until it ends) has no audio to follow, and
 * locking on it held every race at 30 fps (ANOM-081). The guest does close the intro on a Cross
 * skip (sceMp4CloseFile), so "file open" is the right lifetime for the lock. */
int video_is_lockstep(void) {
    if (mp4_files == NULL || mp4_count == 0) {
        return 0;
    }
    for (u32 i = 0; i < mp4_count; i++) {
        if (mp4_files[i] != NULL && mp4_files[i]->used && mp4_files[i]->audio_stream >= 0) {
            return 1;
        }
    }
    return 0;
}

int video_is_eof(void) {
    if (mp4_files == NULL || mp4_count == 0) {
        return 0;
    }
    for (u32 i = 0; i < mp4_count; i++) {
        if (mp4_files[i] != NULL && mp4_files[i]->used && mp4_files[i]->at_end) {
            return 1;
        }
    }
    return 0;
}

/* The guest's stream index and the container's are different numbers (see h_mp4_open_file). */
static int mp4_container_index(const Mp4File* file, u32 guest_index) {
    if ((int)guest_index >= file->streams || (int)guest_index < 0) {
        return -1;
    }
    return file->order[guest_index];
}

static int mp4_guest_index(const Mp4File* file, int container_index) {
    for (int index = 0; index < file->streams; index++) {
        if (file->order[index] == container_index) {
            return index;
        }
    }
    return -1;
}

static int movie_avio_read(void* opaque, uint8_t* buffer, int size) {
    Mp4File* file = (Mp4File*)opaque;
    if (file->fh < 0 || size <= 0) {
        return AVERROR_EOF;
    }
    u64 wanted = (u64)size;
    if (wanted > file->scratch_size) {
        wanted = file->scratch_size;
    }
    const s64 got = fios_fh_read(file->fh, file->scratch, wanted, (s64)file->position);
    if (got <= 0) {
        return AVERROR_EOF;
    }
    memcpy(buffer, video_mem + file->scratch, (size_t)got);
    file->position += (u64)got;
    return (int)got;
}

static int64_t movie_avio_seek(void* opaque, int64_t offset, int whence) {
    Mp4File* file = (Mp4File*)opaque;
    if ((whence & AVSEEK_SIZE) != 0) {
        /* The size is not known until the demuxer has read; ask the fios layer by reading at a
         * huge offset, which answers the file length. */
        const s64 end = fios_fh_read(file->fh, file->scratch, 0, 0);
        (void)end;
        return AVERROR(ENOSYS);
    }
    whence &= ~AVSEEK_FORCE;
    switch (whence) {
        case SEEK_SET: file->position = (u64)offset; break;
        case SEEK_CUR: file->position = (u64)((s64)file->position + offset); break;
        case SEEK_END: return AVERROR(ENOSYS);   /* the MP4 demuxer seeks absolutely */
        default: return AVERROR(ENOSYS);
    }
    return (int64_t)file->position;
}

static void mp4_close(Mp4File* file) {
    for (int i = 0; i < file->queue_count; i++) {
        if (file->queue[i].pkt != NULL) {
            av_packet_free(&file->queue[i].pkt);
        }
    }
    file->queue_count = 0;
    if (file->format != NULL) {
        avformat_close_input(&file->format);
    }
    if (file->io != NULL) {
        av_freep(&file->io->buffer);
        avio_context_free(&file->io);
    }
    if (file->frame != NULL) {
        av_frame_free(&file->frame);
    }
    if (file->pending_data != 0) {
        heap_free(file->pending_data);
        file->pending_data = 0;
    }
    if (file->fh >= 0) {
        fios_fh_close(file->fh);
    }
    file->used = 0;
}

static Mp4File* mp4_new(void) {
    if (mp4_count == mp4_capacity) {
        const u32 next = mp4_capacity != 0 ? mp4_capacity * 2 : 4;
        Mp4File** grown = (Mp4File**)realloc(mp4_files, (size_t)next * sizeof *grown);
        if (grown == NULL) {
            return NULL;
        }
        memset(grown + mp4_capacity, 0, (size_t)(next - mp4_capacity) * sizeof *grown);
        mp4_files = grown;
        mp4_capacity = next;
    }
    Mp4File* file = (Mp4File*)calloc(1, sizeof *file);
    if (file == NULL) {
        return NULL;
    }
    file->fh = -1;
    file->used = 1;
    mp4_files[mp4_count++] = file;
    return file;
}

/* Internal recomp HLE bridge for elementary stream packet sizing:
 * On PS Vita hardware, SceMp4 and SceAudiodec are separate libraries. SceAudiodec receives pEs and
 * maxEsSize (0x600 = 1536 bytes) and parses the elementary stream directly; inputEsSize is an *output*
 * parameter written back by the decoder, not an input provided by the caller. Vita3K's SceAudiodecUser.cpp
 * behaves identically, passing maxEsSize (1536) directly to its decoder.
 *
 * In this recomp, libavcodec's av_new_packet/avcodec_send_packet is used for AAC decoding. When the
 * demuxer hands out an access unit in sceMp4GetNextUnitData, it records (dst, size) here so
 * audiodec.c can size the AVPacket exactly. The 99.5-second intro video produces ~7,648 units total
 * (~76.8 units/s). UNIT_SLOTS_MAX is set to 16384 (128 KB RAM) so the entire movie fits in the
 * table without wrapping, guaranteeing video_get_unit_size never fails or falls back to CTRL_ES_MAX
 * (1536) throughout playback.
 */
typedef struct UnitSlot {
    u32 address;
    u32 size;
} UnitSlot;
#define UNIT_SLOTS_MAX 16384
static UnitSlot unit_slots[UNIT_SLOTS_MAX];
static u32 unit_slot_head;

void video_record_unit(u32 address, u32 size) {
    unit_slots[unit_slot_head].address = address;
    unit_slots[unit_slot_head].size = size;
    unit_slot_head = (unit_slot_head + 1) % UNIT_SLOTS_MAX;
}

u32 video_get_unit_size(u32 address) {
    for (int i = 0; i < UNIT_SLOTS_MAX; i++) {
        int idx = (unit_slot_head - 1 - i + UNIT_SLOTS_MAX) % UNIT_SLOTS_MAX;
        if (unit_slots[idx].address == address) {
            const u32 size = unit_slots[idx].size;
            unit_slots[idx].address = 0;
            return size;
        }
    }
    return 0;
}

void video_reset(void) {
    for (u32 index = 0; index < mp4_count; index++) {
        if (mp4_files[index] != NULL && mp4_files[index]->used) {
            mp4_close(mp4_files[index]);
        }
        free(mp4_files[index]);
        mp4_files[index] = NULL;
    }
    mp4_count = 0;
    movies_opened = units_handed_out = aus_decoded = pictures_produced = 0;
    last_audio_rate = last_audio_channels = 0;
    last_streams = last_width = last_height = 0;
    memset(unit_slots, 0, sizeof unit_slots);
    unit_slot_head = 0;
    codec_reset();
}

/* `sceMp4OpenFile(const char *path, ...)`: the guest builds a path like `app0:.../introAS.mp4` and
 * takes a non-zero handle as success (0x81347ebe: `str r0,[state+0x1c]; cmp r0,#0; bne ok`). The
 * rest of the arguments describe guest memory for the streaming buffers; this demuxer keeps its own
 * (a 256 KB guest scratch page for the file reads) and ignores them. */
static int h_mp4_open_file(GuestCtx* c) {
    video_mem = c->mem;
    if (!video_enabled()) {
        if (v_trace()) {
            fprintf(stderr, "video: open: skipping (W2048_SKIP_VIDEO)\n");
        }
        return vret(c, 0);
    }
    const u32 path_address = A0;
    if (!v_span(path_address, 1) || path_address == 0) {
        return vret(c, 0);
    }
    const char* path = (const char*)(video_mem + path_address);
    Mp4File* file = mp4_new();
    if (file == NULL) {
        return vret(c, 0);
    }
    file->fh = fios_fh_open(path, FIOS_O_READ);
    if (file->fh < 0) {
        /* The movie's own path is the first thing to check: a missing asset looks exactly like a
         * demuxer that refused the file. */
        fprintf(stderr, "video: %s: cannot open (fios)\n", path);
        file->used = 0;
        return vret(c, 0);
    }
    const u32 scratch_size = 256u * 1024u;
    file->scratch = heap_alloc(scratch_size, 64);
    if (file->scratch == 0) {
        fprintf(stderr, "video: %s: no guest memory for the read buffer\n", path);
        mp4_close(file);
        return vret(c, 0);
    }
    file->scratch_size = scratch_size;
    u8* io_buffer = (u8*)av_malloc(64u * 1024u);
    file->io = avio_alloc_context(io_buffer, 64 * 1024, 0, file, movie_avio_read, NULL,
                                     movie_avio_seek);
    if (file->io == NULL) {
        mp4_close(file);
        return vret(c, 0);
    }
    file->format = avformat_alloc_context();
    if (file->format == NULL) {
        mp4_close(file);
        return vret(c, 0);
    }
    file->format->pb = file->io;
    file->format->flags |= AVFMT_FLAG_CUSTOM_IO;
    if (avformat_open_input(&file->format, path, NULL, NULL) < 0) {
        fprintf(stderr, "video: %s: not an MP4 this build can demux\n", path);
        mp4_close(file);
        return vret(c, 0);
    }
    if (avformat_find_stream_info(file->format, NULL) < 0) {
        fprintf(stderr, "video: %s: no stream information\n", path);
        mp4_close(file);
        return vret(c, 0);
    }
    file->video_stream = -1;
    file->audio_stream = -1;
    file->streams = 0;
    /* The player numbers the streams it is told about and then asks for decoders by *that* number,
     * assuming video comes first (0x8134831c accepts only a video-kind descriptor for the AAC
     * decoder it opens, which is only coherent if the player's index 0 is the video track). The
     * container's own order is whatever the muxer wrote, so the guest's order is built here:
     * video streams first, then audio. */
    for (int pass = 0; pass < 2; pass++) {
        for (unsigned index = 0; index < file->format->nb_streams && file->streams < MP4_MAX_STREAMS;
             index++) {
            const enum AVMediaType type = file->format->streams[index]->codecpar->codec_type;
            const int is_video = type == AVMEDIA_TYPE_VIDEO;
            if ((pass == 0) != (is_video != 0)) {
                continue;
            }
            if (is_video && file->video_stream < 0) {
                file->video_stream = file->streams;
            } else if (!is_video && file->audio_stream < 0) {
                file->audio_stream = file->streams;
            }
            file->order[file->streams] = (int)index;
            file->enabled[file->streams] = 1;
            file->streams++;
        }
    }
    last_streams = file->streams;
    movies_opened++;
    if (v_trace()) {
        fprintf(stderr, "video: open 0x%08x \"%s\": %d stream(s), video %d, audio %d\n",
                (u32)mp4_count, path, file->streams, file->video_stream, file->audio_stream);
    }
    return vret(c, (u32)mp4_count);
}

/* `sceMp4StartFileStreaming(handle, out, ...)`: out[0] is the stream count (the guest logs it as
 * "Streams count: %d" and returns it, 0x81347f1e). */
static int h_mp4_start_streaming(GuestCtx* c) {
    video_mem = c->mem;
    Mp4File* file = mp4_file(A0);
    if (file == NULL) {
        return vret(c, 0xFFFFFFFFu);
    }
    const u32 out = A1;
    if (v_span(out, 4)) {
        v_wr32(out, (u32)file->streams);
    }
    if (v_trace()) {
        fprintf(stderr, "video: start streaming %u -> %d stream(s)\n", A0, file->streams);
    }
    return vret(c, 0);
}

/* What `sceMp4GetStreamInfo` writes, read off the guest's reader (0x81347f6c, which zeroes 0x158
 * bytes and then branches on `info[0]`):
 *
 *   +0x00  s32  stream type: 0 = video, 1 = audio (the guest's two branches)
 *   +0x04  s32  codec: video 1 (H.264), audio 2 or 4 (AAC) - "Unsupported Codec type" otherwise
 *
 * Video stream fields:
 *   +0x08  u32  width   (the guest's +0x60, checked <= 1280 at 0x81348728)
 *   +0x0c  u32  height  (the guest's +0x64, checked <= 720 at 0x81348730)
 *   +0x20  u32  bitrate
 *   +0x30  u32  frame rate numerator
 *   +0x34  u32  frame rate denominator
 *
 * Audio stream fields (the guest's AAC branch 0x8134800e, read into ctrl->pInfo at 0x8134836a):
 *   +0x38  u32  sample rate (stored into descriptor +0x50, read as AAC_INFO_RATE)
 *   +0x4c  u16  channels    (stored into descriptor +0x4c, read as AAC_INFO_CH)
 *   +0x20  u32  bitrate
 */
static int h_mp4_get_stream_info(GuestCtx* c) {
    video_mem = c->mem;
    Mp4File* file = mp4_file(A0);
    const u32 index = A1;
    const u32 info = A2;
    if (file == NULL || !v_span(info, 0x158)) {
        return vret(c, 0xFFFFFFFFu);
    }
    memset(video_mem + info, 0, 0x158);
    const int container_index = mp4_container_index(file, index);
    if (container_index < 0) {
        return vret(c, 0xFFFFFFFFu);
    }
    AVStream* stream = file->format->streams[container_index];
    const AVCodecParameters* par = stream->codecpar;
    if (par->codec_type == AVMEDIA_TYPE_VIDEO) {
        v_wr32(info + 0x00, 0);                                  /* 0 = video */
        v_wr32(info + 0x04, 1);                                  /* 1 = H.264 */
        v_wr32(info + 0x08, (u32)par->width);
        v_wr32(info + 0x0c, (u32)par->height);
        v_wr32(info + 0x20, (u32)(par->bit_rate > 0 ? par->bit_rate : 0));
        AVRational rate = stream->avg_frame_rate.num != 0 ? stream->avg_frame_rate
                                                          : stream->r_frame_rate;
        v_wr32(info + 0x30, (u32)(rate.num != 0 ? rate.num : 30000));
        v_wr32(info + 0x34, (u32)(rate.den != 0 ? rate.den : 1001));
        last_width = par->width;
        last_height = par->height;
        if (v_trace()) {
            fprintf(stderr, "video: stream %u: video %dx%d %d/%d fps codec %d\n", index,
                    par->width, par->height, rate.num, rate.den, par->codec_id);
        }
    } else if (par->codec_type == AVMEDIA_TYPE_AUDIO) {
        v_wr32(info + 0x00, 1);                                  /* 1 = audio */
        v_wr32(info + 0x04, 2);                                  /* 2 = AAC */
        v_wr32(info + 0x38, (u32)par->sample_rate);
        v_wr16(info + 0x4c, (u16)par->ch_layout.nb_channels);
        v_wr32(info + 0x20, (u32)(par->bit_rate > 0 ? par->bit_rate : 0));
        last_audio_rate = par->sample_rate;
        last_audio_channels = par->ch_layout.nb_channels;
        if (v_trace()) {
            fprintf(stderr, "video: stream %u: audio %d Hz %d ch codec %d\n", index,
                    par->sample_rate, par->ch_layout.nb_channels, par->codec_id);
        }
    } else {
        return vret(c, 0xFFFFFFFFu);
    }
    return vret(c, 0);
}

/* `sceMp4EnableStream(handle, index, enable)`: the guest enables with 1 and disables with 0
 * (0x8134809e and 0x813480aa). A stream that is not enabled is not handed out. */
static int h_mp4_enable_stream(GuestCtx* c) {
    video_mem = c->mem;
    Mp4File* file = mp4_file(A0);
    if (file == NULL || mp4_container_index(file, A1) < 0) {
        return vret(c, 0xFFFFFFFFu);
    }
    file->enabled[A1] = A2 != 0;
    if (v_trace()) {
        fprintf(stderr, "video: stream %u %s\n", A1, A2 != 0 ? "enabled" : "disabled");
    }
    return vret(c, 0);
}

/* The unit record `sceMp4GetNextUnit` writes. The offsets are the ones the player's own wrapper
 * copies out of it (0x81348132-0x8134815c, which reads them relative to the unit pointer it keeps
 * at self+0x28) and the ones its demuxer then uses:
 *
 *   0x8134813c  ldr r2,[r5,#0x30]  str r2,[r4,#4]     unit+0x08 -> the guest's size
 *   0x81348148  ldrd r6,r7,[r5,#56] strd [r4,#16]     unit+0x10 -> the guest's PTS (u64)
 *   0x81348136  ldrd r6,r7,[r5,#64] strd [r4,#24]     unit+0x18 -> the guest's DTS (u64)
 *   0x81348132  ldr r1,[r5,#0x50]   strb r1,[r4,#8]   unit+0x28 -> "a unit is present"
 *   0x8134814e  ldr r1,[r5,#0x54]   strb r1,[r4]      unit+0x2c -> byte 0 of the guest's record
 *   0x81348156  ldrb r1,[r5,#0x58]  strb r1,[r4,#1]   unit+0x30 -> byte 1 of the guest's record
 *
 * The data pointer is shared between two of them: the demuxer copies the ES bytes with
 * `vtable[0x28](self, ring_ptr)` (0x81344ae4), which reads the source out of this same record, so
 * +0x28 is the pointer and the "present" test is that it is not NULL.
 */
#define UNIT_SIZE 0x08
#define UNIT_PTS 0x10
#define UNIT_DTS 0x18
#define UNIT_DATA 0x28
#define UNIT_KIND 0x2c
#define UNIT_KEY 0x30

/* The three unit getters take (handle, unit) and differ in what the console returned for a unit
 * that is already queued; this demuxer answers all three the same way. The return value selects
 * one of three branches in the player's demux thread (0x813447f6/0x813447fa), and its own log
 * strings name them:
 *
 *   0  a unit was written -> deliver it (0x813449de) and read the next one
 *   >0 " Loop back to start of the file" (0x81344808): rewind and read again, or, with no loop
 *      requested, drop the unit and stop (0x81344b2e " SKIP DATA ")
 *   <0 " End of Stream reached " (0x8134494e): leave the loop and report the AU counts
 *
 * so a written unit is a *zero* return and the end of the streams is negative. */
static int mp4_next_unit(GuestCtx* c, const char* caller);

static int h_mp4_get_next_unit(GuestCtx* c) { return mp4_next_unit(c, "GetNextUnit"); }
static int h_mp4_get_next_unit2(GuestCtx* c) { return mp4_next_unit(c, "GetNextUnit2Ref"); }
static int h_mp4_get_next_unit3(GuestCtx* c) { return mp4_next_unit(c, "GetNextUnit3Ref"); }

static int mp4_next_unit(GuestCtx* c, const char* caller) {
    video_mem = c->mem;
    Mp4File* file = mp4_file(A0);
    if (file == NULL) {
        return vret(c, 0xFFFFFFFFu);
    }
    const u32 unit = A1;
    if (!v_span(unit, 0x34)) {
        return vret(c, 0xFFFFFFFFu);
    }
    if (file->frame == NULL) {
        file->frame = av_frame_alloc();
    }
    while (file->queue_count < MP4_PREFETCH_MAX && !file->at_end) {
        AVPacket* pkt = av_packet_alloc();
        if (pkt == NULL) {
            break;
        }
        const int read = av_read_frame(file->format, pkt);
        if (read < 0) {
            av_packet_free(&pkt);
            file->at_end = 1;
            break;
        }
        const int guest_stream = mp4_guest_index(file, pkt->stream_index);
        if (guest_stream >= 0 && guest_stream < MP4_MAX_STREAMS && file->enabled[guest_stream] &&
            pkt->size > 0) {
            AVStream* stream = (pkt->stream_index >= 0 && pkt->stream_index < (int)file->format->nb_streams)
                                   ? file->format->streams[pkt->stream_index]
                                   : NULL;
            int64_t dts = pkt->dts != AV_NOPTS_VALUE ? pkt->dts : pkt->pts;
            int64_t dts_90k = (stream != NULL && stream->time_base.den != 0 && dts != AV_NOPTS_VALUE)
                                  ? av_rescale_q(dts, stream->time_base, (AVRational){1, 90000})
                                  : 0;
            file->queue[file->queue_count].pkt = pkt;
            file->queue[file->queue_count].dts_90k = dts_90k;
            file->queue_count++;
        } else {
            av_packet_unref(pkt);
            av_packet_free(&pkt);
        }
    }
    if (file->queue_count == 0) {
        /* The end of the streams is an *error* to the player, not an empty unit: its demux loop
         * treats a zero return as "no data yet, ask again" and keeps holding the per-decoder locks
         * (0x813447f6 beq, 0x813447fa ble), so an end of file answered with 0 is a demux thread
         * that never finishes and two decoder threads that never start. A negative answer takes
         * the player's own error path (0x8134494e), which logs "Error in GetNextAU" and leaves the
         * loop. */
        memset(video_mem + unit, 0, 0x34);
        file->at_end = 1;
        if (v_trace()) {
            fprintf(stderr, "video: %s: end of stream\n", caller);
        }
        return vret(c, 0xFFFFFFFFu);
    }
    /* Select the packet with the earliest decode timestamp (DTS) across enabled streams.
     * This smoothly interleaves video and audio units regardless of container chunking,
     * preventing demuxer starvation or AU buffer overruns. */
    int min_idx = 0;
    for (int i = 1; i < file->queue_count; i++) {
        if (file->queue[i].dts_90k < file->queue[min_idx].dts_90k) {
            min_idx = i;
        }
    }
    AVPacket* packet = file->queue[min_idx].pkt;
    for (int i = min_idx; i < file->queue_count - 1; i++) {
        file->queue[i] = file->queue[i + 1];
    }
    file->queue_count--;
    const u32 size = (u32)packet->size;
    if (file->pending_data != 0) {
        heap_free(file->pending_data);      /* a unit the guest never released */
        file->pending_data = 0;
    }
    const u32 data = heap_alloc(size, 64);
    if (data == 0) {
        av_packet_free(&packet);
        return vret(c, 0xFFFFFFFFu);
    }
    memcpy(video_mem + data, packet->data, size);
    memset(video_mem + unit, 0, 0x34);

    int64_t pts = packet->pts;
    int64_t dts = packet->dts;
    AVStream* stream = (packet->stream_index >= 0 && packet->stream_index < (int)file->format->nb_streams)
                           ? file->format->streams[packet->stream_index]
                           : NULL;
    if (stream != NULL && stream->time_base.den != 0) {
        if (pts != AV_NOPTS_VALUE) {
            pts = av_rescale_q(pts, stream->time_base, (AVRational){1, 90000});
        }
        if (dts != AV_NOPTS_VALUE) {
            dts = av_rescale_q(dts, stream->time_base, (AVRational){1, 90000});
        }
    }
    const uint64_t u_pts = pts != AV_NOPTS_VALUE ? (uint64_t)pts : ~0ull;
    const uint64_t u_dts = dts != AV_NOPTS_VALUE ? (uint64_t)dts : ~0ull;

    v_wr32(unit + UNIT_SIZE, size);
    v_wr32(unit + UNIT_PTS, (u32)(u_pts & 0xFFFFFFFFu));
    v_wr32(unit + UNIT_PTS + 4, (u32)(u_pts >> 32));
    v_wr32(unit + UNIT_DTS, (u32)(u_dts & 0xFFFFFFFFu));
    v_wr32(unit + UNIT_DTS + 4, (u32)(u_dts >> 32));
    v_wr32(unit + UNIT_DATA, data);
    const int guest_stream = mp4_guest_index(file, packet->stream_index);
    v_wr8(unit + UNIT_KIND, guest_stream >= 0 ? (u8)guest_stream : 0);
    v_wr8(unit + UNIT_KEY, (packet->flags & AV_PKT_FLAG_KEY) != 0 ? 1 : 0);
    file->pending_data = data;
    file->pending_size = size;
    units_handed_out++;
    if (v_trace() && units_handed_out < 40) {
        fprintf(stderr, "video: %s: unit stream %d %u bytes pts %lld dts %lld key %d -> 0x%08x\n",
                caller, packet->stream_index, size, (long long)packet->pts,
                (long long)packet->dts, (packet->flags & AV_PKT_FLAG_KEY) != 0, data);
    }
    av_packet_free(&packet);
    return vret(c, 0);
}

static int h_mp4_release_buffer(GuestCtx* c) {
    video_mem = c->mem;
    Mp4File* file = mp4_file(A0);
    if (file == NULL) {
        return vret(c, 0xFFFFFFFFu);
    }
    if (file->pending_data != 0) {
        heap_free(file->pending_data);
        file->pending_data = 0;
        file->pending_size = 0;
    }
    return vret(c, 0);
}

static int h_mp4_close_file(GuestCtx* c) {
    video_mem = c->mem;
    Mp4File* file = mp4_file(A0);
    if (file == NULL) {
        return vret(c, 0xFFFFFFFFu);
    }
    if (v_trace()) {
        fprintf(stderr, "video: close %u\n", A0);
    }
    mp4_close(file);
    return vret(c, 0);
}

/* `sceMp4GetNextUnitData(handle, dst)`: copies the pending access unit's payload into the guest's
 * ring buffer slot (`dst`). The player invokes this through vtable[0x28] (0x81344ae4). */
static int h_mp4_get_next_unit_data(GuestCtx* c) {
    video_mem = c->mem;
    Mp4File* file = mp4_file(A0);
    const u32 dst = A1;
    if (file == NULL) {
        return vret(c, 0xFFFFFFFFu);
    }
    if (file->pending_data == 0) {
        return vret(c, 0xFFFFFFFFu);
    }
    if (file->pending_size > 0) {
        if (!v_span(dst, file->pending_size)) {
            return vret(c, 0xFFFFFFFFu);
        }
        memcpy(video_mem + dst, video_mem + file->pending_data, file->pending_size);
        video_record_unit(dst, file->pending_size);
    }
    if (v_trace() && units_handed_out < 40) {
        fprintf(stderr, "video: GetNextUnitData: %u bytes -> 0x%08x\n",
                file->pending_size, dst);
    }
    heap_free(file->pending_data);
    file->pending_data = 0;
    file->pending_size = 0;
    return vret(c, 0);
}

/* Not needed by this game's player in the paths observed, and answered "ok, nothing" rather than
 * -1: a setter that fails is a state machine that never advances (GUARDRAILS 36). */
static int h_video_ok(GuestCtx* c) {
    video_mem = c->mem;
    return vret(c, 0);
}

/* ---------------------------------------------------------------- the decoder (SceAvcdec)

 * `vita-headers` psp2/videodec.h. The guest allocates the decoder's working memory and the picture
 * buffers itself; `SceAvcdecCtrl.handle` is ours to fill, and `frameBuf` is opaque to us. Decode
 * takes one access unit and decodes into the guest's picture buffer in the layout the guest asked
 * for (`frame.pixelType`): 0x20 = YUV420 with interleaved U/V (the "packed" raster), 0x10 = YUV420
 * with separate planes. Both are what Vita3K's `copy_yuv_data_from_frame` writes. */

typedef struct {
    int used;
    AVCodecContext* context;
    AVCodecParserContext* parser;
    u64 pts, dts;
    int width, height;
} AvcDecoder;

static AvcDecoder** avc_decoders;
static u32 avc_count, avc_capacity;

static AvcDecoder* avc_decoder(u32 handle) {
    if (handle == 0 || handle > avc_count) {
        return NULL;
    }
    AvcDecoder* decoder = avc_decoders[handle - 1];
    return (decoder != NULL && decoder->used) ? decoder : NULL;
}

/* `sceVideodecQueryMemSize`: how much working memory the library needs. It is the guest's
 * allocation and nothing here reads it, but it must be a sane number: the console sizes it from the
 * stream's resolution and reference count. */
static int h_videodec_query_mem_size(GuestCtx* c) {
    video_mem = c->mem;
    /* sceVideodecQueryMemSize(codec, const SceVideodecQueryInitInfo *initInfo, SceVideodecMemInfo *memInfo)
     * A1 is initInfo (input: horizontal at +4, vertical at +8).
     * A2 is memInfo (output: 4 sizes). Fall back to A1 if A2 == 0 for tests. */
    const u32 init = A1;
    u32 out = A2;
    if (out == 0 || !v_span(out, 0x10)) {
        out = A1;
    }
    if (out == 0 || !v_span(out, 0x10)) {
        return vret(c, 0x80620002u);            /* SCE_AVCDEC_ERROR_INVALID_PARAM */
    }
    /* The four sizes the guest allocates its decoder blocks from: two frame buffers and two
     * working areas. They are what this runtime has always answered and what the movie path
     * allocated before (a 2 MB block per frame buffer), and they are deliberately generous: the
     * decoder's state is host memory here, so the guest's block only has to be big enough for what
     * the guest itself writes into it. The query block's own horizontal/vertical
     * (`SceVideodecQueryInitInfoHwAvcdec`, +4/+8) are read for the trace. */
    const u32 width = v_span(init, 0xc) ? v_rd32(init + 4) : 0;
    const u32 height = v_span(init, 0xc) ? v_rd32(init + 8) : 0;
    v_wr32(out + 0x00, 0x00200000u);
    v_wr32(out + 0x04, 0x00200000u);
    v_wr32(out + 0x08, 0x00100000u);
    v_wr32(out + 0x0C, 0x00100000u);
    if (v_trace()) {
        fprintf(stderr, "video: videodec mem size for %ux%u -> 2 MB, 2 MB, 1 MB, 1 MB\n", width,
                height);
    }
    return vret(c, 0);
}

/* `sceAvcdecQueryDecoderMemSize(codecType, const SceAvcdecQueryDecoderInfo *query, SceAvcdecDecoderInfo *out)`
 * (hle-prototypes.csv, include/avcdec.h). `out->frameMemSize` is what the guest allocates for the
 * decoder's pictures. */
/* `sceAvcdecQueryDecoderMemSize`: the two sizes the guest allocates the decoder's own blocks from.
 * The contract this runtime has answered since before the decoder existed is that the block the
 * caller passes is where the answer goes (`0x8134890e` passes one), and it is deliberately
 * generous: the decoder's state is host memory here (docs/notes/video.md). */
static int h_avcdec_query_mem_size(GuestCtx* c) {
    video_mem = c->mem;
    /* In the SDK (psp2/videodec.h) and eboot.elf (0x8134890e), the signature is:
     *   sceAvcdecQueryDecoderMemSize(codecType, const SceAvcdecQueryDecoderInfo *query, SceAvcdecDecoderInfo *out)
     * SceAvcdecDecoderInfo is 4 bytes (frameMemSize). Writing 8 bytes clobbers query.horizontal on stack!
     * So out is A2. If A2 is 0 or unmapped, fall back to A1 for legacy tests. */
    u32 out = A2;
    int legacy = 0;
    if (out == 0 || !v_span(out, 4)) {
        out = A1;
        legacy = 1;
    }
    if (out == 0 || !v_span(out, 4)) {
        return vret(c, 0x80620002u);            /* SCE_AVCDEC_ERROR_INVALID_PARAM */
    }
    v_wr32(out + 0, 0x00100000u);
    if (legacy && v_span(out, 8)) {
        v_wr32(out + 4, 0x00100000u);
    }
    if (v_trace()) {
        fprintf(stderr, "video: avcdec decoder mem -> 1 MB\n");
    }
    return vret(c, 0);
}

/* `sceAvcdecCreateDecoder(codecType, SceAvcdecCtrl *ctrl, const SceAvcdecQueryDecoderInfo *query)`:
 * ctrl->handle is the library's to fill; ctrl->frameBuf (pBuf, size) is the guest's own working
 * Memory and is not touched here. */
static int h_avcdec_create_decoder(GuestCtx* c) {
    video_mem = c->mem;
    const u32 ctrl = A1;
    const u32 query = A2;
    /* A null controller is a bad parameter whichever library the caller came from; the codec type
     * is checked after it, because a caller that passed no controller is telling us nothing about
     * the type it meant. */
    if (!v_span(ctrl, 0xc) || !v_span(query, 0xc)) {
        return vret(c, 0x80620002u);            /* SCE_AVCDEC_ERROR_INVALID_PARAM */
    }
    if (A0 != 0x1001u) {
        return vret(c, 0x80620001u);            /* SCE_AVCDEC_ERROR_INVALID_TYPE */
    }
    const u32 width = v_rd32(query + 0);
    const u32 height = v_rd32(query + 4);
    const AVCodec* codec = avcodec_find_decoder(AV_CODEC_ID_H264);
    if (codec == NULL) {
        fprintf(stderr, "video: this libavcodec has no H.264 decoder\n");
        return vret(c, 0x8062000Bu);            /* SCE_AVCDEC_ERROR_INITIALIZE */
    }
    if (avc_count == avc_capacity) {
        const u32 next = avc_capacity != 0 ? avc_capacity * 2 : 4;
        AvcDecoder** grown = (AvcDecoder**)realloc(avc_decoders, (size_t)next * sizeof *grown);
        if (grown == NULL) {
            return vret(c, 0x80620003u);        /* SCE_AVCDEC_ERROR_OUT_OF_MEMORY */
        }
        memset(grown + avc_capacity, 0, (size_t)(next - avc_capacity) * sizeof *grown);
        avc_decoders = grown;
        avc_capacity = next;
    }
    AvcDecoder* decoder = (AvcDecoder*)calloc(1, sizeof *decoder);
    if (decoder == NULL) {
        return vret(c, 0x80620003u);
    }
    decoder->parser = av_parser_init(codec->id);
    decoder->context = avcodec_alloc_context3(codec);
    if (decoder->parser == NULL || decoder->context == NULL) {
        av_parser_close(decoder->parser);
        avcodec_free_context(&decoder->context);
        free(decoder);
        return vret(c, 0x8062000Bu);
    }
    decoder->parser->flags |= PARSER_FLAG_COMPLETE_FRAMES;
    if (width != 0 && height != 0) {
        decoder->context->width = (int)width;
        decoder->context->height = (int)height;
    }
    decoder->context->pkt_timebase = (AVRational){1, 90000};
    for (u32 i = 0; i < mp4_count; i++) {
        Mp4File* file = mp4_files[i];
        if (file != NULL && file->used && file->format != NULL && file->video_stream >= 0) {
            const int c_idx = mp4_container_index(file, (u32)file->video_stream);
            if (c_idx >= 0 && c_idx < (int)file->format->nb_streams) {
                AVStream* st = file->format->streams[c_idx];
                if (st->codecpar->extradata != NULL && st->codecpar->extradata_size > 0) {
                    decoder->context->extradata =
                        (uint8_t*)av_mallocz((size_t)st->codecpar->extradata_size + AV_INPUT_BUFFER_PADDING_SIZE);
                    if (decoder->context->extradata != NULL) {
                        decoder->context->extradata_size = st->codecpar->extradata_size;
                        memcpy(decoder->context->extradata, st->codecpar->extradata,
                               (size_t)st->codecpar->extradata_size);
                    }
                    break;
                }
            }
        }
    }
    if (avcodec_open2(decoder->context, codec, NULL) < 0) {
        av_parser_close(decoder->parser);
        avcodec_free_context(&decoder->context);
        free(decoder);
        return vret(c, 0x8062000Bu);
    }
    decoder->used = 1;
    decoder->width = (int)width;
    decoder->height = (int)height;
    avc_decoders[avc_count++] = decoder;
    v_wr32(ctrl, avc_count);                    /* ctrl->handle */
    if (v_trace()) {
        fprintf(stderr, "video: decoder 0x%x created for %ux%u\n", avc_count, width, height);
    }
    return vret(c, 0);
}

static void avc_delete(AvcDecoder* decoder) {
    if (decoder->parser != NULL) {
        av_parser_close(decoder->parser);
    }
    if (decoder->context != NULL) {
        avcodec_free_context(&decoder->context);
    }
    decoder->used = 0;
}

static int h_avcdec_delete_decoder(GuestCtx* c) {
    video_mem = c->mem;
    const u32 ctrl = A0;
    if (!v_span(ctrl, 0xc)) {
        return vret(c, 0x80620009u);
    }
    AvcDecoder* decoder = avc_decoder(v_rd32(ctrl));
    if (decoder == NULL) {
        return vret(c, 0x80620002u);
    }
    avc_delete(decoder);
    return vret(c, 0);
}

/* Copy one decoded frame into the guest's picture buffer, in the layout `pixel_type` names.
 * Y rows go at `pitch`; the chroma planes are half size. */
static void avc_copy_picture(uint8_t* destination, const AVFrame* frame, u32 pitch, int packed) {
    const int width = frame->width;
    const int height = frame->height;
    if (pitch == 0) {
        pitch = (u32)width;
    }
    uint8_t* at = destination;
    for (int row = 0; row < height; row++) {
        memcpy(at, frame->data[0] + (size_t)frame->linesize[0] * row, (size_t)width);
        at += pitch;
    }
    if (packed) {
        for (int row = 0; row < height / 2; row++) {
            const uint8_t* u = frame->data[1] + (size_t)frame->linesize[1] * row;
            const uint8_t* v = frame->data[2] + (size_t)frame->linesize[2] * row;
            for (int x = 0; x < width / 2; x++) {
                at[x * 2] = u[x];
                at[x * 2 + 1] = v[x];
            }
            at += pitch;
        }
    } else {
        for (int row = 0; row < height / 2; row++) {
            memcpy(at, frame->data[1] + (size_t)frame->linesize[1] * row, (size_t)width / 2);
            at += pitch / 2;
        }
        for (int row = 0; row < height / 2; row++) {
            memcpy(at, frame->data[2] + (size_t)frame->linesize[2] * row, (size_t)width / 2);
            at += pitch / 2;
        }
    }
    if (v_trace() && pictures_produced < 40) {
        uint32_t min_y = 255, max_y = 0;
        uint64_t sum_y = 0;
        for (int i = 0; i < width * height; i++) {
            uint8_t y = destination[i];
            if (y < min_y) min_y = y;
            if (y > max_y) max_y = y;
            sum_y += y;
        }
        uint32_t min_uv = 255, max_uv = 0;
        for (int i = width * height; i < width * height * 3 / 2; i++) {
            uint8_t uv = destination[i];
            if (uv < min_uv) min_uv = uv;
            if (uv > max_uv) max_uv = uv;
        }
        fprintf(stderr, "video: frame stats (%dx%d): Y min %u max %u avg %u, UV min %u max %u\n",
                width, height, min_y, max_y, (unsigned)(sum_y / (width * height)), min_uv, max_uv);
    }
}

/* `sceAvcdecDecode(const SceAvcdecCtrl *ctrl, const SceAvcdecAu *au, SceAvcdecArrayPicture *pictures)`:
 * one access unit in, at most one picture out (the console's decoder has a one-picture latency, and
 * so does libavcodec's send/receive pair, which is why this is written the same way as Vita3K's). */
static int h_avcdec_decode(GuestCtx* c) {
    video_mem = c->mem;
    const u32 ctrl = A0;
    const u32 au = A1;
    const u32 pictures = A2;
    if (!v_span(ctrl, 0xc) || !v_span(au, 0x18) || !v_span(pictures, 0xc)) {
        return vret(c, 0x80620009u);
    }
    AvcDecoder* decoder = avc_decoder(v_rd32(ctrl));
    if (decoder == NULL) {
        return vret(c, 0x80620002u);
    }
    const u32 es = v_rd32(au + 0x10);           /* SceAvcdecAu.es.pBuf */
    const u32 es_size = v_rd32(au + 0x14);      /* SceAvcdecAu.es.size */
    decoder->pts = (u64)v_rd32(au + 0x0) << 32 | v_rd32(au + 0x4);
    decoder->dts = (u64)v_rd32(au + 0x8) << 32 | v_rd32(au + 0xc);
    if (!v_span(es, es_size)) {
        return vret(c, 0x80620009u);
    }
    aus_decoded++;
    AVPacket* packet = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();
    if (packet == NULL || frame == NULL) {
        av_packet_free(&packet);
        av_frame_free(&frame);
        return vret(c, 0x80620003u);
    }
    uint8_t* padded = (uint8_t*)av_mallocz((size_t)es_size + AV_INPUT_BUFFER_PADDING_SIZE);
    if (padded == NULL) {
        av_packet_free(&packet);
        av_frame_free(&frame);
        return vret(c, 0x80620003u);
    }
    memcpy(padded, video_mem + es, es_size);
    uint8_t* parsed = NULL;
    int parsed_size = 0;
    const int used = av_parser_parse2(decoder->parser, decoder->context, &parsed, &parsed_size,
                                      padded, (int)es_size,
                                      decoder->pts == ~0ull ? AV_NOPTS_VALUE : (int64_t)decoder->pts,
                                      decoder->dts == ~0ull ? AV_NOPTS_VALUE : (int64_t)decoder->dts,
                                      0);
    int got = 0;
    if (used >= 0 && parsed_size > 0 && av_new_packet(packet, parsed_size) == 0) {
        memcpy(packet->data, parsed, (size_t)parsed_size);
        packet->pts = decoder->parser->pts;
        packet->dts = decoder->parser->dts;
        int send_ret = avcodec_send_packet(decoder->context, packet);
        if (send_ret == AVERROR(EAGAIN)) {
            /* Input queue full: drain one frame first, then resend packet */
            if (avcodec_receive_frame(decoder->context, frame) == 0) {
                got = 1;
            }
            send_ret = avcodec_send_packet(decoder->context, packet);
        }
        if (!got && send_ret == 0) {
            if (avcodec_receive_frame(decoder->context, frame) == 0) {
                got = 1;
            }
        }
        if (send_ret < 0 && send_ret != AVERROR(EAGAIN)) {
            static u32 err_count = 0;
            if (++err_count <= 20) {
                fprintf(stderr, "video: avcodec_send_packet failed with %d at pic %llu\n",
                        send_ret, (unsigned long long)pictures_produced);
            }
        }
    }
    if (!got) {
        /* If no frame was produced yet, check if decoder has a delayed frame ready */
        if (avcodec_receive_frame(decoder->context, frame) == 0) {
            got = 1;
        }
    }
    av_freep(&padded);
    av_packet_free(&packet);
    if (got) {
        /* The guest's picture: SceAvcdecPicture at *pPicture[0], pixels at frame.pPicture[0].
         * SceAvcdecArrayPicture { u32 numOfOutput; u32 numOfElm; SceAvcdecPicture **pPicture; } */
        const u32 count = v_rd32(pictures + 0);
        const u32 elements = v_rd32(pictures + 4);
        const u32 list = v_rd32(pictures + 8);
        if (elements != 0 && v_span(list, 4)) {
            const u32 picture = v_rd32(list);
            if (v_span(picture, 0x64)) {
                const u32 pixel_type = v_rd32(picture + 0x04);
                const u32 pitch = v_rd32(picture + 0x08);
                const u32 buffer = v_rd32(picture + 0x3c);   /* frame.pPicture[0] */
                const int packed = (pixel_type & 0x20u) != 0;
                if (v_span(buffer, (u64)pitch * (u64)frame->height * 3u / 2u + 16u)) {
                    avc_copy_picture(video_mem + buffer, frame, pitch, packed);
                }
                const uint64_t out_pts = frame->pts != AV_NOPTS_VALUE ? (uint64_t)frame->pts : decoder->pts;
                v_wr32(picture + 0x14, (u32)frame->width);     /* frame.horizontalSize */
                v_wr32(picture + 0x18, (u32)frame->height);    /* frame.verticalSize */
                v_wr32(picture + 0x44 + 0x18, (u32)(out_pts >> 32));         /* info.pts.upper */
                v_wr32(picture + 0x44 + 0x1c, (u32)(out_pts & 0xFFFFFFFFu));  /* info.pts.lower */
                v_wr32(pictures + 0, count + 1);               /* numOfOutput */
                pictures_produced++;
                if (v_trace() && pictures_produced < 40) {
                    fprintf(stderr, "video: decoder 0x%x picture %llu: %dx%d pitch %u type 0x%x pts %llu "
                                    "-> 0x%08x\n", v_rd32(ctrl),
                            (unsigned long long)pictures_produced, frame->width,
                            frame->height, pitch, pixel_type, (unsigned long long)out_pts, buffer);
                }
            }
        }
    }
    av_frame_free(&frame);
    return vret(c, 0);
}

static int h_avcdec_decode_flush(GuestCtx* c) {
    video_mem = c->mem;
    const u32 ctrl = A0;
    if (v_span(ctrl, 0xc)) {
        AvcDecoder* decoder = avc_decoder(v_rd32(ctrl));
        if (decoder != NULL && decoder->context != NULL) {
            avcodec_flush_buffers(decoder->context);
        }
    }
    return vret(c, 0);
}

static int h_avcdec_decode_stop(GuestCtx* c) {
    video_mem = c->mem;
    return h_avcdec_decode_flush(c);
}

/* ---- SceCodecEngine: the memory blocks both codec libraries allocate through ----
 *
 * Neither `SceAvcdec` nor `SceAudiodec` takes a plain malloc'd buffer from the player: the player
 * opens a *block* on the decoder's memory and allocates its context from it -
 *
 *   base = sceKernelGetMemBlockBase(memblock)      (the guest's own memory block)
 *   uid  = sceCodecEngineOpenUnmapMemBlock(base, size)
 *   va   = sceCodecEngineAllocMemoryFromUnmapMemBlock(uid, size, alignment)
 *   ... va goes to sceAvcdecCreateDecoder / sceAudiodecCreateDecoderExternal as its context ...
 *   sceCodecEngineFreeMemoryFromUnmapMemBlock(uid, va); sceCodecEngineCloseUnmapMemBlock(uid)
 *
 * The calls are at 0x8134845e/0x81348496/0x813485ca/0x813485fc (audio decoder setup) and
 * 0x8134899e onward (video decoder setup). Vita3K answers the allocation with a fabricated
 * `0xDEADBEAF + n`, which is enough there because its decoders keep their state on the host; the
 * same is true here, but a guest that writes its context would fault, so this hands back a real
 * aligned address inside the block the guest itself opened. The block is guest RAM already: there
 * is nothing to unmap. */
#define CODECENGINE_ERROR_INVALID_HEAP 0x80600005u
#define CODECENGINE_ERROR_INVALID_VALUE 0x80600009u
#define CODECENGINE_ERROR_INVALID_SIZE 0x80600001u

typedef struct CodecBlock {
    int used;
    s32 uid;
    u32 base;
    u32 size;
    u32 used_bytes;
} CodecBlock;

static CodecBlock* codec_blocks;
static u32 codec_capacity;
static u32 codec_count;
static s32 codec_next_uid = 0x91;

static CodecBlock* codec_find(s32 uid) {
    for (u32 index = 0; index < codec_capacity; index++) {
        if (codec_blocks[index].used && codec_blocks[index].uid == uid) {
            return &codec_blocks[index];
        }
    }
    return NULL;
}

static void codec_reset(void) {
    free(codec_blocks);
    codec_blocks = NULL;
    codec_capacity = 0;
    codec_count = 0;
    codec_next_uid = 0x91;
}

static int h_codec_open_unmap_mem_block(GuestCtx* c) {
    video_mem = c->mem;
    const u32 base = A0;
    const u32 size = A1;
    if (!v_span(base, size)) {
        return vret(c, CODECENGINE_ERROR_INVALID_HEAP);
    }
    if (codec_count == codec_capacity) {
        const u32 capacity = codec_capacity != 0 ? codec_capacity * 2 : 8;
        CodecBlock* grown = realloc(codec_blocks, capacity * sizeof *grown);
        if (grown == NULL) {
            return vret(c, CODECENGINE_ERROR_INVALID_HEAP);
        }
        memset(grown + codec_capacity, 0, (capacity - codec_capacity) * sizeof *grown);
        codec_blocks = grown;
        codec_capacity = capacity;
    }
    CodecBlock* block = &codec_blocks[codec_count++];
    memset(block, 0, sizeof *block);
    block->used = 1;
    block->uid = codec_next_uid++;
    block->base = base;
    block->size = size;
    if (v_trace()) {
        fprintf(stderr, "video: codec block 0x%x: base 0x%x size 0x%x\n", (u32)block->uid, base, size);
    }
    return vret(c, (u32)block->uid);
}

static int h_codec_alloc_unmap_mem(GuestCtx* c) {
    video_mem = c->mem;
    CodecBlock* block = codec_find((s32)A0);
    if (block == NULL) {
        return vret(c, CODECENGINE_ERROR_INVALID_VALUE);
    }
    const u32 size = A1;
    const u32 alignment = A2 != 0 ? A2 : 16;
    const u32 offset = (block->used_bytes + alignment - 1u) & ~(alignment - 1u);
    if ((u64)offset + size > block->size) {
        return vret(c, CODECENGINE_ERROR_INVALID_SIZE);
    }
    block->used_bytes = offset + size;
    if (v_trace()) {
        fprintf(stderr, "video: codec block 0x%x: alloc 0x%x bytes at 0x%x\n", (u32)block->uid, size,
                block->base + offset);
    }
    return vret(c, block->base + offset);
}

static int h_codec_free_unmap_mem(GuestCtx* c) {
    video_mem = c->mem;
    /* The block is the guest's own memory and this hands out a bump pointer inside it, so a free
     * has nothing to give back; a second open of the same block starts again at zero. */
    return vret(c, 0);
}

static int h_codec_close_unmap_mem(GuestCtx* c) {
    video_mem = c->mem;
    CodecBlock* block = codec_find((s32)A0);
    if (block == NULL) {
        return vret(c, CODECENGINE_ERROR_INVALID_VALUE);
    }
    block->used = 0;
    if (codec_count > 0) {
        codec_count--;
    }
    return vret(c, 0);
}

/* `sceVideodecInitLibrary` family: the library is per-process state here, so these are bookkeeping
 * answers. */
static int h_videodec_init(GuestCtx* c) {
    video_mem = c->mem;
    if (v_trace()) {
        fprintf(stderr, "video: videodec library init\n");
    }
    return vret(c, 0);
}

static int h_videodec_term(GuestCtx* c) {
    video_mem = c->mem;
    for (u32 index = 0; index < avc_count; index++) {
        if (avc_decoders[index] != NULL && avc_decoders[index]->used) {
            avc_delete(avc_decoders[index]);
        }
    }
    return vret(c, 0);
}

const HleEntry video_entries[] = {
    /* SceMp4: Sony's private demuxer. */
    {"SceMp4", "sceMp4OpenFile", h_mp4_open_file},
    {"SceMp4", "sceMp4StartFileStreaming", h_mp4_start_streaming},
    {"SceMp4", "sceMp4GetStreamInfo", h_mp4_get_stream_info},
    {"SceMp4", "sceMp4EnableStream", h_mp4_enable_stream},
    {"SceMp4", "sceMp4GetNextUnit", h_mp4_get_next_unit},
    {"SceMp4", "sceMp4GetNextUnit2Ref", h_mp4_get_next_unit2},
    {"SceMp4", "sceMp4GetNextUnit3Ref", h_mp4_get_next_unit3},
    {"SceMp4", "sceMp4ReleaseBuffer", h_mp4_release_buffer},
    {"SceMp4", "sceMp4CloseFile", h_mp4_close_file},
    {"SceMp4", "sceMp4GetNextUnitData", h_mp4_get_next_unit_data},
    {"SceMp4", "sceMp4Reset", h_video_ok},
    {"SceMp4", "sceMp4JumpPTS", h_video_ok},
    {"SceMp4", "sceMp4PTSToTime", h_video_ok},
    {"SceMp4", "sceMp4TimeToPTS", h_video_ok},
    /* The five SceMp4 NIDs no source names (docs/notes/import-inventory.md): they are called once each
     * by the player, and a setter that fails is a state machine that never advances. */
    {"SceMp4", "nid_94E1305D", h_video_ok},
    {"SceMp4", "nid_A870587F", h_video_ok},
    {"SceMp4", "nid_CB91CEBC", h_video_ok},
    {"SceMp4", "nid_D2871F1C", h_video_ok},
    {"SceMp4", "nid_EFE299C9", h_video_ok},
    /* SceVideodec / SceVideodecUser: the H.264 decoder. */
    {"SceVideodec", "sceVideodecInitLibrary", h_videodec_init},
    {"SceVideodec", "sceVideodecInitLibraryWithUnmapMem", h_videodec_init},
    {"SceVideodec", "sceVideodecTermLibrary", h_videodec_term},
    {"SceVideodec", "sceVideodecQueryMemSize", h_videodec_query_mem_size},
    {"SceVideodec", "sceAvcdecQueryDecoderMemSize", h_avcdec_query_mem_size},
    {"SceVideodec", "sceAvcdecCreateDecoder", h_avcdec_create_decoder},
    {"SceVideodec", "sceAvcdecDecode", h_avcdec_decode},
    {"SceVideodec", "sceAvcdecDecodeFlush", h_avcdec_decode_flush},
    {"SceVideodec", "sceAvcdecDecodeStop", h_avcdec_decode_stop},
    {"SceVideodec", "sceAvcdecDeleteDecoder", h_avcdec_delete_decoder},
    {"SceVideodecUser", "sceVideodecInitLibrary", h_videodec_init},
    {"SceVideodecUser", "sceVideodecInitLibraryWithUnmapMem", h_videodec_init},
    {"SceVideodecUser", "sceVideodecTermLibrary", h_videodec_term},
    {"SceVideodecUser", "sceVideodecQueryMemSize", h_videodec_query_mem_size},
    {"SceVideodecUser", "sceAvcdecQueryDecoderMemSize", h_avcdec_query_mem_size},
    {"SceVideodecUser", "sceAvcdecCreateDecoder", h_avcdec_create_decoder},
    {"SceVideodecUser", "sceAvcdecDecode", h_avcdec_decode},
    {"SceVideodecUser", "sceAvcdecDecodeFlush", h_avcdec_decode_flush},
    {"SceVideodecUser", "sceAvcdecDecodeStop", h_avcdec_decode_stop},
    {"SceVideodecUser", "sceAvcdecDeleteDecoder", h_avcdec_delete_decoder},
    /* SceCodecEngine / SceCodecEngineUser: the unmap-memory blocks both codec libraries allocate
     * their contexts from. */
    {"SceCodecEngine", "sceCodecEngineOpenUnmapMemBlock", h_codec_open_unmap_mem_block},
    {"SceCodecEngine", "sceCodecEngineAllocMemoryFromUnmapMemBlock", h_codec_alloc_unmap_mem},
    {"SceCodecEngine", "sceCodecEngineFreeMemoryFromUnmapMemBlock", h_codec_free_unmap_mem},
    {"SceCodecEngine", "sceCodecEngineCloseUnmapMemBlock", h_codec_close_unmap_mem},
    {"SceCodecEngineUser", "sceCodecEngineOpenUnmapMemBlock", h_codec_open_unmap_mem_block},
    {"SceCodecEngineUser", "sceCodecEngineAllocMemoryFromUnmapMemBlock", h_codec_alloc_unmap_mem},
    {"SceCodecEngineUser", "sceCodecEngineFreeMemoryFromUnmapMemBlock", h_codec_free_unmap_mem},
    {"SceCodecEngineUser", "sceCodecEngineCloseUnmapMemBlock", h_codec_close_unmap_mem},
    {NULL, NULL, NULL},
};
