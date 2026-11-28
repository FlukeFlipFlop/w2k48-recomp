// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

/* The live renderer's C API (PLAN §8 (b2.0)).
 *
 * The runtime is plain C and the renderer is C++, so this is the seam: a session (guest region +
 * Vulkan renderer + frame host), the region it owns, and one function per step of the command path.
 * Records are described exactly as the capture format describes them (opcode/flags/kind/data/aux), so
 * the runtime's producer does not know or care which consumer it is feeding.
 *
 * The build is opt-in: `make LIVE=1`. Without it the runtime's own `gxm_live.c` compiles to no-ops and
 * no Vulkan is linked at all.
 */
#ifndef PORT_LIVE_H
#define PORT_LIVE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Creates the session. `assets_dir` must hold `shaders-builtin/` (Vita3K's bin/Release); a null or
 * empty string fails. Returns 1 on success. */
int w2048_live_start(const char *assets_dir);

/* The base of the guest region the session owns, or null. The runtime loads its image here: the
 * renderer reads guest memory through its own mapping, so there is exactly one region. */
unsigned char *w2048_live_region(void);


/* One record, in the capture format's terms. Returns 1 when it ran. */
int w2048_live_submit(unsigned opcode, unsigned flags, unsigned kind, const unsigned char *data,
                      const unsigned char *aux, unsigned aux_size);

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

/* A frame boundary: flush the scene and present, as the emulator's render thread does. */
void w2048_live_frame(void);
void w2048_live_frame_telem(const W2048LiveFrameTelemetry *telem);

/* The tally a run reports at shutdown (records, silent, failed, not bound, frames, presented). */
void w2048_live_report(void);

/* Target frame rate control: 30, 60, or 120 (default: 60). */
void w2048_live_set_target_fps(uint32_t fps);
uint32_t w2048_live_get_target_fps(void);

/* Current frame number (tally.frames). */
unsigned w2048_live_get_frame(void);

/* Tears everything down. */
void w2048_live_stop(void);

/* Declares a guest range as allocated in the port's own allocator without touching its bytes. The
 * live run allocates guest memory in the runtime, and the renderer's access-violation handler only
 * unprotects pages its allocator knows about, so every range the runtime hands out has to be
 * declared here or a protected access to it is fatal. A no-op outside a session. */
void w2048_live_reserve(unsigned address, unsigned size);

/* Input state from the live session. Buttons are Vita button bits; sticks are 0..255 with 128 centre. */
void w2048_live_read_pad(unsigned *buttons, unsigned char *lx, unsigned char *ly, unsigned char *rx, unsigned char *ry);

/* 1 when window close or SDL_EVENT_QUIT was requested; 0 otherwise. Polls the window, so a click on
 * the close button is seen even when the guest runs a long stretch without a frame boundary. */
int w2048_live_should_quit(void);

/* Front touch panel state, mapped from the left mouse button: `active` 1 while it is held, with the
 * pointer scaled onto the panel's own coordinate space (0..1919 by 0..1087) and a force of 128.
 * `port` is SceTouch's port number; the back panel (1) is never touched. A no-session call answers
 * "not touched". */
void w2048_live_read_touch(unsigned port, int *active, int *x, int *y, int *force);

/* The SDL3 audio backend (src/runtime/audio_backend_sdl.c is the other side). `open` returns 1
 * when a device is playing that format, 0 when there is none - the guest is never told either way.
 * `write` hands over one buffer of interleaved s16 and blocks while SDL's stream is more than a
 * quarter second ahead, so the runtime's pump thread is paced by the device: the queue, its latency
 * budget and the drop counter live in src/runtime/audio_device.c (docs/notes/audio.md). */
int w2048_live_audio_open(unsigned frequency, unsigned channels, unsigned frames);
int w2048_live_audio_write(const short *samples, unsigned frames);
void w2048_live_audio_close(void);
void w2048_live_audio_report(void);

/* Precompilation and patcher hooks */
void w2048_live_notify_vertex_program_created(uint32_t guest_vp_addr, uint32_t guest_gxp_addr,
                                              const void *attrs, uint32_t attr_count,
                                              const void *streams, uint32_t stream_count,
                                              uint64_t key_hash);
void w2048_live_notify_fragment_program_created(uint32_t guest_fp_addr, uint32_t guest_gxp_addr,
                                                const void *blend_state, uint32_t vertex_program);
void w2048_live_notify_precomputed_fragment_textures(uint32_t guest_fragment_program,
                                                     const uint32_t *texture_formats,
                                                     uint32_t texture_count);
void w2048_live_note_race_start(void);

/* Async submit thread (W2048_LIVE_ASYNC=1, docs/notes/renderer-port.md). All of these are no-ops when it is off. */
int w2048_live_async_on(void);
void w2048_live_async_barrier(void);
uint64_t w2048_live_async_seq(void);
uint64_t w2048_live_async_newframe_seq(void);
void w2048_live_async_wait(uint64_t seq, int kind);
void w2048_live_async_note_notification(uint32_t addr, uint32_t value);
void w2048_live_async_notification_wait(uint32_t addr, uint32_t value);
uint64_t w2048_live_async_barrier_count(void);
int w2048_live_verify_on(void);
void w2048_live_trap_region(uint32_t address, uint32_t size, const char *label);
void w2048_live_trap_writes(uint32_t address, uint32_t size, const char *label);
void w2048_live_verify_note(int cls, uint32_t addr, uint32_t len);

#ifdef __cplusplus
}
#endif

#endif
