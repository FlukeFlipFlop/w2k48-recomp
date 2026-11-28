// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

/* D71 thread-safety groundwork: two HOST threads use the runtime's kernel objects and allocators at
 * once, through the same entry points the HLE layer uses, with the locks the design prescribes
 * (thread.h "locks": BKL, gxm mutex, allocator locks).
 *
 * What is checked, each from its external contract rather than from the implementation:
 *   - a guest semaphore: tokens signalled minus tokens taken equals the count left (no lost update);
 *   - a lightweight mutex taken with try-lock around a plain counter: the counter ends at the sum of
 *     both threads' increments (mutual exclusion, and happens-before through the BKL);
 *   - the sync table grows while the other thread keeps using an object (chunks never move);
 *   - the C heap through the HLE malloc/free handlers, an mspace and the memory-block allocator: every
 *     block keeps its own bytes, the structures verify, the live totals return to their baselines, and
 *     the free hook (which takes the outer locks) ran once per free;
 *   - the current guest thread is per host thread (each sees its own), and a release_all / reacquire
 *     pair hands the locks to the other host thread and takes them back with the same depths.
 *
 * It is also the TSan target: `make test-tsan` builds it with -fsanitize=thread (runtime objects too,
 * not the generated code), and a data race in thread.c, memory.c or mspace.c is a failure. Under
 * `make test` it runs without the sanitizer.
 * Blocking is avoided on purpose: this is the cooperative scheduler's data, not its dispatch loop, and
 * a thread that blocked here would never be scheduled again. */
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

#define ITERATIONS 4000
#define TABLE_EXTRA 150          /* lightweight mutexes each thread creates: well past the first 64-slot chunk */
#define MUTEX_KEY 0x81000100u
#define MSPACE_BASE 0x83000000u
#define MSPACE_SIZE (512u * 1024u)
#define LIVE 24                  /* blocks a worker keeps allocated at once */

static u8* region;
static u32 sema_key;
static unsigned shared_counter;                 /* protected by the guest mutex MUTEX_KEY, not by a C lock */
static unsigned long free_hook_calls;           /* protected by the BKL (the hook takes it) */
static atomic_int per_thread_ok[2];
static atomic_int stage;                        /* release_all hand-over */
static unsigned handover_counter;               /* protected by the BKL */
static unsigned signalled[2], taken[2], frees[2];
static u32 mspace_handle;

static void free_hook(u32 address, u32 size) {
    (void)address; (void)size;
    guest_bkl_lock();            /* the contract of the real hook (gxm.c): outer locks, no allocator lock held */
    guest_gxm_lock();
    free_hook_calls++;
    guest_gxm_unlock();
    guest_bkl_unlock();
}

static u32 xorshift(u32* s) {
    u32 x = *s;
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    return *s = x;
}

static int pattern_ok(u32 address, u32 size, u8 value) {
    for (u32 i = 0; i < size; i++) {
        if (region[address + i] != value) return 0;
    }
    return 1;
}

typedef struct {
    int index;                    /* 0 = main host thread, 1 = the worker */
    GuestThread* me;
} Worker;

