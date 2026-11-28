// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

#ifndef _GNU_SOURCE
#define _GNU_SOURCE   /* pthread_setname_np, pthread_timedjoin_np (D71 runner groups) */
#endif
/* The guest's scheduler, its clock, and the objects threads synchronise on. See thread.h
 * for the model and for what is deliberately not modelled. */
#if defined(__x86_64__) || defined(__i386__)
#include <immintrin.h>
#endif
#include <math.h>
#include <execinfo.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <unistd.h>
#include "thread.h"

#include "memory.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>

typedef struct {
    GuestWaitKind kind;
    u32 key;                    /* work-area address, or generated id */
    int used;
    char name[GUEST_THREAD_NAME_MAX];
    s32 count;                  /* semaphore resource count, or lock count */
    s32 max;
    u32 bits;                   /* an event flag's bits; unused by the others */
    u32 owner;                  /* mutex owner thread id, 0 = free */
    u32 owner_site;             /* the caller's link register when it was taken, for the report */
    u32 partner;                /* a condition variable's mutex key */
    GuestWaitKind partner_kind; /* the table that key lives in: LWMUTEX or MUTEX */
    struct GuestThread* waiters; /* FIFO, so the order is the order they blocked in */
} GuestSyncObject;

static GuestThread threads[GUEST_THREAD_MAX];
/* The module's TLS initialisation image (the SELF module info's tls_start/tls_filesz/tls_memsz),
 * set once by the loader. Every thread's thread pointer - TPIDRURO - points at its own block, and a
 * block starts as this image followed by zeros: `__thread` variables are zero-initialised here,
 * which is all this title's TLS holds (one 4-byte pointer, tls_memsz = 4). */
static u32 tls_init_address;
static u32 tls_init_size;
static u32 tls_area_size;
/* The kernel's object tables are limited by memory, not by a number the kernel picked: the
 * game creates 205 lightweight mutexes during the boot and deletes 6, and a fixed table that
 * fills up turns "create" into an error the guest stores as a handle (see sync_create_failed).
 * It starts at GUEST_SYNC_MAX and doubles. */
/* Chunked, never moved: a GuestSyncObject* stays valid for the life of the run, so a runner that
 * holds one across a block cannot be left pointing into a table another runner has realloc'ed
 * (GUARDRAILS 77, design risk 5). `sync_capacity` is the number of slots in the chunks that exist. */
#define SYNC_CHUNK_SHIFT 6u
#define SYNC_CHUNK (1u << SYNC_CHUNK_SHIFT)         /* = GUEST_SYNC_MAX: the first chunk is the old initial size */
#define GUEST_SYNC_CAPACITY_LIMIT_CHUNKS (65536u >> SYNC_CHUNK_SHIFT)
static GuestSyncObject* sync_chunks[GUEST_SYNC_CAPACITY_LIMIT_CHUNKS];
static u32 sync_capacity;
#define SYNC_AT(index) (sync_chunks[(index) >> SYNC_CHUNK_SHIFT][(index) & (SYNC_CHUNK - 1u)])
_Static_assert(SYNC_CHUNK == GUEST_SYNC_MAX, "the first sync chunk is the table's initial size");
#define GUEST_SYNC_CAPACITY_LIMIT 65536u
/* The thread whose slice is current ON THIS HOST THREAD: one per runner group, so it is thread-local
 * (D71). With one runner it holds exactly the value the old global did. `running_any` mirrors the most
 * recent store from any host thread, for a diagnostic thread (the watchdog) that has no runner of its
 * own: see guest_thread_current_any(). */
static _Thread_local GuestThread* running;
static GuestThread* running_any;
#define SET_RUNNING(thread) do { running = (thread); __atomic_store_n(&running_any, running, __ATOMIC_RELAXED); } while (0)
/* The runner group of THIS host thread (0 for the main runner and for any foreign host thread). */
static _Thread_local int my_group;
static u32 next_thread_id = 0x00080001u;
static u32 next_sema_id = 0x00100001u;
/* Create/delete bookkeeping for the report below: a full table is invisible until a create
 * fails, and then the failure is a *value* the guest stores and passes back forever
 * (sceKernelCreateSema answering NO_MEMORY became a semaphore id the SoundStream worker
 * waited on 53,832 times). Name the exhaustion instead of letting it look like a guest loop. */
static u32 sync_created, sync_create_failed, sync_deleted;
static struct timespec started_at;

static GuestThread* const thread_none = NULL;
static u8* guest_memory;                     /* every thread's window on the same memory */

static void apply_post_write(GuestThread* thread);

/* W2048_TRACE_PIPE (step 0 of the thread-separation design): stamped events on the render-thread
 * hand-off objects. Read once in tt_init; the call sites test the flag only. */
static int g_pipe_on;
static void pipe_event(const char* ev, const GuestThread* actor, const GuestThread* target,
                       GuestWaitKind kind, u32 key);

/* ------------------------------------------------------------------- clock */

/* The guest's clock. Two runs of the same build have to produce the same state sequence, and
 * the engine reads this clock every frame (`sceKernelGetProcessTimeWide` for the frame period
 * and the work duration, `sceDisplayGetVcount` for the vblank it paces on), so by default time
 * is a function of the work the guest has done rather than of the host's CLOCK_MONOTONIC: the
 * emitter adds each block's instruction count to `GuestCtx.instructions_run`, and this converts
 * retired IR instructions to microseconds at a fixed rate K. `--realtime-vblank`
 * (`guest_time_set_realtime_vblank`) puts the host clock back, which is what every run did
 * before this existed and what a run that wants wall-clock pacing should ask for.
 *
 * K is the project's own 60 Hz target rather than a property of this host: docs/notes/performance.md
 * puts a presented frame at ~240,000 blocks, and a measured run averages 18.56 IR instructions
 * per block (55,679,884 / 3,000,000), so 60 Hz means ~4.44M instructions per 16.667 ms, i.e.
 * K = 3.75 ns = 3/800 us per instruction. Two consequences worth knowing:
 *
 *   - the engine's own frame-period measurement stays at ~16.7 ms as long as a frame's guest
 *     work fits inside one vblank. The display callback's mode-1 spin (docs/notes/frame-pacing.md)
 *     waits for the next vblank tick; a tick is now 16.667 ms of *instruction* time, so the
 *     spin terminates on its own work - which is what makes a work-based counter possible at
 *     all (a counter that only moved when the guest presented would deadlock against that
 *     spin);
 *   - that spin can therefore never cost more than one frame of virtual time, but it is real
 *     guest work, so `--spin-limit`'s "long loop" warning can be reached by a legitimate
 *     vblank spin. It is only a warning (25x the limit would stop the run), and `--trace-time`
 *     is what says whether the clock is moving as expected.
 *
 * Time is monotonic. A thread that is deleted hands its retired instructions over before it
 * goes, and time granted while every thread sleeps (`clock_skipped_us`) only ever grows. */
#define GUEST_CLOCK_US_NUM 3u               /* K = 3.75 ns/instruction = 3/800 us */
#define GUEST_CLOCK_US_DEN 800u
/* `W2048_CLOCK_DIV=<n>` replaces the denominator, i.e. scales the model's cost per instruction.
 * It exists for the frame-cost experiment (docs/notes/frame-pacing.md "Measured 2026-10-20"): the
 * frontend measures its own dt and clamps it at 4 vblanks, so whether a recompiled frame fits in
 * one vblank is a property of this constant. Default: unchanged. */
static u32 clock_us_den = GUEST_CLOCK_US_DEN;
static u32 g_target_fps = 60u;
static u32 g_guest_vblank_us = 16667u;              /* one 60 Hz tick; 8333 for 120 Hz */
#define GUEST_VBLANK_US g_guest_vblank_us

static double g_vblank_wait_ms = 0.0;
static int tt_vbl_next;                 /* W2048_TRACE_THREAD_TIME: the next delay is a vblank wait */

void guest_set_target_fps(u32 fps) {
    g_target_fps = fps;
    if (fps == 120) {
        g_guest_vblank_us = 8333u;
    } else {
        g_guest_vblank_us = 16667u;
    }
}

u32 guest_get_target_fps(void) {
    return g_target_fps;
}

u32 guest_get_vblank_us(void) {
    return g_guest_vblank_us;
}

double guest_take_vblank_wait_ms(void) {
    double ms = g_vblank_wait_ms;
    g_vblank_wait_ms = 0.0;
    return ms;
}

static int realtime_clock = 0;              /* set by guest_time_set_realtime_vblank */
static u64 clock_skipped_us;                /* virtual time granted while nothing could run */
static u64 clock_detached_instructions;     /* retired by threads that have since been deleted */
static u64 clock_paused_total_us;           /* wall-clock microseconds subtracted while paused on control socket */
static u64 clock_pause_start_us;
static int clock_is_paused;

static u64 host_microseconds_raw(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    const s64 seconds = (s64)(now.tv_sec - started_at.tv_sec);
    const s64 nanoseconds = (s64)(now.tv_nsec - started_at.tv_nsec);
    return (u64)(seconds * 1000000 + nanoseconds / 1000);
}

void guest_clock_pause(void) {
    if (!clock_is_paused) {
        clock_pause_start_us = host_microseconds_raw();
        clock_is_paused = 1;
    }
}

void guest_clock_resume(void) {
    if (clock_is_paused) {
        const u64 now = host_microseconds_raw();
        if (now > clock_pause_start_us) {
            clock_paused_total_us += (now - clock_pause_start_us);
        }
        clock_is_paused = 0;
        guest_threads_progress_note();      /* a harness socket wait ended: not a stall for the watchdog */
    }
}

static u64 host_microseconds(void) {
    const u64 raw = host_microseconds_raw();
    u64 paused = clock_paused_total_us;
    if (clock_is_paused && raw > clock_pause_start_us) {
        paused += (raw - clock_pause_start_us);
    }
    return (raw > paused) ? (raw - paused) : 0;
}

/* Everything every thread has retired. Monotonic: a deleted thread's count is folded in by
 * guest_thread_delete before its slot is cleared, and thread_alloc zeroes a reused slot's
 * context, so no work is counted twice or dropped when a thread goes. */
static u64 clock_instructions(void) {
    u64 total = clock_detached_instructions;
    for (int index = 0; index < GUEST_THREAD_MAX; index++) {
        if (threads[index].used) {
            total += threads[index].ctx.instructions_run;
        }
    }
    return total;
}

/* `W2048_CLOCK_OFFSET_US=<us>`: added to guest_time_us(), the one guest time base. Everything the guest can
 * read derives from it (process time low/wide, sceKernelGetSystemTime, time(), the vblank counter, input and
 * touch timestamps, sleep/wait deadlines), so the guest starts the run at <us> instead of 0. Default 0 =
 * bit-identical. For the ANOM-067 trigger experiment (docs/notes/frame-pacing.md). */
static u64 clock_offset_us;

u64 guest_time_us(void) {
    tt_count(TTC_TIMEUS);
    if (realtime_clock) {
        return host_microseconds() + clock_offset_us;
    }
    return clock_offset_us + clock_skipped_us + clock_instructions() * GUEST_CLOCK_US_NUM / clock_us_den;
}

/* The vblank counter is a 60 Hz *clock*, not a tally of presents. The engine's display callback
 * spins on it (`do { v = sceDisplayGetVcount(); } while (v == vcount_now);` when the frame it
 * is pacing for has not arrived), so a counter that only moved when the guest presented would
 * be a deadlock: the callback cannot present until the counter moves, and the counter cannot
 * move until it presents. Following one 60 Hz tick of the time base is also what a real
 * console's counter does, and it keeps the callback's own frame statistics meaningful. */
u32 guest_vblank_count(void) { return (u32)(guest_time_us() / GUEST_VBLANK_US); }

/* The escape hatch: guest time is the host's CLOCK_MONOTONIC again, and the vblank counter and
 * everything that waits on time follow it, exactly as they did before deterministic mode. */
void guest_time_set_realtime_vblank(int on) { realtime_clock = on != 0; }
int guest_time_is_realtime(void) { return realtime_clock; }

/* -------------------------------------------------- fast-forwarding a busy-wait */

/* The engine paces itself in user space rather than by blocking: the display callback spins on
 * the vblank counter (`do { v = sceDisplayGetVcount(); } while (v == vcount_now);`, mode 1) and
 * the frame gate spins on the clock (`do { now = sceKernelGetProcessTime(); } while (now <
 * target);`). Under the work-based clock those loops are *how* time passes - every iteration
 * retires a few dozen instructions, and one 16.667 ms tick of the guest's own timeline costs
 * about 4.4M of them. A real console spends that time too, but spends nothing making it pass.
 *
 * So a thread that asks for the time twice from the same call site, again and again, without
 * doing meaningful work in between, is recognised as a spin, and the moment it is waiting for is
 * granted the way `guest_threads_idle` grants one when every thread is asleep: by moving
 * `clock_skipped_us`. A grant is one step (GUEST_SPIN_STEP_US, a millisecond), never past the next
 * 60 Hz boundary - the quantum the guest's own pacer waits in - and never past the soonest
 * deadline another thread is already waiting for. It therefore advances the clock in small,
 * clock-sized pieces: a wait of 650 ms costs some hundreds of polls and no blocks at all, and only
 * the last grant of a wait can sit past the target it was waiting for - by less than a
 * millisecond, where a vblank-sized step could be most of a short wait.
 *
 * A streak ends at anything that is not this loop: a poll from another thread or another site,
 * more than GUEST_SPIN_WORK_INSTRUCTIONS of guest work since the last poll (a frame's work is
 * hundreds of thousands of instructions, a spin iteration is tens), a context switch, a wait, or
 * a wake. `guest_time_note_work` exists for real work that is not guest instructions at all - a
 * GXM scene, whose cost lives in the HLE layer - so its producer can end the streak too. */
#define GUEST_SPIN_POLLS 32u                    /* polls from one site before a spin is believed */
#define GUEST_SPIN_WORK_INSTRUCTIONS 4096u      /* more guest work than this between polls is not a spin */
#define GUEST_SPIN_STEP_US 1000u                /* how far one grant moves the clock */
#define GUEST_SPIN_TRACE_LIMIT 40

static struct {
    u32 thread_id;              /* 0 = no streak */
    u32 site;                   /* the caller's return address: the loop, not just the thread */
    u32 polls;                  /* consecutive polls from that site */
    u64 instructions;           /* the polling thread's retired count at the last poll */
} spin;
static int spin_skip = 1;       /* W2048_SPIN_SKIP=0 turns the grant off, for an A/B run */
static int spin_trace;          /* W2048_TRACE_SPIN=1 prints each grant */
static u32 spin_step_us = GUEST_SPIN_STEP_US;   /* W2048_SPIN_STEP_US overrides it */
static int spin_traced;
static int spin_ended_traced;
static u64 spin_polls;          /* polls that continued a recognised streak */
static u64 spin_grants;
static u64 spin_granted_us;

void guest_time_spin_reset(void) {
    spin.thread_id = 0;
    spin.polls = 0;
}

void guest_time_note_work(void) {
    GUEST_BKL_SCOPE;
    guest_time_spin_reset();
}

/* The soonest moment a sleeping thread is waiting for, strictly after `now`. */
static u64 thread_soonest_deadline(u64 now) {
    u64 soonest = 0;
    for (int index = 0; index < GUEST_THREAD_MAX; index++) {
        const GuestThread* thread = &threads[index];
        if (!thread->used || thread->state != GUEST_THREAD_WAITING) {
            continue;
        }
        if (thread->wait_deadline_us <= now) {
            continue;                       /* already due: the scheduler will wake it */
        }
        if (soonest == 0 || thread->wait_deadline_us < soonest) {
            soonest = thread->wait_deadline_us;
        }
    }
    return soonest;
}

static void spin_grant_time(void) {
    const u64 now = guest_time_us();
    /* The step is a guess at how long the loop's target is still away. It is capped by the next
     * 60 Hz boundary - the quantum the guest's own pacer waits in, and the unit the vblank
     * counter moves in - so a grant never carries the clock past a tick it could have landed on
     * exactly. That keeps phantom time (the part of a grant the guest did not ask for) under one
     * step, and a step under one vblank. */
    u64 target = now + spin_step_us;
    const u64 boundary = (u64)(guest_vblank_count() + 1) * GUEST_VBLANK_US;
    if (boundary < target) {
        target = boundary;
    }
    const u64 deadline = thread_soonest_deadline(now);
    if (deadline != 0 && deadline < target) {
        target = deadline;      /* someone is waiting for this moment: let it come, and no later */
    }
    if (target <= now) {
        return;
    }
    const u64 granted = target - now;
    clock_skipped_us += granted;
    spin_grants++;
    spin_granted_us += granted;
    if (spin_trace && spin_traced < GUEST_SPIN_TRACE_LIMIT) {
        spin_traced++;
        fprintf(stderr, "spin: %s (id 0x%08x) polling from 0x%08x, granted %llu us -> %llu us\n",
                running != NULL ? running->name : "?", running != NULL ? running->id : 0,
                spin.site, (unsigned long long)granted, (unsigned long long)target);
    }
}

/* A HLE clock getter was called from `site` (the caller's return address). Records the poll and,
 * once the streak is long enough, moves the clock on. */
