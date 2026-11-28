// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

/* SceNgs: the Vita's audio voice engine, implemented on the host.
 *
 * The game's sound system is NGS - a system, racks of voices, patches between them, per-module
 * parameter blocks - and its audio thread reads the mixed result out of the master buss with
 * `sceNgsVoiceGetStateData`. The console's engine runs on the audio DSP, which cannot be
 * recompiled, so this is a host implementation of what the DSP does for the voices this game uses
 * (see docs/notes/audio.md). It is the only way the guest's `sceAudioOutOutput` buffers ever carry
 * anything but silence.
 */
#ifndef NGS_H
#define NGS_H

#include <stdio.h>

#include "guest.h"
#include "hle.h"

/* The imports this engine answers. `hle_lookup` searches this table after its own, so the NGS
 * entries live with the implementation instead of in the runtime's big table. NULL-terminated. */
extern const HleEntry ngs_entries[];

/* 1 once the game has built an NGS system (a rack, and so at least one voice): the guest's own
 * mixer then advances its DMA counter itself, and the runtime must stop poking it. */
int ngs_active(void);
uint64_t ngs_update_count(void);
uint64_t ngs_update_inflight_us(void);
void ngs_update_stats(uint64_t* last_us, uint64_t* max_take_us, uint64_t* max_all_us, uint64_t* active, uint64_t* guards);

/* The run's tally: voices, patches, granules rendered, granules with sound and the loudest
 * sample. Printed by the run's report only when the game built an NGS system. */
void ngs_report(FILE* out);

/* Drops every system, rack, voice, patch and decoder this engine holds. The host tests use it
 * between cases; a run does not (the guest never asks for a teardown that matters). */
void ngs_reset(void);

#endif
