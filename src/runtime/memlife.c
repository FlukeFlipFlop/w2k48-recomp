// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

/* See memlife.h. */
#include "memlife.h"
#include "gxm_live.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ML_BLOCKS 128
#define ML_MAPS 1024
#define ML_RETIRED 512

typedef struct { int used; uint32_t base, size, uid; char name[24]; } MlRange;
typedef struct { int kind; uint32_t base, size, uid, frame; } MlRetired;   /* kind: 'B' block, 'M' map */

static MlRange blocks[ML_BLOCKS];
static MlRange maps[ML_MAPS];
static MlRetired retired[ML_RETIRED];
static unsigned retired_at;
static int enabled = -1;
static unsigned long events;

int memlife_on(void) {
    if (enabled < 0) {
        const char *v = getenv("W2048_TRACE_MEMLIFE");
        enabled = (v != NULL && v[0] != '\0' && v[0] != '0');
    }
    return enabled;
}

static unsigned frame_now(void) { return gxm_live_get_frame(); }

static uint32_t ov_lo(uint32_t a, uint32_t as, uint32_t b, uint32_t bs, uint32_t *hi) {
    const uint64_t lo = a > b ? a : b;
    const uint64_t h = ((uint64_t)a + as < (uint64_t)b + bs) ? (uint64_t)a + as : (uint64_t)b + bs;
    if (h <= lo) { return 0; }
    *hi = (uint32_t)h;
    return (uint32_t)lo;
}

static void retire(int kind, uint32_t base, uint32_t size, uint32_t uid) {
    MlRetired *r = &retired[retired_at++ % ML_RETIRED];
    r->kind = kind; r->base = base; r->size = size; r->uid = uid; r->frame = frame_now();
}

/* Overlaps of [base, base+size) with the live blocks, the live maps and the retired ring. `skip_*` leave out
 * the range's own table (a block against blocks is a bug, a map against its own block is the normal case). */
static void report(const char *tag, uint32_t base, uint32_t size, int against_blocks, int against_maps, int retired_kind) {
    uint32_t hi;
    if (against_maps) {
        for (int i = 0; i < ML_MAPS; i++) {
            if (!maps[i].used) continue;
            const uint32_t lo = ov_lo(base, size, maps[i].base, maps[i].size, &hi);
            if (hi > lo && lo != 0) {
                fprintf(stderr, "[memlife]   !! %s overlaps LIVE map 0x%08x +0x%x (%s) over 0x%08x..0x%08x%s\n", tag, maps[i].base,
                        maps[i].size, maps[i].name, lo, hi, (maps[i].base == base && maps[i].size == size) ? " (identical)" : "");
            }
        }
    }
    if (against_blocks) {
        for (int i = 0; i < ML_BLOCKS; i++) {
            if (!blocks[i].used) continue;
            const uint32_t lo = ov_lo(base, size, blocks[i].base, blocks[i].size, &hi);
            if (hi > lo && lo != 0) {
                fprintf(stderr, "[memlife]   !! %s overlaps LIVE block uid 0x%x 0x%08x +0x%x (%s) over 0x%08x..0x%08x\n", tag, blocks[i].uid,
                        blocks[i].base, blocks[i].size, blocks[i].name, lo, hi);
            }
        }
    }
    const unsigned frame = frame_now();
    for (int k = 0; k < ML_RETIRED; k++) {
        MlRetired *r = &retired[k];
        if (r->kind != retired_kind) continue;   /* a block against freed blocks, a map against unmapped maps */
        const uint32_t lo = ov_lo(base, size, r->base, r->size, &hi);
        if (hi > lo && lo != 0) {
            const int exact = (r->base == base && r->size == size);
            fprintf(stderr, "[memlife]   reuse: %s over retired %s 0x%08x +0x%x (uid 0x%x, freed f=%u, age %u) extent 0x%08x..0x%08x%s\n", tag,
                    r->kind == 'B' ? "block" : "map", r->base, r->size, r->uid, r->frame, frame - r->frame, lo, hi,
                    exact ? " exact" : (lo == base && hi == base + size ? " (new inside old)" : " PARTIAL"));
            r->kind = 0;      /* consumed: the first range placed over a freed one reports it, later ones do not repeat it */
        }
    }
}

