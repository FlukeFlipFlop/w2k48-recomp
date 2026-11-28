// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

#define _GNU_SOURCE
#include <execinfo.h>
/* Kernel memory blocks: a first-fit allocator with coalescing free regions, because the game
 * does free and reallocate. See memory.h. */
#include "memory.h"
#include "memlife.h"
#include "gxm_live.h"

#include <string.h>

static u8* memory;
/* One mutex per allocator (D71): the C heap and the kernel memory blocks. Re-entrant, innermost. */
static pthread_mutex_t heap_mu = PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP;
static pthread_mutex_t blocks_mu = PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP;

/* ------------------------------------------------------------------ the C heap */

/* Every allocation is preceded by this header, and the blocks are linked in address order -
 * which is what makes merging on free a matter of looking at the next block rather than
 * searching for it. `next` is a *guest* address, not a host pointer, so a guest that scribbles
 * over its own heap cannot turn the runtime into a wild write. */
typedef struct {
    u32 size;               /* payload bytes, excluding this header */
    u32 free;
    u32 next;               /* the block physically after this one, or 0 */
    u32 magic;              /* catches a free() of something that was never allocated */
} HeapHeader;

#define HEAP_MAGIC 0x57414832u       /* 'WAH2' */
#define HEAP_HEADER 16u
#define HEAP_ALIGN 16u
static u32 heap_frontier;
static u32 heap_live;
static u32 heap_high_water;
static u32 heap_blocks;

static HeapHeader* heap_header(u32 payload) {
    return (HeapHeader*)(memory + payload - HEAP_HEADER);
}

static u32 heap_carve(u32 size) {
    const u32 aligned = (size + HEAP_ALIGN - 1) & ~(HEAP_ALIGN - 1);
    if ((u64)heap_frontier + aligned + HEAP_HEADER > GUEST_HLE_HEAP_BASE + GUEST_HLE_HEAP_SIZE) {
        return 0;
    }
    const u32 header_at = heap_frontier;
    const u32 payload = header_at + HEAP_HEADER;
    HeapHeader* header = (HeapHeader*)(memory + header_at);
    header->size = aligned;
    header->free = 0;
    header->next = 0;
    header->magic = HEAP_MAGIC;
    heap_frontier = payload + aligned;
    heap_blocks++;
    return payload;
}

u32 heap_alloc(u32 size, u32 alignment) {
    GUEST_MU_SCOPE(heap_mu);
    if (memory == NULL || size == 0 || size > GUEST_HLE_HEAP_SIZE / 2) {
        return 0;
    }
    if (alignment < HEAP_ALIGN || alignment > 0x10000 || (alignment & (alignment - 1)) != 0) {
        alignment = HEAP_ALIGN;
    }
    const u32 needed = (size + alignment - 1) & ~(alignment - 1);
    /* First fit over the blocks that are free, then the frontier. A free block that is much
     * larger than the request is split, so that a big block freed once can serve many small
     * allocations. */
    for (u32 at = GUEST_HLE_HEAP_BASE; at != 0 && at < heap_frontier;) {
        HeapHeader* header = (HeapHeader*)(memory + at);
        if (header->magic != HEAP_MAGIC) {
            break;
        }
        if (header->free && header->size >= needed + HEAP_ALIGN + HEAP_ALIGN) {
            const u32 payload = at + HEAP_HEADER;
            HeapHeader* split = (HeapHeader*)(memory + payload + needed);
            split->size = header->size - needed - HEAP_HEADER;
            split->free = 1;
            split->next = header->next;
            split->magic = HEAP_MAGIC;
            header->size = needed;
            header->free = 0;
            header->next = payload + needed;
            heap_live += needed;
            if (heap_live > heap_high_water) {
                heap_high_water = heap_live;
            }
            return payload;
        }
        if (header->free && header->size >= needed) {
            header->free = 0;
            heap_live += header->size;
            if (heap_live > heap_high_water) {
                heap_high_water = heap_live;
            }
            return at + HEAP_HEADER;
        }
        at = header->next;
    }
    const u32 payload = heap_carve(size);
    if (payload == 0) {
        return 0;
    }
    if (payload - HEAP_HEADER != GUEST_HLE_HEAP_BASE) {
        /* Link the new block after the last one, so the walk above covers everything. */
        for (u32 at = GUEST_HLE_HEAP_BASE; at < heap_frontier;) {
            HeapHeader* header = (HeapHeader*)(memory + at);
            if (header->magic != HEAP_MAGIC) {
                break;
            }
            if (header->next == 0) {
                header->next = payload - HEAP_HEADER;
                break;
            }
            at = header->next;
        }
    }
    heap_live += heap_header(payload)->size;
    if (heap_live > heap_high_water) {
        heap_high_water = heap_live;
    }
    return payload;
}

