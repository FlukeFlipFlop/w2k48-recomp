// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

/* Guest threads and the objects they synchronise on.
 *
 * The translated game is compiled code, so "a thread" is not a CPU context: it is a
 * GuestCtx (registers, flags, PC) plus the flat memory region every thread shares. This
 * layer is a cooperative scheduler over those contexts, running on one host thread, with a
 * time slice so that a guest thread that never blocks cannot starve the others.
 *
 * Two consequences worth knowing before reading the code:
 *
 *   - the *only* place a thread can switch or block is an import the HLE layer answers
 *     (the driver intercepts them between blocks), so there is no "asynchronous" switch to
 *     reason about - a switch happens in the dispatcher, between blocks, never inside one;
 *   - time is virtual. By default it is derived deterministically from the guest's own retired
 *     instructions (4 ns per IR instruction: the engine's 60 Hz frame budget, from
 *     docs/notes/performance.md's ~240k blocks per presented frame), so two runs of the same build
 *     produce the same time and vblank sequence; `guest_time_set_realtime_vblank` puts the
 *     host's CLOCK_MONOTONIC back behind the `--realtime-vblank` flag. The vblank counter is
 *     what the engine's pacing callback waits on, so it is derived from the same clock, and a
 *     wait that cannot be paid for with guest work is paid for by granting virtual time when
 *     every thread is asleep (guest_threads_idle), never by sleeping the host.
 *
 * Deliberately not modelled yet: priorities (the scheduler is round robin), CPU affinity,
 * suspension by callback, and event flags beyond a count.
 */
#ifndef THREAD_H
#define THREAD_H

#include <stdio.h>
#include <ucontext.h>

#include "guest.h"

/* The address a thread's LR is set to when it is started, so that the entry function
 * returning is something the scheduler can see (a thread ending) rather than a jump into
 * address space that holds nothing. It is not a valid guest address. */
#define GUEST_THREAD_EXIT_ADDRESS 0xFFFFFFF0u

/* Kernel error codes, read out of the SDK's kernel/error.h rather than invented - a game
 * that checks them is checking these values. */
#define SCE_KERNEL_ERROR_WAIT_TIMEOUT 0x80028005u
#define SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID 0x80028021u
#define SCE_KERNEL_ERROR_ILLEGAL_THREAD_ID 0x80028022u
#define SCE_KERNEL_ERROR_NOT_DORMANT 0x80028028u
#define SCE_KERNEL_ERROR_SEMA_OVF 0x80028103u
#define SCE_KERNEL_ERROR_ILLEGAL_SIZE 0x8002000Bu
#define SCE_KERNEL_ERROR_NO_MEMORY 0x8002710Bu
/* The kernel's "no such object" code is SCE_KERNEL_ERROR_INVALID_UID; an id that names
 * nothing is what the game sees when it waits on something this runtime never created. */
#define SCE_KERNEL_ERROR_ILLEGAL_ID 0x80024501u

#define GUEST_THREAD_MAX 32
#define GUEST_THREAD_NAME_MAX 32
#define GUEST_SYNC_MAX 64   /* the sync table's *initial* size; it grows (thread.c sync_reserve) */

typedef enum {
    GUEST_THREAD_DORMANT,       /* created but not started, or finished */
    GUEST_THREAD_READY,
    GUEST_THREAD_RUNNING,
    GUEST_THREAD_WAITING,       /* blocked on an object, a delay, or another thread */
    GUEST_THREAD_FAULTED,
} GuestThreadState;

/* What a waiting thread is waiting for. */
typedef enum {
    GUEST_WAIT_NONE,
    GUEST_WAIT_SEMA,
    GUEST_WAIT_LWMUTEX,
    GUEST_WAIT_LWCOND,
    GUEST_WAIT_MUTEX,
    GUEST_WAIT_COND,
    GUEST_WAIT_THREAD_END,
    GUEST_WAIT_EVENTFLAG,
    GUEST_WAIT_DELAY,           /* a sleep: no object, just a deadline */
} GuestWaitKind;

