// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

/* W2048_TRACE_MEMLIFE=1: the lifetime of every guest memory range the renderer or the allocator can
 * hold state for - kernel memory blocks (sceKernelAllocMemBlock/FreeMemBlock), GXM mappings
 * (sceGxmMapMemory/UnmapMemory and the USSE maps) and the runtime's own reserved zones - one
 * `[memlife]` line per event on stderr, tagged with the present frame, plus the overlap report that
 * names what a new range lands on: a live mapping (flagged `!!`), a live block, or a range that was
 * freed/unmapped earlier (with the extent and its age in frames). docs/notes/renderer-port.md,
 * "Memory lifetime trace". Off: every entry point is one load and a branch. */
#ifndef MEMLIFE_H
#define MEMLIFE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

int memlife_on(void);
void memlife_block_alloc(uint32_t uid, uint32_t base, uint32_t size, const char *name, uint32_t type);
void memlife_block_free(uint32_t uid, uint32_t base, uint32_t size);
/* `status`: "declared" (new entry forwarded to the renderer) or "already" (inside a declared range, not forwarded). */
void memlife_map(const char *what, uint32_t base, uint32_t size, uint32_t aligned_base, uint32_t aligned_size, int forwarded);
/* `known`: the aligned base was a declared entry (forwarded to the renderer's unmap); `size` is that entry's size. */
void memlife_unmap(uint32_t base, uint32_t aligned_base, int known, uint32_t size);
void memlife_reserve(uint32_t base, uint32_t size);

#ifdef __cplusplus
}
#endif
#endif