void (*guest_free_hook)(u32 address, u32 size);

/* The block's size when `address` is a live block the heap would free, else 0. */
static u32 heap_live_block_size(u32 address) {
    if (address == 0 || memory == NULL) {
        return 0;
    }
    if (address < GUEST_HLE_HEAP_BASE + HEAP_HEADER || address >= heap_frontier) {
        return 0;
    }
    const HeapHeader* header = heap_header(address);
    if (header->magic != HEAP_MAGIC) {
        return 0;
    }
    if (header->free) {
        return 0;                       /* a double free is ignored, not acted on */
    }
    return header->size;
}

void heap_free(u32 address) {
    /* The hook (GXM drops the texture descriptors that lived in the block) takes the BKL and the gxm
     * mutex, which are OUTER to the heap lock, so it runs with no heap lock held: look, release, call,
     * then take the lock again and free (the checks are repeated: the block cannot have been freed
     * meanwhile unless the guest frees one block from two threads, which was a bug before). */
    if (guest_free_hook != NULL) {
        u32 size;
        {
            GUEST_MU_SCOPE(heap_mu);
            size = heap_live_block_size(address);
        }
        if (size == 0) {
            return;
        }
        guest_free_hook(address, size);      /* before the block can be merged or reused */
    }
    GUEST_MU_SCOPE(heap_mu);
    if (heap_live_block_size(address) == 0) {
        return;
    }
    HeapHeader* header = heap_header(address);
    header->free = 1;
    heap_live -= header->size;
    /* Merge with the block before this one, if it is free: freeing in allocation order is as
     * common as freeing in reverse, and without this the region would end up as a run of
     * adjacent free blocks that only a large request can use. */
    for (u32 at = GUEST_HLE_HEAP_BASE; at != 0 && at < address - HEAP_HEADER;) {
        HeapHeader* previous = (HeapHeader*)(memory + at);
        if (previous->magic != HEAP_MAGIC) {
            break;
        }
        if (previous->next == address - HEAP_HEADER) {
            if (previous->free) {
                previous->size += HEAP_HEADER + header->size;
                previous->next = header->next;
                header->magic = 0;
                heap_blocks--;
                header = previous;
            }
            break;
        }
        at = previous->next;
    }
    /* Then merge with the next block while it is free. */
    while (header->next != 0 && header->next < heap_frontier) {
        HeapHeader* next = (HeapHeader*)(memory + header->next);
        if (next->magic != HEAP_MAGIC || !next->free) {
            break;
        }
        header->size += HEAP_HEADER + next->size;
        header->next = next->next;
        next->magic = 0;
        heap_blocks--;
    }
}

/* The part of realloc that holds the heap lock. When the block has to move, the old one is not freed
 * here but handed back in `*free_after`: heap_free calls the free hook, which must run with no
 * heap lock held. */