typedef struct GuestThread {
    GuestCtx ctx;
    u32 id;
    char name[GUEST_THREAD_NAME_MAX];
    int used;
    GuestThreadState state;
    u32 entry;                  /* the guest function the thread starts in */
    u32 stack_base;             /* the lowest address of its stack */
    u32 stack_size;
    /* Where the thread continues when it is next scheduled. It is a *location*, not an
     * address: dynarmic identifies a block by PC plus the instruction set, IT state and
     * floating-point control bits, so a u32 here would drop the Thumb bit and resume every
     * switched-out thread in ARM state. */
    u64 resume_location;

    GuestWaitKind wait_kind;
    u32 wait_key;               /* the object key it is blocked on */
    s32 wait_count;             /* how much of it it wants */
    u64 wait_deadline_us;       /* 0 = no deadline */
    u32 timeout_result;         /* r0 when the deadline passes */
    u32 success_result;         /* r0 when the object is acquired */
    u32 reacquire_key;          /* mutex to take back after a cond wait */
    GuestWaitKind reacquire_kind;   /* which table that key lives in: lw or heavyweight */
    struct GuestThread* next_waiter;

    /* The thread's own last few blocks, so a diagnostic can say what *it* was doing rather
     * than what the run as a whole was doing. */
    u64 history[8];
    u32 history_at;

    int in_hle;                 /* 1 when executing synchronous host HLE / renderer code */
    int tt_vblank;              /* W2048_TRACE_THREAD_TIME: this thread's DELAY wait is a vblank wait */

    s32 exit_status;
    u64 blocks_run;
    u64 switches;
    /* Set by wake() on the thread that was running when it moved another thread to ready; the
     * dispatcher's signal-grace rule (main.c, a workaround for docs/DECISIONS.md D71) reads and clears it. */
    u8 woke_other;
    /* Runner group (D71 option B): 0 = the main host thread's cooperative scheduler, 1 = the render thread's own
     * host thread (W2048_THREADS=rt). Set when the thread is created; only that group's runner schedules it. */
    u8 group;
    /* A value the guest asked to have written when this thread wakes up - the exit status
     * an end-wait is handed is only known when the other thread actually ends. */
    u32 post_write_address;
    u32 post_write_thread;
    /* sceKernelExitDeleteThread: the slot is reclaimed once the thread has ended (reaped by the next thread_alloc,
     * so a waiter that wakes can still read the exit status). ANOM-067: the table filled at the 11th track load. */
    u8 delete_on_exit;
    /* stack_base is a heap_alloc block this thread owns: guest_thread_delete returns it (ANOM-068). Set by whoever
     * allocated it; main/foreign stacks are never owned. */
    u8 stack_owned;

    /* A host stack for this thread, so a guest call chain emitted as C calls can block inside an
     * import and resume inside that chain instead of unwinding to the dispatcher. Allocated on
     * the thread's first run and zero unless guest_threads_enable_fibers() was called. */
    ucontext_t host_uctx;
    void* fiber_mapping;        /* the whole mapping, guard page included */
    size_t fiber_mapping_size;
    void* fiber_stack;          /* its usable part, which uc_stack points at */
    size_t fiber_stack_size;
} GuestThread;

/* ---------------------------------------------------------------- scheduler */

void guest_threads_init(u8* memory);
GuestThread* guest_thread_current(void);
/* The module's TLS initialisation image, as the SELF's module info declares it
 * (`tls_start`, `tls_filesz`, `tls_memsz`): every guest thread's thread pointer - TPIDRURO, read
 * by `mrc p15,0,rX,c13,c0,3` - points at a block of `area_size` bytes that starts as this image.
 * The loader calls this once, after the image is in place. */
void guest_threads_set_tls(u32 init_address, u32 init_size, u32 area_size);
/* The thread a kernel starts at the module's entry point. */
GuestThread* guest_thread_create_main(u32 entry, u32 stack_top);
GuestThread* guest_thread_create(u32 entry, u32 stack_size, const char* name);
GuestThread* guest_thread_by_id(u32 id);
int guest_thread_start(GuestThread* thread, u32 arg_size, u32 arg_block);
/* For a thread started by the runtime itself - a registered callback - whose entry takes one
 * argument rather than the kernel's (size, pointer) pair. */
int guest_thread_start_with_arg(GuestThread* thread, u32 argument);
void guest_thread_exit(s32 status);            /* never returns inside the guest */
void guest_thread_delete(GuestThread* thread);

/* The scheduler's decision for the next step of the run. Returns NULL when nothing can run
 * (every thread dormant, blocked or faulted), which the driver reports as a stop reason. */
GuestThread* guest_thread_schedule(void);

/* Host fibers. With a runner installed, each guest thread gets its own host stack and a blocking
 * import (anything that reaches block_current, plus guest_thread_yield) switches to the next
 * runnable thread with swapcontext; when that thread is woken, it resumes *inside* the HLE call it
 * blocked in. A call chain emitted as C calls therefore survives a wait.
 *
 * Called from the scheduler, guest_thread_fiber_switch() runs threads until nothing can run at
 * all; called from a fiber, it swaps to the next runnable thread and returns when this one is
 * woken. With no runner installed - the default, and what the block-by-block dispatcher uses -
 * every one of these is a no-op and nothing else changes. */
