// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

/* The guest clock's test. It runs on the host, against the real thread.c, without the game -
 * which matters here because the property being tested (two runs of one build see the same
 * time) is invisible in a single run, and because the frame loop that *exercises* the clock is
 * currently behind the loader hang (PLAN.md step 4).
 *
 * The cases are the ones the deterministic clock has to get right:
 *
 *   1. time is the guest's own retired instructions at the documented rate (3.75 ns each), and
 *      nothing else - the same instruction count must give the same microsecond, twice;
 *   2. the vblank counter follows that clock, including the tick boundary the engine's pacing
 *      callback spins on;
 *   3. a wait that cannot be paid for with guest work is paid for with *granted* virtual time,
 *      exactly the amount asked for, so a run with every thread asleep still makes progress -
 *      and makes the same progress every time;
 *   4. deleting a thread cannot move the clock backwards (time that has passed must not
 *      un-pass), so deadlines and the vblank counter stay monotonic;
 *   5. `--realtime-vblank` puts the host clock back, and only then does time move with no guest
 *      work being done at all;
 *   6. a user-space busy-wait - the same clock read from the same call site, with no work in
 *      between - is granted the vblank boundary it is waiting for, and is *only* granted once
 *      the loop is unambiguous (DECISIONS D31);
 *   7. a streak ends at the things that make a loop something other than a spin: another call
 *      site, another thread, real guest work, or a wait;
 *   8. a grant never lands past the deadline another thread is waiting for, so fast-forwarding
 *      can only make a sleeper wake *sooner* than it asked for by the polling overhead, never
 *      later;
 *   9. host fibers: a blocking HLE call made three C frames deep yields to another guest thread
 *      and resumes inside that call, with the C locals of every frame intact - the property an
 *      emitted call chain depends on, and the one the block-by-block dispatcher cannot provide.
 *
 * Run it with `make test`. */
#include <assert.h>
#include <stdio.h>
#include <sys/mman.h>
#include <time.h>

#include "guest.h"
#include "thread.h"

/* The rate thread.c documents: one IR instruction is 3.75 ns, so 800 instructions are 3 us.
 * Written out here as an independent statement of the contract, so changing the constant has to
 * be a change to this test too. */
#define INSTRUCTIONS_PER_3US 800u

/* One 60 Hz tick, the number of consecutive polls thread.c requires before it believes a loop
 * is a spin, and how far one grant moves the clock. All three are written out here as an
 * independent statement of the contract, for the same reason as the rate above. */
#define VBLANK_US 16667u
#define SPIN_POLLS 32u
#define SPIN_STEP_US 1000u

static u8* region;
/* The instructions the clock is expected to be made of: every thread that is still alive plus
 * every thread that has been deleted. Kept by hand, so the test states the expectation itself
 * instead of asking the code under test what it should be. */
static u64 accounted;

static void retire(GuestThread* thread, u64 instructions) {
    thread->ctx.instructions_run += instructions;
    accounted += instructions;
}

static u64 expected_us(u64 instructions) { return instructions * 3u / 800u; }

/* 9. host fibers. The chain below is what an emitted call chain looks like: plain C calls with an
 * import answered in the middle. Without fibers the wait could only be served by unwinding to the
 * dispatcher, which destroys the chain; with them the thread's own host stack is swapped out and
 * later swapped back, so `local` is still there and chain_c returns into chain_b as if the wait had
 * taken no time. The runner is what the emitted code would be. */
static GuestThread* fiber_main_thread;
static GuestThread* fiber_worker_thread;
static u32 fiber_sema;
static int fiber_resumed_local;          /* written after the wait, inside chain_c */
static int fiber_worker_signalled;
static int fiber_main_result;

static int fiber_chain_c(int seed) {
    const int local = seed + 7;          /* a C local on the host stack, live across the yield */
    /* No deadline: only the worker can make this return. It returns 1 both when the thread
     * blocked and when the fiber resumed - the two are the same statement here. */
    assert(guest_sync_wait(GUEST_WAIT_SEMA, fiber_sema, 1, 0) == 1);
    assert(guest_thread_current() == fiber_main_thread);
    fiber_resumed_local = local;
    return local;
}

