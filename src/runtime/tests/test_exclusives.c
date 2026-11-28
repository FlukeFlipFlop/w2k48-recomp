// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

/* Test for the exclusive monitor in guest.h (D71 step 3b, design 5.2): LDREX/STREX as load-linked /
 * store-conditional on a compare-and-swap.
 *
 * Two halves:
 *   - single-thread semantics, from the ARM definition (STREX returns 0 on success and 1 on failure;
 *     a STREX with no live LDREX, after CLREX, or to another address fails; a successful or failed
 *     STREX consumes the record; a changed word fails the CAS) and from what the old plain-tag form
 *     did for every sequence the game produces (a matched pair with nothing in between succeeds);
 *   - the litmus test: two host threads, each with its own GuestCtx over one guest word, increment
 *     it N times each through the ir_exclusive_* retry loop; the final value must be 2N. With the
 *     old plain store the lost updates show here at once. Also run under ThreadSanitizer by
 *     `make test-tsan` (every access to the word is an atomic builtin, so any report is real).
 */
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>

#include "guest.h"

#define GUEST_SIZE 0x81002000u
#define WORD 0x81001000u
#define ITER 300000u

static u8* g_mem;

static void ctx_init(GuestCtx* c) {
    memset(c, 0, sizeof *c);
    c->mem = g_mem;
}

static u32 rd32(u32 a) { return __atomic_load_n((u32*)(g_mem + a), __ATOMIC_SEQ_CST); }
static void wr32(u32 a, u32 v) { __atomic_store_n((u32*)(g_mem + a), v, __ATOMIC_SEQ_CST); }

static void single_thread(void) {
    GuestCtx c;
    ctx_init(&c);

    /* A matched pair with nothing in between succeeds and stores. */
    wr32(WORD, 5);
    assert(ir_exclusive_read32(&c, WORD) == 5u);
    assert(ir_exclusive_write32(&c, WORD, 6) == 0u);
    assert(rd32(WORD) == 6u);

    /* The record is consumed: a second STREX fails and stores nothing. */
    assert(ir_exclusive_write32(&c, WORD, 7) == 1u);
    assert(rd32(WORD) == 6u);

    /* A STREX with no LDREX at all fails. */
    ctx_init(&c);
    assert(ir_exclusive_write32(&c, WORD, 8) == 1u);
    assert(rd32(WORD) == 6u);

    /* CLREX between the pair makes the STREX fail. */
    assert(ir_exclusive_read32(&c, WORD) == 6u);
    ir_clear_exclusive(&c);
    assert(ir_exclusive_write32(&c, WORD, 9) == 1u);
    assert(rd32(WORD) == 6u);

    /* A STREX to another address fails, and still consumes the record. */
    assert(ir_exclusive_read32(&c, WORD) == 6u);
    assert(ir_exclusive_write32(&c, WORD + 8, 1) == 1u);
    assert(rd32(WORD + 8) == 0u);
    assert(ir_exclusive_write32(&c, WORD, 9) == 1u);
    assert(rd32(WORD) == 6u);

    /* Another writer changed the word between the pair: the CAS fails, the writer's value stays. */
    assert(ir_exclusive_read32(&c, WORD) == 6u);
    wr32(WORD, 100);
    assert(ir_exclusive_write32(&c, WORD, 7) == 1u);
    assert(rd32(WORD) == 100u);

    /* ABA is accepted (value comparison): written back to the same value, the STREX succeeds. */
    assert(ir_exclusive_read32(&c, WORD) == 100u);
    wr32(WORD, 1);
    wr32(WORD, 100);
    assert(ir_exclusive_write32(&c, WORD, 101) == 0u);
    assert(rd32(WORD) == 101u);

    /* A new LDREX replaces the record: the pair on the second address succeeds. */
    assert(ir_exclusive_read32(&c, WORD + 4) == 0u);
    assert(ir_exclusive_read32(&c, WORD) == 101u);
    assert(ir_exclusive_write32(&c, WORD + 4, 3) == 1u);   /* the record is for WORD */
    assert(ir_exclusive_read32(&c, WORD + 4) == 0u);
    assert(ir_exclusive_write32(&c, WORD + 4, 3) == 0u);
    assert(rd32(WORD + 4) == 3u);

    /* Byte form. */
    g_mem[WORD + 16] = 0x7f;
    assert(ir_exclusive_read8(&c, WORD + 16) == 0x7fu);
    assert(ir_exclusive_write8(&c, WORD + 16, 0x80) == 0u);
    assert(g_mem[WORD + 16] == 0x80);
    assert(ir_exclusive_write8(&c, WORD + 16, 0x81) == 1u);
    assert(ir_exclusive_read8(&c, WORD + 16) == 0x80u);
    g_mem[WORD + 16] = 0x11;
    assert(ir_exclusive_write8(&c, WORD + 16, 0x82) == 1u);
    assert(g_mem[WORD + 16] == 0x11);
    /* The neighbours of a byte CAS are untouched. */
    assert(g_mem[WORD + 15] == 0 && g_mem[WORD + 17] == 0);

    /* Doubleword form: a change in either half fails it. */
    const u64 big = 0x1122334455667788ull;
    memcpy(g_mem + WORD + 24, &big, 8);
    assert(ir_exclusive_read64(&c, WORD + 24) == big);
    assert(ir_exclusive_write64(&c, WORD + 24, big + 1) == 0u);
    u64 got; memcpy(&got, g_mem + WORD + 24, 8);
    assert(got == big + 1);
    assert(ir_exclusive_read64(&c, WORD + 24) == big + 1);
    wr32(WORD + 28, 0xdeadbeef);                            /* the high half */
    assert(ir_exclusive_write64(&c, WORD + 24, 0) == 1u);
    memcpy(&got, g_mem + WORD + 24, 8);
    assert(got == (((u64)0xdeadbeef << 32) | (u32)(big + 1)));

    /* A width mismatch (never produced by the game): the old behaviour, a plain store. */
    wr32(WORD + 32, 0x01020304);
    assert(ir_exclusive_read32(&c, WORD + 32) == 0x01020304u);
    assert(ir_exclusive_write8(&c, WORD + 32, 0xaa) == 0u);
    assert(rd32(WORD + 32) == 0x010203aau);

    printf("exclusives: single-thread semantics ok\n");
}

