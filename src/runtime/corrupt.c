// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

/* The corruption detector's bookkeeping; see corrupt.h and docs/notes/renderer-port.md. */
#include "corrupt.h"
#include "paths.h"
#include "guest.h"
#include "hle.h"
#include "thread.h"
#include "memory.h"

#include <stdarg.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

unsigned memory_health(char *out, size_t size);

static const char *const class_names[CC_COUNT] = {
    "tex_format", "tex_dims", "tex_mips", "tex_data", "tex_stride",
    "draw_vstream", "draw_index", "draw_count",
    "r_pvrt", "r_unnorm", "r_notmapped", "r_unhandled", "r_invalid", "r_stale_buf", "r_buf_edge",
};
/* Classes that arm the frame dumps. The renderer's "not mapped", "Unhandled" and "invalid" lines are
 * recorded but do not dump: some are normal during start-up. */
static const unsigned char class_dumps[CC_COUNT] = {1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 1, 0};

static atomic_ullong counts[CC_COUNT];
static int enabled = -1;
static int stop_on_dump = 0;
static const char *dump_dir = NULL;   /* set in corrupt_init: <log dir>/corrupt */
static unsigned test_frame = 0;
static unsigned test_render_log_frame = 0;
static unsigned max_schedules = 3;           /* W2048_CORRUPT_SCHEDULES: dump schedules per run (one at a time) */
static atomic_uint schedules_started;

static atomic_uint armed;            /* 1 when a schedule is running */
static atomic_uint start_frame;
static atomic_uint next_index;       /* the next dump to write */
static atomic_uint finished;         /* schedule complete */
static atomic_uint stop_sent;

#define CMD_RING 256
typedef struct { uint32_t seq; uint8_t op, flags, kind, pad; uint8_t d[8]; } CmdNote;
static CmdNote cmd_ring[CMD_RING];
static uint32_t cmd_seq;

static void init_once(void) {
    if (enabled >= 0) {
        return;
    }
    const char *v = getenv("W2048_CORRUPT");
    enabled = !(v != NULL && v[0] == '0');
    v = getenv("W2048_CORRUPT_STOP");
    stop_on_dump = (v != NULL && v[0] != '\0' && v[0] != '0');
    v = getenv("W2048_CORRUPT_SCHEDULES");
    if (v != NULL && v[0] != '\0') {
        max_schedules = (unsigned)strtoul(v, NULL, 0);
    }
    dump_dir = w2048_log_path("corrupt");
    v = getenv("W2048_CORRUPT_DIR");
    if (v != NULL && v[0] != '\0') {
        dump_dir = v;
    }
#if !W2048_RELEASE
    v = getenv("W2048_TEST_CORRUPT_RENDER_LOG_AT");
    if (v != NULL && v[0] != '\0') {
        test_render_log_frame = (unsigned)strtoul(v, NULL, 0);
    }
    v = getenv("W2048_TEST_CORRUPT_AT");
    if (v != NULL && v[0] != '\0') {
        test_frame = (unsigned)strtoul(v, NULL, 0);
    }
#endif
}

int corrupt_on(void) {
    if (enabled < 0) {
        init_once();
    }
    return enabled;
}

unsigned corrupt_test_frame(void) {
    corrupt_on();
    return test_frame;
}

unsigned corrupt_test_render_log_frame(void) {
    corrupt_on();
    return test_render_log_frame;
}

const char *corrupt_dump_dir(void) {
    corrupt_on();
    return dump_dir;
}

const char *corrupt_class_name(int cls) {
    return (cls >= 0 && cls < CC_COUNT) ? class_names[cls] : "?";
}

uint64_t corrupt_class_count(int cls) {
    return (cls >= 0 && cls < CC_COUNT) ? atomic_load(&counts[cls]) : 0;
}

void corrupt_note_cmd(unsigned opcode, unsigned flags, unsigned kind, const unsigned char *data) {
    CmdNote *n = &cmd_ring[cmd_seq % CMD_RING];
    n->seq = cmd_seq++;
    n->op = (uint8_t)opcode;
    n->flags = (uint8_t)flags;
    n->kind = (uint8_t)kind;
    if (data != NULL) {
        memcpy(n->d, data, 8);
    } else {
        memset(n->d, 0, 8);
    }
}

int corrupt_hit_begin(int cls, unsigned frame) {
    (void)frame;
    if (!corrupt_on() || cls < 0 || cls >= CC_COUNT) {
        return CORRUPT_QUIET;
    }
    const unsigned long long n = atomic_fetch_add(&counts[cls], 1) + 1;
    int level = (n == 1) ? CORRUPT_FULL : ((n % 100) == 0 ? CORRUPT_ONELINE : CORRUPT_QUIET);
    /* A schedule runs one at a time; when it has finished a later hit may start another, up to
     * W2048_CORRUPT_SCHEDULES (default 3) per run, so an early odd descriptor does not spend the only dumps. */
    if (class_dumps[cls] && atomic_load(&armed) != 0 && atomic_load(&finished) != 0 &&
        atomic_load(&schedules_started) < max_schedules && atomic_load(&stop_sent) == 0) {
        atomic_store(&armed, 0);
    }
    if (class_dumps[cls] && atomic_load(&armed) == 0) {
        unsigned expect = 0;
        if (atomic_compare_exchange_strong(&armed, &expect, 1)) {
            atomic_fetch_add(&schedules_started, 1);
            atomic_store(&start_frame, frame);
            atomic_store(&next_index, 0);
            atomic_store(&finished, 0);
            /* A trigger that arms a new schedule is always written in full, so its dumps can be matched. */
            level = CORRUPT_FULL;
        }
    }
    return level;
}