static int fiber_chain_b(int seed) {
    const int from_c = fiber_chain_c(seed + 1);
    return from_c + 1;
}

static int fiber_chain_a(int seed) {
    const int from_b = fiber_chain_b(seed + 1);   /* seed 40 -> 41 -> 42, local 49 */
    return from_b + 1;
}

static void fiber_worker_chain(int depth) {
    if (depth == 0) {
        fiber_worker_signalled = 1;
        assert(guest_sync_signal(GUEST_WAIT_SEMA, fiber_sema, 1) == 0);
        return;
    }
    fiber_worker_chain(depth - 1);
}

/* 10. The two other ways out of a fiber, each with a fresh scheduler because each needs a
 *     different set of runnable threads:

 *     (a) a delay with nothing else runnable - the only thread is swapped back to itself after
 *         the clock is granted the sleep, which is the `next == from` path;
 *     (b) waiting for a thread that ends - the waiter is resumed by the exiting thread's own
 *         guest_thread_exit, inside the C call that blocked. */
static GuestThread* fiber_exit_target;
static int fiber_delay_local;
static int fiber_exit_wait_local;

/* 11. Many switches in both directions: each round main blocks, the worker signals it and blocks in
 *     turn, and main wakes the worker. A botched `host_uctx` exchange or a stale "whose stack is
 *     this" would show up as a corrupted local or a lost round rather than at the first switch. */
#define FIBER_ROUNDS 20
static u32 fiber_ping;
static u32 fiber_pong;
static int fiber_ping_rounds;
static int fiber_pong_rounds;

static void fiber_runner_pingpong(GuestThread* thread) {
    int rounds = 0;
    for (int round = 0; round < FIBER_ROUNDS; round++) {
        if (thread == fiber_main_thread) {
            assert(guest_sync_wait(GUEST_WAIT_SEMA, fiber_ping, 1, 0) == 1);
            assert(guest_sync_signal(GUEST_WAIT_SEMA, fiber_pong, 1) == 0);
            rounds++;
            fiber_ping_rounds = rounds;
        } else {
            assert(guest_sync_signal(GUEST_WAIT_SEMA, fiber_ping, 1) == 0);
            assert(guest_sync_wait(GUEST_WAIT_SEMA, fiber_pong, 1, 0) == 1);
            rounds++;
            fiber_pong_rounds = rounds;
        }
    }
}

static void fiber_runner_delay(GuestThread* thread) {
    const int local = 0x1234;
    assert(thread == fiber_main_thread);
    assert(guest_thread_delay(1000u) == 1);             /* nobody else can run */
    fiber_delay_local = local;
}

static void fiber_runner_exit(GuestThread* thread) {
    if (thread == fiber_main_thread) {
        const int local = 0x1234;
        assert(guest_thread_wait_end(fiber_exit_target, 0) == 1);
        fiber_exit_wait_local = local + 1;
    } else if (thread == fiber_exit_target) {
        guest_thread_exit(7);                           /* hands the stack to the waiter */
        assert(0);                                      /* exit does not come back */
    }
}

static void fiber_runner(GuestThread* thread) {
    if (thread == fiber_main_thread) {
        fiber_main_result = fiber_chain_a(40);
    } else if (thread == fiber_worker_thread) {
        fiber_worker_chain(2);
    }
}