static u32 heap_realloc_locked(u32 address, u32 size, u32* free_after) {
    HeapHeader* header = heap_header(address);
    if (header->magic != HEAP_MAGIC) {
        return heap_alloc(size, HEAP_ALIGN);
    }
    const u32 aligned = (size + HEAP_ALIGN - 1) & ~(HEAP_ALIGN - 1);
    if (header->size >= aligned) {
        return address;
    }
    /* Grow in place when the next block is free and big enough: a growing buffer (a log, a
     * frame's worth of vertices) is the common case for realloc. */
    if (header->next != 0 && header->next < heap_frontier) {
        HeapHeader* next = (HeapHeader*)(memory + header->next);
        if (next->magic == HEAP_MAGIC && next->free &&
            header->size + HEAP_HEADER + next->size >= aligned) {
            /* The merged payload is old + header + next. Split off a remainder only when it can
             * hold a header and a minimal payload; otherwise absorb it all (the old code let
             * `rest->size` wrap to ~4 GB or produced a zero-size free block). */
            const u32 merged = header->size + HEAP_HEADER + next->size;
            const u32 old_size = header->size;
            const u32 following = next->next;
            next->magic = 0;
            if (merged - aligned >= HEAP_HEADER + HEAP_ALIGN) {
                HeapHeader* rest = (HeapHeader*)(memory + address + aligned);
                rest->size = merged - aligned - HEAP_HEADER;
                rest->free = 1;
                rest->next = following;
                rest->magic = HEAP_MAGIC;
                header->size = aligned;
                header->next = address + aligned;
            } else {
                header->size = merged;
                header->next = following;
                heap_blocks--;
            }
            const u32 extra = header->size - old_size;
            heap_live += extra;
            if (heap_live > heap_high_water) {
                heap_high_water = heap_live;
            }
            return address;
        }
    }
    const u32 fresh = heap_alloc(size, HEAP_ALIGN);
    if (fresh == 0) {
        return 0;
    }
    const u32 copy = header->size < size ? header->size : size;
    memcpy(memory + fresh, memory + address, copy);
    *free_after = address;
    return fresh;
}

u32 heap_realloc(u32 address, u32 size) {
    if (address == 0) {
        return heap_alloc(size, HEAP_ALIGN);
    }
    if (size == 0) {
        heap_free(address);
        return 0;
    }
    u32 free_after = 0;
    u32 result;
    {
        GUEST_MU_SCOPE(heap_mu);
        result = heap_realloc_locked(address, size, &free_after);
    }
    if (free_after != 0) {
        heap_free(free_after);
    }
    return result;
}

u32 heap_used(void) {
    GUEST_MU_SCOPE(heap_mu);
    return heap_live;
}
u32 heap_peak(void) {
    GUEST_MU_SCOPE(heap_mu);
    return heap_high_water;
}

/* Counting by walking rather than maintaining a counter: the count is then wrong only if the
 * structure is, which is a bug worth finding rather than hiding. */
u32 heap_block_count(void) {
    GUEST_MU_SCOPE(heap_mu);
    u32 count = 0;
    for (u32 at = GUEST_HLE_HEAP_BASE; at < heap_frontier;) {
        const HeapHeader* header = (const HeapHeader*)(memory + at);
        if (header->magic != HEAP_MAGIC) {
            break;
        }
        count++;
        if (header->next == 0) {
            break;
        }
        at = header->next;
    }
    return count;
}

u32 heap_verify(void) {
    GUEST_MU_SCOPE(heap_mu);
    if (memory == NULL) {
        return 0;
    }
    u32 at = GUEST_HLE_HEAP_BASE;
    u32 live = 0;
    u32 previous_end = GUEST_HLE_HEAP_BASE;
    while (at != 0 && at < heap_frontier) {
        const HeapHeader* header = (const HeapHeader*)(memory + at);
        if (header->magic != HEAP_MAGIC) {
            return at;                          /* a header that was overwritten */
        }
        if ((at & 15u) != 0) {
            return at;                          /* a block that is not aligned */
        }
        if (at != previous_end) {
            return at;                          /* a gap, or two blocks claiming one address */
        }
        if (header->size == 0 || (header->size & 15u) != 0) {
            return at;
        }
        if (at + HEAP_HEADER + header->size > heap_frontier) {
            return at;                          /* a block that runs past the end */
        }
        if (!header->free) {
            live += header->size;
        }
        previous_end = at + HEAP_HEADER + header->size;
        at = header->next;
    }
    if (previous_end != heap_frontier) {
        return previous_end;                    /* the chain does not cover the region */
    }
    return (live == heap_live) ? 0 : heap_live;
}

#define MEMBLOCK_MAX 64
#define MEMBLOCK_NAME_MAX 32

typedef struct {
    int used;
    u32 uid;
    u32 base;
    u32 size;
    u32 type;
    char name[MEMBLOCK_NAME_MAX];
} MemBlock;