void memlife_block_alloc(uint32_t uid, uint32_t base, uint32_t size, const char *name, uint32_t type) {
    if (!memlife_on()) return;
    events++;
    fprintf(stderr, "[memlife] f=%u block-alloc uid=0x%x base=0x%08x size=0x%x type=0x%x \"%s\"\n", frame_now(), uid, base, size, type,
            name != NULL ? name : "");
    report("block-alloc", base, size, 1, 1, 'B');
    for (int i = 0; i < ML_BLOCKS; i++) {
        if (!blocks[i].used) {
            blocks[i].used = 1; blocks[i].uid = uid; blocks[i].base = base; blocks[i].size = size;
            snprintf(blocks[i].name, sizeof blocks[i].name, "%s", name != NULL ? name : "");
            return;
        }
    }
    fprintf(stderr, "[memlife]   block table full\n");
}

void memlife_block_free(uint32_t uid, uint32_t base, uint32_t size) {
    if (!memlife_on()) return;
    events++;
    fprintf(stderr, "[memlife] f=%u block-free  uid=0x%x base=0x%08x size=0x%x\n", frame_now(), uid, base, size);
    for (int i = 0; i < ML_BLOCKS; i++) {
        if (blocks[i].used && blocks[i].uid == uid) { blocks[i].used = 0; break; }
    }
    uint32_t hi;
    for (int i = 0; i < ML_MAPS; i++) {
        if (!maps[i].used) continue;
        const uint32_t lo = ov_lo(base, size, maps[i].base, maps[i].size, &hi);
        if (hi > lo && lo != 0) {
            fprintf(stderr, "[memlife]   !! block freed while map 0x%08x +0x%x (%s) is still declared (extent 0x%08x..0x%08x)\n",
                    maps[i].base, maps[i].size, maps[i].name, lo, hi);
        }
    }
    retire('B', base, size, uid);
}

void memlife_map(const char *what, uint32_t base, uint32_t size, uint32_t aligned_base, uint32_t aligned_size, int forwarded) {
    if (!memlife_on()) return;
    events++;
    fprintf(stderr, "[memlife] f=%u map %-18s 0x%08x +0x%x aligned 0x%08x +0x%x (%s)\n", frame_now(), what, base, size, aligned_base,
            aligned_size, forwarded ? "declared" : "already covered, not forwarded");
    int inside = 0;
    for (int i = 0; i < ML_BLOCKS; i++) {
        if (blocks[i].used && aligned_base + 0u >= (blocks[i].base & ~0xFFFu) &&
            (uint64_t)aligned_base + aligned_size <= (((uint64_t)blocks[i].base + blocks[i].size + 0xFFFu) & ~0xFFFull)) {
            inside = 1;
            break;
        }
    }
    if (!inside) {
        fprintf(stderr, "[memlife]   note: not inside any live memory block (heap/static or an already-freed block)\n");
    }
    if (forwarded) {
        report("map", aligned_base, aligned_size, 0, 1, 'M');
        for (int i = 0; i < ML_MAPS; i++) {
            if (!maps[i].used) {
                maps[i].used = 1; maps[i].base = aligned_base; maps[i].size = aligned_size;
                snprintf(maps[i].name, sizeof maps[i].name, "%s", what);
                return;
            }
        }
        fprintf(stderr, "[memlife]   map table full\n");
    } else {
        report("map(covered)", aligned_base, aligned_size, 0, 0, 'M');
    }
}

void memlife_unmap(uint32_t base, uint32_t aligned_base, int known, uint32_t size) {
    if (!memlife_on()) return;
    events++;
    fprintf(stderr, "[memlife] f=%u unmap 0x%08x -> 0x%08x (%s)\n", frame_now(), base, aligned_base,
            known ? "declared entry, forwarded to the renderer" : "NOT a declared entry: not forwarded; the renderer keeps whatever it has");
    int in_block = 0;
    for (int i = 0; i < ML_BLOCKS; i++) {
        if (blocks[i].used && base >= blocks[i].base && base < blocks[i].base + blocks[i].size) { in_block = 1; break; }
    }
    if (!in_block) {
        fprintf(stderr, "[memlife]   note: the unmapped address is in no live memory block\n");
    }
    if (known) {
        for (int i = 0; i < ML_MAPS; i++) {
            if (maps[i].used && maps[i].base == aligned_base) {
                retire('M', maps[i].base, maps[i].size, 0);
                maps[i].used = 0;
                break;
            }
        }
    } else {
        (void)size;
    }
}

void memlife_reserve(uint32_t base, uint32_t size) {
    if (!memlife_on()) return;
    fprintf(stderr, "[memlife] f=%u reserve 0x%08x +0x%x\n", frame_now(), base, size);
}