int main(void) {
    region = mmap(NULL, 0x100000000ull, PROT_READ | PROT_WRITE,
                  MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    assert(region != MAP_FAILED);
    guest_threads_init(region);

    GuestThread* main_thread = guest_thread_create_main(0x81000001u, 0x80000000u);
    assert(main_thread != NULL);
    assert(guest_thread_schedule() == main_thread);

    /* 1. a fresh run starts at zero, and time is a function of retired instructions alone */
    assert(guest_time_us() == 0);
    assert(guest_vblank_count() == 0);
    retire(main_thread, INSTRUCTIONS_PER_3US);
    assert(guest_time_us() == 3);
    assert(guest_threads_total_instructions() == accounted);
    assert(guest_time_us() == expected_us(accounted));
    assert(guest_time_us() == guest_time_us());     /* same count, same microsecond */

    /* a second thread's work counts as well - the clock is the whole guest's, not one thread's */
    GuestThread* probe = guest_thread_create(0x81000002u, 0x1000u, "probe");
    assert(probe != NULL);
    retire(probe, 4444533u - accounted);            /* place the total just under a tick */
    assert(accounted == 4444533u);
    assert(guest_threads_total_instructions() == accounted);

    /* 2. the vblank counter is the clock divided by one 60 Hz tick, and that boundary is where
     *    the display callback's spin stops */
    assert(guest_time_us() == 16666);
    assert(guest_vblank_count() == 0);
    retire(probe, 1u);
    assert(guest_time_us() == 16667);
    assert(guest_vblank_count() == 1);
    retire(probe, 4444534u);                        /* one more tick's worth: 33334 us */
    assert(guest_time_us() == expected_us(accounted));
    assert(guest_vblank_count() == 2);

    /* 4. deleting a thread keeps its work in the clock: the count must be the same after the
     *    delete as it was on the deleted thread's last instruction before it */
    const u64 before_delete = guest_time_us();
    guest_thread_delete(probe);
    assert(guest_threads_total_instructions() == accounted);
    assert(guest_time_us() == before_delete);

    /* 3. a delay with nothing else runnable. The scheduler cannot sleep the host here (a
     *    work-based clock would never move while the host slept, and the run would stop with the
     *    delay unserved), so the time is granted - exactly what was asked for, every run. */
    retire(main_thread, 1600u);                     /* 1600 instructions = 6 us */
    const u64 before_delay = expected_us(accounted);
    assert(guest_time_us() == before_delay);
    assert(guest_thread_delay(1000u) == 1);
    assert(guest_thread_schedule() == NULL);        /* nothing is runnable until the deadline */
    assert(guest_threads_idle() == 1);
    assert(guest_time_us() == before_delay + 1000u);
    assert(guest_thread_schedule() == main_thread);
    assert(main_thread->state == GUEST_THREAD_RUNNING);
    assert(main_thread->ctx.r[0] == 0);             /* the delay completed, it did not time out */

    /* an event wait with a timeout is granted the same way, and reports the SDK's timeout code
     * rather than a success */
    const u32 sema = guest_sync_create(GUEST_WAIT_SEMA, 0, "clock-test", 0, 1);
    assert(sema != 0);
    assert(guest_sync_wait(GUEST_WAIT_SEMA, sema, 1, 500) == 1);
    assert(guest_thread_schedule() == NULL);
    assert(guest_threads_idle() == 1);
    assert(guest_thread_schedule() == main_thread);
    assert(main_thread->ctx.r[0] == SCE_KERNEL_ERROR_WAIT_TIMEOUT);
    const u64 deterministic_time = expected_us(accounted) + 1000u + 500u;
    assert(guest_time_us() == deterministic_time);

    /* 5. the escape hatch: with the host clock back, time moves while the guest does nothing -
     *    and switching it off again puts the work clock back exactly where it was */
    guest_time_set_realtime_vblank(1);
    const u64 instructions_before = guest_threads_total_instructions();
    const u64 host_before = guest_time_us();
    struct timespec pause = { 0, 3 * 1000 * 1000 }; /* 3 ms */
    nanosleep(&pause, NULL);
    assert(guest_threads_total_instructions() == instructions_before);
    assert(guest_time_us() > host_before);
    guest_time_set_realtime_vblank(0);
    assert(guest_time_us() == deterministic_time);

    /* 6. a busy-wait is fast-forwarded. The engine's frame gate is
     *        do { now = sceKernelGetProcessTime(); } while (now < target);
     *    so the same clock read arrives from the same call site over and over with nothing
     *    between. The first SPIN_POLLS of them are only noted - a loop that reads the clock a
     *    few times is not a spin - and the next one moves the clock one step towards the target
     *    the pacer is waiting for (never past a tick it could land on). */
    const u32 site = 0x81000100u;                   /* a call site with its return address */
    const u64 spin_from = guest_time_us();
    const u64 next_tick = (spin_from / VBLANK_US + 1u) * VBLANK_US;
    /* one step, but never past the tick: the guest waits in whole ticks, so a grant that would
     * cross one lands on it instead */
    const u64 step = (spin_from + SPIN_STEP_US < next_tick) ? spin_from + SPIN_STEP_US : next_tick;
    for (u32 poll = 0; poll < SPIN_POLLS; poll++) {
        guest_time_note_poll(site);
    }
    assert(guest_time_us() == spin_from);           /* noted, not yet believed */
    guest_time_note_poll(site);
    assert(guest_time_us() == step);
    /* and the loop keeps going until its own target is reached: one step per poll, and every
     * grant lands on a tick when it would otherwise cross one */
    guest_time_note_poll(site);
    const u64 tick = (step / VBLANK_US + 1u) * VBLANK_US;
    assert(guest_time_us() == ((step + SPIN_STEP_US < tick) ? step + SPIN_STEP_US : tick));
    assert(guest_vblank_count() == (u32)(guest_time_us() / VBLANK_US));

    /* 7. a streak is one loop, not one thread: another call site starts over, real guest work
     *    starts over, and a wait starts over */
    const u64 after_grants = guest_time_us();
    guest_time_spin_reset();
    guest_time_note_poll(site + 8u);
    assert(guest_time_us() == after_grants);
    for (u32 poll = 0; poll < SPIN_POLLS; poll++) {
        guest_time_note_poll(site);                 /* a different site each time */
        guest_time_note_poll(site + 8u);
    }
    assert(guest_time_us() == after_grants);        /* neither streak ever got long enough */
    for (u32 poll = 0; poll < SPIN_POLLS; poll++) {
        guest_time_note_poll(site);
    }
    retire(main_thread, 5000u);                     /* more work between two polls than a spin does */
    guest_time_note_poll(site);
    assert(guest_time_us() == after_grants + expected_us(5000u));

    /* 8. another thread waiting for a moment sooner than the next vblank: the grant goes to that
     *    moment, because the sleeper asked for it and must not be passed by */
    const u64 spin_now = guest_time_us();
    const u64 boundary = (spin_now / VBLANK_US + 1u) * VBLANK_US;
    const u32 half = (u32)((boundary - spin_now) / 2u);
    assert(half > 0);
    GuestThread* sleeper = guest_thread_create(0x81000003u, 0x1000u, "sleeper");
    assert(sleeper != NULL);
    assert(guest_thread_start_with_arg(sleeper, 0) == 0);
    assert(guest_thread_schedule() == sleeper);
    assert(guest_thread_delay(half) == 1);          /* asks for half a tick from now */
    assert(guest_thread_schedule() == main_thread);
    /* the switch ended main's streak, so the first SPIN_POLLS polls grant nothing */
    u32 polls = 0;
    while (guest_time_us() < spin_now + half && polls < 10000u) {
        guest_time_note_poll(site);
        polls++;
    }
    assert(guest_time_us() == spin_now + half);     /* it lands on the deadline, not past it */
    assert(guest_time_us() < boundary);
    assert(polls > SPIN_POLLS + half / SPIN_STEP_US - 2u);
    assert(polls <= SPIN_POLLS + half / SPIN_STEP_US + 2u);

    printf("clock test ok: %llu us after %llu instructions, %u vblanks\n",
           (unsigned long long)guest_time_us(),
           (unsigned long long)guest_threads_total_instructions(), guest_vblank_count());

    /* 9. A fresh scheduler: the run above left threads in states that only mean something to it,
     *    and guest_threads_init is also what releases any fiber stacks a previous run allocated. */
    guest_threads_init(region);
    guest_thread_fiber_switch();                /* no runner installed: a no-op, as before */
    guest_threads_enable_fibers(fiber_runner);
    fiber_main_thread = guest_thread_create_main(0x81000200u, 0x80000000u);
    fiber_worker_thread = guest_thread_create(0x81000300u, 0x2000u, "fiber worker");
    assert(fiber_main_thread != NULL);
    assert(fiber_worker_thread != NULL);
    assert(guest_thread_start_with_arg(fiber_worker_thread, 0) == 0);
    fiber_sema = guest_sync_create(GUEST_WAIT_SEMA, 0, "fiber-test", 0, 1);
    assert(fiber_sema != 0);

    /* Nothing has run yet. The call from the scheduler starts main, which blocks inside
     * fiber_chain_c; the scheduler then runs the worker, which signals and ends; main is woken and
     * the wait inside fiber_chain_c returns. */
    guest_thread_fiber_switch();
    assert(fiber_worker_signalled == 1);
    assert(fiber_resumed_local == 49);          /* the local of the blocked frame, intact */
    assert(fiber_main_result == 51);            /* 49 -> chain_b + 1 -> chain_a + 1 */
    assert(fiber_main_thread->state == GUEST_THREAD_DORMANT);
    assert(fiber_worker_thread->state == GUEST_THREAD_DORMANT);
    assert(guest_thread_current() == NULL);     /* back on the scheduler's own stack */
    {
        u32 created = 0, ended = 0;
        u64 switches = 0;
        guest_threads_stats(&created, &ended, &switches);
        assert(created == 2);
        assert(switches >= 2);                  /* main -> worker -> main */
    }

    /* And the switch is a no-op again once the runner is removed. */
    guest_threads_enable_fibers(NULL);
    guest_thread_fiber_switch();

    printf("fiber test ok: blocking 3 frames deep resumed at local %d, result %d\n",
           fiber_resumed_local, fiber_main_result);

    /* 10a. a delay with nothing else runnable: the fiber is swapped back to itself once the
     *      clock has been granted the sleep. */
    guest_threads_init(region);
    guest_threads_enable_fibers(fiber_runner_delay);
    fiber_main_thread = guest_thread_create_main(0x81000400u, 0x80000000u);
    assert(fiber_main_thread != NULL);
    const u64 fiber_delay_from = guest_time_us();
    guest_thread_fiber_switch();
    assert(fiber_delay_local == 0x1234);                /* the frame survived the granted sleep */
    assert(guest_time_us() >= fiber_delay_from + 1000u); /* and the sleep really was paid */
    assert(fiber_main_thread->state == GUEST_THREAD_DORMANT);

    /* 10b. waiting for a thread that ends: the waiter resumes inside guest_thread_wait_end. */
    guest_threads_init(region);
    guest_threads_enable_fibers(fiber_runner_exit);
    fiber_main_thread = guest_thread_create_main(0x81000500u, 0x80000000u);
    fiber_exit_target = guest_thread_create(0x81000600u, 0x2000u, "exit target");
    assert(fiber_main_thread != NULL);
    assert(fiber_exit_target != NULL);
    assert(guest_thread_start_with_arg(fiber_exit_target, 0) == 0);
    guest_thread_fiber_switch();
    assert(fiber_exit_wait_local == 0x1235);            /* the waiter's frame survived */
    assert(fiber_exit_target->state == GUEST_THREAD_DORMANT);
    assert(fiber_exit_target->exit_status == 7);
    printf("fiber test ok: delay resumed at 0x%x, exit wait resumed at 0x%x\n",
           fiber_delay_local, fiber_exit_wait_local);

    /* 11. twenty round trips, so the context exchange is exercised in both directions. */
    guest_threads_init(region);
    guest_threads_enable_fibers(fiber_runner_pingpong);
    fiber_main_thread = guest_thread_create_main(0x81000700u, 0x80000000u);
    fiber_worker_thread = guest_thread_create(0x81000800u, 0x2000u, "ping");
    assert(fiber_main_thread != NULL);
    assert(fiber_worker_thread != NULL);
    assert(guest_thread_start_with_arg(fiber_worker_thread, 0) == 0);
    fiber_ping = guest_sync_create(GUEST_WAIT_SEMA, 0, "ping", 0, 1);
    fiber_pong = guest_sync_create(GUEST_WAIT_SEMA, 0, "pong", 0, 1);
    assert(fiber_ping != 0 && fiber_pong != 0);
    guest_thread_fiber_switch();
    assert(fiber_ping_rounds == FIBER_ROUNDS);
    assert(fiber_pong_rounds == FIBER_ROUNDS);
    {
        u32 created = 0, ended = 0;
        u64 switches = 0;
        guest_threads_stats(&created, &ended, &switches);
        assert(created == 2);
        assert(switches >= 2u * FIBER_ROUNDS);
    }
    printf("fiber test ok: %d round trips, %d and %d rounds each\n", FIBER_ROUNDS,
           fiber_ping_rounds, fiber_pong_rounds);
    return 0;
}
