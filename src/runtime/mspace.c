// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

#define _GNU_SOURCE
/* The C library's *mspace*: newlib's allocator over a block of memory the caller owns.
 *
 * sceClibMspaceCreate(base, size) builds an allocator inside `base` and returns a handle to
 * it; every sceClibMspaceMalloc/Free/... takes that handle. The game uses it exactly as the
 * header describes - it allocates a buffer of its own, then lets the library carve it up -
 * so this cannot be answered with the runtime's own heap: a handle is a guest address, and
 * an allocation must land inside the block the guest handed over (the guest reads and writes
 * that memory directly).
 *
 * The layout inside the block is ours, not the console's, because the handle is opaque: the
 * guest only passes it back. That is the one freedom here, and it is why the block's own
 * bookkeeping is a header at its base and 16-byte HeapHeader-like records in front of each
 * payload, address-ordered and linked by `next` so a walk needs no arithmetic on sizes.
 *
 * Vita3K answers these calls with newlib's mspace (mspace_malloc over the guest base), which
 * is the same contract. Nothing here needs to match its *layout*; what has to match is that
 * an allocation inside the block is usable, freeable, and never overlaps another.
 * Reference: vita-headers `psp2/kernel/clib.h`, and Vita3K SceLibKernel's sceClibMspace*. */
#include "memory.h"

#include <string.h>

/* One mutex for the mspace allocator (D71), re-entrant, innermost (memory.h). The free hook runs
 * outside it (mspace_free, mspace_destroy). */
static pthread_mutex_t mspace_mu = PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP;

#define MSPACE_MAGIC 0x57534d50u        /* 'WSMP' */
#define MSPACE_BLOCK_MAGIC 0x57534d42u  /* 'WSMB' */
#define MSPACE_ALIGN 16u
#define MSPACE_HEADER 16u

typedef struct {
    u32 magic;
    u32 limit;      /* one past the last byte of the caller's block */
    u32 first;      /* address of the first block record, or 0 */
    u32 top;        /* the first byte never handed out */
    u32 live;       /* payload bytes currently allocated */
    u32 blocks;     /* live allocations */
    u32 peak;
    u32 guard;
} Mspace;

typedef struct {
    u32 size;       /* payload bytes, 16-byte multiple */
    u32 free;
    u32 next;       /* the next record in address order, or 0 */
    u32 magic;
} MspaceBlock;

static Mspace* mspace_at(u32 handle) {
    if (memory_base() == NULL || handle == 0) {
        return NULL;
    }
    Mspace* space = (Mspace*)(memory_base() + handle);
    if (space->magic != MSPACE_MAGIC || space->guard != ~MSPACE_MAGIC) {
        return NULL;
    }
    if (handle + sizeof(Mspace) > space->limit) {
        return NULL;
    }
    return space;
}

u32 mspace_create(u32 base, u32 capacity) {
    GUEST_MU_SCOPE(mspace_mu);
    if (memory_base() == NULL || base == 0 || capacity < sizeof(Mspace) + 2 * (MSPACE_HEADER + MSPACE_ALIGN)) {
        return 0;
    }
    if ((u64)base + capacity > GUEST_MEMORY_SIZE || (u64)base + capacity > 0x100000000ull) {
        return 0;
    }
    Mspace* space = (Mspace*)(memory_base() + base);
    memset(space, 0, sizeof *space);
    space->magic = MSPACE_MAGIC;
    space->guard = ~MSPACE_MAGIC;
    space->limit = base + capacity;
    space->first = 0;
    space->top = (base + (u32)sizeof(Mspace) + MSPACE_ALIGN - 1u) & ~(MSPACE_ALIGN - 1u);
    return base;
}

/* Link `record` into the address-ordered chain, so a walk from `first` visits every record
 * in ascending order - which is what makes a first-fit pass deterministic. */
static void mspace_link(Mspace* space, u32 record) {
    MspaceBlock* block = (MspaceBlock*)(memory_base() + record);
    u32 previous = 0;
    u32 at = space->first;
    while (at != 0 && at < record) {
        previous = at;
        at = ((MspaceBlock*)(memory_base() + at))->next;
    }
    block->next = at;
    if (previous == 0) {
        space->first = record;
    } else {
        ((MspaceBlock*)(memory_base() + previous))->next = record;
    }
}

