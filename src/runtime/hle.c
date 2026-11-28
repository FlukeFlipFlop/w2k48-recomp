// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors
// Parts derived from Vita3K (https://github.com/Vita3K/Vita3K), GPL-2.0-or-later.

/* The imports this runtime answers, in the order the game started asking for them.
 *
 * Everything here is a *host* implementation of a guest function, so the guest's memory is
 * read and written directly (D06: one flat 4 GB region, guest addresses index it). The ABI
 * is the Vita's, which is the ARM AAPCS: the first four arguments are in r0-r3, the rest on
 * the stack with the first of those at [sp] (a call puts its return address in LR, not on
 * the stack), and the result goes in r0.
 *
 * Two things are deliberately missing:
 *
 *   - variadic formatting is a small printf-alike, because a guest `sprintf` has its
 *     arguments in guest registers and stack and no host variadic function can be called
 *     with that (see hle_format);
 *   - `malloc` is a bump allocator, so `free` leaks (HLE_HEAP_* below). A real allocator is
 *     a later problem: it only matters once something allocates in a loop.
 */
#include "hle.h"
#include "ngs.h"
#include "net.h"
#include "np.h"
#include "thread.h"
#include "audiodec.h"
#include "video.h"
#include "gxm.h"
#include "gxm_live.h"
#include "audio_device.h"
#include "fios.h"
#include "memory.h"
#include <ctype.h>
#include <math.h>
#include <stdlib.h>
#include <time.h>

#include <stdio.h>
#include <string.h>

/* Registered by the driver once the lifted blocks exist (see hle.h). NULL in the host-only
 * tests, which is also the signal that `qsort` cannot run its guest comparator. */
GuestCallSyncFn hle_guest_call_sync = NULL;
GuestCallSync3Fn hle_guest_call3 = NULL;

/* ---------------------------------------------------------------- the guest's ABI */

/* Argument `index` (0-based) of the call being dispatched. */
/* Whether an environment variable is set, looked up once per call site. `getenv` scans the whole
 * environment, and these checks sit on paths taken every libm call and every frame: it was 7.7% of a
 * race profile. The environment is fixed once the run starts. */
#define ENV_FLAG(name) ({ static int cached_ = -1; if (cached_ < 0) cached_ = getenv(name) != NULL; cached_; })

static u32 hle_arg(GuestCtx* c, int index) {
    if (index < 4) {
        return c->r[index];
    }
    u32 value;
    memcpy(&value, c->mem + c->r[13] + (u32)(index - 4) * 4u, sizeof value);
    return value;
}

/* A 64-bit parameter of the call being dispatched (`SceFiosSize`, `SceFiosOffset`, `SceOff`).
 *
 * AAPCS gives a double-word type 8-byte alignment: it goes in an *even* register pair, skipping a
 * register when only one is left, and otherwise in the first 8-byte aligned stack slot. So
 * `sceFiosFHReadSync(pAttr, fh, pBuf, length)` has `length` at `[sp + 0..7]` - r3 is padding and
 * holds whatever the caller last put there - and `sceFiosFHSeek(fh, offset, whence)` has the offset
 * in r2:r3 with `whence` at `[sp + 0]`. Reading three 32-bit arguments and treating the fourth as a
 * count is what made every read of `01.04`'s read-ahead buffer a `BAD_PTR`: the leftover in r3 was
 * the buffer address, so `buffer + length` left the 32-bit space (ANOM-032).
 *
 * `even_index` is the first word's slot in that aligned layout: 0 for r0:r1, 2 for r2:r3, 4 for the
 * first stack pair. */
static u64 hle_arg64(GuestCtx* c, int even_index) {
    return (u64)hle_arg(c, even_index) | ((u64)hle_arg(c, even_index + 1) << 32);
}

/* A `float` parameter does not travel in r0..r3: the Vita's code is hard-float, so the first
 * sixteen of them go in s0..s15. Reading the integer registers where a float belongs gets whatever
 * the caller happened to leave there - which is how `sceGxmSetViewport` built a zero-sized viewport
 * out of the leftovers (and the renderer warned about a "viewport with negative width"). */
static u32 hle_farg(GuestCtx* c, int index) {
    return (u32)ir_get_vector(c, (u32)index);
}

static void hle_set_result64(GuestCtx* c, u64 value) {
    c->r[0] = (u32)value;
    c->r[1] = (u32)(value >> 32);
}

/* A guest pointer. Every 32-bit address is inside the mapped region (the region *is* the
 * 32-bit address space, plus a guard page), so the only thing to reject is a null pointer: a
 * wild one reads bytes rather than faulting, which is the same thing the console's MMU would
 * not do, but the alternative - validating every pointer - would need the guest's own
 * allocation map. */
static const char* hle_string(GuestCtx* c, u32 address) {
    if (address == 0) {
        return NULL;
    }
    return (const char*)(c->mem + address);
}

/* A guest length can be nonsense - it comes out of the guest's own arithmetic, and `-1` is
 * what a failed computation looks like - and a copy of that many bytes would run off the
 * end of the region and fault the *host*. The guard page only covers a few bytes past the
 * top, so bulk access goes through here first. */
static int hle_span(GuestCtx* c, const char* what, u32 address, u32 size) {
    if ((u64)address + size > GUEST_MEMORY_SIZE) {
        char message[160];
        snprintf(message, sizeof message, "%s: %u bytes at 0x%08x leaves guest memory",
                 what, size, address);
        ir_trap(c, message);
        return 0;
    }
    return 1;
}

/* ------------------------------------------------------------------- allocation */

/* A bump allocator over a fixed region of the guest's address space, above the stack base
 * (0x81F00000) so it cannot collide with what the kernel handed the thread. Nothing is ever
 * reclaimed, so the region is sized generously: it is mapped NORESERVE, so the pages the
 * guest never allocates are never materialised. */
/* The runtime's own allocations - thread stacks, GXM buffers - come from the same heap the
 * guest's malloc uses, so there is one place that can run out and one number in the report.
 * The allocator itself is in memory.c; this is the ABI's error behaviour on top of it. */
static u32 hle_alloc(GuestCtx* c, u32 size) {
    /* A size that came out of the guest's own arithmetic can be nonsense - 0xFFFFFFFF is
     * what a failed computation looks like - and the allocator checks the range in 64-bit. */
    const u32 address = heap_alloc(size, 16);
    if (address == 0) {
        char message[160];
        snprintf(message, sizeof message,
                 "guest heap exhausted: %u bytes requested, %u in use, %u peak, %u blocks",
                 size, heap_used(), heap_peak(), heap_block_count());
        ir_trap(c, message);
        return 0;
    }
    return address;
}

static int hle_malloc(GuestCtx* c) { c->r[0] = hle_alloc(c, hle_arg(c, 0)); return 1; }

static int hle_calloc(GuestCtx* c) {
    const u32 count = hle_arg(c, 0);
    const u32 size = hle_arg(c, 1);
    const u64 total = (u64)count * size;
    if (total == 0 || total > GUEST_HLE_HEAP_SIZE / 2) {
        c->r[0] = 0;
        return 1;
    }
    /* The allocator hands out memory the guest may have freed before, so zeroing is not
     * optional here. */
    const u32 address = heap_alloc((u32)total, 16);
    if (address != 0) {
        memset(c->mem + address, 0, (u32)total);
    }
    c->r[0] = address;
    return 1;
}

static int hle_free(GuestCtx* c) {
    heap_free(hle_arg(c, 0));
    c->r[0] = 0;
    return 1;
}

/* realloc's growth in place is now the allocator's job, which knows the old size - and the
 * copy that used to guess at it (and could read past the old block) is gone with it. */
static int hle_realloc(GuestCtx* c) {
    c->r[0] = heap_realloc(hle_arg(c, 0), hle_arg(c, 1));
    return 1;
}

/* sceClibMspace*: newlib's allocator over a block the guest supplies (vita-headers
 * psp2/kernel/clib.h; Vita3K answers them with mspace_malloc over the same base). The
 * argument orders are the header's, not malloc's: MspaceFree(mspace, ptr) and
 * MspaceMemalign(mspace, alignment, size), with the *size* last. */
static int hle_mspace_create(GuestCtx* c) {
    c->r[0] = mspace_create(hle_arg(c, 0), hle_arg(c, 1));
    return 1;
}

static int hle_mspace_malloc(GuestCtx* c) {
    c->r[0] = mspace_alloc(hle_arg(c, 0), hle_arg(c, 1), 16);
    return 1;
}

static int hle_mspace_memalign(GuestCtx* c) {
    c->r[0] = mspace_alloc(hle_arg(c, 0), hle_arg(c, 2), hle_arg(c, 1));
    return 1;
}

static int hle_mspace_calloc(GuestCtx* c) {
    const u64 total = (u64)hle_arg(c, 1) * hle_arg(c, 2);
    if (total == 0 || total > 0x7fffffffu) {
        c->r[0] = 0;
        return 1;
    }
    const u32 address = mspace_alloc(hle_arg(c, 0), (u32)total, 16);
    if (address != 0) {
        memset(c->mem + address, 0, (u32)total);
    }
    c->r[0] = address;
    return 1;
}

static int hle_mspace_realloc(GuestCtx* c) {
    c->r[0] = mspace_realloc(hle_arg(c, 0), hle_arg(c, 1), hle_arg(c, 2));
    return 1;
}

static int hle_mspace_free(GuestCtx* c) {
    mspace_free(hle_arg(c, 0), hle_arg(c, 1));
    c->r[0] = 0;
    return 1;
}

static int hle_mspace_destroy(GuestCtx* c) {
    c->r[0] = mspace_destroy(hle_arg(c, 0));
    return 1;
}

static int hle_mspace_usable_size(GuestCtx* c) {
    /* The exported API takes the *pointer*, not the handle: SceSize
     * sceClibMspaceMallocUsableSize(void *ptr). */
    c->r[0] = mspace_size_of(hle_arg(c, 0));
    return 1;
}

static int hle_mspace_is_empty(GuestCtx* c) {
    c->r[0] = (u32)mspace_is_empty(hle_arg(c, 0));
    return 1;
}

/* Host-side sanity bound for the guest's own string helpers: a string that never terminates
 * would otherwise scan the whole address space. 16 MB is past anything the image contains - and it
 * is a bound on the *offset into the string*, never on the pointer: a guest string normally lives
 * above 16 MB (at 0x81xxxxxx and up), so comparing the address against it made every `strcmp`
 * report "equal" and every `strstr` fail without looking at a byte (ANOM-012). */
#define HLE_STRING_LIMIT 0x01000000u

/* 1 when a byte at `address` may be read from the guest region. */
static int hle_guest_byte_ok(u32 address, u32 offset) {
    return (u64)address + offset < GUEST_MEMORY_SIZE;
}

static u32 hle_guest_strlen(GuestCtx* c, u32 address) {
    if (address == 0) {
        return 0;
    }
    u32 length = 0;
    while (length < 1u << 24 && c->mem[address + length] != 0) {
        length++;
    }
    return length;
}

static int hle_strlen(GuestCtx* c) { c->r[0] = hle_guest_strlen(c, hle_arg(c, 0)); return 1; }

static int hle_strcmp(GuestCtx* c) {
    const u32 a = hle_arg(c, 0);
    const u32 b = hle_arg(c, 1);
    int result = 0;
    for (u32 index = 0; index < HLE_STRING_LIMIT; index++) {
        const u8 left = hle_guest_byte_ok(a, index) ? c->mem[a + index] : 0;
        const u8 right = hle_guest_byte_ok(b, index) ? c->mem[b + index] : 0;
        if (left != right) {
            result = left < right ? -1 : 1;
            break;
        }
        if (left == 0) {
            break;
        }
    }
    c->r[0] = (u32)result;
    return 1;
}

static int hle_strncmp(GuestCtx* c) {
    u32 a = hle_arg(c, 0);
    u32 b = hle_arg(c, 1);
    u32 count = hle_arg(c, 2);
    int result = 0;
    while (count-- > 0) {
        const u8 left = c->mem[a];
        const u8 right = c->mem[b];
        a++;
        b++;
        if (left != right) {
            result = left < right ? -1 : 1;
            break;
        }
        if (left == 0) {
            break;
        }
    }
    c->r[0] = (u32)result;
    return 1;
}

/* String tracing: when a game's own string handling produces something wrong, the only useful
 * evidence is the arguments and the bytes. W2048_TRACE_STR=1 prints every copy and append. */
static void trace_string(const char* what, u32 dest, u32 src, const char* text, u32 from) {
    static int enabled = -1;
    if (enabled < 0) {
        enabled = getenv("W2048_TRACE_STR") != NULL;
    }
    if (!enabled) {
        return;
    }
    fprintf(stderr, "  %-7s dest 0x%08x src 0x%08x from 0x%08x \"", what, dest, src, from);
    for (int index = 0; text != NULL && text[index] != 0 && index < 48; index++) {
        const unsigned char byte = (unsigned char)text[index];
        fputc(byte >= 32 && byte < 127 ? byte : '?', stderr);
    }
    fprintf(stderr, "\"\n");
}

static int hle_strcpy(GuestCtx* c) {
    const u32 dest = hle_arg(c, 0);
    const u32 src = hle_arg(c, 1);
    u32 index = 0;
    do {
        c->mem[dest + index] = c->mem[src + index];
    } while (c->mem[src + index++] != 0);
    c->r[0] = dest;
    return 1;
}

static int hle_strncpy(GuestCtx* c) {
    const u32 dest = hle_arg(c, 0);
    const u32 src = hle_arg(c, 1);
    const u32 count = hle_arg(c, 2);
    u32 index = 0;
    for (; index < count; index++) {
        c->mem[dest + index] = c->mem[src + index];
        if (c->mem[src + index] == 0) {
            index++;
            break;
        }
    }
    for (; index < count; index++) {
        c->mem[dest + index] = 0;
    }
    c->r[0] = dest;
    return 1;
}

static int hle_strcat(GuestCtx* c) {
    const u32 dest = hle_arg(c, 0);
    const u32 src = hle_arg(c, 1);
    u32 at = dest + hle_guest_strlen(c, dest);
    u32 index = 0;
    do {
        c->mem[at + index] = c->mem[src + index];
    } while (c->mem[src + index++] != 0);
    c->r[0] = dest;
    return 1;
}

/* `strncat(char *dest, const char *src, size_t n)`: append at most n bytes of src and always
 * terminate. Unimplemented until now, so it answered -1 and appended nothing - and the race
 * loader builds its asset paths with it (`Data/XML/TrackProfiles/<track>_Profile.xml`,
 * `<track>/start_grid.vex`): a path that is missing its last component is a file that does not
 * exist, and the loader then has no track. */
static int hle_strncat(GuestCtx* c) {
    const u32 dest = hle_arg(c, 0);
    const u32 src = hle_arg(c, 1);
    const u32 count = hle_arg(c, 2);
    if (dest == 0 || src == 0) {
        c->r[0] = dest;                        /* the C library's own answer for these is undefined;
                                                * returning dest at least cannot crash the guest */
        return 1;
    }
    u32 at = dest + hle_guest_strlen(c, dest);
    u32 index = 0;
    while (index < count && c->mem[src + index] != 0) {
        c->mem[at + index] = c->mem[src + index];
        index++;
    }
    c->mem[at + index] = 0;
    trace_string("strncat", dest, src, (const char*)(c->mem + dest), c->r[14]);
    c->r[0] = dest;
    return 1;
}

/* `strtok(char *str, const char *delim)`: the C tokenizer, including its state between calls - the
 * save pointer is a file static because the guest is one cooperative thread and that is exactly what
 * libc's own `strtok` does. A null first argument continues the previous string. */
static u32 strtok_save;

static int hle_strtok(GuestCtx* c) {
    u32 string = hle_arg(c, 0);
    const u32 delim = hle_arg(c, 1);
    if (string == 0) {
        string = strtok_save;
    }
    if (string == 0 || delim == 0) {
        c->r[0] = 0;                           /* no more tokens */
        return 1;
    }
    u32 at = string;
    for (;;) {
        const u8 byte = c->mem[at];
        if (byte == 0) {
            strtok_save = 0;
            c->r[0] = 0;
            return 1;
        }
        int delimiter = (byte == c->mem[delim]);
        for (u32 d = delim; !delimiter && c->mem[d] != 0; d++) {
            delimiter = (byte == c->mem[d]);
        }
        if (!delimiter) {
            break;
        }
        at++;
    }
    const u32 start = at;
    for (;;) {
        const u8 byte = c->mem[at];
        if (byte == 0) {
            strtok_save = 0;
            break;
        }
        int delimiter = (byte == c->mem[delim]);
        for (u32 d = delim; !delimiter && c->mem[d] != 0; d++) {
            delimiter = (byte == c->mem[d]);
        }
        if (delimiter) {
            c->mem[at] = 0;
            strtok_save = at + 1;
            break;
        }
        at++;
    }
    trace_string("strtok", start, delim, (const char*)(c->mem + start), c->r[14]);
    c->r[0] = start;
    return 1;
}

static int hle_strcpy_traced(GuestCtx* c) {
    trace_string("strcpy", hle_arg(c, 0), hle_arg(c, 1),
                 (const char*)(c->mem + hle_arg(c, 1)), c->r[14]);
    return hle_strcpy(c);
}

static int hle_strcat_traced(GuestCtx* c) {
    trace_string("strcat", hle_arg(c, 0), hle_arg(c, 1),
                 (const char*)(c->mem + hle_arg(c, 1)), c->r[14]);
    return hle_strcat(c);
}

static int hle_strchr(GuestCtx* c) {
    const u32 address = hle_arg(c, 0);
    const int needle = (int)(u8)hle_arg(c, 1);
    u32 index = 0;
    do {
        if ((int)c->mem[address + index] == needle) {
            c->r[0] = address + index;
            return 1;
        }
    } while (c->mem[address + index++] != 0);
    c->r[0] = 0;
    return 1;
}

static int hle_strrchr(GuestCtx* c) {
    const u32 address = hle_arg(c, 0);
    const int needle = (int)(u8)hle_arg(c, 1);
    const u32 length = hle_guest_strlen(c, address);
    for (u32 index = length + 1; index-- > 0;) {
        if ((int)c->mem[address + index] == needle) {
            c->r[0] = address + index;
            return 1;
        }
    }
    c->r[0] = 0;
    return 1;
}

static inline int hle_lower(int character) {
    return (character >= 'A' && character <= 'Z') ? character + ('a' - 'A') : character;
}

static int hle_strcasecmp(GuestCtx* c) {
    const u32 a = hle_arg(c, 0);
    const u32 b = hle_arg(c, 1);
    int result = 0;
    for (u32 index = 0;; index++) {
        const int left = hle_lower(c->mem[a + index]);
        const int right = hle_lower(c->mem[b + index]);
        if (left != right) {
            result = left < right ? -1 : 1;
            break;
        }
        if (left == 0) {
            break;
        }
    }
    c->r[0] = (u32)result;
    return 1;
}

static int hle_strncasecmp(GuestCtx* c) {
    u32 a = hle_arg(c, 0);
    u32 b = hle_arg(c, 1);
    u32 count = hle_arg(c, 2);
    int result = 0;
    while (count-- > 0) {
        const int left = hle_lower(c->mem[a]);
        const int right = hle_lower(c->mem[b]);
        a++;
        b++;
        if (left != right) {
            result = left < right ? -1 : 1;
            break;
        }
        if (left == 0) {
            break;
        }
    }
    c->r[0] = (u32)result;
    return 1;
}

static int hle_strstr(GuestCtx* c) {
    const u32 haystack = hle_arg(c, 0);
    const u32 needle = hle_arg(c, 1);
    const u32 needle_length = hle_guest_strlen(c, needle);
    if (needle_length == 0) {
        c->r[0] = haystack;
        return 1;
    }
    for (u32 index = 0; index < HLE_STRING_LIMIT && hle_guest_byte_ok(haystack, index); index++) {
        if (c->mem[haystack + index] == 0) {
            break;
        }
        if (memcmp(c->mem + haystack + index, c->mem + needle, needle_length) == 0) {
            c->r[0] = haystack + index;
            return 1;
        }
    }
    c->r[0] = 0;
    return 1;
}

static inline int trace_ubo_enabled(void) {
    static int enabled = -1;
    if (enabled < 0) {
        const char* val = getenv("W2048_TRACE_UBO");
        enabled = (val != NULL && val[0] != '\0' && val[0] != '0') ? 1 : 0;
    }
    return enabled;
}

static void trace_ubo_memcpy(GuestCtx* c, u32 dest, u32 src, u32 size) {
    if (!trace_ubo_enabled()) {
        return;
    }
    if (size > 256 || dest < 0x98000000u || dest >= 0x99000000u) {
        return;
    }
    static u32 lines = 0;
    if (lines < 20000) {
        lines++;
        char s[4][16];
        for (int i = 0; i < 4; i++) {
            if (src != 0 && (u64)src + (i + 1) * 4 <= GUEST_MEMORY_SIZE && (i + 1) * 4 <= size) {
                u32 val = 0;
                memcpy(&val, c->mem + src + i * 4, sizeof(val));
                snprintf(s[i], sizeof(s[i]), "%08x", val);
            } else {
                snprintf(s[i], sizeof(s[i]), "--------");
            }
        }
        fprintf(stderr, "ubo-trace: memcpy dest=0x%08x src=0x%08x size=%u src0=%s src1=%s src2=%s src3=%s\n",
                dest, src, size, s[0], s[1], s[2], s[3]);
    } else if (lines == 20000) {
        lines++;
        fprintf(stderr, "ubo-trace: memcpy lines capped\n");
    }
}

static int hle_memcpy(GuestCtx* c) {
    const u32 dest = hle_arg(c, 0);
    const u32 src = hle_arg(c, 1);
    const u32 size = hle_arg(c, 2);
    if (hle_span(c, "memcpy", src, size) && hle_span(c, "memcpy", dest, size)) {
        ir_watch_read(c, src, size, "memcpy");
        trace_ubo_memcpy(c, dest, src, size);
        memmove(c->mem + dest, c->mem + src, size);
    }
    c->r[0] = dest;
    return 1;
}

static int hle_memmove(GuestCtx* c) {
    const u32 dest = hle_arg(c, 0);
    const u32 src = hle_arg(c, 1);
    const u32 size = hle_arg(c, 2);
    if (hle_span(c, "memmove", src, size) && hle_span(c, "memmove", dest, size)) {
        ir_watch_read(c, src, size, "memmove");
        trace_ubo_memcpy(c, dest, src, size);
        memmove(c->mem + dest, c->mem + src, size);
    }
    c->r[0] = dest;
    return 1;
}

static int hle_memset(GuestCtx* c) {
    const u32 dest = hle_arg(c, 0);
    const u32 value = hle_arg(c, 1);
    const u32 size = hle_arg(c, 2);
    if (hle_span(c, "memset", dest, size)) {
        memset(c->mem + dest, (int)(u8)value, size);
    }
    c->r[0] = dest;
    return 1;
}

static int hle_memcmp(GuestCtx* c) {
    const u32 a = hle_arg(c, 0);
    const u32 b = hle_arg(c, 1);
    const u32 size = hle_arg(c, 2);
    if (!hle_span(c, "memcmp", a, size) || !hle_span(c, "memcmp", b, size)) {
        c->r[0] = 0;
        return 1;
    }
    const int result = memcmp(c->mem + a, c->mem + b, size);
    c->r[0] = (u32)(result < 0 ? -1 : result > 0 ? 1 : 0);
    return 1;
}

static int hle_memchr(GuestCtx* c) {
    const u32 address = hle_arg(c, 0);
    const int needle = (int)(u8)hle_arg(c, 1);
    const u32 size = hle_arg(c, 2);
    if (!hle_span(c, "memchr", address, size)) {
        c->r[0] = 0;
        return 1;
    }
    const void* found = memchr(c->mem + address, needle, size);
    c->r[0] = found != NULL ? (u32)((const u8*)found - c->mem) : 0;
    return 1;
}

static int hle_bzero(GuestCtx* c) {
    const u32 dest = hle_arg(c, 0);
    const u32 size = hle_arg(c, 1);
    if (hle_span(c, "bzero", dest, size)) {
        memset(c->mem + dest, 0, size);
    }
    return 1;
}

/* -------------------------------------------------------------------- formatting */

/* A guest `sprintf` cannot be handed to the host's: its variadic arguments are in guest
 * registers and stack, and there is no host variadic call that can consume those. So the
 * format string is walked here and each conversion pulls one argument through hle_arg.
 * Only the conversions a game actually uses are there; an unknown one is copied through
 * literally, which keeps the output readable instead of losing the rest of the string.
 * `limit` is 0 for no limit (sprintf) and the buffer size for snprintf: the written length
 * is what the string *would* need, as the C library returns.
 *
 * There are two ways to reach the arguments and a function has to pick the right one:
 *
 *   - `printf`-like calls have them in registers r1-r3 and then on the stack;
 *   - the `v*` variants are handed a `va_list`, which on this ABI is a word holding the
 *     address of the next argument, because the caller's compiler has already spilled the
 *     register arguments into a save area. Reading the list's *word* as the argument (rather
 *     than the word it points at) is the classic way to print a table of pointers as text.
 */
typedef struct {
    GuestCtx* c;
    int index;            /* printf-like call: the register/stack argument to read next */
    int is_list;          /* 1 when the arguments come from a guest `va_list` */
    u32 ap;               /* va_list: the guest address of the next argument */
    int exhausted;        /* 1 once the list has left the guest region */
} HleArgs;

static HleArgs args_from_registers(GuestCtx* c, int first) {
    HleArgs args = {0};
    args.c = c;
    args.index = first;
    return args;
}

/* A guest `va_list` on this ABI (AAPCS, 32-bit) is a plain pointer to the argument array:
 * `va_start` points it at the first variadic argument, and each `va_arg` reads one word and
 * advances it. The game's own logger builds it that way (`FUN_812e5782` pushes r0-r3 and passes
 * the address of the first variadic argument), and Vita3K reads it that way
 * (`module::vargs::next` reads `*Ptr<T>(va_list)` and advances). The earlier reading - five
 * words with `__ap`/`__gr_top`/`__gr_offs` - is AAPCS64; a 32-bit guest never builds that, so
 * the first argument word was taken as `__ap` and every `%s` printed the bytes of its own
 * argument as a pointer, which is why the resource loader's path printed empty (ANOM-020). */
static HleArgs args_from_list(GuestCtx* c, u32 list) {
    HleArgs args = {0};
    args.c = c;
    args.is_list = 1;
    args.ap = list;
    if (list == 0) {
        args.exhausted = 1;      /* a null va_list has no arguments to read */
    }
    return args;
}

/* 1 and the word when `address` may be read as one, 0 when it is outside the guest region. */
static int hle_guest_word(GuestCtx* c, u32 address, u32* out) {
    if (!hle_guest_byte_ok(address, sizeof *out - 1u)) {
        return 0;
    }
    memcpy(out, c->mem + address, sizeof *out);
    return 1;
}

static u32 args_next(HleArgs* args) {
    if (!args->is_list) {
        return hle_arg(args->c, args->index++);
    }
    if (args->exhausted) {
        return 0;
    }
    const u32 address = args->ap;
    args->ap += sizeof(u32);
    u32 value = 0;
    if (!hle_guest_word(args->c, address, &value)) {
        /* A list that has walked out of the region is a broken list, not a host fault: report
         * it once, then hand out zeros so the rest of the format still prints. */
        if (getenv("W2048_TRACE_PRINT") != NULL) {
            fprintf(stderr, "  print: va_list argument at 0x%08x is outside guest memory\n",
                    address);
        }
        args->exhausted = 1;
        return 0;
    }
    return value;
}

/* A 64-bit argument (long long, double). AAPCS: it starts on an even core register / an 8-byte
 * aligned stack slot, and a va_list pointer is aligned up to 8 before reading it. */
static u64 args_next64(HleArgs* args) {
    if (!args->is_list) {
        if (args->index & 1) {
            args->index++;
        }
    } else {
        args->ap = (args->ap + 7u) & ~7u;
    }
    const u32 low = args_next(args);
    const u32 high = args_next(args);
    return (u64)low | ((u64)high << 32);
}

static double args_next_double(HleArgs* args) {
    const u64 bits = args_next64(args);
    double value;
    memcpy(&value, &bits, sizeof value);
    return value;
}

/* The format string itself, or NULL when the guest handed us something that is not guest
 * memory: the formatter walks it byte by byte, so a bad pointer here reads the host's space. */
static const char* hle_format_text(GuestCtx* c, u32 address) {
    if (address == 0 || !hle_guest_byte_ok(address, 0)) {
        return NULL;
    }
    return (const char*)(c->mem + address);
}

/* The longest `%s` the formatter will emit: past this it is not a string the game meant to
 * print, and the copy stops at the end of the guest region as well. */
#define HLE_FORMAT_STRING_MAX 512

static u32 hle_format(HleArgs* args, u32 out, const char* format, u32 limit) {
    GuestCtx* c = args->c;
    u32 written = 0;

#define HLE_EMIT(character)                                                          \
    do {                                                                             \
        if (limit == 0 || written + 1 < limit) {                                     \
            c->mem[out + written] = (u8)(character);                                  \
        }                                                                            \
        written++;                                                                   \
    } while (0)

    for (const char* at = format; *at != 0; at++) {
        if (*at != '%') {
            HLE_EMIT(*at);
            continue;
        }
        at++;
        /* printf spec: %[flags][width|*][.precision|.*][length]conversion */
        char flags[8];
        int flag_count = 0;
        int left = 0;
        int zero = 0;
        for (; *at == '0' || *at == '-' || *at == '+' || *at == ' ' || *at == '#'; at++) {
            if (flag_count < 7) {
                flags[flag_count++] = *at;
            }
            left |= *at == '-';
            zero |= *at == '0';
        }
        flags[flag_count] = 0;
        int width = 0;
        if (*at == '*') {
            width = (int)args_next(args);
            if (width < 0) {
                left = 1;
                width = -width;
            }
            at++;
        } else {
            while (*at >= '0' && *at <= '9') {
                width = width * 10 + (*at++ - '0');
            }
        }
        if (width > 400) {
            width = 400;
        }
        int precision = -1;
        if (*at == '.') {
            at++;
            precision = 0;
            if (*at == '*') {
                precision = (int)args_next(args);
                at++;
            } else {
                while (*at >= '0' && *at <= '9') {
                    precision = precision * 10 + (*at++ - '0');
                }
            }
        }
        if (precision > 100) {
            precision = 100;
        }
        int long_long = 0;
        for (; *at == 'l' || *at == 'h' || *at == 'j' || *at == 'z' || *at == 't' || *at == 'L';
             at++) {
            if (*at == 'j' || *at == 'L' || (*at == 'l' && at[-1] == 'l')) {
                long_long = 1;               /* 32-bit guest: only ll/j/L widen the argument */
            }
        }
        char scratch[640];
        /* `%s` copies through a bounded loop: the argument is whatever the guest computed, and
         * the host's strlen on such a pointer reads the *host's* memory from there on. */
        char string_buffer[HLE_FORMAT_STRING_MAX];
        const char* text = scratch;
        /* The host spec for the numeric conversions: the same flags, width and precision, with the
         * argument widened to what the guest passed. */
        char spec[40];
        int spec_length = snprintf(spec, sizeof spec, "%%%s", flags);
        if (width > 0) {
            spec_length += snprintf(spec + spec_length, sizeof spec - spec_length, "%d", width);
        }
        if (precision >= 0) {
            spec_length += snprintf(spec + spec_length, sizeof spec - spec_length, ".%d", precision);
        }
        int numeric = 0;
        switch (*at) {
        case 'c': {
            scratch[0] = (char)(u8)args_next(args);
            scratch[1] = 0;
            break;
        }
        case 's': {
            const u32 address = args_next(args);
            if (address == 0) {
                text = "(null)";
                break;
            }
            string_buffer[0] = 0;
            for (u32 index = 0; index + 1 < sizeof string_buffer && hle_guest_byte_ok(address, index);
                 index++) {
                string_buffer[index] = (char)c->mem[address + index];
                string_buffer[index + 1] = 0;
                if (string_buffer[index] == 0) {
                    break;
                }
            }
            if (precision >= 0 && strlen(string_buffer) > (size_t)precision) {
                string_buffer[precision] = 0;
            }
            text = string_buffer;
            break;
        }
        case 'd':
        case 'i':
        case 'u':
        case 'o':
        case 'x':
        case 'X': {
            const char conversion = *at == 'i' ? 'd' : *at;
            numeric = 1;
            if (long_long) {
                snprintf(spec + spec_length, sizeof spec - spec_length, "ll%c", conversion);
                snprintf(scratch, sizeof scratch, spec, (long long)args_next64(args));
            } else {
                snprintf(spec + spec_length, sizeof spec - spec_length, "%c", conversion);
                const u32 value = args_next(args);
                if (conversion == 'd') {
                    snprintf(scratch, sizeof scratch, spec, (int)value);
                } else {
                    snprintf(scratch, sizeof scratch, spec, value);
                }
            }
            break;
        }
        case 'f':
        case 'F':
        case 'e':
        case 'E':
        case 'g':
        case 'G':
        case 'a':
        case 'A': {
            numeric = 1;
            snprintf(spec + spec_length, sizeof spec - spec_length, "%c", *at);
            snprintf(scratch, sizeof scratch, spec, args_next_double(args));
            break;
        }
        case 'p': {
            snprintf(scratch, sizeof scratch, "0x%x", args_next(args));
            break;
        }
        case '%': {
            scratch[0] = '%';
            scratch[1] = 0;
            break;
        }
        case 0: {
            HLE_EMIT('%');
            goto done;
        }
        default: {
            /* Unknown: emit it as written rather than dropping the rest of the format. */
            scratch[0] = '%';
            scratch[1] = *at;
            scratch[2] = 0;
            break;
        }
        }
        const char flag = left ? '-' : (zero && !numeric ? '0' : ' ');
        if (numeric) {
            width = 0;                       /* the host already padded to the width */
        }
        const u32 text_length = (u32)strlen(text);
        const u32 pad = width > 0 && (u32)width > text_length ? (u32)width - text_length : 0;
        if (pad != 0 && flag == '0') {
            for (u32 index = 0; index < pad; index++) {
                HLE_EMIT('0');
            }
        }
        for (u32 index = 0; index < text_length; index++) {
            HLE_EMIT(text[index]);
        }
        if (pad != 0 && flag == '-') {
            for (u32 index = 0; index < pad; index++) {
                HLE_EMIT(' ');
            }
        }
    }
done:
    if (limit == 0 || written < limit) {
        c->mem[out + written] = 0;
        /* `W2048_TRACE_MISS=<text>`: when a formatted result contains that text, print the format
         * that produced it once. A path a run keeps asking for is built somewhere, and the format
         * is what names the loop (ANOM-015). */
        const char* const filter = getenv("W2048_TRACE_MISS");
        static int format_printed;
        if (filter != NULL && filter[0] != 0 && strcmp(filter, "1") != 0 && format_printed < 4 &&
            strstr((const char*)(c->mem + out), filter) != NULL) {
            format_printed++;
            fprintf(stderr, "format: \"%s\" -> \"%s\" from 0x%08x\n", format,
                    (const char*)(c->mem + out), c->r[14]);
        }
    } else if (limit != 0) {
        c->mem[out + (written < limit ? written : limit - 1)] = 0;
    }
#undef HLE_EMIT
    return written;
}

/* Where `printf` formats into before it goes to the host's stdout: a fixed region above the
 * heap, so no allocation is involved in printing. */
/* Every region of the guest address space this runtime owns is listed in memory.h, so the
 * print scratch cannot silently land inside the heap it is next to. */
#define HLE_SCRATCH_BASE GUEST_HLE_SCRATCH_BASE
#define HLE_SCRATCH_SIZE GUEST_HLE_SCRATCH_SIZE

/* Guest output is worth being able to trace back to the import that produced it: a run that
 * prints nonsense is otherwise impossible to attribute. */
static int trace_printing = -1;      /* read from the environment on first use */

static void trace_print(const char* name, const char* format, u32 from) {
    if (trace_printing < 0) {
        trace_printing = getenv("W2048_TRACE_PRINT") != NULL;
    }
    if (!trace_printing) {
        return;
    }
    fprintf(stderr, "  print %-22s from 0x%08x fmt=\"%s\"\n", name,
            from, format != NULL ? format : "(null)");
}

/* Guest prints (the game's own engine debug logs) are silenced by default, as the engine
 * logs copious middleware diagnostics and errors during normal gameplay.
 * W2048_ENGINE_LOGS=1 or the CLI flag --engine-logs turns them on. */
static int engine_logs_enabled(void) {
    const char* const val = getenv("W2048_ENGINE_LOGS");
    return (val != NULL && val[0] != '0' && val[0] != '\0');
}

/* Everything the guest prints goes to the host's stdout when enabled: there are no FILE streams in this
 * runtime, and the game uses stderr and stdout for the same thing (a log). */
static int hle_printf(GuestCtx* c) {
    const char* name = c->hle_name != NULL ? c->hle_name : "printf";
    const char* format = hle_format_text(c, hle_arg(c, 0));
    if (format == NULL) {
        c->r[0] = 0;
        return 1;
    }
    trace_print(name, format, c->r[14]);
    HleArgs args = args_from_registers(c, 1);
    const u32 length = hle_format(&args, HLE_SCRATCH_BASE, format, HLE_SCRATCH_SIZE);
    if (length >= HLE_SCRATCH_SIZE) {
        c->mem[HLE_SCRATCH_BASE + HLE_SCRATCH_SIZE - 1] = 0;
    }
    if (engine_logs_enabled()) {
        fputs((const char*)(c->mem + HLE_SCRATCH_BASE), stdout);
        fflush(stdout);
    }
    c->r[0] = length;
    return 1;
}

/* fprintf(stream, format, ...): the format is the second argument. There is no stream to
 * honour, so the output goes to stdout like everything else. */
static int hle_fprintf(GuestCtx* c) {
    const char* format = hle_format_text(c, hle_arg(c, 1));
    if (format == NULL) {
        c->r[0] = 0;
        return 1;
    }
    trace_print("fprintf", format, c->r[14]);
    HleArgs args = args_from_registers(c, 2);
    const u32 length = hle_format(&args, HLE_SCRATCH_BASE, format, HLE_SCRATCH_SIZE);
    if (length >= HLE_SCRATCH_SIZE) {
        c->mem[HLE_SCRATCH_BASE + HLE_SCRATCH_SIZE - 1] = 0;
    }
    if (engine_logs_enabled()) {
        fputs((const char*)(c->mem + HLE_SCRATCH_BASE), stdout);
        fflush(stdout);
    }
    c->r[0] = length;
    return 1;
}

static int hle_puts(GuestCtx* c) {
    const char* text = hle_format_text(c, hle_arg(c, 0));
    if (text == NULL) {
        c->r[0] = 0xFFFFFFFFu;
        return 1;
    }
    trace_print("puts", text, c->r[14]);
    if (engine_logs_enabled()) {
        fputs(text, stdout);
        fputc('\n', stdout);
        fflush(stdout);
    }
    c->r[0] = 0;
    return 1;
}

static int hle_fputs(GuestCtx* c) {
    const char* text = hle_format_text(c, hle_arg(c, 0));
    if (text == NULL) {
        c->r[0] = 0xFFFFFFFFu;
        return 1;
    }
    if (engine_logs_enabled()) {
        fputs(text, stdout);
        fflush(stdout);
    }
    c->r[0] = 0;
    return 1;
}

static int hle_putchar(GuestCtx* c) {
    if (engine_logs_enabled()) {
        fputc((int)(u8)hle_arg(c, 0), stdout);
        fflush(stdout);
    }
    c->r[0] = (u32)(u8)hle_arg(c, 0);
    return 1;
}

/* The program asking to stop is the end of the run, and `abort` is a bug in the guest: both
 * are more useful as a named stop than as a run that keeps going. */
static int hle_abort(GuestCtx* c) {
    ir_trap(c, "the guest called abort()/exit()");
    return 1;
}

static int hle_sprintf(GuestCtx* c) {
    const u32 out = hle_arg(c, 0);
    const char* format = hle_format_text(c, hle_arg(c, 1));
    if (format == NULL) {
        c->mem[out] = 0;
        c->r[0] = 0;
        return 1;
    }
    HleArgs args = args_from_registers(c, 2);
    c->r[0] = hle_format(&args, out, format, 0);
    return 1;
}

static int hle_snprintf(GuestCtx* c) {
    const u32 out = hle_arg(c, 0);
    const u32 limit = hle_arg(c, 1);
    const char* format = hle_format_text(c, hle_arg(c, 2));
    if (limit == 0) {
        c->r[0] = 0;
        return 1;
    }
    if (format == NULL) {
        c->mem[out] = 0;
        c->r[0] = 0;
        return 1;
    }
    HleArgs args = args_from_registers(c, 3);
    c->r[0] = hle_format(&args, out, format, limit);
    return 1;
}

/* The v* forms: the arguments come from the caller's own argument array, which the list
 * points at. */
static int hle_vprintf(GuestCtx* c) {
    const char* format = hle_format_text(c, hle_arg(c, 0));
    if (format == NULL) {
        c->r[0] = 0;
        return 1;
    }
    trace_print("vprintf", format, c->r[14]);
    HleArgs args = args_from_list(c, hle_arg(c, 1));
    const u32 length = hle_format(&args, HLE_SCRATCH_BASE, format, HLE_SCRATCH_SIZE);
    if (length >= HLE_SCRATCH_SIZE) {
        c->mem[HLE_SCRATCH_BASE + HLE_SCRATCH_SIZE - 1] = 0;
    }
    if (engine_logs_enabled()) {
        fputs((const char*)(c->mem + HLE_SCRATCH_BASE), stdout);
        fflush(stdout);
    }
    c->r[0] = length;
    return 1;
}

static int hle_vsprintf(GuestCtx* c) {
    const u32 out = hle_arg(c, 0);
    const char* format = hle_format_text(c, hle_arg(c, 1));
    if (format == NULL) {
        c->r[0] = 0;
        return 1;
    }
    HleArgs args = args_from_list(c, hle_arg(c, 2));
    c->r[0] = hle_format(&args, out, format, 0);
    return 1;
}

static int hle_vsnprintf(GuestCtx* c) {
    const u32 out = hle_arg(c, 0);
    const u32 limit = hle_arg(c, 1);
    const char* format = hle_format_text(c, hle_arg(c, 2));
    if (limit == 0 || format == NULL) {
        c->r[0] = 0;
        return 1;
    }
    HleArgs args = args_from_list(c, hle_arg(c, 3));
    c->r[0] = hle_format(&args, out, format, limit);
    return 1;
}

/* fwrite(ptr, size, count, stream) into the host's stdout: used for logs that are not
 * printf-shaped. */
static int hle_fwrite(GuestCtx* c) {
    const u32 address = hle_arg(c, 0);
    const u32 size = hle_arg(c, 1);
    const u32 count = hle_arg(c, 2);
    const u64 total = (u64)size * count;
    if (total != 0 && total < 0x4000000u && !hle_span(c, "fwrite", address, (u32)total)) {
        return 1;
    }
    if (total >= 0x4000000u) {
        c->r[0] = 0;
        return 1;
    }
    if (engine_logs_enabled()) {
        for (u64 index = 0; index < total; index++) {
            fputc(c->mem[address + index], stdout);
        }
        fflush(stdout);
    }
    c->r[0] = count;
    return 1;
}


/* ------------------------------------------------------------------ misc, libc */

/* Dinkumware's _Stod parses a double and applies an optional base-10 exponent power.
 * strtod passes pten as 0; non-zero scales by 10^pten. The double result is returned in d0.
 * endptr receives the guest address of the unparsed character when non-zero. */
static int hle_stod(GuestCtx* c) {
    const u32 str_addr = hle_arg(c, 0);
    const u32 endptr_addr = hle_arg(c, 1);
    const s32 pten = (s32)hle_arg(c, 2);
    const char* str = hle_string(c, str_addr);
    double result = 0.0;
    if (str != NULL) {
        char* host_end = NULL;
        result = strtod(str, &host_end);
        if (pten != 0) {
            result *= pow(10.0, (double)pten);
        }
        if (endptr_addr != 0) {
            const u32 end_guest = str_addr + (u32)(host_end - str);
            memcpy(c->mem + endptr_addr, &end_guest, sizeof end_guest);
        }
    } else if (endptr_addr != 0) {
        const u32 zero = 0;
        memcpy(c->mem + endptr_addr, &zero, sizeof zero);
    }
    u64 wide;
    memcpy(&wide, &result, 8);
    ir_set_vector(c, 32, (u128)wide); /* d0 */
    return 1;
}

/* `W2048_TRACE_PARSE=1`: every numeric attribute the frontend parses, with the text it came from.
 * "The XML says 175 and the screen ignores it" and "the runtime never parsed a 175" are two
 * different bugs, and the value alone cannot tell them apart (ANOM-037's layout work, task 53). */
static void trace_parse(const char* function, const char* text, u32 value, const GuestCtx* c) {
    static int enabled = -1;
    if (enabled < 0) {
        const char* const flag = getenv("W2048_TRACE_PARSE");
        enabled = (flag != NULL && flag[0] != '\0' && flag[0] != '0') ? 1 : 0;
    }
    if (!enabled) {
        return;
    }
    /* r4..r11 are the caller's callee-saved registers through an import stub, which is how the
     * destination of a parsed attribute can be seen from the parse itself (the caller is
     * FUN_81230e42, which stores the `_Stoul` result through a pointer argument held in one of them). */
    fprintf(stderr, "parse: %s(\"%s\") -> %u (0x%x) from 0x%08x r4=0x%08x r5=0x%08x r6=0x%08x "
                    "r7=0x%08x\n", function, text != NULL ? text : "", value, value, c->r[14],
            c->r[4], c->r[5], c->r[6], c->r[7]);
}

/* _Stoul parses an unsigned long with the given radix; standard strtoul semantics with base 0
 * auto-detecting hex or octal. Returns the 32-bit unsigned integer in r0. */
static int hle_stoul(GuestCtx* c) {
    const u32 str_addr = hle_arg(c, 0);
    const u32 endptr_addr = hle_arg(c, 1);
    const int base = (int)hle_arg(c, 2);
    const char* str = hle_string(c, str_addr);
    u32 result = 0;
    if (str != NULL) {
        char* host_end = NULL;
        result = (u32)strtoul(str, &host_end, base);
        if (endptr_addr != 0) {
            const u32 end_guest = str_addr + (u32)(host_end - str);
            memcpy(c->mem + endptr_addr, &end_guest, sizeof end_guest);
        }
    } else if (endptr_addr != 0) {
        const u32 zero = 0;
        memcpy(c->mem + endptr_addr, &zero, sizeof zero);
    }
    trace_parse("_Stoul", str, result, c);
    c->r[0] = result;
    return 1;
}

/* strtol(const char* str, char** endptr, int base) -> long (ISO C, 32-bit long on the console). It was an unmapped import
 * (the stub answered -1), and the Medius request correlator (FUN_8137dcbc) parses the reply's MessageID with it:
 * strtol("N", NULL, 10) == -1 never matched a request, so the MUIS universe reply was dropped and the boot task `Muis`
 * failed 10 s later with MediusErrorOutOfConnections (online-37). Semantics: leading space, optional sign, base 0 =
 * auto (0x / 0), result clamped to LONG_MIN/LONG_MAX (0x80000000/0x7fffffff); endptr = the str when no digits.
 * errno (ERANGE) is not written (the guest's errno cell is per thread; no caller of this import checks it). */
static int hle_strtol(GuestCtx* c) {
    const u32 str_addr = hle_arg(c, 0);
    const u32 endptr_addr = hle_arg(c, 1);
    const int base = (int)hle_arg(c, 2);
    const char* str = hle_string(c, str_addr);
    s32 result = 0;
    if (str != NULL) {
        char* host_end = NULL;
        const long long v = strtoll(str, &host_end, base);
        result = v > 0x7fffffffLL ? 0x7fffffff : v < -0x80000000LL ? (s32)0x80000000 : (s32)v;
        if (endptr_addr != 0 && endptr_addr + 4u <= GUEST_MEMORY_SIZE) {
            const u32 end_guest = str_addr + (u32)(host_end - str);
            memcpy(c->mem + endptr_addr, &end_guest, sizeof end_guest);
        }
    } else if (endptr_addr != 0 && endptr_addr + 4u <= GUEST_MEMORY_SIZE) {
        const u32 zero = 0;
        memcpy(c->mem + endptr_addr, &zero, sizeof zero);
    }
    trace_parse("strtol", str, (u32)result, c);
    c->r[0] = (u32)result;
    return 1;
}

/* _Stoll(const char* str, char** endptr, int base) -> long long (the Dinkumware strtoll, 64-bit result in r0 (low) : r1 (high),
 * AAPCS). It was an unmapped import (the stub answered r0 = -1 and left r1 alone): the eboot's libcurl parses `Content-Length:`
 * with it (curlx_strtoofft, FUN_8133b918 at 0x8133bdc8, base 10, endptr NULL), so every Content-Length reply got a size of
 * 0x????????ffffffff and the transfer never stopped at the body end: readwrite polled once more and raised
 * CURLE_PARTIAL_FILE (18) at EOF (online-40, ANOM-106 cause 6). Semantics: ISO C strtoll, clamped to LLONG_MIN/LLONG_MAX; errno
 * (ERANGE) is not written. */
static int hle_stoll(GuestCtx* c) {
    const u32 str_addr = hle_arg(c, 0);
    const u32 endptr_addr = hle_arg(c, 1);
    const int base = (int)hle_arg(c, 2);
    const char* str = hle_string(c, str_addr);
    long long result = 0;
    if (str != NULL) {
        char* host_end = NULL;
        result = strtoll(str, &host_end, base);
        if (endptr_addr != 0 && endptr_addr + 4u <= GUEST_MEMORY_SIZE) {
            const u32 end_guest = str_addr + (u32)(host_end - str);
            memcpy(c->mem + endptr_addr, &end_guest, sizeof end_guest);
        }
    } else if (endptr_addr != 0 && endptr_addr + 4u <= GUEST_MEMORY_SIZE) {
        const u32 zero = 0;
        memcpy(c->mem + endptr_addr, &zero, sizeof zero);
    }
    trace_parse("_Stoll", str, (u32)result, c);
    c->r[0] = (u32)((unsigned long long)result & 0xffffffffu);
    c->r[1] = (u32)((unsigned long long)result >> 32);
    return 1;
}

/* strdup(const char* s) -> char* (ISO/POSIX): a copy in the guest heap (guest free() releases it), NULL for NULL or when the
 * heap is exhausted. It was an unmapped import (the stub answered -1, a non-NULL invalid pointer); the eboot's libcurl copy uses
 * the C library's strdup as its default allocator callback (Curl_cstrdup), which is the lead for RetrieveURIStore's
 * `Reason = 0xc0220003` (online-37, NOT verified live: the 8-run budget was spent). */
static int hle_strdup(GuestCtx* c) {
    const u32 src = hle_arg(c, 0);
    c->r[0] = 0;
    if (src == 0 || src >= GUEST_MEMORY_SIZE) {
        return 1;
    }
    const u32 max = GUEST_MEMORY_SIZE - src;
    const u32 len = (u32)strnlen((const char*)(c->mem + src), max);
    if (len >= max) {
        return 1;                                   /* no terminator inside the guest memory */
    }
    const u32 dst = hle_alloc(c, len + 1);
    if (dst != 0) {
        memcpy(c->mem + dst, c->mem + src, (size_t)len + 1);
    }
    c->r[0] = dst;
    return 1;
}

/* ldiv computes quotient and remainder of two 32-bit signed integers.
 * AAPCS section 5.4: Composite types larger than 4 bytes (ldiv_t has two 32-bit longs = 8 bytes)
 * are returned in memory. The caller allocates the buffer and passes its address as an implicit
 * first parameter in r0: ldiv(&result, numer, denom) with r0 = &result, r1 = numer, r2 = denom.
 * The address is also returned in r0. */
static int hle_ldiv(GuestCtx* c) {
    const u32 out = c->r[0];
    const s32 numer = (s32)c->r[1];
    const s32 denom = (s32)c->r[2];
    s32 quot = 0;
    s32 rem = 0;
    if (denom == 0) {
        if (ENV_FLAG("W2048_TRACE_IMPORTS")) {
            fprintf(stderr, "hle: ldiv division by zero (numer=%d)\n", (int)numer);
        }
    } else if (numer == (s32)0x80000000 && denom == -1) {
        quot = 0x80000000u;
        rem = 0;
    } else {
        quot = numer / denom;
        rem = numer % denom;
    }
    if (out != 0 && (u64)out + 8 <= GUEST_MEMORY_SIZE) {
        memcpy(c->mem + out, &quot, sizeof quot);
        memcpy(c->mem + out + 4, &rem, sizeof rem);
    }
    c->r[0] = out;
    return 1;
}

/* sscanf walks the format string and stores parsed conversions into guest pointers supplied as
 * variadic arguments (r2, r3, then guest stack). Unlike host scanf, float conversion (%f) stores a
 * 32-bit single-precision float because the guest code passes float* buffers. Unmatched input or
 * running out of input before any conversion returns -1 (EOF). */
static int hle_sscanf(GuestCtx* c) {
    const u32 str_addr = hle_arg(c, 0);
    const u32 fmt_addr = hle_arg(c, 1);
    const char* str = hle_string(c, str_addr);
    const char* format = hle_string(c, fmt_addr);
    if (str == NULL || format == NULL) {
        c->r[0] = (u32)-1;
        return 1;
    }

    const char* in = str;
    const char* fmt = format;
    int stored = 0;
    int arg_index = 0;

    while (*fmt != '\0') {
        if (isspace((unsigned char)*fmt)) {
            while (isspace((unsigned char)*fmt)) {
                fmt++;
            }
            while (isspace((unsigned char)*in)) {
                in++;
            }
            continue;
        }

        if (*fmt != '%') {
            if (*in == *fmt) {
                in++;
                fmt++;
                continue;
            }
            break;
        }

        fmt++;
        if (*fmt == '%') {
            if (*in == '%') {
                in++;
                fmt++;
                continue;
            }
            break;
        }

        int suppress = 0;
        if (*fmt == '*') {
            suppress = 1;
            fmt++;
        }

        int width = 0;
        while (*fmt >= '0' && *fmt <= '9') {
            width = width * 10 + (*fmt++ - '0');
        }

        /* The length modifier decides how many bytes the target gets. Dropping it silently
         * is how `%lf` would store a float: the game's only format today is "%f", but a
         * title that writes `%lf` gets eight bytes or gets corruption. */
        int length = 0;                 /* 0 = int, 1 = long/ll or double, 2 = short */
        while (*fmt == 'l' || *fmt == 'h') {
            length = (*fmt == 'l') ? 1 : 2;
            fmt++;
        }

        char conv = *fmt;
        if (conv == '\0') {
            break;
        }
        fmt++;

        /* %n stores the characters consumed so far and consumes nothing (ISO C). */
        if (conv == 'n') {
            if (!suppress) {
                const u32 out_ptr = hle_arg(c, 2 + arg_index++);
                if (out_ptr != 0) {
                    const u32 word = (u32)(in - str);
                    memcpy(c->mem + out_ptr, &word, sizeof word);
                }
            }
            continue;
        }

        if (conv != 'c' && conv != '[') {
            while (isspace((unsigned char)*in)) {
                in++;
            }
        }

        if (*in == '\0') {
            break;
        }

        if (conv == '[') {
            /* Scanset (ISO C): `[^...]` negates, a leading `]` is a member, `a-z` is a range. The
             * eboot's libcurl parses every URL with "%15[^?&/:]://%c" and similar; without this the
             * request failed with CURLE_URL_MALFORMAT (SvoErrorCode 0xc0220003, online-38). */
            int negate = 0;
            if (*fmt == '^') {
                negate = 1;
                fmt++;
            }
            const char* set_start = fmt;
            if (*fmt == ']') {
                fmt++;
            }
            while (*fmt != '\0' && *fmt != ']') {
                fmt++;
            }
            const char* set_end = fmt;          /* the closing ']' (or the end of a bad format) */
            if (*fmt == ']') {
                fmt++;
            }
            u32 out_ptr = 0;
            if (!suppress) {
                out_ptr = hle_arg(c, 2 + arg_index++);
            }
            int read_count = 0;
            while (*in != '\0' && (width == 0 || read_count < width)) {
                const unsigned char ch = (unsigned char)*in;
                int member = 0;
                for (const char* p = set_start; p < set_end; p++) {
                    if (p + 2 < set_end && p[1] == '-' && (unsigned char)p[0] <= (unsigned char)p[2]) {
                        if (ch >= (unsigned char)p[0] && ch <= (unsigned char)p[2]) {
                            member = 1;
                        }
                        p += 2;
                    } else if (ch == (unsigned char)*p) {
                        member = 1;
                    }
                    if (member) {
                        break;
                    }
                }
                if (member == negate) {
                    break;
                }
                if (!suppress && out_ptr != 0) {
                    c->mem[out_ptr + read_count] = ch;
                }
                read_count++;
                in++;
            }
            if (read_count == 0) {
                break;
            }
            if (!suppress && out_ptr != 0) {
                c->mem[out_ptr + read_count] = '\0';
            }
            if (!suppress) {
                stored++;
            }
        } else if (conv == 'c') {
            const int count_to_read = (width > 0) ? width : 1;
            u32 out_ptr = 0;
            if (!suppress) {
                out_ptr = hle_arg(c, 2 + arg_index++);
            }
            int read_count = 0;
            while (read_count < count_to_read && *in != '\0') {
                if (!suppress && out_ptr != 0) {
                    c->mem[out_ptr + read_count] = (u8)*in;
                }
                read_count++;
                in++;
            }
            if (read_count < count_to_read) {
                break;
            }
            if (!suppress) {
                stored++;
            }
        } else if (conv == 's') {
            u32 out_ptr = 0;
            if (!suppress) {
                out_ptr = hle_arg(c, 2 + arg_index++);
            }
            int read_count = 0;
            while (*in != '\0' && !isspace((unsigned char)*in) &&
                   (width == 0 || read_count < width)) {
                if (!suppress && out_ptr != 0) {
                    c->mem[out_ptr + read_count] = (u8)*in;
                }
                read_count++;
                in++;
            }
            if (read_count == 0) {
                break;
            }
            if (!suppress && out_ptr != 0) {
                c->mem[out_ptr + read_count] = '\0';
            }
            if (!suppress) {
                stored++;
            }
        } else if (conv == 'd' || conv == 'i' || conv == 'u' ||
                   conv == 'x' || conv == 'X' || conv == 'o') {
            int base = 10;
            if (conv == 'x' || conv == 'X') {
                base = 16;
            } else if (conv == 'o') {
                base = 8;
            } else if (conv == 'i') {
                base = 0;
            }

            char temp[128];
            const char* parse_str = in;
            if (width > 0) {
                size_t in_len = strlen(in);
                size_t copy_len = (size_t)width < in_len ? (size_t)width : in_len;
                if (copy_len >= sizeof(temp)) {
                    copy_len = sizeof(temp) - 1;
                }
                memcpy(temp, in, copy_len);
                temp[copy_len] = '\0';
                parse_str = temp;
            }

            char* end = NULL;
            unsigned long val;
            if (conv == 'd' || conv == 'i') {
                val = (unsigned long)strtol(parse_str, &end, base);
            } else {
                val = strtoul(parse_str, &end, base);
            }

            if (end == parse_str) {
                break;
            }
            in += (end - parse_str);

            if (!suppress) {
                const u32 out_ptr = hle_arg(c, 2 + arg_index++);
                if (out_ptr != 0) {
                    if (length == 2) {
                        const u16 half = (u16)val;
                        memcpy(c->mem + out_ptr, &half, sizeof half);
                    } else if (length == 1) {
                        const u64 wide = (u64)val;
                        memcpy(c->mem + out_ptr, &wide, sizeof wide);
                    } else {
                        const u32 word = (u32)val;
                        memcpy(c->mem + out_ptr, &word, sizeof word);
                    }
                }
                stored++;
            }
        } else if (conv == 'f' || conv == 'e' || conv == 'E' ||
                   conv == 'g' || conv == 'G') {
            char temp[128];
            const char* parse_str = in;
            if (width > 0) {
                size_t in_len = strlen(in);
                size_t copy_len = (size_t)width < in_len ? (size_t)width : in_len;
                if (copy_len >= sizeof(temp)) {
                    copy_len = sizeof(temp) - 1;
                }
                memcpy(temp, in, copy_len);
                temp[copy_len] = '\0';
                parse_str = temp;
            }

            char* end = NULL;
            float val = strtof(parse_str, &end);
            if (end == parse_str) {
                break;
            }
            in += (end - parse_str);

            if (!suppress) {
                const u32 out_ptr = hle_arg(c, 2 + arg_index++);
                if (out_ptr != 0) {
                    if (length == 1) {
                        const double wide = (double)val;
                        memcpy(c->mem + out_ptr, &wide, sizeof wide);   /* "%lf" */
                    } else {
                        memcpy(c->mem + out_ptr, &val, sizeof val);     /* "%f" */
                    }
                }
                stored++;
            }
        } else {
            if (ENV_FLAG("W2048_TRACE_IMPORTS")) {
                fprintf(stderr, "hle: sscanf unsupported conversion '%%%c' in format \"%s\"\n",
                        conv, format);
            }
            break;
        }
    }

    c->r[0] = (stored == 0) ? (u32)-1 : (u32)stored;
    return 1;
}

/* ------------------------------------------------------- kernel memory blocks */

static int hle_alloc_mem_block(GuestCtx* c) {
    const char* name = hle_string(c, hle_arg(c, 0));
    const u32 type = hle_arg(c, 1);
    const u32 size = hle_arg(c, 2);
    const u32 options = hle_arg(c, 3);
    /* SceKernelAllocMemBlockOpt is `{ size, attr, alignment, ... }`, so the alignment is the
     * third word and everything the game hands GXM is aligned to it. */
    u32 alignment = 16;
    if (options != 0) {
        u32 value;
        memcpy(&value, c->mem + options + 8, sizeof value);
        if ((value & (value - 1)) == 0 && value >= 16 && value <= 0x1000000) {
            alignment = value;
        }
    }
    const u32 uid = memory_alloc_block(name, type, size, alignment);
    if (uid == 0) {
        c->r[0] = SCE_KERNEL_ERROR_NO_MEMORY;
        return 1;
    }
    c->r[0] = uid;
    return 1;
}

static int hle_free_mem_block(GuestCtx* c) {
    c->r[0] = memory_free_block(hle_arg(c, 0));
    return 1;
}

static int hle_get_mem_block_base(GuestCtx* c) {
    const u32 uid = hle_arg(c, 0);
    const u32 out = hle_arg(c, 1);
    const u32 base = memory_block_base(uid);
    if (base == 0 || out == 0) {
        c->r[0] = SCE_KERNEL_ERROR_ILLEGAL_ID;
        return 1;
    }
    memcpy(c->mem + out, &base, sizeof base);
    c->r[0] = 0;
    return 1;
}

static int hle_find_mem_block_by_addr(GuestCtx* c) {
    const u32 uid = memory_find_block(hle_arg(c, 0), hle_arg(c, 1));
    c->r[0] = (uid != 0) ? uid : SCE_KERNEL_ERROR_ILLEGAL_ID;
    return 1;
}

static int hle_ignore(GuestCtx* c) { (void)c; return 1; }

static int hle_zero(GuestCtx* c) { c->r[0] = 0; return 1; }

/* `rand`/`srand`: the console's own generator, not the host C library's.
 *
 * The game seeds the generator and then draws from it, so a constant answer is not a neutral one.
 * This was `hle_zero` - every `rand()` returned 0 - and the title screen's first random draw came
 * back as a null pointer that the guest turned into a GXM address (`| 0x80000000`), read at
 * 0x80000000: harmless in a flat run (the page is mapped and reads as zeros), fatal in a live one
 * (the port has that page protected, so the read is "Unhandled access to 0x480000000", ANOM-036).
 *
 * It answers with `SceLibc`'s own algorithm, decompiled from `work/decrypted/elf/libc.elf`
 * (`srand` at `0x81003274`, `rand` at `0x81002e9c`, state at `0x8103d0a8`): Knuth's 64-bit MMIX
 * LCG, `state = state * 0x5851f42d4c957f2d + 1`, returning bits [62:32]:
 *
 *   0x81002ea2/v  movw ip, #0xf42d ; movt ip, #0x5851     multiplier high
 *   0x81002ea6    movw r1, #0x7f2d ; movt r1, #0x4c95     multiplier low
 *   0x81002ec8    umull r2, r3, r4, r2 ; adds r2, #1 ; adc r3, ...   state * K + 1
 *   0x81002ee0    ubfx r0, r3, #0, #31                   (uint32_t)(state >> 32) & 0x7fffffff
 *
 * `srand(seed)` stores `(uint64_t)seed` (r0 with r1 = 0) and the `.data` initial value is 1, which
 * is exactly what the guest's own `srand` call site seeds it with a clock reading
 * (`FUN_81003dd2`, `srand(sceKernelGetProcessTimeWide() / 1000)`), so the sequence is *not*
 * reproducible across runs or against the reference emulator, which runs this same LCG as LLE
 * `libc.suprx`. `W2048_RAND_SEED=<uint32>` (opt-in, D63) re-anchors it: the state starts at that seed and
 * the boot clock `srand` (FUN_81003dd2) resets it to that seed instead of the clock reading; every other `srand(x)` keeps x.
 * `W2048_TRACE_RAND=1` logs each call with the caller's link register, which is what names which
 * call site took the draw (the attract-mode picks are `lr=0x812bd0cf` and `lr=0x812bd32f`). */
#define SCE_LIBC_RAND_MULT 0x5851f42d4c957f2dULL

static u64 sce_libc_rand_state = 1ULL;
static int rand_config_read = 0;
static int rand_seed_set = 0;              /* W2048_RAND_SEED was given */
static u32 rand_seed = 0;
static int rand_trace = 0;
static u64 rand_srand_seq = 0;
static u64 rand_rand_seq = 0;

/* Read the environment once. `hle_rand_state_reset` re-reads it, so one process can exercise more
 * than one seed (the unit test does); nothing else touches the state. */
void hle_rand_state_reset(void) {
    rand_config_read = 0;
    rand_seed_set = 0;
    rand_seed = 0;
    rand_trace = 0;
    rand_srand_seq = 0;
    rand_rand_seq = 0;
    sce_libc_rand_state = 1ULL;
}

static void hle_rand_config(void) {
    if (rand_config_read) {
        return;
    }
    rand_config_read = 1;
    rand_trace = getenv("W2048_TRACE_RAND") != NULL;
    const char* const env = getenv("W2048_RAND_SEED");
    if (env != NULL && *env != '\0') {
        char* end = NULL;
        const unsigned long long value = strtoull(env, &end, 0);
        if (end != NULL && *end == '\0' && value <= 0xFFFFFFFFULL) {
            rand_seed_set = 1;
            rand_seed = (u32)value;
            sce_libc_rand_state = (u64)rand_seed;
        }
    }
}

static u32 sce_libc_rand_next(void) {
    sce_libc_rand_state = sce_libc_rand_state * SCE_LIBC_RAND_MULT + 1ULL;
    return (u32)(sce_libc_rand_state >> 32) & 0x7FFFFFFFu;
}

static int hle_srand(GuestCtx* c) {
    hle_rand_config();
    const u32 guest_seed = hle_arg(c, 0);
    /* D63 (2026-11-24): a pinned seed replaces ONLY the game's boot clock seeding, `srand(sceKernelGetProcessTimeWide() / 1000)`
     * in FUN_81003dd2 (call at 0x81003e92). Every other `srand(x)` keeps x: the event lookup FUN_812ba9b6 does
     * `srand(event_id); rand()`, which is already deterministic, and pinning it changed game behaviour (ANOM-107, online-49).
     * `--rand-seed` is refused with `--online`, so there is one rule for all modes. */
    const int clock_site = c->r[14] >= 0x81003dd2u && c->r[14] < 0x81003ea0u;
    const u32 applied = (rand_seed_set && clock_site) ? rand_seed : guest_seed;
    sce_libc_rand_state = (u64)applied;
    if (rand_trace) {
        fprintf(stderr, "[RAND] srand #%llu lr=0x%08x seed=%u (effective=%u)\n",
                (unsigned long long)++rand_srand_seq, c->r[14], guest_seed, applied);
    }
    return 1;
}

static int hle_rand(GuestCtx* c) {
    hle_rand_config();
    const u32 value = sce_libc_rand_next();
    if (rand_trace) {
        fprintf(stderr, "[RAND] rand  #%llu lr=0x%08x val=%u\n",
                (unsigned long long)++rand_rand_seq, c->r[14], value);
    }
    c->r[0] = value;
    return 1;
}

/* ------------------------------------------------------------------ SceFiber
 *
 * `sceFiberGetSelf(SceFiber **fiber)` asks which fiber the calling thread runs on. Nothing here ever
 * switches to a fiber, so the answer is "none": a null fiber written through the out-pointer and
 * `SCE_FIBER_OK`, which is what Vita3K answers for a thread that has no fiber
 * (SceFiber.cpp, sceFiberGetSelf). The unanswered stub returned -1, a non-null value the game could
 * follow as a fiber pointer. */

#define SCE_FIBER_ERROR_NULL 0x80590001u

static int hle_fiber_get_self(GuestCtx* c) {
    const u32 out = hle_arg(c, 0);
    if (out == 0) {
        c->r[0] = SCE_FIBER_ERROR_NULL;
        return 1;
    }
    if ((u64)out + sizeof(u32) <= GUEST_MEMORY_SIZE) {
        const u32 none = 0;
        memcpy(c->mem + out, &none, sizeof none);
    }
    c->r[0] = 0;                                    /* SCE_FIBER_OK */
    return 1;
}

/* ---------------------------------------------------------------- audio (SceNgs)
 *
 * The game's sound system is `SceNgs` - a system, racks of voices, patches between them - and its
 * audio thread reads the mixed granule out of the master buss with `sceNgsVoiceGetStateData`. The
 * engine itself is ngs.c, a host implementation of what the console's audio DSP does (its imports
 * are in `ngs_entries`, which `hle_lookup` searches); what belongs here is the *device* underneath
 * it and the note that the two halves are separate: NGS produces the PCM, `SceAudioOut` plays it.
 */

/* ---------------------------------------------------------------- audio output (SceAudio)
 *
 * `sceAudioOutOpenPort` is the one call that decides whether the game's audio thread lives: with it
 * unanswered the thread printed `Error: sceAudioOutOpenPort() ffffffff` and exited, which leaves the
 * music manager's feeder without a port.
 *
 * The contract is `vita-headers`' `psp2/audioout.h` plus `psp2common/audioout.h`: `len` is a frame
 * count (64..65472, a multiple of 64), a MAIN port must run at 48 kHz, `mode` 0 is mono and 1
 * stereo, the samples are interleaved s16, `sceAudioOutOutput` takes a *pointer* (there is no length
 * argument - the length is the port's) and blocks until the buffer is accepted, and a NULL buffer
 * waits for what is already queued. The volume is Q15 per channel, left then right, `1` and `2` in
 * the mask selecting them - and both values are read even for a mono port.
 *
 * The ports are the guest's, the device is the machine's: several ports can be open at once (the
 * main output, background music, voice), each at its own rate and channel count, and the device
 * plays whichever opened first at its format. That is what `audio_device_push`'s conversion is for.
 */

#define SCE_AUDIO_MIN_LEN 64
#define SCE_AUDIO_MAX_LEN 65472
#define SCE_AUDIO_OUT_MAX_VOL 32768              /* Q15 unity gain */

#define SCE_AUDIO_OUT_ERROR_NOT_OPENED 0x80260001u
#define SCE_AUDIO_OUT_ERROR_BUSY 0x80260002u
#define SCE_AUDIO_OUT_ERROR_INVALID_PORT 0x80260003u
#define SCE_AUDIO_OUT_ERROR_INVALID_POINTER 0x80260004u
#define SCE_AUDIO_OUT_ERROR_PORT_FULL 0x80260005u
#define SCE_AUDIO_OUT_ERROR_INVALID_SIZE 0x80260006u
#define SCE_AUDIO_OUT_ERROR_INVALID_FORMAT 0x80260007u
#define SCE_AUDIO_OUT_ERROR_INVALID_SAMPLE_FREQ 0x80260008u
#define SCE_AUDIO_OUT_ERROR_INVALID_VOLUME 0x80260009u
#define SCE_AUDIO_OUT_ERROR_INVALID_PORT_TYPE 0x8026000Au

#define AUDIO_OUT_PORT_TYPE_MAIN 0
#define AUDIO_OUT_PORT_TYPE_BGM 1
#define AUDIO_OUT_PORT_TYPE_VOICE 2

/* FW 3.60 allows eight MAIN ports, one BGM and one VOICE; the table is the guest's side of that
 * and the device is shared. Nothing here is keyed by a guest allocation, so a fixed table is the
 * platform's own limit rather than an invented one. */
#define AUDIO_OUT_MAX_PORTS 16

typedef struct {
    int open;
    u32 type;
    u32 length;                                  /* frames per buffer */
    u32 frequency;
    u32 channels;                                /* 1 = mono, 2 = stereo */
    s32 volume[2];                               /* Q15, left then right */
    u64 next_deadline_us;                        /* jitter-free cadence pacer */
    u64 cadence_anchor_us;
    u64 cadence_samples;
} AudioOutPort;

static AudioOutPort audio_out_ports[AUDIO_OUT_MAX_PORTS];

/* What reached every port: buffers, bytes, and how many of them carried anything but silence. A run
 * that reports "audio port open, 0 non-silent buffers" is a game that is not producing PCM, which
 * is a different problem from a device that is not playing it (hle_audio_out_stats, the test). */
static u64 audio_out_opens;
static u64 audio_out_buffers;
static u64 audio_out_bytes;
static u64 audio_out_non_silent;
static s32 audio_out_peak;
static int audio_out_trace = -1;

/* Audio-out cadence instruments (flight log, docs/notes/hle-abi.md "sceAudioOutOutput: the contract").
 * lag = how far past its cadence deadline the call arrived, in microseconds (negative = early, i.e.
 * the call waited). `behind` counts calls that arrived late with a loud buffer, `behind_run` is the
 * current streak of them, and `catchup` how often the legacy path ran back-to-back without yielding. */
static s64 audio_out_lag_us;
static s64 audio_out_lag_max_us;
static u64 audio_out_calls;
static u64 audio_out_behind;
static u64 audio_out_behind_run;
static u64 audio_out_behind_run_max;
static u64 audio_out_underruns;           /* late by more than a buffer: the cadence was re-anchored (contract fix) */
static int audio_out_legacy = -1;

static int audio_out_legacy_mode(void) {
    if (audio_out_legacy < 0) {
        const char* value = getenv("W2048_AUDIO_OUT_LEGACY");
        audio_out_legacy = (value != NULL && value[0] != '\0' && value[0] != '0') ? 1 : 0;
    }
    return audio_out_legacy;
}

static int audio_trace(void) {
    if (audio_out_trace < 0) {
        const char* value = getenv("W2048_TRACE_AUDIO");
        audio_out_trace = (value != NULL && value[0] != '\0' && value[0] != '0') ? 1 : 0;
    }
    return audio_out_trace;
}

/* Peak and the count of non-zero samples, which is what says whether a buffer is music or silence
 * without printing 2,048 numbers. */
static void audio_buffer_stats(const s16* samples, u32 count, s32* peak, u32* loud) {
    s32 top = 0;
    u32 non_zero = 0;
    for (u32 index = 0; index < count; index++) {
        const s32 value = samples[index];
        const s32 magnitude = value < 0 ? -value : value;
        if (magnitude > top) {
            top = magnitude;
        }
        if (value != 0) {
            non_zero++;
        }
    }
    *peak = top;
    *loud = non_zero;
}

static AudioOutPort* audio_out_port(u32 handle) {
    if (handle >= AUDIO_OUT_MAX_PORTS || !audio_out_ports[handle].open) {
        return NULL;
    }
    return &audio_out_ports[handle];
}

static int hle_audio_out_open_port(GuestCtx* c) {
    const u32 type = hle_arg(c, 0);
    const s32 length = (s32)hle_arg(c, 1);
    const u32 frequency = hle_arg(c, 2);
    const u32 mode = hle_arg(c, 3);
    if (type > AUDIO_OUT_PORT_TYPE_VOICE) {
        c->r[0] = SCE_AUDIO_OUT_ERROR_INVALID_PORT_TYPE;
        return 1;
    }
    if (type == AUDIO_OUT_PORT_TYPE_MAIN && frequency != 48000) {
        c->r[0] = SCE_AUDIO_OUT_ERROR_INVALID_SAMPLE_FREQ;
        return 1;
    }
    if (mode != 0 && mode != 1) {                  /* mono, stereo */
        c->r[0] = SCE_AUDIO_OUT_ERROR_INVALID_FORMAT;
        return 1;
    }
    if (length < SCE_AUDIO_MIN_LEN || length > SCE_AUDIO_MAX_LEN ||
        (length % SCE_AUDIO_MIN_LEN) != 0) {
        c->r[0] = SCE_AUDIO_OUT_ERROR_INVALID_SIZE;
        return 1;
    }
    u32 handle = AUDIO_OUT_MAX_PORTS;
    for (u32 index = 0; index < AUDIO_OUT_MAX_PORTS; index++) {
        if (!audio_out_ports[index].open) {
            handle = index;
            break;
        }
    }
    if (handle == AUDIO_OUT_MAX_PORTS) {
        c->r[0] = SCE_AUDIO_OUT_ERROR_PORT_FULL;
        return 1;
    }
    AudioOutPort* port = &audio_out_ports[handle];
    memset(port, 0, sizeof *port);
    port->open = 1;
    port->type = type;
    port->length = (u32)length;
    port->frequency = frequency;
    port->channels = (mode == 1) ? 2u : 1u;
    port->volume[0] = port->volume[1] = SCE_AUDIO_OUT_MAX_VOL;
    audio_out_opens++;
    audio_device_port_open(handle);
    /* The device follows the first port; a later port at another rate is converted on the way in.
     * A device that will not open is not an error - the port exists and the guest is unaffected. */
    if (!audio_device_active()) {
        audio_device_open(frequency);
    }
    if (audio_trace()) {
        fprintf(stderr, "audio: open port %u type=%u length=%d freq=%u mode=%u (%s), device %s\n",
                handle, type, length, frequency, mode,
                port->channels == 2 ? "stereo" : "mono", audio_device_name());
    }
    c->r[0] = handle;
    return 1;
}

/* `sceAudioOutOutput(port, buffer)`: the second argument is a *pointer* to the PCM; the length is
 * the granularity the port was opened with (the call takes no length). It used to be read as a
 * length, so the delay spent here came from a guest address (0x82xxxxxx -> hours of guest time)
 * instead of the port. The call blocks until the device has taken the buffer, which is the time the
 * hardware spends draining it: on the device that is one buffer period, and a runtime that returns
 * instantly turns the game's audio thread into a spin loop that owns the CPU (ANOM-034). The guest
 * clock is virtual, so this costs the run no wall time, only guest time. */
static int hle_audio_out_output(GuestCtx* c) {
    const u32 handle = hle_arg(c, 0);
    const u32 buffer = hle_arg(c, 1);
    AudioOutPort* port = audio_out_port(handle);
    if (port == NULL) {
        c->r[0] = SCE_AUDIO_OUT_ERROR_INVALID_PORT;
        return 1;
    }
    const u32 length = port->length;
    const u32 channels = port->channels;
    const u32 samples = length * channels;
    const u32 bytes = samples * (u32)sizeof(s16);
    audio_out_calls++;
#if !W2048_RELEASE
    {   /* Test switches (validation of the long-run instruments; compiled out of the release profile):
         * W2048_TEST_STALL_AT=<frame> makes the calling (audio) thread spin on the host for
         * W2048_TEST_STALL_SECS (default 12) without yielding, once - the watchdog must fire;
         * W2048_TEST_AUDIO_LAG_AT=<frame> moves this port's cadence deadline 200 ms into the past, once -
         * the flight log's lag column must show it. */
        static int stall_done, lag_done;
        static unsigned stall_at = ~0u, lag_at = ~0u;
        static int tests_read;
        if (!tests_read) {
            tests_read = 1;
            const char* a = getenv("W2048_TEST_STALL_AT");
            const char* b = getenv("W2048_TEST_AUDIO_LAG_AT");
            if (a != NULL && a[0] != '\0') stall_at = (unsigned)strtoul(a, NULL, 0);
            if (b != NULL && b[0] != '\0') lag_at = (unsigned)strtoul(b, NULL, 0);
        }
        if ((stall_at != ~0u || lag_at != ~0u) && buffer != 0) {
            const unsigned frame = gxm_live_get_frame();
            if (!stall_done && stall_at != ~0u && frame >= stall_at) {
                stall_done = 1;
                const char* secs = getenv("W2048_TEST_STALL_SECS");
                const double wait = (secs != NULL && secs[0] != '\0') ? atof(secs) : 12.0;
                struct timespec t0, t1;
                clock_gettime(CLOCK_MONOTONIC, &t0);
                fprintf(stderr, "hle: TEST switch: the audio thread spins on the host for %.0f s at frame %u\n", wait, frame);
                do {
                    clock_gettime(CLOCK_MONOTONIC, &t1);
                } while ((double)(t1.tv_sec - t0.tv_sec) + (double)(t1.tv_nsec - t0.tv_nsec) * 1e-9 < wait);
                fprintf(stderr, "hle: TEST switch: the audio thread spin ended\n");
            }
            if (!lag_done && lag_at != ~0u && frame >= lag_at && port->cadence_anchor_us != 0) {
                lag_done = 1;
                port->next_deadline_us -= 200000ull;
                port->cadence_anchor_us -= 200000ull;
                fprintf(stderr, "hle: TEST switch: audio cadence deadline moved 200 ms into the past at frame %u\n", frame);
            }
        }
    }
#endif

    /* A NULL buffer waits for what has already been queued (the SDK's "wait until the port's
     * previously queued audio has finished playing"), and the wait is the buffer period. */
    if (buffer == 0) {
        audio_device_drain_port(handle);
        if (length != 0 && port->frequency != 0) {
            const u64 usec = (u64)length * 1000000ull / (u64)port->frequency;
            if (usec != 0) {
                guest_thread_delay((u32)usec);
            }
        }
        port->cadence_anchor_us = 0;
        port->cadence_samples = 0;
        port->next_deadline_us = 0;
        c->r[0] = 0;
        return 1;
    }

    /* Advance the guest audio mixer frame counter (0x8153c75c) while nothing else does.
     * snd_UnloadBank waits for (now - bank_unload_tick >= 1) to confirm the audio DMA has moved past
     * the bank before freeing it; with the NGS engine stubbed the guest's own mixer loop skipped the
     * increment, and the wait deadlocked on leaving attract mode. Now that NGS renders, the guest
     * advances the counter itself and a second increment would count the DMA twice. */
    if (!ngs_active() && 0x8153c75c + sizeof(u32) <= GUEST_MEMORY_SIZE) {
        *(u32*)(c->mem + 0x8153c75c) += 1;
    }

    s32 peak = 0;
    u32 loud = 0;
    if (samples != 0 && (u64)buffer + bytes <= GUEST_MEMORY_SIZE && !c->faulted) {
        const s16* pcm = (const s16*)(const void*)(c->mem + buffer);
        audio_buffer_stats(pcm, samples, &peak, &loud);
        audio_out_buffers++;
        audio_out_bytes += bytes;
        if (loud != 0) {
            audio_out_non_silent++;
        }
        if (peak > audio_out_peak) {
            audio_out_peak = peak;
        }
        /* The port's own Q15 volume, then the device (which converts the rate and channel count to
         * its own). Unity is 32768, so the scaling is a shift-free 15-bit multiply. */
        if (port->volume[0] != SCE_AUDIO_OUT_MAX_VOL || port->volume[1] != SCE_AUDIO_OUT_MAX_VOL) {
            s16* scaled = (s16*)malloc(bytes);
            if (scaled != NULL) {
                for (u32 index = 0; index < samples; index++) {
                    const s32 gain = port->volume[channels == 1 ? 0 : index & 1u];
                    scaled[index] = (s16)(((s32)pcm[index] * gain) / SCE_AUDIO_OUT_MAX_VOL);
                }
                audio_device_push_port(handle, scaled, length, channels, port->frequency);
                free(scaled);
            } else {
                audio_device_push_port(handle, pcm, length, channels, port->frequency);
            }
        } else {
            audio_device_push_port(handle, pcm, length, channels, port->frequency);
        }
        if (audio_trace() && audio_out_buffers <= 512) {
            fprintf(stderr, "audio: output #%llu port=%u buf=0x%08x %u frames %uch peak=%d "
                            "non_zero=%u/%u\n", (unsigned long long)audio_out_buffers, handle,
                    buffer, length, channels, peak, loud, samples);
        }
    }
    if (length != 0 && port->frequency != 0) {
        const u64 buffer_us = (u64)length * 1000000ull / (u64)port->frequency;
        if (guest_time_is_realtime()) {
            if (loud == 0 && port->cadence_anchor_us == 0) {
                guest_thread_yield();
            } else {
                const u64 now = guest_time_us();
                /* Cadence pacer: advance cadence_samples by length on each buffer.
                 * If first buffer, or if time jumped/paused by > 500ms, re-anchor. */
                if (port->cadence_anchor_us == 0 || now > port->next_deadline_us + 500000ull ||
                    now + 500000ull < port->next_deadline_us) {
                    port->cadence_anchor_us = now;
                    port->cadence_samples = length;
                    port->next_deadline_us = port->cadence_anchor_us + (port->cadence_samples * 1000000ull / (u64)port->frequency);
                    guest_thread_delay_until(port->next_deadline_us);
                } else {
                    port->cadence_samples += length;
                    port->next_deadline_us = port->cadence_anchor_us + (port->cadence_samples * 1000000ull / (u64)port->frequency);
                    audio_out_lag_us = (s64)now - (s64)port->next_deadline_us;
                    if (audio_out_lag_us > audio_out_lag_max_us) {
                        audio_out_lag_max_us = audio_out_lag_us;
                    }
                    if (port->next_deadline_us > now) {
                        audio_out_behind_run = 0;
                        guest_thread_delay_until(port->next_deadline_us);
                    } else {
                        /* Behind the cadence. The device blocks a caller whose buffer it cannot take, so a
                         * late caller still gives the CPU up (and the other threads run) before it goes
                         * on; the legacy path (W2048_AUDIO_OUT_LEGACY=1) only yielded for silence, so a
                         * loud audio thread that was behind called back at once, mixing (sceNgsSystemUpdate)
                         * a granule per slice without ever letting the frame loop run. */
                        audio_out_behind++;
                        audio_out_behind_run++;
                        if (audio_out_behind_run > audio_out_behind_run_max) {
                            audio_out_behind_run_max = audio_out_behind_run;
                        }
                        if (!audio_out_legacy_mode() && (u64)(now - port->next_deadline_us) > buffer_us) {
                            /* More than a whole buffer late is an underrun: the device played silence for it and
                             * carries on from now. Vita3K does the same (it sets last_output = now after a late
                             * call and waits from there); it has no catch-up burst. Re-anchor the cadence here and
                             * take the first-buffer path: one period of waiting, not ~19 buffers back to back. */
                            audio_out_underruns++;
                            audio_out_behind_run = 0;
                            port->cadence_anchor_us = now;
                            port->cadence_samples = length;
                            port->next_deadline_us = now + buffer_us;
                            guest_thread_delay_until(port->next_deadline_us);
                        } else if (loud == 0 || !audio_out_legacy_mode()) {
                            guest_thread_yield();
                        }
                    }
                }
            }
        } else if (buffer_us != 0) {
            guest_thread_delay((u32)buffer_us);         /* blocks; a no-op outside a guest thread */
        }
    }
    c->r[0] = 0;
    return 1;
}

/* `sceAudioOutSetVolume(port, ch, vol)`: Q15 per channel, left then right, and both words are read
 * even for a mono port (the SDK says so explicitly). A game process may use 0..32768. */
static int hle_audio_out_set_volume(GuestCtx* c) {
    const u32 handle = hle_arg(c, 0);
    const u32 mask = hle_arg(c, 1);
    const u32 volumes = hle_arg(c, 2);
    AudioOutPort* port = audio_out_port(handle);
    if (port == NULL) {
        c->r[0] = SCE_AUDIO_OUT_ERROR_INVALID_PORT;
        return 1;
    }
    if (volumes == 0 || (u64)volumes + 8 > GUEST_MEMORY_SIZE) {
        c->r[0] = SCE_AUDIO_OUT_ERROR_INVALID_POINTER;
        return 1;
    }
    s32 requested[2];
    memcpy(requested, c->mem + volumes, sizeof requested);
    for (int channel = 0; channel < 2; channel++) {
        if ((mask & (1u << channel)) == 0) {
            continue;
        }
        if (requested[channel] < 0) {
            c->r[0] = SCE_AUDIO_OUT_ERROR_INVALID_VOLUME;
            return 1;
        }
        port->volume[channel] = requested[channel] > SCE_AUDIO_OUT_MAX_VOL
                                    ? SCE_AUDIO_OUT_MAX_VOL
                                    : requested[channel];
    }
    if (audio_trace()) {
        fprintf(stderr, "audio: port %u volume mask %u -> %d/%d (Q15)\n", handle, mask,
                port->volume[0], port->volume[1]);
    }
    c->r[0] = 0;
    return 1;
}

static int hle_audio_out_release_port(GuestCtx* c) {
    const u32 handle = hle_arg(c, 0);
    AudioOutPort* port = audio_out_port(handle);
    if (port == NULL) {
        c->r[0] = SCE_AUDIO_OUT_ERROR_INVALID_PORT;
        return 1;
    }
    memset(port, 0, sizeof *port);
    audio_device_port_close(handle);
    int any_open = 0;
    for (u32 index = 0; index < AUDIO_OUT_MAX_PORTS; index++) {
        any_open |= audio_out_ports[index].open;
    }
    if (!any_open) {
        audio_device_drain();
    }
    if (audio_trace()) {
        fprintf(stderr, "audio: released port %u (device %s)\n", handle, audio_device_name());
    }
    c->r[0] = 0;
    return 1;
}

/* `sceAudioOutGetAdopt(type)`: whether the system has adopted that output profile. All three are
 * always enabled here, as they are in the reference emulator (Vita3K's `sceAudioOutGetAdopt`
 * answers 1 for every type), so the answer is 1. */
static int hle_audio_out_get_adopt(GuestCtx* c) {
    const u32 type = hle_arg(c, 0);
    if (type > AUDIO_OUT_PORT_TYPE_VOICE) {
        c->r[0] = SCE_AUDIO_OUT_ERROR_INVALID_PORT_TYPE;
        return 1;
    }
    c->r[0] = 1;
    return 1;
}

/* ------------------------------------------------------------ devices this runtime lacks
 *
 * WipEout 2048 polls the touch panel, the motion sensor and the system gesture recogniser every
 * frame. There is no touch panel and no motion sensor here, so the answers below are what the
 * device itself reports in that state - no events, an unused state structure - instead of values
 * invented to keep the game quiet. Each is a decision, written down in
 * docs/notes/recompiler-runtime.md, and each one is the "nothing happened" answer rather than a guess
 * at what the game wants to hear. */

/* 1 and the structure zeroed when it may be written, 0 when the guest passed a bad pointer. A bad
 * pointer here is a wrong call, not a reason to trap the guest: the import returns an error. */
static int hle_zero_guest(GuestCtx* c, u32 address, u32 size) {
    if (address == 0 || size == 0 || (u64)address + size > GUEST_MEMORY_SIZE) {
        return 0;
    }
    memset(c->mem + address, 0, size);
    return 1;
}

/* _sceAppMgrGetAppState(appState, sizeofSceAppMgrAppState, buildVersion): the application state
 * is two event counts and an overlay flag in 128 bytes, and an emulator has neither queued. */
static int hle_app_mgr_get_app_state(GuestCtx* c) {
    const u32 out = hle_arg(c, 0);
    const u32 size = hle_arg(c, 1);
    if (out == 0 || size == 0) {
        c->r[0] = (u32)-1;
        return 1;
    }
    const u32 written = size < 128u ? size : 128u;
    c->r[0] = hle_zero_guest(c, out, written) ? 0 : (u32)-1;
    return 1;
}

/* sceKernelPowerTick(type): "tell the power manager this thread is alive". There is no power
 * manager here, so the only honest answer is SCE_OK - which is also what the console answers. It was
 * left unimplemented, so it returned -1, and the race loader calls it 5,113 times in a 1B-block run:
 * a plausible negative return in a hot path is exactly the shape rule 36 warns about. */
static int hle_power_tick(GuestCtx* c) {
    (void)c;
    c->r[0] = 0;                                  /* SCE_OK */
    return 1;
}

/* sceMotionGetState(state): 248 bytes of SceMotionState. A device lying still and unmoved - which
 * is what a run without a sensor is - reads zero acceleration, identity orientation and no
 * magnetic field, so zeros are the honest answer, not a placeholder. */
static int hle_motion_get_state(GuestCtx* c) {
    c->r[0] = hle_zero_guest(c, hle_arg(c, 0), 248) ? 0 : (u32)-1;
    return 1;
}

/* `SceTouchData` (vita-headers psp2/touch.h): a timestamp, an unused status word, a report count and
 * eight reports of {id, force, x, y, reserved[8], info}. 0x90 bytes, statically asserted below. */
#define SCE_TOUCH_MAX_REPORT 8
typedef struct {
    u8 id;
    u8 force;
    s16 x;
    s16 y;
    u8 reserved[8];
    u16 info;
} HleTouchReport;
_Static_assert(sizeof(HleTouchReport) == 0x10, "HleTouchReport size mismatch");

typedef struct {
    u64 timeStamp;
    u32 status;
    u32 reportNum;
    HleTouchReport report[SCE_TOUCH_MAX_REPORT];
} HleTouchData;
_Static_assert(sizeof(HleTouchData) == 0x90, "HleTouchData size mismatch");

/* sceTouchRead/Peek(port, data, count). The return value is the number of *buffers* filled - the SDK
 * says "between 1 and nBufs, <0 on error" and Vita3K clamps it to at least 1 - not the number of
 * reports: an untouched panel fills one buffer whose reportNum is 0. Answering 0 said "no buffer at
 * all", which a caller reading the buffer anyway cannot tell from a touch it missed.
 *
 * The touch itself comes from the live session's pointer: the frontend's menus are built for the
 * front touchscreen, so a left click on the window is a touch at that point of the panel. Without a
 * live session the panel is simply never touched. */
static int hle_touch_read(GuestCtx* c) {
    const u32 port = hle_arg(c, 0);
    const u32 data = hle_arg(c, 1);
    const u32 count = hle_arg(c, 2);
    if (port >= 2 || data == 0 || count == 0 || count > 64) {
        c->r[0] = (u32)-1;                    /* SCE_TOUCH_ERROR_INVALID_ARG */
        return 1;
    }
    const u64 bytes = (u64)count * sizeof(HleTouchData);
    if ((u64)data + bytes > GUEST_MEMORY_SIZE) {
        c->r[0] = (u32)-1;
        return 1;
    }
    /* Every returned buffer is zeroed first: a caller reads `reportNum` and then the reports, and a
     * stale report from the previous read is a touch nobody made. */
    memset(c->mem + data, 0, (size_t)bytes);

    int active = 0, x = 0, y = 0, force = 0;
    gxm_live_read_touch(port, &active, &x, &y, &force);
    /* `W2048_TRACE_TOUCH=1`: the report the guest is handed, and the port it asked about. Silence is
     * sampled (one line a second of reads) because the frontend polls this every frame. */
    if (ENV_FLAG("W2048_TRACE_TOUCH")) {
        static u32 touch_reads;
        static u64 touch_last_trace;
        touch_reads++;
        const u64 now = guest_time_us();
        if (active || touch_reads == 1 || now - touch_last_trace >= 1000000u) {
            touch_last_trace = now;
            fprintf(stderr, "hle: touch read #%u port=%u t=%llu us active=%d x=%d y=%d force=%d\n",
                    touch_reads, port, (unsigned long long)now, active, x, y, force);
        }
    }
    if (active) {
        HleTouchData first;
        memset(&first, 0, sizeof first);
        first.timeStamp = guest_time_us();
        first.reportNum = 1;
        first.report[0].id = 0;
        first.report[0].force = (u8)force;
        first.report[0].x = (s16)x;
        first.report[0].y = (s16)y;
        memcpy(c->mem + data, &first, sizeof first);
    }
    c->r[0] = 1;                              /* one buffer of the nBufs asked for */
    return 1;
}

#define SCE_TOUCH_ERROR_INVALID_ARG 0x80350001u

typedef struct {
    s16 min_aa_x;
    s16 min_aa_y;
    s16 max_aa_x;
    s16 max_aa_y;
    s16 min_disp_x;
    s16 min_disp_y;
    s16 max_disp_x;
    s16 max_disp_y;
    u8 min_force;
    u8 max_force;
    u8 reserved[30];
} HleTouchPanelInfo;
_Static_assert(sizeof(HleTouchPanelInfo) == 0x30, "HleTouchPanelInfo size mismatch");

/* sceTouchGetPanelInfo(port, info): fills the dimensions and active coordinate range of the touch panel.
 * There is no physical touch input, but reporting standard 1920x1088 panel geometry allows the game's
 * touch systems to configure their coordinate mapping. */
static int hle_touch_get_panel_info(GuestCtx* c) {
    const u32 port = hle_arg(c, 0);
    const u32 info = hle_arg(c, 1);
    if (port >= 2 || info == 0 || (u64)info + sizeof(HleTouchPanelInfo) > GUEST_MEMORY_SIZE) {
        c->r[0] = SCE_TOUCH_ERROR_INVALID_ARG;
        return 1;
    }
    HleTouchPanelInfo panel;
    memset(&panel, 0, sizeof(panel));
    panel.min_aa_x = 0;
    panel.min_aa_y = 0;
    panel.max_aa_x = 1919;
    panel.max_aa_y = 1087;
    panel.min_disp_x = 0;
    panel.min_disp_y = 0;
    panel.max_disp_x = 1919;
    panel.max_disp_y = 1087;
    panel.min_force = 1;
    panel.max_force = 128;
    memcpy(c->mem + info, &panel, sizeof(panel));
    c->r[0] = 0;
    return 1;
}

/* sceTouchSetSamplingState(port, state): enables or disables touch sampling. Validates port < 2
 * and state is STOP (0) or START (1). Without touch hardware, sampling is a no-op that succeeds. */
static int hle_touch_set_sampling_state(GuestCtx* c) {
    const u32 port = hle_arg(c, 0);
    const u32 state = hle_arg(c, 1);
    if (port >= 2 || state > 1) {
        c->r[0] = SCE_TOUCH_ERROR_INVALID_ARG;
        return 1;
    }
    c->r[0] = 0;
    return 1;
}

#define SCE_MOTION_ERROR_INVALID_ARG 0x802a0001u

/* sceMotionStartSampling: starts motion sensor sampling. There is no motion sensor hardware;
 * the motion state remains at its resting baseline (zero acceleration/angular velocity), so
 * starting sampling succeeds with no sensor to activate. */
static int hle_motion_start_sampling(GuestCtx* c) {
    c->r[0] = 0;
    return 1;
}

/* sceMotionSetDeadband: toggles deadband filtering on sensor input. Validates the flag is 0 or 1;
 * with no motion device to filter, setting the filter is a harmless no-op. */
static int hle_motion_set_deadband(GuestCtx* c) {
    const u32 enable = hle_arg(c, 0);
    if (enable > 1) {
        c->r[0] = SCE_MOTION_ERROR_INVALID_ARG;
        return 1;
    }
    c->r[0] = 0;
    return 1;
}

/* sceMotionSetTiltCorrection: toggles tilt correction on sensor input. Validates the flag is 0 or 1;
 * with no motion device to correct, setting tilt correction is a harmless no-op. */
static int hle_motion_set_tilt_correction(GuestCtx* c) {
    const u32 enable = hle_arg(c, 0);
    if (enable > 1) {
        c->r[0] = SCE_MOTION_ERROR_INVALID_ARG;
        return 1;
    }
    c->r[0] = 0;
    return 1;
}

/* ---------------------------------------------------------------- SceSystemGesture
 *
 * The frontend's input manager registers nine touch-gesture recognizers at startup and, every
 * frame, updates each and then reads its events: a 500M-block census counts
 * `sceSystemGestureUpdateTouchRecognizer` 45,288 times and `sceSystemGestureGetTouchEventsCount`
 * 45,288 times (nine of each per frame) against `sceTouchRead` 10,064 (two per frame). Until
 * 2026-10-25 every one of those answered 0 - create returned a fabricated handle and never filled
 * the caller's buffer - so the manager's tap/drag/swipe arrays stayed empty for the whole run and
 * no on-screen button could ever be pressed. That is ANOM-037.
 *
 * The contract, from the SDK header (cross-checked against the caller's own field reads):
 *
 *   - `SceSystemGestureTouchRecognizer` is an **opaque buffer the caller owns** (2456 bytes of
 *     reserved), so the create call initialises *its* memory and every later call names it. The
 *     state therefore lives here, keyed by that buffer's guest address.
 *   - `SceSystemGestureTouchEvent` (0x90) is `{ eventID, eventState, gestureType, padding,
 *     updatedTime, union property[64], reserved[56] }`; a TAP's property is
 *     `{ primitiveID(u16), position{x,y}, tappedCount }` at +0x18.
 *   - the tap parameter's first byte is `maxTapCount` (the game registers recognizers for one and
 *     for two taps), and `tappedCount` in the event is how many taps the event reports.
 *
 * TAP and DRAG are generated (DRAG: BEGIN past a 4 px slop, ACTIVE per update with the delta since
 * the previous one, END on release; the event-selection grid pans only through DRAG, task-79).
 * TAP_AND_HOLD/PINCH/ROTATION are not: two fingers, or a hold timing nobody has needed. */
#define SCE_GESTURE_STATE_BEGIN 0x00000001u
#define SCE_GESTURE_STATE_ACTIVE 0x00000002u
#define SCE_GESTURE_STATE_END 0x00000003u
#define SCE_GESTURE_TYPE_TAP 0x00000001u
#define SCE_GESTURE_TYPE_DRAG 0x00000002u
#define SCE_SYSTEM_GESTURE_ERROR_INVALID_ARGUMENT 0x80890001u
#define SCE_SYSTEM_GESTURE_ERROR_INDEX_OUT_OF_ARRAY 0x80890004u
#define HLE_GESTURE_MAX 16
#define HLE_GESTURE_EVENTS 4
/* The recognizer the SDK declares (`SceUInt64 reserved[307]`). Only checked, never written: the
 * buffer belongs to the caller. */
#define HLE_GESTURE_OBJECT_SIZE 0x998u
/* A tap: the finger moved less than this (panel pixels) and was down for less than a second. The
 * release position is discarded (a release is reported with no coordinates), so the tap's position
 * is where the finger went down - which is also where the UI must see it. */
#define HLE_GESTURE_TAP_SLOP 40
#define HLE_GESTURE_TAP_MAX_US 1000000u
/* Two taps closer together than this are reported as one event with tappedCount = 2. */
#define HLE_GESTURE_DOUBLE_TAP_US 400000u

/* A drag starts when the finger has moved more than this (panel pixels) from where it went down. */
#define HLE_GESTURE_DRAG_SLOP 4

typedef struct {
    u32 id;
    u32 state;
    u32 type;
    u64 time_us;
    s16 x;
    s16 y;
    u8 tapped;
    /* DRAG property: where the finger went down, and the move since the previous update */
    s16 pressed_x, pressed_y;
    s16 delta_x, delta_y;
} HleGestureEvent;

typedef struct {
    int used;
    u32 address;                    /* the caller's recognizer buffer */
    u32 type;                       /* SCE_SYSTEM_GESTURE_TYPE_* bits */
    u32 port;
    u32 max_tap_count;
    /* this frame's events, replaced by every update */
    HleGestureEvent event[HLE_GESTURE_EVENTS];
    u32 count;
    u32 next_id;
    /* what the panel is doing between updates */
    int touching;
    s16 down_x;
    s16 down_y;
    s16 last_x;                     /* the last position seen while the finger was down */
    s16 last_y;
    u64 down_us;
    u32 tap_run;                    /* consecutive taps in the double-tap window */
    int dragging;                   /* a DRAG gesture is in progress (BEGIN sent, END not yet) */
    u32 drag_id;                    /* one eventID for the whole BEGIN/ACTIVE/END run */
    s16 prev_x;                     /* the finger's position at the previous update */
    s16 prev_y;
    int have_tap;                   /* a previous tap exists (its time may legitimately be 0) */
    u64 last_tap_us;
} HleGesture;

static HleGesture gestures[HLE_GESTURE_MAX];

/* `W2048_TRACE_GESTURE=1`: every create (with its type, port and rectangle), every event generated
 * and every read of the count. The events are the whole point of the layer, and a read of 0 is
 * indistinguishable from "no recognizer" without it. */
static int trace_gesture(void) {
    static int enabled = -1;
    if (enabled < 0) {
        const char* const value = getenv("W2048_TRACE_GESTURE");
        enabled = (value != NULL && value[0] != '\0' && value[0] != '0') ? 1 : 0;
    }
    return enabled;
}

static HleGesture* gesture_find(u32 address) {
    for (int index = 0; index < HLE_GESTURE_MAX; index++) {
        if (gestures[index].used && gestures[index].address == address) {
            return &gestures[index];
        }
    }
    return NULL;
}

static void gesture_emit(HleGesture* g, u32 state, u32 type, s16 x, s16 y, u8 tapped) {
    if (g->count >= HLE_GESTURE_EVENTS) {
        return;
    }
    HleGestureEvent* event = &g->event[g->count++];
    event->id = g->next_id++;
    event->state = state;
    event->type = type;
    event->time_us = guest_time_us();
    event->x = x;
    event->y = y;
    event->tapped = tapped;
    if (trace_gesture()) {
        fprintf(stderr, "hle: gesture event rec=0x%08x type=%u state=%u tapped=%u at %d,%d\n",
                g->address, type, state, tapped, x, y);
    }
}

/* One DRAG event: the SDK's `SceSystemGestureDragEventProperty` (primitiveID, deltaVector,
 * currentPosition, pressedPosition). All three states of one drag carry the same eventID. */
static void gesture_emit_drag(HleGesture* g, u32 state, s16 x, s16 y, s16 dx, s16 dy) {
    if (g->count >= HLE_GESTURE_EVENTS) {
        return;
    }
    HleGestureEvent* event = &g->event[g->count++];
    event->id = g->drag_id;
    event->state = state;
    event->type = SCE_GESTURE_TYPE_DRAG;
    event->time_us = guest_time_us();
    event->x = x;
    event->y = y;
    event->tapped = 0;
    event->pressed_x = g->down_x;
    event->pressed_y = g->down_y;
    event->delta_x = dx;
    event->delta_y = dy;
    if (trace_gesture()) {
        fprintf(stderr, "hle: gesture event rec=0x%08x type=DRAG state=%u at %d,%d delta %d,%d\n",
                g->address, state, x, y, dx, dy);
    }
}

/* sceSystemGestureCreateTouchRecognizer(recognizer, gestureType, portId, rectangle, parameters):
 * initialises the caller's buffer's state. The rectangle and the parameter block are read only for
 * the trace: a tap is reported wherever it happens, and the UI does its own hit-testing. */
static int hle_system_gesture_create_touch_recognizer(GuestCtx* c) {
    const u32 recognizer = hle_arg(c, 0);
    const u32 type = hle_arg(c, 1);
    const u32 port = hle_arg(c, 2);
    const u32 rectangle = hle_arg(c, 3);
    const u32 parameters = hle_arg(c, 4);
    if (recognizer == 0 || port >= 2 || type == 0 ||
        !hle_span(c, "sceSystemGestureCreateTouchRecognizer", recognizer,
                  HLE_GESTURE_OBJECT_SIZE)) {
        c->r[0] = SCE_SYSTEM_GESTURE_ERROR_INVALID_ARGUMENT;
        return 1;
    }
    HleGesture* g = gesture_find(recognizer);
    if (g == NULL) {
        for (int index = 0; index < HLE_GESTURE_MAX; index++) {
            if (!gestures[index].used) {
                g = &gestures[index];
                break;
            }
        }
    }
    if (g == NULL) {
        c->r[0] = SCE_SYSTEM_GESTURE_ERROR_INVALID_ARGUMENT;
        return 1;
    }
    memset(g, 0, sizeof *g);
    g->used = 1;
    g->address = recognizer;
    g->type = type;
    g->port = port;
    g->next_id = 1;
    /* `maxTapCount` is the first byte of the tap parameter block; 0 means 1 (the SDK says so). */
    if (parameters != 0 && (type & SCE_GESTURE_TYPE_TAP) &&
        hle_span(c, "sceSystemGestureCreateTouchRecognizer parameters", parameters, 1)) {
        g->max_tap_count = c->mem[parameters];
    }
    if (g->max_tap_count == 0) {
        g->max_tap_count = 1;
    }
    if (trace_gesture()) {
        s16 rect[4] = {0, 0, 0, 0};
        if (rectangle != 0 && hle_span(c, "sceSystemGestureCreateTouchRecognizer rectangle",
                                       rectangle, sizeof rect)) {
            memcpy(rect, c->mem + rectangle, sizeof rect);
        }
        fprintf(stderr, "hle: gesture create rec=0x%08x type=0x%x port=%u rect=%d,%d %dx%d "
                        "maxTaps=%u\n", recognizer, type, port, rect[0], rect[1], rect[2], rect[3],
                g->max_tap_count);
    }
    c->r[0] = 0;
    return 1;
}

/* sceSystemGestureUpdateTouchRecognizer(recognizer): sample the panel and report what changed since
 * the previous update. The API takes no touch data - the system samples - so this is the same seam
 * `sceTouchRead` uses, which keeps one click one touch for both APIs.
 *
 * Every update replaces the recognizer's events: the manager updates each recognizer and then reads
 * its count, once per frame, so a count is "what happened since the last update" and events must not
 * pile up across frames (a tap would be reported every frame for ever, and the UI would take it as
 * a press every frame). */
static int hle_system_gesture_update(GuestCtx* c) {
    const u32 recognizer = hle_arg(c, 0);
    HleGesture* g = gesture_find(recognizer);
    if (g == NULL) {
        if (trace_gesture()) {
            static u32 unknown;
            if (unknown < 8) {
                unknown++;
                fprintf(stderr, "hle: gesture update for an unknown recognizer 0x%08x\n",
                        recognizer);
            }
        }
        c->r[0] = SCE_SYSTEM_GESTURE_ERROR_INVALID_ARGUMENT;
        return 1;
    }
    g->count = 0;
    int active = 0, x = 0, y = 0, force = 0;
    gxm_live_read_touch(g->port, &active, &x, &y, &force);
    const u64 now = guest_time_us();
    if (trace_gesture()) {
        static u32 shown;
        if (shown < 14 || active) {
            shown++;
            fprintf(stderr, "hle: gesture update rec=0x%08x type=0x%x port=%u active=%d at %d,%d "
                            "touching=%d\n", recognizer, g->type, g->port, active, x, y,
                    g->touching);
        }
    }
    if (active) {
        if (!g->touching) {
            g->touching = 1;
            g->down_x = (s16)x;
            g->down_y = (s16)y;
            g->last_x = (s16)x;
            g->last_y = (s16)y;
            g->prev_x = (s16)x;
            g->prev_y = (s16)y;
            g->down_us = now;
            g->dragging = 0;
        } else {
            g->last_x = (s16)x;
            g->last_y = (s16)y;
            if (g->type & SCE_GESTURE_TYPE_DRAG) {
                const s32 mx = x - g->down_x;
                const s32 my = y - g->down_y;
                const s16 dx = (s16)(x - g->prev_x);
                const s16 dy = (s16)(y - g->prev_y);
                if (!g->dragging && mx * mx + my * my > HLE_GESTURE_DRAG_SLOP * HLE_GESTURE_DRAG_SLOP) {
                    g->dragging = 1;
                    g->drag_id = g->next_id++;
                    /* the first report carries the movement since the press */
                    gesture_emit_drag(g, SCE_GESTURE_STATE_BEGIN, (s16)x, (s16)y,
                                      (s16)(x - g->down_x), (s16)(y - g->down_y));
                } else if (g->dragging) {
                    gesture_emit_drag(g, SCE_GESTURE_STATE_ACTIVE, (s16)x, (s16)y, dx, dy);
                }
                g->prev_x = (s16)x;
                g->prev_y = (s16)y;
            }
        }
    } else if (g->touching) {
        g->touching = 0;
        const int was_drag = g->dragging;
        if (g->dragging) {
            g->dragging = 0;
            gesture_emit_drag(g, SCE_GESTURE_STATE_END, g->last_x, g->last_y, 0, 0);
        }
        /* A release carries no coordinates - the panel reports the *last* position while the
         * finger was down - so the movement a tap is judged on is where the finger got to, not
         * where the release says (which is 0,0 and would fail every distance test). */
        const s32 dx = g->last_x - g->down_x;
        const s32 dy = g->last_y - g->down_y;
        const int is_tap = (g->type & SCE_GESTURE_TYPE_TAP) != 0 && !was_drag &&
                           dx * dx + dy * dy <= HLE_GESTURE_TAP_SLOP * HLE_GESTURE_TAP_SLOP &&
                           now - g->down_us <= HLE_GESTURE_TAP_MAX_US;
        if (is_tap) {
            if (g->have_tap && now - g->last_tap_us <= HLE_GESTURE_DOUBLE_TAP_US) {
                g->tap_run++;
            } else {
                g->tap_run = 1;
            }
            g->have_tap = 1;
            g->last_tap_us = now;
            if (g->tap_run > g->max_tap_count) {
                g->tap_run = 1;         /* the run restarts when the recognizer has had enough */
            }
            gesture_emit(g, SCE_GESTURE_STATE_END, SCE_GESTURE_TYPE_TAP, g->down_x, g->down_y,
                         (u8)g->tap_run);
        }
    }
    c->r[0] = 0;
    return 1;
}

/* sceSystemGestureGetTouchEventsCount(recognizer): how many events the last update left. */
static int hle_system_gesture_get_count(GuestCtx* c) {
    const u32 recognizer = hle_arg(c, 0);
    const HleGesture* g = gesture_find(recognizer);
    const u32 count = (g != NULL) ? g->count : 0;
    if (trace_gesture() && count != 0) {
        fprintf(stderr, "hle: gesture count rec=0x%08x = %u\n", recognizer, count);
    }
    c->r[0] = count;
    return 1;
}

/* sceSystemGestureGetTouchEventByIndex(recognizer, index, event): the event, in the SDK's
 * `SceSystemGestureTouchEvent` layout - 0x90 bytes, the property union at +0x18 and a tap's
 * `{ primitiveID, position, tappedCount }` at its start. */
static int hle_system_gesture_get_by_index(GuestCtx* c) {
    const u32 recognizer = hle_arg(c, 0);
    const u32 index = hle_arg(c, 1);
    const u32 event = hle_arg(c, 2);
    const HleGesture* g = gesture_find(recognizer);
    if (g == NULL || index >= g->count) {
        c->r[0] = SCE_SYSTEM_GESTURE_ERROR_INDEX_OUT_OF_ARRAY;
        return 1;
    }
    if (event == 0 || !hle_span(c, "sceSystemGestureGetTouchEventByIndex", event, 0x90)) {
        c->r[0] = SCE_SYSTEM_GESTURE_ERROR_INVALID_ARGUMENT;
        return 1;
    }
    const HleGestureEvent* from = &g->event[index];
    u8 out[0x90];
    memset(out, 0, sizeof out);
    memcpy(out + 0x00, &from->id, sizeof from->id);
    memcpy(out + 0x04, &from->state, sizeof from->state);
    memcpy(out + 0x08, &from->type, sizeof from->type);
    memcpy(out + 0x10, &from->time_us, sizeof from->time_us);
    const u16 primitive = 0;
    memcpy(out + 0x18, &primitive, sizeof primitive);
    if (from->type == SCE_GESTURE_TYPE_DRAG) {
        /* DragEventProperty: primitiveID, deltaVector, currentPosition, pressedPosition */
        memcpy(out + 0x1A, &from->delta_x, 2);
        memcpy(out + 0x1C, &from->delta_y, 2);
        memcpy(out + 0x1E, &from->x, 2);
        memcpy(out + 0x20, &from->y, 2);
        memcpy(out + 0x22, &from->pressed_x, 2);
        memcpy(out + 0x24, &from->pressed_y, 2);
    } else {
        memcpy(out + 0x1A, &from->x, sizeof from->x);
        memcpy(out + 0x1C, &from->y, sizeof from->y);
        memcpy(out + 0x1E, &from->tapped, sizeof from->tapped);
    }
    memcpy(c->mem + event, out, sizeof out);
    if (trace_gesture()) {
        fprintf(stderr, "hle: gesture event #%u rec=0x%08x -> 0x%08x (type=%u state=%u tapped=%u "
                        "at %d,%d)\n", index, recognizer, event, from->type, from->state,
                from->tapped, from->x, from->y);
    }
    c->r[0] = 0;
    return 1;
}

/* sceSystemGestureResetTouchRecognizer(recognizer): forget the events and the finger. */
static int hle_system_gesture_reset(GuestCtx* c) {
    const u32 recognizer = hle_arg(c, 0);
    HleGesture* g = gesture_find(recognizer);
    if (g == NULL) {
        if (trace_gesture()) {
            static u32 unknown;
            if (unknown < 8) {
                unknown++;
                fprintf(stderr, "hle: gesture update for an unknown recognizer 0x%08x\n",
                        recognizer);
            }
        }
        c->r[0] = SCE_SYSTEM_GESTURE_ERROR_INVALID_ARGUMENT;
        return 1;
    }
    g->count = 0;
    g->touching = 0;
    g->dragging = 0;
    g->tap_run = 0;
    g->have_tap = 0;
    g->last_tap_us = 0;
    c->r[0] = 0;
    return 1;
}

static int ime_dialog_is_active(void);

/* ---------------------------------------------------- SceNetCtl callbacks, ad-hoc state, NetCheck dialog
 *
 * Contracts from Vita3K (modules/SceNetCtl/SceNetCtl.cpp, modules/SceCommonDialog/SceCommonDialog.cpp), codes
 * from its enum (the SDK header has no error codes). Single instance only: there is no socket backend, so
 * `netctl_adhoc_complete_single_instance` stands in for Vita3K's adhoc_thread (ANOM-082, task-65).
 * The NetCheck dialog owns its own state here; the msg/ime/trophy-setup dialogs above are stateless
 * (always "finished"/"none"), so they never conflict with it (in Vita3K they share one slot).
 * `W2048_TRACE_NET=1` prints one line per call. */
#define NETCTL_ERR_NOT_INITIALIZED 0x80412101u
#define NETCTL_ERR_CALLBACK_MAX    0x80412103u
#define NETCTL_ERR_INVALID_ID      0x80412105u
#define NETCTL_ERR_INVALID_ADDR    0x80412107u
#define NETCTL_EVENT_NONE          0u
#define NETCTL_EVENT_DISCONNECTED  1u
#define NETCTL_EVENT_IPOBTAINED    3u
#define NETCTL_STATE_DISCONNECTED  0u
#define NETCTL_STATE_CONNECTING    1u
#define NETCTL_STATE_IPOBTAINED    3u    /* Vita3K's enum: IPOBTAINING=2, IPOBTAINED=3 */
#define NETCHECK_MODE_ADHOC_CONN   1u
#define NETCHECK_MODE_PSN_ONLINE   3u    /* SCE_NETCHECK_DIALOG_MODE_PSN_ONLINE: the online-29 census read mode=3 */
#define COMMON_DIALOG_STATUS_NONE     0u
#define COMMON_DIALOG_STATUS_RUNNING  1u
#define COMMON_DIALOG_STATUS_FINISHED 2u
#define COMMON_DIALOG_ERROR_BUSY      0x80020401u
#define COMMON_DIALOG_ERROR_NOT_IN_USE 0x80020411u
#define NETCTL_SLOTS 8

typedef struct { u32 pc, arg; int notified; } NetCtlCb;   /* notified: online mode sent IPOBTAINED to this slot */
static struct {
    int inited;                       /* set by sceNetCtlInit; the unmapped-era repeats keep it set */
    NetCtlCb adhoc_cb[NETCTL_SLOTS], inet_cb[NETCTL_SLOTS];
    u32 adhoc_state, adhoc_event, adhoc_last_event;
    int inet_disc_sent;
    int dialog_active;                /* NETCHECK_DIALOG owns the slot */
    u32 dialog_mode, dialog_status, dialog_result;
} netctl;

static int trace_net(void) { return ENV_FLAG("W2048_TRACE_NET"); }

static int netctl_err(GuestCtx* c, u32 code) { c->r[0] = code; return 1; }

static int hle_netctl_register(GuestCtx* c, NetCtlCb* slots, const char* name) {
    const u32 func = hle_arg(c, 0), arg = hle_arg(c, 1), cid = hle_arg(c, 2);
    if (trace_net()) {
        fprintf(stderr, "[net] %s func=0x%08x arg=0x%08x cid=0x%08x lr=0x%08x\n", name, func, arg, cid, c->r[14]);
    }
    if (!netctl.inited) return netctl_err(c, NETCTL_ERR_NOT_INITIALIZED);
    if (func == 0 || cid == 0 || (u64)cid + 4 > GUEST_MEMORY_SIZE) return netctl_err(c, NETCTL_ERR_INVALID_ADDR);
    int id = 0;
    while (id < NETCTL_SLOTS && slots[id].pc != 0) id++;
    if (id == NETCTL_SLOTS) return netctl_err(c, NETCTL_ERR_CALLBACK_MAX);
    slots[id].pc = func;
    slots[id].arg = arg;
    slots[id].notified = 0;
    const u32 v = (u32)id;
    memcpy(c->mem + cid, &v, sizeof v);
    c->r[0] = 0;
    return 1;
}

static int hle_netctl_unregister(GuestCtx* c, NetCtlCb* slots, const char* name) {
    const u32 cid = hle_arg(c, 0);
    if (trace_net()) fprintf(stderr, "[net] %s cid=%u\n", name, cid);
    if (!netctl.inited) return netctl_err(c, NETCTL_ERR_NOT_INITIALIZED);
    if (cid >= NETCTL_SLOTS) return netctl_err(c, NETCTL_ERR_INVALID_ID);
    slots[cid].pc = 0;
    slots[cid].arg = 0;
    c->r[0] = 0;
    return 1;
}

static int hle_netctl_adhoc_register(GuestCtx* c) { return hle_netctl_register(c, netctl.adhoc_cb, "sceNetCtlAdhocRegisterCallback"); }
static int hle_netctl_inet_register(GuestCtx* c) { return hle_netctl_register(c, netctl.inet_cb, "sceNetCtlInetRegisterCallback"); }
static int hle_netctl_adhoc_unregister(GuestCtx* c) { return hle_netctl_unregister(c, netctl.adhoc_cb, "sceNetCtlAdhocUnregisterCallback"); }
static int hle_netctl_inet_unregister(GuestCtx* c) { return hle_netctl_unregister(c, netctl.inet_cb, "sceNetCtlInetUnregisterCallback"); }

/* Phase 2 replaces this with the real peer handshake. Stands in for Vita3K's adhoc_thread completion
 * (SceNetCtl.cpp:294-306): dialog FINISHED/OK, ad-hoc state IPOBTAINED, IPOBTAINED event queued. */
static void netctl_adhoc_complete_single_instance(void) {
    if (netctl.dialog_active && netctl.dialog_mode == NETCHECK_MODE_ADHOC_CONN && netctl.dialog_status == COMMON_DIALOG_STATUS_RUNNING) {
        netctl.dialog_status = COMMON_DIALOG_STATUS_FINISHED;
        netctl.dialog_result = 0;                       /* SCE_COMMON_DIALOG_RESULT_OK */
        netctl.adhoc_state = NETCTL_STATE_IPOBTAINED;
        netctl.adhoc_event = NETCTL_EVENT_IPOBTAINED;
        net_log_connected();
    }
}

static int hle_netctl_check_callback(GuestCtx* c) {
    if (!netctl.inited) return netctl_err(c, NETCTL_ERR_NOT_INITIALIZED);
    if (online_enabled() ? hle_guest_call3 == NULL : hle_guest_call_sync == NULL) { c->r[0] = 0; return 1; }
    if (online_enabled()) {            /* online (online-33): the link is up; each inet callback gets IPOBTAINED (3) once, never DISCONNECTED */
        for (int i = 0; i < NETCTL_SLOTS; i++) {
            if (netctl.inet_cb[i].pc != 0 && !netctl.inet_cb[i].notified) {
                netctl.inet_cb[i].notified = 1;
                if (online_trace()) fprintf(stderr, "[online] sceNetCtlCheckCallback inet cb 0x%08x event=3 (IPOBTAINED)\n", netctl.inet_cb[i].pc);
                if (hle_guest_call3 != NULL) hle_guest_call3(c, netctl.inet_cb[i].pc, NETCTL_EVENT_IPOBTAINED, netctl.inet_cb[i].arg, 0);
            }
        }
    } else if (!netctl.inet_disc_sent) {      /* Vita3K: one DISCONNECTED to the inet callbacks (emuenv.net.state) */
        netctl.inet_disc_sent = 1;
        for (int i = 0; i < NETCTL_SLOTS; i++) {
            if (netctl.inet_cb[i].pc != 0) {
                if (trace_net()) fprintf(stderr, "[net] CheckCallback inet cb pc=0x%08x event=1\n", netctl.inet_cb[i].pc);
                hle_guest_call_sync(c, netctl.inet_cb[i].pc, NETCTL_EVENT_DISCONNECTED, netctl.inet_cb[i].arg);
            }
        }
    }
    if (netctl.adhoc_event != NETCTL_EVENT_NONE && netctl.adhoc_event != netctl.adhoc_last_event) {
        const u32 ev = netctl.adhoc_event;
        netctl.adhoc_last_event = ev;
        for (int i = 0; i < NETCTL_SLOTS; i++) {
            if (netctl.adhoc_cb[i].pc != 0) {
                if (trace_net()) fprintf(stderr, "[net] CheckCallback adhoc cb pc=0x%08x event=%u\n", netctl.adhoc_cb[i].pc, ev);
                hle_guest_call_sync(c, netctl.adhoc_cb[i].pc, ev, netctl.adhoc_cb[i].arg);
            }
        }
    }
    c->r[0] = 0;
    return 1;
}

static int hle_netctl_adhoc_get_state(GuestCtx* c) {
    const u32 out = hle_arg(c, 0);
    if (trace_net()) fprintf(stderr, "[net] sceNetCtlAdhocGetState -> %u\n", netctl.adhoc_state);
    if (!netctl.inited) return netctl_err(c, NETCTL_ERR_NOT_INITIALIZED);
    if (out == 0 || (u64)out + 4 > GUEST_MEMORY_SIZE) return netctl_err(c, NETCTL_ERR_INVALID_ADDR);
    memcpy(c->mem + out, &netctl.adhoc_state, 4);
    c->r[0] = 0;
    return 1;
}

static int hle_netctl_inet_get_state(GuestCtx* c) {   /* Vita3K stub: always CONNECTED (3) */
    const u32 out = hle_arg(c, 0);
    if (trace_net()) fprintf(stderr, "[net] sceNetCtlInetGetState\n");
    if (!netctl.inited) return netctl_err(c, NETCTL_ERR_NOT_INITIALIZED);
    if (out == 0 || (u64)out + 4 > GUEST_MEMORY_SIZE) return netctl_err(c, NETCTL_ERR_INVALID_ADDR);
    const u32 st = 3;
    memcpy(c->mem + out, &st, 4);
    c->r[0] = 0;
    return 1;
}

static int hle_netctl_adhoc_get_result(GuestCtx* c) {
    const u32 out = hle_arg(c, 1);
    if (trace_net()) fprintf(stderr, "[net] sceNetCtlAdhocGetResult event=%u\n", hle_arg(c, 0));
    if (!netctl.inited) return netctl_err(c, NETCTL_ERR_NOT_INITIALIZED);
    if (out == 0 || (u64)out + 4 > GUEST_MEMORY_SIZE) return netctl_err(c, NETCTL_ERR_INVALID_ADDR);
    const u32 zero = 0;
    memcpy(c->mem + out, &zero, 4);
    c->r[0] = 0;
    return 1;
}

static int hle_netctl_adhoc_get_in_addr(GuestCtx* c) {
    const u32 out = hle_arg(c, 0);
    if (!netctl.inited) return netctl_err(c, NETCTL_ERR_NOT_INITIALIZED);
    if (out == 0 || (u64)out + 4 > GUEST_MEMORY_SIZE) return netctl_err(c, NETCTL_ERR_INVALID_ADDR);
    /* W2048_ADHOC_ADDR (dotted quad), default 127.0.0.1; s_addr is in network byte order. */
    unsigned a = 127, b = 0, cc = 0, d = 1;
    const char* const env = getenv("W2048_ADHOC_ADDR");
    if (env != NULL && sscanf(env, "%u.%u.%u.%u", &a, &b, &cc, &d) != 4) { a = 127; b = 0; cc = 0; d = 1; }
    const u8 bytes[4] = {(u8)a, (u8)b, (u8)cc, (u8)d};
    memcpy(c->mem + out, bytes, 4);
    if (trace_net()) fprintf(stderr, "[net] sceNetCtlAdhocGetInAddr -> %u.%u.%u.%u\n", a, b, cc, d);
    c->r[0] = 0;
    return 1;
}

static int hle_netctl_adhoc_disconnect(GuestCtx* c) {
    if (trace_net()) fprintf(stderr, "[net] sceNetCtlAdhocDisconnect\n");
    if (!netctl.inited) return netctl_err(c, NETCTL_ERR_NOT_INITIALIZED);
    c->r[0] = 0;
    return 1;
}

static int hle_netcheck_dialog_init(GuestCtx* c) {
    const u32 param = hle_arg(c, 0);
    u32 mode = 0xFFFFFFFFu;
    /* SceNetCheckDialogParam (0xE0): sdkVersion u32 @0, SceCommonDialogParam @4 (0x4C bytes), mode @0x50 */
    if (param != 0 && (u64)param + 0xE0 <= GUEST_MEMORY_SIZE) memcpy(&mode, c->mem + param + 0x50, 4);
    if (trace_net()) fprintf(stderr, "[net] sceNetCheckDialogInit param=0x%08x mode=%u (word@+0x50) lr=0x%08x\n", param, mode, c->r[14]);
    if (netctl.dialog_active || ime_dialog_is_active()) return netctl_err(c, COMMON_DIALOG_ERROR_BUSY);
    netctl.dialog_active = 1;
    netctl.dialog_mode = mode;
    if (mode == NETCHECK_MODE_ADHOC_CONN) {
        netctl.adhoc_state = NETCTL_STATE_CONNECTING;
        netctl.dialog_status = COMMON_DIALOG_STATUS_RUNNING;
    } else {
        netctl.dialog_status = COMMON_DIALOG_STATUS_FINISHED;
        netctl.dialog_result = 0;
    }
    c->r[0] = 0;
    return 1;
}

static int hle_netcheck_dialog_get_status(GuestCtx* c) {
    if (!netctl.dialog_active) { c->r[0] = COMMON_DIALOG_STATUS_NONE; return 1; }
    netctl_adhoc_complete_single_instance();
    if (trace_net()) fprintf(stderr, "[net] sceNetCheckDialogGetStatus -> %u\n", netctl.dialog_status);
    c->r[0] = netctl.dialog_status;
    return 1;
}

static int hle_netcheck_dialog_get_result(GuestCtx* c) {
    const u32 out = hle_arg(c, 0);
    if (trace_net()) fprintf(stderr, "[net] sceNetCheckDialogGetResult result=%u\n", netctl.dialog_result);
    if (!netctl.dialog_active) return netctl_err(c, COMMON_DIALOG_ERROR_NOT_IN_USE);
    if (out != 0 && (u64)out + 0x84 <= GUEST_MEMORY_SIZE) {
        memset(c->mem + out, 0, 0x84);               /* SceNetCheckDialogResult: result, psnModeSucceeded, reserved */
        memcpy(c->mem + out, &netctl.dialog_result, 4);
        /* psnModeSucceeded (SceNetCheckDialogResult +4, SceBool): a real PSN sign-in success sets it (online-33) */
        if (online_enabled() && netctl.dialog_mode == NETCHECK_MODE_PSN_ONLINE) {
            const u32 one = 1;
            memcpy(c->mem + out + 4, &one, 4);
        }
    }
    c->r[0] = 0;
    return 1;
}

static int hle_netcheck_dialog_term(GuestCtx* c) {
    if (trace_net()) fprintf(stderr, "[net] sceNetCheckDialogTerm\n");
    netctl.dialog_active = 0;
    netctl.dialog_status = COMMON_DIALOG_STATUS_NONE;
    netctl.dialog_mode = 0;
    c->r[0] = 0;
    return 1;
}

/* ------------------------------------------------------------- networking (SceNet, SceNetCtl)
 *
 * There is no network backend wired here; network initialization succeeds and reports the
 * link/connection state as disconnected (SCE_NETCTL_STATE_DISCONNECTED = 0). */

/* sceNetInit: initializes networking stack. There is no network backend wired;
 * a successful return lets the game proceed offline. */
static int hle_net_init(GuestCtx* c) {
    c->r[0] = 0;
    return 1;
}

/* sceNetCtlInit: initializes network control library. No network control daemon is present;
 * succeeding lets the game start its network checks. */
static int hle_net_ctl_init(GuestCtx* c) {
    netctl.inited = 1;   /* repeats are tolerated, and must not clear the registered callbacks */
    c->r[0] = 0;
    return 1;
}

/* sceNetCtlTerm: terminates network control library; clean shutdown of the stubbed
 * network control service. */
static int hle_net_ctl_term(GuestCtx* c) {
    memset(&netctl, 0, sizeof netctl);
    c->r[0] = 0;
    return 1;
}

/* sceNetCtlInetGetInfo(code, info): queries network connection info. Writes disconnected
 * state (0) when a valid buffer is provided, accurately indicating that the device has no
 * network connection. */
static int hle_net_ctl_inet_get_info(GuestCtx* c) {
    const u32 info = hle_arg(c, 1);
    if (online_enabled()) {   /* online (online-33): the SceNetCtlInfo member for the code (np.c np_netctl_info; libnetctl.h), Vita3K SceNetCtl.cpp:562 */
        if (!netctl.inited) return netctl_err(c, NETCTL_ERR_NOT_INITIALIZED);
        if (info == 0 || (u64)info + 0x100 > GUEST_MEMORY_SIZE) return netctl_err(c, NETCTL_ERR_INVALID_ADDR);
        u8 stage[0x100] = {0};
        const u32 n = np_netctl_info(hle_arg(c, 0), stage);
        if (online_trace()) fprintf(stderr, "[online] sceNetCtlInetGetInfo(code %u) -> %u bytes (lr 0x%08x)\n", hle_arg(c, 0), n, c->r[14]);
        if (n == 0) return netctl_err(c, 0x80412106u);   /* SCE_NET_CTL_ERROR_INVALID_CODE */
        memcpy(c->mem + info, stage, n);
        c->r[0] = 0;
        return 1;
    }
    if (info != 0 && (u64)info + sizeof(u32) <= GUEST_MEMORY_SIZE) {
        const u32 zero = 0;
        memcpy(c->mem + info, &zero, sizeof zero);
    }
    c->r[0] = 0;
    return 1;
}

/* ------------------------------------------------------------- PlayStation Network (SceNpManager)
 *
 * PlayStation Network is offline in this recompilation. Initialization succeeds and service
 * status queries report service unavailable / signed out (state 0). */

/* sceNpInit: initializes Sony Network Platform library. Online services are offline here;
 * returning 0 lets the game skip network login without aborting. */
static int hle_np_init(GuestCtx* c) {
    c->r[0] = 0;
    return 1;
}

/* sceNpGetServiceState(SceNpServiceState* state): SDK enum (np.h; Vita3K np/state.h:69-72) UNKNOWN 0, SIGNED_OUT 1,
 * SIGNED_IN 2, ONLINE 3. Default (no `--online`): SIGNED_OUT, as Vita3K with psn-signed-in off (SceNpManager.cpp:108); the
 * game then adds no online boot tasks (B19/B21: needs > 1). With `--online`: ONLINE (3; B21: the connection
 * maintenance in 0x8130632e wants exactly 3). Returns 0 in both cases. Was: writes 0 (UNKNOWN). */
static int hle_np_get_service_state(GuestCtx* c) {
    const u32 state = hle_arg(c, 0);
    if (state != 0 && (u64)state + sizeof(u32) <= GUEST_MEMORY_SIZE) {
        u32 v = online_enabled() ? 3u : 1u;
        const char* const ov = getenv("W2048_NP_STATE"); /* diagnostic only: force the state (0-3) */
        if (ov != NULL && ov[0] >= '0' && ov[0] <= '3' && ov[1] == '\0') v = (u32)(ov[0] - '0');
        memcpy(c->mem + state, &v, sizeof v);
        if (online_trace()) fprintf(stderr, "[online] sceNpGetServiceState -> %u (lr 0x%08x)\n", v, c->r[14]);
    }
    c->r[0] = 0;
    return 1;
}

/* sceAppUtilDrmOpen(const SceAppUtilDrmAddcontId* dirName, const SceAppUtilMountPoint*): the Online Pass is the add-on
 * "W2048NETWORKPASS" (B11/B20: result 0 sets NetConnectionManager+0x153, the pass flag, which gates the online menu entries
 * client-side). Default (no `--online`): a missing add-on, SCE_ERROR_ERRNO_ENOENT 0x80010002 exactly as Vita3K when
 * ux0/addcont/<title>/<name> is absent (SceAppUtil.cpp:183-187; io.h:20), so the game shows its own "Online Pass"
 * prompt. With `--online`: 0. Every other add-on name (DLC1/DLC2/DLC3 packages, installed in build/game/data) keeps answering 0.
 * DrmClose of the pass offline answers SCE_APPUTIL_ERROR_NOT_MOUNTED 0x80100604 as Vita3K (SceAppUtil.cpp:171-173). */
static int drm_is_pass(GuestCtx* c) {
    const u32 id = hle_arg(c, 0);
    if (id == 0 || (u64)id + 16 > GUEST_MEMORY_SIZE) return 0;
    return strncmp((const char*)c->mem + id, "W2048NETWORKPASS", 16) == 0;
}
static int hle_apputil_drm_open(GuestCtx* c) {
    const u32 id = hle_arg(c, 0);
    c->r[0] = (drm_is_pass(c) && !online_enabled()) ? 0x80010002u : 0u;
    if (id != 0 && (u64)id + 16 <= GUEST_MEMORY_SIZE) {
        if (online_trace()) fprintf(stderr, "[online] sceAppUtilDrmOpen(\"%.16s\") -> 0x%08x (lr 0x%08x)\n", (const char*)c->mem + id, c->r[0], c->r[14]);
    }
    return 1;
}
static int hle_apputil_drm_close(GuestCtx* c) {
    c->r[0] = (drm_is_pass(c) && !online_enabled()) ? 0x80100604u : 0u;
    return 1;
}

/* The rest of the NP family (SceNpCommon, SceNpTrophy, SceNpBasic, SceNpUtility). Every one of
 * these returns -1 through the image's own stub today, which the game reads as a fatal init
 * failure: after `sceNpAuthInit` and `sceNpTrophyInit` fail it never calls the lookup family and
 * never starts the opening video (ANOM-021). Vita3K answers the same calls with success - 0 for
 * the UNIMPLEMENTED() stubs and a stub handle 1 from `sceNpTrophyCreateHandle` - so the game
 * proceeds. This runtime matches that: initialization succeeds, lookups return 0 (no result). */

static int hle_np_auth_init(GuestCtx* c) {
    c->r[0] = 0;
    return 1;
}

static int hle_np_trophy_init(GuestCtx* c) {
    c->r[0] = 0;
    return 1;
}

static int hle_np_trophy_create_handle(GuestCtx* c) {
    const u32 handle = hle_arg(c, 0);
    if (handle != 0 && (u64)handle + sizeof(u32) <= GUEST_MEMORY_SIZE) {
        const u32 one = 1;
        memcpy(c->mem + handle, &one, sizeof one);
    }
    c->r[0] = 0;
    return 1;
}

/* sceNpTrophyCreateContext(context, ...): writes a stub context handle 1 and returns 0, the same
 * "everything is emulated sync" answer Vita3K gives sceNpTrophyCreateHandle. A real context needs
 * the trophy .trp file, which a recompilation has no use for. */
static int hle_np_trophy_create_context(GuestCtx* c) {
    const u32 context = hle_arg(c, 0);
    if (context != 0 && (u64)context + sizeof(u32) <= GUEST_MEMORY_SIZE) {
        const u32 one = 1;
        memcpy(c->mem + context, &one, sizeof one);
    }
    c->r[0] = 0;
    return 1;
}

/* The first-boot trophy setup dialog (SceCommonDialog::sceNpTrophySetupDialog*). The game inits it,
 * polls status, and reads the result before the opening video. Here the dialog is answered as
 * immediately finished with "user canceled", so the game skips trophy setup and proceeds. Status and
 * result values are the SDK's (common_dialog.h): FINISHED=2, USER_CANCELED=1. */
static int hle_np_trophy_setup_dialog_init(GuestCtx* c) {
    c->r[0] = 0;
    return 1;
}

static int hle_np_trophy_setup_dialog_get_status(GuestCtx* c) {
    c->r[0] = 2;   /* SCE_COMMON_DIALOG_STATUS_FINISHED */
    return 1;
}

static int hle_np_trophy_setup_dialog_get_result(GuestCtx* c) {
    const u32 result = hle_arg(c, 0);
    if (result != 0 && (u64)result + sizeof(u32) <= GUEST_MEMORY_SIZE) {
        const u32 canceled = 1;   /* SCE_COMMON_DIALOG_RESULT_USER_CANCELED */
        memcpy(c->mem + result, &canceled, sizeof canceled);
    }
    c->r[0] = 0;
    return 1;
}

static int hle_np_trophy_setup_dialog_term(GuestCtx* c) {
    c->r[0] = 0;
    return 1;
}

/* The SceNpBasic and SceNpUtility calls all return 0 (no handler registered, no lookup result).
 * They take pointers in r0/r1 that the game never reads back when the return is 0. */
static int hle_np_zero(GuestCtx* c) {
    c->r[0] = 0;
    return 1;
}

/* ------------------------------------------------------------------------ qsort
 *
 * `qsort(base, nmemb, size, compar)` needs the guest's comparator, which is guest code that has
 * to run and return a value - the one synchronous guest-call the runtime was missing (PLAN item
 * 21). The comparator is run through `hle_guest_call_sync` (registered by the driver), and the
 * array is sorted with a median-of-three quicksort plus insertion sort for small ranges, all in
 * guest memory. Before the blocks exist the hook is NULL and the handler reports "unanswered",
 * exactly as the image's own stub would. */

static void hle_qsort_swap(GuestCtx* c, u32 a, u32 b, u32 size) {
    for (u32 i = 0; i < size; i++) {
        const u8 t = c->mem[a + i];
        c->mem[a + i] = c->mem[b + i];
        c->mem[b + i] = t;
    }
}

/* The guest comparator `compar(a, b)`: two element pointers in r0/r1, int result in r0. */
static int hle_qsort_compare(GuestCtx* c, u32 compar, u32 a, u32 b) {
    return (int)hle_guest_call_sync(c, compar, a, b);
}

static void hle_qsort_insertion(GuestCtx* c, u32 base, u32 count, u32 size, u32 compar) {
    for (u32 i = 1; i < count; i++) {
        u32 j = i;
        while (j > 0 && hle_qsort_compare(c, compar, base + (j - 1) * size, base + j * size) > 0) {
            hle_qsort_swap(c, base + (j - 1) * size, base + j * size, size);
            j--;
        }
    }
}

static void hle_qsort_range(GuestCtx* c, u32 base, u32 count, u32 size, u32 compar) {
    if (count < 2) {
        return;
    }
    if (count <= 8) {
        hle_qsort_insertion(c, base, count, size, compar);
        return;
    }
    /* median of first, middle, last, moved to the front as the pivot. */
    const u32 mid = count / 2;
    const u32 last = count - 1;
    if (hle_qsort_compare(c, compar, base, base + mid * size) > 0) {
        hle_qsort_swap(c, base, base + mid * size, size);
    }
    if (hle_qsort_compare(c, compar, base, base + last * size) > 0) {
        hle_qsort_swap(c, base, base + last * size, size);
    }
    if (hle_qsort_compare(c, compar, base + mid * size, base + last * size) > 0) {
        hle_qsort_swap(c, base + mid * size, base + last * size, size);
    }
    hle_qsort_swap(c, base, base + mid * size, size);
    const u32 pivot = base;

    u32 left = 1;
    u32 right = count - 1;
    while (left <= right) {
        while (left <= right && hle_qsort_compare(c, compar, base + left * size, pivot) <= 0) {
            left++;
        }
        while (left <= right && hle_qsort_compare(c, compar, base + right * size, pivot) > 0) {
            right--;
        }
        if (left < right) {
            hle_qsort_swap(c, base + left * size, base + right * size, size);
        }
    }
    hle_qsort_swap(c, pivot, base + right * size, size);
    hle_qsort_range(c, base, right, size, compar);
    hle_qsort_range(c, base + (right + 1) * size, count - (right + 1), size, compar);
}

static int hle_qsort(GuestCtx* c) {
    const u32 base = hle_arg(c, 0);
    const u32 count = hle_arg(c, 1);
    const u32 size = hle_arg(c, 2);
    const u32 compar = hle_arg(c, 3);
    if (hle_guest_call_sync == NULL) {
        return 0;                    /* no blocks yet: report "unanswered", like the stub */
    }
    if (base == 0 || size == 0 || compar == 0 || count == 0) {
        c->r[0] = 0;
        return 1;                    /* nothing to sort */
    }
    if ((u64)base + (u64)count * size > GUEST_MEMORY_SIZE) {
        c->r[0] = 0xFFFFFFFFu;
        return 1;                    /* a range that is not guest memory is a broken call */
    }
    hle_qsort_range(c, base, count, size, compar);
    c->r[0] = 0;
    return 1;
}

/* ------------------------------------------------------------- video (SceVideodec, SceMp4)
 *
 * The game's own movie player (the module at 0x813446c0..0x8134a322 in APP_VER 01.04; 0x81347000 in 01.00) drives Sony's private MP4 demuxer and the
 * H.264 decoder; both are implemented in video.c on libavformat/libavcodec, and their imports live
 * in `video_entries` (searched after this table). `W2048_SKIP_VIDEO=1` makes
 * `sceMp4OpenFile` fail: the guest shows a placeholder but still waits the movie's duration (ANOM-079;
 * the `--skip-video` flag is disabled).
 */

/* The DSO handle is a register value: the crt0 passes it to this and never looks again. */
static int hle_set_dso_handle(GuestCtx* c) {
    c->dso_handle = hle_arg(c, 0);
    c->r[0] = 0;
    return 1;
}

static int hle_atexit(GuestCtx* c) {
    (void)c;
    c->r[0] = 0;                     /* __aeabi_atexit returns int */
    return 1;
}

/* C++ function-local statics: the guard is one byte, and the protocol is "acquire returns
 * non-zero when this thread must run the initialiser, then release marks it done". -1 from
 * the stub is non-zero, so the initialiser runs - but never marks the guard, so it runs
 * again on every later call, which is the bug this pair exists to avoid. */
static int hle_guard_acquire(GuestCtx* c) {
    const u32 guard = hle_arg(c, 0);
    c->r[0] = (c->mem[guard] & 1u) != 0 ? 0u : 1u;
    return 1;
}

static int hle_guard_release(GuestCtx* c) {
    c->mem[hle_arg(c, 0)] = 1;
    return 1;
}

/* -------------------------------------------------------------- libstdc++ statics */

/* The C++ runtime's static initialisers: an iostream init and the wide-char one. There is no
 * iostream state to set up in this runtime, so they are the identity, but they must return
 * rather than fall through to `-1`, which the initialiser loop would read as failure. */
/* --------------------------------------------------------------- SceAppUtil, SceFios2 */

/* The application's own services. Values come from the SDK's headers
 * (target/include/system_param.h, apputil.h) rather than from guessing: the language
 * parameter is what decides which of the game's text tables it loads, so "English" is a
 * deliberate answer and not a default. */
#define SCE_SYSTEM_PARAM_ID_LANG 1u
#define SCE_SYSTEM_PARAM_ID_DATE_FORMAT 4u
#define SCE_SYSTEM_PARAM_ID_TIME_FORMAT 5u
#define SCE_SYSTEM_PARAM_ID_TIME_ZONE 6u
#define SCE_SYSTEM_PARAM_ID_SUMMERTIME 7u
#define SCE_SYSTEM_PARAM_LANG_ENGLISH_US 1

static int hle_system_param_get_int(GuestCtx* c) {
    const u32 param = hle_arg(c, 0);
    const u32 out = hle_arg(c, 1);
    s32 value = 0;
    switch (param) {
    case SCE_SYSTEM_PARAM_ID_LANG: value = SCE_SYSTEM_PARAM_LANG_ENGLISH_US; break;
    case SCE_SYSTEM_PARAM_ID_DATE_FORMAT: break;          /* 0: YYYY-MM-DD */
    case SCE_SYSTEM_PARAM_ID_TIME_FORMAT: break;          /* 0: 24-hour */
    case SCE_SYSTEM_PARAM_ID_TIME_ZONE: break;            /* UTC */
    case SCE_SYSTEM_PARAM_ID_SUMMERTIME: break;           /* off */
    default: break;
    }
    if (out != 0 && hle_span(c, "sceAppUtilSystemParamGetInt", out, 4)) {
        memcpy(c->mem + out, &value, sizeof value);
    }
    c->r[0] = 0;
    return 1;
}


/* The console user name / online ID: --online-username NAME (hle_set_user_name), else the harness alias W2048_USERNAME,
 * else "W2048". PSN online-ID rules: 3-16 characters, letters, digits, '-' and '_'
 * (SCE_NP_ONLINEID_MAX_LENGTH is 16; SCE_SYSTEM_PARAM_USERNAME_MAXSIZE is 17 with the NUL). */
int hle_user_name_check(const char* name, char* err, size_t errsz) {
    const size_t n = name != NULL ? strlen(name) : 0;
    if (n < 3 || n > 16) {
        snprintf(err, errsz, "online username '%s' must be 3 to 16 characters (letters, digits, '-', '_'), not %zu", name != NULL ? name : "", n);
        return 0;
    }
    for (size_t i = 0; i < n; i++) {
        const char ch = name[i];
        if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '-' || ch == '_')) {
            snprintf(err, errsz, "online username '%s': only letters, digits, '-' and '_' are allowed", name);
            return 0;
        }
    }
    return 1;
}

static char user_name_flag[17];

int hle_set_user_name(const char* name, char* err, size_t errsz) {
    if (!hle_user_name_check(name, err, errsz)) return 0;
    snprintf(user_name_flag, sizeof user_name_flag, "%s", name);
    return 1;
}

const char* hle_user_name(void) {
    static char name[17];
    if (!name[0]) {
        const char* e = getenv("W2048_USERNAME");
        snprintf(name, sizeof name, "%s", user_name_flag[0] ? user_name_flag : (e && *e) ? e : "W2048");
    }
    return name;
}

/* sceAppUtilSystemParamGetString(paramId, buf, bufSize): only USER_NAME (3) is answered, as
 * Vita3K does (SceAppUtil.cpp); other ids return SCE_APPUTIL_ERROR_PARAMETER (0x80100600). */
static int hle_system_param_get_string(GuestCtx* c) {
    const u32 param = hle_arg(c, 0), buf = hle_arg(c, 1), size = hle_arg(c, 2);
    if (param != 3u || size == 0 || buf == 0 || !hle_span(c, "sceAppUtilSystemParamGetString", buf, size)) {
        c->r[0] = 0x80100600u;
        return 1;
    }
    char tmp[17];
    snprintf(tmp, sizeof tmp, "%s", hle_user_name());
    const u32 n = size < sizeof tmp ? size : (u32)sizeof tmp;
    char stage[17] = {0};
    snprintf(stage, n, "%s", tmp);
    memcpy(c->mem + buf, stage, n);
    c->r[0] = 0;
    return 1;
}

/* sceNpManagerGetNpId(SceNpId* out): 0x24 bytes, handle.data[16]+term+pad (0x14), opt (8:
 * 4 unknown, "psp2"), isIdValid at 0x1C, reserved 7. Follows Vita3K SceNpManager.cpp. */
static int hle_np_manager_get_np_id(GuestCtx* c) {
    const u32 out = hle_arg(c, 0);
    if (out == 0 || !hle_span(c, "sceNpManagerGetNpId", out, 0x24)) {
        c->r[0] = 0x80550001u; /* SCE_NP_MANAGER_ERROR_INVALID_ARGUMENT, unverified */
        return 1;
    }
    u8 id[0x24] = {0};
    snprintf((char*)id, 17, "%s", hle_user_name());
    memcpy(id + 0x18, "psp2", 4);
    id[0x1C] = 1;
    memcpy(c->mem + out, id, sizeof id);
    c->r[0] = 0;
    return 1;
}

/* ------------------------------------------------------------------ save data
 *
 * The frontend's boot sequence after the logos is: enumerate the save slots, find none, create a
 * profile, then fire the screen's "Main Menu Redirect" into `TitleScreen`. Every step of that was
 * an unimplemented import answering -1, so the boot sat in the retry branch of
 * `FUN_81216b76`/`FUN_81216d50` - status 0x11 instead of 12, "TRC_FAILED_SAVE_RETRY" instead of
 * "no profile exists so we create a new one" - and polled `sceMsgDialogGetStatus` 1,943 times in
 * a 600M-block run, forever.
 *
 * Where the bytes go is fios's decision, not this file's: `savedata0:` maps to a directory beside
 * the extracted assets, which is the one place this runtime is allowed to write. That also gives
 * a clean way to reproduce a first boot: delete the directory and the profile is absent again.
 *
 * The error values are the SDK's (psp2/apputil.h): the game compares against
 * SCE_APPUTIL_ERROR_SAVEDATA_SLOT_NOT_FOUND (0x80100641) to mean "no save yet", so answering any
 * other error sends it down the failure path. */
#define SCE_APPUTIL_ERROR_SAVEDATA_SLOT_EXISTS 0x80100640u
#define SCE_APPUTIL_ERROR_SAVEDATA_SLOT_NOT_FOUND 0x80100641u
#define SCE_APPUTIL_ERROR_NOT_MOUNTED 0x80100604u
#define SCE_APPUTIL_ERROR_PARAMETER 0x80100600u
/* `SceAppUtilSaveDataFileSlot.id` is one of the application's slots only below this (psp2/apputil.h,
 * and Vita3K's own range check in sceAppUtilSaveDataDataSave). */
#define SCE_APPUTIL_SAVEDATA_SLOT_MAX 16u
#define SCE_IO_ERROR_NOT_FOUND 0x80010002u

/* The save-data calls take paths *relative to the mount point*: the frontend builds
 * `savedata0:/%s/%s` (format at 0x814abe94 in APP_VER 01.04; 0x8149b8e0 in 01.00) for its own file checks, but hands DataSave
 * `-AUTO-/DATA.BIN` - the part after the device. Vita3K's implementation prefixes the device the
 * same way (construct_savedata0_path). A path that already carries a device is left alone. */
#define HLE_SAVEDATA_SLOTPARAM_FMT "savedata0:/SlotParam_%u.bin"

/* SceAppUtilSaveDataSlotParam (psp2/apputil.h): status, title[32], subTitle[64], detail[256],
 * iconPath[64], userParam, sizeKB, modifiedTime, reserved[48] - 0x34C bytes. Only `status`,
 * `userParam` and `sizeKB` are filled: the strings are the frontend's own and it overwrites them
 * from the file it saves. */
#define HLE_SLOTPARAM_SIZE 0x34Cu
#define HLE_SAVEDATA_SLOT_PARAM "savedata0:/MSC_PRODAT/sce_sys/slotparam.bin"

/* sceIoGetstat: the layout is psp2common/kernel/iofilemgr.h, 0x58 bytes - mode, attr, size(64),
 * three SceDateTime (16 bytes each) and six private words. Only mode and size carry meaning to
 * the caller here (it compares the size against its own 1 MB limit), and an all-zero timestamp
 * is a real answer: the console reports 0000-00-00 for a file it has no time for. */
#define HLE_IOSTAT_SIZE 0x58u
#define SCE_S_IFREG 0020000
#define SCE_S_IFDIR 0010000

/* W2048_TRACE_SAVE=1 prints every save-data call with its arguments and its answer. The boot's
 * save step is a state machine in the guest with six status codes, and a status is not
 * self-explanatory: it says which *import* failed only if the import's answer is visible. */
static int trace_save(void) {
    static int enabled = -1;
    if (enabled < 0) {
        const char* value = getenv("W2048_TRACE_SAVE");
        enabled = (value != NULL && value[0] != '\0' && value[0] != '0') ? 1 : 0;
    }
    return enabled;
}

#define SAVE_TRACE(...)                                                                       \
    do {                                                                                      \
        if (trace_save()) {                                                                   \
            fprintf(stderr, "save: " __VA_ARGS__);                                            \
            fprintf(stderr, "\n");                                                            \
        }                                                                                     \
    } while (0)

/* `savedata0:/` in front of a path the caller gave relative to the save mount. */
static void save_data_path(const char* given, char* out, size_t out_size) {
    if (given == NULL || strchr(given, ':') != NULL) {
        snprintf(out, out_size, "%s", given ? given : "");
        return;
    }
    const char* rest = given;
    while (*rest == '/' || *rest == '\\') {
        rest++;
    }
    snprintf(out, out_size, "savedata0:/%s", rest);
}

static int hle_io_getstat(GuestCtx* c) {
    const u32 path = hle_arg(c, 0);
    const u32 stat = hle_arg(c, 1);
    if (path == 0 || stat == 0 || !hle_span(c, "sceIoGetstat", stat, HLE_IOSTAT_SIZE)) {
        c->r[0] = 0x80010016u;              /* SCE_EINVAL */
        return 1;
    }
    s64 size = 0;
    int is_dir = 0;
    if (!fios_stat(hle_string(c, path), &size, &is_dir)) {
        SAVE_TRACE("sceIoGetstat(\"%s\") -> not found", hle_string(c, path));
        c->r[0] = SCE_IO_ERROR_NOT_FOUND;
        return 1;
    }
    SAVE_TRACE("sceIoGetstat(\"%s\") -> size %lld%s", hle_string(c, path), (long long)size,
               is_dir ? " (directory)" : "");
    u8* out = c->mem + stat;
    memset(out, 0, HLE_IOSTAT_SIZE);
    const u32 mode = (u32)((is_dir ? SCE_S_IFDIR : SCE_S_IFREG) | 0666);
    memcpy(out + 0x00, &mode, sizeof mode);
    const u32 attr = 0;
    memcpy(out + 0x04, &attr, sizeof attr);
    memcpy(out + 0x08, &size, sizeof size);
    c->r[0] = 0;
    return 1;
}

/* ------------------------------------------------- the classic sceIo file API
 *
 * Save data is read and written through `sceIo*`, not through Fios (the frontend's own asset
 * loads go through Fios; the profile does not). `sceIoOpen` was one of the imports still
 * answering -1, and the profile load treats that as "the card is not there" - which is the
 * `TRC_AUTOLOAD_FAIL` retry the boot sat in. The handles are Fios's own: one file table, one
 * set of semantics, and a save file is just a path in the writable root.
 *
 * SCE_O_* to the Fios flags (psp2common/kernel/iofilemgr.h vs fios2_types.h). */
#define SCE_O_RDONLY 0x0001u
#define SCE_O_WRONLY 0x0002u
#define SCE_O_RDWR 0x0003u
#define SCE_O_APPEND 0x0100u
#define SCE_O_CREAT 0x0200u
#define SCE_O_TRUNC 0x0400u

static int hle_io_open(GuestCtx* c) {
    const u32 path = hle_arg(c, 0);
    const u32 flags = hle_arg(c, 1);
    u32 fios_flags = 0;
    switch (flags & SCE_O_RDWR) {
    case SCE_O_RDONLY: fios_flags |= 0x1u; break;
    case SCE_O_WRONLY: fios_flags |= 0x2u; break;
    case SCE_O_RDWR: fios_flags |= 0x3u; break;
    default: break;
    }
    if (flags & SCE_O_APPEND) {
        fios_flags |= 0x4u;
    }
    if (flags & SCE_O_CREAT) {
        fios_flags |= 0x8u;
    }
    if (flags & SCE_O_TRUNC) {
        fios_flags |= 0x10u;
    }
    const s32 handle = fios_fh_open(hle_string(c, path), fios_flags);
    SAVE_TRACE("sceIoOpen(\"%s\", 0x%x) -> %d", hle_string(c, path), flags, (int)handle);
    if (handle <= 0) {
        c->r[0] = (u32)SCE_IO_ERROR_NOT_FOUND;
        return 1;
    }
    c->r[0] = (u32)handle;
    return 1;
}

static int hle_io_read(GuestCtx* c) {
    const s32 handle = (s32)hle_arg(c, 0);
    const u32 buffer = hle_arg(c, 1);
    const u32 length = hle_arg(c, 2);
    const s64 got = fios_fh_read(handle, buffer, length, -1);
    c->r[0] = (u32)(s32)got;
    return 1;
}

static int hle_io_write(GuestCtx* c) {
    const s32 handle = (s32)hle_arg(c, 0);
    const u32 buffer = hle_arg(c, 1);
    const u32 length = hle_arg(c, 2);
    const s64 put = fios_fh_write(handle, buffer, length);
    c->r[0] = (u32)(s32)put;
    return 1;
}

/* sceIoLseek returns 64 bits: the low word in r0 and the high word in r1. */
static int hle_io_lseek(GuestCtx* c) {
    /* `sceIoLseek(fd, offset, whence)`: same AAPCS layout as `sceFiosFHSeek` - the offset is
     * 64-bit, so it skips r1 and takes r2:r3, and `whence` lands in the first stack slot. The
     * earlier reading (lo in r1, hi in r2, whence in r3) only ever agreed because the one call
     * site in the image seeks to zero. */
    const s32 handle = (s32)hle_arg(c, 0);
    const s64 offset = (s64)hle_arg64(c, 2);
    const u32 whence = hle_arg(c, 4);
    const s64 at = fios_fh_seek(handle, offset, whence);
    c->r[0] = (u32)at;
    c->r[1] = (u32)((u64)at >> 32);
    return 1;
}

static int hle_io_lseek32(GuestCtx* c) {
    const s32 handle = (s32)hle_arg(c, 0);
    const s32 offset = (s32)hle_arg(c, 1);
    const u32 whence = hle_arg(c, 2);
    const s64 at = fios_fh_seek(handle, offset, whence);
    c->r[0] = (u32)at;
    c->r[1] = (u32)((u64)at >> 32);
    return 1;
}

static int hle_io_close(GuestCtx* c) {
    const s32 handle = (s32)hle_arg(c, 0);
    c->r[0] = (u32)fios_fh_close(handle);
    return 1;
}

/* sceAppUtilSaveDataSlotGetParam(slotId, param, mountPoint): the frontend calls it to ask
 * whether a save exists. "Not found" is the answer for a fresh install, and it is the answer
 * that makes the game create a profile, so it is what an absent file gives. */
static int hle_apputil_save_slot_get_param(GuestCtx* c) {
    const u32 slot = hle_arg(c, 0);
    const u32 param = hle_arg(c, 1);
    if (param != 0 && !hle_span(c, "sceAppUtilSaveDataSlotGetParam", param, HLE_SLOTPARAM_SIZE)) {
        c->r[0] = SCE_APPUTIL_ERROR_NOT_MOUNTED;
        return 1;
    }
    char slot_param[64];
    snprintf(slot_param, sizeof slot_param, HLE_SAVEDATA_SLOTPARAM_FMT, slot);
    const s32 handle = fios_fh_open(slot_param, 0x1u);      /* read */
    if (handle <= 0) {
        SAVE_TRACE("sceAppUtilSaveDataSlotGetParam(%u) -> slot not found", slot);
        c->r[0] = SCE_APPUTIL_ERROR_SAVEDATA_SLOT_NOT_FOUND;
        return 1;
    }
    if (param != 0) {
        /* The slot's own parameter block is what the console hands back; it was written by
         * SlotCreate or SlotSetParam, so this is a read of the same bytes - with the status word
         * cleared, which is what the console and Vita3K both do (`param->status = 0`) and what the
         * frontend reads as "this slot is usable". */
        u8* out = c->mem + param;
        memset(out, 0, HLE_SLOTPARAM_SIZE);
        fios_fh_read(handle, param, HLE_SLOTPARAM_SIZE, 0);
        const u32 status = 0;
        memcpy(out, &status, sizeof status);
    }
    fios_fh_close(handle);
    SAVE_TRACE("sceAppUtilSaveDataSlotGetParam(%u) -> exists", slot);
    c->r[0] = 0;
    return 1;
}

/* sceAppUtilSaveDataDataSave(slot, files, fileNum, mountPoint, requiredSizeKB): writes the
 * frontend's zlib-compressed profile. Each SceAppUtilSaveDataFile is
 * { filePath, buf, bufSize, offset, mode, progDelta, reserved[32] } (0x40 bytes); a NULL
 * filePath means "the slot's data file". The save is real - the bytes land in the save
 * directory - so a second boot reads back what this one wrote. */
static int hle_apputil_data_save(GuestCtx* c) {
    const u32 files_slot = hle_arg(c, 0);
    const u32 files = hle_arg(c, 1);
    const u32 count = hle_arg(c, 2);
    const u32 required = hle_arg(c, 4);
    /* "requiredSizeKiB is 0 when there is enough space" (psp2/apputil.h, and what Vita3K
     * answers): a non-zero value is a request for *more* space, which would send the frontend
     * into its retry branch. */
    if (required != 0 && hle_span(c, "sceAppUtilSaveDataDataSave requiredSizeKB", required, 4)) {
        const u32 none = 0;
        memcpy(c->mem + required, &none, sizeof none);
    }
    u32 written = 0;
    for (u32 index = 0; index < count && index < 16; index++) {
        const u32 record = files + index * 0x40;
        if (!hle_span(c, "sceAppUtilSaveDataDataSave", record, 0x40)) {
            c->r[0] = SCE_APPUTIL_ERROR_NOT_MOUNTED;
            return 1;
        }
        u32 path = 0;
        u32 buf = 0;
        u32 size = 0;
        u32 mode = 0;
        u64 offset = 0;
        memcpy(&path, c->mem + record + 0x0, sizeof path);
        memcpy(&buf, c->mem + record + 0x4, sizeof buf);
        memcpy(&size, c->mem + record + 0x8, sizeof size);
        memcpy(&offset, c->mem + record + 0xC, sizeof offset);      /* SceOff: 8 bytes, 8-aligned */
        memcpy(&mode, c->mem + record + 0x14, sizeof mode);
        char target[512];
        save_data_path(hle_string(c, path), target, sizeof target);
        if (mode == 2) {                    /* SCE_APPUTIL_SAVEDATA_DATA_SAVE_MODE_DIRECTORY */
            const s32 handle = fios_fh_open(target, 0x2u | 0x8u);
            if (handle > 0) {
                fios_fh_close(handle);
            }
            continue;
        }
        if (size != 0 && !hle_span(c, "sceAppUtilSaveDataDataSave buffer", buf, size)) {
            c->r[0] = SCE_APPUTIL_ERROR_NOT_MOUNTED;
            return 1;
        }
        /* The record carries the offset the payload belongs at, and the mode says whether the
         * file ends there: FILE (0) writes at the offset and leaves the rest of the file alone,
         * FILE_TRUNCATE (1) cuts it to offset + bufSize (psp2/apputil.h; Vita3K implements the
         * two the same way). Neither is "truncate when the offset is 0" - a save that appends a
         * second block has an offset, and one that overwrites in place does not. */
        const s32 handle = fios_fh_open(target, 0x2u | 0x8u);     /* write | create */
        if (handle <= 0) {
            SAVE_TRACE("sceAppUtilSaveDataDataSave: open \"%s\" failed (%d)", target, (int)handle);
            c->r[0] = SCE_APPUTIL_ERROR_NOT_MOUNTED;
            return 1;
        }
        if (size != 0) {
            fios_fh_write_at(handle, buf, size, offset);
            written += size;
        }
        if (mode == 1) {                    /* SCE_APPUTIL_SAVEDATA_DATA_SAVE_MODE_FILE_TRUNCATE */
            fios_fh_truncate(handle, offset + size);
        }
        fios_fh_close(handle);
        SAVE_TRACE("sceAppUtilSaveDataDataSave: wrote %u bytes at %llu to \"%s\" (mode %u)", size,
                   (unsigned long long)offset, target, mode);
    }
    /* The slot's parameter file is what the *next* boot reads to decide "a save exists, from when,
     * how big". Vita3K rewrites it after every save - the caller's own `slotParam` when it passes
     * one, otherwise the file already there - with `modifiedTime` = now. Nothing else has to move
     * for the frontend to see a fresh save, but leaving it stale is a save that looks older than
     * the data in it, and a slot param that no console wrote.
     *
     * The slot argument is a `SceAppUtilSaveDataFileSlot *` (0x28): id at +0, slotParam at +4. */
    u32 slot_id = 0;
    u32 slot_param_ptr = 0;
    if (files_slot != 0 && hle_span(c, "sceAppUtilSaveDataDataSave slot", files_slot, 0x28)) {
        memcpy(&slot_id, c->mem + files_slot + 0, sizeof slot_id);
        memcpy(&slot_param_ptr, c->mem + files_slot + 4, sizeof slot_param_ptr);
    }
    if (files_slot != 0 && slot_id >= SCE_APPUTIL_SAVEDATA_SLOT_MAX) {
        SAVE_TRACE("sceAppUtilSaveDataDataSave: slot id %u is out of range", slot_id);
        c->r[0] = SCE_APPUTIL_ERROR_PARAMETER;
        return 1;
    }
    if (files_slot != 0) {
        char slot_param[64];
        snprintf(slot_param, sizeof slot_param, HLE_SAVEDATA_SLOTPARAM_FMT, slot_id);
        /* The block to patch: the caller's, or the file's own bytes staged in the scratch page. */
        u32 block = slot_param_ptr;
        s32 read_handle = -1;
        if (block == 0 || !hle_span(c, "sceAppUtilSaveDataDataSave slotParam", block,
                                    HLE_SLOTPARAM_SIZE)) {
            block = GUEST_HLE_SCRATCH_BASE;
            memset(c->mem + block, 0, HLE_SLOTPARAM_SIZE);
            read_handle = fios_fh_open(slot_param, 0x1u);
            if (read_handle > 0) {
                fios_fh_read(read_handle, block, HLE_SLOTPARAM_SIZE, 0);
                fios_fh_close(read_handle);
            }
        }
        /* SceDateTime at 0x30C (after status, title[32], subTitle[64], detail[256], iconPath[64],
         * userParam, sizeKB, all u16/u32). Only the *timestamp* is the system's to write: `sizeKB`
         * is the application's own field, and the guest fills it - a save this runtime stamped with
         * its own arithmetic would carry a number no console writes (the guest answers
         * floor(bytes/1024), so a 22,787-byte profile is 22 and not 23). Vita3K patches
         * `modifiedTime` alone, and that is the field a console's save-utility code owns. */
        const u16 now[6] = {0, 0, 0, 0, 0, 0};
        u16 date[6];
        memcpy(date, now, sizeof date);
        time_t wall = time(NULL);
        struct tm local;
        if (wall != (time_t)-1 && localtime_r(&wall, &local) != NULL) {
            date[0] = (u16)(local.tm_year + 1900);
            date[1] = (u16)(local.tm_mon + 1);
            date[2] = (u16)local.tm_mday;
            date[3] = (u16)local.tm_hour;
            date[4] = (u16)local.tm_min;
            date[5] = (u16)local.tm_sec;
        }
        memcpy(c->mem + block + 0x30C, date, sizeof date);
        const u32 zero = 0;
        memcpy(c->mem + block + 0x31C, &zero, sizeof zero);      /* microsecond */
        const s32 write_handle = fios_fh_open(slot_param, 0x2u | 0x8u | 0x10u);
        if (write_handle > 0) {
            fios_fh_write(write_handle, block, HLE_SLOTPARAM_SIZE);
            fios_fh_close(write_handle);
        }
        SAVE_TRACE("sceAppUtilSaveDataDataSave(%u files) -> wrote %u bytes, slot %u stamped", count,
                   written, slot_id);
    } else {
        SAVE_TRACE("sceAppUtilSaveDataDataSave(%u files) -> wrote %u bytes", count, written);
    }
    c->r[0] = 0;
    return 1;
}

/* The slot's own parameter file: created and updated by the frontend, and read back by
 * sceAppUtilSaveDataSlotGetParam on the next boot. Keeping it means "a save exists" is a fact
 * about the filesystem rather than a flag in the runtime. */
static int hle_apputil_save_slot_set_param(GuestCtx* c) {
    const u32 param = hle_arg(c, 1);
    if (param == 0 || !hle_span(c, "sceAppUtilSaveDataSlotSetParam", param, HLE_SLOTPARAM_SIZE)) {
        c->r[0] = SCE_APPUTIL_ERROR_NOT_MOUNTED;
        return 1;
    }
    const u32 slot = hle_arg(c, 0);
    char slot_param[64];
    snprintf(slot_param, sizeof slot_param, HLE_SAVEDATA_SLOTPARAM_FMT, slot);
    const s32 handle = fios_fh_open(slot_param, 0x2u | 0x8u | 0x10u);
    if (handle <= 0) {
        c->r[0] = SCE_APPUTIL_ERROR_NOT_MOUNTED;
        return 1;
    }
    fios_fh_write(handle, param, HLE_SLOTPARAM_SIZE);
    fios_fh_close(handle);
    SAVE_TRACE("sceAppUtilSaveDataSlotSetParam(%u)", slot);
    c->r[0] = 0;
    return 1;
}

static int hle_apputil_save_slot_create(GuestCtx* c) {
    const u32 slot = hle_arg(c, 0);
    const u32 param = hle_arg(c, 1);
    if (param == 0 || !hle_span(c, "sceAppUtilSaveDataSlotCreate", param, HLE_SLOTPARAM_SIZE)) {
        c->r[0] = SCE_APPUTIL_ERROR_NOT_MOUNTED;
        return 1;
    }
    char slot_param[64];
    snprintf(slot_param, sizeof slot_param, HLE_SAVEDATA_SLOTPARAM_FMT, slot);
    const s32 handle = fios_fh_open(slot_param, 0x2u | 0x8u | 0x10u);
    if (handle <= 0) {
        SAVE_TRACE("sceAppUtilSaveDataSlotCreate(%u): open \"%s\" failed", slot, slot_param);
        c->r[0] = SCE_APPUTIL_ERROR_NOT_MOUNTED;
        return 1;
    }
    u8 status[4];
    memcpy(status, c->mem + param, sizeof status);
    fios_fh_write(handle, param, HLE_SLOTPARAM_SIZE);
    fios_fh_close(handle);
    SAVE_TRACE("sceAppUtilSaveDataSlotCreate(%u) -> created (status %u)", slot,
               (unsigned)status[0]);
    c->r[0] = 0;
    return 1;
}

/* sceAppUtilSaveDataGetQuota(quotaSizeKiB, usedSizeKiB, mountPoint). The console's quota comes
 * from the application's own `param.sfo`: `sce_sys/param.sfo` declares
 * SAVEDATA_MAX_SIZE = 0x2000, i.e. 8,192 KiB, and that is the number quoted here - the frontend
 * only tests it for non-zero, so a plausible round number would have hidden a wrong one. `used` is
 * the size of the save tree on a console; nothing in the boot reads it (Vita3K's is a directory
 * walk), so it stays 0 rather than being guessed. */
static int hle_apputil_save_quota(GuestCtx* c) {
    const u32 quota = hle_arg(c, 0);
    const u32 used = hle_arg(c, 1);
    if (quota != 0 && hle_span(c, "sceAppUtilSaveDataGetQuota quota", quota, 4)) {
        const u32 size_kb = 8192;
        memcpy(c->mem + quota, &size_kb, sizeof size_kb);
    }
    if (used != 0 && hle_span(c, "sceAppUtilSaveDataGetQuota used", used, 4)) {
        const u32 used_kb = 0;
        memcpy(c->mem + used, &used_kb, sizeof used_kb);
    }
    c->r[0] = 0;
    return 1;
}

/* sceAppUtilSaveDataDataRemove(slot, files, fileNum, mountPoint): removes the data files, and -
 * with the default mode - the slot's parameter file with them, which is what makes "delete the
 * save" leave no slot behind for the next boot to find (psp2/apputil.h; Vita3K does the same).
 * `SceAppUtilSaveDataRemoveItem` is { dataPath, reserved } with the mode at +0x04 of the second
 * word, 0x2C bytes per record. */
static int hle_apputil_data_remove(GuestCtx* c) {
    const u32 slot_arg = hle_arg(c, 0);
    const u32 files = hle_arg(c, 1);
    const u32 count = hle_arg(c, 2);
    u32 slot_id = 0;
    u32 first_mode = 0;
    if (slot_arg != 0 && hle_span(c, "sceAppUtilSaveDataDataRemove slot", slot_arg, 0x28)) {
        memcpy(&slot_id, c->mem + slot_arg + 0, sizeof slot_id);
        if (slot_id >= SCE_APPUTIL_SAVEDATA_SLOT_MAX) {
            c->r[0] = SCE_APPUTIL_ERROR_PARAMETER;
            return 1;
        }
    }
    for (u32 index = 0; index < count && index < 16; index++) {
        const u32 record = files + index * 0x2C;
        if (!hle_span(c, "sceAppUtilSaveDataDataRemove", record, 0x2C)) {
            break;
        }
        u32 path = 0;
        memcpy(&path, c->mem + record, sizeof path);
        if (index == 0) {
            memcpy(&first_mode, c->mem + record + 0x04, sizeof first_mode);
        }
        if (path == 0) {
            continue;
        }
        char target[512];
        save_data_path(hle_string(c, path), target, sizeof target);
        fios_path_remove(target);
    }
    if (slot_arg != 0 && first_mode == 0) {      /* SCE_APPUTIL_SAVEDATA_DATA_REMOVE_MODE_DEFAULT */
        char slot_param[64];
        snprintf(slot_param, sizeof slot_param, HLE_SAVEDATA_SLOTPARAM_FMT, slot_id);
        fios_path_remove(slot_param);
    }
    c->r[0] = 0;
    return 1;
}

/* --------------------------------------------------------- the system message dialog
 *
 * The frontend shows a message dialog through SceCommonDialog, which on a console is the
 * system's own overlay - there is nothing here to draw it, so the honest answer is "shown and
 * finished at once" with the OK result. Answering -1 instead left the boot polling
 * sceMsgDialogGetStatus for ever, because a status of "none" is not the status it waits for. */
#define SCE_COMMON_DIALOG_STATUS_FINISHED 2u

static int hle_msg_dialog_init(GuestCtx* c) {
    c->r[0] = 0;
    return 1;
}

static int hle_msg_dialog_get_status(GuestCtx* c) {
    c->r[0] = SCE_COMMON_DIALOG_STATUS_FINISHED;
    return 1;
}

static int hle_msg_dialog_get_result(GuestCtx* c) {
    const u32 result = hle_arg(c, 0);
    if (result != 0 && hle_span(c, "sceMsgDialogGetResult", result, 0x2Cu)) {
        u8* out = c->mem + result;
        memset(out, 0, 0x2Cu);
        const s32 mode = 1;                 /* SCE_MSG_DIALOG_MODE_MSG */
        const s32 code = 0;                 /* SCE_MSG_DIALOG_RESULT_OK */
        const s32 button = 0;               /* SCE_MSG_DIALOG_BUTTON_ID_INVALID */
        memcpy(out + 0x00, &mode, sizeof mode);
        memcpy(out + 0x04, &code, sizeof code);
        memcpy(out + 0x08, &button, sizeof button);
    }
    c->r[0] = 0;
    return 1;
}

/* ----------------------------------------------------------- SceCamera, SceJpegEnc */

static int hle_camera_open(GuestCtx* c) {
    const u32 p_info = hle_arg(c, 1);
    if (p_info != 0 && hle_span(c, "sceCameraOpen", p_info, 16)) {
        u16 resolution = 0;
        memcpy(&resolution, c->mem + p_info + 8, sizeof(u16));
        u16 width = 640, height = 480;
        switch (resolution) {
            case 1: width = 640; height = 480; break;
            case 2: width = 320; height = 240; break;
            case 3: width = 160; height = 120; break;
            case 4: width = 352; height = 288; break;
            case 5: width = 176; height = 144; break;
            case 6: width = 480; height = 272; break;
            case 8: width = 640; height = 360; break;
            default: break;
        }
        memcpy(c->mem + p_info + 12, &width, sizeof(u16));
        memcpy(c->mem + p_info + 14, &height, sizeof(u16));
    }
    c->r[0] = 0;
    return 1;
}

static int hle_camera_get_reverse(GuestCtx* c) {
    const u32 out = hle_arg(c, 1);
    if (out != 0 && hle_span(c, "sceCameraGetReverse", out, sizeof(u32))) {
        u32 zero = 0;
        memcpy(c->mem + out, &zero, sizeof(u32));
    }
    c->r[0] = 0;
    return 1;
}

static int hle_jpeg_encoder_get_context_size(GuestCtx* c) {
    c->r[0] = 64;
    return 1;
}

/* ------------------------------------------------------------------- SceLibKernel */

/* A lightweight mutex is a work area the caller supplies; nothing here can block, so every
 * lock succeeds immediately. An id is returned so the game's own bookkeeping has something
 * to compare and print. */
#define HLE_FAKE_UID_BASE 0x00010000u
static u32 hle_next_uid = HLE_FAKE_UID_BASE;

static int hle_create_lw_mutex(GuestCtx* c) {
    /* The work area is zeroed: a real kernel fills it, and code that inspects it should
     * see something consistent rather than stack garbage. */
    const u32 work = hle_arg(c, 0);
    if (work != 0) {
        memset(c->mem + work, 0, 32);
    }
    c->r[0] = hle_next_uid++;
    return 1;
}

/* One entry per (library, name) pair the runtime answers. Where a name is exported by more
 * than one library the table lists each, because the dispatcher resolves by both. */

/* --------------------------------------------------- threads, time, display */

/* These are written straight into guest memory, so their layout is part of the ABI and is
 * taken from the SDK's kernel/threadmgr.h - not guessed. The static assertions below are
 * what makes that claim checkable: if a field were ever added or reordered, the build says
 * so instead of the guest reading a misaligned struct. */
typedef struct {
    u32 size;
    u32 process_id;
    char name[32];      /* SCE_UID_NAMELEN + 1 */
    u32 attr;
    u32 status;
    u32 entry;
    u32 stack;
    u32 stack_size;
    s32 init_priority;
    s32 current_priority;
    s32 init_affinity;
    s32 current_affinity;
    s32 current_cpu;
    s32 last_cpu;
    u32 wait_type;
    u32 wait_id;
    s32 exit_status;
    u64 run_clocks;
    u32 intr_preempt_count;
    u32 thread_preempt_count;
    u32 thread_release_count;
    s32 change_cpu_count;
    s32 notify_callback;
    s32 reserved;
} GuestThreadInfo;

typedef struct {
    u32 size;
    u32 sema_id;
    char name[32];      /* SCE_UID_NAMELEN + 1 */
    u32 attr;
    s32 init_count;
    s32 current_count;
    s32 max_count;
    u32 num_wait_threads;
} GuestSemaInfo;

_Static_assert(sizeof(GuestThreadInfo) == 128, "SceKernelThreadInfo layout");
_Static_assert(sizeof(GuestSemaInfo) == 60, "SceKernelSemaInfo layout");

#define GUEST_NAME_MAX 32   /* SCE_UID_NAMELEN (31) + 1 */

static u32 guest_process_id = 0x00010001u;
static u32 framebuf_sets;
u32 hle_display_count(void) { return framebuf_sets; }   /* W2048_TRACE_HOPS: frames per window */
static u32 framebuf_base;
static u32 framebuf_set_vblank;   /* the vblank at the last sceDisplaySetFrameBuf */

/* SCE_KERNEL_THREAD_STATUS_*: what the guest sees when it asks how a thread is doing. */
static u32 thread_status_of(const GuestThread* thread) {
    switch (thread->state) {
    case GUEST_THREAD_RUNNING: return 0x00000001u;
    case GUEST_THREAD_READY:   return 0x00000002u;
    case GUEST_THREAD_WAITING: return 0x00000008u;
    default:                   return 0x00000010u;   /* dormant */
    }
}

static void copy_name(char* destination, const char* source) {
    if (source == NULL) {
        destination[0] = '\0';
        return;
    }
    size_t length = strlen(source);
    if (length > GUEST_NAME_MAX) {
        length = GUEST_NAME_MAX;
    }
    memcpy(destination, source, length);
    destination[length] = '\0';
}

/* A wait's timeout is a guest pointer to microseconds. The API says 0 (and a null pointer)
 * mean "wait forever", which is also the only value that keeps a single threaded run
 * making progress, so a timeout is treated as best effort. */
static u32 hle_timeout_us(GuestCtx* c, int index) {
    const u32 address = hle_arg(c, index);
    if (address == 0) {
        return 0;
    }
    u32 value;
    memcpy(&value, c->mem + address, sizeof value);
    return value;
}

static int hle_create_thread(GuestCtx* c) {
    const char* name = hle_string(c, hle_arg(c, 0));
    const u32 entry = hle_arg(c, 1);
    const u32 stack_size = hle_arg(c, 3);
    if (stack_size == 0 || stack_size > (1u << 24)) {
        c->r[0] = SCE_KERNEL_ERROR_ILLEGAL_SIZE;
        return 1;
    }
    GuestThread* thread = guest_thread_create(entry, stack_size, name);
    if (thread == NULL) {
        fprintf(stderr, "hle: sceKernelCreateThread(\"%s\") failed: thread table full (%d slots)\n", name != NULL ? name : "?", GUEST_THREAD_MAX);
        c->r[0] = SCE_KERNEL_ERROR_NO_MEMORY;
        return 1;
    }
    /* Whose thread is a name in a report without its entry: the entry is what a trace or a
     * decompilation can be looked up by (GUARDRAILS 17, from the thread side). */
    if (ENV_FLAG("W2048_TRACE_THREAD")) {
        fprintf(stderr, "thread: %s id 0x%08x entry 0x%08x stack 0x%x\n",
                name != NULL ? name : "?", thread->id, entry, stack_size);
    }
    /* The kernel allocates the stack; here it comes from the runtime's guest heap and is returned by
     * guest_thread_delete (ANOM-068). */
    thread->stack_base = hle_alloc(c, stack_size);
    thread->stack_owned = thread->stack_base != 0;
    c->r[0] = thread->id;
    return 1;
}

static int hle_start_thread(GuestCtx* c) {
    GuestThread* thread = guest_thread_by_id(hle_arg(c, 0));
    if (thread == NULL) {
        c->r[0] = SCE_KERNEL_ERROR_ILLEGAL_ID;
        return 1;
    }
    if (guest_thread_start(thread, hle_arg(c, 1), hle_arg(c, 2)) != 0) {
        c->r[0] = SCE_KERNEL_ERROR_NOT_DORMANT;
        return 1;
    }
    c->r[0] = 0;
    return 1;
}

/* ExitThread does not return: pointing the PC at the address a thread's LR points at is how
 * the driver learns the thread has ended, and the exit status is already in r0. */
static int hle_exit_thread(GuestCtx* c) {
    c->r[15] = GUEST_THREAD_EXIT_ADDRESS;
    c->r[14] = GUEST_THREAD_EXIT_ADDRESS;
    c->t = 0;
    return 1;
}

/* sceKernelExitDeleteThread = exit, then the kernel deletes the thread (SDK; Vita3K). Mapped to plain exit it left the
 * slot used: two LoadingScreenThreads per track load filled the 32-slot table at the 11th load, CreateThread failed and
 * the game spun on WaitThreadEnd(error) (ANOM-067). */
static int hle_exit_delete_thread(GuestCtx* c) {
    GuestThread* self = guest_thread_current();
    if (self != NULL) {
        self->delete_on_exit = 1;
    }
    return hle_exit_thread(c);
}

/* sceKernelDeleteThread follows Vita3K (SceThreadmgr.cpp:1382): the calling thread -> ILLEGAL_THREAD_ID (0x80028022), an
 * unknown id -> UNKNOWN_THREAD_ID (0x80028021), a thread that is not DORMANT -> NOT_DORMANT (0x80028028); only a DORMANT
 * thread is deleted and answers 0 (ANOM-070). Every call that takes an error return prints one [ANOM-070] line, so a
 * caller that depends on the old behaviour (deleting a waiting thread) stays visible. */
static u32 anom070_counts[3];   /* self, unknown, not-dormant */

static void anom070_summary(void) {
    fprintf(stderr, "hle: [ANOM-070] summary sceKernelDeleteThread self=%u unknown=%u not-dormant=%u\n",
            anom070_counts[0], anom070_counts[1], anom070_counts[2]);
}

static void anom070_note(GuestCtx* c, int which, u32 thid, const GuestThread* target, const char* error) {
    if (anom070_counts[0] + anom070_counts[1] + anom070_counts[2] == 0) {
        atexit(anom070_summary);
    }
    anom070_counts[which]++;
    fprintf(stderr, "hle: [ANOM-070] sceKernelDeleteThread thid=0x%x name=\"%s\" state=%s -> %s lr=0x%08x\n",
            thid, target != NULL ? target->name : "?", target != NULL ? guest_thread_state_name(target->state) : "?",
            error, c->r[14]);
}

static int hle_delete_thread(GuestCtx* c) {
    const u32 thid = hle_arg(c, 0);
    GuestThread* thread = guest_thread_by_id(thid);
    if (thread != NULL && thread == guest_thread_current()) {
        anom070_note(c, 0, thid, thread, "ILLEGAL_THREAD_ID(0x80028022)");
        c->r[0] = SCE_KERNEL_ERROR_ILLEGAL_THREAD_ID;
        return 1;
    }
    if (thread == NULL) {
        anom070_note(c, 1, thid, NULL, "UNKNOWN_THREAD_ID(0x80028021)");
        c->r[0] = SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID;
        return 1;
    }
    if (thread->state != GUEST_THREAD_DORMANT) {
        anom070_note(c, 2, thid, thread, "NOT_DORMANT(0x80028028)");
        c->r[0] = SCE_KERNEL_ERROR_NOT_DORMANT;
        return 1;
    }
    guest_thread_delete(thread);
    c->r[0] = 0;
    return 1;
}

static int hle_get_thread_id(GuestCtx* c) {
    GuestThread* thread = guest_thread_current();
    c->r[0] = (thread != NULL) ? thread->id : 0;
    return 1;
}

static int hle_get_process_id(GuestCtx* c) { c->r[0] = guest_process_id; return 1; }

static int hle_get_thread_info(GuestCtx* c) {
    GuestThread* thread = guest_thread_by_id(hle_arg(c, 0));
    const u32 out = hle_arg(c, 1);
    if (thread == NULL || out == 0) {
        c->r[0] = SCE_KERNEL_ERROR_ILLEGAL_ID;
        return 1;
    }
    if (!hle_span(c, "sceKernelGetThreadInfo", out, sizeof(GuestThreadInfo))) {
        return 1;
    }
    GuestThreadInfo info;
    memset(&info, 0, sizeof info);
    info.size = (u32)sizeof info;
    info.process_id = guest_process_id;
    copy_name(info.name, thread->name);
    info.attr = 0;
    info.status = thread_status_of(thread);
    info.entry = thread->entry;
    info.stack = thread->stack_base;
    info.stack_size = thread->stack_size;
    info.init_priority = 0x40;
    info.current_priority = 0x40;
    info.init_affinity = 1;
    info.current_affinity = 1;
    info.current_cpu = 0;
    info.last_cpu = 0;
    info.wait_type = (u32)thread->wait_kind;
    info.wait_id = thread->wait_key;
    info.exit_status = thread->exit_status;
    info.run_clocks = thread->blocks_run;   /* an approximation: blocks are not clocks */
    memcpy(c->mem + out, &info, sizeof info);
    c->r[0] = 0;
    return 1;
}

static int hle_wait_thread_end(GuestCtx* c) {
    GuestThread* target = guest_thread_by_id(hle_arg(c, 0));
    const u32 status_out = hle_arg(c, 1);
    if (target == NULL) {
        static unsigned reported;   /* GUARDRAILS 36: a guest that loops on this error is a hang, not a failure */
        if (reported++ < 5) {
            fprintf(stderr, "hle: sceKernelWaitThreadEnd(0x%08x) -> ILLEGAL_ID (no such thread) caller=0x%08x (report %u of 5)\n",
                    hle_arg(c, 0), hle_caller_lr(), reported);
        }
        c->r[0] = SCE_KERNEL_ERROR_ILLEGAL_ID;
        return 1;
    }
    if (guest_thread_wait_end(target, hle_timeout_us(c, 2)) == 0) {
        if (status_out != 0) {
            const u32 status = (u32)target->exit_status;
            memcpy(c->mem + status_out, &status, sizeof status);
        }
        c->r[0] = 0;
        return 1;
    }
    /* Blocked: the status is written when the other thread actually ends, which is why the
     * runtime remembers the guest variable rather than the value. */
    guest_thread_post_write(status_out, target->id);
    return 1;
}

static int hle_delay_thread(GuestCtx* c) {
    const u32 usec = hle_arg(c, 0);
    if (usec == 0) {
        guest_thread_yield();
        c->r[0] = 0;
        return 1;
    }
    guest_thread_delay(usec);       /* sets r0 to 0 and blocks */
    return 1;
}

static int hle_change_thread_priority(GuestCtx* c) {
    GuestThread* thread = guest_thread_by_id(hle_arg(c, 0));
    if (thread == NULL && hle_arg(c, 0) != 0) {
        c->r[0] = SCE_KERNEL_ERROR_ILLEGAL_ID;
        return 1;
    }
    /* The scheduler is round robin, so the priority is accepted and remembered nowhere: a
     * game that raises a thread's priority is asking for something this runtime does not
     * need to honour to keep making progress. */
    c->r[0] = 0;
    return 1;
}

static int hle_ok_zero(GuestCtx* c) { c->r[0] = 0; return 1; }

/* ---- semaphores, as the game uses them (id handed out by the runtime) ---- */

static int hle_create_sema(GuestCtx* c) {
    const char* name = hle_string(c, hle_arg(c, 0));
    const s32 initial = (s32)hle_arg(c, 2);
    const s32 max = (s32)hle_arg(c, 3);
    const u32 id = guest_sync_create(GUEST_WAIT_SEMA, 0, name, initial,
                                     max != 0 ? max : 0x7FFFFFFF);
    c->r[0] = (id != 0) ? id : SCE_KERNEL_ERROR_NO_MEMORY;
    return 1;
}

static int hle_wait_sema(GuestCtx* c) {
    const u32 id = hle_arg(c, 0);
    const s32 need = (s32)hle_arg(c, 1);
    const int result = guest_sync_wait(GUEST_WAIT_SEMA, id, need, hle_timeout_us(c, 2));
    if (result < 0) {
        c->r[0] = SCE_KERNEL_ERROR_ILLEGAL_ID;
    } else if (result == 0) {
        c->r[0] = 0;
    }
    return 1;
}

static int hle_signal_sema(GuestCtx* c) {
    const u32 id = hle_arg(c, 0);
    const s32 count = (s32)hle_arg(c, 1);
    if (guest_sync_signal(GUEST_WAIT_SEMA, id, count) < 0) {
        c->r[0] = SCE_KERNEL_ERROR_ILLEGAL_ID;
        return 1;
    }
    c->r[0] = 0;
    return 1;
}

static int hle_delete_sema(GuestCtx* c) {
    const u32 id = hle_arg(c, 0);
    if (!guest_sync_exists(GUEST_WAIT_SEMA, id)) {
        c->r[0] = SCE_KERNEL_ERROR_ILLEGAL_ID;
        return 1;
    }
    guest_sync_delete(GUEST_WAIT_SEMA, id);
    c->r[0] = 0;
    return 1;
}

static int hle_open_sema(GuestCtx* c) {
    const char* name = hle_string(c, hle_arg(c, 0));
    c->r[0] = guest_sync_open_by_name(GUEST_WAIT_SEMA, name);
    return 1;
}

static int hle_get_sema_info(GuestCtx* c) {
    const u32 out = hle_arg(c, 1);
    s32 current = 0, max = 0;
    u32 waiters = 0;
    if (out == 0 || guest_sync_info(GUEST_WAIT_SEMA, hle_arg(c, 0), &current, &max,
                                    &waiters) != 0) {
        c->r[0] = SCE_KERNEL_ERROR_ILLEGAL_ID;
        return 1;
    }
    GuestSemaInfo info;
    memset(&info, 0, sizeof info);
    info.size = (u32)sizeof info;
    info.sema_id = hle_arg(c, 0);
    info.init_count = max;
    info.current_count = current;
    info.max_count = max;
    info.num_wait_threads = waiters;
    memcpy(c->mem + out, &info, sizeof info);
    c->r[0] = 0;
    return 1;
}

/* ---- lightweight mutexes and condition variables, keyed by their work area ---- */

static int hle_create_lwmutex(GuestCtx* c) {
    const u32 work = hle_arg(c, 0);
    const char* name = hle_string(c, hle_arg(c, 1));
    const s32 initial = (s32)hle_arg(c, 3);
    /* The kernel writes the object's id into the first word of the work area, and that is
     * what every later call passes back; keeping it as the key means there is no translation
     * between the guest's handle and this runtime's. */
    const u32 key = (work != 0) ? work : hle_alloc(c, 32);
    if (guest_sync_create(GUEST_WAIT_LWMUTEX, key, name, initial, 1) == 0) {
        c->r[0] = SCE_KERNEL_ERROR_NO_MEMORY;
        return 1;
    }
    u32 id = key;
    memcpy(c->mem + key, &id, sizeof id);
    c->r[0] = 0;
    return 1;
}

static int hle_lock_lwmutex(GuestCtx* c) {
    const u32 key = hle_arg(c, 0);
    const s32 count = (s32)hle_arg(c, 1);
    const int result = guest_sync_wait(GUEST_WAIT_LWMUTEX, key, count == 0 ? 1 : count,
                                      hle_timeout_us(c, 2));
    if (result == -1) {
        c->r[0] = SCE_KERNEL_ERROR_ILLEGAL_ID;
    } else {
        c->r[0] = (u32)result;
    }
    return 1;
}

static int hle_try_lock_lwmutex(GuestCtx* c) {
    const u32 key = hle_arg(c, 0);
    const int result = guest_sync_try_lock(GUEST_WAIT_LWMUTEX, key,
                                          (s32)hle_arg(c, 1));
    if (result == -1) {
        c->r[0] = SCE_KERNEL_ERROR_ILLEGAL_ID;
    } else {
        c->r[0] = (u32)result;
    }
    return 1;
}

static int hle_unlock_lwmutex(GuestCtx* c) {
    const u32 key = hle_arg(c, 0);
    const s32 count = (s32)hle_arg(c, 1);
    if (guest_sync_signal(GUEST_WAIT_LWMUTEX, key, count == 0 ? 1 : count) < 0) {
        c->r[0] = SCE_KERNEL_ERROR_ILLEGAL_ID;
        return 1;
    }
    c->r[0] = 0;
    return 1;
}

static int hle_delete_lwmutex(GuestCtx* c) {
    guest_sync_delete(GUEST_WAIT_LWMUTEX, hle_arg(c, 0));
    c->r[0] = 0;
    return 1;
}

static int hle_create_lwcond(GuestCtx* c) {
    const u32 work = hle_arg(c, 0);
    const char* name = hle_string(c, hle_arg(c, 1));
    const u32 mutex_key = hle_arg(c, 3);
    const u32 key = (work != 0) ? work : hle_alloc(c, 32);
    if (guest_sync_create_partner(GUEST_WAIT_LWCOND, key, name, mutex_key) == 0) {
        c->r[0] = SCE_KERNEL_ERROR_NO_MEMORY;
        return 1;
    }
    u32 id = key;
    memcpy(c->mem + key, &id, sizeof id);
    c->r[0] = 0;
    return 1;
}

static int hle_wait_lwcond(GuestCtx* c) {
    const u32 key = hle_arg(c, 0);
    const int result = guest_sync_wait(GUEST_WAIT_LWCOND, key, 0, hle_timeout_us(c, 1));
    if (result == -1) {
        c->r[0] = SCE_KERNEL_ERROR_ILLEGAL_ID;
    } else {
        c->r[0] = (u32)result;
    }
    return 1;
}

static int hle_signal_lwcond(GuestCtx* c) {
    if (guest_sync_signal(GUEST_WAIT_LWCOND, hle_arg(c, 0), 1) < 0) {
        c->r[0] = SCE_KERNEL_ERROR_ILLEGAL_ID;
        return 1;
    }
    c->r[0] = 0;
    return 1;
}

static int hle_signal_lwcond_all(GuestCtx* c) {
    if (guest_sync_signal_all(GUEST_WAIT_LWCOND, hle_arg(c, 0)) < 0) {
        c->r[0] = SCE_KERNEL_ERROR_ILLEGAL_ID;
        return 1;
    }
    c->r[0] = 0;
    return 1;
}

static int hle_delete_lwcond(GuestCtx* c) {
    guest_sync_delete(GUEST_WAIT_LWCOND, hle_arg(c, 0));
    c->r[0] = 0;
    return 1;
}

/* ---- heavyweight mutexes and condition variables, keyed by an id ---- */

/* `W2048_TRACE_SYNC=1`: every heavyweight mutex/cond create, lock, unlock and wait, with the
 * caller's link register. A deadlock is a sequence of these and nothing else names it: a lock whose
 * depth grew twice and was released once looks exactly like a lock that was never released. */
static int sync_trace_state = -1;
static int sync_trace(void) {
    if (sync_trace_state < 0) {
        const char* value = getenv("W2048_TRACE_SYNC");
        sync_trace_state = (value != NULL && value[0] != '\0' && value[0] != '0') ? 1 : 0;
    }
    return sync_trace_state;
}

static void sync_trace_line(const char* what, u32 id, u32 value, u32 site) {
    if (sync_trace()) {
        fprintf(stderr, "sync: %s id 0x%08x value %u from 0x%08x\n", what, id, value, site);
    }
}

static int hle_create_mutex(GuestCtx* c) {
    const char* name = hle_string(c, hle_arg(c, 0));
    const s32 initial = (s32)hle_arg(c, 2);
    const u32 id = guest_sync_create(GUEST_WAIT_MUTEX, 0, name, initial, 1);
    sync_trace_line("create mutex", id, (u32)initial, c->r[14]);
    c->r[0] = (id != 0) ? id : SCE_KERNEL_ERROR_NO_MEMORY;
    return 1;
}

static int hle_lock_mutex(GuestCtx* c) {
    const s32 count = (s32)hle_arg(c, 1);
    const int result = guest_sync_wait(GUEST_WAIT_MUTEX, hle_arg(c, 0), count == 0 ? 1 : count,
                                      hle_timeout_us(c, 2));
    if (result < 0) {
        c->r[0] = SCE_KERNEL_ERROR_ILLEGAL_ID;
    } else if (result == 0) {
        guest_sync_note_owner_site(GUEST_WAIT_MUTEX, hle_arg(c, 0), c->r[14]);
        sync_trace_line("lock mutex", hle_arg(c, 0), (u32)count, c->r[14]);
        c->r[0] = 0;
    }
    return 1;
}

static int hle_unlock_mutex(GuestCtx* c) {
    sync_trace_line("unlock mutex", hle_arg(c, 0),
                    (s32)hle_arg(c, 1) == 0 ? 1 : (u32)(s32)hle_arg(c, 1), c->r[14]);
    if (guest_sync_signal(GUEST_WAIT_MUTEX, hle_arg(c, 0),
                          (s32)hle_arg(c, 1) == 0 ? 1 : (s32)hle_arg(c, 1)) < 0) {
        c->r[0] = SCE_KERNEL_ERROR_ILLEGAL_ID;
        return 1;
    }
    c->r[0] = 0;
    return 1;
}

static int hle_close_mutex(GuestCtx* c) {
    guest_sync_delete(GUEST_WAIT_MUTEX, hle_arg(c, 0));
    c->r[0] = 0;
    return 1;
}

static int hle_create_cond(GuestCtx* c) {
    const char* name = hle_string(c, hle_arg(c, 0));
    const u32 id = guest_sync_create_cond(0, name, hle_arg(c, 2));
    sync_trace_line("create cond", id, hle_arg(c, 2), c->r[14]);
    c->r[0] = (id != 0) ? id : SCE_KERNEL_ERROR_NO_MEMORY;
    return 1;
}

static int hle_wait_cond(GuestCtx* c) {
    sync_trace_line("wait cond", hle_arg(c, 0), hle_timeout_us(c, 1), c->r[14]);
    const int result = guest_sync_wait(GUEST_WAIT_COND, hle_arg(c, 0), 1, hle_timeout_us(c, 1));
    if (result == -1) {
        c->r[0] = SCE_KERNEL_ERROR_ILLEGAL_ID;
    } else if (result == 0) {
        c->r[0] = 0;
    }
    return 1;
}

static int hle_signal_cond(GuestCtx* c) {
    sync_trace_line("signal cond", hle_arg(c, 0), 1, c->r[14]);
    if (guest_sync_signal(GUEST_WAIT_COND, hle_arg(c, 0), 1) < 0) {
        c->r[0] = SCE_KERNEL_ERROR_ILLEGAL_ID;
        return 1;
    }
    c->r[0] = 0;
    return 1;
}

static int hle_signal_cond_all(GuestCtx* c) {
    if (guest_sync_signal_all(GUEST_WAIT_COND, hle_arg(c, 0)) < 0) {
        c->r[0] = SCE_KERNEL_ERROR_ILLEGAL_ID;
        return 1;
    }
    c->r[0] = 0;
    return 1;
}

static int hle_delete_cond(GuestCtx* c) {
    guest_sync_delete(GUEST_WAIT_COND, hle_arg(c, 0));
    c->r[0] = 0;
    return 1;
}

/* ---- event flags: created by the game, and not yet waited on ---- */

static int hle_create_event_flag(GuestCtx* c) {
    const char* name = hle_string(c, hle_arg(c, 0));
    const s32 bits = (s32)hle_arg(c, 2);
    const u32 id = guest_sync_create(GUEST_WAIT_EVENTFLAG, 0, name, bits, 0x7FFFFFFF);
    c->r[0] = (id != 0) ? id : SCE_KERNEL_ERROR_NO_MEMORY;
    return 1;
}

static int hle_set_event_flag(GuestCtx* c) {
    if (guest_sync_set_bits(GUEST_WAIT_EVENTFLAG, hle_arg(c, 0), hle_arg(c, 1), 1) < 0) {
        c->r[0] = SCE_KERNEL_ERROR_ILLEGAL_ID;
        return 1;
    }
    c->r[0] = 0;
    return 1;
}

static int hle_clear_event_flag(GuestCtx* c) {
    if (guest_sync_set_bits(GUEST_WAIT_EVENTFLAG, hle_arg(c, 0), hle_arg(c, 1), 0) < 0) {
        c->r[0] = SCE_KERNEL_ERROR_ILLEGAL_ID;
        return 1;
    }
    c->r[0] = 0;
    return 1;
}

static int hle_delete_event_flag(GuestCtx* c) {
    guest_sync_delete(GUEST_WAIT_EVENTFLAG, hle_arg(c, 0));
    c->r[0] = 0;
    return 1;
}

/* ---- display ---- */

/* Nothing is drawn yet, so presenting means: remember the buffer the game handed over and
 * count the vblank that the mode asks for. That is enough for the engine's pacing loop to
 * advance, and it is the seam a real presenter (or the GXM layer) plugs into later. */
static int hle_display_set_frame_buf(GuestCtx* c) {
    const u32 address = hle_arg(c, 0);
    if (address == 0) {
        c->r[0] = 0x80290002u;          /* SCE_DISPLAY_ERROR_INVALID_VALUE */
        return 1;
    }
    u32 base = 0;
    memcpy(&base, c->mem + address + 4, sizeof base);
    framebuf_base = base;
    framebuf_sets++;
    /* The API schedules the update and returns: the wait is sceDisplayWaitSetFrameBuf's job
     * (Vita3K's _sceDisplaySetFrameBuf does the same). */
    framebuf_set_vblank = guest_vblank_count();
    c->r[0] = 0;
    return 1;
}

static int hle_display_get_vcount(GuestCtx* c) {
    guest_time_note_poll(c->r[14]);     /* the display callback's mode-1 spin reads this */
    c->r[0] = guest_vblank_count();
    return 1;
}

static int hle_display_wait_set_frame_buf(GuestCtx* c) {
    /* "Since last update of framebuffer" (psp2/display.h): the target is the vblank after
     * the SetFrameBuf, not one from now, so work done between the two does not add a tick. */
    guest_vblank_wait_until(framebuf_set_vblank + 1);
    c->r[0] = 0;
    return 1;
}

/* ---- the clock the pacing loop measures with ---- */

/* Each of these is a clock read the guest may spin on, so each one tells the runtime who asked
 * and from where before it answers: a thread that repeats one read from one site with no work in
 * between is waiting for a moment, and `guest_time_note_poll` grants it (thread.c). Reading the
 * time *after* the note is what lets the poll that trips the threshold see the granted time
 * rather than the time before it. */
static int hle_get_process_time_wide(GuestCtx* c) {
    guest_time_note_poll(c->r[14]);
    hle_set_result64(c, guest_time_us());
    return 1;
}

static int hle_get_process_time_low(GuestCtx* c) {
    guest_time_note_poll(c->r[14]);
    c->r[0] = (u32)guest_time_us();
    return 1;
}

static int hle_get_process_time(GuestCtx* c) {
    guest_time_note_poll(c->r[14]);
    const u64 now = guest_time_us();
    memcpy(c->mem + hle_arg(c, 0), &now, sizeof now);
    c->r[0] = 0;
    return 1;
}

/* `time_t time(time_t *)`: seconds since the epoch, from the runtime's own epoch so a run and its
 * repeat read the same second. The guest stores this next to its saves and its file times. */
static int hle_time(GuestCtx* c) {
    const u32 seconds = (u32)(guest_time_us() / 1000000u);
    const u32 out = hle_arg(c, 0);
    if (out != 0) {
        memcpy(c->mem + out, &seconds, sizeof seconds);
    }
    c->r[0] = seconds;
    return 1;
}

/* `struct tm* gmtime(const time_t*)` / `localtime`: task-67 (the RT library's log timestamps call localtime
 * on the main thread; unmapped it answered -1 and the guest dereferenced it). The guest's time_t is
 * 64-bit newlib, but `hle_time` above stores and returns 32 bits, so the low 32 bits (signed) are read.
 * The console has no time zone here, so both are UTC: the result depends only on the argument, which
 * keeps --deterministic runs repeatable. The static struct tm (9 x int32, SDK time.h order) lives in
 * the calling thread's TLS block near the top, next to net.c's errno word (inside the reserved zone),
 * written with a user-space store. NULL or a failed conversion answers 0. */
static int hle_gmtime(GuestCtx* c) {
    const u32 in = hle_arg(c, 0);
    c->r[0] = 0;
    if (in == 0 || (u64)in + 4 > GUEST_MEMORY_SIZE) return 1;
    int32_t secs;
    memcpy(&secs, c->mem + in, sizeof secs);
    const time_t wall = (time_t)secs;
    struct tm t;
    if (gmtime_r(&wall, &t) == NULL) return 1;
    const int32_t out[9] = {t.tm_sec, t.tm_min, t.tm_hour, t.tm_mday, t.tm_mon, t.tm_year, t.tm_wday, t.tm_yday, 0};
    const u32 dst = net_errno_addr(c) - 48;
    memcpy(c->mem + dst, out, sizeof out);
    c->r[0] = dst;
    return 1;
}

/* Pad reads, counted for the run summary and the `W2048_TRACE_PAD` trace (the reader is in the
 * SceCtrl section far below; the summary is here). */
static u64 ctrl_reads;
static u32 ctrl_nonzero_reads;

u64 hle_get_ctrl_reads(void) { return ctrl_reads; }

/* See hle.h: the guest's link register for the import call being answered. */
static _Thread_local u32 caller_lr;   /* per host thread: each runner notes its own caller before an HLE call (D71) */

u32 hle_caller_lr(void) { return caller_lr; }

void hle_note_caller_lr(u32 lr) { caller_lr = lr; }

/* Flight-log readers: current lag, the maximum since the last call (reset on read), late loud calls so far,
 * and the longest streak of them. */
s64 hle_audio_out_lag_us(void) { return audio_out_lag_us; }
s64 hle_audio_out_lag_max_take(void) { const s64 m = audio_out_lag_max_us; audio_out_lag_max_us = 0; return m; }
u64 hle_audio_out_underruns(void) { return audio_out_underruns; }
u64 hle_audio_out_behind(u64* run_max) {
    if (run_max != NULL) { *run_max = audio_out_behind_run_max; }
    return audio_out_behind;
}

void hle_audio_out_stats(u64* buffers, u64* bytes, u64* non_silent, s32* peak) {
    if (buffers != NULL) { *buffers = audio_out_buffers; }
    if (bytes != NULL) { *bytes = audio_out_bytes; }
    if (non_silent != NULL) { *non_silent = audio_out_non_silent; }
    if (peak != NULL) { *peak = audio_out_peak; }
}

void hle_report_state(FILE* out) {
    fprintf(out, "guest heap      : %u bytes in use, %u peak\n", heap_used(), heap_peak());
    if (audio_out_opens != 0) {
        u32 port_count = 0;
        u32 main_length = 0, main_frequency = 0, main_channels = 0;
        for (u32 index = 0; index < AUDIO_OUT_MAX_PORTS; index++) {
            if (!audio_out_ports[index].open) {
                continue;
            }
            if (port_count == 0) {              /* the first open port is the device's format */
                main_length = audio_out_ports[index].length;
                main_frequency = audio_out_ports[index].frequency;
                main_channels = audio_out_ports[index].channels;
            }
            port_count++;
        }
        fprintf(out, "audio out       : %u port%s, %llu buffers (%llu bytes), %llu non-silent, "
                     "peak %d", port_count, port_count == 1 ? "" : "s",
                (unsigned long long)audio_out_buffers, (unsigned long long)audio_out_bytes,
                (unsigned long long)audio_out_non_silent, audio_out_peak);
        if (port_count != 0) {
            fprintf(out, ", %u Hz %uch granularity %u", main_frequency, main_channels,
                    main_length);
        }
        fprintf(out, "\n");
        audio_device_report(out);
        ngs_report(out);
    }
    video_report(out);
    audiodec_report(out);
    if (audio_out_opens != 0) {
        /* Close the device at the end of the run so the last buffers are not dropped on exit; a
         * backend's close drains what it holds. Nothing reads the guest afterwards. */
        audio_device_close();
    }
    if (framebuf_sets != 0) {
        fprintf(out, "display         : %u frame buffers presented, last 0x%08x\n",
                framebuf_sets, framebuf_base);
    }
    fprintf(out, "vblanks         : %u\n", guest_vblank_count());
    if (ctrl_reads != 0) {
        fprintf(out, "pad             : %llu reads, %u with a button down\n",
                (unsigned long long)ctrl_reads, ctrl_nonzero_reads);
    }
    {
        u64 polls = 0, grants = 0, granted_us = 0;
        guest_time_spin_stats(&polls, &grants, &granted_us);
        fprintf(out, "spin grants     : %llu grants (%llu polls in a streak), %.3f ms of "
                     "virtual time granted\n", (unsigned long long)grants,
                (unsigned long long)polls, (double)granted_us / 1000.0);
    }
}

/* ------------------------------------------------------------------------ libm */

/* The guest's maths calls become the host's: these are the same IEEE-754 operations, and a
 * host libm is at least as accurate as the console's. The float and double variants are
 * separate entry points on the guest side and stay separate here - computing a float result
 * as a truncated double is a different (and slightly wrong) answer. */
/* The floating-point variants take their arguments from the VFP registers and return there too
 * (hard-float): `sinf(x)` arrives in s0, not r0, and the caller reads the answer from s0. Reading
 * r0 got whatever integer the caller had left in it - traced: `tanf` was called with 0.567232 and
 * the layer computed `tanf(-5.07e-38)`. A double occupies d0/d1, which are the same slot numbers. */
#define HLE_MATH1(name, host, type)                                          \
    static int hle_##name(GuestCtx* c) {                                     \
        type argument;                                                       \
        if (sizeof(type) == 4) {                                             \
            const u32 single = hle_farg(c, 0);                               \
            memcpy(&argument, &single, 4);                                   \
        } else {                                                             \
            const u64 wide = (u64)ir_get_vector(c, 32);                      \
            memcpy(&argument, &wide, 8);                                     \
        }                                                                    \
        const type result = host(argument);                                  \
        if (sizeof(type) == 4) {                                             \
            u32 single;                                                      \
            memcpy(&single, &result, 4);                                     \
            ir_set_vector(c, 0, (u128)single);                               \
        } else {                                                             \
            u64 wide;                                                        \
            memcpy(&wide, &result, 8);                                       \
            ir_set_vector(c, 32, (u128)wide);                                \
        }                                                                    \
        if (ENV_FLAG("W2048_TRACE_MATH")) {                            \
            float from_integers, from_vfp;                                   \
            const u32 integer = c->r[0], single = hle_farg(c, 0);            \
            memcpy(&from_integers, &integer, 4);                             \
            memcpy(&from_vfp, &single, 4);                                   \
            fprintf(stderr, "hle: %s r0=%.6g s0=%.6g\n", #name, from_integers, from_vfp); \
        }                                                                    \
        return 1;                                                            \
    }
#define HLE_MATH2(name, host, type)                                          \
    static int hle_##name(GuestCtx* c) {                                     \
        type first, second;                                                  \
        if (sizeof(type) == 4) {                                             \
            const u32 a = hle_farg(c, 0), b = hle_farg(c, 1);                \
            memcpy(&first, &a, 4);                                           \
            memcpy(&second, &b, 4);                                          \
        } else {                                                             \
            const u64 a = (u64)ir_get_vector(c, 32);                         \
            const u64 b = (u64)ir_get_vector(c, 33);                         \
            memcpy(&first, &a, 8);                                           \
            memcpy(&second, &b, 8);                                          \
        }                                                                    \
        const type result = host(first, second);                             \
        if (sizeof(type) == 4) {                                             \
            u32 single;                                                      \
            memcpy(&single, &result, 4);                                     \
            ir_set_vector(c, 0, (u128)single);                               \
        } else {                                                             \
            u64 wide;                                                        \
            memcpy(&wide, &result, 8);                                       \
            ir_set_vector(c, 32, (u128)wide);                                \
        }                                                                    \
        return 1;                                                            \
    }

HLE_MATH1(sinf, sinf, float)
HLE_MATH1(cosf, cosf, float)
HLE_MATH1(tanf, tanf, float)
HLE_MATH1(asinf, asinf, float)
HLE_MATH1(acosf, acosf, float)
HLE_MATH1(atanf, atanf, float)
HLE_MATH1(sqrtf, sqrtf, float)
HLE_MATH1(fabsf, fabsf, float)
HLE_MATH1(floorf, floorf, float)
HLE_MATH1(ceilf, ceilf, float)
HLE_MATH1(expf, expf, float)
HLE_MATH1(logf, logf, float)
HLE_MATH1(log10f, log10f, float)
HLE_MATH1(truncf, truncf, float)
HLE_MATH2(atan2f, atan2f, float)
HLE_MATH2(powf, powf, float)
HLE_MATH2(pow, pow, double)
HLE_MATH2(fmodf, fmodf, float)
/* `ldexpf(float x, int exp)` is not HLE_MATH2: the exponent arrives in **r0**, an integer register,
 * while the mantissa comes in s0 and the answer goes back in s0 (AAPCS hard-float). Reading both from
 * the VFP file - which is what HLE_MATH2 does - would compute `ldexpf(x, <whatever s1 held>)`. */
static int hle_ldexpf(GuestCtx* c) {
    const u32 mantissa = hle_farg(c, 0);
    float value;
    memcpy(&value, &mantissa, 4);
    const float result = ldexpf(value, (int)c->r[0]);
    u32 single;
    memcpy(&single, &result, 4);
    ir_set_vector(c, 0, (u128)single);
    return 1;
}

/* `modff(float x, float *intpart)`: the value in s0, the out-pointer in r0, and the fractional part
 * returned in s0. The integral part is written as a float to the guest address, after the same bounds
 * check the other out-parameter handlers make. */
static int hle_modff(GuestCtx* c) {
    const u32 input = hle_farg(c, 0);
    float value;
    memcpy(&value, &input, 4);
    float integral = 0.0f;
    const float fraction = modff(value, &integral);
    const u32 out = c->r[0];
    if (out != 0 && (u64)out + sizeof integral <= GUEST_MEMORY_SIZE) {
        memcpy(c->mem + out, &integral, sizeof integral);
    }
    u32 single;
    memcpy(&single, &fraction, 4);
    ir_set_vector(c, 0, (u128)single);
    return 1;
}

HLE_MATH1(sin, sin, double)
HLE_MATH1(cos, cos, double)
HLE_MATH1(sqrt, sqrt, double)
HLE_MATH1(fabs, fabs, double)
HLE_MATH1(floor, floor, double)

/* The "fast" variants are Sony's approximations of the same functions (a shorter power
 * series, a smaller table). The exact value is the right answer to give here: it is what the
 * approximation is an approximation *of*, and a caller cannot tell the difference except by
 * being more wrong.
 *
 * Their **tag** is not an approximation hint, though: it selects the function. The SDK's own
 * macros are `logf(x) -> _FLog(x, 0)`, `log10f(x) -> _FLog(x, 1)`, `log2f(x) -> _FLog(x, -1)`
 * (math.h), and the same three tags for `_Log`. This binary calls `_FLog` with r0 = 1 from the
 * audio path's gain helper (`movs r0, #1; blx _FLog` in FUN_81357f84, whose result is then
 * multiplied by 20.0) - a decibel curve, where a natural logarithm is 2.303x too large. `_Log`
 * is called with r0 = 0, and its result is the next `pow`'s argument. */
static int hle__FLog(GuestCtx* c) {
    const u32 input = hle_farg(c, 0);
    float argument;
    memcpy(&argument, &input, 4);
    const int tag = (int)c->r[0];
    const float result = (tag == 1) ? log10f(argument)
                       : (tag == -1) ? log2f(argument)
                       : logf(argument);
    u32 single;
    memcpy(&single, &result, 4);
    ir_set_vector(c, 0, (u128)single);
    if (ENV_FLAG("W2048_TRACE_MATH")) {
        fprintf(stderr, "hle: _FLog tag=%d s0=%.6g -> %.6g\n", tag, (double)argument,
                (double)result);
    }
    return 1;
}

/* `double _Log(double x, int tag)`: the same tag table as `_FLog`, with the value in d0 and the
 * answer returned in d0. */
static int hle__Log(GuestCtx* c) {
    const u64 input = (u64)ir_get_vector(c, 32);
    double argument;
    memcpy(&argument, &input, 8);
    const int tag = (int)c->r[0];
    const double result = (tag == 1) ? log10(argument)
                        : (tag == -1) ? log2(argument)
                        : log(argument);
    u64 wide;
    memcpy(&wide, &result, 8);
    ir_set_vector(c, 32, (u128)wide);
    if (ENV_FLAG("W2048_TRACE_MATH")) {
        fprintf(stderr, "hle: _Log tag=%d d0=%.10g -> %.10g\n", tag, argument, result);
    }
    return 1;
}

/* `_FSin` is not `sinf`: the guest passes a **tag** in r0 and the tag selects the function.
 * Vita3K's `_FSinx(a, tag, c)` - the documented member of the same family - is
 * `tag == 1 ? cosf(a) : sinf(a)`, and this binary's calls have exactly that shape: 342 call sites,
 * 329 of which store r0 = 0 (184) or r0 = 1 (145) in the block that calls, and the game imports no
 * `_FSinx`, no `cosf` and no `_FCos` at all. With the tag ignored the frontend's boot ring -
 * 32 segments of pi/16, inner radius 1.5, outer 2.15 - came out as `(R sin t, C + R sin t)`, every
 * vertex on one line, which is ANOM-026. A caller that leaves a tag other than 1 in r0 (an
 * `it`-guarded path skipping the store) gets `sinf`, which is the old answer.
 * The result is returned in s0, like every other hard-float one-argument member of the family. */
static int hle__FSin(GuestCtx* c) {
    const u32 input = hle_farg(c, 0);
    float argument;
    memcpy(&argument, &input, 4);
    const int tag = (int)c->r[0];
    const float result = (tag == 1) ? cosf(argument) : sinf(argument);
    u32 single;
    memcpy(&single, &result, 4);
    ir_set_vector(c, 0, (u128)single);
    if (ENV_FLAG("W2048_TRACE_MATH")) {
        fprintf(stderr, "hle: _FSin tag=%d s0=%.6g -> %.6g\n", tag, (double)argument,
                (double)result);
    }
    return 1;
}

/* `_FDtest` is the float classifier of the fdlibm lineage the library descends from, and the SDK
 * gives both halves of its contract. `fpclassify(f)` in math.h is literally `_FDtest(&f)` - the
 * argument is a **pointer**, not a value - and the answer is the fpclassify code the same header
 * defines: FP_NAN = _NANCODE (2), FP_INFINITE = _INFCODE (1), FP_NORMAL = _FINITE (-1),
 * FP_SUBNORMAL = _DENORM (-2), FP_ZERO (0). (ymath.h has the numbers; the old handler carried a
 * guess at the fdlibm convention instead - NaN as 1, +Inf as 2 - which disagreed with the header.)
 * This binary's only caller, FUN_812e7e90, stores each lane of a vector to its own stack slot,
 * passes that address and compares the answer against 2, so both halves are observable there. */
static int hle__FDtest(GuestCtx* c) {
    const u32 address = c->r[0];
    if (!hle_span(c, "_FDtest", address, (u32)sizeof(float))) {
        return 1;                    /* the trap names the bad pointer */
    }
    float value;
    memcpy(&value, c->mem + address, sizeof value);
    int code;
    switch (fpclassify(value)) {
    case FP_NAN:       code = 2; break;      /* _NANCODE */
    case FP_INFINITE:  code = 1; break;      /* _INFCODE, either sign */
    case FP_SUBNORMAL: code = -2; break;     /* _DENORM */
    case FP_ZERO:      code = 0; break;
    default:           code = -1; break;     /* _FINITE: normal and non-zero */
    }
    c->r[0] = (u32)(s32)code;
    if (ENV_FLAG("W2048_TRACE_MATH")) {
        fprintf(stderr, "hle: _FDtest *0x%08x = %.6g -> %d\n", address, (double)value, code);
    }
    return 1;
}

#undef HLE_MATH1
#undef HLE_MATH2

static int hle_gxm_texture_u_addr_mode_safe(GuestCtx* c) {
    c->r[0] = gxm_texture_set_u_addr_mode_safe(hle_arg(c, 0), hle_arg(c, 1));
    return 1;
}

static int hle_gxm_texture_v_addr_mode_safe(GuestCtx* c) {
    c->r[0] = gxm_texture_set_v_addr_mode_safe(hle_arg(c, 0), hle_arg(c, 1));
    return 1;
}

/* ------------------------------------------------------------- common dialog */

/* The common-dialog subsystem drives the system's own dialogs (the on-screen keyboard, the
 * save-data browser, the error dialog). The game polls it once a frame. Most dialogs are still
 * stateless here ("nothing is running"). The IME dialog (the ad-hoc "create game" room name,
 * task-68) auto-accepts: Init (SceImeDialogParam, SDK ime_dialog.h: dialogMode @0x20, title
 * @0x28, maxTextLength @0x2C, initialText @0x30, inputTextBuffer @0x34) becomes RUNNING, the
 * next GetStatus is FINISHED and writes the result text to inputTextBuffer, GetResult reports
 * result 0 / button ENTER, Term resets. Contract from Vita3K SceCommonDialog.cpp. The text is the
 * guest's initialText, or `W2048_IME_TEXT` (UTF-8) when set. A real keyboard is future work.
 * `W2048_TRACE_DIALOG=1` logs Init and the returned text. The NetCheck dialog (netctl.dialog_active)
 * and this one share one slot, as in Vita3K: Init of either returns BUSY while the other is open. */
#define SCE_COMMON_DIALOG_STATUS_NONE 0u
#define SCE_IME_DIALOG_BUTTON_ENTER 2

static struct { int active; u32 status; u32 out_buf; u32 max_len; u16 text[1025]; u32 text_len; } ime_dialog;

/* Copy a NUL-terminated UTF-16 string out of guest memory, at most `max` code units, into dst. */
static u32 ime_read_utf16(GuestCtx* c, u32 src, u16* dst, u32 max) {
    u32 n = 0;
    if (src == 0) return 0;
    while (n < max && (u64)src + 2u * (n + 1) <= GUEST_MEMORY_SIZE) {
        u16 ch;
        memcpy(&ch, c->mem + src + 2u * n, 2);
        if (ch == 0) break;
        dst[n++] = ch;
    }
    return n;
}

/* UTF-8 -> UTF-16 (invalid bytes are skipped), at most `max` code units. */
static u32 ime_utf8_to_utf16(const char* in, u16* dst, u32 max) {
    u32 n = 0;
    const unsigned char* p = (const unsigned char*)in;
    while (*p && n < max) {
        u32 cp, len;
        if (*p < 0x80) { cp = *p; len = 1; }
        else if ((*p & 0xE0) == 0xC0) { cp = *p & 0x1F; len = 2; }
        else if ((*p & 0xF0) == 0xE0) { cp = *p & 0x0F; len = 3; }
        else if ((*p & 0xF8) == 0xF0) { cp = *p & 0x07; len = 4; }
        else { p++; continue; }
        u32 i = 1;
        for (; i < len && (p[i] & 0xC0) == 0x80; i++) cp = (cp << 6) | (p[i] & 0x3F);
        if (i < len) { p += i; continue; }
        p += len;
        if (cp >= 0x10000u) {
            if (n + 2 > max) break;
            cp -= 0x10000u;
            dst[n++] = (u16)(0xD800u + (cp >> 10));
            dst[n++] = (u16)(0xDC00u + (cp & 0x3FF));
        } else {
            dst[n++] = (u16)cp;
        }
    }
    return n;
}

static int ime_dialog_is_active(void) { return ime_dialog.active; }

static int hle_ime_dialog_init(GuestCtx* c) {
    const u32 param = hle_arg(c, 0);
    if (param == 0 || !hle_span(c, "sceImeDialogInit", param, 0xA8)) {
        c->r[0] = 0x80020402u; /* COMMON_DIALOG_ERROR_ARG_NULL */
        return 1;
    }
    if (ime_dialog.active || netctl.dialog_active) { c->r[0] = 0x80020401u; return 1; }
    u32 title, maxlen, init, outbuf;
    memcpy(&title, c->mem + param + 0x28, 4);
    memcpy(&maxlen, c->mem + param + 0x2C, 4);
    memcpy(&init, c->mem + param + 0x30, 4);
    memcpy(&outbuf, c->mem + param + 0x34, 4);
    if (maxlen > 1024) maxlen = 1024;
    u16 initial[1025];
    const u32 init_len = ime_read_utf16(c, init, initial, maxlen);
    const char* env = getenv("W2048_IME_TEXT");
    if (env && *env) ime_dialog.text_len = ime_utf8_to_utf16(env, ime_dialog.text, maxlen);
    else { memcpy(ime_dialog.text, initial, init_len * 2); ime_dialog.text_len = init_len; }
    ime_dialog.active = 1;
    ime_dialog.status = 1; /* RUNNING */
    ime_dialog.out_buf = outbuf;
    ime_dialog.max_len = maxlen;
    if (ENV_FLAG("W2048_TRACE_DIALOG") || ENV_FLAG("W2048_TRACE_NET")) {
        u16 t[65];
        const u32 tn = ime_read_utf16(c, title, t, 64);
        fprintf(stderr, "[dialog] sceImeDialogInit title=\"");
        for (u32 i = 0; i < tn; i++) fputc(t[i] < 0x80 ? t[i] : '?', stderr);
        fprintf(stderr, "\" initial=\"");
        for (u32 i = 0; i < init_len; i++) fputc(initial[i] < 0x80 ? initial[i] : '?', stderr);
        fprintf(stderr, "\" max=%u out=0x%08x lr=0x%08x\n", maxlen, outbuf, c->r[14]);
    }
    c->r[0] = 0;
    return 1;
}

static int hle_ime_dialog_get_status(GuestCtx* c) {
    if (!ime_dialog.active) { c->r[0] = SCE_COMMON_DIALOG_STATUS_NONE; return 1; }
    if (ime_dialog.status == 1) {
        ime_dialog.status = 2; /* FINISHED: the text goes to the guest's buffer by a user-space store */
        const u32 n = ime_dialog.text_len;
        if (ime_dialog.out_buf != 0 && (u64)ime_dialog.out_buf + 2u * (n + 1) <= GUEST_MEMORY_SIZE) {
            u16 stage[1026];
            memcpy(stage, ime_dialog.text, n * 2);
            stage[n] = 0;
            memcpy(c->mem + ime_dialog.out_buf, stage, 2u * (n + 1));
        }
        if (ENV_FLAG("W2048_TRACE_DIALOG") || ENV_FLAG("W2048_TRACE_NET")) {
            fprintf(stderr, "[dialog] sceImeDialogGetStatus -> FINISHED, text=\"");
            for (u32 i = 0; i < n; i++) fputc(ime_dialog.text[i] < 0x80 ? ime_dialog.text[i] : '?', stderr);
            fprintf(stderr, "\"\n");
        }
    }
    c->r[0] = ime_dialog.status;
    return 1;
}

static int hle_ime_dialog_get_result(GuestCtx* c) {
    const u32 out = hle_arg(c, 0);
    if (!ime_dialog.active) { c->r[0] = 0x80020411u; return 1; }
    if (ime_dialog.status != 2) { c->r[0] = 0x80020410u; return 1; }
    if (out != 0 && hle_span(c, "sceImeDialogGetResult", out, 0x24)) {
        u8 res[0x24] = {0};
        const s32 button = SCE_IME_DIALOG_BUTTON_ENTER;
        memcpy(res + 4, &button, 4);
        memcpy(c->mem + out, res, sizeof res);
    }
    c->r[0] = 0;
    return 1;
}

static int hle_ime_dialog_term(GuestCtx* c) {
    if (!ime_dialog.active) { c->r[0] = 0x80020411u; return 1; }
    if (ime_dialog.status != 2) { c->r[0] = 0x80020410u; return 1; }
    memset(&ime_dialog, 0, sizeof ime_dialog);
    c->r[0] = 0;
    return 1;
}

static int hle_dialog_status_none(GuestCtx* c) {
    c->r[0] = SCE_COMMON_DIALOG_STATUS_NONE;
    return 1;
}

/* ----------------------------------------------------------------------- fios */

/* File I/O. Each of these is a thin translation of the API's shape: the arguments are read
 * through the guest's ABI (note that a SceFiosBuffer is passed *by value* in two registers, so
 * sceFiosArchiveMountSync's later arguments are two words further along the stack than they
 * look), the work is done by fios.c, and the result goes back in r0 - as a 64-bit value where
 * the API's type is 64-bit. */
static int hle_fios_initialize(GuestCtx* c) { c->r[0] = 0; return 1; }

/* `int sceFiosFHOpenSync(pAttr, pOutFH, pPath, pOpenParams)` - the API returns a *status*
 * (SCE_FIOS_OK for success), and the file handle comes back through the caller's variable.
 * Returning the handle instead reads as a failure to any caller that checks the status, which
 * is how the game's loader decided it could not resolve the path for every file it had just
 * successfully opened. */
/* `W2048_TRACE_MISS=1` prints the first calls that ask for a path the run does not have, with the
 * guest address that asked; `W2048_TRACE_MISS=<text>` prints only paths containing that text. A run
 * can spend hundreds of thousands of opens on one path (ANOM-015), and the caller is what says which
 * loop it is - the known `stringtable.xml` misses would otherwise fill the list. */
static void trace_miss_call(GuestCtx* c, const char* what, const char* path, int found) {
    static const char* filter = NULL;
    static int printed;
    static char seen[16][128];
    if (filter == NULL) {
        filter = getenv("W2048_TRACE_MISS");
        if (filter == NULL) {
            filter = "";
        }
    }
    if (filter[0] == 0 || found || printed >= 16 || path == NULL) {
        return;
    }
    if (strcmp(filter, "1") != 0 && strstr(path, filter) == NULL) {
        return;
    }
    for (int index = 0; index < printed; index++) {
        if (strcmp(seen[index], path) == 0) {
            return;                    /* one line per distinct path: a retry loop prints once */
        }
    }
    snprintf(seen[printed], sizeof seen[0], "%s", path);
    printed++;
    const GuestThread* const current = guest_thread_current();
    fprintf(stderr, "miss: %s(\"%s\") from 0x%08x thread=%s id=0x%08x entry=0x%08x\n", what, path,
            c->r[14], current != NULL ? current->name : "?",
            current != NULL ? current->id : 0u, current != NULL ? current->entry : 0u);
    /* The caller is often reached through a function pointer, so the stack is where the chain is:
     * print the words that look like return addresses inside the image. */
    const u32 sp = c->r[13];
    int shown = 0;
    for (u32 offset = 0; offset < 96 && shown < 6; offset += 4) {
        if ((u64)sp + offset + 4 > GUEST_MEMORY_SIZE) {
            break;
        }
        u32 word = 0;
        memcpy(&word, c->mem + sp + offset, sizeof word);
        const u32 address = word & ~1u;             /* Thumb return addresses carry the mode bit */
        if (address >= 0x81000000u && address < 0x81519000u) {   /* 01.04 seg 0 ends here */
            fprintf(stderr, "miss:   stack+0x%02x -> 0x%08x\n", offset, address);
            shown++;
        }
    }
}

static int hle_fios_fh_open_sync(GuestCtx* c) {
    const u32 out = hle_arg(c, 1);
    const char* path = hle_string(c, hle_arg(c, 2));
    const u32 params = hle_arg(c, 3);
    u32 flags = FIOS_O_READ;
    if (params != 0) {
        memcpy(&flags, c->mem + params, sizeof flags);      /* SceFiosOpenParams.openFlags */
    }
    const s32 handle = fios_fh_open(path, flags);
    trace_miss_call(c, "sceFiosFHOpenSync", path, handle >= 0);
    if (handle <= 0) {
        if (out != 0) {
            /* An invalid handle rather than whatever the caller's variable happened to hold,
             * because a caller that ignores the status will go on to use it. */
            const s32 invalid = 0;
            memcpy(c->mem + out, &invalid, sizeof invalid);
        }
        c->r[0] = (u32)handle;
        return 1;
    }
    if (out != 0) {
        memcpy(c->mem + out, &handle, sizeof handle);
    }
    c->r[0] = SCE_FIOS_OK;
    return 1;
}

/* The asynchronous open: the work happens now and the operation reports itself done, which the
 * API permits - an operation that has already finished is indistinguishable from a fast one.
 * The handle is written to the caller's variable as well, so a game that reads it after seeing
 * the operation complete gets what it expects. */
static int hle_fios_fh_open(GuestCtx* c) {
    hle_fios_fh_open_sync(c);
    const s32 status = (s32)c->r[0];
    c->r[0] = (u32)fios_op_create(status == (s32)SCE_FIOS_OK ? 1 : 0, 1, status);
    return 1;
}

static int hle_fios_fh_read_sync(GuestCtx* c) {
    const s32 handle = (s32)hle_arg(c, 1);
    const u32 buffer = hle_arg(c, 2);
    const u64 length = hle_arg64(c, 4);
    const s64 got = fios_fh_read(handle, buffer, length, -1);
    hle_set_result64(c, (u64)got);
    return 1;
}

static int hle_fios_fh_read(GuestCtx* c) {
    const s32 handle = (s32)hle_arg(c, 1);
    const u32 buffer = hle_arg(c, 2);
    const u64 length = hle_arg64(c, 4);
    const s64 got = fios_fh_read(handle, buffer, length, -1);
    c->r[0] = (u32)fios_op_create(got, (s64)length, got < 0 ? (s32)got : 0);
    return 1;
}

static int hle_fios_fh_pread_sync(GuestCtx* c) {
    const s32 handle = (s32)hle_arg(c, 1);
    const u32 buffer = hle_arg(c, 2);
    const u64 length = hle_arg64(c, 4);
    const s64 offset = (s64)hle_arg64(c, 6);
    hle_set_result64(c, (u64)fios_fh_read(handle, buffer, length, offset));
    return 1;
}

static int hle_fios_fh_pread(GuestCtx* c) {
    const s32 handle = (s32)hle_arg(c, 1);
    const u32 buffer = hle_arg(c, 2);
    const u64 length = hle_arg64(c, 4);
    const s64 offset = (s64)hle_arg64(c, 6);
    const s64 got = fios_fh_read(handle, buffer, length, offset);
    c->r[0] = (u32)fios_op_create(got, (s64)length, got < 0 ? (s32)got : 0);
    return 1;
}

static int hle_fios_fh_write_sync(GuestCtx* c) {
    const s32 handle = (s32)hle_arg(c, 1);
    const u32 buffer = hle_arg(c, 2);
    const u64 length = hle_arg64(c, 4);
    hle_set_result64(c, (u64)fios_fh_write(handle, buffer, length));
    return 1;
}

static int hle_fios_fh_seek(GuestCtx* c) {
    /* `sceFiosFHSeek(fh, offset, whence)`: the 64-bit offset skips r1 and sits in r2:r3, which puts
     * `whence` in the first stack slot. */
    const s32 handle = (s32)hle_arg(c, 0);
    const s64 offset = (s64)hle_arg64(c, 2);
    hle_set_result64(c, (u64)fios_fh_seek(handle, offset, hle_arg(c, 4)));
    return 1;
}

static int hle_fios_fh_get_size(GuestCtx* c) {
    hle_set_result64(c, (u64)fios_fh_size((s32)hle_arg(c, 0)));
    return 1;
}

static int hle_fios_fh_close_sync(GuestCtx* c) {
    c->r[0] = (u32)fios_fh_close((s32)hle_arg(c, 1));
    return 1;
}

static int hle_fios_fh_close(GuestCtx* c) {
    const s32 result = fios_fh_close((s32)hle_arg(c, 1));
    c->r[0] = (u32)fios_op_create(result == 0 ? 1 : 0, 1, result);
    return 1;
}

static int hle_fios_file_exists_sync(GuestCtx* c) {
    const char* path = hle_string(c, hle_arg(c, 1));
    const u32 exists = (u32)fios_path_exists(path);
    trace_miss_call(c, "sceFiosFileExistsSync", path, exists != 0);
    c->r[0] = exists;
    return 1;
}

static int hle_fios_file_get_size_sync(GuestCtx* c) {
    int found = 0;
    const char* path = hle_string(c, hle_arg(c, 1));
    const s64 size = fios_path_size(path, &found);
    trace_miss_call(c, "sceFiosFileGetSizeSync", path, found);
    hle_set_result64(c, found ? (u64)size : (u64)(s32)SCE_FIOS_ERROR_BAD_PATH);
    return 1;
}

static int hle_fios_archive_get_mount_buffer_size(GuestCtx* c) {
    /* What the game has to allocate before mounting. It is a buffer for the archive's index,
     * and with the data already extracted it is never read - but the game allocates exactly
     * this many bytes and passes them back, so the number has to be a sane size. */
    hle_set_result64(c, 0x10000);
    return 1;
}

static int hle_fios_archive_mount_sync(GuestCtx* c) {
    /* Archives are not mounted here: the guest's paths are resolved straight into the
     * extracted tree (see fios.c), so the mount records what was asked for and succeeds. */
    const u32 out = hle_arg(c, 1);
    const char* archive = hle_string(c, hle_arg(c, 2));
    const char* mount_point = hle_string(c, hle_arg(c, 3));
    fios_mount(archive, mount_point);
    if (out != 0) {
        const s32 handle = fios_op_create(1, 1, 0);
        memcpy(c->mem + out, &handle, sizeof handle);
    }
    c->r[0] = 0;
    return 1;
}

static int hle_fios_is_valid_handle(GuestCtx* c) {
    const s32 handle = (s32)hle_arg(c, 0);
    c->r[0] = (u32)(fios_op_valid(handle));
    return 1;
}

static int hle_fios_op_is_done(GuestCtx* c) { c->r[0] = (u32)fios_op_done((s32)hle_arg(c, 0)); return 1; }
static int hle_fios_op_get_actual_count(GuestCtx* c) {
    hle_set_result64(c, (u64)fios_op_actual((s32)hle_arg(c, 0)));
    return 1;
}
static int hle_fios_op_get_request_count(GuestCtx* c) {
    hle_set_result64(c, (u64)fios_op_requested((s32)hle_arg(c, 0)));
    return 1;
}
static int hle_fios_op_get_error(GuestCtx* c) { c->r[0] = (u32)fios_op_error((s32)hle_arg(c, 0)); return 1; }
static int hle_fios_op_delete(GuestCtx* c) { fios_op_delete((s32)hle_arg(c, 0)); return 1; }

/* ------------------------------------------------------------------------ gxm */



/* One line per entry point: GXM has a large surface, and the shape of every call is
 * the same - read the guest's arguments, hand them to the graphics layer, put its
 * answer in r0. The state that matters lives in gxm.c. */
static int hle_gxm_scegxminitialize(GuestCtx* c) { c->r[0] = gxm_initialize(hle_arg(c, 0)); return 1; }
static int hle_gxm_scegxmterminate(GuestCtx* c) { c->r[0] = gxm_terminate(); return 1; }
static int hle_gxm_scegxmgetparameterbufferthreshold(GuestCtx* c) { c->r[0] = gxm_get_parameter_buffer_threshold(hle_arg(c, 0)); return 1; }
static int hle_gxm_scegxmisdebugversion(GuestCtx* c) { c->r[0] = gxm_is_debug_version(); return 1; }
static int hle_gxm_scegxmsetwarningenabled(GuestCtx* c) { c->r[0] = gxm_set_warning_enabled(hle_arg(c, 0), hle_arg(c, 1)); return 1; }
static int hle_gxm_scegxmwaitevent(GuestCtx* c) { c->r[0] = gxm_wait_event(); return 1; }
static int hle_gxm_scegxmnotificationwait(GuestCtx* c) { c->r[0] = gxm_notification_wait(hle_arg(c, 0)); return 1; }
static int hle_gxm_scegxmgetnotificationregion(GuestCtx* c) { c->r[0] = gxm_get_notification_region(); return 1; }
static int hle_gxm_scegxmcreatecontext(GuestCtx* c) { c->r[0] = gxm_create_context(hle_arg(c, 0), hle_arg(c, 1)); return 1; }
static int hle_gxm_scegxmdestroycontext(GuestCtx* c) { c->r[0] = gxm_destroy_context(hle_arg(c, 0)); return 1; }
static int hle_gxm_scegxmmapmemory(GuestCtx* c) { c->r[0] = gxm_map_memory(hle_arg(c, 0), hle_arg(c, 1), hle_arg(c, 2)); return 1; }
static int hle_gxm_scegxmunmapmemory(GuestCtx* c) { c->r[0] = gxm_unmap_memory(hle_arg(c, 0)); return 1; }
static int hle_gxm_scegxmmapvertexussememory(GuestCtx* c) { c->r[0] = gxm_map_vertex_usse_memory(hle_arg(c, 0), hle_arg(c, 1), hle_arg(c, 2)); return 1; }
static int hle_gxm_scegxmunmapvertexussememory(GuestCtx* c) { c->r[0] = gxm_unmap_vertex_usse_memory(hle_arg(c, 0)); return 1; }
static int hle_gxm_scegxmmapfragmentussememory(GuestCtx* c) { c->r[0] = gxm_map_fragment_usse_memory(hle_arg(c, 0), hle_arg(c, 1), hle_arg(c, 2)); return 1; }
static int hle_gxm_scegxmunmapfragmentussememory(GuestCtx* c) { c->r[0] = gxm_unmap_fragment_usse_memory(hle_arg(c, 0)); return 1; }
static int hle_gxm_scegxmsetvertexprogram(GuestCtx* c) { c->r[0] = gxm_set_vertex_program(hle_arg(c, 0), hle_arg(c, 1)); return 1; }
static int hle_gxm_scegxmsetfragmentprogram(GuestCtx* c) { c->r[0] = gxm_set_fragment_program(hle_arg(c, 0), hle_arg(c, 1)); return 1; }
static int hle_gxm_scegxmreservevertexdefaultuniformbuffer(GuestCtx* c) { c->r[0] = gxm_reserve_vertex_default_uniform_buffer(hle_arg(c, 0), hle_arg(c, 1)); return 1; }
static int hle_gxm_scegxmreservefragmentdefaultuniformbuffer(GuestCtx* c) { c->r[0] = gxm_reserve_fragment_default_uniform_buffer(hle_arg(c, 0), hle_arg(c, 1)); return 1; }
static int hle_gxm_scegxmsetvertexdefaultuniformbuffer(GuestCtx* c) { c->r[0] = gxm_set_vertex_default_uniform_buffer(hle_arg(c, 0), hle_arg(c, 1)); return 1; }
static int hle_gxm_scegxmsetfragmentdefaultuniformbuffer(GuestCtx* c) { c->r[0] = gxm_set_fragment_default_uniform_buffer(hle_arg(c, 0), hle_arg(c, 1)); return 1; }
static int hle_gxm_scegxmsetvertexstream(GuestCtx* c) { c->r[0] = gxm_set_vertex_stream(hle_arg(c, 0), hle_arg(c, 1), hle_arg(c, 2)); return 1; }
static int hle_gxm_scegxmsetvertextexture(GuestCtx* c) { c->r[0] = gxm_set_vertex_texture(hle_arg(c, 0), hle_arg(c, 1), hle_arg(c, 2)); return 1; }
static int hle_gxm_scegxmsetvertextexture_1(GuestCtx* c) { c->r[0] = gxm_set_vertex_texture(hle_arg(c, 0), hle_arg(c, 1), hle_arg(c, 2)); return 1; }
static int hle_gxm_scegxmsetfragmenttexture(GuestCtx* c) { c->r[0] = gxm_set_fragment_texture(hle_arg(c, 0), hle_arg(c, 1), hle_arg(c, 2)); return 1; }
static int hle_gxm_scegxmsetvertexuniformbuffer(GuestCtx* c) { c->r[0] = gxm_set_vertex_uniform_buffer(hle_arg(c, 0), hle_arg(c, 1), hle_arg(c, 2)); return 1; }
static int hle_gxm_scegxmsetfragmentuniformbuffer(GuestCtx* c) { c->r[0] = gxm_set_fragment_uniform_buffer(hle_arg(c, 0), hle_arg(c, 1), hle_arg(c, 2)); return 1; }
static int hle_gxm_scegxmsetuniformdataf(GuestCtx* c) { c->r[0] = gxm_set_uniform_data_f(hle_arg(c, 0), hle_arg(c, 1), hle_arg(c, 2), hle_arg(c, 3), hle_arg(c, 4)); return 1; }
static int hle_gxm_scegxmsetcullmode(GuestCtx* c) { c->r[0] = gxm_set_cull_mode(hle_arg(c, 0), hle_arg(c, 1)); return 1; }
static int hle_gxm_scegxmsetfrontdepthfunc(GuestCtx* c) { c->r[0] = gxm_set_front_depth_func(hle_arg(c, 0), hle_arg(c, 1)); return 1; }
static int hle_gxm_scegxmsetbackdepthfunc(GuestCtx* c) { c->r[0] = gxm_set_back_depth_func(hle_arg(c, 0), hle_arg(c, 1)); return 1; }
static int hle_gxm_scegxmsetfrontdepthwriteenable(GuestCtx* c) { c->r[0] = gxm_set_front_depth_write_enable(hle_arg(c, 0), hle_arg(c, 1)); return 1; }
static int hle_gxm_scegxmsetbackdepthwriteenable(GuestCtx* c) { c->r[0] = gxm_set_back_depth_write_enable(hle_arg(c, 0), hle_arg(c, 1)); return 1; }
static int hle_gxm_scegxmsetfrontfragmentprogramenable(GuestCtx* c) { c->r[0] = gxm_set_front_fragment_program_enable(hle_arg(c, 0), hle_arg(c, 1)); return 1; }
static int hle_gxm_scegxmsetfrontpolygonmode(GuestCtx* c) { c->r[0] = gxm_set_front_polygon_mode(hle_arg(c, 0), hle_arg(c, 1)); return 1; }
static int hle_gxm_scegxmsetbackpolygonmode(GuestCtx* c) { c->r[0] = gxm_set_back_polygon_mode(hle_arg(c, 0), hle_arg(c, 1)); return 1; }
static int hle_gxm_scegxmsetfrontvisibilitytestenable(GuestCtx* c) { c->r[0] = gxm_set_front_visibility_test_enable(hle_arg(c, 0), hle_arg(c, 1)); return 1; }
static int hle_gxm_scegxmsetfrontvisibilitytestindex(GuestCtx* c) { c->r[0] = gxm_set_front_visibility_test_index(hle_arg(c, 0), hle_arg(c, 1)); return 1; }
static int hle_gxm_scegxmsetfrontvisibilitytestop(GuestCtx* c) { c->r[0] = gxm_set_front_visibility_test_op(hle_arg(c, 0), hle_arg(c, 1)); return 1; }
static int hle_gxm_scegxmbeginscene(GuestCtx* c) { c->r[0] = gxm_begin_scene(hle_arg(c, 0), hle_arg(c, 1), hle_arg(c, 2), hle_arg(c, 3), hle_arg(c, 4), hle_arg(c, 5), hle_arg(c, 6), hle_arg(c, 7)); return 1; }
static int hle_gxm_scegxmendscene(GuestCtx* c) { c->r[0] = gxm_end_scene(hle_arg(c, 0), hle_arg(c, 1), hle_arg(c, 2)); return 1; }
static int hle_gxm_scegxmdraw(GuestCtx* c) { c->r[0] = gxm_draw(hle_arg(c, 0), hle_arg(c, 1), hle_arg(c, 2), hle_arg(c, 3), hle_arg(c, 4)); return 1; }
static int hle_gxm_scegxmdrawinstanced(GuestCtx* c) { c->r[0] = gxm_draw_instanced(hle_arg(c, 0), hle_arg(c, 1), hle_arg(c, 2), hle_arg(c, 3), hle_arg(c, 4), hle_arg(c, 5)); return 1; }
static int hle_gxm_scegxmdrawprecomputed(GuestCtx* c) { c->r[0] = gxm_draw_precomputed(hle_arg(c, 0), hle_arg(c, 1)); return 1; }
static int hle_gxm_scegxmfinish(GuestCtx* c) { c->r[0] = gxm_finish(hle_arg(c, 0)); return 1; }
static int hle_gxm_scegxmsetviewport(GuestCtx* c) {
    /* sceGxmSetViewport(context, float xOffset, float xScale, float yOffset, float yScale,
     *                   float zOffset, float zScale): one integer argument, then six floats. */
    if (ENV_FLAG("W2048_TRACE_GXM")) {
        float as_ints[6], as_vfp[6];
        for (int i = 0; i < 6; i++) {
            const u32 integer = hle_arg(c, i + 1), single = hle_farg(c, i);
            memcpy(&as_ints[i], &integer, 4);
            memcpy(&as_vfp[i], &single, 4);
        }
        fprintf(stderr, "gxm: set viewport r1..r6 %.3f %.3f %.3f %.3f %.3f %.3f | s0..s5 %.3f %.3f %.3f %.3f %.3f %.3f\n",
                as_ints[0], as_ints[1], as_ints[2], as_ints[3], as_ints[4], as_ints[5],
                as_vfp[0], as_vfp[1], as_vfp[2], as_vfp[3], as_vfp[4], as_vfp[5]);
    }
    c->r[0] = gxm_set_viewport(hle_arg(c, 0), hle_farg(c, 0), hle_farg(c, 1), hle_farg(c, 2),
                               hle_farg(c, 3), hle_farg(c, 4), hle_farg(c, 5));
    return 1;
}
static int hle_gxm_scegxmsetregionclip(GuestCtx* c) { c->r[0] = gxm_set_region_clip(hle_arg(c, 0), hle_arg(c, 1), hle_arg(c, 2), hle_arg(c, 3), hle_arg(c, 4), hle_arg(c, 5)); return 1; }
static int hle_gxm_scegxmsetvisibilitybuffer(GuestCtx* c) { c->r[0] = gxm_set_visibility_buffer(hle_arg(c, 0), hle_arg(c, 1), hle_arg(c, 2)); return 1; }
static int hle_gxm_scegxmsetyuvprofile(GuestCtx* c) { c->r[0] = gxm_set_yuv_profile(hle_arg(c, 0), hle_arg(c, 1)); return 1; }
static int hle_gxm_scegxmcolorsurfaceinit(GuestCtx* c) { c->r[0] = gxm_color_surface_init(hle_arg(c, 0), hle_arg(c, 1), hle_arg(c, 2), hle_arg(c, 3), hle_arg(c, 4), hle_arg(c, 5), hle_arg(c, 6), hle_arg(c, 7), hle_arg(c, 8)); return 1; }
static int hle_gxm_scegxmcolorsurfaceinitdisabled(GuestCtx* c) { c->r[0] = gxm_color_surface_init_disabled(hle_arg(c, 0)); return 1; }
static int hle_gxm_scegxmcolorsurfacegetdata(GuestCtx* c) { c->r[0] = gxm_color_surface_get_data(hle_arg(c, 0)); return 1; }
static int hle_gxm_scegxmcolorsurfacegetformat(GuestCtx* c) { c->r[0] = gxm_color_surface_get_format(hle_arg(c, 0)); return 1; }
static int hle_gxm_scegxmcolorsurfacegettype(GuestCtx* c) { c->r[0] = gxm_color_surface_get_type(hle_arg(c, 0)); return 1; }
static int hle_gxm_scegxmcolorsurfacegetscalemode(GuestCtx* c) { c->r[0] = gxm_color_surface_get_scale_mode(hle_arg(c, 0)); return 1; }
static int hle_gxm_scegxmcolorsurfacegetstrideinpixels(GuestCtx* c) { c->r[0] = gxm_color_surface_get_stride_in_pixels(hle_arg(c, 0)); return 1; }
static int hle_gxm_scegxmcolorsurfacesetdata(GuestCtx* c) { c->r[0] = gxm_color_surface_set_data(hle_arg(c, 0), hle_arg(c, 1)); return 1; }
static int hle_gxm_scegxmcolorsurfacesetscalemode(GuestCtx* c) { c->r[0] = gxm_color_surface_set_scale_mode(hle_arg(c, 0), hle_arg(c, 1)); return 1; }
static int hle_gxm_scegxmcolorsurfacesetgammamode(GuestCtx* c) { c->r[0] = gxm_color_surface_set_gamma_mode(hle_arg(c, 0), hle_arg(c, 1)); return 1; }
static int hle_gxm_scegxmdepthstencilsurfaceinit(GuestCtx* c) { c->r[0] = gxm_depth_stencil_surface_init(hle_arg(c, 0), hle_arg(c, 1), hle_arg(c, 2), hle_arg(c, 3), hle_arg(c, 4), hle_arg(c, 5)); return 1; }
static int hle_gxm_scegxmdepthstencilsurfaceinitdisabled(GuestCtx* c) { c->r[0] = gxm_depth_stencil_surface_init_disabled(hle_arg(c, 0)); return 1; }
static int hle_gxm_scegxmdepthstencilsurfacesetbackgrounddepth(GuestCtx* c) {
    /* (surface, float depth): the depth is in s0, and the layer stores its bit pattern. */
    c->r[0] = gxm_depth_stencil_surface_set_background_depth(hle_arg(c, 0), hle_farg(c, 0));
    return 1;
}
static int hle_gxm_scegxmdepthstencilsurfacesetbackgroundstencil(GuestCtx* c) { c->r[0] = gxm_depth_stencil_surface_set_background_stencil(hle_arg(c, 0), hle_arg(c, 1)); return 1; }
static int hle_gxm_scegxmdepthstencilsurfacesetforceloadmode(GuestCtx* c) { c->r[0] = gxm_depth_stencil_surface_set_force_load_mode(hle_arg(c, 0), hle_arg(c, 1)); return 1; }
static int hle_gxm_scegxmdepthstencilsurfacesetforcestoremode(GuestCtx* c) { c->r[0] = gxm_depth_stencil_surface_set_force_store_mode(hle_arg(c, 0), hle_arg(c, 1)); return 1; }
static int hle_gxm_scegxmgetrendertargetmemsize(GuestCtx* c) { c->r[0] = gxm_get_render_target_mem_size(hle_arg(c, 0), hle_arg(c, 1)); return 1; }
static int hle_gxm_scegxmcreaterendertarget(GuestCtx* c) {
    if (ENV_FLAG("W2048_TRACE_GXM")) {
        fprintf(stderr, "gxm: sceGxmCreateRenderTarget from 0x%08x\n", c->r[14]);
    }
    c->r[0] = gxm_create_render_target(hle_arg(c, 0), hle_arg(c, 1)); return 1; }
static int hle_gxm_scegxmdestroyrendertarget(GuestCtx* c) { c->r[0] = gxm_destroy_render_target(hle_arg(c, 0)); return 1; }
static int hle_gxm_scegxmrendertargetgetdrivermemblock(GuestCtx* c) { c->r[0] = gxm_render_target_get_driver_mem_block(hle_arg(c, 0), hle_arg(c, 1)); return 1; }
static int hle_gxm_scegxmshaderpatchercreate(GuestCtx* c) { c->r[0] = gxm_shader_patcher_create(hle_arg(c, 0), hle_arg(c, 1)); return 1; }
static int hle_gxm_scegxmshaderpatcherdestroy(GuestCtx* c) { c->r[0] = gxm_shader_patcher_destroy(hle_arg(c, 0)); return 1; }
static int hle_gxm_scegxmshaderpatcherregisterprogram(GuestCtx* c) { c->r[0] = gxm_shader_patcher_register_program(hle_arg(c, 0), hle_arg(c, 1), hle_arg(c, 2)); return 1; }
static int hle_gxm_scegxmshaderpatcherunregisterprogram(GuestCtx* c) { c->r[0] = gxm_shader_patcher_unregister_program(hle_arg(c, 0), hle_arg(c, 1)); return 1; }
static int hle_gxm_scegxmshaderpatchercreatevertexprogram(GuestCtx* c) { c->r[0] = gxm_shader_patcher_create_vertex_program(hle_arg(c, 0), hle_arg(c, 1), hle_arg(c, 2), hle_arg(c, 3), hle_arg(c, 4), hle_arg(c, 5), hle_arg(c, 6)); return 1; }
static int hle_gxm_scegxmshaderpatchercreatefragmentprogram(GuestCtx* c) { c->r[0] = gxm_shader_patcher_create_fragment_program(hle_arg(c, 0), hle_arg(c, 1), hle_arg(c, 2), hle_arg(c, 3), hle_arg(c, 4), hle_arg(c, 5), hle_arg(c, 6)); return 1; }
static int hle_gxm_scegxmshaderpatcherreleasevertexprogram(GuestCtx* c) { c->r[0] = gxm_shader_patcher_release_vertex_program(hle_arg(c, 0), hle_arg(c, 1)); return 1; }
static int hle_gxm_scegxmshaderpatcherreleasefragmentprogram(GuestCtx* c) { c->r[0] = gxm_shader_patcher_release_fragment_program(hle_arg(c, 0), hle_arg(c, 1)); return 1; }
static int hle_gxm_scegxmprogramfindparameterbyname(GuestCtx* c) { c->r[0] = gxm_program_find_parameter_by_name(hle_arg(c, 0), hle_arg(c, 1)); return 1; }
static int hle_gxm_scegxmprogramfindparameterbysemantic(GuestCtx* c) { c->r[0] = gxm_program_find_parameter_by_semantic(hle_arg(c, 0), hle_arg(c, 1), hle_arg(c, 2)); return 1; }
static int hle_gxm_scegxmprogramgettype(GuestCtx* c) { c->r[0] = gxm_program_get_type(hle_arg(c, 0)); return 1; }
static int hle_gxm_scegxmprogramgetdefaultuniformbuffersize(GuestCtx* c) { c->r[0] = gxm_program_get_default_uniform_buffer_size(hle_arg(c, 0)); return 1; }
static int hle_gxm_scegxmprogramparametergetresourceindex(GuestCtx* c) { c->r[0] = gxm_program_parameter_get_resource_index(hle_arg(c, 0)); return 1; }
static int hle_gxm_scegxmtextureinitlinear(GuestCtx* c) { c->r[0] = gxm_texture_init_linear(hle_arg(c, 0), hle_arg(c, 1), hle_arg(c, 2), hle_arg(c, 3), hle_arg(c, 4), hle_arg(c, 5)); return 1; }
static int hle_gxm_scegxmtextureinitlinearstrided(GuestCtx* c) { c->r[0] = gxm_texture_init_linear_strided(hle_arg(c, 0), hle_arg(c, 1), hle_arg(c, 2), hle_arg(c, 3), hle_arg(c, 4), hle_arg(c, 5)); return 1; }
static int hle_gxm_scegxmtextureinitswizzled(GuestCtx* c) { c->r[0] = gxm_texture_init_swizzled(hle_arg(c, 0), hle_arg(c, 1), hle_arg(c, 2), hle_arg(c, 3), hle_arg(c, 4), hle_arg(c, 5)); return 1; }
static int hle_gxm_scegxmtextureinitswizzledarbitrary(GuestCtx* c) { c->r[0] = gxm_texture_init_swizzled_arbitrary(hle_arg(c, 0), hle_arg(c, 1), hle_arg(c, 2), hle_arg(c, 3), hle_arg(c, 4), hle_arg(c, 5), hle_arg(c, 6)); return 1; }
static int hle_gxm_scegxmtextureinitcube(GuestCtx* c) { c->r[0] = gxm_texture_init_cube(hle_arg(c, 0), hle_arg(c, 1), hle_arg(c, 2), hle_arg(c, 3), hle_arg(c, 4)); return 1; }
static int hle_gxm_scegxmtextureinitcubearbitrary(GuestCtx* c) { c->r[0] = gxm_texture_init_cube_arbitrary(hle_arg(c, 0), hle_arg(c, 1), hle_arg(c, 2), hle_arg(c, 3), hle_arg(c, 4), hle_arg(c, 5)); return 1; }
static int hle_gxm_scegxmtextureinittiled(GuestCtx* c) { c->r[0] = gxm_texture_init_tiled(hle_arg(c, 0), hle_arg(c, 1), hle_arg(c, 2), hle_arg(c, 3), hle_arg(c, 4), hle_arg(c, 5)); return 1; }
static int hle_gxm_scegxmtexturegetdata(GuestCtx* c) { c->r[0] = gxm_texture_get_data(hle_arg(c, 0)); return 1; }
static int hle_gxm_scegxmtexturegetformat(GuestCtx* c) { c->r[0] = gxm_texture_get_format(hle_arg(c, 0)); return 1; }
static int hle_gxm_scegxmtexturegetwidth(GuestCtx* c) { c->r[0] = gxm_texture_get_width(hle_arg(c, 0)); return 1; }
static int hle_gxm_scegxmtexturegetheight(GuestCtx* c) { c->r[0] = gxm_texture_get_height(hle_arg(c, 0)); return 1; }
static int hle_gxm_scegxmtexturegettype(GuestCtx* c) { const u32 tex = hle_arg(c, 0); c->r[0] = gxm_texture_get_type(tex); gxm_texture_trace_get_type(tex, c->r[14], c->r[0]); return 1; }
static int hle_gxm_scegxmtexturesetdata(GuestCtx* c) { c->r[0] = gxm_texture_set_data(hle_arg(c, 0), hle_arg(c, 1)); return 1; }
static int hle_gxm_scegxmtexturesetpalette(GuestCtx* c) { c->r[0] = gxm_texture_set_palette(hle_arg(c, 0), hle_arg(c, 1)); return 1; }
static int hle_gxm_scegxmtexturesetgammamode(GuestCtx* c) { c->r[0] = gxm_texture_set_gamma_mode(hle_arg(c, 0), hle_arg(c, 1)); return 1; }
static int hle_gxm_scegxmtexturegetgammamode(GuestCtx* c) { c->r[0] = gxm_texture_get_gamma_mode(hle_arg(c, 0)); return 1; }
static int hle_gxm_scegxmtexturesetnormalizemode(GuestCtx* c) { c->r[0] = gxm_texture_set_normalize_mode(hle_arg(c, 0), hle_arg(c, 1)); return 1; }
static int hle_gxm_scegxmtexturegetnormalizemode(GuestCtx* c) { c->r[0] = gxm_texture_get_normalize_mode(hle_arg(c, 0)); return 1; }
static int hle_gxm_scegxmtexturesetminfilter(GuestCtx* c) { c->r[0] = gxm_texture_set_min_filter(hle_arg(c, 0), hle_arg(c, 1)); return 1; }
static int hle_gxm_scegxmtexturesetmagfilter(GuestCtx* c) { c->r[0] = gxm_texture_set_mag_filter(hle_arg(c, 0), hle_arg(c, 1)); return 1; }
static int hle_gxm_scegxmtexturesetlodbias(GuestCtx* c) { c->r[0] = gxm_texture_set_lod_bias(hle_arg(c, 0), hle_arg(c, 1)); return 1; }
static int hle_gxm_scegxmtexturesetmipfilter(GuestCtx* c) { c->r[0] = gxm_texture_set_mip_filter(hle_arg(c, 0), hle_arg(c, 1)); return 1; }
static int hle_gxm_scegxmdisplayqueueaddentry(GuestCtx* c) { c->r[0] = gxm_display_queue_add_entry(hle_arg(c, 0), hle_arg(c, 1), hle_arg(c, 2)); return 1; }
static int hle_gxm_scegxmdisplayqueuefinish(GuestCtx* c) { c->r[0] = gxm_display_queue_finish(); return 1; }
static int hle_gxm_scegxmsyncobjectcreate(GuestCtx* c) { c->r[0] = gxm_sync_object_create(hle_arg(c, 0)); return 1; }
static int hle_gxm_scegxmsyncobjectdestroy(GuestCtx* c) { c->r[0] = gxm_sync_object_destroy(hle_arg(c, 0)); return 1; }
static int hle_gxm_scegxmpadheartbeat(GuestCtx* c) { c->r[0] = gxm_pad_heartbeat(hle_arg(c, 0), hle_arg(c, 1)); return 1; }
static int hle_gxm_scegxmgetprecomputedvertexstatesize(GuestCtx* c) { c->r[0] = gxm_get_precomputed_vertex_state_size(hle_arg(c, 0)); return 1; }
static int hle_gxm_scegxmgetprecomputedfragmentstatesize(GuestCtx* c) { c->r[0] = gxm_get_precomputed_fragment_state_size(hle_arg(c, 0)); return 1; }
static int hle_gxm_scegxmgetprecomputeddrawsize(GuestCtx* c) { c->r[0] = gxm_get_precomputed_draw_size(hle_arg(c, 0)); return 1; }
static int hle_gxm_scegxmprecomputedvertexstateinit(GuestCtx* c) { c->r[0] = gxm_precomputed_vertex_state_init(hle_arg(c, 0), hle_arg(c, 1), hle_arg(c, 2)); return 1; }
static int hle_gxm_scegxmprecomputedfragmentstateinit(GuestCtx* c) { c->r[0] = gxm_precomputed_fragment_state_init(hle_arg(c, 0), hle_arg(c, 1), hle_arg(c, 2)); return 1; }
static int hle_gxm_scegxmprecomputeddrawinit(GuestCtx* c) { c->r[0] = gxm_precomputed_draw_init(hle_arg(c, 0), hle_arg(c, 1), hle_arg(c, 2)); return 1; }
static int hle_gxm_scegxmprecomputeddrawsetallvertexstreams(GuestCtx* c) { c->r[0] = gxm_precomputed_draw_set_all_vertex_streams(hle_arg(c, 0), hle_arg(c, 1)); return 1; }
static int hle_gxm_scegxmprecomputeddrawsetparams(GuestCtx* c) { c->r[0] = gxm_precomputed_draw_set_params(hle_arg(c, 0), hle_arg(c, 1), hle_arg(c, 2), hle_arg(c, 3), hle_arg(c, 4)); return 1; }
static int hle_gxm_scegxmprecomputedvertexstatesetalluniformbuffers(GuestCtx* c) { c->r[0] = gxm_precomputed_vertex_state_set_all_uniform_buffers(hle_arg(c, 0), hle_arg(c, 1)); return 1; }
static int hle_gxm_scegxmprecomputedfragmentstatesetalluniformbuffers(GuestCtx* c) { c->r[0] = gxm_precomputed_fragment_state_set_all_uniform_buffers(hle_arg(c, 0), hle_arg(c, 1)); return 1; }
static int hle_gxm_scegxmprecomputedvertexstatesetdefaultuniformbuffer(GuestCtx* c) { c->r[0] = gxm_precomputed_vertex_state_set_default_uniform_buffer(hle_arg(c, 0), hle_arg(c, 1)); return 1; }
static int hle_gxm_scegxmprecomputedfragmentstatesetdefaultuniformbuffer(GuestCtx* c) { c->r[0] = gxm_precomputed_fragment_state_set_default_uniform_buffer(hle_arg(c, 0), hle_arg(c, 1)); return 1; }
static int hle_gxm_scegxmprecomputedvertexstategetdefaultuniformbuffer(GuestCtx* c) { c->r[0] = gxm_precomputed_vertex_state_get_default_uniform_buffer(hle_arg(c, 0)); return 1; }
static int hle_gxm_scegxmprecomputedfragmentstategetdefaultuniformbuffer(GuestCtx* c) { c->r[0] = gxm_precomputed_fragment_state_get_default_uniform_buffer(hle_arg(c, 0)); return 1; }
static int hle_gxm_scegxmprecomputedvertexstatesetuniformbuffer(GuestCtx* c) { c->r[0] = gxm_precomputed_vertex_state_set_uniform_buffer(hle_arg(c, 0), hle_arg(c, 1), hle_arg(c, 2)); return 1; }
static int hle_gxm_scegxmprecomputedfragmentstatesetuniformbuffer(GuestCtx* c) { c->r[0] = gxm_precomputed_fragment_state_set_uniform_buffer(hle_arg(c, 0), hle_arg(c, 1), hle_arg(c, 2)); return 1; }
static int hle_gxm_scegxmprecomputedfragmentstatesetalltextures(GuestCtx* c) { c->r[0] = gxm_precomputed_fragment_state_set_all_textures(hle_arg(c, 0), hle_arg(c, 1)); return 1; }
static int hle_gxm_scegxmsetprecomputedvertexstate(GuestCtx* c) { c->r[0] = gxm_set_precomputed_vertex_state(hle_arg(c, 0), hle_arg(c, 1)); return 1; }
static int hle_gxm_scegxmsetprecomputedfragmentstate(GuestCtx* c) { c->r[0] = gxm_set_precomputed_fragment_state(hle_arg(c, 0), hle_arg(c, 1)); return 1; }

typedef struct {
    u64 timeStamp;
    u32 buttons;
    u8 lx;
    u8 ly;
    u8 rx;
    u8 ry;
    u8 reserved[16];
} SceCtrlData;

#define SCE_CTRL_MODE_DIGITAL 0
#define SCE_CTRL_ERROR_INVALID_ARG 0x80340001u
#define SCE_CTRL_ERROR_NO_DEVICE 0x80340020u
/* One vblank of history between the records a blocking read fills (16,667 us at 60 Hz), as
 * Vita3K's ctrl_get does. */
#define SCE_CTRL_VBLANK_US 16667ull

static int ctrl_sampling_mode = SCE_CTRL_MODE_DIGITAL;
/* `W2048_TRACE_PAD=1`: every pad read with the buttons it delivered - and the *rate*, because the
 * question "does the screen respond to a button" starts with "does the frontend poll the pad at
 * all, and with what value". A read that returns 0 buttons while a key is held is a different fault
 * from a screen that ignores a pad it was given. The counters live with the run summary above;
 * these are their definitions. */
static void trace_pad_read(u32 buttons, u32 records) {
    static int enabled = -1;
    static u32 printed;
    if (enabled < 0) {
        const char* value = getenv("W2048_TRACE_PAD");
        enabled = (value != NULL && value[0] != '\0' && value[0] != '0') ? 1 : 0;
    }
    if (enabled == 0 || printed >= 4000) {
        return;
    }
    if (buttons == 0 && (ctrl_reads % 60u) != 0) {
        return;                                 /* silence, sampled once a second of reads */
    }
    printed++;
    fprintf(stderr, "pad: read #%llu t=%llu us buttons=0x%08x records=%u\n",
            (unsigned long long)ctrl_reads, (unsigned long long)guest_time_us(), buttons, records);
}

/* The vblank count of each port's last *blocking* read, as Vita3K's CtrlState::last_vcount.
 * A read waits for that count + 1 and then reports one record per vblank it missed. */
static u32 ctrl_last_vcount[2];

/* W2048_PAD=<buttons>[@<start_ms>[-<end_ms>]][, ...]: a scripted pad, so a non-live run (and a
 * live one) can press a button at a known guest time. Buttons are the SCE_CTRL_* bits, written
 * in hex or decimal: SELECT 0x1, START 0x8, UP 0x10, RIGHT 0x20, DOWN 0x40, LEFT 0x80,
 * LTRIGGER 0x100, RTRIGGER 0x200, TRIANGLE 0x1000, CIRCLE 0x2000, CROSS 0x4000, SQUARE 0x8000.
 * Entries are matched in order and the last match wins; an entry with no range is held from
 * time 0 onwards. */
#define PAD_SCRIPT_MAX 8

typedef struct {
    u32 buttons;
    u64 start_us;
    u64 end_us;
} PadScriptEntry;

static PadScriptEntry pad_script[PAD_SCRIPT_MAX];
static int pad_script_count = -1;

static const char* pad_script_skip(const char* text, char separator) {
    while (*text != '\0' && *text != separator) {
        text++;
    }
    return *text == separator ? text + 1 : text;
}

static void pad_script_load(void) {
    if (pad_script_count >= 0) {
        return;
    }
    pad_script_count = 0;
    const char* text = getenv("W2048_PAD");
    if (text == NULL || *text == '\0') {
        return;
    }
    while (*text != '\0' && pad_script_count < PAD_SCRIPT_MAX) {
        char* end = NULL;
        const unsigned long buttons = strtoul(text, &end, 0);
        if (end == text) {
            break;
        }
        text = end;
        PadScriptEntry entry = {(u32)buttons, 0, ~(u64)0};
        if (*text == '@') {
            text++;
            entry.start_us = strtoull(text, &end, 10) * 1000ull;
            text = end;
            if (*text == '-') {
                text++;
                if (*text >= '0' && *text <= '9') {
                    const u64 end_us = strtoull(text, &end, 10) * 1000ull;
                    if (end_us > entry.start_us) {
                        entry.end_us = end_us;
                    }
                    text = end;
                }
            }
        }
        pad_script[pad_script_count++] = entry;
        text = pad_script_skip(text, ',');
    }
    for (int i = 0; i < pad_script_count; i++) {
        fprintf(stderr, "ctrl: scripted pad %d: buttons=0x%04x from %llu us to %llu us\n", i,
                pad_script[i].buttons, (unsigned long long)pad_script[i].start_us,
                (unsigned long long)pad_script[i].end_us);
    }
}

/* 1 when a script entry is in force, in which case it owns the button word. */
static int pad_script_buttons(u32* buttons) {
    pad_script_load();
    const u64 now = guest_time_us();
    int found = 0;
    for (int i = 0; i < pad_script_count; i++) {
        if (now >= pad_script[i].start_us && now < pad_script[i].end_us) {
            *buttons = pad_script[i].buttons;
            found = 1;
        }
    }
    return found;
}

/* Returns the *previous* mode and rejects anything outside DIGITAL..ANALOG_WIDE, which is what
 * the imported function does (Vita3K's sceCtrlSetSamplingMode). */
static int hle_ctrl_set_sampling_mode(GuestCtx* c) {
    const u32 mode = hle_arg(c, 0);
    if (mode > 2) { /* SCE_CTRL_MODE_ANALOG_WIDE */
        c->r[0] = SCE_CTRL_ERROR_INVALID_ARG;
        return 1;
    }
    const int old = ctrl_sampling_mode;
    ctrl_sampling_mode = (int)mode;
    c->r[0] = (u32)old;
    return 1;
}

/* A blocking read: the result is the number of records filled (Vita3K's ctrl_get). The call
 * waits for the next vblank, then reports one record per vblank since the last blocking read on
 * this port, at most `count`. Port 0 is the hand-held's single pad (the API numbers ports from
 * 1; Vita3K maps 0 to 1), and there is no second port to answer. */
static int hle_ctrl_read_buffer_positive(GuestCtx* c) {
    const int port = (int)hle_arg(c, 0);
    const u32 pad_data_addr = hle_arg(c, 1);
    u32 count = hle_arg(c, 2);

    if (port < 0 || port > 1) {
        c->r[0] = SCE_CTRL_ERROR_NO_DEVICE;
        return 1;
    }
    if (pad_data_addr == 0 || count == 0) {
        c->r[0] = SCE_CTRL_ERROR_INVALID_ARG;
        return 1;
    }
    if (count > 16) {
        count = 16;
    }
    if (guest_vblank_count() <= ctrl_last_vcount[port]) {
        guest_vblank_wait_until(ctrl_last_vcount[port] + 1);
    }
    const u32 vcount = guest_vblank_count();
    u32 records = vcount - ctrl_last_vcount[port];
    if (records > count) {
        records = count;
    }
    if (records == 0) {
        records = 1;        /* the wait could not block (no scheduler thread) */
    }
    ctrl_last_vcount[port] = vcount;

    SceCtrlData data;
    memset(&data, 0, sizeof(data));
    data.timeStamp = guest_time_us();
    gxm_live_read_pad(&data.buttons, &data.lx, &data.ly, &data.rx, &data.ry);
    pad_script_buttons(&data.buttons);
    ctrl_reads++;
    if (data.buttons != 0) {
        ctrl_nonzero_reads++;
    }
    trace_pad_read(data.buttons, records);
    /* Digital sampling reports centred sticks; the analog modes report the pad's axes. */
    if (ctrl_sampling_mode == SCE_CTRL_MODE_DIGITAL) {
        data.lx = data.ly = data.rx = data.ry = 128;
    }
    for (u32 i = 0; i < records; i++) {
        const u32 addr = pad_data_addr + i * (u32)sizeof(SceCtrlData);
        if ((u64)addr + sizeof(SceCtrlData) > 0x100000000ull) {
            break;
        }
        SceCtrlData record = data;
        record.timeStamp -= (u64)i * SCE_CTRL_VBLANK_US;
        memcpy(c->mem + addr, &record, sizeof(SceCtrlData));
    }
    c->r[0] = records;
    return 1;
}

static const HleEntry hle_entries[] = {
    {"SceCtrl", "sceCtrlSetSamplingMode", hle_ctrl_set_sampling_mode},
    {"SceCtrl", "sceCtrlReadBufferPositive", hle_ctrl_read_buffer_positive},
    {"SceGxm", "sceGxmInitialize", hle_gxm_scegxminitialize},
    {"SceGxm", "sceGxmTerminate", hle_gxm_scegxmterminate},
    {"SceGxm", "sceGxmGetParameterBufferThreshold", hle_gxm_scegxmgetparameterbufferthreshold},
    {"SceGxm", "sceGxmIsDebugVersion", hle_gxm_scegxmisdebugversion},
    {"SceGxm", "sceGxmSetWarningEnabled", hle_gxm_scegxmsetwarningenabled},
    {"SceGxm", "sceGxmWaitEvent", hle_gxm_scegxmwaitevent},
    {"SceGxm", "sceGxmNotificationWait", hle_gxm_scegxmnotificationwait},
    {"SceGxm", "sceGxmGetNotificationRegion", hle_gxm_scegxmgetnotificationregion},
    {"SceGxm", "sceGxmCreateContext", hle_gxm_scegxmcreatecontext},
    {"SceGxm", "sceGxmDestroyContext", hle_gxm_scegxmdestroycontext},
    {"SceGxm", "sceGxmMapMemory", hle_gxm_scegxmmapmemory},
    {"SceGxm", "sceGxmUnmapMemory", hle_gxm_scegxmunmapmemory},
    {"SceGxm", "sceGxmMapVertexUsseMemory", hle_gxm_scegxmmapvertexussememory},
    {"SceGxm", "sceGxmUnmapVertexUsseMemory", hle_gxm_scegxmunmapvertexussememory},
    {"SceGxm", "sceGxmMapFragmentUsseMemory", hle_gxm_scegxmmapfragmentussememory},
    {"SceGxm", "sceGxmUnmapFragmentUsseMemory", hle_gxm_scegxmunmapfragmentussememory},
    {"SceGxm", "sceGxmSetVertexProgram", hle_gxm_scegxmsetvertexprogram},
    {"SceGxm", "sceGxmSetFragmentProgram", hle_gxm_scegxmsetfragmentprogram},
    {"SceGxm", "sceGxmReserveVertexDefaultUniformBuffer", hle_gxm_scegxmreservevertexdefaultuniformbuffer},
    {"SceGxm", "sceGxmReserveFragmentDefaultUniformBuffer", hle_gxm_scegxmreservefragmentdefaultuniformbuffer},
    {"SceGxm", "sceGxmSetVertexDefaultUniformBuffer", hle_gxm_scegxmsetvertexdefaultuniformbuffer},
    {"SceGxm", "sceGxmSetFragmentDefaultUniformBuffer", hle_gxm_scegxmsetfragmentdefaultuniformbuffer},
    {"SceGxm", "sceGxmSetVertexStream", hle_gxm_scegxmsetvertexstream},
    {"SceGxm", "sceGxmSetVertexTexture", hle_gxm_scegxmsetvertextexture},
    {"SceGxm", "_sceGxmSetVertexTexture", hle_gxm_scegxmsetvertextexture},
    {"SceGxm", "sceGxmSetFragmentTexture", hle_gxm_scegxmsetfragmenttexture},
    {"SceGxm", "sceGxmSetVertexUniformBuffer", hle_gxm_scegxmsetvertexuniformbuffer},
    {"SceGxm", "sceGxmSetFragmentUniformBuffer", hle_gxm_scegxmsetfragmentuniformbuffer},
    {"SceGxm", "sceGxmSetUniformDataF", hle_gxm_scegxmsetuniformdataf},
    {"SceGxm", "sceGxmSetCullMode", hle_gxm_scegxmsetcullmode},
    {"SceGxm", "sceGxmSetFrontDepthFunc", hle_gxm_scegxmsetfrontdepthfunc},
    {"SceGxm", "sceGxmSetBackDepthFunc", hle_gxm_scegxmsetbackdepthfunc},
    {"SceGxm", "sceGxmSetFrontDepthWriteEnable", hle_gxm_scegxmsetfrontdepthwriteenable},
    {"SceGxm", "sceGxmSetBackDepthWriteEnable", hle_gxm_scegxmsetbackdepthwriteenable},
    {"SceGxm", "sceGxmSetFrontFragmentProgramEnable", hle_gxm_scegxmsetfrontfragmentprogramenable},
    {"SceGxm", "sceGxmSetFrontPolygonMode", hle_gxm_scegxmsetfrontpolygonmode},
    {"SceGxm", "sceGxmSetBackPolygonMode", hle_gxm_scegxmsetbackpolygonmode},
    {"SceGxm", "sceGxmSetFrontVisibilityTestEnable", hle_gxm_scegxmsetfrontvisibilitytestenable},
    {"SceGxm", "sceGxmSetFrontVisibilityTestIndex", hle_gxm_scegxmsetfrontvisibilitytestindex},
    {"SceGxm", "sceGxmSetFrontVisibilityTestOp", hle_gxm_scegxmsetfrontvisibilitytestop},
    {"SceGxm", "sceGxmBeginScene", hle_gxm_scegxmbeginscene},
    {"SceGxm", "sceGxmEndScene", hle_gxm_scegxmendscene},
    {"SceGxm", "sceGxmDraw", hle_gxm_scegxmdraw},
    {"SceGxm", "sceGxmDrawInstanced", hle_gxm_scegxmdrawinstanced},
    {"SceGxm", "sceGxmDrawPrecomputed", hle_gxm_scegxmdrawprecomputed},
    {"SceGxm", "sceGxmFinish", hle_gxm_scegxmfinish},
    {"SceGxm", "sceGxmSetViewport", hle_gxm_scegxmsetviewport},
    {"SceGxm", "sceGxmSetRegionClip", hle_gxm_scegxmsetregionclip},
    {"SceGxm", "sceGxmSetVisibilityBuffer", hle_gxm_scegxmsetvisibilitybuffer},
    {"SceGxm", "sceGxmSetYuvProfile", hle_gxm_scegxmsetyuvprofile},
    {"SceGxm", "sceGxmColorSurfaceInit", hle_gxm_scegxmcolorsurfaceinit},
    {"SceGxm", "sceGxmColorSurfaceInitDisabled", hle_gxm_scegxmcolorsurfaceinitdisabled},
    {"SceGxm", "sceGxmColorSurfaceGetData", hle_gxm_scegxmcolorsurfacegetdata},
    {"SceGxm", "sceGxmColorSurfaceGetFormat", hle_gxm_scegxmcolorsurfacegetformat},
    {"SceGxm", "sceGxmColorSurfaceGetType", hle_gxm_scegxmcolorsurfacegettype},
    {"SceGxm", "sceGxmColorSurfaceGetScaleMode", hle_gxm_scegxmcolorsurfacegetscalemode},
    {"SceGxm", "sceGxmColorSurfaceGetStrideInPixels", hle_gxm_scegxmcolorsurfacegetstrideinpixels},
    {"SceGxm", "sceGxmColorSurfaceSetData", hle_gxm_scegxmcolorsurfacesetdata},
    {"SceGxm", "sceGxmColorSurfaceSetScaleMode", hle_gxm_scegxmcolorsurfacesetscalemode},
    {"SceGxm", "sceGxmColorSurfaceSetGammaMode", hle_gxm_scegxmcolorsurfacesetgammamode},
    {"SceGxm", "sceGxmDepthStencilSurfaceInit", hle_gxm_scegxmdepthstencilsurfaceinit},
    {"SceGxm", "sceGxmDepthStencilSurfaceInitDisabled", hle_gxm_scegxmdepthstencilsurfaceinitdisabled},
    {"SceGxm", "sceGxmDepthStencilSurfaceSetBackgroundDepth", hle_gxm_scegxmdepthstencilsurfacesetbackgrounddepth},
    {"SceGxm", "sceGxmDepthStencilSurfaceSetBackgroundStencil", hle_gxm_scegxmdepthstencilsurfacesetbackgroundstencil},
    {"SceGxm", "sceGxmDepthStencilSurfaceSetForceLoadMode", hle_gxm_scegxmdepthstencilsurfacesetforceloadmode},
    {"SceGxm", "sceGxmDepthStencilSurfaceSetForceStoreMode", hle_gxm_scegxmdepthstencilsurfacesetforcestoremode},
    {"SceGxm", "sceGxmGetRenderTargetMemSize", hle_gxm_scegxmgetrendertargetmemsize},
    {"SceGxm", "sceGxmCreateRenderTarget", hle_gxm_scegxmcreaterendertarget},
    {"SceGxm", "sceGxmDestroyRenderTarget", hle_gxm_scegxmdestroyrendertarget},
    {"SceGxm", "sceGxmRenderTargetGetDriverMemBlock", hle_gxm_scegxmrendertargetgetdrivermemblock},
    {"SceGxm", "sceGxmShaderPatcherCreate", hle_gxm_scegxmshaderpatchercreate},
    {"SceGxm", "sceGxmShaderPatcherDestroy", hle_gxm_scegxmshaderpatcherdestroy},
    {"SceGxm", "sceGxmShaderPatcherRegisterProgram", hle_gxm_scegxmshaderpatcherregisterprogram},
    {"SceGxm", "sceGxmShaderPatcherUnregisterProgram", hle_gxm_scegxmshaderpatcherunregisterprogram},
    {"SceGxm", "sceGxmShaderPatcherCreateVertexProgram", hle_gxm_scegxmshaderpatchercreatevertexprogram},
    {"SceGxm", "sceGxmShaderPatcherCreateFragmentProgram", hle_gxm_scegxmshaderpatchercreatefragmentprogram},
    {"SceGxm", "sceGxmShaderPatcherReleaseVertexProgram", hle_gxm_scegxmshaderpatcherreleasevertexprogram},
    {"SceGxm", "sceGxmShaderPatcherReleaseFragmentProgram", hle_gxm_scegxmshaderpatcherreleasefragmentprogram},
    {"SceGxm", "sceGxmProgramFindParameterByName", hle_gxm_scegxmprogramfindparameterbyname},
    {"SceGxm", "_sceGxmProgramFindParameterBySemantic", hle_gxm_scegxmprogramfindparameterbysemantic},
    {"SceGxm", "sceGxmProgramGetType", hle_gxm_scegxmprogramgettype},
    {"SceGxm", "sceGxmProgramGetDefaultUniformBufferSize", hle_gxm_scegxmprogramgetdefaultuniformbuffersize},
    {"SceGxm", "sceGxmProgramParameterGetResourceIndex", hle_gxm_scegxmprogramparametergetresourceindex},
    {"SceGxm", "sceGxmTextureInitLinear", hle_gxm_scegxmtextureinitlinear},
    {"SceGxm", "sceGxmTextureInitLinearStrided", hle_gxm_scegxmtextureinitlinearstrided},
    {"SceGxm", "sceGxmTextureInitSwizzled", hle_gxm_scegxmtextureinitswizzled},
    {"SceGxm", "sceGxmTextureInitSwizzledArbitrary", hle_gxm_scegxmtextureinitswizzledarbitrary},
    {"SceGxm", "sceGxmTextureInitCube", hle_gxm_scegxmtextureinitcube},
    {"SceGxm", "sceGxmTextureInitCubeArbitrary", hle_gxm_scegxmtextureinitcubearbitrary},
    {"SceGxm", "sceGxmTextureInitTiled", hle_gxm_scegxmtextureinittiled},
    {"SceGxm", "sceGxmTextureGetData", hle_gxm_scegxmtexturegetdata},
    {"SceGxm", "sceGxmTextureGetFormat", hle_gxm_scegxmtexturegetformat},
    {"SceGxm", "sceGxmTextureGetWidth", hle_gxm_scegxmtexturegetwidth},
    {"SceGxm", "sceGxmTextureGetHeight", hle_gxm_scegxmtexturegetheight},
    {"SceGxm", "sceGxmTextureGetType", hle_gxm_scegxmtexturegettype},
    {"SceGxm", "sceGxmTextureSetData", hle_gxm_scegxmtexturesetdata},
    {"SceGxm", "sceGxmTextureSetPalette", hle_gxm_scegxmtexturesetpalette},
    {"SceGxm", "sceGxmTextureSetGammaMode", hle_gxm_scegxmtexturesetgammamode},
    {"SceGxm", "sceGxmTextureGetGammaMode", hle_gxm_scegxmtexturegetgammamode},
    {"SceGxm", "sceGxmTextureSetNormalizeMode", hle_gxm_scegxmtexturesetnormalizemode},
    {"SceGxm", "sceGxmTextureGetNormalizeMode", hle_gxm_scegxmtexturegetnormalizemode},
    {"SceGxm", "sceGxmTextureSetMinFilter", hle_gxm_scegxmtexturesetminfilter},
    {"SceGxm", "sceGxmTextureSetMagFilter", hle_gxm_scegxmtexturesetmagfilter},
    {"SceFiber", "sceFiberGetSelf", hle_fiber_get_self},
    {"SceAudio", "sceAudioOutOpenPort", hle_audio_out_open_port},
    {"SceAudio", "sceAudioOutOutput", hle_audio_out_output},
    {"SceAudio", "sceAudioOutReleasePort", hle_audio_out_release_port},
    {"SceAudio", "sceAudioOutSetVolume", hle_audio_out_set_volume},
    {"SceAudio", "sceAudioOutGetAdopt", hle_audio_out_get_adopt},
    {"SceAppMgrUser", "_sceAppMgrGetAppState", hle_app_mgr_get_app_state},
    {"SceMotion", "sceMotionGetState", hle_motion_get_state},
    {"SceMotion", "sceMotionStartSampling", hle_motion_start_sampling},
    {"SceMotion", "sceMotionSetDeadband", hle_motion_set_deadband},
    {"SceMotion", "sceMotionSetTiltCorrection", hle_motion_set_tilt_correction},
    {"SceTouch", "sceTouchRead", hle_touch_read},
    {"SceTouch", "sceTouchRead2", hle_touch_read},
    {"SceTouch", "sceTouchPeek", hle_touch_read},
    {"SceTouch", "sceTouchGetPanelInfo", hle_touch_get_panel_info},
    {"SceTouch", "sceTouchSetSamplingState", hle_touch_set_sampling_state},
    {"SceSystemGesture", "sceSystemGestureCreateTouchRecognizer", hle_system_gesture_create_touch_recognizer},
    {"SceSystemGesture", "sceSystemGestureGetTouchEventsCount", hle_system_gesture_get_count},
    {"SceSystemGesture", "sceSystemGestureGetTouchEventByIndex", hle_system_gesture_get_by_index},
    {"SceSystemGesture", "sceSystemGestureUpdateTouchRecognizer", hle_system_gesture_update},
    {"SceSystemGesture", "sceSystemGestureUpdatePrimitiveTouchRecognizer", hle_zero},
    {"SceSystemGesture", "sceSystemGestureUpdateTouchRecognizerRectangle", hle_zero},
    {"SceSystemGesture", "sceSystemGestureResetTouchRecognizer", hle_system_gesture_reset},
    {"SceSystemGesture", "sceSystemGestureResetPrimitiveTouchRecognizer", hle_zero},
    {"SceSystemGesture", "sceSystemGestureInitializePrimitiveTouchRecognizer", hle_zero},
    {"SceGxm", "sceGxmTextureSetLodBias", hle_gxm_scegxmtexturesetlodbias},
    {"SceGxm", "sceGxmTextureSetMipFilter", hle_gxm_scegxmtexturesetmipfilter},
    {"SceGxm", "sceGxmTextureSetUAddrModeSafe", hle_gxm_texture_u_addr_mode_safe},
    {"SceGxm", "sceGxmTextureSetVAddrModeSafe", hle_gxm_texture_v_addr_mode_safe},
    {"SceGxm", "sceGxmDisplayQueueAddEntry", hle_gxm_scegxmdisplayqueueaddentry},
    {"SceGxm", "sceGxmDisplayQueueFinish", hle_gxm_scegxmdisplayqueuefinish},
    {"SceGxm", "sceGxmSyncObjectCreate", hle_gxm_scegxmsyncobjectcreate},
    {"SceGxm", "sceGxmSyncObjectDestroy", hle_gxm_scegxmsyncobjectdestroy},
    {"SceGxm", "sceGxmPadHeartbeat", hle_gxm_scegxmpadheartbeat},
    {"SceGxm", "sceGxmGetPrecomputedVertexStateSize", hle_gxm_scegxmgetprecomputedvertexstatesize},
    {"SceGxm", "sceGxmGetPrecomputedFragmentStateSize", hle_gxm_scegxmgetprecomputedfragmentstatesize},
    {"SceGxm", "sceGxmGetPrecomputedDrawSize", hle_gxm_scegxmgetprecomputeddrawsize},
    {"SceGxm", "sceGxmPrecomputedVertexStateInit", hle_gxm_scegxmprecomputedvertexstateinit},
    {"SceGxm", "sceGxmPrecomputedFragmentStateInit", hle_gxm_scegxmprecomputedfragmentstateinit},
    {"SceGxm", "sceGxmPrecomputedDrawInit", hle_gxm_scegxmprecomputeddrawinit},
    {"SceGxm", "sceGxmPrecomputedDrawSetAllVertexStreams", hle_gxm_scegxmprecomputeddrawsetallvertexstreams},
    {"SceGxm", "sceGxmPrecomputedDrawSetParams", hle_gxm_scegxmprecomputeddrawsetparams},
    {"SceGxm", "sceGxmPrecomputedVertexStateSetAllUniformBuffers", hle_gxm_scegxmprecomputedvertexstatesetalluniformbuffers},
    {"SceGxm", "sceGxmPrecomputedFragmentStateSetAllUniformBuffers", hle_gxm_scegxmprecomputedfragmentstatesetalluniformbuffers},
    {"SceGxm", "sceGxmPrecomputedVertexStateSetDefaultUniformBuffer", hle_gxm_scegxmprecomputedvertexstatesetdefaultuniformbuffer},
    {"SceGxm", "sceGxmPrecomputedFragmentStateSetDefaultUniformBuffer", hle_gxm_scegxmprecomputedfragmentstatesetdefaultuniformbuffer},
    {"SceGxm", "sceGxmPrecomputedVertexStateGetDefaultUniformBuffer", hle_gxm_scegxmprecomputedvertexstategetdefaultuniformbuffer},
    {"SceGxm", "sceGxmPrecomputedFragmentStateGetDefaultUniformBuffer", hle_gxm_scegxmprecomputedfragmentstategetdefaultuniformbuffer},
    {"SceGxm", "sceGxmPrecomputedVertexStateSetUniformBuffer", hle_gxm_scegxmprecomputedvertexstatesetuniformbuffer},
    {"SceGxm", "sceGxmPrecomputedFragmentStateSetUniformBuffer", hle_gxm_scegxmprecomputedfragmentstatesetuniformbuffer},
    {"SceGxm", "sceGxmPrecomputedFragmentStateSetAllTextures", hle_gxm_scegxmprecomputedfragmentstatesetalltextures},
    {"SceGxm", "sceGxmSetPrecomputedVertexState", hle_gxm_scegxmsetprecomputedvertexstate},
    {"SceGxm", "sceGxmSetPrecomputedFragmentState", hle_gxm_scegxmsetprecomputedfragmentstate},
    {"SceLibKernel", "sceKernelCreateThread", hle_create_thread},
    {"SceLibKernel", "sceKernelStartThread", hle_start_thread},
    {"SceLibKernel", "sceKernelGetThreadId", hle_get_thread_id},
    {"SceLibKernel", "sceKernelGetThreadInfo", hle_get_thread_info},
    {"SceLibKernel", "sceKernelWaitThreadEnd", hle_wait_thread_end},
    {"SceLibKernel", "sceKernelChangeThreadPriority", hle_change_thread_priority},
    {"SceLibKernel", "sceKernelCreateSema_16XX", hle_create_sema},
    {"SceLibKernel", "sceKernelWaitSema", hle_wait_sema},
    {"SceLibKernel", "sceKernelWaitSemaCB", hle_wait_sema},
    {"SceLibKernel", "sceKernelGetSemaInfo", hle_get_sema_info},
    {"SceLibKernel", "sceKernelCreateLwMutex", hle_create_lwmutex},
    {"SceLibKernel", "sceKernelLockLwMutex", hle_lock_lwmutex},
    {"SceLibKernel", "sceKernelTryLockLwMutex", hle_try_lock_lwmutex},
    {"SceLibKernel", "sceKernelUnlockLwMutex2", hle_unlock_lwmutex},
    {"SceLibKernel", "sceKernelDeleteLwMutex", hle_delete_lwmutex},
    {"SceLibKernel", "sceKernelCreateLwCond", hle_create_lwcond},
    {"SceLibKernel", "sceKernelWaitLwCond", hle_wait_lwcond},
    {"SceLibKernel", "sceKernelSignalLwCond", hle_signal_lwcond},
    {"SceLibKernel", "sceKernelSignalLwCondAll", hle_signal_lwcond_all},
    {"SceLibKernel", "sceKernelDeleteLwCond", hle_delete_lwcond},
    {"SceLibKernel", "sceKernelCreateMutex", hle_create_mutex},
    {"SceLibKernel", "sceKernelLockMutex", hle_lock_mutex},
    {"SceLibKernel", "sceKernelLockMutexCB", hle_lock_mutex},
    {"SceLibKernel", "sceKernelUnlockMutex", hle_unlock_mutex},
    {"SceLibKernel", "sceKernelCloseMutex", hle_close_mutex},
    {"SceLibKernel", "sceKernelDeleteMutex", hle_close_mutex},
    /* SceThreadmgr exports the same mutex API under the same names, and a caller uses whichever
     * library it linked: the movie player unlocks with SceThreadmgr's `sceKernelUnlockMutex` and
     * locks with SceLibKernel's, so a per-library answer of "0, done" for one side is a mutex that
     * is locked and never released - the demux thread held both decoder locks and every decoder
     * thread waited for ever (0x8134a2f8 lock, 0x8134a322 unlock). */
    {"SceThreadmgr", "sceKernelCreateMutex", hle_create_mutex},
    {"SceThreadmgr", "sceKernelLockMutex", hle_lock_mutex},
    {"SceThreadmgr", "sceKernelLockMutexCB", hle_lock_mutex},
    {"SceThreadmgr", "sceKernelUnlockMutex", hle_unlock_mutex},
    {"SceThreadmgr", "sceKernelCloseMutex", hle_close_mutex},
    {"SceThreadmgr", "sceKernelDeleteMutex", hle_close_mutex},
    {"SceLibKernel", "sceKernelCreateCond", hle_create_cond},
    {"SceLibKernel", "sceKernelWaitCond", hle_wait_cond},
    {"SceLibKernel", "sceKernelSignalCond", hle_signal_cond},
    {"SceLibKernel", "sceKernelSignalCondAll", hle_signal_cond_all},
    {"SceLibKernel", "sceKernelDeleteCond", hle_delete_cond},
    {"SceLibKernel", "sceKernelCreateEventFlag", hle_create_event_flag},
    {"SceLibKernel", "sceKernelDeleteEventFlag", hle_delete_event_flag},
    {"SceThreadmgr", "sceKernelExitThread", hle_exit_thread},
    {"SceThreadmgr", "sceKernelExitDeleteThread", hle_exit_delete_thread},
    {"SceThreadmgr", "sceKernelDeleteThread", hle_delete_thread},
    {"SceThreadmgr", "sceKernelDelayThread", hle_delay_thread},
    {"SceThreadmgr", "sceKernelDelayThreadCB", hle_delay_thread},
    {"SceThreadmgr", "sceKernelChangeThreadVfpException", hle_ok_zero},
    {"SceThreadmgr", "sceKernelGetProcessId", hle_get_process_id},
    {"SceThreadmgr", "sceKernelSignalSema", hle_signal_sema},
    {"SceThreadmgr", "sceKernelOpenSema", hle_open_sema},
    {"SceThreadmgr", "sceKernelCloseSema", hle_ok_zero},
    {"SceThreadmgr", "sceKernelCreateCond", hle_create_cond},
    {"SceThreadmgr", "sceKernelWaitCond", hle_wait_cond},
    {"SceThreadmgr", "sceKernelSignalCond", hle_signal_cond},
    {"SceThreadmgr", "sceKernelSignalCondAll", hle_signal_cond_all},
    {"SceThreadmgr", "sceKernelDeleteCond", hle_delete_cond},
    /* SceLibKernel and SceThreadmgr both export these; a game imports whichever it likes and
     * which one it uses is not something to guess at, so both names are answered. */
    {"SceThreadmgr", "sceKernelGetProcessTimeWide", hle_get_process_time_wide},
    {"SceLibKernel", "sceKernelGetProcessTimeWide", hle_get_process_time_wide},
    {"SceThreadmgr", "sceKernelGetProcessTimeLow", hle_get_process_time_low},
    {"SceLibKernel", "sceKernelGetProcessTimeLow", hle_get_process_time_low},
    {"SceThreadmgr", "sceKernelGetProcessTime", hle_get_process_time},
    {"SceLibKernel", "sceKernelGetProcessTime", hle_get_process_time},
    {"SceProcessmgr", "sceKernelPowerTick", hle_power_tick},
    {"SceThreadmgr", "sceKernelChangeThreadPriority", hle_change_thread_priority},
    {"SceThreadmgr", "sceKernelDeleteEventFlag", hle_delete_event_flag},
    {"SceDisplayUser", "sceDisplaySetFrameBuf", hle_display_set_frame_buf},
    {"SceDisplay", "sceDisplayGetVcount", hle_display_get_vcount},
    {"SceDisplay", "sceDisplayWaitSetFrameBuf", hle_display_wait_set_frame_buf},
    {"SceDisplay", "sceDisplaySetFrameBuf", hle_display_set_frame_buf},
    {"SceDisplayUser", "sceDisplayGetVcount", hle_display_get_vcount},
    /* libc: the game's early calls, in the order the run asked for them. */
    {"SceLibc", "__cxa_set_dso_handle_main", hle_set_dso_handle},
    {"SceLibc", "__aeabi_atexit", hle_atexit},
    {"SceLibc", "strlen", hle_strlen},
    {"SceLibc", "strcmp", hle_strcmp},
    {"SceLibc", "strcasecmp", hle_strcasecmp},
    {"SceLibc", "strncasecmp", hle_strncasecmp},
    {"SceLibc", "strncmp", hle_strncmp},
    {"SceLibc", "strcpy", hle_strcpy_traced},
    {"SceLibc", "strncpy", hle_strncpy},
    {"SceLibc", "strcat", hle_strcat_traced},
    {"SceLibc", "strncat", hle_strncat},
    {"SceLibc", "strtok", hle_strtok},
    {"SceLibc", "strchr", hle_strchr},
    {"SceLibc", "strrchr", hle_strrchr},
    {"SceLibc", "strstr", hle_strstr},
    {"SceLibc", "memcpy", hle_memcpy},
    {"SceLibc", "memmove", hle_memmove},
    {"SceLibc", "memset", hle_memset},
    {"SceLibc", "memcmp", hle_memcmp},
    {"SceLibc", "memchr", hle_memchr},
    {"SceLibc", "bzero", hle_bzero},
    {"SceLibc", "malloc", hle_malloc},
    {"SceLibc", "calloc", hle_calloc},
    {"SceLibc", "realloc", hle_realloc},
    {"SceLibc", "free", hle_free},
    {"SceLibc", "sprintf", hle_sprintf},
    {"SceLibc", "snprintf", hle_snprintf},
    {"SceLibc", "sscanf", hle_sscanf},
    {"SceLibc", "_Stod", hle_stod},
    {"SceLibc", "_Stoul", hle_stoul},
    {"SceLibc", "strtol", hle_strtol},
    {"SceLibc", "_Stoll", hle_stoll},
    {"SceLibc", "strdup", hle_strdup},
    {"SceLibc", "ldiv", hle_ldiv},
    {"SceLibc", "atoi", hle_zero},
    {"SceLibc", "srand", hle_srand},
    {"SceLibc", "qsort", hle_qsort},
    {"SceLibm", "sinf", hle_sinf},
    {"SceLibm", "cosf", hle_cosf},
    {"SceLibm", "tanf", hle_tanf},
    {"SceLibm", "asinf", hle_asinf},
    {"SceLibm", "acosf", hle_acosf},
    {"SceLibm", "atanf", hle_atanf},
    {"SceLibm", "sqrtf", hle_sqrtf},
    {"SceLibm", "fabsf", hle_fabsf},
    {"SceLibm", "floorf", hle_floorf},
    {"SceLibm", "ceilf", hle_ceilf},
    {"SceLibm", "expf", hle_expf},
    {"SceLibm", "logf", hle_logf},
    {"SceLibm", "log10f", hle_log10f},
    {"SceLibm", "atan2f", hle_atan2f},
    {"SceLibm", "powf", hle_powf},
    {"SceLibm", "fmodf", hle_fmodf},
    {"SceLibm", "truncf", hle_truncf},
    {"SceLibm", "pow", hle_pow},
    {"SceLibm", "ldexpf", hle_ldexpf},
    {"SceLibm", "modff", hle_modff},
    {"SceLibm", "_FSin", hle__FSin},
    {"SceLibm", "_FLog", hle__FLog},
    {"SceLibm", "_Log", hle__Log},
    {"SceLibm", "_FDtest", hle__FDtest},
    {"SceLibm", "sin", hle_sin},
    {"SceLibm", "cos", hle_cos},
    {"SceLibm", "sqrt", hle_sqrt},
    {"SceLibm", "fabs", hle_fabs},
    {"SceLibm", "floor", hle_floor},
    {"SceLibc", "rand", hle_rand},
    {"SceLibc", "time", hle_time},
    {"SceLibc", "gmtime", hle_gmtime},
    {"SceLibc", "localtime", hle_gmtime},
    {"SceLibc", "__cxa_guard_acquire", hle_guard_acquire},
    {"SceLibc", "__cxa_guard_release", hle_guard_release},
    {"SceLibc", "__cxa_guard_abort", hle_ignore},
    {"SceLibc", "__cxa_pure_virtual", hle_zero},

    /* libkernel: services that a boot only needs to see succeed. A lock that always
     * succeeds is the correct answer while there is only ever one guest thread. */
    {"SceLibKernel", "sceKernelCreateLwMutex", hle_create_lw_mutex},
    {"SceLibKernel", "sceKernelLockLwMutex", hle_zero},
    {"SceLibKernel", "sceKernelLockLwMutexCB", hle_zero},
    {"SceLibKernel", "sceKernelUnlockLwMutex", hle_zero},
    {"SceLibKernel", "sceKernelUnlockLwMutex2", hle_zero},
    {"SceLibKernel", "sceKernelTryLockLwMutex", hle_zero},
    {"SceLibKernel", "sceKernelTryLockLwMutex_600", hle_zero},
    {"SceLibKernel", "sceKernelDeleteLwMutex", hle_zero},
    /* The same names live under SceThreadmgr and SceLibKernel depending on the caller. */
    {"SceThreadmgr", "sceKernelCreateLwMutex", hle_create_lw_mutex},
    {"SceThreadmgr", "sceKernelLockLwMutex", hle_zero},
    {"SceThreadmgr", "sceKernelUnlockLwMutex", hle_zero},
    {"SceThreadmgr", "sceKernelUnlockLwMutex2", hle_zero},
    {"SceThreadmgr", "sceKernelDeleteLwMutex", hle_zero},
    {"SceThreadmgr", "sceKernelChangeThreadVfpException", hle_zero},
    {"SceLibKernel", "sceKernelChangeThreadVfpException", hle_zero},
    {"SceDebugLed", "sceKernelSetGPO", hle_zero},

    /* The C library's own fast mem/str routines, which libkernel exports under its own
     * names: same semantics, different library. */
    {"SceLibKernel", "sceClibMspaceCreate", hle_mspace_create},
    {"SceLibKernel", "sceClibMspaceMalloc", hle_mspace_malloc},
    {"SceLibKernel", "sceClibMspaceCalloc", hle_mspace_calloc},
    {"SceLibKernel", "sceClibMspaceMemalign", hle_mspace_memalign},
    {"SceLibKernel", "sceClibMspaceRealloc", hle_mspace_realloc},
    {"SceLibKernel", "sceClibMspaceFree", hle_mspace_free},
    {"SceLibKernel", "sceClibMspaceDestroy", hle_mspace_destroy},
    {"SceLibKernel", "sceClibMspaceIsHeapEmpty", hle_mspace_is_empty},
    {"SceLibKernel", "sceClibMspaceMallocUsableSize", hle_mspace_usable_size},
    {"SceLibKernel", "sceClibMemset", hle_memset},
    {"SceLibKernel", "sceClibMemcpy", hle_memcpy},
    {"SceLibKernel", "sceClibMemmove", hle_memmove},
    {"SceLibKernel", "sceClibMemcmp", hle_memcmp},
    {"SceCommonDialog", "sceCommonDialogSetConfigParam", hle_zero},
    {"SceCommonDialog", "sceCommonDialogUpdate", hle_dialog_status_none},
    {"SceCommonDialog", "sceImeDialogGetStatus", hle_ime_dialog_get_status},
    {"SceCommonDialog", "sceImeDialogGetResult", hle_ime_dialog_get_result},
    {"SceCommonDialog", "sceImeDialogTerm", hle_ime_dialog_term},
    {"SceCommonDialog", "sceImeDialogAbort", hle_zero},
    {"SceCommonDialog", "sceImeDialogInit", hle_ime_dialog_init},
    {"SceFios2", "sceFiosInitialize", hle_fios_initialize},
    {"SceFios2", "sceFiosTerminate", hle_ignore},
    {"SceFios2", "sceFiosIOFilterAdd", hle_zero},
    {"SceFios2", "sceFiosIOFilterRemove", hle_zero},
    {"SceFios2", "sceFiosIOFilterPsarcDearchiver", hle_zero},
    {"SceFios2", "sceFiosCacheContainsFileSync", hle_zero},
    {"SceFios2", "sceFiosFHOpenSync", hle_fios_fh_open_sync},
    {"SceFios2", "sceFiosFHOpen", hle_fios_fh_open},
    {"SceFios2", "sceFiosFHReadSync", hle_fios_fh_read_sync},
    {"SceFios2", "sceFiosFHRead", hle_fios_fh_read},
    {"SceFios2", "sceFiosFHPreadSync", hle_fios_fh_pread_sync},
    {"SceFios2", "sceFiosFHPread", hle_fios_fh_pread},
    {"SceFios2", "sceFiosFHWriteSync", hle_fios_fh_write_sync},
    {"SceFios2", "sceFiosFHSeek", hle_fios_fh_seek},
    {"SceFios2", "sceFiosFHGetSize", hle_fios_fh_get_size},
    {"SceFios2", "sceFiosFHCloseSync", hle_fios_fh_close_sync},
    {"SceFios2", "sceFiosFHClose", hle_fios_fh_close},
    {"SceFios2", "sceFiosFileExistsSync", hle_fios_file_exists_sync},
    {"SceFios2", "sceFiosFileGetSizeSync", hle_fios_file_get_size_sync},
    {"SceFios2", "sceFiosArchiveMountSync", hle_fios_archive_mount_sync},
    {"SceFios2", "sceFiosArchiveGetMountBufferSizeSync", hle_fios_archive_get_mount_buffer_size},
    {"SceFios2", "sceFiosIsValidHandle", hle_fios_is_valid_handle},
    {"SceFios2", "sceFiosOpIsDone", hle_fios_op_is_done},
    {"SceFios2", "sceFiosOpGetActualCount", hle_fios_op_get_actual_count},
    {"SceFios2", "sceFiosOpGetRequestCount", hle_fios_op_get_request_count},
    {"SceFios2", "sceFiosOpGetError", hle_fios_op_get_error},
    {"SceFios2", "sceFiosOpDelete", hle_fios_op_delete},
    {"SceSysmem", "sceKernelAllocMemBlock", hle_alloc_mem_block},
    {"SceSysmem", "sceKernelFreeMemBlock", hle_free_mem_block},
    {"SceSysmem", "sceKernelGetMemBlockBase", hle_get_mem_block_base},
    {"SceSysmem", "sceKernelFindMemBlockByAddr", hle_find_mem_block_by_addr},
    {"SceLibKernel", "sceClibPrintf", hle_printf},
    {"SceLibKernel", "sceClibVprintf", hle_vprintf},
    {"SceLibKernel", "sceClibStrlen", hle_strlen},
    {"SceLibKernel", "sceClibStrncpy", hle_strncpy},
    {"SceLibKernel", "sceClibStrncat", hle_strcat},
    {"SceLibKernel", "sceClibStrnlen", hle_strlen},
    {"SceLibKernel", "sceClibStrchr", hle_strchr},
    {"SceLibKernel", "sceClibStrrchr", hle_strrchr},
    {"SceLibKernel", "sceClibStrstr", hle_strstr},
    {"SceLibKernel", "sceClibStrncasecmp", hle_strncasecmp},
    {"SceLibKernel", "sceClibStrcmp", hle_strcmp},

    /* libc: the rest of what a boot asks for. */
    {"SceLibc", "printf", hle_printf},
    {"SceLibc", "fprintf", hle_fprintf},
    {"SceLibc", "vprintf", hle_vprintf},
    {"SceLibc", "vsprintf", hle_vsprintf},
    {"SceLibc", "vsnprintf", hle_vsnprintf},
    {"SceLibc", "puts", hle_puts},
    {"SceLibc", "fputs", hle_fputs},
    {"SceLibc", "putchar", hle_putchar},
    {"SceLibc", "fwrite", hle_fwrite},
    {"SceLibc", "exit", hle_abort},
    {"SceLibc", "abort", hle_abort},
    {"SceLibc", "_exit", hle_abort},

    /* The C++ runtime's static initialisers. */
    {"SceLibstdcxx", "_ZNSt8ios_base4InitC1Ev", hle_ignore},
    {"SceLibstdcxx", "_ZNSt8ios_base4InitC2Ev", hle_ignore},
    {"SceLibstdcxx", "_ZNSt8ios_base4InitD1Ev", hle_ignore},
    {"SceLibstdcxx", "_ZNSt8ios_base4InitD2Ev", hle_ignore},
    {"SceLibstdcxx", "_ZNSt6_WinitC1Ev", hle_ignore},
    {"SceLibstdcxx", "_ZNSt6_WinitC2Ev", hle_ignore},

    /* Application services. A boot only needs to see them succeed. */
    {"SceAppUtil", "sceAppUtilInit", hle_zero},
    {"SceAppUtil", "sceAppUtilShutdown", hle_zero},
    {"SceAppUtil", "sceAppUtilDrmOpen", hle_apputil_drm_open},
    {"SceAppUtil", "sceAppUtilDrmClose", hle_apputil_drm_close},
    {"SceAppUtil", "sceAppUtilSystemParamGetInt", hle_system_param_get_int},
    {"SceAppUtil", "sceAppUtilSystemParamGetString", hle_system_param_get_string},
    {"SceNpManager", "sceNpManagerGetNpId", hle_np_manager_get_np_id},
    {"SceAppUtil", "sceAppUtilSaveDataSlotGetParam", hle_apputil_save_slot_get_param},
    {"SceAppUtil", "sceAppUtilSaveDataSlotSetParam", hle_apputil_save_slot_set_param},
    {"SceAppUtil", "sceAppUtilSaveDataSlotCreate", hle_apputil_save_slot_create},
    {"SceAppUtil", "sceAppUtilSaveDataDataSave", hle_apputil_data_save},
    {"SceAppUtil", "sceAppUtilSaveDataDataRemove", hle_apputil_data_remove},
    {"SceAppUtil", "sceAppUtilSaveDataGetQuota", hle_apputil_save_quota},
    {"SceCommonDialog", "sceMsgDialogInit", hle_msg_dialog_init},
    {"SceCommonDialog", "sceMsgDialogGetStatus", hle_msg_dialog_get_status},
    {"SceCommonDialog", "sceMsgDialogGetResult", hle_msg_dialog_get_result},
    {"SceCommonDialog", "sceMsgDialogTerm", hle_zero},
    {"SceCommonDialog", "sceMsgDialogAbort", hle_zero},
    {"SceIofilemgr", "sceIoGetstat", hle_io_getstat},
    {"SceLibKernel", "sceIoGetstat", hle_io_getstat},
    {"SceIofilemgr", "sceIoOpen", hle_io_open},
    {"SceLibKernel", "sceIoOpen", hle_io_open},
    {"SceIofilemgr", "sceIoRead", hle_io_read},
    {"SceLibKernel", "sceIoRead", hle_io_read},
    {"SceIofilemgr", "sceIoWrite", hle_io_write},
    {"SceLibKernel", "sceIoWrite", hle_io_write},
    {"SceIofilemgr", "sceIoClose", hle_io_close},
    {"SceLibKernel", "sceIoClose", hle_io_close},
    {"SceIofilemgr", "sceIoLseek", hle_io_lseek},
    {"SceLibKernel", "sceIoLseek", hle_io_lseek},
    {"SceIofilemgr", "sceIoLseek32", hle_io_lseek32},
    {"SceLibKernel", "sceIoLseek32", hle_io_lseek32},
    {"SceSysmodule", "sceSysmoduleLoadModule", hle_zero},
    {"SceSysmodule", "sceSysmoduleUnloadModule", hle_zero},
    {"SceSysmodule", "sceSysmoduleIsLoaded", hle_zero},
    {"SceScreenShot", "sceScreenShotSetParam", hle_zero},
    {"SceScreenShot", "sceScreenShotDisable", hle_zero},
    {"SceScreenShot", "sceScreenShotEnable", hle_zero},
    {"SceScreenShot", "sceScreenShotSetOverlayImage", hle_zero},
    {"SceScreenShot", "sceScreenShotDisableNotification", hle_zero},
    {"SceScreenShot", "sceScreenShotEnableNotification", hle_zero},

    /* Networking (SceNet, SceNetCtl) and PlayStation Network (SceNpManager) */
    {"SceNet", "sceNetInit", hle_net_init},
    {"SceNetCtl", "sceNetCtlInit", hle_net_ctl_init},
    {"SceNetCtl", "sceNetCtlInetGetInfo", hle_net_ctl_inet_get_info},
    {"SceNetCtl", "sceNetCtlTerm", hle_net_ctl_term},
    {"SceNetCtl", "sceNetCtlAdhocRegisterCallback", hle_netctl_adhoc_register},
    {"SceNetCtl", "sceNetCtlAdhocUnregisterCallback", hle_netctl_adhoc_unregister},
    {"SceNetCtl", "sceNetCtlInetRegisterCallback", hle_netctl_inet_register},
    {"SceNetCtl", "sceNetCtlInetUnregisterCallback", hle_netctl_inet_unregister},
    {"SceNetCtl", "sceNetCtlCheckCallback", hle_netctl_check_callback},
    {"SceNetCtl", "sceNetCtlAdhocGetState", hle_netctl_adhoc_get_state},
    {"SceNetCtl", "sceNetCtlInetGetState", hle_netctl_inet_get_state},
    {"SceNetCtl", "sceNetCtlAdhocGetResult", hle_netctl_adhoc_get_result},
    {"SceNetCtl", "sceNetCtlAdhocGetInAddr", hle_netctl_adhoc_get_in_addr},
    {"SceNetCtl", "sceNetCtlAdhocDisconnect", hle_netctl_adhoc_disconnect},
    {"SceCommonDialog", "sceNetCheckDialogInit", hle_netcheck_dialog_init},
    {"SceCommonDialog", "sceNetCheckDialogGetStatus", hle_netcheck_dialog_get_status},
    {"SceCommonDialog", "sceNetCheckDialogGetResult", hle_netcheck_dialog_get_result},
    {"SceCommonDialog", "sceNetCheckDialogTerm", hle_netcheck_dialog_term},
    {"SceNpManager", "sceNpInit", hle_np_init},
    {"SceNpManager", "sceNpGetServiceState", hle_np_get_service_state},
    {"SceNpCommon", "sceNpAuthInit", hle_np_auth_init},
    {"SceNpTrophy", "sceNpTrophyInit", hle_np_trophy_init},
    {"SceNpTrophy", "sceNpTrophyCreateContext", hle_np_trophy_create_context},
    {"SceNpTrophy", "sceNpTrophyCreateHandle", hle_np_trophy_create_handle},
    {"SceNpBasic", "sceNpBasicRegisterHandler", hle_np_zero},
    {"SceNpUtility", "sceNpLookupInit", hle_np_zero},
    {"SceNpUtility", "sceNpLookupCreateTitleCtx", hle_np_zero},
    {"SceNpUtility", "sceNpLookupCreateRequest", hle_np_zero},
    {"SceNpUtility", "sceNpLookupUserProfileAsync", hle_np_zero},
    {"SceCommonDialog", "sceNpTrophySetupDialogInit", hle_np_trophy_setup_dialog_init},
    {"SceCommonDialog", "sceNpTrophySetupDialogGetStatus", hle_np_trophy_setup_dialog_get_status},
    {"SceCommonDialog", "sceNpTrophySetupDialogGetResult", hle_np_trophy_setup_dialog_get_result},
    {"SceCommonDialog", "sceNpTrophySetupDialogTerm", hle_np_trophy_setup_dialog_term},

    /* Camera (SceCamera) */
    {"SceCamera", "sceCameraOpen", hle_camera_open},
    {"SceCamera", "sceCameraClose", hle_zero},
    {"SceCamera", "sceCameraStart", hle_zero},
    {"SceCamera", "sceCameraStop", hle_zero},
    {"SceCamera", "sceCameraRead", hle_zero},
    {"SceCamera", "sceCameraSetReverse", hle_zero},
    {"SceCamera", "sceCameraGetReverse", hle_camera_get_reverse},
    {"SceCamera", "sceCameraSetWhiteBalance", hle_zero},
    {"SceCamera", "sceCameraSetBacklight", hle_zero},

    /* Motion JPEG and JPEG Encoder (SceJpeg, SceJpegEnc) */
    {"SceJpegEncUser", "sceJpegEncoderGetContextSize", hle_jpeg_encoder_get_context_size},
    {"SceJpegEncUser", "sceJpegEncoderInit", hle_zero},
    {"SceJpegEncUser", "sceJpegEncoderEnd", hle_zero},
    {"SceJpegEncUser", "sceJpegEncoderSetOutputAddr", hle_zero},
    {"SceJpegEncUser", "sceJpegEncoderSetCompressionRatio", hle_zero},
    {"SceJpegEncUser", "sceJpegEncoderCsc", hle_zero},
    {"SceJpegEncUser", "sceJpegEncoderEncode", hle_zero},
    {"SceJpegEnc", "sceJpegEncoderGetContextSize", hle_jpeg_encoder_get_context_size},
    {"SceJpegEnc", "sceJpegEncoderInit", hle_zero},
    {"SceJpegEnc", "sceJpegEncoderEnd", hle_zero},
    {"SceJpegEnc", "sceJpegEncoderSetOutputAddr", hle_zero},
    {"SceJpegEnc", "sceJpegEncoderSetCompressionRatio", hle_zero},
    {"SceJpegEnc", "sceJpegEncoderCsc", hle_zero},
    {"SceJpegEnc", "sceJpegEncoderEncode", hle_zero},
    {"SceJpegUser", "sceJpegInitMJpeg", hle_zero},
    {"SceJpegUser", "sceJpegFinishMJpeg", hle_zero},
    {"SceJpegUser", "sceJpegDecodeMJpeg", hle_zero},
    {"SceJpeg", "sceJpegInitMJpeg", hle_zero},
    {"SceJpeg", "sceJpegFinishMJpeg", hle_zero},
    {"SceJpeg", "sceJpegDecodeMJpeg", hle_zero},

    /* Photo Export and Shutter Sound */
    {"ScePhotoExport", "scePhotoExportFromData", hle_zero},
    {"SceShutterSound", "sceShutterSoundPlay", hle_zero},
};


const HleEntry* hle_lookup(const char* library, const char* name) {
    for (size_t index = 0; index < sizeof hle_entries / sizeof hle_entries[0]; index++) {
        if (strcmp(hle_entries[index].library, library) == 0 &&
            strcmp(hle_entries[index].name, name) == 0) {
            return &hle_entries[index];
        }
    }
    /* SceNgs (ngs.c) and the movie path (video.c) are subsystems of their own and carry their own
     * tables, so their imports stay with their implementations. This table wins a name that
     * appears in both. */
    for (size_t index = 0; ngs_entries[index].name != NULL; index++) {
        if (strcmp(ngs_entries[index].library, library) == 0 &&
            strcmp(ngs_entries[index].name, name) == 0) {
            return &ngs_entries[index];
        }
    }
    for (size_t index = 0; net_entries[index].name != NULL; index++) {
        if (strcmp(net_entries[index].library, library) == 0 &&
            strcmp(net_entries[index].name, name) == 0) {
            return &net_entries[index];
        }
    }
    for (size_t index = 0; np_entries[index].name != NULL; index++) {   /* online-33: online-only answers, -1 offline */
        if (strcmp(np_entries[index].library, library) == 0 &&
            strcmp(np_entries[index].name, name) == 0) {
            return &np_entries[index];
        }
    }
    for (size_t index = 0; video_entries[index].name != NULL; index++) {
        if (strcmp(video_entries[index].library, library) == 0 &&
            strcmp(video_entries[index].name, name) == 0) {
            return &video_entries[index];
        }
    }
    for (size_t index = 0; audiodec_entries[index].name != NULL; index++) {
        if (strcmp(audiodec_entries[index].library, library) == 0 &&
            strcmp(audiodec_entries[index].name, name) == 0) {
            return &audiodec_entries[index];
        }
    }
    return NULL;
}
