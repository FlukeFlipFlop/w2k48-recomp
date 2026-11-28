// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

/* Guest memory management: the C heap, and the kernel's memory blocks.
 *
 * The game does not `malloc` its graphics memory: it asks the kernel for memory *blocks*
 * (`sceKernelAllocMemBlock`), gets a base address back, and hands that address to GXM as a
 * framebuffer, a render target or a texture. That is why this cannot be a stub: the address
 * a block returns ends up on screen.
 *
 * There are two allocators here because the guest sees two different ones:
 *
 *   - the C library's heap (`malloc`/`free`/...), which is `heap_*` below. It is a real
 *     first-fit allocator with coalescing, because the game's use of it is not a one-way
 *     process: it allocates a large pool at startup, frees it, and allocates again. A bump
 *     allocator looked like it worked until the run asked for 108 MB after 8.8 MB was already
 *     out, and the reason it looked like it worked was that the game had not yet reused
 *     anything;
 *   - the kernel's memory *blocks*, which the game uses for anything a GPU will read - a
 *     framebuffer, a render target, a texture - and which are named, typed, aligned and
 *     looked up by address.
 *
 * Both regions are mapped NORESERVE, so a page the guest never touches costs nothing.
 */
#ifndef MEMORY_H
#define MEMORY_H

#include <pthread.h>
#include <stdio.h>

#include "guest.h"

/* Allocator locks (D71, thread.h "locks"): the innermost level of the lock order, one mutex per
 * allocator (C heap, memory blocks, mspace), re-entrant (a realloc calls alloc). Nothing is ever
 * called out of an allocator while its lock is held - not guest code, not the free hook - so no
 * other lock can be requested under it. `GUEST_MU_SCOPE(mutex);` holds `mutex` until the function
 * returns. */
static inline pthread_mutex_t* guest_mu_lock(pthread_mutex_t* mutex) {
    pthread_mutex_lock(mutex);
    return mutex;
}
static inline void guest_mu_scope_end(pthread_mutex_t** mutex) { pthread_mutex_unlock(*mutex); }
#define GUEST_MU_SCOPE(mutex) \
    pthread_mutex_t* guest_mu_scope_ __attribute__((cleanup(guest_mu_scope_end), unused)) = guest_mu_lock(&(mutex))

/* The regions of the guest address space this runtime owns. Everything the guest itself uses
 * (its image at 0x81000000, its stacks at 0x81F00000) is below these. */
#define GUEST_HLE_HEAP_BASE 0x82000000u
#define GUEST_HLE_HEAP_SIZE 0x10000000u        /* 256 MB - the C library's heap */
#define GUEST_MEMBLOCK_BASE 0x92000000u
#define GUEST_MEMBLOCK_SIZE 0x10000000u        /* 256 MB - the kernel's memory blocks */
#define GUEST_HLE_SCRATCH_BASE 0xA2000000u     /* printf's staging buffer */
#define GUEST_HLE_SCRATCH_SIZE 0x00010000u
#define GUEST_TLS_BASE 0xA3000000u             /* one block per guest thread: TPIDRURO */
#define GUEST_TLS_STRIDE 0x00010000u           /* 64 KB per thread slot */
#define GUEST_TLS_SIZE 0x00200000u             /* 32 slots - thread.h's GUEST_THREAD_MAX */
#define GUEST_GXM_OBJECT_BASE 0xA4000000u      /* this runtime's own GXM objects */
#define GUEST_GXM_OBJECT_SIZE 0x00400000u      /* 4 MB */

/* The zones above must not overlap: each is handed out by a different allocator, and a range two
 * of them claim is a range one of them will overwrite. The GXM object zone used to sit inside the
 * memory-block region, which is how the frontend's first large block erased every shader program
 * object (ANOM-013). */
_Static_assert(GUEST_HLE_HEAP_BASE + GUEST_HLE_HEAP_SIZE <= GUEST_MEMBLOCK_BASE,
               "the C heap and the memory-block region overlap");
_Static_assert(GUEST_MEMBLOCK_BASE + GUEST_MEMBLOCK_SIZE <= GUEST_HLE_SCRATCH_BASE,
               "the memory-block region and the print scratch overlap");
_Static_assert(GUEST_HLE_SCRATCH_BASE + GUEST_HLE_SCRATCH_SIZE <= GUEST_TLS_BASE,
               "the print scratch and the thread-local blocks overlap");
_Static_assert(GUEST_TLS_BASE + GUEST_TLS_SIZE <= GUEST_GXM_OBJECT_BASE,
               "the thread-local blocks and the GXM object zone overlap");

void memory_init(u8* memory);

/* The guest memory region itself, which the allocators in memory.c and mspace.c share: an
 * address the guest hands to an HLE import is an offset into this. */
u8* memory_base(void);

/* The C library's heap. A payload address is what the guest sees; the bookkeeping lives in a
 * 16-byte header in front of it, and adjacency is by address, so `free` can merge neighbours
 * without a second structure to keep in step. */
u32 heap_alloc(u32 size, u32 alignment);
u32 heap_realloc(u32 address, u32 size);
void heap_free(u32 address);
/* Called with a live block's payload range just before the C heap (heap_free) or an mspace (mspace_free,
 * mspace_destroy: the whole arena) releases it; GXM drops the texture descriptors that lived in it. */
extern void (*guest_free_hook)(u32 address, u32 size);
u32 heap_used(void);
u32 heap_peak(void);
u32 heap_block_count(void);

/* Walks the whole heap and checks its own invariants: every block's header is intact, the
 * blocks tile the region exactly, the links ascend, and the live total matches. Called by
 * tests and by the run's report, because an allocator that is subtly wrong is a bug that
 * shows up as unrelated memory corruption a long way from here. Returns 0 when it is sound,
 * or the guest address of the first thing that is not. */
u32 heap_verify(void);

/* The C library's mspace (sceClibMspace*): an allocator over a block of memory the *caller*
 * owns. The handle is the guest address of the block's base; an allocation is a guest address
 * inside that block. See mspace.c. */
u32 mspace_create(u32 base, u32 capacity);
u32 mspace_alloc(u32 handle, u32 size, u32 alignment);
u32 mspace_realloc(u32 handle, u32 address, u32 size);
void mspace_free(u32 handle, u32 address);
u32 mspace_usable_size(u32 handle, u32 address);
u32 mspace_size_of(u32 address);
u32 mspace_destroy(u32 handle);
int mspace_is_empty(u32 handle);
/* Walks the records and checks the block's own invariants; 0 when sound, else the address of
 * the first thing that is not. Called by tests, for the same reason heap_verify is. */
u32 mspace_verify(u32 handle);

/* Returns the block's uid, or 0 when the name is unusable or the region is full. */
u32 memory_alloc_block(const char* name, u32 type, u32 size, u32 alignment);
u32 memory_block_base(u32 uid);
u32 memory_free_block(u32 uid);
u32 memory_find_block(u32 address, u32 size);
u32 memory_block_size(u32 uid);
void memory_report(FILE* out);
u32 memory_health(char* out, size_t size);

#endif
