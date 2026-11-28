// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

/* `SceAudiodec`: the audio decoders the game's own movie player drives.
 *
 * The player (approximately 0x813446c0-0x8134a322 in APP_VER 01.04; 0x81347000-0x81349200 in 01.00) decodes the movie's video with `SceVideodec` and its audio
 * with `SceAudiodec` (AAC), then hands the PCM to `SceAudioOut`. The audio side had never been
 * answered - `sceAudiodecGetContextSize` returned -1, which the player's own setup code accepts as
 * a size - so this is the last library under the movie path.
 *
 * The contract is public (`vita-headers` psp2/audiodec.h); the decoder itself is libavcodec's AAC
 * decoder, and the elementary stream the player hands over is a raw AAC access unit, so the
 * AudioSpecificConfig libavcodec needs is synthesised from the `SceAudiodecInfoAac` the player
 * filled in from the container.
 *
 * `W2048_TRACE_AUDIODEC=1` logs every call with its arguments and the sizes exchanged.
 */
#ifndef AUDIODEC_H
#define AUDIODEC_H

#include <stdio.h>

#include "guest.h"
#include "hle.h"

/* The imports this subsystem answers; `hle_lookup` searches this table after its own. NULL-ended. */
extern const HleEntry audiodec_entries[];

/* The run's tally: decoders created and deleted, access units decoded, PCM bytes produced.
 * Printed by the run's report only when a decoder was created. */
void audiodec_report(FILE* out);

/* Drops every decoder. The host tests use it between cases. */
void audiodec_reset(void);

u64 audiodec_get_units(void);
u64 audiodec_get_failures(void);

#endif
