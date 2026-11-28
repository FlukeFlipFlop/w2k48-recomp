// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

#include "gxm_live.h"
#include "paths.h"
#include <sys/stat.h>
#include <stdlib.h>
#include "memlife.h"
#include "gxm.h"
#include "thread.h"
#include "hle.h"
#include "fios.h"
#include "ngs.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* A build without the renderer (the default: `make` links no Vulkan) answers "no live renderer"
 * and costs nothing. `make LIVE=1` defines W2048_HAVE_LIVE and links live_bridge.cpp. */
#ifndef W2048_HAVE_LIVE

int gxm_live_active(void) { return 0; }
uint8_t *gxm_live_start(const char *assets_dir) { (void)assets_dir; return NULL; }
void gxm_live_reserve(uint32_t address, uint32_t size) { (void)address; (void)size; }
void gxm_live_stop(void) {}
int gxm_live_armed(void) { return 0; }
int gxm_live_visibility_results(void) { return 0; }
void gxm_live_submit(unsigned char opcode, unsigned char flags, unsigned char kind, const void *data,
                     const void *aux, unsigned aux_size) {
    (void)opcode; (void)flags; (void)kind; (void)data; (void)aux; (void)aux_size;
}
void gxm_live_frame(void) {}
void gxm_live_read_pad(uint32_t *buttons, uint8_t *lx, uint8_t *ly, uint8_t *rx, uint8_t *ry) {
    if (buttons) *buttons = 0;
    if (lx) *lx = 128;
    if (ly) *ly = 128;
    if (rx) *rx = 128;
    if (ry) *ry = 128;
}
/* The plain build has no panel to read. A test has one: `gxm_live_test_touch` sets what the reads
 * below report, so the gesture layer's tap path (which samples this seam, as `sceTouchRead` does)
 * can be checked without a window. It is a no-op seam in a real run - nothing in the runtime calls
 * it. */
static int touch_test_active;
static int touch_test_x;
static int touch_test_y;

void gxm_live_test_touch(int down, int x, int y) {
    touch_test_active = down;
    touch_test_x = x;
    touch_test_y = y;
}

void gxm_live_read_touch(unsigned port, int *active, int *x, int *y, int *force) {
    const int hit = (port == 0 && touch_test_active) ? 1 : 0;
    if (active) *active = hit;
    if (x) *x = hit ? touch_test_x : 0;
    if (y) *y = hit ? touch_test_y : 0;
    if (force) *force = hit ? 128 : 0;
}
int gxm_live_should_quit(void) { return 0; }
unsigned gxm_live_get_frame(void) { return 0; }
void gxm_live_notify_vertex_program_created(uint32_t guest_vp_addr, uint32_t guest_gxp_addr,
                                            const void *attrs, uint32_t attr_count,
                                            const void *streams, uint32_t stream_count,
                                            uint64_t key_hash) {
    (void)guest_vp_addr; (void)guest_gxp_addr; (void)attrs; (void)attr_count;
    (void)streams; (void)stream_count; (void)key_hash;
}
void gxm_live_notify_fragment_program_created(uint32_t guest_fp_addr, uint32_t guest_gxp_addr,
                                              const void *blend_state, uint32_t vertex_program) {
    (void)guest_fp_addr; (void)guest_gxp_addr; (void)blend_state; (void)vertex_program;
}
void gxm_live_notify_precomputed_fragment_textures(uint32_t guest_fragment_program,
                                                   const uint32_t *texture_formats,
                                                   uint32_t texture_count) {
    (void)guest_fragment_program; (void)texture_formats; (void)texture_count;
}
void gxm_live_note_race_start(void) {}
void gxm_live_set_target_fps(uint32_t fps) { (void)fps; }
int gxm_live_async_on(void) { return 0; }
void gxm_live_async_barrier(void) {}
uint64_t gxm_live_async_seq(void) { return 0; }
uint64_t gxm_live_async_newframe_seq(void) { return 0; }
void gxm_live_async_wait(uint64_t seq, int kind) { (void)seq; (void)kind; }
void gxm_live_async_note_notification(uint32_t addr, uint32_t value) { (void)addr; (void)value; }
void gxm_live_async_notification_wait(uint32_t addr, uint32_t value) { (void)addr; (void)value; }
uint64_t gxm_live_async_barrier_count(void) { return 0; }
int gxm_live_verify_on(void) { return 0; }
void gxm_live_trap_region(uint32_t address, uint32_t size, const char *label) { (void)address; (void)size; (void)label; }
void gxm_live_trap_writes(uint32_t address, uint32_t size, const char *label) { (void)address; (void)size; (void)label; }
void gxm_live_verify_note(int cls, uint32_t addr, uint32_t len) { (void)cls; (void)addr; (void)len; }