void guest_threads_enable_fibers(void (*thread_runner)(GuestThread*));
void guest_thread_fiber_switch(void);
/* When nothing can run, sleep the *host* until the earliest guest deadline and try again.
 * Returns 0 when there is nothing left to wait for, which is the run's end. */
int guest_threads_idle(void);

/* W2048_TRACE_THREAD_TIME=1: host monotonic time per guest thread and bucket (task 15). The
 * accounting is taken at the existing bracket points only (HLE entry/exit, thread switch,
 * idle sleep, the renderer calls in gxm_live.c), never per block. Off: `g_tt_on` is 0 and the
 * inline wrappers cost one predictable branch. */
enum {
    TT_GUEST = 0,   /* translated code plus dispatcher / scheduler overhead */
    TT_GXM,         /* SceGxm / SceDisplay HLE, excluding the two renderer buckets below */
    TT_SUBMIT,      /* w2048_live_submit: renderer record submission */
    TT_FRAME,       /* w2048_live_frame_telem: input + flush + present */
    TT_NGS,         /* SceNgs / SceAudio* / SceAudiodec* */
    TT_IO,          /* SceFios2 / SceIofilemgr */
    TT_SYNC,        /* SceLibKernel / SceThreadmgr */
    TT_OTHER,       /* every other HLE library */
    TT_IDLE_VBLANK, /* host sleep while every thread waits and the soonest is a vblank wait */
    TT_IDLE_OTHER,  /* host sleep for any other deadline */
    TT_BUCKETS
};
extern int g_tt_on;
void tt_init(void);                          /* reads W2048_TRACE_THREAD_TIME once */
int tt_push_slow(int bucket);
void tt_pop_slow(int old);
void tt_note_thread(const GuestThread* running);
size_t tt_frame(unsigned frame, double total_ms, int slow, char* buf, size_t n);
size_t tt_interval(char* buf, size_t n);
void tt_report_exit(FILE* out);
enum { TTC_SPIN = 0, TTC_TIMEUS, TTC_DISPATCH, TTC_SCHED, TTC_COUNTERS };
extern u64 g_tt_cnt[TTC_COUNTERS];           /* event counts: spin_sample calls, guest_time_us reads, fn dispatches, schedules */
static inline void tt_count(int which) { if (g_tt_on) g_tt_cnt[which]++; }
static inline int tt_push(int bucket) { return g_tt_on ? tt_push_slow(bucket) : 0; }
static inline void tt_pop(int old) { if (g_tt_on) tt_pop_slow(old); }
void guest_thread_yield(void);                 /* end this thread's slice */
int guest_threads_runnable(void);
int guest_threads_used(void);
/* Reporting: the run's summary asks how many threads there are, how they ended up, and how
 * much work each of them got through. */
u32 guest_thread_count(void);
const GuestThread* guest_thread_at(u32 index);
const char* guest_thread_state_name(GuestThreadState state);
const char* guest_wait_kind_name(GuestWaitKind kind);
void guest_threads_stats(u32* created, u32* ended, u64* switches);
u64 guest_threads_total_instructions(void);
/* The sync-object table as the run left it, and how many creates it refused: a table that
 * filled up shows here rather than as a guest retry loop on a stored NO_MEMORY value. */
void guest_sync_report(FILE* out);

/* ------------------------------------------------------------------ clock */

/* Guest-visible time: deterministic by default, from the guest's retired instructions (see
 * thread.c for the rate and why); the host's CLOCK_MONOTONIC when `--realtime-vblank` is on. */
u64 guest_time_us(void);                       /* microseconds since the run started */
u32 guest_vblank_count(void);
void guest_vblank_wait(void);                  /* blocking form: yields until the next one */
void guest_vblank_wait_until(u32 vcount);      /* block until the counter reaches vcount */
void guest_vblank_advance(void);               /* the immediate form used by default */
void guest_time_set_realtime_vblank(int on);   /* 1 = pace against the host's real clock */
int guest_time_is_realtime(void);              /* 1 when running against the host's real clock */
void guest_clock_pause(void);                  /* pause guest host-clock during harness socket waits */
void guest_clock_resume(void);                 /* resume guest host-clock */

void guest_set_target_fps(u32 fps);
u32 guest_get_target_fps(void);
u32 guest_get_vblank_us(void);
double guest_take_vblank_wait_ms(void);