static void* run(void* arg) {
    Worker* const w = (Worker*)arg;
    const int me = w->index;
    GuestCtx ctx;
    memset(&ctx, 0, sizeof ctx);
    ctx.mem = region;
    const HleEntry* const malloc_entry = hle_lookup("SceLibc", "malloc");
    const HleEntry* const free_entry = hle_lookup("SceLibc", "free");
    assert(malloc_entry != NULL && free_entry != NULL);

    /* Become a runner: the scheduler hands each host thread a different READY guest thread, and
     * guest_thread_current() is this host thread's own from here on. */
    w->me = guest_thread_schedule();
    assert(w->me != NULL && guest_thread_current() == w->me);

    u32 seed = 0x9E3779B9u * (u32)(me + 1);
    u32 live_addr[LIVE] = {0}, live_size[LIVE] = {0};
    u32 ms_addr[LIVE] = {0}, ms_size[LIVE] = {0};
    u32 mb_uid[4] = {0};
    const u8 mark = (u8)(0x40 + me);

    for (int i = 0; i < ITERATIONS; i++) {
        /* semaphore: signal one, then take one only when the count shows there is one (the check and
         * the take are one BKL section, as an HLE handler's would be) */
        assert(guest_sync_signal(GUEST_WAIT_SEMA, sema_key, 1) == 0);
        signalled[me]++;
        guest_bkl_lock();
        s32 count = 0, max = 0;
        u32 waiters = 0;
        assert(guest_sync_info(GUEST_WAIT_SEMA, sema_key, &count, &max, &waiters) == 0);
        if (count > 0) {
            assert(guest_sync_wait(GUEST_WAIT_SEMA, sema_key, 1, 0) == 0);
            taken[me]++;
        }
        guest_bkl_unlock();

        /* mutex + plain counter */
        for (;;) {
            if (guest_sync_try_lock(GUEST_WAIT_LWMUTEX, MUTEX_KEY, 1) == 0) {
                break;
            }
        }
        shared_counter++;
        assert(guest_sync_owner(GUEST_WAIT_LWMUTEX, MUTEX_KEY) == w->me->id);
        assert(guest_sync_signal(GUEST_WAIT_LWMUTEX, MUTEX_KEY, 1) == 0);

        /* the C heap, through the HLE handlers (no lock class: the allocator's own lock) */
        const int slot = (int)(xorshift(&seed) % LIVE);
        if (live_addr[slot] != 0) {
            assert(pattern_ok(live_addr[slot], live_size[slot], mark));
            ctx.r[0] = live_addr[slot];
            free_entry->impl(&ctx);
            frees[me]++;
            live_addr[slot] = 0;
        }
        const u32 size = 16 + xorshift(&seed) % 3000;
        ctx.r[0] = size;
        malloc_entry->impl(&ctx);
        live_addr[slot] = ctx.r[0];
        live_size[slot] = size;
        assert(live_addr[slot] != 0);
        memset(region + live_addr[slot], mark, size);

        /* the mspace (one allocator, two threads) */
        const int ms_slot = (int)(xorshift(&seed) % LIVE);
        if (ms_addr[ms_slot] != 0) {
            assert(pattern_ok(ms_addr[ms_slot], ms_size[ms_slot], mark));
            mspace_free(mspace_handle, ms_addr[ms_slot]);
            frees[me]++;
            ms_addr[ms_slot] = 0;
        }
        const u32 ms_bytes = 16 + xorshift(&seed) % 1000;
        const u32 got = mspace_alloc(mspace_handle, ms_bytes, 16);
        if (got != 0) {
            ms_addr[ms_slot] = got;
            ms_size[ms_slot] = ms_bytes;
            memset(region + got, mark, ms_bytes);
        }

        /* memory blocks */
        if (i % 16 == 0) {
            const int k = (int)(xorshift(&seed) % 4);
            if (mb_uid[k] != 0) {
                assert(memory_free_block(mb_uid[k]) == 0);
                mb_uid[k] = 0;
            }
            mb_uid[k] = memory_alloc_block("lockblk", 0x0C20D060u, 0x4000u, 0x1000u);
            assert(mb_uid[k] != 0);
            assert(memory_block_size(mb_uid[k]) >= 0x4000u);
        }
    }

    /* sync table growth while the other host thread keeps taking MUTEX_KEY above (or has finished) */
    for (u32 i = 0; i < TABLE_EXTRA; i++) {
        const u32 key = 0x81100000u + (u32)me * 0x10000u + i * 16u;
        assert(guest_sync_create(GUEST_WAIT_LWMUTEX, key, "extra", 0, 0) == key);
        assert(guest_sync_exists(GUEST_WAIT_LWMUTEX, key));
        assert(guest_sync_try_lock(GUEST_WAIT_LWMUTEX, key, 1) == 0);
        assert(guest_sync_signal(GUEST_WAIT_LWMUTEX, key, 1) == 0);
    }
    assert(guest_sync_exists(GUEST_WAIT_LWMUTEX, MUTEX_KEY));

    for (int k = 0; k < LIVE; k++) {
        if (live_addr[k] != 0) {
            assert(pattern_ok(live_addr[k], live_size[k], mark));
            ctx.r[0] = live_addr[k];
            free_entry->impl(&ctx);
            frees[me]++;
        }
        if (ms_addr[k] != 0) {
            assert(pattern_ok(ms_addr[k], ms_size[k], mark));
            mspace_free(mspace_handle, ms_addr[k]);
            frees[me]++;
        }
    }
    for (int k = 0; k < 4; k++) {
        if (mb_uid[k] != 0) {
            assert(memory_free_block(mb_uid[k]) == 0);
        }
    }
    atomic_store(&per_thread_ok[me], 1);

    /* release_all hands the locks over. Worker (1) waits for the main thread (0) to drop everything, takes
     * the BKL and gxm mutex itself, and gives them back; thread 0 then reacquires with the depths it had. */
    if (me == 0) {
        guest_bkl_lock();
        guest_bkl_lock();
        guest_gxm_lock();
        const u32 token = guest_lock_release_all();
        assert(token != 0);
        atomic_store(&stage, 1);
        while (atomic_load(&stage) != 2) {
            struct timespec ts = {0, 100000};
            nanosleep(&ts, NULL);
        }
        guest_lock_reacquire(token);
        handover_counter++;
        guest_gxm_unlock();
        guest_bkl_unlock();
        guest_bkl_unlock();          /* the depth was 2: a third unlock would abort */
    } else {
        while (atomic_load(&stage) != 1) {
            struct timespec ts = {0, 100000};
            nanosleep(&ts, NULL);
        }
        guest_bkl_lock();
        guest_gxm_lock();
        handover_counter++;
        guest_gxm_unlock();
        guest_bkl_unlock();
        atomic_store(&stage, 2);
    }
    return NULL;
}