/* A region the allocator has given back. Holes are merged when they touch, which is what
 * keeps a long run of allocate/free-of-the-same-size from fragmenting the whole area. */
typedef struct {
    int used;
    u32 base;
    u32 size;
} MemHole;

#define MEMHOLE_MAX 64

static MemBlock blocks[MEMBLOCK_MAX];
static MemHole holes[MEMHOLE_MAX];
static u32 frontier;                   /* the end of what has ever been handed out */
static u32 next_uid = 0x00010001u;
static u32 total_allocated;
static u32 peak_allocated;
static u32 allocations;

static void hole_insert(u32 base, u32 size) {
    int slot = -1;
    for (int index = 0; index < MEMHOLE_MAX; index++) {
        if (!holes[index].used) {
            slot = index;
            break;
        }
    }
    if (slot < 0) {
        return;                 /* nothing to record: the region simply leaks */
    }
    holes[slot].used = 1;
    holes[slot].base = base;
    holes[slot].size = size;

    /* Merge with the neighbours so that repeated allocate/free of one size keeps working. */
    for (int index = 0; index < MEMHOLE_MAX; index++) {
        if (!holes[index].used || index == slot) {
            continue;
        }
        if (holes[index].base + holes[index].size == holes[slot].base) {
            holes[slot].base = holes[index].base;
            holes[slot].size += holes[index].size;
            holes[index].used = 0;
        } else if (holes[slot].base + holes[slot].size == holes[index].base) {
            holes[slot].size += holes[index].size;
            holes[index].used = 0;
        }
    }
}

u8* memory_base(void) { return memory; }

/* The read watch (`W2048_WATCH_READ=<hex>[:len]`, see guest.h): the address, and a handler that
 * prints the guest PC and the host call chain - the emitted blocks are C functions with symbol
 * names, so the chain names the function that read it.
 *
 * Report each (guest PC, offset) once. A plain cap is useless for a struct watch: an object is read
 * by its constructor a handful of times before the layout step that matters, so the first 24 hits
 * are always the same three blocks and the interesting reader never appears. Deduplicating costs a
 * linear scan of a small table and keeps the report a *list of readers*. */
#define WATCH_READ_DISTINCT 512
u32 w2048_watch_read;
u32 w2048_watch_read_size = 4;
static u32 watch_read_hits;
static u32 watch_read_reported;
static struct { u32 pc; u32 offset; u32 size; } watch_read_seen[WATCH_READ_DISTINCT];

void w2048_watch_read_hit(GuestCtx* c, u32 addr, u32 size, const char* what) {
    watch_read_hits++;
    const u32 offset = (addr > w2048_watch_read ? addr : w2048_watch_read) - w2048_watch_read;
    for (u32 index = 0; index < watch_read_reported; index++) {
        if (watch_read_seen[index].pc == c->r[15] && watch_read_seen[index].offset == offset &&
            watch_read_seen[index].size == size) {
            return;
        }
    }
    if (watch_read_reported == WATCH_READ_DISTINCT) {
        return;
    }
    watch_read_seen[watch_read_reported].pc = c->r[15];
    watch_read_seen[watch_read_reported].offset = offset;
    watch_read_seen[watch_read_reported].size = size;
    watch_read_reported++;
    void* frames[8];
    const int count = backtrace(frames, 8);
    /* Which watched field the access touched, in the watch's own coordinates. */
    u32 first = addr > w2048_watch_read ? addr : w2048_watch_read;
    u32 last = (addr + size - 1u) < (w2048_watch_read + w2048_watch_read_size - 1u)
                   ? (addr + size - 1u)
                   : (w2048_watch_read + w2048_watch_read_size - 1u);
    u32 value = 0;
    memcpy(&value, c->mem + first, sizeof value);
    fprintf(stderr, "read-watch: #%u %s 0x%08x+%u covers +0x%x..+0x%x = 0x%08x guest-pc 0x%08x "
                    "block %s (of %u hits)\n", watch_read_reported, what, addr, size,
            offset, last - w2048_watch_read, value, c->r[15],
            c->last_block != NULL ? c->last_block : "?", watch_read_hits);
    char** names = backtrace_symbols(frames, count);
    for (int index = 0; names != NULL && index < count; index++) {
        fprintf(stderr, "    %s\n", names[index]);
    }
    free(names);
}