/* Fast-forwarding a user-space busy-wait (thread.c says how and why). A HLE clock getter calls
 * `guest_time_note_poll` with its caller's return address before it reads the time; a thread
 * that repeats one poll from one site without doing work in between is granted the moment it is
 * waiting for. `guest_time_note_work` ends a streak for real work that is not guest
 * instructions - a GXM scene, say - and `..._reset` for anything else that means "not a loop".
 * `..._stats` reports the grants for the run's summary. */
void guest_time_note_poll(u32 site);
void guest_time_note_work(void);
void guest_time_spin_reset(void);
void guest_time_spin_stats(u64* polls, u64* grants, u64* granted_us);

/* ------------------------------------------------------------- sync objects */

/* Lightweight mutexes and condition variables are keyed by the work area the API hands the
 * guest, so there is no second namespace to keep in step; semaphores are keyed by an id the
 * runtime hands out. */
u32 guest_sync_create(GuestWaitKind kind, u32 key, const char* name, s32 initial, s32 max);
/* A condition variable is created against the mutex it releases while it waits. */
u32 guest_sync_create_partner(GuestWaitKind kind, u32 key, const char* name, u32 partner);
/* A heavyweight condition variable releases a heavyweight mutex, which lives in another table
 * than a lightweight one, so the pair carries the kind of its partner. */
u32 guest_sync_create_cond(u32 key, const char* name, u32 mutex_key);
/* SceKernelOpenSema names a semaphore the program itself created, so it is a lookup. */
u32 guest_sync_open_by_name(GuestWaitKind kind, const char* name);
/* Event flags hold bits rather than a count. */
int guest_sync_set_bits(GuestWaitKind kind, u32 key, u32 bits, int set);
void guest_sync_delete(GuestWaitKind kind, u32 key);
int guest_sync_exists(GuestWaitKind kind, u32 key);
/* The thread id that holds a lock, or 0 when it is free or the object does not exist, and the
 * caller's link register from the call that took it. */
u32 guest_sync_owner(GuestWaitKind kind, u32 key);
void guest_sync_note_owner_site(GuestWaitKind kind, u32 key, u32 site);
u32 guest_sync_owner_site(GuestWaitKind kind, u32 key);
/* Returns 0 when the thread has the resource and 1 when it blocked instead. A blocked
 * thread's result register is already set, because it does not run again until it is woken. */
int guest_sync_wait(GuestWaitKind kind, u32 key, s32 count, u32 timeout_us);
int guest_sync_signal(GuestWaitKind kind, u32 key, s32 count);
int guest_sync_signal_all(GuestWaitKind kind, u32 key);
int guest_sync_signal_to(GuestWaitKind kind, u32 key, u32 thread_id);
int guest_sync_try_lock(GuestWaitKind kind, u32 key, s32 count);
/* Wait for another thread to finish, or for a delay to pass. */
int guest_thread_wait_end(GuestThread* target, u32 timeout_us);
void guest_thread_post_write(u32 address, u32 thread_id);
int guest_thread_delay(u32 usec);
int guest_thread_delay_until(u64 deadline_us);
/* Counters filled in for the *GetInfo imports the game calls. */
/* The stall report's sync detail (owners, waiters, recent events); see thread.c. */
void guest_sync_dump(FILE* out);
int guest_sync_info(GuestWaitKind kind, u32 key, s32* current, s32* max, u32* waiters);


/* ------------------------------------------------------- locks (D71, thread safety)
 *
 * Still ONE runner today, so every lock below is uncontended; they exist so that a second host
 * thread (the render thread, docs/DECISIONS.md D71 option B) can call the same code. Rules, in full in
 * docs/notes/recompiler-runtime.md "Thread safety (D71)":
 *
 *   - Lock order (outer to inner): BKL, then the gxm mutex, then an allocator lock (heap, memory
 *     blocks, mspace). Never take an outer lock while holding an inner one.
 *   - Neither the BKL nor the gxm mutex is ever held while guest code runs or while the host thread
 *     waits (sleep, renderer barrier, display gate). A function that does either calls
 *     guest_lock_release_all() first and guest_lock_reacquire() after.
 *   - Both are re-entrant per host thread (a depth count), so an HLE handler that holds the BKL
 *     can call thread.c's own self-locking entry points. The depth is what release_all saves.
 */
void guest_bkl_lock(void);
void guest_bkl_unlock(void);
void guest_gxm_lock(void);
void guest_gxm_unlock(void);
/* Drop every lock this host thread holds (gxm first, then the BKL) and return a token for
 * guest_lock_reacquire, which takes them again in the same order. 0 when nothing was held. */