u32 mspace_alloc(u32 handle, u32 size, u32 alignment) {
    GUEST_MU_SCOPE(mspace_mu);
    Mspace* space = mspace_at(handle);
    if (space == NULL || size == 0) {
        return 0;
    }
    if (alignment < MSPACE_ALIGN || alignment > 0x10000 || (alignment & (alignment - 1)) != 0) {
        alignment = MSPACE_ALIGN;
    }
    /* A size out of the guest's own arithmetic can be nonsense, and rounding it up to the
     * alignment would wrap it to zero and "succeed" with a block of no bytes. */
    if (size > 0x7fffffffu) {
        return 0;
    }
    const u32 needed = (size + MSPACE_ALIGN - 1u) & ~(MSPACE_ALIGN - 1u);

    /* First fit over the records that are free. A free record that fits only when it is
     * split is split, so a large block freed once can serve many small requests. */
    for (u32 at = space->first; at != 0;) {
        MspaceBlock* block = (MspaceBlock*)(memory_base() + at);
        if (block->magic != MSPACE_BLOCK_MAGIC) {
            break;
        }
        const u32 payload = at + MSPACE_HEADER;
        if (block->free && (payload & (alignment - 1u)) == 0) {
            if (block->size >= needed + MSPACE_HEADER + MSPACE_ALIGN) {
                MspaceBlock* split =
                    (MspaceBlock*)(memory_base() + payload + needed);
                split->size = block->size - needed - MSPACE_HEADER;
                split->free = 1;
                split->next = block->next;
                split->magic = MSPACE_BLOCK_MAGIC;
                block->size = needed;
                block->free = 0;
                block->next = payload + needed;
                space->live += needed;
                if (space->live > space->peak) {
                    space->peak = space->live;
                }
                space->blocks++;
                return payload;
            }
            if (block->size >= needed) {
                block->free = 0;
                space->live += block->size;
                if (space->live > space->peak) {
                    space->peak = space->live;
                }
                space->blocks++;
                return payload;
            }
        }
        at = block->next;
    }

    /* Then the frontier. The record sits immediately before the payload, so the payload is
     * where the alignment puts it and `payload - 16` always finds the record again. */
    const u32 payload = (space->top + MSPACE_HEADER + alignment - 1u) & ~(alignment - 1u);
    const u32 record = payload - MSPACE_HEADER;
    if ((u64)payload + needed > space->limit) {
        return 0;
    }
    MspaceBlock* block = (MspaceBlock*)(memory_base() + record);
    block->size = needed;
    block->free = 0;
    block->next = 0;
    block->magic = MSPACE_BLOCK_MAGIC;
    space->top = payload + needed;
    mspace_link(space, record);
    space->live += needed;
    if (space->live > space->peak) {
        space->peak = space->live;
    }
    space->blocks++;
    return payload;
}

/* The exported usable-size call takes only the pointer, so the record in front of it has to
 * be enough: that is why a payload is always exactly MSPACE_HEADER bytes past its record. */
u32 mspace_size_of(u32 address) {
    GUEST_MU_SCOPE(mspace_mu);
    if (memory_base() == NULL || address < MSPACE_HEADER) {
        return 0;
    }
    const MspaceBlock* block = (const MspaceBlock*)(memory_base() + address - MSPACE_HEADER);
    if (block->magic != MSPACE_BLOCK_MAGIC) {
        return 0;
    }
    return block->size;
}

u32 mspace_usable_size(u32 handle, u32 address) {
    GUEST_MU_SCOPE(mspace_mu);
    Mspace* space = mspace_at(handle);
    if (space == NULL || address == 0) {
        return 0;
    }
    MspaceBlock* block = (MspaceBlock*)(memory_base() + address - MSPACE_HEADER);
    if (block->magic != MSPACE_BLOCK_MAGIC) {
        return 0;
    }
    return block->size;
}

/* The size of the live block at `address` in the space, else 0 (the caller holds mspace_mu). */
static u32 mspace_live_block_size(u32 handle, u32 address) {
    Mspace* space = mspace_at(handle);
    if (space == NULL || address == 0) {
        return 0;
    }
    const u32 record = address - MSPACE_HEADER;
    if (record < handle + sizeof(Mspace) || record + MSPACE_HEADER > space->limit) {
        return 0;
    }
    const MspaceBlock* block = (const MspaceBlock*)(memory_base() + record);
    if (block->magic != MSPACE_BLOCK_MAGIC || block->free) {
        return 0;                       /* a double free is ignored, not acted on */
    }
    return block->size;
}