void guest_time_note_poll(u32 site) {
    GUEST_BKL_SCOPE;
    if (!spin_skip || realtime_clock || running == NULL) {
        return;
    }
    const u64 instructions = running->ctx.instructions_run;
    const char* ended = NULL;
    if (spin.thread_id != running->id) {
        ended = "another thread";
    } else if (spin.site != site) {
        ended = "another call site";
    } else if (instructions < spin.instructions) {
        ended = "the count went backwards";
    } else if (instructions - spin.instructions > GUEST_SPIN_WORK_INSTRUCTIONS) {
        ended = "work in between";
    }
    if (ended != NULL) {
        /* Which of the four ways a loop ends matters as much as the grant itself when a spin that
         * should have been recognised was not: print the streak that just ended, and where. */
        if (spin_trace && spin_ended_traced < GUEST_SPIN_TRACE_LIMIT && spin.polls != 0) {
            spin_ended_traced++;
            fprintf(stderr, "spin: streak of %u polls from 0x%08x ended (%s), now 0x%08x in %s, "
                            "%llu instructions retired since the last poll\n",
                    spin.polls, spin.site, ended, site, running->name,
                    (unsigned long long)(instructions >= spin.instructions
                                             ? instructions - spin.instructions : 0));
        }
        spin.thread_id = running->id;
        spin.site = site;
        spin.polls = 1;
        spin.instructions = instructions;
        return;
    }
    spin.instructions = instructions;
    spin.polls++;
    if (spin.polls <= GUEST_SPIN_POLLS) {
        return;
    }
    spin_polls++;
    spin_grant_time();
}

void guest_time_spin_stats(u64* polls, u64* grants, u64* granted_us) {
    if (polls != NULL) *polls = spin_polls;
    if (grants != NULL) *grants = spin_grants;
    if (granted_us != NULL) *granted_us = spin_granted_us;
}

/* Presenting with SCE_DISPLAY_UPDATETIMING_NEXTVSYNC waits for the next vblank: a deadline in
 * whichever clock is in force, which with the work-based clock means the thread sleeps until
 * the guest has done (or, when nothing else can run, been granted) the rest of the tick. */
void guest_vblank_advance(void) {
    const u64 now = guest_time_us();
    const u64 next = (u64)(guest_vblank_count() + 1) * GUEST_VBLANK_US;
    if (next > now) {
        tt_vbl_next = 1;
        guest_thread_delay((u32)(next - now));
    }
}

void guest_vblank_wait(void) {
    /* The blocking form of the same wait, as a sleep the scheduler can switch away from. */
    const u64 now = guest_time_us();
    const u64 next = (u64)(guest_vblank_count() + 1) * GUEST_VBLANK_US;
    if (next > now) {
        tt_vbl_next = 1;
        guest_thread_delay((u32)(next - now));
    }
}

/* The "since the framebuffer was set" form: sleep until the counter reaches `vcount`, or
 * return at once when that vblank has already passed. */
void guest_vblank_wait_until(u32 vcount) {
    const u64 now = guest_time_us();
    const u64 target = (u64)vcount * GUEST_VBLANK_US;
    if (target > now) {
        tt_vbl_next = 1;
        guest_thread_delay((u32)(target - now));
    }
}

/* ---------------------------------------------------------------- host fibers */

/* A guest call chain emitted as C calls (`FUN_A -> FUN_B -> import`) blocks deep inside the host
 * stack, where returning to the dispatcher unwinds the chain and loses it. With fibers each guest
 * thread has its own host stack and a blocking import swaps to the next thread's stack; when the
 * wait completes, the swapped-out context resumes *inside* the HLE call, and the chain carries on
 * as if the wait had taken no time at all.
 *
 * The scheduler is reused unchanged: guest_thread_fiber_switch() asks guest_thread_schedule() for
 * the next runnable thread exactly as the dispatcher does, so deadlines, wake-ups, round robin and
 * the `switches` counter behave the same way they do block by block.
 *
 * `fiber_host` is the thread whose stack is executing. Every swap sets it before swapping, so a
 * fiber that is resumed by another fiber knows whose stack it is on; the trampoline sets it for a
 * thread's first run, and it is NULL while the scheduler's own stack runs.
 *
 * Nothing here is armed unless guest_threads_enable_fibers() was called: the block-by-block
 * dispatcher never needs it, and every hook is guarded by `fibers_enabled`. */
#define FIBER_STACK_BYTES (256u * 1024u)
#define FIBER_GUARD_BYTES 4096u

static int fibers_enabled;
static void (*fiber_runner)(GuestThread*);
static ucontext_t fiber_scheduler_uctx;     /* where a fiber goes when it ends or cannot run */
static GuestThread* fiber_host;             /* whose stack is executing, NULL on the scheduler's */
static GuestThread* fiber_starting;         /* what the next makecontext will start */

static void fiber_release(GuestThread* thread) {
    if (thread->fiber_mapping == NULL) {
        return;
    }
    if (thread == fiber_host) {
        /* Unmapping the stack we are standing on would fault on the next instruction. A thread
         * that deletes itself keeps its 260 KB for the rest of the run rather than doing that. */
        return;
    }
    munmap(thread->fiber_mapping, thread->fiber_mapping_size);
    thread->fiber_mapping = NULL;
    thread->fiber_mapping_size = 0;
    thread->fiber_stack = NULL;
    thread->fiber_stack_size = 0;
}

static void fiber_release_all(void) {
    for (int index = 0; index < GUEST_THREAD_MAX; index++) {
        fiber_release(&threads[index]);
    }
}

static int fiber_alloc(GuestThread* thread) {
    const size_t total = FIBER_STACK_BYTES + FIBER_GUARD_BYTES;
    void* const mapping = mmap(NULL, total, PROT_READ | PROT_WRITE,
                               MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (mapping == MAP_FAILED) {
        return 0;
    }
    /* The page below the stack is not mapped at all: an overflow faults there instead of quietly
     * writing over whatever the allocator put underneath it. */
    (void)mprotect(mapping, FIBER_GUARD_BYTES, PROT_NONE);
    thread->fiber_mapping = mapping;
    thread->fiber_mapping_size = total;
    thread->fiber_stack = (u8*)mapping + FIBER_GUARD_BYTES;
    thread->fiber_stack_size = FIBER_STACK_BYTES;
    return 1;
}

static void fiber_trampoline(void) {
    GuestThread* const thread = fiber_starting;
    fiber_host = thread;
    if (fiber_runner != NULL) {
        fiber_runner(thread);
    }
    /* The chain returned, which means the guest thread returned from its entry function. A thread
     * that called guest_thread_exit has already said so itself. */
    if (thread->state == GUEST_THREAD_RUNNING) {
        thread->state = GUEST_THREAD_DORMANT;
        thread->wait_kind = GUEST_WAIT_NONE;
        guest_sync_signal_all(GUEST_WAIT_THREAD_END, thread->id);
    }
    if (running == thread) {
        SET_RUNNING(thread_none);
    }
    fiber_host = NULL;
    swapcontext(&thread->host_uctx, &fiber_scheduler_uctx);
    /* Nothing swaps into a thread that has ended; if something ever did, the return would land on
     * uc_link, which is the scheduler context anyway. */
}

static int fiber_prepare(GuestThread* thread) {
    if (thread->fiber_stack != NULL) {
        return 1;
    }
    if (!fiber_alloc(thread)) {
        fprintf(stderr, "thread: no memory for a %u KB fiber stack for '%s'\n",
                (unsigned)(FIBER_STACK_BYTES / 1024u), thread->name);
        return 0;
    }
    getcontext(&thread->host_uctx);
    thread->host_uctx.uc_stack.ss_sp = thread->fiber_stack;
    thread->host_uctx.uc_stack.ss_size = thread->fiber_stack_size;
    thread->host_uctx.uc_link = &fiber_scheduler_uctx;
    fiber_starting = thread;
    makecontext(&thread->host_uctx, fiber_trampoline, 0);
    return 1;
}

void guest_threads_enable_fibers(void (*thread_runner)(GuestThread*)) {
    if (thread_runner == NULL) {
        /* Off again, and back to the block-by-block contract. */
        fibers_enabled = 0;
        fiber_runner = NULL;
        return;
    }
    fiber_runner = thread_runner;
    fibers_enabled = 1;
}

void guest_thread_fiber_switch(void) {
    if (!fibers_enabled) {
        return;
    }
    GuestThread* const from = fiber_host;
    for (;;) {
        GuestThread* const next = guest_thread_schedule();
        if (next == NULL) {
            if (guest_threads_idle()) {
                continue;
            }
            break;
        }
        if (next == from) {
            return;                     /* the scheduler kept us: the wait is already satisfied */
        }
        if (!fiber_prepare(next)) {
            return;
        }
        if (from == NULL) {
            /* From the scheduler: run `next` until it blocks, ends, or nothing can run. */
            fiber_host = next;
            swapcontext(&fiber_scheduler_uctx, &next->host_uctx);
            fiber_host = NULL;
            continue;
        }
        fiber_host = next;
        swapcontext(&from->host_uctx, &next->host_uctx);
        /* Somebody swapped back to this thread: the block it made is over, and the HLE function
         * that called us returns into the guest call chain that was waiting. */
        fiber_host = from;
        return;
    }
    if (from == NULL) {
        return;                         /* nothing can run: the run is over */
    }
    /* This thread is inside a wait and nothing can ever run again: leave the fiber so the
     * scheduler can report the end of the run instead of the guest waiting for ever. */
    fiber_host = NULL;
    swapcontext(&from->host_uctx, &fiber_scheduler_uctx);
}

/* --------------------------------------------------------------- scheduler */

void guest_threads_set_tls(u32 init_address, u32 init_size, u32 area_size) {
    GUEST_BKL_SCOPE;
    tls_init_address = init_address;
    tls_init_size = (init_size > GUEST_TLS_STRIDE) ? GUEST_TLS_STRIDE : init_size;
    tls_area_size = (area_size > GUEST_TLS_STRIDE) ? GUEST_TLS_STRIDE : area_size;
    if (tls_init_size > tls_area_size) {
        tls_init_size = tls_area_size;
    }
}

/* A thread's TLS block: zeroed, then the module's initialisation image copied over the front of
 * it. The block is *always* a real address, because the guest writes through the thread pointer
 * (`*tp = allocator`) and a pointer of 0 would send that write to address 0. */
static u32 tls_prepare(u32 slot) {
    const u32 base = GUEST_TLS_BASE + slot * GUEST_TLS_STRIDE;
    memset(guest_memory + base, 0, GUEST_TLS_STRIDE);
    if (tls_init_size != 0 && tls_init_address != 0) {
        memcpy(guest_memory + base, guest_memory + tls_init_address, tls_init_size);
    }
    return base;
}

static u32 consecutive_idles = 0;

static void guest_threads_idle_reset(void) {
    consecutive_idles = 0;
}

/* ---- runner groups (D71 option B, step 4a; thread.h) -------------------------------------------------
 * Group 0 is the main host thread's cooperative scheduler, group 1 the render thread's host thread.
 * `asleep`, `no_deadline` and the counters are BKL data. `gen` is bumped under `mu` (and the BKL) by a
 * waker; the runner reads it under the BKL when it decides there is nothing to run, drops the BKL, and
 * sleeps on `cv` only while it is unchanged, so a wake between the decision and the sleep is not lost. */
int g_threads_on;
typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    u64 gen;
    int asleep;
    int no_deadline;
    u64 sched_count;            /* guest_thread_schedule calls that handed out a thread: the watchdog's progress */
    u64 sleeps, sleep_ns;       /* idle sleeps this runner took */
    u64 kicks;                  /* wakes that found the group asleep and signalled it */
} RunnerGroup;
static RunnerGroup groups[GUEST_GROUP_COUNT];
static const char* g_stop_reason;
static u64 g_progress_extra;

void guest_threads_enable_groups(void) {
    pthread_condattr_t attr;
    pthread_condattr_init(&attr);
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    for (int g = 0; g < GUEST_GROUP_COUNT; g++) {
        memset(&groups[g], 0, sizeof groups[g]);
        pthread_mutex_init(&groups[g].mu, NULL);
        pthread_cond_init(&groups[g].cv, &attr);
    }
    pthread_condattr_destroy(&attr);
    /* Group 1's runner is not running yet and owns no thread: it counts as asleep with nothing to wait for,
     * so the "every group is asleep" test of group 0 is not fooled by a runner that has not started. */
    groups[1].asleep = 1;
    groups[1].no_deadline = 1;
    g_stop_reason = NULL;
    __atomic_store_n(&g_threads_on, 1, __ATOMIC_RELEASE);
}

void guest_threads_set_runner(int group) {
    my_group = group;
    if (group != 0) {
        char name[16];
        snprintf(name, sizeof name, "w2048-grp%d", group);
        pthread_setname_np(pthread_self(), name);
    }
}

int guest_threads_runner_group(void) { return my_group; }

void guest_threads_progress_note(void) { __atomic_fetch_add(&g_progress_extra, 1, __ATOMIC_RELAXED); }

/* Wake group `g` if its runner is asleep (BKL held). The runner clears its own flag when it leaves the sleep too;
 * clearing it here makes "every group asleep" false from the moment of the wake, before the runner runs. */
static void group_kick(int g) {
    if (!g_threads_on) {
        return;
    }
    RunnerGroup* const G = &groups[g];
    if (!G->asleep) {
        return;
    }
    G->asleep = 0;
    G->kicks++;
    pthread_mutex_lock(&G->mu);
    G->gen++;
    pthread_cond_signal(&G->cv);
    pthread_mutex_unlock(&G->mu);
}