int main(void) {
    region = mmap(NULL, 0x100000000ull, PROT_READ | PROT_WRITE,
                  MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    assert(region != MAP_FAILED);
    guest_threads_init(region);
    memory_init(region);
    guest_free_hook = free_hook;

    /* two guest threads for the two runners, a semaphore, a mutex, an mspace */
    for (int i = 0; i < 2; i++) {
        GuestThread* const t = guest_thread_create(0x81000000u, 0x1000u, i == 0 ? "runner0" : "runner1");
        assert(t != NULL && guest_thread_start(t, 0, 0) == 0);
    }
    sema_key = guest_sync_create(GUEST_WAIT_SEMA, 0, "tokens", 0, 0x7fffffff);
    assert(sema_key != 0);
    assert(guest_sync_create(GUEST_WAIT_LWMUTEX, MUTEX_KEY, "m", 0, 0) == MUTEX_KEY);
    mspace_handle = mspace_create(MSPACE_BASE, MSPACE_SIZE);
    assert(mspace_handle == MSPACE_BASE);

    const u32 heap_baseline = heap_used();
    Worker workers[2] = {{0, NULL}, {1, NULL}};
    pthread_t thread;
    assert(pthread_create(&thread, NULL, run, &workers[1]) == 0);
    run(&workers[0]);
    pthread_join(thread, NULL);

    assert(atomic_load(&per_thread_ok[0]) && atomic_load(&per_thread_ok[1]));
    assert(workers[0].me != NULL && workers[1].me != NULL && workers[0].me != workers[1].me);
    assert(shared_counter == 2u * ITERATIONS);
    assert(handover_counter == 2);
    s32 count = 0, max = 0;
    u32 waiters = 0;
    assert(guest_sync_info(GUEST_WAIT_SEMA, sema_key, &count, &max, &waiters) == 0);
    assert((unsigned)count == signalled[0] + signalled[1] - taken[0] - taken[1]);
    assert(waiters == 0);
    assert(heap_used() == heap_baseline);
    assert(heap_verify() == 0);
    assert(mspace_verify(mspace_handle) == 0);
    assert(mspace_is_empty(mspace_handle));
    /* one free hook call per C-heap free and per mspace free */
    assert(free_hook_calls == frees[0] + frees[1]);
    for (u32 i = 0; i < TABLE_EXTRA; i++) {
        assert(guest_sync_exists(GUEST_WAIT_LWMUTEX, 0x81100000u + i * 16u));
        assert(guest_sync_exists(GUEST_WAIT_LWMUTEX, 0x81100000u + 0x10000u + i * 16u));
    }
    printf("test_thread_locks: ok (%u signals, %u taken, %lu free hooks)\n",
           signalled[0] + signalled[1], taken[0] + taken[1], free_hook_calls);
    return 0;
}