#else

/* The port's C API (renderer/include/port/live.h): the renderer is C++, and this is the only seam. */
extern int w2048_live_start(const char *assets_dir);
#if W2048_RELEASE
extern void w2048_live_set_release(int release);
#endif
extern unsigned char *w2048_live_region(void);
extern void w2048_live_stop(void);
extern int w2048_live_submit(unsigned opcode, unsigned flags, unsigned kind, const unsigned char *data,
                             const unsigned char *aux, unsigned aux_size);
extern void w2048_live_frame(void);
extern int w2048_live_visibility_results(void);
extern void w2048_live_frame_telem(const W2048LiveFrameTelemetry *telem);
extern void w2048_live_reserve(unsigned address, unsigned size);
extern void w2048_live_read_pad(unsigned *buttons, unsigned char *lx, unsigned char *ly, unsigned char *rx, unsigned char *ry);
extern void w2048_live_read_touch(unsigned port, int *active, int *x, int *y, int *force);
extern int w2048_live_should_quit(void);
extern unsigned w2048_live_get_frame(void);
extern void w2048_live_notify_vertex_program_created(uint32_t guest_vp_addr, uint32_t guest_gxp_addr,
                                                     const void *attrs, uint32_t attr_count,
                                                     const void *streams, uint32_t stream_count,
                                                     uint64_t key_hash);
extern void w2048_live_notify_fragment_program_created(uint32_t guest_fp_addr, uint32_t guest_gxp_addr,
                                                       const void *blend_state, uint32_t vertex_program);
extern void w2048_live_notify_precomputed_fragment_textures(uint32_t guest_fragment_program,
                                                            const uint32_t *texture_formats,
                                                            uint32_t texture_count);
extern void w2048_live_note_race_start(void);
extern void w2048_live_set_target_fps(uint32_t fps);
extern int w2048_live_async_on(void);
extern void w2048_live_async_barrier(void);
extern uint64_t w2048_live_async_seq(void);
extern uint64_t w2048_live_async_newframe_seq(void);
extern void w2048_live_async_wait(uint64_t seq, int kind);
extern void w2048_live_async_note_notification(uint32_t addr, uint32_t value);
extern void w2048_live_async_notification_wait(uint32_t addr, uint32_t value);
extern uint64_t w2048_live_async_barrier_count(void);
extern int w2048_live_verify_on(void);
extern void w2048_live_trap_region(uint32_t address, uint32_t size, const char *label);
extern void w2048_live_trap_writes(uint32_t address, uint32_t size, const char *label);
extern void w2048_live_verify_note(int cls, uint32_t addr, uint32_t len);

static int active = 0;

int gxm_live_active(void) { return active; }

void gxm_live_reserve(uint32_t address, uint32_t size) {
    memlife_reserve(address, size);
    if (active) {
        w2048_live_reserve(address, size);
    }
}

/* The renderer loads its built-in shaders from <assets>/shaders-builtin, which is the Vita3K bin
 * directory - not the guest's app0: tree, which is a different thing entirely. */
static const char *live_assets_dir(const char *from_environment) {
    if (from_environment != NULL && from_environment[0] != 0) {
        return from_environment;
    }
    return w2048_builtin_dir();
}

uint8_t *gxm_live_start(const char *assets_dir) {
    if (active) {
        return w2048_live_region();
    }
    /* `0` is off, not "anything but unset is on": the live binary defaults this variable to 1 (see
     * the defaults in main.c), so `W2048_LIVE=0` has to be the way to say no. */
    {
        const char* const value = getenv("W2048_LIVE");
        if (value == NULL || (value[0] == '0' && value[1] == '\0')) {
            return NULL;
        }
    }
    assets_dir = live_assets_dir(assets_dir);
    {
        /* The renderer reads its built-in shaders (screen filters, overlay) from <dir>/shaders-builtin; without
         * them the driver dies inside the screen filter's pipeline creation (SIGTRAP). Say so instead. */
        char builtin[4096];
        struct stat st;
        snprintf(builtin, sizeof builtin, "%s/shaders-builtin/vulkan", assets_dir);
        if (stat(builtin, &st) != 0 || !S_ISDIR(st.st_mode)) {
            fprintf(stderr,
                    "error: the built-in shaders are missing: expected %s (a checkout gets them from 'make'; an install\n"
                    "puts them under <prefix>/share/w2k48-recomp/shaders-builtin; W2048_LIVE_ASSETS=DIR overrides the directory)\n",
                    builtin);
            exit(1);
        }
    }
#if W2048_RELEASE
    w2048_live_set_release(1);   /* the renderer's per-record submit timer is off unless asked for */
#endif
    if (!w2048_live_start(assets_dir)) {
        return NULL;
    }
    unsigned char *const region = w2048_live_region();
    if (region == NULL) {
        fprintf(stderr, "live: the session has no guest region\n");
        w2048_live_stop();
        return NULL;
    }
    active = 1;
    return region;
}