void guest_threads_request_stop(const char* reason) {
    if (!g_threads_on) {
        return;
    }
    const char* expected = NULL;
    __atomic_compare_exchange_n(&g_stop_reason, &expected, reason != NULL ? reason : "a runner asked for a stop", 0,
                                __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    for (int g = 0; g < GUEST_GROUP_COUNT; g++) {
        pthread_mutex_lock(&groups[g].mu);
        groups[g].gen++;
        pthread_cond_broadcast(&groups[g].cv);
        pthread_mutex_unlock(&groups[g].mu);
    }
}

const char* guest_threads_stop_requested(void) { return __atomic_load_n(&g_stop_reason, __ATOMIC_ACQUIRE); }

static int idle_threaded(void);

void guest_threads_init(u8* memory) {
    guest_memory = memory;
    fiber_release_all();
    memset(threads, 0, sizeof threads);
    fibers_enabled = 0;
    fiber_runner = NULL;
    fiber_scheduler_uctx = (ucontext_t){0};
    fiber_host = NULL;
    fiber_starting = NULL;
    for (u32 index = 0; index < sync_capacity; index++) {
        SYNC_AT(index).used = 0;
    }
    sync_created = 0;
    sync_create_failed = 0;
    sync_deleted = 0;
    SET_RUNNING(thread_none);
    clock_skipped_us = 0;
    clock_detached_instructions = 0;
    clock_us_den = GUEST_CLOCK_US_DEN;
    guest_time_spin_reset();
    guest_threads_idle_reset();
    spin_polls = 0;
    spin_grants = 0;
    spin_granted_us = 0;
    spin_traced = 0;
    spin_ended_traced = 0;
    {
        const char* const off = getenv("W2048_SPIN_SKIP");
        spin_skip = !(off != NULL && strcmp(off, "0") == 0);
        const char* const trace = getenv("W2048_TRACE_SPIN");
        spin_trace = trace != NULL && trace[0] != '\0' && strcmp(trace, "0") != 0;
        const char* const step = getenv("W2048_SPIN_STEP_US");
        spin_step_us = GUEST_SPIN_STEP_US;
        if (step != NULL && step[0] != '\0') {
            const unsigned long value = strtoul(step, NULL, 10);
            if (value != 0) {
                spin_step_us = (u32)value;
            }
        }
    }
    {
        const char* const div = getenv("W2048_CLOCK_DIV");
        if (div != NULL && div[0] != 0) {
            const unsigned long value = strtoul(div, NULL, 10);
            if (value != 0) {
                clock_us_den = (u32)value;
            }
        }
    }
    {
        const char* const off = getenv("W2048_CLOCK_OFFSET_US");
        if (off != NULL && off[0] != 0) {
            clock_offset_us = strtoull(off, NULL, 10);
        }
    }
    clock_gettime(CLOCK_MONOTONIC, &started_at);
}

GuestThread* guest_thread_current(void) { return running; }
GuestThread* guest_thread_current_any(void) { return __atomic_load_n(&running_any, __ATOMIC_RELAXED); }

/* ------------------------------------------------------------------- locks (D71)
 * The big kernel lock and the gxm mutex: spin locks with a per-host-thread depth, so they are
 * re-entrant and so guest_lock_release_all can drop whatever this host thread holds before it runs
 * guest code or waits. Order: BKL, gxm mutex, allocator locks (thread.h). A violation of the first
 * two is caught here (taking the BKL while holding only the gxm mutex) and aborts with a message
 * rather than deadlocking later. With one runner every acquisition is uncontended. */
/* A test-and-test-and-set spin lock with a yield fallback, not a pthread mutex: the lock is only ever
 * held for a short HLE handler (never across guest code or a wait, see above), so waiters can spin, and
 * the uncontended lock is one atomic exchange and the unlock a plain release store. A pthread mutex was
 * two locked instructions per HLE call, measured at ~4 % of throughput with 31 M imports per G blocks
 * (task-97). */
typedef struct { unsigned char held; } GuestSpin;
static GuestSpin bkl_lk, gxm_lk;
static _Thread_local u32 bkl_depth, gxm_depth;
static GuestThread* bkl_holder;                 /* the guest thread current when the BKL was taken, for the watchdog */

static void spin_wait_hint(void) {
#if defined(__x86_64__) || defined(__i386__)
    _mm_pause();
#elif defined(__aarch64__)
    __asm__ volatile("yield");
#endif
}

static int spin_try(GuestSpin* l) {
    return !__atomic_load_n(&l->held, __ATOMIC_RELAXED) && !__atomic_exchange_n(&l->held, 1, __ATOMIC_ACQUIRE);
}

/* Always-on lock diagnostics (task-102): counted only on the contended path, which already costs a spin or a
 * syscall, so the uncontended acquisition above is unchanged. contended = lock was held when asked for;
 * yielded = the spin gave up and sched_yield'ed (2000 pauses); long_waits = one acquisition waited over 1 s
 * (the first few are printed with the holder). Read by guest_diag_summary. */
static u64 g_lock_contended, g_lock_yielded, g_lock_long_waits;
static u64 g_watchdog_dumps, g_fatal_reports;
static void spin_lock_slow(GuestSpin* l);

static void spin_lock(GuestSpin* l) {
    if (__builtin_expect(__atomic_exchange_n(&l->held, 1, __ATOMIC_ACQUIRE) == 0, 1)) {
        return;
    }
    spin_lock_slow(l);
}

static void spin_lock_slow(GuestSpin* l) {
    __atomic_fetch_add(&g_lock_contended, 1, __ATOMIC_RELAXED);
    struct timespec t0 = {0, 0};
    int yielded = 0, reported = 0;
    for (unsigned n = 0;; n++) {
        while (__atomic_load_n(&l->held, __ATOMIC_RELAXED)) {
            if (n++ < 2000) {
                spin_wait_hint();
                continue;
            }
            if (!yielded) {
                yielded = 1;
                __atomic_fetch_add(&g_lock_yielded, 1, __ATOMIC_RELAXED);
                clock_gettime(CLOCK_MONOTONIC, &t0);
            } else if (!reported) {
                struct timespec now;
                clock_gettime(CLOCK_MONOTONIC, &now);
                if ((now.tv_sec - t0.tv_sec) * 1000L + (now.tv_nsec - t0.tv_nsec) / 1000000L >= 1000L) {
                    reported = 1;
                    if (__atomic_fetch_add(&g_lock_long_waits, 1, __ATOMIC_RELAXED) < 3) {
                        const GuestThread* const holder = __atomic_load_n(&bkl_holder, __ATOMIC_RELAXED);
                        fprintf(stderr, "[lock] %s waited over 1 s by %s; BKL holder: %s%s%s (last blocks %08x %08x)\n",
                                l == &gxm_lk ? "gxm mutex" : "BKL", running != NULL ? running->name : "(host thread)",
                                holder != NULL ? holder->name : "(none)", holder != NULL && holder->in_hle ? " in HLE " : "",
                                holder != NULL && holder->in_hle && holder->ctx.hle_name != NULL ? holder->ctx.hle_name : "",
                                holder != NULL ? (u32)holder->history[(holder->history_at + 7) % 8] : 0,
                                holder != NULL ? (u32)holder->history[(holder->history_at + 6) % 8] : 0);
                    }
                }
            }
            sched_yield();
        }
        if (spin_try(l)) {
            return;
        }
    }
}

static void spin_unlock(GuestSpin* l) { __atomic_store_n(&l->held, 0, __ATOMIC_RELEASE); }


/* ---- BKL hold-time profile (W2048_TRACE_BKL=1; thread.h) -------------------------------------------
 * A hold runs from the moment the outermost guest_bkl_lock (or guest_lock_reacquire) got the lock to the
 * moment the outermost unlock (or guest_lock_release_all) dropped it, so a renderer wait the HLE handler
 * makes with the locks released is not a hold. Each hold belongs to the import that tagged it
 * (guest_bkl_prof_tag, set by the HLE entry) or to "(internal)" for a thread.c entry point taken from a
 * library that has no lock class (a video file read, NGS). Durations are CLOCK_MONOTONIC ns, so each one
 * includes ~25 ns of the two clock reads. Histogram: 4 buckets per octave. */
int g_bkl_prof_on;
#define BKLP_BUCKETS 200
#define BKLP_SLOTS 2048
typedef struct {
    const char* family;
    const char* name;
    u64 holds, sum_ns, max_ns;
    u64 wait_sum_ns, wait_max_ns, contended;      /* taker's wait for the BKL; contended = waited > 1 us */
    u64 calls_group[GUEST_GROUP_COUNT];           /* holds (or, for lock-free imports, calls) per group */
    u64 nolock_calls;
    u32 hist[BKLP_BUCKETS];
} BklProf;
static BklProf bklp[BKLP_SLOTS];
static GuestSpin bklp_lk;
static _Thread_local const char* bklp_tag_family;
static _Thread_local const char* bklp_tag_name;
static _Thread_local const char* bklp_cur_family;
static _Thread_local const char* bklp_cur_name;
static _Thread_local u64 bklp_t0, bklp_wait;
static u64 bklp_last_print_ns;
static u64 bklp_records;

static u64 prof_now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (u64)t.tv_sec * 1000000000ull + (u64)t.tv_nsec;
}

static BklProf* bklp_slot(const char* family, const char* name) {
    uintptr_t h = ((uintptr_t)name >> 3) * 2654435761u ^ ((uintptr_t)family >> 3);
    for (unsigned n = 0; n < BKLP_SLOTS; n++) {
        BklProf* e = &bklp[(h + n) % BKLP_SLOTS];
        if (e->name == name && e->family == family) {
            return e;
        }
        if (e->name == NULL) {
            e->name = name;
            e->family = family;
            return e;
        }
    }
    return &bklp[0];
}

static unsigned bklp_bucket(u64 ns) {
    const double v = (double)ns + 1.0;
    int idx = (int)(4.0 * log2(v));
    return (unsigned)(idx < BKLP_BUCKETS ? idx : BKLP_BUCKETS - 1);
}

void guest_bkl_prof_init(void) {
    const char* const e = getenv("W2048_TRACE_BKL");
    g_bkl_prof_on = e != NULL && e[0] != '\0' && strcmp(e, "0") != 0;
    bklp_last_print_ns = prof_now_ns();
}

void guest_bkl_prof_tag(const char* family, const char* name) {
    bklp_tag_family = family;
    bklp_tag_name = name;
}

void guest_bkl_prof_count(const char* family, const char* name) {
    spin_lock(&bklp_lk);
    BklProf* e = bklp_slot(family, name);
    e->calls_group[my_group]++;
    e->nolock_calls++;
    spin_unlock(&bklp_lk);
}

void guest_bkl_prof_report(FILE* out);


typedef struct { const char* family; u64 holds, sum_ns, max_ns, wait_sum_ns, wait_max_ns, contended, calls_group[GUEST_GROUP_COUNT], nolock; u32 hist[BKLP_BUCKETS]; } BklFam;

static u64 bklp_pct(const u32* hist, u64 total, u64 max_ns, double p) {
    if (total == 0) return 0;
    const u64 want = (u64)((double)total * p + 0.999999);
    u64 cum = 0;
    for (unsigned b = 0; b < BKLP_BUCKETS; b++) {
        cum += hist[b];
        if (cum >= want) {
            const u64 upper = (u64)pow(2.0, (double)(b + 1) / 4.0);
            return upper < max_ns ? upper : max_ns;
        }
    }
    return max_ns;
}

void guest_bkl_prof_report(FILE* out) {
    if (!g_bkl_prof_on) return;
    spin_lock(&bklp_lk);
    static BklFam fam[64];
    int nf = 0;
    memset(fam, 0, sizeof fam);
    for (unsigned i = 0; i < BKLP_SLOTS; i++) {
        const BklProf* e = &bklp[i];
        if (e->name == NULL) continue;
        int f = 0;
        while (f < nf && strcmp(fam[f].family, e->family) != 0) f++;
        if (f == nf) {
            if (nf == 64) continue;
            fam[nf++].family = e->family;
        }
        BklFam* a = &fam[f];
        a->holds += e->holds; a->sum_ns += e->sum_ns; if (e->max_ns > a->max_ns) a->max_ns = e->max_ns;
        a->wait_sum_ns += e->wait_sum_ns; if (e->wait_max_ns > a->wait_max_ns) a->wait_max_ns = e->wait_max_ns;
        a->contended += e->contended; a->nolock += e->nolock_calls;
        for (int g = 0; g < GUEST_GROUP_COUNT; g++) a->calls_group[g] += e->calls_group[g];
        for (unsigned b = 0; b < BKLP_BUCKETS; b++) a->hist[b] += e->hist[b];
    }
    fprintf(out, "[bkl] hold time per HLE family (ns; p50/p99 are the upper edge of a quarter-octave bucket, max exact; "
                 "clock reads add ~25 ns per hold)\n");
    fprintf(out, "[bkl] %-16s %10s %8s %8s %10s %10s %9s %8s %9s %10s %10s\n", "family", "holds", "p50", "p99", "max",
            "total_ms", "wait_max", "contend", "nolock", "g0_calls", "g1_calls");
    u64 all_sum = 0;
    for (int f = 0; f < nf; f++) {
        BklFam* a = &fam[f];
        all_sum += a->sum_ns;
        fprintf(out, "[bkl] %-16s %10llu %8llu %8llu %10llu %10.2f %9llu %8llu %9llu %10llu %10llu\n", a->family,
                (unsigned long long)a->holds, (unsigned long long)bklp_pct(a->hist, a->holds, a->max_ns, 0.5),
                (unsigned long long)bklp_pct(a->hist, a->holds, a->max_ns, 0.99), (unsigned long long)a->max_ns,
                (double)a->sum_ns / 1e6, (unsigned long long)a->wait_max_ns, (unsigned long long)a->contended,
                (unsigned long long)a->nolock, (unsigned long long)a->calls_group[0],
                (unsigned long long)a->calls_group[GUEST_GROUP_COUNT - 1]);
    }
    fprintf(out, "[bkl] total hold time %.2f ms\n", (double)all_sum / 1e6);
    /* the imports with a long p99 or max: the ones worth restructuring */
    fprintf(out, "[bkl] slowest imports by max (holds >= 1, max > 20 us):\n");
    for (int pass = 0; pass < 12; pass++) {
        const BklProf* best = NULL;
        static const BklProf* shown[12];
        for (unsigned i = 0; i < BKLP_SLOTS; i++) {
            const BklProf* e = &bklp[i];
            if (e->name == NULL || e->holds == 0 || e->max_ns <= 20000) continue;
            int seen = 0;
            for (int k = 0; k < pass; k++) if (shown[k] == e) seen = 1;
            if (!seen && (best == NULL || e->max_ns > best->max_ns)) best = e;
        }
        if (best == NULL) break;
        shown[pass] = best;
        fprintf(out, "[bkl]   %-14s %-40s holds %9llu p50 %7llu p99 %8llu max %10llu total_ms %9.2f\n", best->family, best->name,
                (unsigned long long)best->holds, (unsigned long long)bklp_pct(best->hist, best->holds, best->max_ns, 0.5),
                (unsigned long long)bklp_pct(best->hist, best->holds, best->max_ns, 0.99),
                (unsigned long long)best->max_ns, (double)best->sum_ns / 1e6);
    }
    fprintf(out, "[bkl] imports called by group 1 (the render thread), any lock class:\n");
    for (unsigned i = 0; i < BKLP_SLOTS; i++) {
        const BklProf* e = &bklp[i];
        if (e->name == NULL || e->calls_group[GUEST_GROUP_COUNT - 1] == 0) continue;
        fprintf(out, "[bkl]   g1 %-14s %-40s calls %9llu%s\n", e->family, e->name,
                (unsigned long long)e->calls_group[GUEST_GROUP_COUNT - 1], e->nolock_calls != 0 ? "  (takes no lock)" : "");
    }
    spin_unlock(&bklp_lk);
    fflush(out);
}

/* Called with the BKL held, just before the outermost drop. */
static void bklp_end_hold(void) {
    if (bklp_t0 == 0) {
        return;
    }
    const u64 now = prof_now_ns();
    const u64 ns = now - bklp_t0;
    bklp_t0 = 0;
    const char* const family = bklp_cur_family != NULL ? bklp_cur_family : "(internal)";
    const char* const name = bklp_cur_name != NULL ? bklp_cur_name : "(thread.c entry)";
    spin_lock(&bklp_lk);
    BklProf* e = bklp_slot(family, name);
    e->holds++;
    e->sum_ns += ns;
    if (ns > e->max_ns) e->max_ns = ns;
    e->wait_sum_ns += bklp_wait;
    if (bklp_wait > e->wait_max_ns) e->wait_max_ns = bklp_wait;
    if (bklp_wait > 1000) e->contended++;
    e->calls_group[my_group]++;
    e->hist[bklp_bucket(ns)]++;
    const int print = (++bklp_records & 0x1FFFFu) == 0 && now - bklp_last_print_ns > 30ull * 1000000000ull;
    if (print) bklp_last_print_ns = now;
    spin_unlock(&bklp_lk);
    if (print) {
        guest_bkl_prof_report(stderr);
    }
}

static void bklp_begin_hold(u64 requested_ns, int keep_tag) {
    const u64 now = prof_now_ns();
    bklp_wait = now - requested_ns;
    bklp_t0 = now;
    if (!keep_tag) {
        bklp_cur_family = bklp_tag_family;
        bklp_cur_name = bklp_tag_name;
        bklp_tag_family = NULL;
        bklp_tag_name = NULL;
    }
}

void guest_bkl_lock(void) {
    if (bkl_depth++ != 0) {
        return;
    }
    if (gxm_depth != 0) {
        fprintf(stderr, "lock order violation: BKL requested while holding only the gxm mutex\n");
        abort();
    }
    if (__builtin_expect(g_bkl_prof_on, 0)) {
        const u64 requested = prof_now_ns();
        spin_lock(&bkl_lk);
        bklp_begin_hold(requested, 0);
    } else {
        spin_lock(&bkl_lk);
    }
    bkl_holder = running;
}

void guest_bkl_unlock(void) {
    if (bkl_depth == 0) {
        fprintf(stderr, "lock misuse: BKL unlock without lock\n");
        abort();
    }
    if (--bkl_depth == 0) {
        if (__builtin_expect(g_bkl_prof_on, 0)) {
            bklp_end_hold();
            bklp_cur_family = NULL;
            bklp_cur_name = NULL;
        }
        bkl_holder = NULL;
        spin_unlock(&bkl_lk);
    }
}

void guest_gxm_lock(void) {
    if (gxm_depth++ != 0) {
        return;
    }
    if (bkl_depth == 0) {
        fprintf(stderr, "lock order violation: gxm mutex requested without the BKL\n");
        abort();
    }
    spin_lock(&gxm_lk);
}

void guest_gxm_unlock(void) {
    if (gxm_depth == 0) {
        fprintf(stderr, "lock misuse: gxm unlock without lock\n");
        abort();
    }
    if (--gxm_depth == 0) {
        spin_unlock(&gxm_lk);
    }
}

u32 guest_lock_release_all(void) {
    const u32 token = (bkl_depth << 16) | gxm_depth;
    if (gxm_depth != 0) {
        gxm_depth = 0;
        spin_unlock(&gxm_lk);
    }
    if (bkl_depth != 0) {
        bkl_depth = 0;
        if (__builtin_expect(g_bkl_prof_on, 0)) {
            bklp_end_hold();                /* the tag stays: the hold resumes at reacquire */
        }
        bkl_holder = NULL;
        spin_unlock(&bkl_lk);
    }
    return token;
}

void guest_lock_reacquire(u32 token) {
    __atomic_fetch_add(&g_progress_extra, 1, __ATOMIC_RELAXED);     /* a host wait ended: progress for the watchdog */
    if ((token >> 16) != 0) {
        if (__builtin_expect(g_bkl_prof_on, 0)) {
            const u64 requested = prof_now_ns();
            spin_lock(&bkl_lk);
            bklp_begin_hold(requested, 1);
        } else {
            spin_lock(&bkl_lk);
        }
        bkl_depth = token >> 16;
        bkl_holder = running;
    }
    if ((token & 0xFFFFu) != 0) {
        spin_lock(&gxm_lk);
        gxm_depth = token & 0xFFFFu;
    }
}

int guest_bkl_lock_timed(unsigned ms) {
    if (bkl_depth != 0) {
        bkl_depth++;
        return 1;
    }
    struct timespec t0, now;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (;;) {
        if (spin_try(&bkl_lk)) {
            bkl_depth = 1;
            return 1;
        }
        clock_gettime(CLOCK_MONOTONIC, &now);
        if ((now.tv_sec - t0.tv_sec) * 1000L + (now.tv_nsec - t0.tv_nsec) / 1000000L >= (long)ms) {
            return 0;
        }
        sched_yield();
    }
}

static GuestThread* thread_alloc(void) {
    for (int pass = 0; pass < 2; pass++) {
    for (int index = 0; index < GUEST_THREAD_MAX; index++) {
        if (pass == 1 && threads[index].used && threads[index].delete_on_exit && threads[index].state == GUEST_THREAD_DORMANT) {
            guest_thread_delete(&threads[index]);    /* ExitDeleteThread: reap only when a slot is needed */
        }
        if (!threads[index].used) {
            GuestThread* thread = &threads[index];
            fiber_release(thread);
            memset(thread, 0, sizeof *thread);
            thread->used = 1;
            thread->id = next_thread_id++;
            thread->state = GUEST_THREAD_DORMANT;
            thread->exit_status = 0;
            thread->wait_kind = GUEST_WAIT_NONE;
            thread->ctx.mem = guest_memory;
            thread->ctx.tls = tls_prepare((u32)index);
            return thread;
        }
    }
    }
    return thread_none;
}

