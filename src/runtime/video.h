// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

/* The movie path: `SceMp4` (demux) and `SceVideodec`/`SceAvcdec` (H.264 decode).
 *
 * The game plays its videos with its own player - the module at approximately 0x813446c0-0x8134a322 in APP_VER 01.04 (0x81347000-0x81349200 in 01.00), which is
 * recompiled game code - and that player is written against two system libraries:
 *
 *   - `SceMp4`, Sony's private MP4 demuxer (19 imports, no public header anywhere), which the
 *     player drives as open -> stream info -> enable stream -> next unit -> release -> close;
 *   - `SceVideodec`/`SceAvcdec`, the H.264 decoder (`vita-headers`' `psp2/videodec.h`), which the
 *     player calls with one access unit at a time and a guest buffer to decode into.
 *
 * Neither was ever answered (every import returned -1), so `sceMp4OpenFile` failed and the movie
 * item took its failure branch: the boot skipped the 1 m 35 s intro. This implements both, on
 * libavformat and libavcodec (`Vita3K/external/ffmpeg`, the same build the renderer port uses).
 *
 * `W2048_SKIP_VIDEO=1` (the `--skip-video` flag is disabled, ANOM-079) makes `sceMp4OpenFile` fail;
 * the player shows a placeholder but the run still waits the movie's duration.
 *
 * `W2048_TRACE_VIDEO=1` logs every call with its arguments and the structures exchanged, which is
 * how the undocumented SceMp4 layouts below were checked against the guest's own reads.
 */
#ifndef VIDEO_H
#define VIDEO_H

#include <stdio.h>

#include "guest.h"
#include "hle.h"

/* The imports this subsystem answers; `hle_lookup` searches this table after its own. NULL-ended. */
extern const HleEntry video_entries[];

/* 1 when video playback is on (the default); 0 for `W2048_SKIP_VIDEO=1`. */
int video_enabled(void);

/* The audio parameters of the last movie opened, which is what its decoders must be opened with.
 * Returns 0 when no movie with an audio track has been opened. */
int video_audio_params(int* rate, int* channels);

/* The run's tally: files opened, units handed out, AUs decoded, frames produced, and the streams
 * the demuxer found. Printed by the run's report only when a movie was opened. */
void video_report(FILE* out);

/* Drops every open file and decoder. The host tests use it between cases. */
void video_reset(void);

/* Records a unit buffer address and size written by sceMp4GetNextUnitData. */
void video_record_unit(u32 address, u32 size);
u32 video_get_unit_size(u32 address);

u64 video_get_pictures_produced(void);
u64 video_get_units_handed_out(void);
int video_is_playing(void);
int video_is_lockstep(void); /* a movie with audio is open (the intro): the 30 fps present lock */
int video_is_eof(void);

#endif