void memory_init(u8* guest_memory) {
    memory = guest_memory;
    heap_frontier = GUEST_HLE_HEAP_BASE;
    heap_live = 0;
    heap_high_water = 0;
    heap_blocks = 0;
    memset(blocks, 0, sizeof blocks);
    memset(holes, 0, sizeof holes);
    next_uid = 0x00010001u;
    frontier = GUEST_MEMBLOCK_BASE;
    total_allocated = 0;
    peak_allocated = 0;
    allocations = 0;
    /* The live renderer protects guest pages to track GPU writes and can only unprotect a page its
     * own allocator has heard of, so the zones this runtime owns are declared to it once, here. */
    gxm_live_reserve(GUEST_HLE_HEAP_BASE, GUEST_HLE_HEAP_SIZE);
    gxm_live_reserve(GUEST_MEMBLOCK_BASE, GUEST_MEMBLOCK_SIZE);
    gxm_live_reserve(GUEST_HLE_SCRATCH_BASE, GUEST_HLE_SCRATCH_SIZE);
    /* The per-thread TLS blocks are guest memory the guest writes through TPIDRURO, so a live run
     * must know about them: a write at 0x80000000 - where a bogus thread pointer sent one - was
     * exactly what ANOM-036's trap was. */
    gxm_live_reserve(GUEST_TLS_BASE, GUEST_TLS_SIZE);
}

/* The zero fill of a new block (tens of MB, plus the page faults of a protected range) runs after blocks_mu is dropped: the block
 * is not visible to the guest before this call returns its uid, so nobody can touch it meanwhile, and a long fill under the lock
 * (and the BKL above it) stalled every other runner (D71 part 0: 47 ms max). */
static u32 memory_alloc_block_locked(const char* name, u32 type, u32 size, u32 alignment, u32* zero_base, u32* zero_size) {
    GUEST_MU_SCOPE(blocks_mu);
    if (size == 0 || size > GUEST_MEMBLOCK_SIZE) {
        return 0;
    }
    if (alignment < 16 || alignment > 0x1000000) {
        alignment = 16;         /* the API's own default alignment */
    }
    const u32 aligned_size = (size + alignment - 1) & ~(alignment - 1);

    for (int index = 0; index < MEMBLOCK_MAX; index++) {
        if (blocks[index].used) {
            continue;
        }
        /* First fit, then the frontier. A hole that is too small stays in the list: it may
         * fit a later, smaller block. */
        u32 base = 0;
        for (int hole = 0; hole < MEMHOLE_MAX; hole++) {
            if (holes[hole].used && holes[hole].size >= aligned_size &&
                (holes[hole].base & (alignment - 1)) == 0) {
                base = holes[hole].base;
                const u32 remaining = holes[hole].size - aligned_size;
                holes[hole].base += aligned_size;
                holes[hole].size = remaining;
                if (remaining == 0) {
                    holes[hole].used = 0;
                }
                break;
            }
        }
        if (base == 0) {
            const u32 aligned_frontier = (frontier + alignment - 1) & ~(alignment - 1);
            if (aligned_frontier + aligned_size > GUEST_MEMBLOCK_BASE + GUEST_MEMBLOCK_SIZE) {
                char message[128];
                snprintf(message, sizeof message,
                         "kernel memory blocks exhausted: %u bytes requested, %u of %u bytes in "
                         "use by %u blocks", size, total_allocated, GUEST_MEMBLOCK_SIZE,
                         allocations);
                fprintf(stderr, "memory: %s\n", message);
                return 0;
            }
            base = aligned_frontier;
            frontier = aligned_frontier + aligned_size;
        }

        memset(&blocks[index], 0, sizeof blocks[index]);
        blocks[index].used = 1;
        blocks[index].uid = next_uid++;
        blocks[index].base = base;
        blocks[index].size = aligned_size;
        blocks[index].type = type;
        if (name != NULL) {
            strncpy(blocks[index].name, name, MEMBLOCK_NAME_MAX - 1);
        }
        total_allocated += aligned_size;
        if (total_allocated > peak_allocated) {
            peak_allocated = total_allocated;
        }
        allocations++;
        /* The contract is that a block's memory is zeroed. */
        if (memory != NULL && (u64)base + aligned_size <= GUEST_MEMORY_SIZE) {
            *zero_base = base;
            *zero_size = aligned_size;
        }
        memlife_block_alloc(blocks[index].uid, base, aligned_size, name, type);
        return blocks[index].uid;
    }
    return 0;
}