static void dump_threads(FILE *out) {
    GuestThread *cur = guest_thread_current_any();  /* diagnostics may run on the renderer thread */
    const u32 count = guest_thread_count();
    for (u32 i = 0; i < count; i++) {
        const GuestThread *t = guest_thread_at(i);
        if (t == NULL || !t->used || t->state == GUEST_THREAD_DORMANT) {
            continue;
        }
        fprintf(out, "[corrupt]   thread %u \"%s\"%s state=%d pc=0x%08x lr=0x%08x hle=%s history:",
                t->id, t->name, t == cur ? " (current)" : "", (int)t->state, t->ctx.r[15], t->ctx.r[14],
                t->ctx.hle_name != NULL ? t->ctx.hle_name : "-");
        for (u32 k = 0; k < 8; k++) {
            fprintf(out, " %llx", (unsigned long long)t->history[(t->history_at + 8 - 1 - k) & 7]);
        }
        fputc('\n', out);
    }
}

void corrupt_hit_emit(int cls, int level, unsigned frame, const char *detail, const char *state) {
    if (level == CORRUPT_QUIET || cls < 0 || cls >= CC_COUNT) {
        return;
    }
    const unsigned long long n = atomic_load(&counts[cls]);
    if (level == CORRUPT_ONELINE) {
        fprintf(stderr, "[corrupt] frame %u class %s hit #%llu: %s\n", frame, class_names[cls], n,
                detail != NULL ? detail : "");
        return;
    }
    FILE *out = stderr;
    fprintf(out, "[corrupt] ==== frame %u class %s hit #%llu%s ====\n", frame, class_names[cls], n,
            class_dumps[cls] ? " (arms frame dumps)" : "");
    fprintf(out, "[corrupt]   detail: %s\n", detail != NULL ? detail : "");
    if (state != NULL && state[0] != '\0') {
        fputs(state, out);
    }
    if (cls < CC_R_PVRT) {
        GuestThread *cur = guest_thread_current_any();  /* diagnostics may run on the renderer thread */
        fprintf(out, "[corrupt]   issuer: thread %u \"%s\" caller lr 0x%08x\n", cur != NULL ? cur->id : 0,
                cur != NULL ? cur->name : "?", hle_caller_lr());
    } else {
        fprintf(out, "[corrupt]   (renderer-side hit: the issuing draw is among the draws above, "
                     "the renderer runs behind the guest by the async depth)\n");
    }
    dump_threads(out);
    /* the last submitted commands, oldest first; seq is the record count since start */
    const uint32_t end = cmd_seq;
    const uint32_t first = end > CMD_RING ? end - CMD_RING : 0;
    fprintf(out, "[corrupt]   last %u commands (seq op/flags/kind first8bytes):", end - first);
    for (uint32_t s = first; s < end; s++) {
        const CmdNote *c = &cmd_ring[s % CMD_RING];
        if (((s - first) % 8) == 0) {
            fprintf(out, "\n[corrupt]    ");
        }
        fprintf(out, " %u:%u/%x/%u:", c->seq, c->op, c->flags, c->kind);
        for (int b = 0; b < 4; b++) {
            fprintf(out, "%02x", c->d[b]);
        }
    }
    fputc('\n', out);
    char mem[400];
    const unsigned broken = memory_health(mem, sizeof mem);
    fprintf(out, "[corrupt]   heap_verify: %s\n", broken == 0 ? "ok" : "FAILED");
    if (broken != 0) {
        fprintf(out, "[corrupt]   first broken heap structure at 0x%08x\n", broken);
    }
    fprintf(out, "[corrupt]   %s\n", mem);
    fprintf(out, "[corrupt] ==== end of record ====\n");
    fflush(out);
}

void corrupt_report(FILE *out) {
    if (!corrupt_on()) {
        return;
    }
    unsigned long long total = 0;
    for (int i = 0; i < CC_COUNT; i++) {
        total += atomic_load(&counts[i]);
    }
    if (total == 0) {
        return;                  /* silent at defaults: the exit report of a healthy run is unchanged (G3 compares it) */
    }
    fprintf(out, "corrupt         : %llu hits", total);
    for (int i = 0; i < CC_COUNT; i++) {
        const unsigned long long n = atomic_load(&counts[i]);
        if (n != 0) {
            fprintf(out, ", %s=%llu", class_names[i], n);
        }
    }
    if (atomic_load(&armed)) {
        fprintf(out, " (%u dump schedule(s); the last armed at frame %u, %u of 21 written, dir %s)",
                atomic_load(&schedules_started), atomic_load(&start_frame), atomic_load(&next_index), dump_dir);
    }
    fputc('\n', out);
}

unsigned corrupt_trigger_frame(void) {
    return atomic_load(&armed) ? atomic_load(&start_frame) : 0;
}

/* Schedule: index 0 = trigger frame, 1..10 = +1..+10, 11..20 = +60..+600. */
static unsigned offset_of(unsigned index) {
    return index <= 10 ? index : (index - 10) * 60;
}

int corrupt_dump_due(unsigned frame, unsigned *index) {
    if (!atomic_load(&armed) || atomic_load(&finished)) {
        return 0;
    }
    const unsigned idx = atomic_load(&next_index);
    if (idx > 20) {
        return 0;
    }
    if (frame < atomic_load(&start_frame) + offset_of(idx)) {
        return 0;
    }
    atomic_store(&next_index, idx + 1);
    if (idx == 20) {
        atomic_store(&finished, 1);
    }
    if (index != NULL) {
        *index = idx;
    }
    return 1;
}

int corrupt_stop_due(void) {
    if (!stop_on_dump || !atomic_load(&finished)) {
        return 0;
    }
    unsigned expect = 0;
    return atomic_compare_exchange_strong(&stop_sent, &expect, 1);
}