void gxm_live_stop(void) {
    if (!active) {
        return;
    }
    w2048_live_stop();
    active = 0;
}

int gxm_live_armed(void) { return active; }

int gxm_live_visibility_results(void) { return active && w2048_live_visibility_results(); }

void gxm_live_submit(unsigned char opcode, unsigned char flags, unsigned char kind, const void *data,
                     const void *aux, unsigned aux_size) {
    if (!active) {
        return;
    }
    const int tt_old = tt_push(TT_SUBMIT);
    w2048_live_submit(opcode, flags, kind, (const unsigned char *)data, (const unsigned char *)aux,
                      aux_size);
    tt_pop(tt_old);
}

/* `W2048_TRACE_LIVE_DRAWS=1`: how many draw calls the guest recorded in each frame. This is the
 * number an acceptance check needs ("is this a race or an empty scene?"), and it has to come from the
 * runtime: the port writes its frame marker to stdout and the draws are counted here, so joining the
 * two streams by line order was never sound (port_trace.h says so). The counter mirrors the port's
 * `tally.frames`, which `w2048_live_frame` increments for this same call. */
static unsigned live_frames;
static uint32_t live_draws_seen;

void gxm_live_frame(void) {
    if (!active) {
        return;
    }
    live_frames++;
    {
        /* W2048_TEST_CRASH=<frame>[:segv]: raise a fatal signal from whichever thread carries the frame callback (the render
         * group when threaded), to show the fatal-signal report (thread.c). Read once, on the first frame. */
        static long crash_at = -1;
        static int crash_segv;
        if (crash_at < 0) {
            const char* const v = getenv("W2048_TEST_CRASH");
            crash_at = (v != NULL && v[0] != '\0') ? strtol(v, NULL, 10) : 0;
            crash_segv = v != NULL && strstr(v, ":segv") != NULL;
        }
        if (crash_at > 0 && live_frames == (unsigned)crash_at) {
            fprintf(stderr, "W2048_TEST_CRASH: raising a fatal signal at frame %u\n", live_frames);
            fflush(stderr);
            if (crash_segv) {
                *(volatile int*)8 = 1;
            }
            abort();
        }
    }
    if (g_threads_on && live_frames == 1) {
        /* Runner groups: which guest thread (and so which host thread) carries the frame callback matters, because
         * the frame callback polls the window's events (SDL) and serves the nav socket. Logged once. */
        const GuestThread* const t = guest_thread_current();
        fprintf(stderr, "threads: the frame callback runs on guest thread \"%s\" (runner group %d)\n",
                t != NULL ? t->name : "?", guest_threads_runner_group());
    }
    gxm_census_frame(live_frames);
    const uint32_t total = gxm_draw_recorded_count();
    const uint32_t frame_draws = total - live_draws_seen;

    W2048LiveFrameTelemetry telem;
    memset(&telem, 0, sizeof(telem));
    telem.frame = live_frames;
    telem.vblanks = guest_vblank_count();
    telem.guest_us = guest_time_us();
    telem.draws = frame_draws;
    telem.scene_3d = gxm_frame_has_scene_3d();
    gxm_frame_reset_scene_3d();
    telem.ctrl_reads = hle_get_ctrl_reads();

    FiosNavState fios_state;
    fios_get_nav_state(&fios_state);
    telem.mode_id = fios_state.mode_id;
    snprintf(telem.mode_name, sizeof(telem.mode_name), "%s", fios_state.mode_name);
    snprintf(telem.track_name, sizeof(telem.track_name), "%s", fios_state.track_name);
    snprintf(telem.race_name, sizeof(telem.race_name), "%s", fios_state.race_name);
    telem.reversed = fios_state.reversed;
    telem.race_active = fios_state.race_active;
    telem.recent_count = fios_state.recent_count;
    for (int i = 0; i < fios_state.recent_count && i < 8; i++) {
        snprintf(telem.recent_opens[i], sizeof(telem.recent_opens[i]), "%s", fios_state.recent_opens[i]);
    }

    unsigned char *guest_mem = w2048_live_region();
    if (guest_mem != NULL) {
        uint32_t sm_ptr = 0;
        memcpy(&sm_ptr, guest_mem + 0x816c89b0u, sizeof(sm_ptr));
        if (sm_ptr >= 0x10000u && sm_ptr < 0xFFFFFF00u) {
            snprintf(telem.screen, sizeof(telem.screen), "%.63s",
                     (const char *)(guest_mem + sm_ptr + 0x1f8u));
        }
    }
    telem.race_active = (strncmp(telem.screen, "InGame", 6) == 0);

    {
        const int tt_old = tt_push(TT_FRAME);
        /* The frame callback paces against the display (a host wait of up to a frame), so no BKL or gxm
         * mutex is held across it (thread.h "locks"). The records of this frame are already queued. */
        const u32 held = guest_lock_release_all();
        w2048_live_frame_telem(&telem);
        guest_lock_reacquire(held);
        tt_pop(tt_old);
    }
    if (getenv("W2048_TRACE_LIVE_DRAWS") != NULL) {
        fprintf(stderr, "live: frame %u draws %u (%u total)\n", live_frames, total - live_draws_seen,
                total);
    }
    live_draws_seen = total;
}