u32 memory_alloc_block(const char* name, u32 type, u32 size, u32 alignment) {
    u32 zero_base = 0, zero_size = 0;
    const u32 uid = memory_alloc_block_locked(name, type, size, alignment, &zero_base, &zero_size);
    if (zero_size != 0) {
        memset(memory + zero_base, 0, zero_size);
    }
    return uid;
}

u32 memory_block_base(u32 uid) {
    GUEST_MU_SCOPE(blocks_mu);
    for (int index = 0; index < MEMBLOCK_MAX; index++) {
        if (blocks[index].used && blocks[index].uid == uid) {
            return blocks[index].base;
        }
    }
    return 0;
}

u32 memory_block_size(u32 uid) {
    GUEST_MU_SCOPE(blocks_mu);
    for (int index = 0; index < MEMBLOCK_MAX; index++) {
        if (blocks[index].used && blocks[index].uid == uid) {
            return blocks[index].size;
        }
    }
    return 0;
}

u32 memory_free_block(u32 uid) {
    GUEST_MU_SCOPE(blocks_mu);
    for (int index = 0; index < MEMBLOCK_MAX; index++) {
        if (blocks[index].used && blocks[index].uid == uid) {
            total_allocated -= blocks[index].size;
            memlife_block_free(uid, blocks[index].base, blocks[index].size);
            hole_insert(blocks[index].base, blocks[index].size);
            blocks[index].used = 0;
            return 0;
        }
    }
    return 1;
}

/* "Which block is this address in": the reverse lookup GXM-adjacent code uses to find out
 * who owns a buffer it was handed. */
u32 memory_find_block(u32 address, u32 size) {
    GUEST_MU_SCOPE(blocks_mu);
    for (int index = 0; index < MEMBLOCK_MAX; index++) {
        if (!blocks[index].used) {
            continue;
        }
        if (address >= blocks[index].base && address < blocks[index].base + blocks[index].size) {
            if (size == 0 || address + size <= blocks[index].base + blocks[index].size) {
                return blocks[index].uid;
            }
        }
    }
    return 0;
}

void memory_report(FILE* out) {
    GUEST_MU_SCOPE(blocks_mu);
    u32 live = 0;
    if (heap_blocks != 0) {
        const u32 broken = heap_verify();
        fprintf(out, "c heap          : %u bytes in use, %u peak, %u blocks%s\n", heap_live,
                heap_high_water, heap_block_count(),
                broken == 0 ? "" : " (STRUCTURE CHECK FAILED)");
    }
    for (int index = 0; index < MEMBLOCK_MAX; index++) {
        live += blocks[index].used;
    }
    if (allocations != 0) {
        fprintf(out, "mem blocks      : %u allocated, %u live, %u bytes in use, %u peak\n",
                allocations, live, total_allocated, peak_allocated);
    }
}

/* One line for the pacing log: the C heap and the kernel memory blocks as they stand now. A line per
 * ~1500 frames shows whether either keeps growing across race transitions, which a crash or a
 * corrupted frame an hour in would otherwise be the first sign of. Returns the guest address of the
 * first broken heap structure (0 when sound) so the caller can warn. */
u32 memory_health(char* out, size_t size) {
    GUEST_MU_SCOPE(blocks_mu);
    u32 live = 0;
    for (int index = 0; index < MEMBLOCK_MAX; index++) {
        live += blocks[index].used;
    }
    const u32 broken = heap_blocks != 0 ? heap_verify() : 0;
    snprintf(out, size,
             "[mem] heap: %u bytes in use, %u peak, %u blocks%s | memblocks: %u live, %u bytes in use, "
             "%u peak, %u allocated so far",
             heap_live, heap_high_water, heap_block_count(), broken == 0 ? "" : " (STRUCTURE CHECK FAILED)",
             live, total_allocated, peak_allocated, allocations);
    return broken;
}