void mspace_free(u32 handle, u32 address) {
    if (guest_free_hook != NULL) {
        /* The hook takes the BKL and gxm mutex, outer to this lock: call it with no mspace lock held. */
        u32 size;
        {
            GUEST_MU_SCOPE(mspace_mu);
            size = mspace_live_block_size(handle, address);
        }
        if (size == 0) {
            return;
        }
        guest_free_hook(address, size);
    }
    GUEST_MU_SCOPE(mspace_mu);
    if (mspace_live_block_size(handle, address) == 0) {
        return;
    }
    Mspace* space = mspace_at(handle);
    const u32 record = address - MSPACE_HEADER;
    MspaceBlock* block = (MspaceBlock*)(memory_base() + record);
    block->free = 1;
    space->live -= block->size;
    space->blocks--;

    /* Merge with the record before this one while both are free and physically adjacent. */
    u32 previous = 0;
    for (u32 at = space->first; at != 0 && at < record;) {
        previous = at;
        at = ((MspaceBlock*)(memory_base() + at))->next;
    }
    if (previous != 0) {
        MspaceBlock* before = (MspaceBlock*)(memory_base() + previous);
        if (before->free && before->magic == MSPACE_BLOCK_MAGIC &&
            previous + MSPACE_HEADER + before->size == record) {
            before->size += MSPACE_HEADER + block->size;
            before->next = block->next;
            block->magic = 0;
            block = before;
        }
    }
    /* Then with the record after it. */
    while (block->next != 0 && block->next <= space->limit) {
        MspaceBlock* next = (MspaceBlock*)(memory_base() + block->next);
        if (next->magic != MSPACE_BLOCK_MAGIC || !next->free) {
            break;
        }
        block->size += MSPACE_HEADER + next->size;
        block->next = next->next;
        next->magic = 0;
    }
}

u32 mspace_realloc(u32 handle, u32 address, u32 size) {
    if (address == 0) {
        return mspace_alloc(handle, size, MSPACE_ALIGN);
    }
    if (size == 0) {
        mspace_free(handle, address);
        return 0;
    }
    const u32 old = mspace_usable_size(handle, address);
    if (old == 0) {
        return 0;
    }
    const u32 needed = (size + MSPACE_ALIGN - 1u) & ~(MSPACE_ALIGN - 1u);
    if (old >= needed) {
        return address;                 /* the block is already big enough */
    }
    const u32 moved = mspace_alloc(handle, size, MSPACE_ALIGN);
    if (moved == 0) {
        return 0;
    }
    memcpy(memory_base() + moved, memory_base() + address, old);
    mspace_free(handle, address);
    return moved;
}

u32 mspace_destroy(u32 handle) {
    u32 span = 0;
    {
        GUEST_MU_SCOPE(mspace_mu);
        const Mspace* space = mspace_at(handle);
        if (space == NULL) {
            return 0;
        }
        span = space->limit - handle;
    }
    if (guest_free_hook != NULL) {
        guest_free_hook(handle, span);      /* outside the lock: the hook takes the BKL and gxm mutex */
    }
    GUEST_MU_SCOPE(mspace_mu);
    Mspace* space = mspace_at(handle);
    if (space != NULL) {
        space->magic = 0;
    }
    return 0;
}

int mspace_is_empty(u32 handle) {
    GUEST_MU_SCOPE(mspace_mu);
    const Mspace* space = mspace_at(handle);
    if (space == NULL) {
        return 0;
    }
    return space->blocks == 0;
}

u32 mspace_verify(u32 handle) {
    GUEST_MU_SCOPE(mspace_mu);
    Mspace* space = mspace_at(handle);
    if (space == NULL) {
        return handle;
    }
    u32 live = 0;
    u32 blocks = 0;
    u32 previous = 0;
    for (u32 at = space->first; at != 0;) {
        if (at < handle + (u32)sizeof(Mspace) || at + MSPACE_HEADER > space->limit) {
            return at;
        }
        if (previous != 0 && at <= previous) {
            return at;
        }
        MspaceBlock* block = (MspaceBlock*)(memory_base() + at);
        if (block->magic != MSPACE_BLOCK_MAGIC) {
            return at;
        }
        if (at + MSPACE_HEADER + block->size > space->limit) {
            return at;
        }
        live += block->free ? 0 : block->size;
        blocks += block->free ? 0 : 1;
        previous = at;
        at = block->next;
    }
    if (live != space->live || blocks != space->blocks) {
        return handle;
    }
    if (space->top > space->limit) {
        return handle;
    }
    return 0;
}