void gxm_live_read_pad(uint32_t *buttons, uint8_t *lx, uint8_t *ly, uint8_t *rx, uint8_t *ry) {
    if (!active) {
        if (buttons) *buttons = 0;
        if (lx) *lx = 128;
        if (ly) *ly = 128;
        if (rx) *rx = 128;
        if (ry) *ry = 128;
        return;
    }
    w2048_live_read_pad((unsigned *)buttons, lx, ly, rx, ry);
}

void gxm_live_read_touch(unsigned port, int *active, int *x, int *y, int *force) {
    if (!active) {
        return;
    }
    if (!gxm_live_active()) {
        *active = 0;
        if (x) *x = 0;
        if (y) *y = 0;
        if (force) *force = 0;
        return;
    }
    w2048_live_read_touch(port, active, x, y, force);
}

int gxm_live_should_quit(void) {
    if (!active) {
        return 0;
    }
    return w2048_live_should_quit();
}

unsigned gxm_live_get_frame(void) {
    if (!active) {
        return 0;
    }
    return w2048_live_get_frame();
}

void gxm_live_notify_vertex_program_created(uint32_t guest_vp_addr, uint32_t guest_gxp_addr,
                                            const void *attrs, uint32_t attr_count,
                                            const void *streams, uint32_t stream_count,
                                            uint64_t key_hash) {
    if (active) {
        w2048_live_notify_vertex_program_created(guest_vp_addr, guest_gxp_addr, attrs, attr_count, streams, stream_count, key_hash);
    }
}

void gxm_live_notify_fragment_program_created(uint32_t guest_fp_addr, uint32_t guest_gxp_addr,
                                              const void *blend_state, uint32_t vertex_program) {
    if (active) {
        w2048_live_notify_fragment_program_created(guest_fp_addr, guest_gxp_addr, blend_state, vertex_program);
    }
}

void gxm_live_notify_precomputed_fragment_textures(uint32_t guest_fragment_program,
                                                   const uint32_t *texture_formats,
                                                   uint32_t texture_count) {
    if (active) {
        w2048_live_notify_precomputed_fragment_textures(guest_fragment_program, texture_formats, texture_count);
    }
}

void gxm_live_note_race_start(void) {
    if (active) {
        w2048_live_note_race_start();
    }
}

void gxm_live_set_target_fps(uint32_t fps) {
    w2048_live_set_target_fps(fps);
}