GuestThread* guest_thread_by_id(u32 id) {
    GUEST_BKL_SCOPE;
    for (int index = 0; index < GUEST_THREAD_MAX; index++) {
        if (threads[index].used && threads[index].id == id) {
            return &threads[index];
        }
    }
    return thread_none;
}

/* The thread a kernel starts: entry in the PC, SP at the top of the stack it was given, LR
 * at the exit address so that the entry function returning ends the thread. */
GuestThread* guest_thread_create_main(u32 entry, u32 stack_top) {
    GUEST_BKL_SCOPE;
    GuestThread* thread = thread_alloc();
    if (thread == thread_none) {
        return thread_none;
    }
    strcpy(thread->name, "main");
    thread->ctx.mem = guest_memory;
    thread->entry = entry;
    thread->stack_base = stack_top;
    thread->stack_size = 0;
    thread->ctx.r[13] = stack_top;
    thread->ctx.r[14] = GUEST_THREAD_EXIT_ADDRESS;
    thread->ctx.r[15] = entry & ~1u;
    thread->ctx.t = (u8)(entry & 1u);
    thread->resume_location = (u64)entry;
    thread->state = GUEST_THREAD_READY;
    return thread;
}

/* Tracing what a thread was created with and what it was handed. A guest thread's argument
 * block usually holds one object pointer, and that object's vtable names the work the thread
 * does - which is how the `app0:PSP2/0` job thread was identified (ANOM-015). `1` traces every
 * start; a comma list of hex entries traces those. */
static u32 thread_trace_load32(u32 address) {
    u32 value = 0;
    if (guest_memory != NULL && address >= 0x10000u && address <= 0xFFFFFFFCu) {
        memcpy(&value, guest_memory + address, 4);
    }
    return value;
}

static int thread_trace_start_wanted(u32 entry) {
    const char* spec = getenv("W2048_TRACE_THREAD_START");
    if (spec == NULL || *spec == '\0') {
        return 0;
    }
    if (strcmp(spec, "1") == 0) {
        return 1;
    }
    for (const char* cursor = spec; *cursor != '\0';) {
        while (*cursor == ',' || *cursor == ' ') {
            cursor++;
        }
        if (*cursor == '\0') {
            break;
        }
        char* end = NULL;
        const unsigned long wanted = strtoul(cursor, &end, 16);
        if (end == cursor) {
            break;
        }
        if ((u32)wanted == entry) {
            return 1;
        }
        cursor = end;
    }
    return 0;
}

/* The word is marked `*` when it names guest code, which is what makes a vtable readable: the
 * class's `run()` is the entry a job worker calls. */
static void thread_trace_word(const char* label, u32 value) {
    const int code = value >= 0x81000000u && value < 0x81600000u;
    fprintf(stderr, "thread:   %s 0x%08x%s\n", label, value, code ? " (code)" : "");
}

/* A candidate object: the words it starts with, then its vtable. The job worker calls `*(*job
 * + 8)`, so the class's `run()` is the third vtable slot - marked `*` when it names code. */
static void thread_trace_object(const char* label, u32 pointer) {
    if (pointer < 0x80000000u) {
        return;
    }
    fprintf(stderr, "thread:   %s 0x%08x as an object:", label, pointer);
    for (u32 slot = 0; slot < 8u; slot++) {
        fprintf(stderr, " %08x", thread_trace_load32(pointer + slot * 4u));
    }
    fprintf(stderr, "\n");
    const u32 vtable = thread_trace_load32(pointer);
    if (vtable < 0x80000000u) {
        return;
    }
    fprintf(stderr, "thread:     vtable 0x%08x:", vtable);
    for (u32 slot = 0; slot < 12u; slot++) {
        const u32 entry = thread_trace_load32(vtable + slot * 4u);
        fprintf(stderr, " %08x%s", entry, (entry >= 0x81000000u && entry < 0x81600000u) ? "*" : "");
    }
    fprintf(stderr, "\n");
}

static void thread_trace_start(GuestThread* thread, const char* name, u32 arg_size, u32 block) {
    fprintf(stderr, "thread: start '%s' id 0x%08x entry 0x%08x arg_size %u block 0x%08x\n",
            name != NULL ? name : "", thread->id, thread->entry, arg_size, block);
    if (block == 0) {
        return;
    }
    u32 words = arg_size / 4u;
    if (words == 0) {
        words = 1;      /* a single-pointer argument is the usual shape: show that word anyway */
    }
    if (words > 8u) {
        words = 8u;
    }
    for (u32 index = 0; index < words; index++) {
        char label[24];
        snprintf(label, sizeof label, "block[%u]", index);
        thread_trace_word(label, thread_trace_load32(block + index * 4u));
    }
    for (u32 index = 0; index < words; index++) {
        const u32 pointer = thread_trace_load32(block + index * 4u);
        char label[24];
        snprintf(label, sizeof label, "block[%u]", index);
        thread_trace_object(label, pointer);
    }
}

GuestThread* guest_thread_create(u32 entry, u32 stack_size, const char* name) {
    GUEST_BKL_SCOPE;
    GuestThread* thread = thread_alloc();
    if (thread == thread_none) {
        return thread_none;
    }
    thread->ctx.mem = guest_memory;
    thread->entry = entry;
    thread->stack_size = stack_size;
    if (name != NULL) {
        strncpy(thread->name, name, GUEST_THREAD_NAME_MAX - 1);
    }
    thread->state = GUEST_THREAD_DORMANT;
    if (g_threads_on && name != NULL && strcmp(name, GUEST_RT_THREAD_NAME) == 0) {
        thread->group = 1;
        fprintf(stderr, "threads: guest thread %u \"%s\" matched by name: runner group 1 (its own host thread)\n",
                thread->id, thread->name);
    }
    return thread;
}

int guest_thread_start(GuestThread* thread, u32 arg_size, u32 arg_block) {
    GUEST_BKL_SCOPE;
    if (thread == NULL || thread->state != GUEST_THREAD_DORMANT) {
        return -1;
    }
    /* The kernel copies the argument block onto the thread's stack and hands the entry
     * function (arg_size, pointer-to-that-copy): the SDK's own documentation says so. */
    u32 sp = thread->stack_base + thread->stack_size;
    sp &= ~15u;
    u32 copy = 0;
    if (arg_size != 0 && arg_block != 0) {
        sp -= (arg_size + 15u) & ~15u;
        copy = sp;
        memcpy(thread->ctx.mem + copy, thread->ctx.mem + arg_block, arg_size);
    }
    thread->ctx.r[13] = sp;
    thread->ctx.r[0] = arg_size;
    thread->ctx.r[1] = copy;
    thread->ctx.r[14] = GUEST_THREAD_EXIT_ADDRESS;
    thread->ctx.t = 1;
    thread->ctx.r[15] = thread->entry & ~1u;
    thread->ctx.faulted = 0;
    thread->resume_location = 0;             /* dispatch from the PC */
    thread->state = GUEST_THREAD_READY;
    group_kick(thread->group);
    if (thread_trace_start_wanted(thread->entry)) {
        thread_trace_start(thread, thread->name, arg_size, copy);
    }
    return 0;
}

/* Start a thread whose entry takes a single 32-bit argument (a callback registered by an
 * API, rather than module code that expects the kernel's (size, pointer) pair). */
int guest_thread_start_with_arg(GuestThread* thread, u32 argument) {
    GUEST_BKL_SCOPE;
    if (thread == NULL || thread->state != GUEST_THREAD_DORMANT || thread->stack_size == 0) {
        return -1;
    }
    thread->ctx.r[13] = (thread->stack_base + thread->stack_size) & ~15u;
    thread->ctx.r[0] = argument;
    thread->ctx.r[14] = GUEST_THREAD_EXIT_ADDRESS;
    thread->ctx.t = 1;
    thread->ctx.r[15] = thread->entry & ~1u;
    thread->ctx.faulted = 0;
    thread->resume_location = 0;
    thread->state = GUEST_THREAD_READY;
    group_kick(thread->group);
    if (thread_trace_start_wanted(thread->entry)) {
        /* The single argument is the object itself, not a block holding one. */
        fprintf(stderr, "thread: start '%s' id 0x%08x entry 0x%08x argument 0x%08x\n",
                thread->name, thread->id, thread->entry, argument);
        thread_trace_object("argument", argument);
    }
    return 0;
}

void guest_thread_delete(GuestThread* thread) {
    GUEST_BKL_SCOPE;
    if (thread == NULL) {
        return;
    }
    /* A mutex the thread still owns is released, as the kernel does on exit. */
    for (u32 index = 0; index < sync_capacity; index++) {
        if (SYNC_AT(index).used && SYNC_AT(index).owner == thread->id) {
            SYNC_AT(index).owner = 0;
            SYNC_AT(index).count = 0;
        }
    }
    /* The guest clock counts retired instructions, so a thread's work has to survive it: the
     * slot is cleared here and reused by the next thread_alloc, but time that had already
     * passed must not un-pass. */
    clock_detached_instructions += thread->ctx.instructions_run;
    fiber_release(thread);
    /* The thread's stack goes back to the guest heap, as Vita3K's ThreadState drops its stack Block when the thread
     * object dies. Only a DORMANT thread (ended or never started) has no code left that can run on the stack;
     * a non-dormant thread deleted by another path (sceKernelDeleteThread now refuses one with NOT_DORMANT, as Vita3K does)
     * keeps its block rather than risk a use-after-free. The guest's own stack is guest memory, separate from the host fiber stack released above. */
    if (thread->stack_owned && thread->stack_base != 0) {
        if (thread->state == GUEST_THREAD_DORMANT) {
            heap_free(thread->stack_base);
        }
        thread->stack_owned = 0;
        thread->stack_base = 0;
    }
    thread->used = 0;
    thread->state = GUEST_THREAD_DORMANT;
    if (running == thread) {
        SET_RUNNING(thread_none);
    }
}

void guest_thread_exit(s32 status) {
    GUEST_BKL_SCOPE;
    GuestThread* thread = running;
    if (thread == NULL) {
        return;
    }
    guest_time_spin_reset();
    thread->exit_status = status;
    thread->state = GUEST_THREAD_DORMANT;
    thread->wait_kind = GUEST_WAIT_NONE;
    /* Whoever waits for it must be woken. */
    guest_sync_signal_all(GUEST_WAIT_THREAD_END, thread->id);
    SET_RUNNING(thread_none);
    if (fibers_enabled) {
        /* Leave the fiber: the code below the exit call is not the guest's any more, and whoever
         * was waiting for this thread has to run. This does not return. */
        guest_thread_fiber_switch();
    }
}

void guest_thread_yield(void) {
    GUEST_BKL_SCOPE;
    guest_time_spin_reset();
    if (running != NULL && running->state == GUEST_THREAD_RUNNING) {
        running->state = GUEST_THREAD_READY;
    }
    if (fibers_enabled) {
        guest_thread_fiber_switch();
    }
}

int guest_threads_used(void) {
    GUEST_BKL_SCOPE;
    int count = 0;
    for (int index = 0; index < GUEST_THREAD_MAX; index++) {
        if (threads[index].used) count++;
    }
    return count;
}

u32 guest_thread_count(void) { return GUEST_THREAD_MAX; }

const GuestThread* guest_thread_at(u32 index) {
    return (index < GUEST_THREAD_MAX) ? &threads[index] : NULL;
}

const char* guest_wait_kind_name(GuestWaitKind kind) {
    switch (kind) {
    case GUEST_WAIT_SEMA:       return " wait: sema";
    case GUEST_WAIT_LWMUTEX:    return " wait: lw mutex";
    case GUEST_WAIT_LWCOND:     return " wait: lw cond";
    case GUEST_WAIT_MUTEX:      return " wait: mutex";
    case GUEST_WAIT_COND:       return " wait: cond";
    case GUEST_WAIT_THREAD_END: return " wait: thread end";
    case GUEST_WAIT_EVENTFLAG:  return " wait: event flag";
    case GUEST_WAIT_DELAY:      return " wait: delay";
    default:                    return "";
    }
}

const char* guest_thread_state_name(GuestThreadState state) {
    switch (state) {
    case GUEST_THREAD_DORMANT: return "dormant";
    case GUEST_THREAD_READY:   return "ready";
    case GUEST_THREAD_RUNNING: return "running";
    case GUEST_THREAD_WAITING: return "waiting";
    default:                   return "faulted";
    }
}

void guest_threads_stats(u32* created, u32* ended, u64* switches) {
    GUEST_BKL_SCOPE;
    u32 used = 0, finished = 0;
    u64 total = 0;
    for (int index = 0; index < GUEST_THREAD_MAX; index++) {
        if (!threads[index].used) {
            continue;
        }
        used++;
        total += threads[index].switches;
    }
    /* A thread that has run and is dormant has ended; the main thread is never counted as
     * one of the "created" ones because the runtime did not create it. */
    for (int index = 0; index < GUEST_THREAD_MAX; index++) {
        if (threads[index].used && index != 0 && threads[index].state == GUEST_THREAD_DORMANT &&
            threads[index].blocks_run != 0) {
            finished++;
        }
    }
    if (created != NULL) *created = used;
    if (ended != NULL) *ended = finished;
    if (switches != NULL) *switches = total;
}

/* The same count the clock is built from, so the number the summary reports and the number
 * time is made of cannot disagree (including the instructions of deleted threads). */
u64 guest_threads_total_instructions(void) { return clock_instructions(); }

int guest_threads_runnable(void) {
    GUEST_BKL_SCOPE;
    for (int index = 0; index < GUEST_THREAD_MAX; index++) {
        if (threads[index].used && (threads[index].state == GUEST_THREAD_READY ||
                                    threads[index].state == GUEST_THREAD_RUNNING)) {
            return 1;
        }
    }
    return 0;
}

/* Wake anything whose deadline has passed, then hand the CPU to the next thread that can
 * run, round robin. A sleeping thread is only "runnable" once its deadline passes, which is
 * what makes a poll loop (and a timeout) behave like the real thing. */
static void reacquire_partner(GuestThread* thread);
static void waiter_remove(GuestSyncObject* object, GuestThread* thread);
static void sync_trace(char op, GuestWaitKind kind, u32 key, u32 other);
static GuestSyncObject* sync_find(GuestWaitKind kind, u32 key);
GuestThread* guest_thread_schedule(void) {
    GUEST_BKL_SCOPE;
    const u64 now = guest_time_us();
    for (int index = 0; index < GUEST_THREAD_MAX; index++) {
        GuestThread* thread = &threads[index];
        if (!thread->used || thread->state != GUEST_THREAD_WAITING || thread->group != my_group) {
            continue;
        }
        if (thread->wait_kind == GUEST_WAIT_DELAY && thread->wait_deadline_us != 0 &&
            now >= thread->wait_deadline_us) {
            thread->wait_kind = GUEST_WAIT_NONE;
            thread->state = GUEST_THREAD_READY;
        } else if (thread->wait_deadline_us != 0 && now >= thread->wait_deadline_us) {
            /* A wait with a timeout that nothing satisfied: become runnable with the error
             * result the API documents. */
            if (thread->wait_kind == GUEST_WAIT_SEMA || thread->wait_kind == GUEST_WAIT_LWMUTEX ||
                thread->wait_kind == GUEST_WAIT_MUTEX || thread->wait_kind == GUEST_WAIT_LWCOND ||
                thread->wait_kind == GUEST_WAIT_COND || thread->wait_kind == GUEST_WAIT_THREAD_END) {
                thread->ctx.r[0] = thread->timeout_result;
                /* Leave the object's waiter list: a thread that stays queued after its timeout
                 * is later handed the mutex (or a signal) it is no longer waiting for, and the
                 * lock is then owned for ever by a thread that never asked for it. */
                GuestSyncObject* waited = sync_find(thread->wait_kind, thread->wait_key);
                {
                    const GuestThread* const was_running = running;
                    running = thread;      /* attribute the event to the thread that timed out */
                    sync_trace('T', thread->wait_kind, thread->wait_key, 0);
                    running = (GuestThread*)was_running;
                }
                if (waited != NULL) {
                    waiter_remove(waited, thread);
                }
                thread->wait_kind = GUEST_WAIT_NONE;
                thread->state = GUEST_THREAD_READY;
                apply_post_write(thread);
                reacquire_partner(thread);
            }
        }
    }

    const int start = (running == NULL) ? 0 : (int)(running - threads) + 1;
    for (int step = 0; step < GUEST_THREAD_MAX; step++) {
        GuestThread* thread = &threads[(start + step) % GUEST_THREAD_MAX];
        if (thread->used && thread->state == GUEST_THREAD_READY && thread->group == my_group) {
            if (running != NULL && running != thread && running->state == GUEST_THREAD_RUNNING) {
                running->state = GUEST_THREAD_READY;
            }
            if (g_threads_on) {
                __atomic_store_n(&groups[my_group].sched_count, groups[my_group].sched_count + 1, __ATOMIC_RELAXED);
                static int group1_logged;
                if (my_group == 1 && !group1_logged) {
                    group1_logged = 1;
                    fprintf(stderr, "threads: host thread %lu (w2048-grp1) runs guest thread %u \"%s\" (group 1) concurrently with the main runner\n",
                            (unsigned long)pthread_self(), thread->id, thread->name);
                }
            }
            thread->state = GUEST_THREAD_RUNNING;
            if (running != thread) {
                thread->switches++;
                guest_time_spin_reset();    /* another thread ran: not one loop any more */
            }
            SET_RUNNING(thread);
            guest_threads_idle_reset();
            tt_note_thread(running);
            return thread;
        }
    }
    /* Nothing is ready: if the current thread is still running, it keeps the CPU. */
    if (running != NULL && running->state == GUEST_THREAD_RUNNING) {
        if (g_threads_on) {
            __atomic_store_n(&groups[my_group].sched_count, groups[my_group].sched_count + 1, __ATOMIC_RELAXED);
        }
        guest_threads_idle_reset();
        tt_note_thread(running);
        return running;
    }
    tt_note_thread(NULL);
    return thread_none;
}

