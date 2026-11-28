// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

/* Guest thread stacks are returned to the HLE heap when the thread is deleted (ANOM-068).
 *
 * Contract (SDK psp2/kernel/threadmgr.h; Vita3K SceThreadmgr.cpp sceKernelCreateThread / sceKernelDeleteThread /
 * sceKernelExitDeleteThread): the kernel allocates the stack at create time and releases it when the thread object
 * is deleted. sceKernelDeleteThread deletes a DORMANT thread; sceKernelExitDeleteThread ends the thread and then
 * deletes it. Observable: the heap's in-use bytes - while a thread exists they include its stack, after N
 * create/delete (or create/exit-delete) cycles they are back at the baseline, not N stacks higher.
 *
 * Run it with `make test`. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>

#include "guest.h"
#include "gxm.h"
#include "hle.h"
#include "memory.h"
#include "thread.h"

#define STACK 0x40000u
#define NAME 0x5000u
#define CYCLES 200   /* well over GUEST_THREAD_MAX: a leaked slot or a leaked stack both show */

static GuestCtx ctx;

static u32 create(const HleEntry* create_entry) {
    ctx.r[0] = NAME;
    ctx.r[1] = 0x81000000u;       /* entry */
    ctx.r[2] = 0x40;              /* priority */
    ctx.r[3] = STACK;
    ctx.r[13] = 0x6000u;
    memset(ctx.mem + 0x6000u, 0, 32);
    create_entry->impl(&ctx);
    return ctx.r[0];
}

int main(void) {
    u8* region = mmap(NULL, 0x100000000ull, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    assert(region != MAP_FAILED);
    guest_threads_init(region);
    gxm_init(region);
    memory_init(region);
    memset(&ctx, 0, sizeof ctx);
    ctx.mem = region;
    strcpy((char*)region + NAME, "stacktest");

    const HleEntry* create_entry = hle_lookup("SceLibKernel", "sceKernelCreateThread");
    const HleEntry* delete_entry = hle_lookup("SceThreadmgr", "sceKernelDeleteThread");
    assert(create_entry != NULL && delete_entry != NULL);

    const u32 baseline = heap_used();

    /* A live thread owns a stack of its size. */
    const u32 first = create(create_entry);
    assert(first != 0 && (first & 0x80000000u) == 0);
    assert(heap_used() >= baseline + STACK);
    ctx.r[0] = first;
    delete_entry->impl(&ctx);
    assert(ctx.r[0] == 0);
    assert(heap_used() == baseline);

    /* create + sceKernelDeleteThread of a dormant thread, many times. */
    for (int i = 0; i < CYCLES; i++) {
        const u32 id = create(create_entry);
        assert(id != 0 && (id & 0x80000000u) == 0);
        ctx.r[0] = id;
        delete_entry->impl(&ctx);
        assert(ctx.r[0] == 0);
    }
    assert(heap_used() == baseline);
    assert(heap_verify() == 0);

    /* The ExitDeleteThread shape: the thread has ended (DORMANT) and is marked for deletion; the kernel reclaims
     * it when a slot is needed. At most one table of ended-but-unreaped threads may hold stacks. */
    u32 ids[CYCLES];
    for (int i = 0; i < CYCLES; i++) {
        ids[i] = create(create_entry);
        assert(ids[i] != 0 && (ids[i] & 0x80000000u) == 0);
        GuestThread* thread = guest_thread_by_id(ids[i]);
        assert(thread != NULL && thread->state == GUEST_THREAD_DORMANT);
        thread->delete_on_exit = 1;
    }
    assert(heap_used() <= baseline + (u32)GUEST_THREAD_MAX * STACK);
    /* Reaping the survivors returns the rest. */
    for (int i = 0; i < CYCLES; i++) {
        GuestThread* thread = guest_thread_by_id(ids[i]);
        if (thread != NULL) {
            guest_thread_delete(thread);
        }
    }
    assert(heap_used() == baseline);
    assert(heap_verify() == 0);

    /* sceKernelDeleteThread error contract (Vita3K SceThreadmgr.cpp:1382): unknown id -> UNKNOWN_THREAD_ID (0x80028021),
     * the calling thread -> ILLEGAL_THREAD_ID (0x80028022), not DORMANT -> NOT_DORMANT (0x80028028) and the thread
     * survives; a DORMANT thread -> 0. Literals are the reference values, not the runtime's constants. */
    ctx.r[0] = 0x7fff1234u;
    delete_entry->impl(&ctx);
    assert(ctx.r[0] == 0x80028021u);

    const u32 waiting = create(create_entry);
    GuestThread* waiter = guest_thread_by_id(waiting);
    assert(waiter != NULL);
    waiter->state = GUEST_THREAD_WAITING;
    ctx.r[0] = waiting;
    delete_entry->impl(&ctx);
    assert(ctx.r[0] == 0x80028028u);
    assert(guest_thread_by_id(waiting) == waiter && waiter->state == GUEST_THREAD_WAITING);
    waiter->state = GUEST_THREAD_DORMANT;      /* back to a state the kernel would delete */

    const u32 selfid = create(create_entry);
    GuestThread* me = guest_thread_by_id(selfid);
    assert(me != NULL);
    assert(guest_thread_start(me, 0, 0) == 0);
    assert(guest_thread_schedule() == me && guest_thread_current() == me);
    ctx.r[0] = selfid;
    delete_entry->impl(&ctx);
    assert(ctx.r[0] == 0x80028022u);
    assert(guest_thread_by_id(selfid) == me);

    me->state = GUEST_THREAD_DORMANT;           /* as if it had ended, so its stack is returned */
    guest_thread_delete(me);                    /* also clears the running thread */
    ctx.r[0] = waiting;
    delete_entry->impl(&ctx);
    assert(ctx.r[0] == 0);
    assert(guest_thread_by_id(waiting) == NULL);
    assert(heap_used() == baseline);

    printf("test_thread_stacks: ok (baseline %u, after %u)\n", baseline, heap_used());
    return 0;
}