int gxm_live_async_on(void) { return active && w2048_live_async_on(); }
void gxm_live_async_barrier(void) { if (active) w2048_live_async_barrier(); }
uint64_t gxm_live_async_seq(void) { return active ? w2048_live_async_seq() : 0; }
uint64_t gxm_live_async_newframe_seq(void) { return active ? w2048_live_async_newframe_seq() : 0; }
void gxm_live_async_wait(uint64_t seq, int kind) { if (active) w2048_live_async_wait(seq, kind); }
void gxm_live_async_note_notification(uint32_t addr, uint32_t value) { if (active) w2048_live_async_note_notification(addr, value); }
void gxm_live_async_notification_wait(uint32_t addr, uint32_t value) { if (active) w2048_live_async_notification_wait(addr, value); }
uint64_t gxm_live_async_barrier_count(void) { return active ? w2048_live_async_barrier_count() : 0; }
int gxm_live_verify_on(void) { return active && w2048_live_verify_on(); }
void gxm_live_trap_region(uint32_t address, uint32_t size, const char *label) { if (active) w2048_live_trap_region(address, size, label); }
void gxm_live_trap_writes(uint32_t address, uint32_t size, const char *label) { if (active) w2048_live_trap_writes(address, size, label); }
void gxm_live_verify_note(int cls, uint32_t addr, uint32_t len) { if (active) w2048_live_verify_note(cls, addr, len); }

const char *w2048_guest_diag(uint32_t *pc, uint32_t *lr, const char **hle_name, uint32_t *tid, int *tstate) {
    /* Called from the watchdog and from page-fault callbacks, not always on a runner: the thread that
     * most recently became current anywhere, not this host thread's (which has none on the watchdog). */
    GuestThread *const thread = guest_thread_current_any();
    if (!thread) {
        if (pc) *pc = 0;
        if (lr) *lr = 0;
        if (hle_name) *hle_name = NULL;
        if (tid) *tid = 0;
        if (tstate) *tstate = 0;
        return "(none)";
    }
    if (pc) *pc = thread->ctx.r[15];
    if (lr) *lr = thread->ctx.r[14];
    if (hle_name) *hle_name = thread->ctx.hle_name;
    if (tid) *tid = thread->id;
    if (tstate) *tstate = (int)thread->state;
    return thread->name;
}

/* Called from the watchdog thread when a stall is reported: one line per live guest thread, with
 * what it is blocked on. Reads scheduler state without a lock, so a line can be momentarily stale;
 * that is acceptable for a diagnostic printed when the run has already stopped making progress. */
void w2048_guest_dump_threads(void) {
    static const char *const states[] = {"dormant", "ready", "running", "waiting", "faulted"};
    static const char *const waits[] = {"-", "sema", "lwmutex", "lwcond", "mutex", "cond",
                                        "thread_end", "eventflag", "delay"};
    const u32 count = guest_thread_count();
    fprintf(stderr, "[watchdog-stall]   threads (%u slots), ngs updates so far: %llu\n", count,
            (unsigned long long)ngs_update_count());
    /* The detail (lock owners, stale waiters, the last sync events) is long and only useful in a
     * stall, so it goes to a file, not the console. */
    {
        const char *path = getenv("W2048_SYNC_LOG");
        /* Opt-in: W2048_TRACE_STALL=1 (default file in the log dir) or W2048_SYNC_LOG=<file>. */
        const char *trace_stall = getenv("W2048_TRACE_STALL");
        const int stall_files = (trace_stall != NULL && trace_stall[0] != 0 && trace_stall[0] != '0');
        if (path == NULL || path[0] == 0) path = stall_files ? w2048_log_path("sync-stall.log") : NULL;
        FILE *log = path != NULL ? fopen(path, "a") : NULL;
        if (log != NULL) {
            fprintf(log, "==== stall report ====\n");
            guest_sync_dump(log);
            fclose(log);
            fprintf(stderr, "[watchdog-stall]   sync detail appended to %s\n", path);
        }
    }
    for (u32 index = 0; index < count; index++) {
        const GuestThread *const t = guest_thread_at(index);
        if (t == NULL || !t->used || t->state == GUEST_THREAD_DORMANT) {
            continue;
        }
        const int state = (int)t->state;
        const int wait = (int)t->wait_kind;
        fprintf(stderr,
                "[watchdog-stall]   thread %-2u \"%s\" %s wait=%s key=0x%08x deadline_us=%llu "
                "pc=0x%08x lr=0x%08x hle=%s switches=%llu blocks=%llu\n",
                t->id, t->name,
                state >= 0 && state < 5 ? states[state] : "?",
                wait >= 0 && wait < 9 ? waits[wait] : "?", t->wait_key,
                (unsigned long long)t->wait_deadline_us, t->ctx.r[15], t->ctx.r[14],
                t->ctx.hle_name != NULL ? t->ctx.hle_name : "-",
                (unsigned long long)t->switches, (unsigned long long)t->blocks_run);
    }
}

#endif /* W2048_HAVE_LIVE */