/* When nothing can run, the guest still asked for time to pass: someone is waiting on a
 * deadline, and only that deadline can make it runnable again.
 *
 * With the host clock that means sleeping the host until the soonest deadline (in small steps,
 * so an event could interrupt). With the work-based clock there is no host time to spend - the
 * clock only moves when the guest works, and no guest thread can work - so the time is *granted*
 * instead: the deadline is a fact about the guest's own timeline, and moving that timeline to it
 * is the deterministic reading of "the host slept and nothing happened". Steps are not needed,
 * because with every thread asleep nothing but the deadline can become runnable. */
int guest_threads_idle(void) {
    if (g_threads_on) {
        return idle_threaded();
    }
    guest_bkl_lock();
    u64 soonest = 0;
    const GuestThread* soonest_thread = NULL;
    for (int index = 0; index < GUEST_THREAD_MAX; index++) {
        const GuestThread* thread = &threads[index];
        if (!thread->used || thread->state != GUEST_THREAD_WAITING) {
            continue;
        }
        if (thread->wait_deadline_us == 0) {
            continue;                       /* waiting for an event, not for time */
        }
        if (soonest == 0 || thread->wait_deadline_us < soonest) {
            soonest = thread->wait_deadline_us;
            soonest_thread = thread;
        }
    }
    if (soonest == 0) {
        guest_bkl_unlock();
        return 0;
    }
    if (!realtime_clock && consecutive_idles >= 100000) {
        guest_bkl_unlock();
        return 0;
    }
    const u64 now = guest_time_us();
    u64 wait = soonest > now ? soonest - now : 0;
    if (!realtime_clock) {
        if (wait == 0) {
            guest_bkl_unlock();
            return 0;                       /* no clock can move: give up, as before */
        }
        clock_skipped_us += wait;
        consecutive_idles++;
        guest_bkl_unlock();
        return 1;
    }
    if (wait > 20000) {
        wait = 20000;                       /* in small steps, so an event can interrupt */
    }
    static int trace_idle = -1;
    if (trace_idle < 0) {
        trace_idle = getenv("W2048_TRACE_IDLE") != NULL;
    }
    if (trace_idle && wait >= 1000 && soonest_thread != NULL) {
        fprintf(stderr, "idle: sleeping %llu us for thread %u \"%s\" (%s key 0x%x, lr 0x%x, entry 0x%x)\n",
                (unsigned long long)wait, soonest_thread->id, soonest_thread->name,
                guest_wait_kind_name(soonest_thread->wait_kind), soonest_thread->wait_key,
                soonest_thread->ctx.r[14], soonest_thread->entry);
    }
    struct timespec pause;
    pause.tv_sec = (time_t)(wait / 1000000);
    pause.tv_nsec = (long)((wait % 1000000) * 1000);
    struct timespec t0, t1;
    const int tt_old = tt_push(soonest_thread != NULL && soonest_thread->tt_vblank ? TT_IDLE_VBLANK
                                                                                    : TT_IDLE_OTHER);
    /* W2048_PACE_SPIN_US=<n> (--pace-spin-us; default 0 = off, a plain sleep): sleep until n us before
     * the deadline, then spin on CLOCK_MONOTONIC with pause. The whole sleep stays an idle sleep for
     * the thread-time buckets. This is the only host-clock pacing wait (realtime_clock only; the
     * deterministic clock grants time above and never sleeps). docs/notes/frame-pacing.md. */
    static long pace_spin_us = -1;
    if (pace_spin_us < 0) {
        const char* const env = getenv("W2048_PACE_SPIN_US");
        pace_spin_us = (env != NULL && env[0] != '\0') ? strtol(env, NULL, 10) : 0;
        if (pace_spin_us < 0) {
            pace_spin_us = 0;
        }
    }
        /* The host sleeps with no lock held: another runner must be able to wake a thread meanwhile. */
    guest_bkl_unlock();
clock_gettime(CLOCK_MONOTONIC, &t0);
    if (pace_spin_us > 0) {
        const long long deadline_ns = (long long)t0.tv_sec * 1000000000LL + t0.tv_nsec + (long long)wait * 1000LL;
        if ((long long)wait > pace_spin_us) {
            const u64 sleep_us = wait - (u64)pace_spin_us;
            struct timespec shortened = { (time_t)(sleep_us / 1000000), (long)((sleep_us % 1000000) * 1000) };
            nanosleep(&shortened, NULL);
        }
        for (;;) {
            clock_gettime(CLOCK_MONOTONIC, &t1);
            if ((long long)t1.tv_sec * 1000000000LL + t1.tv_nsec >= deadline_ns) {
                break;
            }
#if defined(__x86_64__) || defined(__i386__)
            _mm_pause();
#elif defined(__aarch64__)
            __asm__ volatile("yield");
#endif
        }
    } else {
        nanosleep(&pause, NULL);
        clock_gettime(CLOCK_MONOTONIC, &t1);
    }
    tt_pop(tt_old);
    const double elapsed_ms = (double)(t1.tv_sec - t0.tv_sec) * 1000.0 + (double)(t1.tv_nsec - t0.tv_nsec) / 1000000.0;
    guest_bkl_lock();
    g_vblank_wait_ms += elapsed_ms;
    consecutive_idles++;
    guest_bkl_unlock();
    return 1;
}

/* The threaded form of guest_threads_idle: this runner has nothing to run now. It sleeps on its group's condvar until
 * a wake (or a start) of one of its threads, the earliest deadline of its threads, a stop request, or 50 ms
 * (so the window-close and stop tests in the dispatch loop run). Returns 1 to go round the dispatch loop again and
 * 0 for "no thread can run any more": a stop was asked for, or EVERY group is asleep with no deadline. Realtime clock only
 * (main.c refuses threads otherwise). */
static int idle_threaded(void) {
    RunnerGroup* const G = &groups[my_group];
    guest_bkl_lock();
    if (guest_threads_stop_requested() != NULL) {
        guest_bkl_unlock();
        return 0;
    }
    u64 soonest = 0;
    for (int index = 0; index < GUEST_THREAD_MAX; index++) {
        const GuestThread* thread = &threads[index];
        if (!thread->used || thread->group != my_group) {
            continue;
        }
        if (thread->state == GUEST_THREAD_READY) {
            guest_bkl_unlock();
            return 1;                       /* a wake slipped in between schedule and idle */
        }
        if (thread->state == GUEST_THREAD_WAITING && thread->wait_deadline_us != 0 &&
            (soonest == 0 || thread->wait_deadline_us < soonest)) {
            soonest = thread->wait_deadline_us;
        }
    }
    const u64 now = guest_time_us();
    if (soonest != 0 && soonest <= now) {
        guest_bkl_unlock();
        return 1;                           /* a deadline has passed: schedule() will expire it */
    }
    G->asleep = 1;
    G->no_deadline = (soonest == 0);
    if (soonest == 0) {
        int all = 1;
        for (int g = 0; g < GUEST_GROUP_COUNT; g++) {
            if (!(groups[g].asleep && groups[g].no_deadline)) {
                all = 0;
            }
        }
        if (all) {
            G->asleep = 0;
            G->no_deadline = 0;
            guest_bkl_unlock();
            return 0;
        }
    }
    const u64 gen = G->gen;
    u64 wait_us = soonest != 0 ? soonest - now : 50000;
    if (wait_us > 50000) {
        wait_us = 50000;
    }
    guest_bkl_unlock();
    struct timespec t0, abs;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    abs = t0;
    abs.tv_sec += (time_t)(wait_us / 1000000);
    abs.tv_nsec += (long)((wait_us % 1000000) * 1000);
    if (abs.tv_nsec >= 1000000000L) {
        abs.tv_sec++;
        abs.tv_nsec -= 1000000000L;
    }
    pthread_mutex_lock(&G->mu);
    while (G->gen == gen && guest_threads_stop_requested() == NULL) {
        if (pthread_cond_timedwait(&G->cv, &G->mu, &abs) != 0) {
            break;
        }
    }
    pthread_mutex_unlock(&G->mu);
    struct timespec t1;
    clock_gettime(CLOCK_MONOTONIC, &t1);
    guest_bkl_lock();
    G->asleep = 0;
    G->sleeps++;
    const u64 slept_ns = (u64)(t1.tv_sec - t0.tv_sec) * 1000000000ull + (u64)(t1.tv_nsec - t0.tv_nsec);
    G->sleep_ns += slept_ns;
    if (my_group == 0) {
        g_vblank_wait_ms += (double)slept_ns / 1e6;    /* the same figure the single-runner idle sleep reports */
    }
    guest_bkl_unlock();
    return 1;
}

/* ---- diagnostics for a threaded run: the dump and its watchdog ---------------------------------------------- */
void guest_threads_dump_all(FILE* out) {
    const int locked = guest_bkl_lock_timed(2000);
    fprintf(out, "[threads] ---- runner groups and guest threads%s ----\n",
            locked ? "" : " (BKL NOT acquired within 2 s: reading unlocked)");
    const GuestThread* const holder = bkl_holder;
    fprintf(out, "[threads] BKL holder: %s%s; gxm mutex %s\n", holder != NULL ? holder->name : "(none)",
            holder != NULL ? (holder->in_hle ? " (inside an HLE call)" : "") : "",
            __atomic_load_n(&gxm_lk.held, __ATOMIC_RELAXED) ? "held" : "free");
    for (int g = 0; g < GUEST_GROUP_COUNT; g++) {
        fprintf(out, "[threads] group %d: asleep=%d no_deadline=%d gen=%llu schedules=%llu sleeps=%llu (%.1f ms) kicks=%llu\n", g,
                groups[g].asleep, groups[g].no_deadline, (unsigned long long)groups[g].gen,
                (unsigned long long)groups[g].sched_count, (unsigned long long)groups[g].sleeps,
                (double)groups[g].sleep_ns / 1e6, (unsigned long long)groups[g].kicks);
    }
    const u64 now = guest_time_us();
    for (int index = 0; index < GUEST_THREAD_MAX; index++) {
        const GuestThread* t = &threads[index];
        if (!t->used) {
            continue;
        }
        fprintf(out, "[threads]   T%u \"%s\" group %u %s", t->id, t->name, (unsigned)t->group,
                guest_thread_state_name(t->state));
        if (t->state == GUEST_THREAD_WAITING) {
            fprintf(out, "%s key 0x%08x", guest_wait_kind_name(t->wait_kind), t->wait_key);
            if (t->wait_deadline_us != 0) {
                fprintf(out, " deadline in %lld us", (long long)t->wait_deadline_us - (long long)now);
            }
        }
        fprintf(out, " pc 0x%08x lr 0x%08x%s%s", t->ctx.r[15], t->ctx.r[14], t->in_hle ? " in_hle " : "",
                t->in_hle && t->ctx.hle_name != NULL ? t->ctx.hle_name : "");
        fprintf(out, " last:");
        for (u32 step = t->history_at > 3 ? t->history_at - 3 : 0; step < t->history_at; step++) {
            fprintf(out, " 0x%08x", (u32)t->history[step % 8]);
        }
        fprintf(out, "\n");
    }
    if (locked) {
        guest_bkl_unlock();
    }
    guest_sync_dump(out);
    fflush(out);
}

static unsigned watchdog_seconds;
static void* watchdog_main(void* arg) {
    (void)arg;
    pthread_setname_np(pthread_self(), "w2048-thrwd");
    u64 last_sum = ~0ull;
    u64 last_change = prof_now_ns();
    u64 last_dump = 0;
    for (;;) {
        struct timespec one = {1, 0};
        nanosleep(&one, NULL);
        const u64 sum = __atomic_load_n(&groups[0].sched_count, __ATOMIC_RELAXED) +
                        __atomic_load_n(&groups[1].sched_count, __ATOMIC_RELAXED) +
                        __atomic_load_n(&g_progress_extra, __ATOMIC_RELAXED);
        const u64 now = prof_now_ns();
        if (sum != last_sum) {
            last_sum = sum;
            last_change = now;
            continue;
        }
        if (now - last_change >= (u64)watchdog_seconds * 1000000000ull && now - last_dump >= (u64)watchdog_seconds * 1000000000ull) {
            last_dump = now;
            __atomic_fetch_add(&g_watchdog_dumps, 1, __ATOMIC_RELAXED);
            fprintf(stderr, "[threads] watchdog: no group has scheduled a guest thread for %.1f s (a detector is a hypothesis: "
                            "the dump below says what each thread is waiting on; the run is not stopped)\n",
                    (double)(now - last_change) / 1e9);
            guest_threads_dump_all(stderr);
        }
    }
    return NULL;
}

void guest_threads_start_watchdog(unsigned seconds) {
    watchdog_seconds = seconds != 0 ? seconds : 15;
    pthread_t t;
    if (pthread_create(&t, NULL, watchdog_main, NULL) == 0) {
        pthread_detach(t);
    }
}


/* ---- fatal-signal report (task-102) -------------------------------------------------------------------------------
 * Installed once, before the dispatchers run. On SIGSEGV/SIGBUS/SIGILL/SIGFPE/SIGABRT/SIGTRAP it writes, with write(2)
 * only (no stdio, no malloc, no locks), one block to stderr: the signal and fault address, the host thread, the guest
 * thread running on each runner group (pc, lr, sp, last blocks, HLE import it is inside), the BKL and gxm mutex
 * holders, and the host backtrace; then it hands the signal on and the process dies as it would have. It costs nothing
 * until a signal arrives: no hot path reads or writes anything for it.
 * SIGSEGV/SIGBUS: Vita3K's handler (mem.cpp) tracks dirty pages through SIGSEGV and replaces whatever is installed, so ours is
 * installed AFTER the renderer session exists, saves the previous action and calls it first; if it returns the fault was a
 * trap fault and the run goes on without a word. If that handler cannot resolve the fault it raises SIGTRAP, which lands here
 * as the report. With no previous handler (the plain build) the report is made directly. The handler runs on a per-host-thread
 * alternate stack (guest threads have their own host stacks: an overflow must not fault the handler too). */
#define CRASH_SIGS 6
static const int crash_sigs[CRASH_SIGS] = {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT, SIGTRAP};
static struct sigaction crash_old[CRASH_SIGS];
static int crash_installed, crash_chained_segv;
static int crash_busy;

typedef struct { char b[512]; size_t n; } CrashOut;
static void co_flush(CrashOut* o) {
    size_t off = 0;
    while (off < o->n) {
        const ssize_t w = write(STDERR_FILENO, o->b + off, o->n - off);
        if (w <= 0) {
            break;
        }
        off += (size_t)w;
    }
    o->n = 0;
}
static void co_str(CrashOut* o, const char* s) {
    for (; s != NULL && *s != '\0'; s++) {
        if (o->n == sizeof o->b) {
            co_flush(o);
        }
        o->b[o->n++] = *s;
    }
}
static void co_hex(CrashOut* o, u64 v, int digits) {
    char t[17];
    int n = 0;
    do {
        t[n++] = "0123456789abcdef"[v & 15];
        v >>= 4;
    } while (v != 0 && n < 16);
    co_str(o, "0x");
    for (int i = n; i < digits; i++) {
        co_str(o, "0");
    }
    while (n > 0) {
        char c[2] = {t[--n], 0};
        co_str(o, c);
    }
}
static void co_dec(CrashOut* o, u64 v) {
    char t[21];
    int n = 0;
    do {
        t[n++] = (char)('0' + v % 10);
        v /= 10;
    } while (v != 0);
    while (n > 0) {
        char c[2] = {t[--n], 0};
        co_str(o, c);
    }
}
static void co_thread(CrashOut* o, const GuestThread* t) {
    co_str(o, "    T"); co_dec(o, t->id); co_str(o, " \""); co_str(o, t->name); co_str(o, "\" group "); co_dec(o, t->group);
    co_str(o, " state "); co_str(o, guest_thread_state_name(t->state));
    co_str(o, "\n      pc "); co_hex(o, t->ctx.r[15], 8); co_str(o, " lr "); co_hex(o, t->ctx.r[14], 8);
    co_str(o, " sp "); co_hex(o, t->ctx.r[13], 8);
    if (t->in_hle) {
        co_str(o, " inside HLE "); co_str(o, t->ctx.hle_name != NULL ? t->ctx.hle_name : "?");
    }
    co_str(o, "\n      last blocks:");
    for (u32 step = t->history_at > 6 ? t->history_at - 6 : 0; step < t->history_at; step++) {
        co_str(o, " "); co_hex(o, (u32)t->history[step % 8], 8);
    }
    co_str(o, "\n");
}

static int crash_index(int sig) {
    for (int i = 0; i < CRASH_SIGS; i++) {
        if (crash_sigs[i] == sig) {
            return i;
        }
    }
    return -1;
}

