// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

/* The live renderer, from the runtime's point of view (PLAN §8 (b2.0)).
 *
 * `W2048_LIVE=1` makes the run own a `port::Session`: guest region, Vulkan renderer, frame host.
 * The region has to come *from* the port (the renderer reads guest memory through its own mapping),
 * so `gxm_live_region()` is called before the runtime maps anything and its result becomes the
 * runtime's `memory`. With `W2048_LIVE` unset none of this exists and the runtime maps its own
 * region exactly as before.
 */
#ifndef GXM_LIVE_H
#define GXM_LIVE_H

#include <stdint.h>

/* 1 when the live renderer was asked for and came up; 0 otherwise. */
int gxm_live_active(void);

/* Creates the session and returns the guest region base, or NULL when live rendering is off or the
 * session could not be created. `assets_dir` has to be the Vita3K bin directory that contains
 * `shaders-builtin`; a NULL keeps the compiled-in default. */
uint8_t *gxm_live_start(const char *assets_dir);

/* Tears the session down (the renderer's own shutdown order), reporting the tally. */
void gxm_live_stop(void);

/* Declares a guest range the runtime allocated (a memory block, a heap zone) as taken in the
 * renderer's own allocator. The renderer resolves a CPU write to a page it has protected through
 * the port's access-violation handler, and that handler only unprotects pages its allocator knows
 * about - a range it has never seen is a fatal access. No-op when live rendering is off. */
void gxm_live_reserve(uint32_t address, uint32_t size);

/* 1 when a record pushed at the capture seam should also go to the live renderer. */
int gxm_live_armed(void);

/* 1 when the live renderer resolves GPU visibility queries and writes the counts into guest memory
 * itself (Vita3K's memory mapping on); 0 for the plain build, headless, capture and replay. */
int gxm_live_visibility_results(void);

/* One record, in the capture writer's own terms (opcode/flags/kind/data/aux): the live sink and the
 * capture file are two consumers of the same stream, so nothing about the payload changes. */
void gxm_live_submit(unsigned char opcode, unsigned char flags, unsigned char kind, const void *data,
                     const void *aux, unsigned aux_size);

typedef struct W2048LiveFrameTelemetry {
    uint32_t frame;
    uint32_t vblanks;
    uint64_t guest_us;
    uint32_t draws;
    int scene_3d;
    uint64_t ctrl_reads;
    uint32_t mode_id;
    char mode_name[64];
    char track_name[64];
    char race_name[64];
    char screen[64];
    int reversed;
    int race_active;
    char recent_opens[8][64];
    int recent_count;
} W2048LiveFrameTelemetry;

/* A frame boundary: flush the scene, present, which is what the emulator's render thread does. */
void gxm_live_frame(void);

/* Input state from the live session (keyboard + gamepad).
 * Fills buttons and stick axes (lx, ly, rx, ry).
 * If no live session is active, buttons are 0 and sticks are 128. */
void gxm_live_read_pad(uint32_t *buttons, uint8_t *lx, uint8_t *ly, uint8_t *rx, uint8_t *ry);

/* 1 when window close or SDL_EVENT_QUIT was requested; 0 otherwise. */
int gxm_live_should_quit(void);

/* Front touch panel state, from the live session's pointer (left mouse button held = a touch at the
 * pointer, scaled onto the panel's 0..1919 by 0..1087 space). Writes `active` 1/0, the panel
 * coordinates, and a force in 1..128. Without a live session, or for the back panel, `active` is 0
 * and the rest are zero. */
void gxm_live_read_touch(unsigned port, int *active, int *x, int *y, int *force);
/* `tests/test_gesture.c` presses the panel: the plain build has no touch device, and the gesture
 * layer samples this seam exactly where `sceTouchRead` does. Unused by a real run. */
void gxm_live_test_touch(int down, int x, int y);

/* Current live frame count (mirrors tally.frames). */
unsigned gxm_live_get_frame(void);

/* Precompilation and patcher hooks */
void gxm_live_notify_vertex_program_created(uint32_t guest_vp_addr, uint32_t guest_gxp_addr,
                                            const void *attrs, uint32_t attr_count,
                                            const void *streams, uint32_t stream_count,
                                            uint64_t key_hash);
void gxm_live_notify_fragment_program_created(uint32_t guest_fp_addr, uint32_t guest_gxp_addr,
                                              const void *blend_state, uint32_t vertex_program);
void gxm_live_notify_precomputed_fragment_textures(uint32_t guest_fragment_program,
                                                   const uint32_t *texture_formats,
                                                   uint32_t texture_count);
void gxm_live_note_race_start(void);

/* The async submit thread (W2048_LIVE_ASYNC=1, docs/notes/renderer-port.md). Every call is a no-op / 0 when
 * it is off, in a plain build, or without a live renderer. All waits are host blocks, no fiber switch. */
int gxm_live_async_on(void);
/* Drain: every record pushed so far has executed on return. Placed beside the barrier-class census
 * counters (finish, unmap, destroy, patcher release). */
void gxm_live_async_barrier(void);
/* Sequence number of the last job pushed / of the last NewFrame record. */
uint64_t gxm_live_async_seq(void);
uint64_t gxm_live_async_newframe_seq(void);
/* Block until job `seq` retired. kind 0: display-queue gate. */
void gxm_live_async_wait(uint64_t seq, int kind);
/* EndScene carried the notification (address, value); sceGxmNotificationWait(address, value) drains only
 * to the EndScene that set it. */
void gxm_live_async_note_notification(uint32_t addr, uint32_t value);
void gxm_live_async_notification_wait(uint32_t addr, uint32_t value);
uint64_t gxm_live_async_barrier_count(void);
/* Verify mode (W2048_LIVE_ASYNC_VERIFY=1): at a Draw, declare each guest range the renderer will read late.
 * cls 0 vertex stream, 1 index buffer, 2 texture data. Hashed at once; the submit thread re-hashes at execution. */
int gxm_live_verify_on(void);
/* W2048_TRACE_NOTIF_REGION: log the first guest access to a range (a one-shot page trap). */
void gxm_live_trap_region(uint32_t address, uint32_t size, const char *label);
/* W2048_TRACE_WRITE_RANGE: log each guest write fault (PC, LR, thread, frame) on a read-only-protected range. */
void gxm_live_trap_writes(uint32_t address, uint32_t size, const char *label);
void gxm_live_verify_note(int cls, uint32_t addr, uint32_t len);

/* Target frame rate control: 30, 60, or 120 (default: 60). */
void gxm_live_set_target_fps(uint32_t fps);

#endif
