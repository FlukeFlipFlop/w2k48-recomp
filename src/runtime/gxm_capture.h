// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

/* Runtime GXM capture writer for the WipEout 2048 recompilation.
 *
 * Emits version 3 captures that `build/renderer/replay` can load and execute.
 * Controlled by environment variables:
 *   W2048_CAPTURE=<path>      - path to write capture file to
 *   W2048_CAPTURE_START=<num>  - first frame to record (1-based, default 1)
 *   W2048_CAPTURE_FRAMES=<num> - number of frames to record (default 1)
 */
#ifndef GXM_CAPTURE_H
#define GXM_CAPTURE_H

#include <stdint.h>
#include <stdbool.h>

void gxm_capture_init(uint8_t *guest_memory);

/* See gxm_capture.c: "a capture is being written, or a live renderer is consuming". */
bool gxm_emit_active(void);
bool gxm_capture_is_active(void);

void gxm_capture_page(uint32_t address, int depth);
/* `W2048_CAPTURE_ON_FORMAT`: arm the capture on the first draw into a colour surface of this base
 * format. See the definition for why a frame number cannot be used for this. */
void gxm_capture_note_colour_format(uint32_t format);

/* `W2048_CAPTURE_ON_RACE`: stage one of the race trigger, called when the engine asks for a track
 * profile. The capture then starts at the first frame with `W2048_CAPTURE_MIN_DRAWS` draws. */
void gxm_capture_note_race_start(void);

void gxm_capture_range(uint32_t address, uint32_t size, int depth);

/* Capture the pixels a 16-byte `SceGxmTexture` names (`data_addr << 2`, all mips). The caller passes
 * the descriptor's own bytes, so the capture reads what the draw binds rather than an address the
 * runtime happens to hold. */
void gxm_capture_texture(const void *texture_bytes);
/* The guest range (address, bytes) a texture descriptor names; 1 when it names one. */
int gxm_texture_range(const void *texture_bytes, uint32_t *out_address, uint32_t *out_bytes);

/* Capture a `SetState(UniformBuffer)` record with the block's bytes *inside* it. A uniform block is
 * the one draw input the guest rewrites between draws and the page snapshot keeps the first version
 * of (see the comment at the definition). */
void gxm_capture_uniform_block(const void *payload, uint32_t address, uint32_t size);

void gxm_capture_push_raw(uint8_t opcode, uint8_t flags, const void *data);
void gxm_capture_push_typed(uint8_t opcode, uint8_t flags, uint8_t kind, const void *data,
                            const void *aux, uint32_t aux_size);

void gxm_capture_finish(void);

#endif