static void crash_report(int sig, const siginfo_t* si) {
    CrashOut o;
    o.n = 0;
    co_str(&o, "\n[fatal] ==== signal "); co_dec(&o, (u64)sig); co_str(&o, " ("); co_str(&o, strsignal(sig));
    co_str(&o, ")");
    if (si != NULL && (sig == SIGSEGV || sig == SIGBUS || sig == SIGILL || sig == SIGFPE)) {
        co_str(&o, " fault address "); co_hex(&o, (u64)(uintptr_t)si->si_addr, 1);
    }
    co_str(&o, " on host thread group "); co_dec(&o, (u64)my_group);
    co_str(&o, running != NULL ? ", guest thread \"" : ", no guest thread (a host thread)");
    if (running != NULL) {
        co_str(&o, running->name); co_str(&o, "\"");
    }
    co_str(&o, " ====\n");
    const GuestThread* const holder = __atomic_load_n(&bkl_holder, __ATOMIC_RELAXED);
    co_str(&o, "[fatal] BKL "); co_str(&o, __atomic_load_n(&bkl_lk.held, __ATOMIC_RELAXED) ? "held" : "free");
    co_str(&o, ", holder "); co_str(&o, holder != NULL ? holder->name : "(none)");
    if (holder != NULL && holder->in_hle) {
        co_str(&o, " inside HLE "); co_str(&o, holder->ctx.hle_name != NULL ? holder->ctx.hle_name : "?");
    }
    co_str(&o, "; gxm mutex "); co_str(&o, __atomic_load_n(&gxm_lk.held, __ATOMIC_RELAXED) ? "held" : "free");
    co_str(&o, "; lock waits: contended "); co_dec(&o, g_lock_contended); co_str(&o, " yielded "); co_dec(&o, g_lock_yielded);
    co_str(&o, " over-1s "); co_dec(&o, g_lock_long_waits); co_str(&o, "\n");
    for (int g = 0; g < GUEST_GROUP_COUNT; g++) {
        co_str(&o, "[fatal] group "); co_dec(&o, (u64)g); co_str(&o, " running:\n");
        int any = 0;
        for (int index = 0; index < GUEST_THREAD_MAX; index++) {
            const GuestThread* t = &threads[index];
            if (t->used && t->group == g && (t->state == GUEST_THREAD_RUNNING || t == running)) {
                co_thread(&o, t);
                any = 1;
            }
        }
        if (!any) {
            co_str(&o, "    (no guest thread running: the group's runner was idle or in the scheduler)\n");
        }
    }
    co_str(&o, "[fatal] host backtrace of the faulting thread:\n");
    co_flush(&o);
    void* frames[48];
    const int count = backtrace(frames, 48);
    backtrace_symbols_fd(frames, count, STDERR_FILENO);
    co_str(&o, "[fatal] end of report (guest registers are those last stored in the thread's context, so a little stale)\n");
    co_flush(&o);
}

static void crash_handler(int sig, siginfo_t* si, void* uc) {
    const int index = crash_index(sig);
    if (index >= 0 && (sig == SIGSEGV || sig == SIGBUS) && crash_old[index].sa_handler != SIG_DFL &&
        crash_old[index].sa_handler != SIG_IGN) {
        /* Vita3K's dirty-page handler: it returns when the fault was a trap fault (run on), and raises SIGTRAP when not. */
        if (crash_old[index].sa_flags & SA_SIGINFO) {
            crash_old[index].sa_sigaction(sig, si, uc);
        } else {
            crash_old[index].sa_handler(sig);
        }
        return;
    }
    if (!__atomic_exchange_n(&crash_busy, 1, __ATOMIC_ACQ_REL)) {
        __atomic_fetch_add(&g_fatal_reports, 1, __ATOMIC_RELAXED);
        crash_report(sig, si);
    }
    /* Hand the signal on: a previous SIGTRAP handler (W2048_TRACE_TRAP's) gets it, else the default action. */
    if (index >= 0 && sig == SIGTRAP && crash_old[index].sa_handler != SIG_DFL && crash_old[index].sa_handler != SIG_IGN) {
        signal(sig, SIG_DFL);
        if (crash_old[index].sa_flags & SA_SIGINFO) {
            crash_old[index].sa_sigaction(sig, si, uc);
        } else {
            crash_old[index].sa_handler(sig);
        }
        return;
    }
    signal(sig, SIG_DFL);
    sigset_t unblock;
    sigemptyset(&unblock);
    sigaddset(&unblock, sig);
    pthread_sigmask(SIG_UNBLOCK, &unblock, NULL);
    if (si == NULL || si->si_code <= 0 || sig == SIGABRT || sig == SIGTRAP) {
        raise(sig);
    }
    /* a hardware fault returns and takes the same fault again, now with the default action */
}

