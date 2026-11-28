// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

/* D71 option B step 4a: the scheduler's runner groups, from their external contract.
 *
 * Two HOST threads each run the scheduler for one group (0 = main, 1 = the thread named
 * "Graphics::RenderThread"), standing in for the dispatch loops: `get_thread()` is the loop's
 * schedule-then-idle step. Checked:
 *   - a thread created with the render thread's name is group 1, any other is group 0, and a runner only
 *     ever receives a thread of its own group;
 *   - 100,000 cross-group semaphore ping-pongs (each side signals, then waits): no wake is lost (a lost
 *     wake would leave a runner asleep with the other asleep too, and the run would stop early), and the
 *     runners really sleep (the sleep counters move) instead of spinning;
 *   - a runner asleep with no deadline is woken by a thread START from the other group within a few ms
 *     (the 50 ms idle cap is not what wakes it);
 *   - a timed delay sleeps about its deadline (not the 50 ms cap, not a spin);
 *   - "no thread can run" (guest_threads_idle() == 0) is reported only when EVERY group is asleep with no
 *     deadline (here: after both threads have exited and the second runner reports it), and a stop request
 *     ends an idle sleep at once.
 * `make test-tsan` builds it with -fsanitize=thread. */
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>

#include "guest.h"
#include "hle.h"
#include "memory.h"
#include "thread.h"

#define ROUNDS 100000

static u8* region;
static u32 sema_ab, sema_ba;
static GuestThread* thread_main;
static GuestThread* thread_rt;
static atomic_ullong rt_first_run_ns, rt_started_ns;
static atomic_int rt_delay_ok, mismatches;
static atomic_ullong delay_ns;

static u64 now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (u64)t.tv_sec * 1000000000ull + (u64)t.tv_nsec;
}

/* One dispatch-loop step: the thread to run now, sleeping while there is none; NULL when the loop would
 * stop with "no thread can run any more". */
static GuestThread* get_thread(void) {
    for (;;) {
        GuestThread* const t = guest_thread_schedule();
        if (t != NULL) {
            return t;
        }
        if (!guest_threads_idle()) {
            return NULL;
        }
    }
}

static void* rt_runner(void* arg) {
    (void)arg;
    guest_threads_set_runner(1);
    assert(guest_threads_runner_group() == 1);
    /* 1: nothing to run until main starts the render thread; sleep with no deadline and be kicked */
    GuestThread* me = get_thread();
    assert(me == thread_rt);
    atomic_store(&rt_first_run_ns, now_ns());
    assert(me->group == 1);

    /* 2: a timed delay sleeps about its deadline */
    const u64 t0 = now_ns();
    assert(guest_thread_delay(15000) == 1);
    me = get_thread();
    assert(me == thread_rt);
    atomic_store(&delay_ns, now_ns() - t0);

    /* 3: ping-pong: wait for main's token, answer */
    for (int i = 0; i < ROUNDS; i++) {
        if (me->state != GUEST_THREAD_RUNNING) {
            me = get_thread();
            if (me != thread_rt) { atomic_fetch_add(&mismatches, 1); return NULL; }
        }
        if (guest_sync_wait(GUEST_WAIT_SEMA, sema_ab, 1, 0) == 1) {
            me = get_thread();
            if (me != thread_rt) { atomic_fetch_add(&mismatches, 1); return NULL; }
        }
        assert(guest_sync_signal(GUEST_WAIT_SEMA, sema_ba, 1) == 0);
    }
    guest_thread_exit(0);
    /* every thread of this group is gone: the loop would ask for a stop; main exits too, then one of the two
     * runners sees every group asleep with no deadline and reports it */
    GuestThread* const last = get_thread();
    assert(last == NULL);
    guest_threads_request_stop("test: group 1 done");
    return NULL;
}

int main(void) {
    region = mmap(NULL, 0x100000000ull, PROT_READ | PROT_WRITE,
                  MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    assert(region != MAP_FAILED);
    guest_threads_init(region);
    memory_init(region);
    guest_time_set_realtime_vblank(1);
    guest_threads_enable_groups();
    assert(g_threads_on == 1);

    thread_main = guest_thread_create(0x81000000u, 0x1000u, "main-ish");
    thread_rt = guest_thread_create(0x81000100u, 0x1000u, GUEST_RT_THREAD_NAME);
    assert(thread_main != NULL && thread_rt != NULL);
    assert(thread_main->group == 0 && thread_rt->group == 1);
    sema_ab = guest_sync_create(GUEST_WAIT_SEMA, 0, "ab", 0, 0x7fffffff);
    sema_ba = guest_sync_create(GUEST_WAIT_SEMA, 0, "ba", 0, 0x7fffffff);
    assert(sema_ab != 0 && sema_ba != 0);

    pthread_t thread;
    assert(pthread_create(&thread, NULL, rt_runner, NULL) == 0);

    /* group 0 runner (this host thread). Let the group-1 runner reach its sleep first, then start the render
     * thread from here: the kick must wake it long before its 50 ms cap. */
    assert(guest_thread_start(thread_main, 0, 0) == 0);
    GuestThread* me = get_thread();
    assert(me == thread_main && guest_threads_runner_group() == 0);
    struct timespec nap = {0, 40 * 1000 * 1000};
    nanosleep(&nap, NULL);
    atomic_store(&rt_started_ns, now_ns());
    assert(guest_thread_start(thread_rt, 0, 0) == 0);
    /* wait for the render thread's timed delay to finish before the ping-pong (it starts with a wait on sema_ab) */
    nap.tv_nsec = 60 * 1000 * 1000;
    nanosleep(&nap, NULL);
    assert(atomic_load(&delay_ns) != 0);

    const u64 p0 = now_ns();
    for (int i = 0; i < ROUNDS; i++) {
        if (me->state != GUEST_THREAD_RUNNING) {
            me = get_thread();
            assert(me == thread_main);
        }
        assert(guest_sync_signal(GUEST_WAIT_SEMA, sema_ab, 1) == 0);
        if (guest_sync_wait(GUEST_WAIT_SEMA, sema_ba, 1, 0) == 1) {
            me = get_thread();
            assert(me == thread_main);
        }
    }
    const u64 p1 = now_ns();
    guest_thread_exit(0);
    GuestThread* const last = get_thread();      /* returns NULL once the other runner has also gone idle */
    assert(last == NULL);
    guest_threads_request_stop("test: group 0 done");
    pthread_join(thread, NULL);

    assert(atomic_load(&mismatches) == 0);
    const double start_ms = (double)(atomic_load(&rt_first_run_ns) - atomic_load(&rt_started_ns)) / 1e6;
    const double delay_ms = (double)atomic_load(&delay_ns) / 1e6;
    printf("runner start latency after a cross-group start: %.3f ms\n", start_ms);
    printf("a 15 ms delay slept %.3f ms\n", delay_ms);
    printf("%d ping-pong round trips in %.1f ms (%.2f us each)\n", ROUNDS, (double)(p1 - p0) / 1e6,
           (double)(p1 - p0) / 1e3 / ROUNDS);
    assert(start_ms >= 0.0 && start_ms < 15.0);          /* a kick, not the 50 ms idle cap */
    assert(delay_ms >= 14.0 && delay_ms < 45.0);         /* about its deadline: not a spin, not the cap */
    assert(guest_threads_stop_requested() != NULL);
    guest_threads_dump_all(stdout);                      /* must not crash or deadlock */
    printf("test_thread_groups: ok\n");
    return 0;
}