typedef struct { GuestCtx c; u32 addr; unsigned retries; int wide; } Worker;

static void* worker(void* arg) {
    Worker* w = arg;
    GuestCtx* c = &w->c;
    for (unsigned i = 0; i < ITER; i++) {
        for (;;) {
            if (!w->wide) {
                const u32 v = ir_exclusive_read32(c, w->addr);
                if (ir_exclusive_write32(c, w->addr, v + 1) == 0u) break;
            } else {
                const u64 v = ir_exclusive_read64(c, w->addr);
                if (ir_exclusive_write64(c, w->addr, v + 1) == 0u) break;
            }
            w->retries++;
        }
    }
    return NULL;
}

static void litmus(int wide, u32 addr) {
    Worker a, b;
    ctx_init(&a.c); ctx_init(&b.c);
    a.addr = b.addr = addr; a.retries = b.retries = 0; a.wide = b.wide = wide;
    memset(g_mem + addr, 0, 8);
    pthread_t ta, tb;
    pthread_create(&ta, NULL, worker, &a);
    pthread_create(&tb, NULL, worker, &b);
    pthread_join(ta, NULL);
    pthread_join(tb, NULL);
    u64 final = 0;
    memcpy(&final, g_mem + addr, wide ? 8 : 4);
    printf("exclusives: litmus %s: final %llu, expected %u, retries %u + %u\n", wide ? "64-bit" : "32-bit",
           (unsigned long long)final, 2u * ITER, a.retries, b.retries);
    assert(final == 2u * ITER);
}

int main(void) {
    g_mem = mmap(NULL, GUEST_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    assert(g_mem != MAP_FAILED);
    single_thread();
    litmus(0, WORD + 0x100);
    litmus(1, WORD + 0x200);
    printf("test_exclusives: ok\n");
    return 0;
}