/* Gives the calling host thread an alternate signal stack (one mapping, never freed: threads that matter live for the run). */
void guest_crash_thread_init(void) {
    stack_t ss;
    ss.ss_size = 64u * 1024u;
    ss.ss_flags = 0;
    ss.ss_sp = mmap(NULL, ss.ss_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (ss.ss_sp != MAP_FAILED) {
        sigaltstack(&ss, NULL);
    }
}

void guest_crash_install(void) {
    if (crash_installed) {
        return;
    }
    crash_installed = 1;
    void* warm[4];
    (void)backtrace(warm, 4);       /* loads libgcc now: backtrace() in the handler must not allocate */
    guest_crash_thread_init();
    for (int i = 0; i < CRASH_SIGS; i++) {
        struct sigaction sa;
        memset(&sa, 0, sizeof sa);
        sa.sa_sigaction = crash_handler;
        sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
        sigemptyset(&sa.sa_mask);
        if (sigaction(crash_sigs[i], &sa, &crash_old[i]) != 0) {
            memset(&crash_old[i], 0, sizeof crash_old[i]);
            crash_old[i].sa_handler = SIG_DFL;
        }
    }
    crash_chained_segv = crash_old[0].sa_handler != SIG_DFL && crash_old[0].sa_handler != SIG_IGN;
}

/* One line at exit, printed when runner groups were on or any counter is non-zero (so a cooperative, deterministic run's
 * output is unchanged). Zero everywhere is a healthy run. */
void guest_diag_summary(FILE* out) {
    if (!g_threads_on && g_lock_contended == 0 && g_watchdog_dumps == 0 && g_fatal_reports == 0) {
        return;
    }
    fprintf(out, "diagnostics     : lock contended %llu, spin yielded %llu, waited over 1 s %llu, watchdog dumps %llu, "
                 "fatal reports %llu (SIGSEGV chained to the renderer's handler: %s)\n",
            (unsigned long long)g_lock_contended, (unsigned long long)g_lock_yielded,
            (unsigned long long)g_lock_long_waits, (unsigned long long)g_watchdog_dumps,
            (unsigned long long)g_fatal_reports, crash_chained_segv ? "yes" : "no");
}

/* ----------------------------------------------------------- sync internals */

/* Room for at least `wanted` objects, a chunk at a time as the table fills. The table is host
 * memory only: nothing about it is visible to the guest, so growing it changes no guest-visible
 * value or ordering. Objects never move (see sync_chunks). The caller holds the BKL. */
static int sync_reserve(u32 wanted) {
    if (wanted <= sync_capacity) {
        return 1;
    }
    if (wanted > GUEST_SYNC_CAPACITY_LIMIT) {
        return 0;
    }
    /* The reported capacity still doubles (64, 128, 256 ...) as the realloc'ed table did, so the
     * run summary's "N of M slots" is unchanged; it is made of whole chunks, one allocation each,
     * none ever moved or freed. */
    u32 target = (sync_capacity != 0) ? sync_capacity : GUEST_SYNC_MAX;
    while (target < wanted) {
        target *= 2;
    }
    while (sync_capacity < target) {
        GuestSyncObject* chunk = calloc(SYNC_CHUNK, sizeof *chunk);
        if (chunk == NULL) {
            return 0;
        }
        sync_chunks[sync_capacity >> SYNC_CHUNK_SHIFT] = chunk;
        sync_capacity += SYNC_CHUNK;
    }
    return 1;
}

static GuestSyncObject* sync_find(GuestWaitKind kind, u32 key) {
    for (u32 index = 0; index < sync_capacity; index++) {
        if (SYNC_AT(index).used && SYNC_AT(index).kind == kind && SYNC_AT(index).key == key) {
            return &SYNC_AT(index);
        }
    }
    return NULL;
}

static GuestSyncObject* sync_alloc(GuestWaitKind kind, u32 key, const char* name, s32 count,
                                   s32 max) {
    GuestSyncObject* object = sync_find(kind, key);
    if (object != NULL) {
        return object;
    }
    u32 index = 0;
    while (index < sync_capacity && SYNC_AT(index).used) {
        index++;
    }
    if (!sync_reserve(index + 1)) {
        return NULL;
    }
    object = &SYNC_AT(index);
    memset(object, 0, sizeof *object);
    object->used = 1;
    object->kind = kind;
    object->key = key;
    object->count = count;
    object->max = max;
    if (name != NULL) {
        strncpy(object->name, name, GUEST_THREAD_NAME_MAX - 1);
    }
    return object;
}

u32 guest_sync_create(GuestWaitKind kind, u32 key, const char* name, s32 initial, s32 max) {
    GUEST_BKL_SCOPE;
    if (key == 0) {
        /* Semaphores, mutexes and event flags are named by an id the kernel hands out;
         * lightweight objects are named by the guest address of their work area, which is
         * never 0, so a zero key means "give me an id". */
        key = next_sema_id++;
    }
    if (sync_alloc(kind, key, name, initial, max) == NULL) {
        sync_create_failed++;
        if (sync_create_failed == 1) {
            /* Say it while it happens: the API's answer is an error code, and a guest that
             * stores it where it keeps the handle will pass it back to every later wait - which
             * looks like a guest retry loop, not like a table that ran out (ANOM-033). */
            fprintf(stderr, "sync: no room for another object (%u used); creates now answer "
                            "SCE_KERNEL_ERROR_NO_MEMORY\n", sync_capacity);
        }
        return 0;
    }
    sync_created++;
    return key;
}

u32 guest_sync_create_partner(GuestWaitKind kind, u32 key, const char* name, u32 partner) {
    GUEST_BKL_SCOPE;
    GuestSyncObject* object = sync_alloc(kind, key, name, 0, 0);
    if (object == NULL) {
        return 0;
    }
    object->partner = partner;
    object->partner_kind = GUEST_WAIT_LWMUTEX;
    return key;
}

u32 guest_sync_create_cond(u32 key, const char* name, u32 mutex_key) {
    GUEST_BKL_SCOPE;
    if (key == 0) {
        key = next_sema_id++;
    }
    GuestSyncObject* object = sync_alloc(GUEST_WAIT_COND, key, name, 0, 0);
    if (object == NULL) {
        return 0;
    }
    object->partner = mutex_key;
    object->partner_kind = GUEST_WAIT_MUTEX;
    return key;
}

u32 guest_sync_open_by_name(GuestWaitKind kind, const char* name) {
    GUEST_BKL_SCOPE;
    if (name == NULL) {
        return SCE_KERNEL_ERROR_ILLEGAL_ID;
    }
    for (u32 index = 0; index < sync_capacity; index++) {
        if (SYNC_AT(index).used && SYNC_AT(index).kind == kind &&
            strcmp(SYNC_AT(index).name, name) == 0) {
            return SYNC_AT(index).key;
        }
    }
    return SCE_KERNEL_ERROR_ILLEGAL_ID;
}

int guest_sync_set_bits(GuestWaitKind kind, u32 key, u32 bits, int set) {
    GUEST_BKL_SCOPE;
    GuestSyncObject* object = sync_find(kind, key);
    if (object == NULL) {
        return -1;
    }
    if (set) {
        object->bits |= bits;
    } else {
        object->bits &= ~bits;
    }
    object->count = (s32)object->bits;
    return 0;
}

void guest_sync_delete(GuestWaitKind kind, u32 key) {
    GUEST_BKL_SCOPE;
    GuestSyncObject* object = sync_find(kind, key);
    if (object != NULL) {
        object->used = 0;
        sync_deleted++;
    }
}

void guest_sync_report(FILE* out) {
    GUEST_BKL_SCOPE;
    static const char* const names[] = {"sema", "lw mutex", "lw cond", "mutex", "cond",
                                        "event flag"};
    u32 used = 0;
    u32 by_kind[6] = {0};
    for (u32 index = 0; index < sync_capacity; index++) {
        if (!SYNC_AT(index).used) {
            continue;
        }
        used++;
        switch (SYNC_AT(index).kind) {
        case GUEST_WAIT_SEMA:      by_kind[0]++; break;
        case GUEST_WAIT_LWMUTEX:   by_kind[1]++; break;
        case GUEST_WAIT_LWCOND:    by_kind[2]++; break;
        case GUEST_WAIT_MUTEX:     by_kind[3]++; break;
        case GUEST_WAIT_COND:      by_kind[4]++; break;
        case GUEST_WAIT_EVENTFLAG: by_kind[5]++; break;
        default: break;
        }
    }
    fprintf(out, "sync objects    : %u of %u slots used (%u created, %u failed, %u deleted)",
            used, sync_capacity, sync_created, sync_create_failed, sync_deleted);
    for (int kind = 0; kind < 6; kind++) {
        if (by_kind[kind] != 0) {
            fprintf(out, ", %u %s", by_kind[kind], names[kind]);
        }
    }
    fprintf(out, "\n");
}

int guest_sync_exists(GuestWaitKind kind, u32 key) {
    GUEST_BKL_SCOPE;
    return sync_find(kind, key) != NULL;
}

/* Who holds a lock, for the report: a blocked thread that names its lock and nobody names the
 * holder is half a deadlock report (GUARDRAILS 17). */
u32 guest_sync_owner(GuestWaitKind kind, u32 key) {
    GUEST_BKL_SCOPE;
    GuestSyncObject* object = sync_find(kind, key);
    return object != NULL ? object->owner : 0;
}

/* Where the current holder took the lock. A blocked thread that says "held by X" and X that says
 * "taken from 0x813492fc" is a deadlock report; without the second half it is a name. */
void guest_sync_note_owner_site(GuestWaitKind kind, u32 key, u32 site) {
    GUEST_BKL_SCOPE;
    GuestSyncObject* object = sync_find(kind, key);
    if (object != NULL && object->owner != 0) {
        object->owner_site = site;
    }
}

u32 guest_sync_owner_site(GuestWaitKind kind, u32 key) {
    GUEST_BKL_SCOPE;
    GuestSyncObject* object = sync_find(kind, key);
    return object != NULL ? object->owner_site : 0;
}

int guest_sync_info(GuestWaitKind kind, u32 key, s32* current, s32* max, u32* waiters) {
    GUEST_BKL_SCOPE;
    GuestSyncObject* object = sync_find(kind, key);
    if (object == NULL) {
        return -1;
    }
    if (current != NULL) *current = object->count;
    if (max != NULL) *max = object->max;
    if (waiters != NULL) {
        u32 count = 0;
        for (GuestThread* waiter = object->waiters; waiter != NULL; waiter = waiter->next_waiter) {
            count++;
        }
        *waiters = count;
    }
    return 0;
}

static void waiter_push(GuestSyncObject* object, GuestThread* thread) {
    thread->next_waiter = NULL;
    if (object->waiters == NULL) {
        object->waiters = thread;
        return;
    }
    GuestThread* tail = object->waiters;
    while (tail->next_waiter != NULL) {
        tail = tail->next_waiter;
    }
    tail->next_waiter = thread;
}

static void waiter_remove(GuestSyncObject* object, GuestThread* thread) {
    GuestThread** link = &object->waiters;
    while (*link != NULL) {
        if (*link == thread) {
            *link = thread->next_waiter;
            thread->next_waiter = NULL;
            return;
        }
        link = &(*link)->next_waiter;
    }
}

/* Put the current thread to sleep on an object (or on nothing, for a delay) and set the
 * result it will see when it is woken. Returns 1: the caller must not continue this thread. */
static int block_current_until(GuestWaitKind kind, u32 key, s32 count, u64 deadline_us,
                               u32 timeout_result) {
    GuestThread* thread = running;
    if (thread == NULL) {
        return 1;
    }
    guest_time_spin_reset();            /* a wait is not a poll: the loop has ended */
    GuestSyncObject* object = sync_find(kind, key);
    thread->wait_kind = kind;
    thread->wait_key = key;
    thread->wait_count = count;
    thread->success_result = 0;
    thread->timeout_result = timeout_result;
    thread->wait_deadline_us = deadline_us;
    thread->state = GUEST_THREAD_WAITING;
    thread->tt_vblank = (kind == GUEST_WAIT_DELAY) ? tt_vbl_next : 0;
    tt_vbl_next = 0;
    thread->ctx.r[0] = 0;                  /* the value it sees when the wait succeeds */
    sync_trace('B', kind, key, 0);
    if (object != NULL) {
        waiter_push(object, thread);
    }
    if (fibers_enabled) {
        /* The thread is WAITING from here: hand the host stack to whoever can run, and come back
         * to this line once this thread has been woken. */
        guest_thread_fiber_switch();
    }
    return 1;
}

static int block_current(GuestWaitKind kind, u32 key, s32 count, u32 timeout_us,
                         u32 timeout_result) {
    const u64 deadline = timeout_us != 0 ? guest_time_us() + timeout_us : 0;
    return block_current_until(kind, key, count, deadline, timeout_result);
}

int guest_thread_delay(u32 usec) {
    GUEST_BKL_SCOPE;
    return block_current(GUEST_WAIT_DELAY, 0, 0, usec, 0);
}

int guest_thread_delay_until(u64 deadline_us) {
    GUEST_BKL_SCOPE;
    return block_current_until(GUEST_WAIT_DELAY, 0, 0, deadline_us, 0);
}

int guest_thread_wait_end(GuestThread* target, u32 timeout_us) {
    GUEST_BKL_SCOPE;
    if (target == NULL) {
        return 0;
    }
    if (target->state == GUEST_THREAD_DORMANT) {
        return 0;                          /* already finished */
    }
    return block_current(GUEST_WAIT_THREAD_END, target->id, 0, timeout_us,
                         SCE_KERNEL_ERROR_WAIT_TIMEOUT);
}

/* A value the guest asked the runtime to write on its behalf once the wait is over: the
 * exit status of a thread it waited for, which is only known at that moment. */
static void apply_post_write(GuestThread* thread) {
    if (thread->post_write_address == 0) {
        return;
    }
    u32 value = 0;
    if (thread->post_write_thread != 0) {
        GuestThread* other = guest_thread_by_id(thread->post_write_thread);
        value = (other != NULL) ? (u32)other->exit_status : 0;
    }
    if ((u64)thread->post_write_address + sizeof value <= GUEST_MEMORY_SIZE) {
        memcpy(thread->ctx.mem + thread->post_write_address, &value, sizeof value);
    }
    thread->post_write_address = 0;
    thread->post_write_thread = 0;
}

void guest_thread_post_write(u32 address, u32 thread_id) {
    GUEST_BKL_SCOPE;
    if (running != NULL) {
        running->post_write_address = address;
        running->post_write_thread = thread_id;
    }
}

/* ------------------------------------------------------------ sync event ring
 * The last SYNC_RING events on any kernel sync object, kept in memory only (one struct write per
 * event, no I/O, no allocation) and printed by `guest_sync_dump` when the watchdog reports a stall.
 * Op: L acquired at once, B blocked, U unlock/signal, H ownership handed to a waiter, T a timed
 * wait expired, S a hand-off to a thread that was not waiting (an invariant violation). */
#define SYNC_RING 256
typedef struct { u64 us; u32 tid; u32 key; u32 other; char op; u8 kind; } SyncEvent;
static SyncEvent sync_ring[SYNC_RING];
static u32 sync_ring_at;

static void sync_trace(char op, GuestWaitKind kind, u32 key, u32 other) {
    SyncEvent* e = &sync_ring[sync_ring_at++ % SYNC_RING];
    e->us = guest_time_us();
    e->tid = running != NULL ? running->id : 0;
    e->key = key;
    e->other = other;
    e->op = op;
    e->kind = (u8)kind;
}

/* Every hand-off of a lock or a signal must go to a thread that is waiting on that very object.
 * One that is not (a timed-out waiter left in the queue was ANOM-055) leaves the lock owned for
 * ever, so the first few occurrences are reported on the console; the ring records all of them. */
static void sync_check_handoff(const GuestSyncObject* object, const GuestThread* waiter) {
    sync_trace('H', object->kind, object->key, waiter->id);
    if (waiter->state == GUEST_THREAD_WAITING && waiter->wait_kind == object->kind &&
        waiter->wait_key == object->key) {
        return;
    }
    sync_trace('S', object->kind, object->key, waiter->id);
    static int reported;
    if (reported++ < 3) {
        fprintf(stderr, "sync: hand-off of %s 0x%08x to thread %u \"%s\" which is not waiting on "
                        "it (state %d)\n", object->name, object->key, waiter->id, waiter->name,
                (int)waiter->state);
    }
}

static const GuestThread* thread_by_id(u32 id) {
    for (int index = 0; index < GUEST_THREAD_MAX; index++) {
        if (threads[index].used && threads[index].id == id) {
            return &threads[index];
        }
    }
    return NULL;
}

/* The stall report's detail: every lock that is held or has waiters (owner, where it was taken,
 * what the owner is doing now, its last blocks), each waiter with a STALE mark if it is not really
 * waiting there, then the tail of the event ring. Reads scheduler state without a lock, from the
 * watchdog thread, so a line can be momentarily stale - fine for a run that has stopped moving. */
void guest_sync_dump(FILE* out) {
    static const char* const kinds[] = {"-", "sema", "lwmutex", "lwcond", "mutex", "cond",
                                        "thread_end", "eventflag", "delay"};
    static const char* const states[] = {"dormant", "ready", "running", "waiting", "faulted"};
    /* From the watchdog thread: a stall may be a thread stuck while holding the BKL, so the dump waits
     * 2 s for it and, failing that, reads unlocked and says who holds it (a detector is a hypothesis,
     * GUARDRAILS 5/79; the lines can be momentarily stale). */
    const int locked = guest_bkl_lock_timed(2000);
    if (!locked) {
        const GuestThread* holder = bkl_holder;
        fprintf(out, "-- BKL not acquired within 2 s (held by guest thread %s); reading unlocked --\n",
                holder != NULL ? holder->name : "?");
    }
    fprintf(out, "-- sync objects with an owner or waiters --\n");
    for (u32 index = 0; index < sync_capacity; index++) {
        const GuestSyncObject* o = &SYNC_AT(index);
        if (!o->used || (o->owner == 0 && o->waiters == NULL)) {
            continue;
        }
        if (o->kind == GUEST_WAIT_SEMA && o->waiters == NULL) {
            continue;
        }
        fprintf(out, "%s 0x%08x \"%s\" count=%d", (int)o->kind < 9 ? kinds[o->kind] : "?", o->key,
                o->name, o->count);
        const GuestThread* owner = o->owner != 0 ? thread_by_id(o->owner) : NULL;
        if (o->owner != 0) {
            fprintf(out, " owner=%u \"%s\" taken_from=0x%08x", o->owner,
                    owner != NULL ? owner->name : "(exited)", o->owner_site);
        }
        fprintf(out, "\n");
        if (owner != NULL) {
            fprintf(out, "    owner is %s", (int)owner->state < 5 ? states[owner->state] : "?");
            if (owner->state == GUEST_THREAD_WAITING) {
                fprintf(out, " on %s 0x%08x%s", (int)owner->wait_kind < 9 ? kinds[owner->wait_kind] : "?",
                        owner->wait_key, owner->wait_key == o->key ? " (its own lock!)" : "");
            }
            fprintf(out, "; last blocks:");
            const u32 end = owner->history_at;
            for (u32 step = end > 4 ? end - 4 : 0; step < end; step++) {
                fprintf(out, " 0x%08x", (u32)owner->history[step % 8]);
            }
            fprintf(out, "\n");
        }
        for (const GuestThread* w = o->waiters; w != NULL; w = w->next_waiter) {
            const int live = w->state == GUEST_THREAD_WAITING && w->wait_kind == o->kind &&
                             w->wait_key == o->key;
            fprintf(out, "    waiter %u \"%s\" deadline_us=%llu%s\n", w->id, w->name,
                    (unsigned long long)w->wait_deadline_us,
                    live ? "" : "  STALE: not waiting on this object");
        }
    }
    fprintf(out, "-- last sync events (oldest first; L acquired, B blocked, U unlock/signal, "
                 "H handed over, T timed out, S bad hand-off) --\n");
    const u32 total = sync_ring_at < 64 ? sync_ring_at : 64;
    for (u32 step = sync_ring_at - total; step < sync_ring_at; step++) {
        const SyncEvent* e = &sync_ring[step % SYNC_RING];
        const GuestThread* t = thread_by_id(e->tid);
        fprintf(out, "  %10llu us  %c %-7s 0x%08x thread %u \"%s\"", (unsigned long long)e->us,
                e->op, e->kind < 9 ? kinds[e->kind] : "?", e->key, e->tid,
                t != NULL ? t->name : "?");
        if (e->other != 0) fprintf(out, " other=0x%x", e->other);
        fprintf(out, "\n");
    }
    if (locked) {
        guest_bkl_unlock();
    }
}

/* A condition wait released its partner mutex, and the thread takes it back before it runs
 * again. Doing it here - on the waker's side - is what a cooperative block needs: the code after
 * the wait in the HLE handler has already run by the time this happens (GUARDRAILS 12). */
static void reacquire_partner(GuestThread* thread) {
    if (thread->reacquire_key == 0) {
        return;
    }
    const u32 key = thread->reacquire_key;
    const GuestWaitKind kind = thread->reacquire_kind;
    thread->reacquire_key = 0;
    GuestSyncObject* mutex = sync_find(kind, key);
    if (mutex == NULL) {
        return;
    }
    if (mutex->owner == 0 || mutex->owner == thread->id) {
        mutex->owner = thread->id;
        mutex->count = 1;
        return;
    }
    /* Someone else holds it: the thread waits for the mutex as any other lock would. */
    thread->wait_kind = kind;
    thread->wait_key = key;
    thread->wait_count = 1;
    thread->success_result = 0;
    thread->timeout_result = SCE_KERNEL_ERROR_WAIT_TIMEOUT;
    thread->wait_deadline_us = 0;
    thread->state = GUEST_THREAD_WAITING;
    thread->ctx.r[0] = 0;
    thread->next_waiter = NULL;
    waiter_push(mutex, thread);
}

/* Wake a waiter that has got what it wanted. */
static void wake(GuestThread* thread) {
    if (thread == NULL) {
        return;
    }
    guest_time_spin_reset();            /* the object changed under the run: not a spin */
    if (running != NULL && running != thread && running->group == thread->group) {
        /* signal-grace rule in main.c (D71 workaround, ANOM-092). Same group only: a wake across groups needs
         * no grace, the target runs at once on its own host thread. */
        running->woke_other = 1;
    }
    if (g_pipe_on) pipe_event("WAKE", running, thread, thread->wait_kind, thread->wait_key);
    thread->wait_kind = GUEST_WAIT_NONE;
    thread->wait_deadline_us = 0;
    thread->state = GUEST_THREAD_READY;
    thread->ctx.r[0] = thread->success_result;
    thread->next_waiter = NULL;
    apply_post_write(thread);
    reacquire_partner(thread);
    if (g_threads_on) {
        group_kick(thread->group);      /* it may belong to a runner that is asleep (another host thread) */
    }
}

int guest_sync_wait(GuestWaitKind kind, u32 key, s32 count, u32 timeout_us) {
    GUEST_BKL_SCOPE;
    GuestSyncObject* object = sync_find(kind, key);
    if (object == NULL) {
        return -1;
    }
    const u32 self = running != NULL ? running->id : 0;

    switch (kind) {
    case GUEST_WAIT_SEMA:
        if (object->count >= count) {
            object->count -= count;
            return 0;
        }
        return block_current(kind, key, count, timeout_us, SCE_KERNEL_ERROR_WAIT_TIMEOUT);
    case GUEST_WAIT_LWMUTEX:
    case GUEST_WAIT_MUTEX:
        if (object->owner == 0 || object->owner == self) {
            object->owner = self;
            object->count += count;
            sync_trace('L', kind, key, 0);
            if (g_pipe_on) pipe_event("LOCK", running, NULL, kind, key);
            return 0;
        }
        if (g_pipe_on) pipe_event("LOCKBLK", running, NULL, kind, key);
        return block_current(kind, key, count, timeout_us, SCE_KERNEL_ERROR_WAIT_TIMEOUT);
    case GUEST_WAIT_LWCOND:
    case GUEST_WAIT_COND: {
        /* The caller holds the mutex; waiting releases it and re-acquires it on the way
         * out, which is the whole point of a condition variable. */
        GuestSyncObject* mutex = sync_find(object->partner_kind, object->partner);
        if (mutex != NULL && mutex->owner == self) {
            mutex->count = 0;
            mutex->owner = 0;
            GuestSyncObject* other = mutex;
            /* Hand the mutex to the next thread waiting on it, if any. */
            if (other->waiters != NULL) {
                GuestThread* waiter = other->waiters;
                sync_check_handoff(other, waiter);
                waiter_remove(other, waiter);
                other->owner = waiter->id;
                other->count = waiter->wait_count;
                wake(waiter);
            }
        }
        if (running != NULL) {
            running->reacquire_key = object->partner;
            running->reacquire_kind = object->partner_kind;
        }
        if (g_pipe_on) pipe_event("CONDWAIT", running, NULL, kind, key);
        return block_current(kind, key, count, timeout_us, SCE_KERNEL_ERROR_WAIT_TIMEOUT);
    }
    default:
        return -1;
    }
}

int guest_sync_try_lock(GuestWaitKind kind, u32 key, s32 count) {
    GUEST_BKL_SCOPE;
    GuestSyncObject* object = sync_find(kind, key);
    if (object == NULL) {
        return -1;
    }
    const u32 self = running != NULL ? running->id : 0;
    if (object->owner == 0 || object->owner == self) {
        object->owner = self;
        object->count += count;
        return 0;
    }
    return SCE_KERNEL_ERROR_WAIT_TIMEOUT;  /* the nearest documented "already locked" */
}

int guest_sync_signal(GuestWaitKind kind, u32 key, s32 count) {
    GUEST_BKL_SCOPE;
    GuestSyncObject* object = sync_find(kind, key);
    if (object == NULL) {
        return -1;
    }

    if (kind == GUEST_WAIT_LWMUTEX || kind == GUEST_WAIT_MUTEX) {
        const u32 self = running != NULL ? running->id : 0;
        if (object->owner != self) {
            return 0x800281A2u;            /* SCE_KERNEL_ERROR_WAIT_DELETE_MUTEX: wrong owner */
        }
        object->count -= count;
        sync_trace('U', kind, key, 0);
        if (g_pipe_on) pipe_event("UNLOCK", running, NULL, kind, key);
        if (object->count <= 0) {
            object->count = 0;
            object->owner = 0;
            if (object->waiters != NULL) {
                GuestThread* waiter = object->waiters;
                sync_check_handoff(object, waiter);
                waiter_remove(object, waiter);
                object->owner = waiter->id;
                object->count = waiter->wait_count;
                wake(waiter);
            }
        }
        return 0;
    }

    if (g_pipe_on) pipe_event(kind == GUEST_WAIT_LWCOND || kind == GUEST_WAIT_COND ? "SIGNAL" : "POST",
                              running, object->waiters, kind, key);
    /* A semaphore: count resources up to `max`, and let waiters take them in FIFO order. */
    if (object->max != 0 && object->count + count > object->max) {
        return SCE_KERNEL_ERROR_SEMA_OVF;
    }
    object->count += count;
    while (object->waiters != NULL && object->count >= object->waiters->wait_count) {
        GuestThread* waiter = object->waiters;
        waiter_remove(object, waiter);
        object->count -= waiter->wait_count;
        wake(waiter);
    }
    return 0;
}

int guest_sync_signal_all(GuestWaitKind kind, u32 key) {
    GUEST_BKL_SCOPE;
    if (kind == GUEST_WAIT_THREAD_END) {
        /* Waking everyone waiting for a thread to end. There is no object for this one:
         * the thread being waited for is the key. */
        for (int index = 0; index < GUEST_THREAD_MAX; index++) {
            GuestThread* thread = &threads[index];
            if (thread->used && thread->state == GUEST_THREAD_WAITING &&
                thread->wait_kind == GUEST_WAIT_THREAD_END && thread->wait_key == key) {
                thread->ctx.r[0] = 0;
                wake(thread);
            }
        }
        return 0;
    }
    GuestSyncObject* object = sync_find(kind, key);
    if (object == NULL) {
        return -1;
    }
    while (object->waiters != NULL) {
        GuestThread* waiter = object->waiters;
        waiter_remove(object, waiter);
        if (kind == GUEST_WAIT_SEMA) {
            if (object->count < waiter->wait_count) {
                waiter_push(object, waiter);
                break;
            }
            object->count -= waiter->wait_count;
        }
        if (kind == GUEST_WAIT_LWMUTEX || kind == GUEST_WAIT_MUTEX) {
            if (object->owner != 0) {
                waiter_push(object, waiter);
                break;
            }
            sync_check_handoff(object, waiter);
            object->owner = waiter->id;
            object->count = waiter->wait_count;
        }
        wake(waiter);
    }
    return 0;
}

/* Signal one specific waiter, which is what sceKernelSignalLwCondTo does. */
int guest_sync_signal_to(GuestWaitKind kind, u32 key, u32 thread_id) {
    GUEST_BKL_SCOPE;
    GuestSyncObject* object = sync_find(kind, key);
    if (object == NULL) {
        return -1;
    }
    for (GuestThread* waiter = object->waiters; waiter != NULL; waiter = waiter->next_waiter) {
        if (waiter->id != thread_id) {
            continue;
        }
        GuestSyncObject* mutex = sync_find(GUEST_WAIT_LWMUTEX, object->partner);
        if (mutex != NULL) {
            if (mutex->owner != 0) {
                return 1;                  /* it will get the mutex when it is free */
            }
            mutex->owner = waiter->id;
            mutex->count = waiter->wait_count;
        }
        waiter_remove(object, waiter);
        wake(waiter);
        return 0;
    }
    return -1;
}

/* ------------------------------------------------- W2048_TRACE_THREAD_TIME (task 15) */
/* Host monotonic time per guest thread and per bucket. The clock is read at the bracket points only:
 * HLE entry and exit (main.c), the renderer calls (gxm_live.c), the idle sleep, and the end of
 * guest_thread_schedule (the thread switch). "Current row" is the guest thread that owns the host
 * CPU now; every event first credits the time since the last event to that row's current bucket.
 * A fiber that blocks inside an HLE call keeps its bucket (kernel/sync) until it is switched back
 * in, so the pop that ends the HLE call credits the wait to the right place. */
#define TT_ROWS 96
typedef struct {
    u32 id;
    char name[32];
    int slot;
    int bucket;
    u64 acc[TT_BUCKETS];        /* ns, since the start */
    u64 ivl_mark[TT_BUCKETS];   /* acc at the last tt_interval */
    u64 fr_mark[TT_BUCKETS];    /* acc at the last tt_frame */
} TtRow;

int g_tt_on;
/* The async submit thread's pacing tracker calls tt_frame / tt_interval while the guest thread keeps
 * calling tt_push / tt_pop (only when W2048_TRACE_THREAD_TIME is on, so the lock costs nothing otherwise). */
static pthread_mutex_t tt_mu = PTHREAD_MUTEX_INITIALIZER;
u64 g_tt_cnt[TTC_COUNTERS];
static u64 tt_pcount[TT_BUCKETS];                   /* pushes (HLE calls, submits, frame callbacks) per bucket */
static u64 tt_pcount_ivl[TT_BUCKETS], tt_cnt_ivl[TTC_COUNTERS];
static const char* const tt_cnt_names[TTC_COUNTERS] = {"spin_sample", "time_us", "fn_dispatch", "schedule"};
static TtRow tt_rows[TT_ROWS];
static int tt_nrows;
static int tt_cur;
static u64 tt_last_ns, tt_start_ns, tt_end_ns;
static u64 tt_gacc[TT_BUCKETS], tt_g_ivl[TT_BUCKETS], tt_g_fr[TT_BUCKETS];
static unsigned tt_ivl_frames, tt_total_frames;
static double tt_cpu0_proc, tt_cpu0_thread;
static const char* const tt_names[TT_BUCKETS] = {
    "guest", "gxm", "submit", "frame_cb", "ngs", "io", "sync", "other", "idle_vbl", "idle_oth"};

static u64 tt_now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (u64)t.tv_sec * 1000000000ull + (u64)t.tv_nsec;
}

