// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

/* The corruption detector's bookkeeping (docs/notes/renderer-port.md, "The corruption detector").
 *
 * Cheap invariant checks in the producer (gxm.c: texture descriptors and vertex/index buffers at a
 * draw) and a spdlog sink in the renderer port (the renderer's own error sites) feed `corrupt_hit_*`.
 * It is log-only: nothing here changes what the guest or the renderer does. On a trigger it writes
 * one `[corrupt]` record (first hit of a class in full, then every 100th as a one-liner), arms the
 * frame-dump schedule the presenting side polls (`corrupt_dump_due`), and with W2048_CORRUPT_STOP=1
 * asks for a clean quit once the schedule is complete. W2048_CORRUPT=0 turns it all off.
 */
#ifndef CORRUPT_H
#define CORRUPT_H

#include <stdint.h>
#include <stdio.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    CC_TEX_FORMAT,      /* bound texture: base format not a GXM format */
    CC_TEX_DIMS,        /* width/height outside 1..4096 */
    CC_TEX_MIPS,        /* mip count above the chain the size allows */
    CC_TEX_DATA,        /* data address not in guest RAM */
    CC_TEX_STRIDE,      /* linear-strided texture with a stride smaller than a row */
    CC_DRAW_VSTREAM,    /* a vertex stream the draw reads is outside mapped memory */
    CC_DRAW_INDEX,      /* index buffer outside mapped memory */
    CC_DRAW_COUNT,      /* index/instance count beyond anything the engine issues */
    CC_R_PVRT,          /* renderer: "Unhandled non-swizzled PVRT format" */
    CC_R_UNNORM,        /* renderer: "Unnormalized texture sampled" */
    CC_R_NOTMAPPED,     /* renderer: "... is not mapped" */
    CC_R_UNHANDLED,     /* renderer: any other "Unhandled" */
    CC_R_INVALID,       /* renderer: any other "invalid" */
    CC_R_STALE_BUF,     /* renderer: a clean trapped vertex/index buffer differs from the guest bytes (coherence check) */
    CC_R_BUF_EDGE,      /* renderer: the unprotected head/tail of a trapped buffer differs (by design; informational) */
    CC_COUNT
} CorruptClass;

enum { CORRUPT_QUIET = 0, CORRUPT_ONELINE = 1, CORRUPT_FULL = 2 };

int corrupt_on(void);                                   /* 0 under W2048_CORRUPT=0 */
/* Counts a hit and says how much to write. Thread-safe. */
int corrupt_hit_begin(int cls, unsigned frame);
/* Writes the record. `detail` is the class-specific line, `state` the draw state text (may be NULL). */
void corrupt_hit_emit(int cls, int level, unsigned frame, const char *detail, const char *state);
const char *corrupt_class_name(int cls);
uint64_t corrupt_class_count(int cls);
void corrupt_report(FILE *out);                         /* per-class counts at exit */

/* The last submitted commands (guest thread, once per record, before any filter). */
void corrupt_note_cmd(unsigned opcode, unsigned flags, unsigned kind, const unsigned char *data);

/* Dump schedule: the first presented frame at or after the trigger, the next 10, then one every 60
 * for 600 frames. `corrupt_dump_due` is polled once per presented frame and returns 1 when this
 * frame is one; `corrupt_stop_due` returns 1 once (W2048_CORRUPT_STOP=1) when the last is written. */
int corrupt_dump_due(unsigned frame, unsigned *index);
int corrupt_stop_due(void);
unsigned corrupt_trigger_frame(void);
const char *corrupt_dump_dir(void);                     /* W2048_CORRUPT_DIR, default "work/corrupt" */

/* Test switch (compiled out of the release profile): W2048_TEST_CORRUPT_AT=<guest frame>. */
unsigned corrupt_test_frame(void);
unsigned corrupt_test_render_log_frame(void);          /* W2048_TEST_CORRUPT_RENDER_LOG_AT, see port_live.cpp */

/* Supplied by gxm.c: the last `count` draws' state as text. */
size_t gxm_corrupt_state_text(char *buf, size_t size, unsigned count);

#ifdef __cplusplus
}
#endif

#endif