u32 guest_lock_release_all(void);
void guest_lock_reacquire(u32 token);
/* For a diagnostic thread (the watchdog): the BKL with a timeout in ms. Returns 1 when it holds
 * the lock (release with guest_bkl_unlock) and 0 on timeout (read unlocked, the run is stuck). */
int guest_bkl_lock_timed(unsigned ms);
/* The guest thread that most recently became current on any host thread: what a watchdog on
 * another host thread means by "the running thread". guest_thread_current() is per host thread. */
GuestThread* guest_thread_current_any(void);
static inline void guest_bkl_scope_end(int* unused) { (void)unused; guest_bkl_unlock(); }
/* `GUEST_BKL_SCOPE;` as the first statement of a function holds the BKL until it returns. */
#define GUEST_BKL_SCOPE \
    int guest_bkl_scope_ __attribute__((cleanup(guest_bkl_scope_end), unused)) = (guest_bkl_lock(), 0)

/* ------------------------------------------------------ runner groups (D71 option B, step 4a)
 *
 * W2048_THREADS=rt (main.c decides, and refuses with a message when the run cannot take it) runs the
 * guest thread named "Graphics::RenderThread" as group 1 on a second host thread; every other guest
 * thread is group 0 on the main host thread. Off (the default), every function below is a no-op or
 * answers "group 0, not threaded", and the scheduler is exactly what it was. Notes:
 * docs/notes/recompiler-runtime.md "Thread safety (D71)", "Runner groups".
 *
 *   - guest_thread_schedule() picks and expires deadlines only for the calling host thread's group.
 *   - A wake (or start) of a thread in a sleeping group bumps that group's generation counter and
 *     signals its condvar; a runner with nothing runnable sleeps on it until woken or until the
 *     earliest deadline of its group (guest_threads_idle), never on a busy loop. The decision to
 *     sleep and the generation it sleeps against are taken under the BKL, so a wake cannot be lost.
 *   - "No thread can run" (guest_threads_idle() == 0) means every group is asleep with no deadline.
 */
#define GUEST_GROUP_COUNT 2
#define GUEST_RT_THREAD_NAME "Graphics::RenderThread"
extern int g_threads_on;                       /* 1 when runner groups are active (decided once, before the guest runs) */
void guest_threads_enable_groups(void);        /* call once after guest_threads_init, before any guest thread is created */
void guest_threads_set_runner(int group);      /* the calling host thread becomes group `group`'s runner */
int guest_threads_runner_group(void);          /* the calling host thread's group (0 for any other host thread) */
/* A runner that ends for a reason other than the run ending asks every other runner to stop too; the
 * reason is what the main runner reports. Safe from any host thread, no lock needed. */
void guest_threads_request_stop(const char* reason);
const char* guest_threads_stop_requested(void);   /* NULL while nobody has asked */
/* A diagnostic report of all groups and guest threads (group, state, wait kind and key, the BKL holder);
 * prints only. The watchdog calls it when no group has scheduled anything for `seconds`. */
void guest_threads_dump_all(FILE* out);
void guest_threads_start_watchdog(unsigned seconds);
/* Always-on error instrumentation (task-102; docs/notes/recompiler-runtime.md "Error reports"). guest_crash_install: fatal-signal
 * report, chaining to a previously installed SIGSEGV handler (call it after the renderer session exists); guest_crash_thread_init
 * gives the calling host thread an alternate signal stack; guest_diag_summary prints the one-line counters when they matter. */
void guest_crash_install(void);
void guest_crash_thread_init(void);
void guest_diag_summary(FILE* out);
void guest_threads_progress_note(void);        /* a host wait ended: counts as progress for the watchdog */

/* ------------------------------------------------- BKL hold-time profile (W2048_TRACE_BKL=1)
 * Per HLE family (library) and per import: how long the BKL was held from the moment this host thread
 * took it until it dropped it (a hold is cut at guest_lock_release_all, so a renderer wait is never
 * counted as a hold), how long the taker waited for it, and how many calls each group made. Off: one
 * predictable branch at the HLE entry. */
extern int g_bkl_prof_on;
void guest_bkl_prof_init(void);
void guest_bkl_prof_tag(const char* family, const char* name);   /* the next outermost BKL hold belongs to this import */
void guest_bkl_prof_count(const char* family, const char* name); /* a call that takes no lock (per group count only) */
void guest_bkl_prof_report(FILE* out);

#endif