static double tt_cpu_s(clockid_t id) {
    struct timespec t;
    clock_gettime(id, &t);
    return (double)t.tv_sec + (double)t.tv_nsec * 1e-9;
}

static int tt_new_row(const GuestThread* th) {
    if (tt_nrows >= TT_ROWS) {
        return tt_cur;                  /* out of rows: keep crediting the current one */
    }
    TtRow* const r = &tt_rows[tt_nrows];
    memset(r, 0, sizeof *r);
    r->slot = th ? (int)(th - threads) : -1;
    r->id = th ? th->id : 0;
    snprintf(r->name, sizeof r->name, "%s", th ? th->name : "(none)");
    r->bucket = TT_GUEST;
    return tt_nrows++;
}

static u32 pipe_base = 0x816ae290u;     /* the render context (DAT_816ae290); key offsets +0x20 +0x30 +0x50 +0x60 */
static int pipe_all;                    /* W2048_TRACE_PIPE=all: every lwmutex/lwcond/sema key (to verify the hand-off) */

void tt_init(void) {
    const char* const pv = getenv("W2048_TRACE_PIPE");
    if (pv != NULL && pv[0] != '\0' && !(pv[0] == '0' && pv[1] == '\0')) {
        g_pipe_on = 1;
        if (strcmp(pv, "all") == 0) pipe_all = 1;
        else if (pv[0] == '0' && pv[1] == 'x') pipe_base = (u32)strtoul(pv, NULL, 16);
    }
    const char* const v = getenv("W2048_TRACE_THREAD_TIME");
    if (v == NULL || v[0] == '\0' || (v[0] == '0' && v[1] == '\0')) {
        return;
    }
    g_tt_on = (v[0] == '2' && v[1] == '\0') ? 2 : 1;   /* 2: also a [tt-stamp] line for every frame */
    tt_cur = tt_new_row(NULL);
    tt_start_ns = tt_last_ns = tt_now_ns();
    tt_cpu0_proc = tt_cpu_s(CLOCK_PROCESS_CPUTIME_ID);
    tt_cpu0_thread = tt_cpu_s(CLOCK_THREAD_CPUTIME_ID);
}

static void tt_flush(void) {
    const u64 now = tt_now_ns();
    TtRow* const r = &tt_rows[tt_cur];
    const u64 d = now - tt_last_ns;
    r->acc[r->bucket] += d;
    tt_gacc[r->bucket] += d;
    tt_last_ns = now;
    tt_end_ns = now;
}

int tt_push_slow(int bucket) {
    pthread_mutex_lock(&tt_mu);
    tt_flush();
    TtRow* const r = &tt_rows[tt_cur];
    const int old = r->bucket;
    r->bucket = bucket;
    tt_pcount[bucket]++;
    pthread_mutex_unlock(&tt_mu);
    return old;
}

void tt_pop_slow(int old) {
    pthread_mutex_lock(&tt_mu);
    tt_flush();
    tt_rows[tt_cur].bucket = old;
    pthread_mutex_unlock(&tt_mu);
}

void tt_note_thread(const GuestThread* th) {
    if (!g_tt_on) {
        return;
    }
    pthread_mutex_lock(&tt_mu);
    tt_flush();
    g_tt_cnt[TTC_SCHED]++;
    const int slot = th ? (int)(th - threads) : -1;
    const u32 id = th ? th->id : 0;
    for (int i = tt_nrows - 1; i >= 0; i--) {
        if (tt_rows[i].slot == slot && tt_rows[i].id == id) {
            tt_cur = i;
            pthread_mutex_unlock(&tt_mu);
            return;
        }
    }
    tt_cur = tt_new_row(th);
    pthread_mutex_unlock(&tt_mu);
}

/* Cumulative non-idle host ns of a thread's row (guest + gxm + submit + frame_cb + ngs + io + sync + other).
 * Caller holds tt_mu and has flushed. -1 when W2048_TRACE_THREAD_TIME is off or the row is unknown. */
static long long tt_cum_locked(const GuestThread* th) {
    if (!g_tt_on || th == NULL) return -1;
    const int slot = (int)(th - threads);
    for (int i = tt_nrows - 1; i >= 0; i--) {
        if (tt_rows[i].slot == slot && tt_rows[i].id == th->id) {
            u64 v = 0;
            for (int b = 0; b < TT_IDLE_VBLANK; b++) v += tt_rows[i].acc[b];
            return (long long)v;
        }
    }
    return -1;
}

static void pipe_event(const char* ev, const GuestThread* actor, const GuestThread* target,
                       GuestWaitKind kind, u32 key) {
    if (!pipe_all) {
        const u32 o = key - pipe_base;
        if (key < pipe_base || (o != 0x20 && o != 0x30 && o != 0x50 && o != 0x60)) return;
    } else if (kind != GUEST_WAIT_LWMUTEX && kind != GUEST_WAIT_LWCOND) {
        return;
    }
    pthread_mutex_lock(&tt_mu);
    long long ac = -1, tc = -1;
    u64 now;
    if (g_tt_on) { tt_flush(); now = tt_last_ns; } else { now = tt_now_ns(); }
    ac = tt_cum_locked(actor);
    tc = tt_cum_locked(target);
    fprintf(stderr, "[pipe] %llu %s %d 0x%08x actor=%s acum=%lld target=%s tcum=%lld lr=0x%08x\n", (unsigned long long)now, ev,
            (int)kind, key, actor != NULL ? actor->name : "-", ac, target != NULL ? target->name : "-", tc,
            actor != NULL ? (u32)actor->ctx.r[14] : 0u);
    pthread_mutex_unlock(&tt_mu);
}

/* Per-frame cumulative non-idle ns of every row (tt_mu held, after tt_flush). */
static void pipe_frame_locked(unsigned frame) {
    char buf[2048];
    size_t len = (size_t)snprintf(buf, sizeof buf, "[pipe] %llu FRAME %u", (unsigned long long)tt_last_ns, frame);
    for (int i = 0; i < tt_nrows && len < sizeof buf - 80; i++) {
        u64 v = 0;
        for (int b = 0; b < TT_IDLE_VBLANK; b++) v += tt_rows[i].acc[b];
        if (v == 0) continue;
        len += (size_t)snprintf(buf + len, sizeof buf - len, " %s#%u=%llu", tt_rows[i].name, tt_rows[i].id, (unsigned long long)v);
    }
    fprintf(stderr, "%s\n", buf);
}

/* Per-frame delta in ms for a bucket array: cur - mark. */
static double tt_ms(u64 cur, u64 mark) { return (double)(cur - mark) / 1e6; }

static size_t tt_frame_locked(unsigned frame, double total_ms, int slow, char* buf, size_t n) {
    if (!g_tt_on) {
        return 0;
    }
    tt_flush();
    if (g_pipe_on) pipe_frame_locked(frame);
    double d[TT_BUCKETS];
    for (int b = 0; b < TT_BUCKETS; b++) {
        d[b] = tt_ms(tt_gacc[b], tt_g_fr[b]);
        tt_g_fr[b] = tt_gacc[b];
        tt_g_ivl[b] += 0;               /* interval sums come from tt_gacc - interval mark */
    }
    tt_ivl_frames++;
    tt_total_frames++;
    /* The three rows with the most non-idle time this frame. */
    int top[3] = {-1, -1, -1};
    double topv[3] = {0, 0, 0};
    for (int i = 0; i < tt_nrows; i++) {
        double v = 0;
        for (int b = 0; b < TT_IDLE_VBLANK; b++) v += tt_ms(tt_rows[i].acc[b], tt_rows[i].fr_mark[b]);
        for (int k = 0; k < 3; k++) {
            if (v > topv[k]) {
                for (int j = 2; j > k; j--) { top[j] = top[j - 1]; topv[j] = topv[j - 1]; }
                top[k] = i; topv[k] = v;
                break;
            }
        }
    }
    size_t len = 0;
    if (slow && buf != NULL && n > 0) {
        len = (size_t)snprintf(buf, n, "[thread-time] frame %u: %.1f ms |", frame, total_ms);
        for (int b = 0; b < TT_BUCKETS && len < n; b++) {
            len += (size_t)snprintf(buf + len, n - len, " %s: %.1f%s", tt_names[b], d[b],
                                    b + 1 < TT_BUCKETS ? "," : "");
        }
        len += (size_t)snprintf(buf + len, n - len, " | threads:");
        for (int k = 0; k < 3 && top[k] >= 0 && len < n; k++) {
            len += (size_t)snprintf(buf + len, n - len, " %s=%.1f", tt_rows[top[k]].name, topv[k]);
        }
        /* CLOCK_MONOTONIC at the end of the frame, to line the frame up with perf (-k CLOCK_MONOTONIC) */
        if (len < n) len += (size_t)snprintf(buf + len, n - len, " | t=%.6f", (double)tt_now_ns() / 1e9);
        if (len < n) len += (size_t)snprintf(buf + len, n - len, "\n");
        if (len >= n) len = n - 1;
    } else if (g_tt_on == 2 && buf != NULL && n > 0) {
        len = (size_t)snprintf(buf, n, "[tt-stamp] frame %u: %.1f ms | t=%.6f\n", frame, total_ms, (double)tt_now_ns() / 1e9);
    }
    for (int i = 0; i < tt_nrows; i++) {
        memcpy(tt_rows[i].fr_mark, tt_rows[i].acc, sizeof tt_rows[i].acc);
    }
    return len;
}

static size_t tt_interval_locked(char* buf, size_t n) {
    if (!g_tt_on || buf == NULL || n == 0 || tt_ivl_frames == 0) {
        return 0;
    }
    tt_flush();
    const double fr = (double)tt_ivl_frames;
    size_t len = (size_t)snprintf(buf, n, "[thread-time] frame %u: %u frames, ms/frame:", tt_total_frames,
                                  tt_ivl_frames);
    for (int b = 0; b < TT_BUCKETS && len < n; b++) {
        len += (size_t)snprintf(buf + len, n - len, " %s %.2f%s", tt_names[b],
                                tt_ms(tt_gacc[b], tt_g_ivl[b]) / fr, b + 1 < TT_BUCKETS ? "," : "");
    }
    if (len < n) len += (size_t)snprintf(buf + len, n - len, "\n");
    for (int i = 0; i < tt_nrows && len < n; i++) {
        double tot = 0;
        for (int b = 0; b < TT_BUCKETS; b++) tot += tt_ms(tt_rows[i].acc[b], tt_rows[i].ivl_mark[b]);
        if (tot / fr >= 0.05) {
            len += (size_t)snprintf(buf + len, n - len, "[thread-time]   %s(%u):", tt_rows[i].name,
                                    tt_rows[i].id);
            for (int b = 0; b < TT_BUCKETS && len < n; b++) {
                len += (size_t)snprintf(buf + len, n - len, " %s %.2f", tt_names[b],
                                        tt_ms(tt_rows[i].acc[b], tt_rows[i].ivl_mark[b]) / fr);
            }
            if (len < n) len += (size_t)snprintf(buf + len, n - len, "\n");
        }
    }
    if (len < n) {
        len += (size_t)snprintf(buf + len, n - len, "[thread-time]   calls/frame:");
        for (int b = 0; b < TT_IDLE_VBLANK && len < n; b++) {
            len += (size_t)snprintf(buf + len, n - len, " %s %.0f", tt_names[b], (double)(tt_pcount[b] - tt_pcount_ivl[b]) / fr);
        }
        for (int c = 0; c < TTC_COUNTERS && len < n; c++) {
            len += (size_t)snprintf(buf + len, n - len, " %s %.0f", tt_cnt_names[c], (double)(g_tt_cnt[c] - tt_cnt_ivl[c]) / fr);
        }
        if (len < n) len += (size_t)snprintf(buf + len, n - len, "\n");
    }
    if (len >= n) len = n - 1;
    memcpy(tt_pcount_ivl, tt_pcount, sizeof tt_pcount);
    memcpy(tt_cnt_ivl, g_tt_cnt, sizeof g_tt_cnt);
    for (int b = 0; b < TT_BUCKETS; b++) tt_g_ivl[b] = tt_gacc[b];
    for (int i = 0; i < tt_nrows; i++) memcpy(tt_rows[i].ivl_mark, tt_rows[i].acc, sizeof tt_rows[i].acc);
    tt_ivl_frames = 0;
    return len;
}

size_t tt_frame(unsigned frame, double total_ms, int slow, char* buf, size_t n) {
    pthread_mutex_lock(&tt_mu);
    const size_t r = tt_frame_locked(frame, total_ms, slow, buf, n);
    pthread_mutex_unlock(&tt_mu);
    return r;
}

size_t tt_interval(char* buf, size_t n) {
    pthread_mutex_lock(&tt_mu);
    const size_t r = tt_interval_locked(buf, n);
    pthread_mutex_unlock(&tt_mu);
    return r;
}

void tt_report_exit(FILE* out) {
    if (!g_tt_on) {
        return;
    }
    tt_flush();
    const double wall = (double)(tt_end_ns - tt_start_ns) / 1e9;
    double sum = 0, idle = 0;
    for (int b = 0; b < TT_BUCKETS; b++) {
        sum += (double)tt_gacc[b] / 1e9;
        if (b >= TT_IDLE_VBLANK) idle += (double)tt_gacc[b] / 1e9;
    }
    fprintf(out, "thread-time: %u frames, wall %.3f s, bucket sum %.3f s (idle sleep %.3f s)\n",
            tt_total_frames, wall, sum, idle);
    fprintf(out, "thread-time: total s:");
    for (int b = 0; b < TT_BUCKETS; b++) fprintf(out, " %s %.3f", tt_names[b], (double)tt_gacc[b] / 1e9);
    fprintf(out, "\n");
    for (int i = 0; i < tt_nrows; i++) {
        double tot = 0;
        for (int b = 0; b < TT_BUCKETS; b++) tot += (double)tt_rows[i].acc[b] / 1e9;
        if (tot < 0.01) continue;
        fprintf(out, "thread-time:   %s(%u) %.3f s:", tt_rows[i].name, tt_rows[i].id, tot);
        for (int b = 0; b < TT_BUCKETS; b++) fprintf(out, " %s %.3f", tt_names[b], (double)tt_rows[i].acc[b] / 1e9);
        fprintf(out, "\n");
    }
    fprintf(out, "thread-time: counts:");
    for (int b = 0; b < TT_IDLE_VBLANK; b++) fprintf(out, " %s %llu", tt_names[b], (unsigned long long)tt_pcount[b]);
    for (int c = 0; c < TTC_COUNTERS; c++) fprintf(out, " %s %llu", tt_cnt_names[c], (unsigned long long)g_tt_cnt[c]);
    fprintf(out, "\n");
    const double cpu_proc = tt_cpu_s(CLOCK_PROCESS_CPUTIME_ID) - tt_cpu0_proc;
    const double cpu_main = tt_cpu_s(CLOCK_THREAD_CPUTIME_ID) - tt_cpu0_thread;
    fprintf(out, "thread-time: cpu check: process cpu %.3f s, main host thread cpu %.3f s, non-idle buckets %.3f s, "
                 "non-idle - main cpu = %.3f s (%.1f%% of wall)\n",
            cpu_proc, cpu_main, sum - idle, (sum - idle) - cpu_main, wall > 0 ? 100.0 * ((sum - idle) - cpu_main) / wall : 0.0);
}
