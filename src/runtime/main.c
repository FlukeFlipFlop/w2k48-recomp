// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

#ifndef _GNU_SOURCE
#define _GNU_SOURCE   /* pthread_setname_np, pthread_timedjoin_np (D71 runner groups) */
#endif
/* Driver for the recompiled guest.
 *
 * This is the smallest thing that can run lifted code, and it exists to answer one
 * question: does the translation execute? It
 *
 *   - maps the flat 4 GB guest memory (PLAN.md D06) and loads the decrypted ELF's
 *     PT_LOAD segments into it, so guest addresses mean what the guest thinks they mean;
 *   - starts the dispatcher at a given location (the ELF entry point by default) with a
 *     plausible stack, since the real kernel would have provided one;
 *   - looks up each next location in the generated block table, or in the import table
 *     (the HLE surface), and reports every import call;
 *   - stops on an unmapped location, an unimplemented IR opcode, a block budget, or the
 *     guest asking for something we do not model yet.
 *
 * Usage: w2048-recomp <eboot.elf> [--entry HEX] [--sp HEX] [--blocks N] [--trace N]
 *                     [--quiet]
 */
#include <elf.h>
#include <errno.h>
#include <limits.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <pthread.h>
#include <arpa/inet.h>
#include <signal.h>

#include "paths.h"
#include "guest.h"
#include "guest_blocks.h"
#include "hle.h"
#include "thread.h"
#include "gxm.h"
#include "gxm_live.h"
#include "fios.h"
#include "net.h"
#include "memory.h"
#include "profiler.h"
#include "guest_imports.h"
#include "np.h"
#include "audio_device.h"
/* The semantic-overlay table the dispatcher prefers over the mechanical emission. Included by
 * relative path so the runtime's include paths do not have to know about a sibling directory. */
#include "../overlays/overlays.h"

typedef struct {
    u32 address;
    const char* library;
    const char* name;
    u64 calls;
    u32 first_caller;
    u32 nid;
    const HleEntry* hle;         /* resolved once: NULL when the runtime cannot answer */
    u8 tt_bucket;                /* W2048_TRACE_THREAD_TIME: the bucket an HLE call is charged to */
    u8 lock_class;               /* HLE_LOCK_*: which kernel locks an answer of this import holds (D71) */
    u64 errs;                    /* W2048_TRACE_LOADCENSUS: calls that returned 0xFFFFFFFF or 0x80xxxxxx (SCE error) */
    u32 last_err;
    u64 snap_calls, snap_errs;   /* totals at the previous load-boundary snapshot */
} ImportState;
/* Locks held while an HLE handler runs (D71, thread.h "locks"): none for the libraries whose state is
 * private to one thread of control or has its own lock (libc string/math, audio, net, NGS, video decoders,
 * input), the BKL for the kernel families (threads, sync objects, fios and file tables, save data, memory
 * blocks, time, the common dialogs), BKL then gxm mutex for SceGxm and the display calls. `SceDebugLed::sceKernelSetGPO` stays
 * lock-free on purpose: it is `hle_zero` (and answered inline in the dispatcher), no state. Chosen once per import at start-up. */
enum { HLE_LOCK_NONE = 0, HLE_LOCK_BKL = 1, HLE_LOCK_GXM = 2 };
static inline void hle_run_locked(const ImportState* import, GuestCtx* c) {
    if (__builtin_expect(g_bkl_prof_on, 0)) {
        /* W2048_TRACE_BKL: the next outermost BKL hold (taken just below) belongs to this import. */
        if (import->lock_class == HLE_LOCK_NONE) {
            guest_bkl_prof_count(import->library, import->name);
        } else {
            guest_bkl_prof_tag(import->library, import->name);
        }
    }
    switch (import->lock_class) {
    case HLE_LOCK_BKL:
        guest_bkl_lock();
        import->hle->impl(c);
        guest_bkl_unlock();
        break;
    case HLE_LOCK_GXM:
        guest_bkl_lock();
        guest_gxm_lock();
        import->hle->impl(c);
        guest_gxm_unlock();
        guest_bkl_unlock();
        break;
    default:
        import->hle->impl(c);
        break;
    }
}
static u8 import_lock_class(const char* lib, const char* name) {
    if (strcmp(lib, "SceGxm") == 0 || strcmp(lib, "SceDisplay") == 0 || strcmp(lib, "SceDisplayUser") == 0) {
        return HLE_LOCK_GXM;
    }
    if (strcmp(lib, "SceSysmem") == 0 && strcmp(name, "sceKernelAllocMemBlock") == 0) {
        return HLE_LOCK_NONE;   /* memory.c's own lock; the zero fill (up to tens of ms) must not hold the BKL (D71 part 0) */
    }
    if (strcmp(lib, "SceLibKernel") == 0 || strcmp(lib, "SceThreadmgr") == 0 || strcmp(lib, "SceFios2") == 0 ||
        strcmp(lib, "SceIofilemgr") == 0 || strcmp(lib, "SceAppUtil") == 0 || strcmp(lib, "SceSysmem") == 0 ||
        strcmp(lib, "SceProcessmgr") == 0 || strcmp(lib, "SceFiber") == 0 || strcmp(lib, "SceSysmodule") == 0 ||
        strcmp(lib, "SceAppMgrUser") == 0 ||
        /* The dialog families keep their state in statics (ime_dialog, the msg/netcheck/trophy-setup dialogs) that an Init
         * on one runner and a GetStatus/Update on the other both touch, and GetStatus writes the guest's text buffer: BKL.
         * (task-100: sceImeDialogGetStatus and sceCommonDialogUpdate were polled from group 1 with no lock.) */
        strcmp(lib, "SceCommonDialog") == 0) {
        return HLE_LOCK_BKL;
    }
    if (strcmp(lib, "SceLibc") == 0) {
        /* The pure string/memory functions, the allocator (its own lock) and qsort (the comparator runs
         * with every lock released) are the hot calls and touch no shared table. Everything else in
         * SceLibc has a static buffer or table behind it (the print staging area, rand/srand, strtok, the
         * time buffers, the static-guard table, atexit): BKL. */
        static const char* const lock_free[] = {
            "strlen", "strcmp", "strcasecmp", "strncasecmp", "strncmp", "strcpy", "strncpy", "strcat",
            "strncat", "strchr", "strrchr", "strstr", "memcpy", "memmove", "memset", "memcmp", "memchr",
            "bzero", "malloc", "calloc", "realloc", "free", "ldiv", "atoi", "qsort", NULL};
        for (int k = 0; lock_free[k] != NULL; k++) {
            if (strcmp(name, lock_free[k]) == 0) {
                return HLE_LOCK_NONE;
            }
        }
        return HLE_LOCK_BKL;
    }
    return HLE_LOCK_NONE;
}
/* W2048_TRACE_BOOT_TASKS=1 (src/overlays/boot_tasks.c): while the boot online-task list has a current
 * task, an import that answers -1 or has no implementation is printed once per (import, task). One int
 * test when the switch is off. */
int boot_tasks_trace_on;
void boot_tasks_note_import(const char* lib, const char* name, u32 r0, int unmapped, u32 lr);
static void import_note_result(ImportState* im, u32 r0) {
    if (r0 == 0xFFFFFFFFu || (r0 >= 0x80000000u && r0 < 0x81000000u)) { im->errs++; im->last_err = r0; }
}

/* The state a thread is in, as one number, for the spin detector's stop rule: the registers,
 * the CPSR, the FPSCR and the Thumb flag, with the PC - and, deliberately, the two things
 * outside the guest's own registers that a loop can still be making progress through:
 *
 *   * `imports_called`: a wait loop that asks the HLE layer something every time round - the
 *     display-queue thread polling `sceDisplayGetVcount` for the next vblank, which is exactly
 *     the shape of loop this game has - leaves its registers identical between iterations while
 *     it is *waiting*, and the wait ends when the clock behind the answer moves. A loop like
 *     that is not stuck, and counting the calls is what says so;
 *   * `switches`: a thread that is waiting for another one to get somewhere has the same
 *     registers every time round too. If the scheduler is switching between turns, something
 *     else is running, and the thread may be waiting for it; if nothing else runs, whatever it
 *     is waiting for can never be published.
 *
 * FNV-1a is enough: a collision would also have to survive the repeat requirement, which makes
 * it far less likely than the loop the rule is looking for. */
static u64 spin_signature(const GuestCtx* ctx, u32 pc, u64 imports_called, u64 switches) {
    const u64 words[22] = {ctx->r[0],  ctx->r[1],  ctx->r[2],  ctx->r[3],  ctx->r[4],
                           ctx->r[5],  ctx->r[6],  ctx->r[7],  ctx->r[8],  ctx->r[9],
                           ctx->r[10], ctx->r[11], ctx->r[12], ctx->r[13], ctx->r[14],
                           ctx->r[15], ctx->cpsr,  ctx->fpscr,  ctx->t,     pc,
                           imports_called, switches};
    u64 hash = 1469598103934665603ull;
    for (int i = 0; i < 22; i++) {
        hash = (hash ^ words[i]) * 1099511628211ull;
    }
    return hash;
}

/* The hang detector: a thread that stays inside one small stretch of code for a long time is
 * worth telling the reader about, and a thread that can *never* leave it is worth stopping for:
 * a hang that silently burns the whole budget is the most expensive thing this driver can do
 * (it costs a run and says nothing), but a long loop is not the same thing as a stuck one.
 *
 * The counting has to be *per thread*: the scheduler takes a spinning thread out at the end of
 * every slice, so a shared counter restarts with each switch and never reaches a threshold -
 * which is exactly how a real hang (a division by zero, below) hid from the first version of
 * this check. */
#define SPIN_SLOTS 64
#define SPIN_RING 32
#define SPIN_HISTORY 64      /* turn-boundary states remembered, per thread */
#define SPIN_BACKSTOP 100    /* x spin_limit: stop even when no state has repeated */

typedef struct {
    u32 id;
    u32 ring[SPIN_RING];    /* the addresses this thread ran most recently */
    u32 at;                 /* where the next one goes */
    u32 filled;             /* how many of the ring are valid */
    u32 warned;             /* the long-loop warning has been printed for this thread */
    u64 blocks;             /* consecutive blocks that stayed inside a few addresses */
    u64 signature[SPIN_HISTORY];  /* the state at each recent turn of the ring */
    u32 signature_at;
    u32 signature_filled;
    u32 repeats;            /* turns whose state was one already recorded */
    u32 hang_pc;            /* where that state was first seen */
} SpinState;

static SpinState spin[SPIN_SLOTS];

/* One sample: the address the thread is at, and how many blocks that sample stands for. On the
 * block-by-block path a sample is one block; a function-level chain runs hundreds of blocks
 * between two dispatches, so it contributes its entry and its exit and charges its block count
 * to them - without the weight, a hang would be measured in dispatches rather than blocks and
 * the `spin_limit` in blocks would mean something different in the two shapes.
 *
 * A ring that turns over with no more than four distinct addresses is a thread that is not
 * being *called* from anywhere (a busy thread's recent addresses keep changing); if the whole
 * architectural state at a turn is one that was already recorded, and execution here is
 * deterministic, the thread will come back to it forever. */
static void spin_sample(u64 thread_id, const GuestCtx* ctx, u32 pc, u32 weight,
                        u64 imports_called, u64 switches) {
    SpinState* const state = &spin[thread_id & (SPIN_SLOTS - 1)];
    if (state->id != thread_id) {
        memset(state, 0, sizeof *state);
        state->id = (u32)thread_id;
    }
    state->ring[state->at % SPIN_RING] = pc;
    state->at++;
    state->blocks += weight;
    if (state->filled < SPIN_RING) {
        state->filled++;
    }
    /* Recomputing this every block would cost more than the translation does, and the answer
     * only changes when the ring is a whole turn older. */
    if (state->filled == SPIN_RING && (state->at % SPIN_RING) == 0) {
        u32 distinct = 0;
        for (u32 i = 0; i < SPIN_RING && distinct <= 4; i++) {
            u32 seen = 0;
            for (u32 k = 0; k < i; k++) {
                if (state->ring[k] == state->ring[i]) {
                    seen = 1;
                    break;
                }
            }
            if (!seen) {
                distinct++;
            }
        }
        /* A stuck thread runs out of four addresses and stays there; a thread that is merely
         * busy is *called* from outside its hot function all the time, so its recent addresses
         * keep changing. The distinction matters: the first version of this check read a hot
         * function as a hang and stopped a healthy run. */
        if (distinct <= 4) {
            /* ... and the second distinction, which is the one that decides: a thread inside a
             * few addresses is either walking something (a buffer, a counter) or going round in
             * circles. Walking changes the state on every turn of the ring; a circle comes back
             * to a state it has already been in, and because execution here is deterministic it
             * will come back to it forever. So the state at each turn is remembered, and a state
             * that repeats twice in a row is a loop this thread cannot leave. */
            const u64 signature = spin_signature(ctx, pc, imports_called, switches);
            int seen = 0;
            for (u32 i = 0; i < state->signature_filled; i++) {
                if (state->signature[i] == signature) {
                    seen = 1;
                    break;
                }
            }
            state->signature[state->signature_at % SPIN_HISTORY] = signature;
            state->signature_at++;
            if (state->signature_filled < SPIN_HISTORY) {
                state->signature_filled++;
            }
            if (seen) {
                if (state->repeats == 0) {
                    state->hang_pc = pc;
                }
                state->repeats++;
            } else {
                state->repeats = 0;
            }
        } else {
            state->blocks = 0;
            /* A different stretch of code: nothing remembered here is a repeat. */
            state->signature_at = 0;
            state->signature_filled = 0;
            state->repeats = 0;
        }
    }
}

/* ---------------------------------------------------------------- snapshot capture */
/* The block-level differential (tools/blockdiff, docs/notes/block-differential.md) replays a
 * guest state through dynarmic's JIT and through the compiled C, so it needs that state
 * written down: the registers and flags as text, the memory as the pages the run has
 * actually touched. A page the run never touched is a zero page here and in the reader's
 * fresh mapping alike, so a sparse copy of the region is exact and a full-file-sized one
 * would only be 4 GB of nothing.
 *
 * The dump stops the run after recording --snapshot-trail more blocks, so taking one costs
 * seconds and a chain step can be checked against what the run itself did. */

typedef struct {
    FILE* file;                  /* open from the dump until the trail is complete */
    u64 trail_left;
    u64 trail_total;
} SnapshotTrail;

static SnapshotTrail snapshot_trail;

/* Every 32 MB of address space per mincore() call, one byte of answer per page. */
static void snapshot_write_memory(FILE* out, const u8* memory, u64 size) {
    const u64 page = 4096;
    const u64 pages = size / page;
    const u64 chunk = 8192;
    unsigned char* resident = malloc(chunk);
    if (resident == NULL) {
        fprintf(stderr, "snapshot: cannot allocate a residency map\n");
        return;
    }
    u64 count = 0;
    for (u64 first = 0; first < pages; first += chunk) {
        const u64 n = (pages - first < chunk) ? (pages - first) : chunk;
        if (mincore((void*)(uintptr_t)(memory + first * page), n * page, resident) != 0) {
            break;
        }
        for (u64 i = 0; i < n; i++) {
            if (!(resident[i] & 1)) {
                continue;
            }
            const u8* bytes = memory + (first + i) * page;
            for (u64 b = 0; b < page; b++) {
                if (bytes[b] != 0) {
                    count++;
                    break;
                }
            }
        }
    }
    fprintf(out, "pages %llu\n", (unsigned long long)count);
    for (u64 first = 0; first < pages; first += chunk) {
        const u64 n = (pages - first < chunk) ? (pages - first) : chunk;
        if (mincore((void*)(uintptr_t)(memory + first * page), n * page, resident) != 0) {
            break;
        }
        for (u64 i = 0; i < n; i++) {
            if (!(resident[i] & 1)) {
                continue;
            }
            const u64 address = (first + i) * page;
            const u8* bytes = memory + address;
            u64 b = 0;
            for (; b < page; b++) {
                if (bytes[b] != 0) {
                    break;
                }
            }
            if (b == page) {
                continue;
            }
            const u32 address32 = (u32)address;
            fwrite(&address32, sizeof address32, 1, out);
            fwrite(bytes, 1, page, out);
        }
    }
    free(resident);
}

/* A u128 extension register, as four words: the runtime keeps one slot per register number
 * and the reader rebuilds dynarmic's byte-addressed view from this. */
static void snapshot_write_ext(FILE* out, int index, u128 value) {
    fprintf(out, "ext %d %08x%08x%08x%08x\n", index, (u32)value, (u32)(value >> 32),
            (u32)(value >> 64), (u32)(value >> 96));
}

static void snapshot_take(const char* path, const GuestThread* thread, const GuestCtx* ctx,
                          u64 location, u64 blocks_run, const u8* memory, u64 memory_size,
                          u64 trail) {
    FILE* out = fopen(path, "wb");
    if (out == NULL) {
        fprintf(stderr, "snapshot: cannot write %s\n", path);
        return;
    }
    fprintf(out, "W2048-SNAPSHOT-1\n");
    fprintf(out, "thread_id %08x\n", thread ? thread->id : 0);
    fprintf(out, "thread_name %s\n", thread ? thread->name : "?");
    fprintf(out, "blocks_run %llu\n", (unsigned long long)blocks_run);
    fprintf(out, "instructions_run %llu\n",
            (unsigned long long)guest_threads_total_instructions());
    fprintf(out, "location %016llx\n", (unsigned long long)location);
    fprintf(out, "pc %08x\n", (u32)(location & 0xFFFFFFFFu));
    fprintf(out, "thumb %d\n", (int)((location >> 32) & 1u));
    fprintf(out, "cpsr %08x\n", ctx->cpsr);
    fprintf(out, "fpscr %08x\n", ctx->fpscr);
    fprintf(out, "t %d\n", ctx->t);
    fprintf(out, "check_bit %d\n", ctx->check_bit);
    fprintf(out, "halt %d\n", ctx->halt);
    fprintf(out, "exclusive_tag %08x\n", ctx->exclusive_tag);
    for (int i = 0; i < 16; i++) {
        fprintf(out, "r %d %08x\n", i, ctx->r[i]);
    }
    for (int i = 0; i < 32; i++) {
        snapshot_write_ext(out, i, ctx->ext[i]);
    }
    fprintf(out, "trail %llu\n", (unsigned long long)trail);
    snapshot_write_memory(out, memory, memory_size);
    fflush(out);
    snapshot_trail.file = out;
    snapshot_trail.trail_left = trail;
    snapshot_trail.trail_total = trail;
}

/* The state at the *entry* of the next block, one line each: the trace the differential's
 * chain is checked against. Returns 1 when the trail is complete, which is when the run
 * should stop. */
static int snapshot_trail_line(u64 location, const GuestCtx* ctx) {
    FILE* out = snapshot_trail.file;
    if (out == NULL || snapshot_trail.trail_left == 0) {
        return 0;
    }
    fprintf(out, "trail_at %016llx %08x %08x %d", (unsigned long long)location, ctx->cpsr,
            ctx->fpscr, ctx->t);
    for (int i = 0; i < 16; i++) {
        fprintf(out, " %08x", ctx->r[i]);
    }
    fprintf(out, "\n");
    snapshot_trail.trail_left--;
    if (snapshot_trail.trail_left != 0) {
        return 0;
    }
    fprintf(out, "end\n");
    fclose(out);
    snapshot_trail.file = NULL;
    fprintf(stderr, "  snapshot: %llu block trail recorded\n",
            (unsigned long long)snapshot_trail.trail_total);
    return 1;
}

static ImportState imports[GUEST_IMPORT_COUNT];

/* Every block asks whether its PC is an import stub, and 99 % of the answer is "no". The 607 stubs
 * occupy one 21 KB window (guest_imports[] is sorted by address), so a single unsigned range test
 * answers it and the binary search only runs inside the window. Set up beside `imports[]`. */
static u32 import_window_low;
static u32 import_window_span;

static int pc_in_import_window(u32 pc) {
    return pc - import_window_low <= import_window_span;
}

/* The debug LED. During asset loading the game blinks it - `SceDebugLed::sceKernelSetGPO` - over a
 * million times, and the import's HLE is `hle_zero`: answer 0 and touch nothing. The generic path
 * costs a range test, a binary search over the 607 imports and an indirect call; a dedicated branch
 * that counts the call and returns to the link register makes the LED free. The address is resolved
 * from the import table by name at startup, so nothing in the code is specific to this image. */
static u32 led_import_address;      /* 0 when this image has no sceKernelSetGPO */
static ImportState* led_import;

/* The per-block switches are read once before the loop rather than lazily inside it, so each block
 * tests a bool instead of a getenv.
 *   - `import_call_trace_limit` from `W2048_TRACE_IMPORT_CALLS=<n>`: the LED fast path must not run
 *     while it is set, or the per-call trace would lose that import's lines;
 *   - `trace_block_active` from `W2048_TRACE_BLOCK=<addr>`: the register dump's setup (four slots,
 *     two env reads) is otherwise per-block work for nothing. */
static int import_call_trace_limit;
static int trace_block_active;

static void per_block_switches_init(void) {
    static int done;
    if (done != 0) {
        return;
    }
    done = 1;
    const char* const val = getenv("W2048_TRACE_IMPORT_CALLS");
    if (val != NULL && val[0] != '\0') {
        import_call_trace_limit = atoi(val);
        if (import_call_trace_limit < 0) {
            import_call_trace_limit = 0;
        }
    }
    const char* const block = getenv("W2048_TRACE_BLOCK");
    trace_block_active = (block != NULL && block[0] != '\0') ? 1 : 0;
}

/* W2048_TRACE_LOADCENSUS=1 (default off, log only): called from the `race:` line (fios.c), i.e. once per
 * track load. Prints, per import whose call count moved since the previous snapshot, the calls and
 * error-looking results (0xFFFFFFFF / 0x80xxxxxx) in that window: `[loadcensus] load=N lib::name calls=D errs=E lasterr=0x...`.
 * Counts are racy against other guest threads (cooperative scheduling makes that benign). */
void hle_load_census(int load) {
    static int on = -1;
    if (on < 0) { const char* e = getenv("W2048_TRACE_LOADCENSUS"); on = (e && e[0] && e[0] != '0'); }
    if (!on) return;
    for (int i = 0; i < GUEST_IMPORT_COUNT; i++) {
        ImportState* im = &imports[i];
        if (im->calls == im->snap_calls && im->errs == im->snap_errs) continue;
        fprintf(stderr, "[loadcensus] load=%d %s::%s calls=%llu errs=%llu lasterr=0x%08x\n", load, im->library, im->name,
                (unsigned long long)(im->calls - im->snap_calls), (unsigned long long)(im->errs - im->snap_errs), im->last_err);
        im->snap_calls = im->calls; im->snap_errs = im->errs;
    }
    fprintf(stderr, "[loadcensus] load=%d END\n", load);
}

/* `W2048_TRACE_IMPORT_CENSUS=<n>`: print the n most-called imports of each kind instead of the
 * top 15. Fifteen rows show the shape of a boot; they do not answer "was this import called at
 * all", and an unanswered import that is never called is not a bug to fix. (Not
 * `W2048_TRACE_IMPORTS`, which is the libc-edge warning switch in hle.c.) */
static int import_report_cap(int fallback) {
    const char* const env = getenv("W2048_TRACE_IMPORT_CENSUS");
    if (env == NULL || env[0] == '\0') {
        return fallback;
    }
    const int value = atoi(env);
    return value > 0 ? value : fallback;
}

/* Print the most-called imports that either have an implementation (`want_answered`) or do
 * not, and drop them from the counts so the caller can print the other kind. The second list
 * is the HLE to-do list in the order the game asks. */
static void report_imports(int want_answered, int cap) {
    for (int pass = 0; pass < cap; pass++) {
        int best = -1;
        for (int i = 0; i < GUEST_IMPORT_COUNT; i++) {
            if (imports[i].calls == 0) continue;
            if ((imports[i].hle != NULL) != want_answered) continue;
            if (best < 0 || imports[i].calls > imports[best].calls) best = i;
        }
        if (best < 0) break;
        fprintf(stderr, "  %6llu  %s::%s  (first from 0x%08x)\n",
                (unsigned long long)imports[best].calls, imports[best].library,
                imports[best].name, imports[best].first_caller);
        imports[best].calls = 0;
    }
}

/* Three counters the whole run shares, which is why they are not locals of the dispatcher:
 * `hle_call_import` answers imports for the function-level C emission
 * (src/recompiler/emit_fn_c.py, W2048_FN_DISPATCH=1) in the middle of a chain of C calls, and
 * has to account for them exactly as the dispatcher's own import path does. */
/* Per host thread (D71 runner groups): each runner counts its own blocks, so its slice, chain-length and progress
 * arithmetic never reads a value the other runner is writing. The main thread's copy is what a single-runner run
 * reports; a second runner adds its totals to `rt_totals` when it ends (see runner_main) and the summary sums them. */
static _Thread_local u64 blocks_run;     /* blocks executed: lifted blocks *and* import stubs */
static int fn_dispatch;                  /* W2048_FN_DISPATCH=1 and nothing that needs blocks */
/* W2048_FN_LIMIT=<hex>: only chain into an emitted function entered below that address. A bisect
 * over this finds the one function whose chained execution diverges from the block-by-block run;
 * a limit below the lowest emission makes the hybrid run a plain block run. */
static u32 fn_limit;
static u64 fn_trace_from, fn_trace_to;   /* W2048_TRACE_FN window, in blocks */
static int trace_fn;                     /* W2048_TRACE_FN=1: report the function dispatch */
static _Thread_local u64 fn_calls;       /* guest_fn_* calls made ... */
static _Thread_local u64 fn_blocks;      /* ... the blocks they ran ... */
static _Thread_local u64 fn_yields;      /* ... and how many of them left the thread not running */
static _Thread_local u64 fn_imports;     /* import stubs answered inside a chain */
/* The second runner's totals, added once when it ends (u64 atomics). */
static struct { u64 blocks_run, imports_called, imports_by_hle, fn_calls, fn_blocks, fn_yields, fn_imports; } rt_totals;
#if !W2048_RELEASE
/* W2048_TRACE_HOPS=1 (E1 census): every chain end the dispatcher sees, aggregated by
 * (entered, returned-or-r15, lr, flags), over the window blocks_run >= W2048_TRACE_HOPS_FROM.
 * Dumped to W2048_TRACE_HOPS_OUT (default stderr) at exit: classified offline by
 * tools/hops_census.py. Reference-only; the release profile compiles it out. */
typedef struct { u32 entered, target, lr, flags; u64 count, ran; } HopRec;
#define HOP_SLOTS (1u << 20)
static HopRec* hop_tab;
static int hops_on;
static u32 hops_from_frame;
static u64 hops_from, hops_total, hops_first_blocks, hops_last_blocks;
static u32 hops_first_vb, hops_last_vb, hops_dropped, hops_first_fb, hops_last_fb;
static void hop_record(u32 entered, u32 target, u32 lr, u32 flags, u64 ran) {
    if (hops_total++ == 0) { hops_first_vb = guest_vblank_count(); hops_first_fb = hle_display_count(); hops_first_blocks = blocks_run; }
    hops_last_vb = guest_vblank_count(); hops_last_fb = hle_display_count(); hops_last_blocks = blocks_run;
    u32 h = entered; h = h * 2654435761u + target; h = (h ^ (h >> 15)) * 2246822519u + lr; h = (h ^ (h >> 13)) * 3266489917u + flags; h ^= h >> 16;
    u32 slot = h & (HOP_SLOTS - 1);
    for (u32 probe = 0; probe < 256; probe++, slot = (slot + 1) & (HOP_SLOTS - 1)) {
        HopRec* r = &hop_tab[slot];
        if (r->count == 0) { r->entered = entered; r->target = target; r->lr = lr; r->flags = flags; }
        if (r->entered == entered && r->target == target && r->lr == lr && r->flags == flags) {
            r->count++; r->ran += ran; return;
        }
    }
    hops_dropped++;
}
static void hops_dump(void) {
    if (!hops_on) return;
    hops_on = 0;                 /* once: the report path and atexit both call it */
    const char* const path = getenv("W2048_TRACE_HOPS_OUT");
    FILE* f = path ? fopen(path, "w") : stderr;
    if (!f) f = stderr;
    fprintf(f, "hops: total %llu first_vblank %u last_vblank %u first_block %llu last_block %llu dropped %u first_frame %u last_frame %u\n",
            (unsigned long long)hops_total, hops_first_vb, hops_last_vb,
            (unsigned long long)hops_first_blocks, (unsigned long long)hops_last_blocks, hops_dropped, hops_first_fb, hops_last_fb);
    for (u32 i = 0; i < HOP_SLOTS; i++) {
        const HopRec* r = &hop_tab[i];
        if (r->count) fprintf(f, "hop %08x %08x %08x %u %llu %llu\n", r->entered, r->target, r->lr, r->flags,
                              (unsigned long long)r->count, (unsigned long long)r->ran);
    }
    if (f != stderr) fclose(f);
}
#endif
/* How many blocks one guest_fn_* call may run before it has to hand back: a bound, not a rate.
 * The chain never steps over the budget or the slice (it is measured to them), so this only
 * decides how often the loop's own checks - the quit flag, the progress print - get a turn. */
#define FN_CHAIN_MAX 4096u
/* W2048_FN_CHAIN=<n>: the bound above, for measuring what a chain costs. 1 makes every chained
 * block its own chain, which is the overhead-only case; the default is the useful one. */
static u64 fn_chain_max = FN_CHAIN_MAX;
static _Thread_local u64 imports_called; /* import stub executions */
static _Thread_local u64 imports_by_hle; /* ... of which the HLE layer answered */

/* The import table is sorted by address. */
static ImportState* import_by_address(u32 address) {
    int low = 0, high = (int)GUEST_IMPORT_COUNT - 1;
    while (low <= high) {
        const int middle = (low + high) / 2;
        if (imports[middle].address == address) return &imports[middle];
        if (imports[middle].address < address) {
            low = middle + 1;
        } else {
            high = middle - 1;
        }
    }
    return NULL;
}

/* ------------------------------------------------- the function-level emission */

/* `src/recompiler/emit_fn_c.py` emits a guest function as *one* C function
 * (`u64 guest_fn_<entry>(GuestCtx*, u64 entry_loc)`) whose interior branches are gotos, and
 * `guest_fn_table.c` indexes every block location those functions own. `W2048_FN_DISPATCH=1`
 * runs them through that index instead of one lifted block at a time; the block dispatcher is
 * still there for every location the batch does not hold, so the two are mixed freely.
 *
 * The reference is weak on purpose: a runtime linked without the batch (a test, or a build
 * before the emitter has run) keeps the block-by-block path and the switch says why. */
GuestFn guest_fn_lookup(u64 location) __attribute__((weak));
/* What the linked batch holds, for the W2048_TRACE_FN report. Weak with the rest: 0 when there
 * is no batch. */
void guest_fn_table_stats(unsigned* functions, unsigned* locations) __attribute__((weak));

/* ------------------------------------------------------------- semantic overlays */
/* `src/overlays/` holds hand-written C for a guest function (Phase 2). It reaches the runtime
 * through the *linker*: an overlay defines `guest_fn_<entry>` strong, which replaces the weak
 * mechanical function of the same name for the table below and for every direct call site alike
 * (src/overlays/overlays.h has the contract, and `guest_fn_gen_<entry>` is the alias that still
 * names the mechanical body). What is left for the dispatcher is the switch and the report:
 * `W2048_OVERLAY_LIMIT=<hex>` is read by every overlay wrapper, so 0 turns them all off and any
 * other value bisects by address without a rebuild. These are weak so a build with no overlays in
 * it links and reports nothing. */
u32 overlay_limit = OVERLAY_LIMIT_ALL;
extern GuestOverlayEntry guest_overlays[] __attribute__((weak));
extern const unsigned guest_overlay_count __attribute__((weak));
extern GuestOverlayEntry* guest_overlays_private __attribute__((weak));
extern unsigned guest_overlay_private_count __attribute__((weak));
extern u64 guest_overlay_calls __attribute__((weak));
extern u64 guest_overlay_delegated __attribute__((weak));

/* The chain start is a hot, tiny set of locations: a binary search over the whole table costs
 * ~17 scattered probes per chain, and a chain of a dozen blocks pays that every time. The block
 * dispatcher has the same problem and answers it the same way (block_cache above), so this is
 * the same direct-mapped cache over the same kind of key - the whole location - with the
 * negative answer cached too, because "not in the batch" is the common case. */
/* 16,384 slots x 24 bytes = 384 KB, against a generated table of 222k rows (3.5 MB) and a run
 * whose chain starts repeat over a few thousand locations. Sized for the full acyclic batch; the
 * measurement that chose it was a run of the full acyclic batch. */
#define FN_CACHE_SLOTS 16384u

typedef struct {
    u64 loc;
    GuestFn fn;
    int known;
} FnCacheEntry;

/* Per host thread: an entry is three fields written one after the other, so two runners sharing the cache could
 * pair one thread's location with the other's function. */
static _Thread_local FnCacheEntry fn_cache[FN_CACHE_SLOTS];

static GuestFn fn_lookup(u64 location) {
    FnCacheEntry* const entry =
        &fn_cache[(u32)((((location ^ (location >> 32)) * 2654435761u) >> 18) &
                        (FN_CACHE_SLOTS - 1u))];
    if (entry->known && entry->loc == location) {
        return entry->fn;
    }
    const GuestFn fn = (fn_limit == 0 || (u32)(location & 0xFFFFFFFFu) < fn_limit)
                           ? guest_fn_lookup(location)
                           : NULL;
    entry->loc = location;
    entry->fn = fn;
    entry->known = 1;
    return fn;
}

/* Answer an import stub from inside a generated function. This is the dispatcher's own import
 * path (see the `pc_in_import_window(pc)` branch in the main loop) with one difference that
 * matters: `c->import_blocks` rather than `blocks_run` is what advances, because an import stub
 * execution counts toward the run's budget but not toward the thread's block count, and the
 * emitted code is what decides when to yield. */
void hle_call_import(GuestCtx* c, u32 address) {
    /* `sceKernelSetGPO` is answered over a million times during loading, and the dispatcher's own
     * loop has a dedicated branch for it for that reason. A chain of C calls reaches it through
     * here instead, so the same short cut applies: the resolved pointer and the address are
     * already at hand, and the binary search over 607 imports is not paid for it. */
    ImportState* const import = (led_import != NULL && address == led_import_address)
                                    ? led_import
                                    : (pc_in_import_window(address) ? import_by_address(address)
                                                                    : NULL);
    if (import == NULL) {
        /* The emission only calls this for a target its own import table names, so this is a
         * disagreement between the two, not a guest fault. */
        ir_trap(c, "hle_call_import: no import stub at that address");
        return;
    }
    import->calls++;
    c->hle_name = import->name;
    if (import->calls == 1) {
        import->first_caller = c->r[14];
    }
    imports_called++;
    if (import->hle != NULL) {
        imports_by_hle++;
        hle_note_caller_lr(c->r[14]);
        GuestThread* const thread = guest_thread_current();
        if (thread != NULL) thread->in_hle = 1;
        const int tt_old = tt_push(import->tt_bucket);
        hle_run_locked(import, c);
        import_note_result(import, c->r[0]);
        tt_pop(tt_old);
        if (thread != NULL) thread->in_hle = 0;
    } else {
        c->r[0] = 0xFFFFFFFFu;
    }
    c->r[15] = c->r[14] & ~1u;
    c->t = (u8)(c->r[14] & 1u);
    /* Whether the thread can carry on: a blocking or yielding import leaves `running` in
     * another state (thread.c), and the guest's link register still names the continuation. */
    {
        const GuestThread* const self = guest_thread_current();
        c->yielded = (self == NULL || self->state != GUEST_THREAD_RUNNING) ? 1 : 0;
    }
    c->import_blocks++;
}

/* An indirect call from inside a chain: `blx rN` leaves the callee's address in the PC and nothing
 * static names it, so the emitted block cannot call a `guest_fn_*` by name. Without this it would
 * `return 0` and the chain would end at every virtual call - and this image does its method
 * dispatch that way (`ldr ip, [r1, #12]; blx ip`), which is the largest single reason a chain used
 * to average ~20 blocks.
 *
 * The callee runs *inside the same chain*: same `block_limit`, so the budget and the slice are
 * still measured to the block; a callee that yields unwinds as usual. Three answers, matching the
 * dispatcher's own order of business:
 *   - an import stub: answer it here and report "from the PC" (its own return already set r15);
 *   - an emitted function: run it, and let the caller's continuation check decide what happens to
 *     the answer (0 = it returned to our link register -> the caller's post-call label);
 *   - anything else (a call into the middle of a function the batch does not hold, or code the walk
 *     never lifted): hand the location back, which is what `return 0` would have produced. */
/* `W2048_TRACE_INDIRECT=<path>` (read once): deduplicated (return address, target) pairs of every
 * indirect call that reaches hle_call_indirect, with counts, written to <path> at exit as
 * `0x<return pc> 0x<target pc> <count>` lines. The return address is the link register at the
 * call (the `blx`'s successor; the Thumb bit is dropped). a private tool
 * merges it. With the variable unset the cost is one predicted-not-taken branch. */
typedef struct { u32 site, target; u64 count; } IndirectPair;
#define INDIRECT_SLOTS (1u << 16)
static int indirect_trace_state;                 /* 0 = not read, 1 = off, 2 = on */
static IndirectPair* indirect_pairs;
static const char* indirect_trace_path;
static u32 indirect_trace_dropped;

static void indirect_trace_flush(void) {
    char tmp[1024];
    snprintf(tmp, sizeof tmp, "%s.tmp", indirect_trace_path);
    FILE* out = fopen(tmp, "w");
    if (out == NULL) {
        return;
    }
    for (u32 i = 0; i < INDIRECT_SLOTS; i++) {
        if (indirect_pairs[i].count != 0) {
            fprintf(out, "0x%08x 0x%08x %llu\n", indirect_pairs[i].site, indirect_pairs[i].target,
                    (unsigned long long)indirect_pairs[i].count);
        }
    }
    if (indirect_trace_dropped != 0) {
        fprintf(out, "# dropped %u\n", indirect_trace_dropped);
    }
    fclose(out);
    rename(tmp, indirect_trace_path);
}

static void indirect_trace_record(const GuestCtx* c) {
    if (indirect_trace_state == 0) {
        const char* path = getenv("W2048_TRACE_INDIRECT");
        if (path != NULL && path[0] != '\0') {
            indirect_pairs = (IndirectPair*)calloc(INDIRECT_SLOTS, sizeof(IndirectPair));
            if (indirect_pairs != NULL) {
                indirect_trace_path = path;
                atexit(indirect_trace_flush);
                indirect_trace_state = 2;
            }
        }
        if (indirect_trace_state == 0) {
            indirect_trace_state = 1;
        }
    }
    if (indirect_trace_state != 2) {
        return;
    }
    /* A live run can be stopped without running atexit handlers (the harness kills it after a
     * short grace period), so rewrite the file every ~5 s of host time as well. */
    static u32 calls;
    static time_t last_flush;
    if ((++calls & 0xFFFFu) == 0) {
        const time_t now = time(NULL);
        if (now - last_flush >= 5) {
            last_flush = now;
            indirect_trace_flush();
        }
    }
    const u32 site = c->r[14] & ~1u, target = c->r[15] & ~1u;
    u32 slot = (site * 2654435761u ^ target * 40503u) & (INDIRECT_SLOTS - 1);
    for (u32 probe = 0; probe < 64; probe++, slot = (slot + 1) & (INDIRECT_SLOTS - 1)) {
        IndirectPair* pair = &indirect_pairs[slot];
        if (pair->count == 0) {
            pair->site = site;
            pair->target = target;
        }
        if (pair->site == site && pair->target == target) {
            pair->count++;
            return;
        }
    }
    indirect_trace_dropped++;
}

u64 hle_call_indirect(GuestCtx* c) {
    if (__builtin_expect(indirect_trace_state != 1, 0)) {
        indirect_trace_record(c);
    }
    const u32 pc = c->r[15];
    const u64 target = (u64)pc | ((u64)c->t << 32);
    if (pc_in_import_window(pc) && import_by_address(pc) != NULL) {
        hle_call_import(c, pc);
        return 0;
    }
    {
        const GuestFn callee = fn_lookup(target);
        if (callee != NULL) {
            return callee(c, target);
        }
    }
    return target;
}

/* The guest-visible clock, read through the same functions the HLE layer answers the engine
 * with, at a fixed point in the run: two runs that fall out of step here are two runs that will
 * diverge later. Both dispatcher shapes call it, because a chain of C calls steps over the loop
 * that would otherwise have printed it. */
static void trace_clock(void) {
    fprintf(stderr, "time: block %llu  guest %llu us  vblank %u  instructions %llu\n",
            (unsigned long long)blocks_run, (unsigned long long)guest_time_us(),
            guest_vblank_count(), (unsigned long long)guest_threads_total_instructions());
}

/* The block table is sorted by location, which is what makes the dispatcher a lookup
 * rather than a scan: it runs once per block. */
static GuestBlockFn block_by_location(u64 location, const char** function_out);

/* Run the guest function at `entry` synchronously, with r0=a0 and r1=a1, until it returns, and
 * give back its r0. This is the "call this guest function and return its result" primitive that
 * `qsort`'s comparator needs (PLAN item 21) and that audio/video callbacks will want later. It
 * runs lifted blocks directly in the caller's context, so it must be called from a point where
 * the dispatcher is not mid-block - which the HLE dispatch is. The callee's instructions still
 * advance the guest clock (each block adds its instruction count), and a callee that is not
 * lifted, or that does not return within the step budget, returns -1. */
#define GUEST_CALL_RETURN_ADDRESS 0xFFFFFFF4u

/* W2048_TRACE_SYNC_CALL=1 (ANOM-105): log each distinct callback entry once and count, per import, the import stubs a
 * synchronous callee reaches (with the answer it got), printed at exit. */
#define SYNC_CENSUS_MAX 64
static struct { u32 entry; u64 calls; } sync_entries[SYNC_CENSUS_MAX];
static struct { u32 entry; u32 address; u64 count; u32 last; } sync_imports[SYNC_CENSUS_MAX];
static int sync_trace_on = -1;
static int sync_trace(void) {
    if (sync_trace_on < 0) {
        const char* e = getenv("W2048_TRACE_SYNC_CALL");
        sync_trace_on = (e != NULL && e[0] != '0');
    }
    return sync_trace_on;
}
static void sync_census_entry(u32 entry, u32 caller_lr) {
    for (int i = 0; i < SYNC_CENSUS_MAX; i++) {
        if (sync_entries[i].entry == entry || sync_entries[i].entry == 0) {
            if (sync_entries[i].entry == 0) fprintf(stderr, "[sync-call] new callback target %#x (HLE caller returns to %#x)\n", entry, caller_lr);
            sync_entries[i].entry = entry;
            sync_entries[i].calls++;
            return;
        }
    }
}
static void sync_census_import(u32 entry, u32 address, u32 result) {
    for (int i = 0; i < SYNC_CENSUS_MAX; i++) {
        if ((sync_imports[i].entry == entry && sync_imports[i].address == address) || sync_imports[i].address == 0) {
            sync_imports[i].entry = entry;
            sync_imports[i].address = address;
            sync_imports[i].count++;
            sync_imports[i].last = result;
            if ((sync_imports[i].count & (sync_imports[i].count - 1)) == 0) {   /* the first call and each power of two */
                const ImportState* im = import_by_address(address);
                fprintf(stderr, "[sync-call] target %#x reached import %s::%s (%#x) call #%llu, answer %#x\n", entry,
                        im ? im->library : "?", im ? im->name : "?", address, (unsigned long long)sync_imports[i].count, result);
            }
            return;
        }
    }
}
static void sync_census_report(void) {
    if (!sync_trace()) return;
    for (int i = 0; i < SYNC_CENSUS_MAX && sync_entries[i].entry; i++)
        fprintf(stderr, "[sync-call] target %#x called %llu times\n", sync_entries[i].entry, (unsigned long long)sync_entries[i].calls);
    for (int i = 0; i < SYNC_CENSUS_MAX && sync_imports[i].address; i++) {
        const ImportState* im = import_by_address(sync_imports[i].address);
        fprintf(stderr, "[sync-call] target %#x reached import %s::%s (%#x) %llu times, last answer %#x\n", sync_imports[i].entry,
                im ? im->library : "?", im ? im->name : "?", sync_imports[i].address, (unsigned long long)sync_imports[i].count, sync_imports[i].last);
    }
}
static u32 guest_call_sync_impl(GuestCtx* ctx, u32 entry, u32 a0, u32 a1, int set_a2, u32 a2) {
    const u32 saved[4] = {ctx->r[0], ctx->r[1], ctx->r[2], ctx->r[3]};
    const u32 saved_lr = ctx->r[14], saved_pc = ctx->r[15];
    const u8 saved_t = ctx->t;

    ctx->r[0] = a0;
    ctx->r[1] = a1;
    if (set_a2) {
        ctx->r[2] = a2;
    }
    ctx->r[14] = GUEST_CALL_RETURN_ADDRESS;
    u64 location = (u64)(entry & ~1u) | ((u64)(entry & 1u) << 32);

    u32 result = 0xFFFFFFFFu;
    const int census = sync_trace();
    if (census) {
        static int registered;
        if (!registered) { registered = 1; atexit(sync_census_report); }
        sync_census_entry(entry, saved_lr);
    }
    /* Guest code runs below: no BKL or gxm mutex is held across it (thread.h "locks"). The HLE handler
     * that called us may hold them (a SceLibKernel/SceFios2 import or a gxm one); they are released here
     * and taken again before it continues. Imports the callee makes take their own locks. */
    const u32 held_locks = guest_lock_release_all();
    static u64 sync_max_steps;
    if (sync_max_steps == 0) {   /* online-51: W2048_SYNC_CALL_STEPS raises the cap for a test instrument; default 4096 as before */
        const char* const e = getenv("W2048_SYNC_CALL_STEPS");
        sync_max_steps = (e != NULL && e[0] != '\0' && strtoull(e, NULL, 0) > 0) ? strtoull(e, NULL, 0) : 4096;
    }
    u64 steps = 0;
    for (; steps < sync_max_steps; steps++) {
        if (location == 0) {
            location = ctx->r[15] | ((u64)ctx->t << 32);
        }
        if ((u32)(location & 0xFFFFFFFFu) == GUEST_CALL_RETURN_ADDRESS) {
            result = ctx->r[0];
            break;
        }
        if (pc_in_import_window((u32)location) && import_by_address((u32)location) != NULL) {
            /* An import the callee calls. The main dispatcher answers import stubs before it looks a block up; the
             * block table's entry for a stub is the image's own `mov r0,-1; bx lr`, which this loop used to run
             * for the 2-argument entry (ANOM-105; online-33 saw it in the NP ticket callback). */
            ctx->r[15] = (u32)location;
            hle_call_import(ctx, (u32)location);
            if (census) sync_census_import(entry, (u32)location, ctx->r[0]);
            location = (u64)ctx->r[15] | ((u64)ctx->t << 32);
            if (ctx->yielded) {      /* a blocking import cannot be waited out inside a synchronous call */
                break;
            }
            continue;
        }
        GuestBlockFn fn = block_by_location(location, NULL);
        if (fn == NULL) {
            break;
        }
        location = fn(ctx);
    }
    guest_lock_reacquire(held_locks);
    if (result == 0xFFFFFFFFu && steps >= sync_max_steps) {
        fprintf(stderr, "[sync-call] entry %#x did not return within %llu blocks (W2048_SYNC_CALL_STEPS raises the cap)\n", entry,
                (unsigned long long)sync_max_steps);
    }

    ctx->r[0] = saved[0];
    ctx->r[1] = saved[1];
    ctx->r[2] = saved[2];
    ctx->r[3] = saved[3];
    ctx->r[14] = saved_lr;
    ctx->r[15] = saved_pc;
    ctx->t = saved_t;
    return result;
}

static u32 guest_call_sync(GuestCtx* ctx, u32 entry, u32 a0, u32 a1) {
    return guest_call_sync_impl(ctx, entry, a0, a1, 0, 0);
}

/* The three-argument entry (hle.h `hle_guest_call3`): the online-33 NP ticket callback `cb(id, result, arg)`. Same
 * implementation as the two-argument one, which also answers the callee's imports (ANOM-105). */
static u32 guest_call_sync3(GuestCtx* ctx, u32 entry, u32 a0, u32 a1, u32 a2) {
    return guest_call_sync_impl(ctx, entry, a0, a1, 1, a2);
}

/* The block table is sorted by location, which is what makes the dispatcher a lookup
 * rather than a scan: it runs once per block. `index_out` is the entry's slot, which the
 * hotspot counter and the block cache tag their rows with. */
static GuestBlockFn block_by_location_index(u64 location, const char** function_out,
                                           u32* index_out) {
    u32 low = 0, high = guest_blocks.count;
    while (low < high) {
        const u32 middle = low + (high - low) / 2;
        const u64 candidate = guest_blocks.entries[middle].loc;
        if (candidate == location) {
            if (function_out) *function_out = guest_blocks.entries[middle].function;
            if (index_out) *index_out = middle;
            return guest_blocks.entries[middle].run;
        }
        if (candidate < location) {
            low = middle + 1;
        } else {
            high = middle;
        }
    }
    return NULL;
}

static GuestBlockFn block_by_location(u64 location, const char** function_out) {
    return block_by_location_index(location, function_out, NULL);
}

/* The dispatcher's block lookup. `block_by_location` is a binary search over 281,414 entries - 18
 * dependent probes through a 6.7 MB table, per block - and at -O0 that is a large share of a 345 ns
 * block (the hotspot histogram of the early loader shows 155M block
 * dispatches for a 55 s run). A direct-mapped cache of the last 8k locations turns the common case
 * (a hot loop, a call/return pair, the XML scanner's four blocks) into one multiply and one
 * compare. The tag is the whole location - address *and* thumb bit - so a slot can never answer for
 * a different block, and a miss falls back to the search and refills the slot. */
#define BLOCK_CACHE_SLOTS 8192u

typedef struct {
    u64 loc;                     /* ~0 = empty; a location is never ~0 */
    GuestBlockFn run;
    const char* function;
    u32 index;                   /* guest_blocks.entries slot, for the hotspot counter */
} BlockCacheEntry;

static _Thread_local BlockCacheEntry block_cache[BLOCK_CACHE_SLOTS];   /* per host thread, see fn_cache */
static _Thread_local int block_cache_ready;

static void block_cache_init(void) {
    if (block_cache_ready != 0) {
        return;
    }
    block_cache_ready = 1;
    for (u32 i = 0; i < BLOCK_CACHE_SLOTS; i++) {
        block_cache[i].loc = ~(u64)0;
    }
}

/* The env-gated guest-address traces below were written against APP_VER 01.00 and re-keyed to
 * 01.04 (ANOM-075). Each is armed only if the entry of its function holds the expected bytes, so a
 * different image (or a future re-key) turns the trace off with one line instead of printing from
 * the wrong code. `memory` is the guest image; `expect` is the first bytes of the function. */
static int trace_image_ok(const u8* memory, const char* trace, u32 entry, const u8* expect,
                          u32 count) {
    if (memcmp(memory + entry, expect, count) == 0) {
        return 1;
    }
    fprintf(stderr, "%s: disabled, the code at 0x%08x is not the function this trace was keyed to "
                    "(APP_VER 01.04 expected; see ANOM-075)\n", trace, entry);
    return 0;
}

static u32 block_cache_slot(u64 location) {
    return (u32)((((location ^ (location >> 32)) * 2654435761u) >> 18) & (BLOCK_CACHE_SLOTS - 1u));
}

static GuestBlockFn block_lookup(u64 location, const char** function_out, u32* index_out) {
    BlockCacheEntry* const entry = &block_cache[block_cache_slot(location)];
    if (entry->loc == location) {
        if (function_out) *function_out = entry->function;
        if (index_out) *index_out = entry->index;
        return entry->run;
    }
    const char* name = NULL;
    u32 index = 0;
    GuestBlockFn run = block_by_location_index(location, &name, &index);
    entry->loc = location;
    entry->run = run;
    entry->function = name;
    entry->index = (run != NULL) ? index : 0;
    if (function_out) *function_out = name;
    if (index_out) *index_out = index;
    return run;
}

/* ------------------------------------------------------------------ hot blocks */

/* `W2048_TRACE_HOT=<n>`: at the end of the run, the n hottest lifted blocks and the n hottest guest
 * functions, by blocks executed, each with its share of the run. The dispatcher is the only place
 * that knows which block ran, and "where the time goes" is otherwise a guess - the two addresses
 * accelerate-early-loader/TASK.md names are 1.06M import calls and 5.3M of 158M blocks, so their
 * share had to be measured before anything was optimised (GUARDRAILS rule 3). The counter costs one
 * array increment per block and exists only when the switch is set. */
static u64* hot_count;
static u32 hot_rows;
static int hot_ready;

static void hot_init(void) {
    if (hot_ready != 0) {
        return;
    }
    hot_ready = 1;
    const char* const env = getenv("W2048_TRACE_HOT");
    if (env == NULL || env[0] == '\0' || env[0] == '0') {
        return;
    }
    hot_rows = (u32)strtoul(env, NULL, 10);
    if (hot_rows == 0) {
        hot_rows = 20;
    }
    if (hot_rows > 200) {
        hot_rows = 200;
    }
    hot_count = (u64*)calloc(guest_blocks.count, sizeof *hot_count);
    if (hot_count == NULL) {
        hot_rows = 0;
        fprintf(stderr, "hot: no memory for %u counters\n", (unsigned)guest_blocks.count);
    }
}

#define HOT_BUCKETS 8192u

typedef struct {
    const char* name;
    u64 blocks;
    u32 next;                        /* index + 1 into the same array, 0 = end of chain */
} HotName;

static u32 hot_name_hash(const char* text) {
    u32 hash = 2166136261u;
    for (const char* at = text; *at != 0; at++) {
        hash = (hash ^ (u8)*at) * 16777619u;
    }
    return hash;
}

static void hot_report(FILE* out) {
    if (hot_count == NULL || hot_rows == 0) {
        return;
    }
    u64 total = 0;
    for (u32 i = 0; i < guest_blocks.count; i++) {
        total += hot_count[i];
    }
    if (total == 0) {
        return;
    }

    u8* printed = (u8*)calloc(guest_blocks.count, 1);
    fprintf(out, "hot blocks      : %u rows of %llu blocks and %u functions\n", hot_rows,
            (unsigned long long)total, (unsigned)guest_blocks.count);
    for (u32 row = 0; printed != NULL && row < hot_rows; row++) {
        u64 best = 0;
        u32 best_index = 0xFFFFFFFFu;
        for (u32 i = 0; i < guest_blocks.count; i++) {
            if (printed[i] != 0 || hot_count[i] <= best) {
                continue;
            }
            best = hot_count[i];
            best_index = i;
        }
        if (best_index == 0xFFFFFFFFu) {
            break;
        }
        printed[best_index] = 1;
        const GuestBlockEntry* const entry = &guest_blocks.entries[best_index];
        fprintf(out, "  block 0x%08x%s %12llu %6.2f%%  %s\n", (u32)(entry->loc & 0xFFFFFFFFu),
                ((entry->loc >> 32) & 1u) ? "/t" : "/a", (unsigned long long)best,
                100.0 * (double)best / (double)total, entry->function);
    }
    free(printed);

    /* Aggregate the same counters by guest function: a hot *function* whose cost is spread over
     * many blocks is invisible in the block list above. */
    u32* bucket = (u32*)calloc(HOT_BUCKETS, sizeof *bucket);
    u32 name_count = 0, name_cap = 1024;
    HotName* names = (HotName*)calloc(name_cap, sizeof *names);
    if (bucket == NULL || names == NULL) {
        free(bucket);
        free(names);
        return;
    }
    for (u32 i = 0; i < guest_blocks.count; i++) {
        if (hot_count[i] == 0) {
            continue;
        }
        const char* const name = guest_blocks.entries[i].function;
        const u32 wanted = hot_name_hash(name) & (HOT_BUCKETS - 1u);
        u32 found = 0;
        for (u32 at = bucket[wanted]; at != 0; at = names[at - 1].next) {
            if (strcmp(names[at - 1].name, name) == 0) {
                found = at;
                break;
            }
        }
        if (found == 0) {
            if (name_count == name_cap) {
                if (name_cap >= 1u << 20) {
                    continue;
                }
                HotName* grown = (HotName*)realloc(names, (size_t)name_cap * 2 * sizeof *names);
                if (grown == NULL) {
                    continue;
                }
                names = grown;
                name_cap *= 2;
            }
            names[name_count].name = name;
            names[name_count].blocks = 0;
            names[name_count].next = bucket[wanted];
            name_count++;
            bucket[wanted] = name_count;
            found = name_count;
        }
        names[found - 1].blocks += hot_count[i];
    }
    u8* printed_names = (u8*)calloc(name_count == 0 ? 1 : name_count, 1);
    for (u32 row = 0; printed_names != NULL && row < hot_rows; row++) {
        u64 best = 0;
        u32 best_index = 0xFFFFFFFFu;
        for (u32 i = 0; i < name_count; i++) {
            if (printed_names[i] != 0 || names[i].blocks <= best) {
                continue;
            }
            best = names[i].blocks;
            best_index = i;
        }
        if (best_index == 0xFFFFFFFFu) {
            break;
        }
        printed_names[best_index] = 1;
        fprintf(out, "  fn %-32s %12llu %6.2f%%\n", names[best_index].name,
                (unsigned long long)best, 100.0 * (double)best / (double)total);
    }
    free(printed_names);
    free(names);
    free(bucket);
}

/* ----------------------------------------------------------- dynamic call edges */

/* `W2048_TRACE_CALLGRAPH=<path>` records the function-to-function transitions a run actually makes.
 * The static graph cannot resolve an indirect call - `blx rN`, `ldr ip, [r1, #imm]; blx ip` -
 * because the callee is in a register; at run time the callee is simply the next block's PC.
 *
 * An edge is keyed on (the block it left, the entry it arrived at). The first key is the static
 * graph's `site_pc`: tools/build_callgraph.py emits one edge per block, at that block's pc, so
 * `--dynamic` joins the two tables exactly instead of by name.
 *
 * The `kind` written here is the runtime's own reading and is a *hint*, not a verdict. This image
 * uses r14 as a general register (`mov lr, r11` appears inside ordinary code) and returns with
 * `pop {pc}` as often as with `bx lr`, so "r14 changed" is neither necessary nor sufficient for a
 * call (found on the 01.00 image by a dynamic call-graph run). The
 * merge re-labels every edge from its site block's terminal in the IR dump - `link` is a call,
 * `rsb` a return - and reports each disagreement, which is the number that says how good the hint
 * is. A hint the merge never sees (a run without `--dynamic`) is still worth reading: an edge that
 * lands on a function entry is what resolved an indirect call.
 *
 * Nothing here runs unless the variable names a file: one integer test per block. */
#define CALLGRAPH_SLOTS 65536u
#define CALLGRAPH_THREADS 32

typedef struct {
    u32 site_pc;                 /* 0 = free slot; a guest block never starts at 0 */
    u32 target_pc;
    u8 kind;                     /* 0 = call, 1 = tail_or_branch */
    const char* caller_fn;       /* both are pointers into the static guest_blocks table */
    const char* callee_fn;
    u32 count;
} CallgraphEdge;

/* Where one thread's last block left it, so the next block can be classified. */
typedef struct {
    int armed;                   /* a previous block of this thread is the edge's source */
    const char* fn;
    u32 pc;
    u32 lr_before;               /* r14 as the previous block saw it */
} CallgraphChain;

/* The executable program header's range, from the loader. The stop report uses it to tell "a block
 * nobody lifted yet" (inside code) from "a branch through a pointer that is not code at all" - the
 * two look identical in the `no lifted block` line and are debugged very differently. */
static u32 code_low;
static u32 code_high;

static const char* callgraph_path;
static int callgraph_active;
static CallgraphEdge* callgraph_edges;
static u32 callgraph_used;
static u32 callgraph_image_low;
static u32 callgraph_image_high;
static u64 callgraph_calls;
static u64 callgraph_branches;
static u64 callgraph_returns;
static u64 callgraph_implausible_lr;
static u64 callgraph_dropped;
static CallgraphChain callgraph_chain[CALLGRAPH_THREADS];

static void callgraph_init(u32 image_low, u32 image_high) {
    const char* env = getenv("W2048_TRACE_CALLGRAPH");
    if (env == NULL || env[0] == '\0') {
        env = getenv("W2048_TRACE_EDGES");
    }
    if (env == NULL || env[0] == '\0') {
        return;
    }
    callgraph_edges = (CallgraphEdge*)calloc(CALLGRAPH_SLOTS, sizeof *callgraph_edges);
    if (callgraph_edges == NULL) {
        fprintf(stderr, "callgraph: no memory for %u edge slots\n", (unsigned)CALLGRAPH_SLOTS);
        return;
    }
    callgraph_path = env;
    callgraph_image_low = image_low;
    callgraph_image_high = image_high;
    callgraph_active = 1;
}

static void callgraph_record(const CallgraphChain* chain, u32 target_pc, const char* callee_fn,
                             u8 kind) {
    u32 slot = (chain->pc * 2654435761u) ^ (target_pc * 2246822519u);
    slot &= (CALLGRAPH_SLOTS - 1u);
    for (u32 probe = 0; probe < CALLGRAPH_SLOTS; probe++) {
        CallgraphEdge* const edge = &callgraph_edges[slot];
        if (edge->site_pc == 0) {
            edge->site_pc = chain->pc;
            edge->target_pc = target_pc;
            edge->caller_fn = chain->fn;
            edge->callee_fn = callee_fn;
            edge->kind = kind;
            edge->count = 1;
            callgraph_used++;
            return;
        }
        if (edge->site_pc == chain->pc && edge->target_pc == target_pc) {
            edge->count++;
            return;
        }
        slot = (slot + 1) & (CALLGRAPH_SLOTS - 1u);
    }
    callgraph_dropped++;
}

/* Called for every block that is about to run, before its instructions do, so r14 is still what
 * the previous block left in it. */
static void callgraph_at_entry(u32 thread_id, u32 pc, const char* function_name,
                               const GuestCtx* ctx) {
    CallgraphChain* const chain = &callgraph_chain[thread_id & (CALLGRAPH_THREADS - 1u)];
    if (chain->armed != 0) {
        /* Pointer equality first: the table's names are static, so the common case (two blocks of
         * the same function) costs a compare. -O0 does not merge duplicate literals, so the
         * fallback has to be a string compare. */
        const int same_function = (chain->fn == function_name) ||
            (chain->fn != NULL && function_name != NULL && strcmp(chain->fn, function_name) == 0);
        if (!same_function) {
            const u32 lr_now = ctx->r[14];
            const u32 link = lr_now & ~1u;
            const int lr_changed = (lr_now != chain->lr_before);
            const int link_is_code = (lr_now & 1u) != 0 && link >= callgraph_image_low &&
                                     link < callgraph_image_high;
            if (lr_changed && link_is_code && pc != link) {
                /* A BL or BLX: the block wrote the address it will come back to, and execution
                 * went somewhere else. */
                callgraph_calls++;
                callgraph_record(chain, pc, function_name, 0);
            } else if (!lr_changed && pc == (chain->lr_before & ~1u)) {
                /* `bx lr` with r14 untouched: a return. (A `pop {pc}` return leaves r14 alone and
                 * goes to a pc it never put in r14, so it is counted as a branch here and
                 * re-labelled by the merge from the site's `rsb` terminal.) */
                callgraph_returns++;
            } else {
                if (lr_changed) {
                    callgraph_implausible_lr++;
                }
                callgraph_branches++;
                callgraph_record(chain, pc, function_name, 1);
            }
        }
    }
    chain->armed = 1;
    chain->fn = function_name;
    chain->pc = pc;
    chain->lr_before = ctx->r[14];
}

/* A thread that was switched out did not branch anywhere: the next block it enters is the one its
 * last block was already heading for. Disarming here is what keeps a switch out of the edge
 * table. */
static void callgraph_disarm(u32 thread_id) {
    callgraph_chain[thread_id & (CALLGRAPH_THREADS - 1u)].armed = 0;
}

static int callgraph_edge_compare(const void* left, const void* right) {
    const CallgraphEdge* const a = (const CallgraphEdge*)left;
    const CallgraphEdge* const b = (const CallgraphEdge*)right;
    if (a->site_pc != b->site_pc) {
        return a->site_pc < b->site_pc ? -1 : 1;
    }
    if (a->target_pc != b->target_pc) {
        return a->target_pc < b->target_pc ? -1 : 1;
    }
    return 0;
}

/* One CSV field. A demangled C++ name can hold a comma, so the quoting the analyser's csv reader
 * expects is written here rather than assumed away. */
static void callgraph_field(FILE* out, const char* text) {
    if (text == NULL) {
        text = "";
    }
    const int quote = strpbrk(text, ",\"\n") != NULL;
    if (!quote) {
        fputs(text, out);
        return;
    }
    fputc('"', out);
    for (const char* at = text; *at != 0; at++) {
        if (*at == '"') {
            fputc('"', out);
        }
        fputc(*at, out);
    }
    fputc('"', out);
}

static void callgraph_report(FILE* out) {
    if (!callgraph_active) {
        return;
    }
    CallgraphEdge* const rows = (CallgraphEdge*)malloc(
        (callgraph_used == 0 ? 1u : callgraph_used) * sizeof *rows);
    if (rows == NULL) {
        fprintf(out, "callgraph: no memory to sort %u edges\n", (unsigned)callgraph_used);
        return;
    }
    u32 count = 0;
    for (u32 slot = 0; slot < CALLGRAPH_SLOTS; slot++) {
        if (callgraph_edges[slot].site_pc != 0) {
            rows[count++] = callgraph_edges[slot];
        }
    }
    qsort(rows, count, sizeof *rows, callgraph_edge_compare);
    FILE* const file = fopen(callgraph_path, "w");
    if (file == NULL) {
        fprintf(out, "callgraph: cannot write %s: %s\n", callgraph_path, strerror(errno));
    } else {
        fprintf(file, "caller_fn,call_site_pc,callee_entry_pc,callee_fn,kind,count\n");
        for (u32 row = 0; row < count; row++) {
            callgraph_field(file, rows[row].caller_fn);
            fprintf(file, ",0x%08x,0x%08x,", rows[row].site_pc, rows[row].target_pc);
            callgraph_field(file, rows[row].callee_fn);
            fprintf(file, ",%s,%u\n", rows[row].kind == 0 ? "call" : "tail_or_branch",
                    rows[row].count);
        }
        fclose(file);
    }
    fprintf(out, "callgraph: wrote %u unique edges to %s (%llu calls, %llu tail/branch, "
                 "%llu returns, %llu implausible lr, %llu dropped)\n",
            (unsigned)count, callgraph_path, (unsigned long long)callgraph_calls,
            (unsigned long long)callgraph_branches, (unsigned long long)callgraph_returns,
            (unsigned long long)callgraph_implausible_lr, (unsigned long long)callgraph_dropped);
    free(rows);
}

/* A little-endian u32 out of guest memory: the module info is read field by field, and a
 * byte-at-a-time read is how this file has always decoded it (a struct overlay would be a claim
 * about packing that nothing checks). Also used by a stop's stack dump. */
static u32 module_u32(const u8* memory, u32 address) {
    return (u32)memory[address] | ((u32)memory[address + 1] << 8) |
           ((u32)memory[address + 2] << 16) | ((u32)memory[address + 3] << 24);
}

/* A SELF-derived ELF encodes the module info's location in e_entry as
 * (load_segment_index << 30) | offset_within_that_segment - 0x003f4250 for this game (APP_VER 01.04; 01.00 had 0x003f2108), i.e.
 * segment 0 at 0x81000000 + 0x3f4250. The module info then says where the module's code
 * starts: `module_start`, an offset from the segment base. That, not the lowest loaded
 * address, is what a kernel would run. */
static u8* load_elf(const char* path, u8* memory, u32* entry_out, int* entry_from_elf,
                    int* have_module_start, u32* image_low_out, u32* image_high_out) {
    const int fd = open(path, O_RDONLY);
    if (fd < 0) {
        fprintf(stderr, "cannot open %s: %s\n", path, strerror(errno));
        return NULL;
    }
    Elf32_Ehdr header;
    if (read(fd, &header, sizeof header) != (ssize_t)sizeof header ||
        memcmp(header.e_ident, ELFMAG, SELFMAG) != 0) {
        fprintf(stderr, "%s: not an ELF\n", path);
        close(fd);
        return NULL;
    }
    *entry_out = header.e_entry;
    *entry_from_elf = 0;
    *have_module_start = 0;
    u32 lowest = 0xFFFFFFFFu;
    u32 highest = 0;
    u32 segment_bases[8] = {0};
    u32 segments_seen = 0;
    fprintf(stderr, "elf: e_entry 0x%08x (%s), %d program headers\n", header.e_entry,
            "for a SELF dump this is (segment << 30) | module info offset", header.e_phnum);
    for (int i = 0; i < header.e_phnum; i++) {
        Elf32_Phdr phdr;
        const off_t offset = header.e_phoff + (off_t)i * header.e_phentsize;
        if (pread(fd, &phdr, sizeof phdr, offset) != (ssize_t)sizeof phdr) {
            fprintf(stderr, "short read of program header %d\n", i);
            close(fd);
            return NULL;
        }
        if (phdr.p_type != PT_LOAD || phdr.p_filesz == 0) {
            continue;
        }
        if (phdr.p_vaddr < lowest) {
            lowest = phdr.p_vaddr;
        }
        if (phdr.p_vaddr + phdr.p_memsz > highest) {
            highest = phdr.p_vaddr + phdr.p_memsz;
        }
        if ((phdr.p_flags & 1u) != 0) {          /* PF_X: this segment holds code */
            if (code_low == 0 || phdr.p_vaddr < code_low) {
                code_low = phdr.p_vaddr;
            }
            if (phdr.p_vaddr + phdr.p_memsz > code_high) {
                code_high = phdr.p_vaddr + phdr.p_memsz;
            }
        }
        if (segments_seen < 8) {
            segment_bases[segments_seen] = phdr.p_vaddr;
        }
        segments_seen++;
        if (header.e_entry >= phdr.p_vaddr && header.e_entry < phdr.p_vaddr + phdr.p_memsz) {
            *entry_out = header.e_entry;
            *entry_from_elf = 1;
        }
        if (pread(fd, memory + phdr.p_vaddr, phdr.p_filesz, phdr.p_offset) !=
            (ssize_t)phdr.p_filesz) {
            fprintf(stderr, "short read of segment %d\n", i);
            close(fd);
            return NULL;
        }
        fprintf(stderr, "  loaded %8x bytes at 0x%08x (memsz %8x)\n", phdr.p_filesz,
                phdr.p_vaddr, phdr.p_memsz);
    }
    /* The module info, if e_entry names one. */
    const u32 segment_index = header.e_entry >> 30;
    const u32 info_offset = header.e_entry & 0x3FFFFFFFu;
    if (segment_index < segments_seen) {
        const u32 address = segment_bases[segment_index] + info_offset;
        const u32 module_start = module_u32(memory, address + 68);
        if (module_start) {
            *entry_out = segment_bases[segment_index] + module_start;
            *have_module_start = 1;
            fprintf(stderr, "elf: module_start at 0x%08x (module info at 0x%08x)\n",
                    *entry_out, address);
        }
        /* `sce_module_info`'s TLS fields (offset 0x38/0x3C/0x40, the layout the SDK's own
         * sce_module_info declares): `tls_start` is an offset from the module's first segment,
         * and the pair says how much of every thread's TLS block starts initialised. This title
         * declares 4 bytes, one zero-initialised pointer. */
        const u32 tls_start = module_u32(memory, address + 0x38);
        const u32 tls_filesz = module_u32(memory, address + 0x3C);
        const u32 tls_memsz = module_u32(memory, address + 0x40);
        guest_threads_set_tls(segment_bases[segment_index] + tls_start, tls_filesz, tls_memsz);
        fprintf(stderr, "elf: tls %u bytes at 0x%08x (%u-byte area) -> each thread's thread "
                        "pointer\n", tls_filesz, segment_bases[segment_index] + tls_start,
                tls_memsz);
    }
    if (!*entry_from_elf && !*have_module_start) {
        *entry_out = lowest | 1u;      /* the crt0 at the lowest loaded address, Thumb */
    }
    *image_low_out = lowest;
    *image_high_out = highest;
    close(fd);
    return memory;
}

static void print_help(const char* progname) {
    printf(
        "Usage: %s <eboot.elf> [options]\n"
        "\n"
        "WipEout 2048 static recompilation runtime.\n"
        "\n"
        "General options:\n"
        "  -h, --help               Show this help message and exit\n"
        "  --game-dir DIR           The folder with eboot.elf and data/ (default: build/game/ in a checkout,\n"
        "                           $XDG_DATA_HOME/w2k48-recomp/game when installed;\n"
        "                           the Flatpak launcher passes /app/share/w2k48-recomp/game)\n"
        "  --assets DIR             Directory mapped to guest app0: (default: <game dir>/data)\n"
        "  --savedata DIR           Directory mapped to guest savedata0: (default:\n"
        "                           $XDG_DATA_HOME/w2k48-recomp/savedata, i.e. ~/.local/share/w2k48-recomp/\n"
        "                           savedata; <assets>/../savedata with an explicit W2048_ROOT).\n"
        "                           Point it at a Vita3K save to boot with that save\n"
        "  --attract-timeout SEC    Shorten the frontend's attract-mode wait, which the game reads\n"
        "                           from Intro_Definition_<locale>.xml (default 60 s). Sets\n"
        "                           W2048_ATTRACT_TIMEOUT; the XML is rewritten as the guest reads it\n"
        "  --adhoc-addr A[/N]       Host address of this ad-hoc instance (sets W2048_ADHOC_ADDR). Sockets bind\n"
        "                           it and a send to 255.255.255.255 goes to its subnet's broadcast address\n"
        "                           (inferred from the interface that contains A, or /N): two instances on\n"
        "                           one host use 127.0.0.2 and 127.0.0.3. Default: no address, bind 0.0.0.0\n"
        "  --online                 Enable online play (no argument). Default: online disabled, the game sees no\n"
        "                           Online Pass and a signed-out PSN, as Vita3K without the add-on. The game's two\n"
        "                           server names resolve through the host's DNS unless --online-muis / --online-svo\n"
        "                           redirect them; any other name the game looks up is refused and logged\n"
        "  --online-muis ENDPOINT   With --online: where wipeout2048.muis.online.scee.com goes. ENDPOINT is a dotted\n"
        "                           IPv4 address, optional :port (192.0.2.50, 192.0.2.50:10071; host names are\n"
        "                           refused); a port replaces the game's (10071) for connections to that address\n"
        "  --online-svo ENDPOINT    With --online: where wipeout2048.online.scee.com goes; same syntax; a port\n"
        "                           replaces the game's SVO port (10062 on the Private Server Hub)\n"
        "  --online-username NAME   Console user name and, with --online, the PSN online ID (and account NAME+Vita):\n"
        "                           3-16 characters, letters, digits, '-', '_'; anything else is an error.\n"
        "                           Offline it is only the console user name the game shows. Default: W2048\n"
        "  --online-event ID[:SEED] Test switch, only with --online: fixes the online lobby's event id (and seed, default 1)\n"
        "                           for every instance in the game (the host's roll and re-pushes are overridden;\n"
        "                           joiners adopt the host's block, so give every instance the same value). Forces\n"
        "                           ONLY the first event: not after the session's first race start, and never a\n"
        "                           block with a non-zero flag byte (the post-race vote's result). Sets\n"
        "                           W2048_ONLINE_EVENT; see docs/notes/multiplayer-online.md for the id -> track table\n"
        "  --online-test-finish SECS Test switch, only with --online: SECS seconds after this instance's GO the LOCAL player\n"
        "                           finishes the event through the game's own lap-time path (Race: every lap time is set, the\n"
        "                           game starts its 40 s end-of-race deadline, the others follow; Combat: the score is raised\n"
        "                           to the target, untested). Sets W2048_ONLINE_TEST_FINISH; docs/notes/multiplayer-online.md online-54\n"
        "  --adhoc-peers X,Y        Peers outside the subnet (e.g. Vita3K on 192.0.2.203): broadcasts are\n"
        "                           also sent to them as unicast and their broadcasts are received\n"
        "  --rand-seed N            Pins the game's boot clock seeding to N; the game's own srand(x) calls are\n"
        "                           unchanged; without it the game seeds from the clock as on a console;\n"
        "                           not allowed with --online (sets W2048_RAND_SEED)\n"
#if 0 /* --skip-video disabled (ANOM-079): it hides the movie but the guest still waits its full
       * duration; use the navigation harness (tools/nav.py). Re-enable when ANOM-079 is fixed. */
        "  --skip-video             Skip the game's movies: sceMp4OpenFile fails and the guest's\n"
        "                           player takes its own skip branch (sets W2048_SKIP_VIDEO). The\n"
        "                           intro movie plays unless this is given\n"
#endif
        "  --blocks N               Block execution budget (default: 20000000)\n"
        "  --spin-limit N           Warn/stop on loop hangs; 0 disables both (default: 200000)\n"
        "  --slice N                Thread timeslice in blocks (default: 100000)\n"
        "  --signal-grace K         A thread that woke another keeps the CPU up to K extra slices (default 3 cooperative,\n"
        "                           0 with runner groups; 0 off; D71 workaround, W2048_SIGNAL_GRACE)\n"
        "  --threads rt|off         Runner groups (D71 option B, default on in the live binary): run Graphics::RenderThread on\n"
        "                           its own host thread (W2048_THREADS=rt|off|0). Modes that need a total order (--deterministic,\n"
        "                           --headless, capture/replay, block budgets, total-order traces) fall back to cooperative with\n"
        "                           one info line; an explicit --threads rt with them is refused with a message.\n"
        "                           W2048_THREADS_WATCHDOG_S (default 15) sets the stall-dump delay\n"
        "  --quiet                  Suppress progress printing during execution\n"
        "  --continue               Continue execution past missing blocks\n"
        "  --halt HEX               Halt execution when reaching hex address\n"
        "  --entry HEX              Override entry point address\n"
        "  --sp HEX                 Override initial stack pointer\n"
        "\n"
        "Tracing and diagnostics:\n"
        "  --trace N                Trace import calls every N calls\n"
        "  --trace-blocks N         Print every block address up to block count N\n"
        "  --trace-from N           Start block trace at block count N\n"
        "  --trace-threads          Include thread name/id in block trace\n"
        "  --trace-mode             Report every location that arrives in ARM state\n"
        "  --trace-time N           Print guest time, vblank count and retired instructions every N blocks\n"
        "  --trace-surfaces         Print scene target surfaces and GXM surface cache lookups\n"
        "  --trace-surface-cache    Print GXM color surface cache lookups in Vulkan renderer\n"
        "  --engine-logs            Show engine debug logs (guest stdout/printf output; off by default)\n"
        "  --dump ADDR LEN          Print guest memory after loading\n"
        "  --watch ADDR LEN         Report every write to guest memory range\n"
        "\n"
        "Timing and pacing:\n"
        "  --target-fps <30|60|120> Target frame rate (default: 60)\n"
        "  --pace-spin-us N         Host-clock pacing waits sleep until N us before the deadline, then\n"
        "                           spin (default 0 = plain sleep; sets W2048_PACE_SPIN_US)\n"
        "  --pacing-log PATH        Record frame pacing and stutter log to PATH (default: build/logs/pacing.log;\n"
        "                           'none' or 'off' disables logging; sets W2048_PACING_LOG)\n"
        "  --realtime-vblank        Read guest time and vblanks from host CLOCK_MONOTONIC instead\n"
        "                           of the deterministic instruction clock\n"
        "\n"
        "State capture & differential:\n"
        "  --snapshot-at HEX        Capture guest state (registers and touched memory) at address\n"
        "  --snapshot-span HEX      Address span to cover for loop snapshots\n"
        "  --snapshot-skip N        Skip N hits before capturing snapshot\n"
        "  --snapshot-on-spin       Capture snapshot when spin detector fires\n"
        "  --snapshot-file PATH     Output path for snapshot (default: <build>/snapshot.txt)\n"
        "  --snapshot-trail N       Record state entering next N blocks after snapshot\n"
#ifdef W2048_HAVE_LIVE
        "\n"
        "Live renderer options (recomp-live):\n"
        "  The live binary needs no flags: it starts the renderer, opens the window, dispatches\n"
        "  guest functions, paces to 60 Hz and runs until told to stop. These override that:\n"
        "  --headless               No desktop window (the renderer still runs)\n"
        "  --deterministic         Virtual instruction clock instead of 60 Hz pacing (parity runs);\n"
        "                           --no-pacing is the same thing\n"
        "  --block-dispatch         Legacy block-per-block dispatcher (bisecting an overlay)\n"
        "  --live                   Enable live Vulkan rendering (sets W2048_LIVE=1)\n"
        "  --window                 Open interactive SDL3 window on desktop (sets W2048_LIVE_WINDOW=1)\n"
        "  --nomap                  Disable guest memory mapping in Vulkan (sets W2048_PORT_NOMAP=1)\n"
        "  --dump-frames LIST       Dump comma-separated frame PPM images (sets W2048_LIVE_DUMP_FRAME)\n"
        "  --dump-dir DIR           Output directory for frame dumps (sets W2048_LIVE_DUMP_DIR)\n"
        "  --res-scale M|auto       Render resolution multiplier, 0.5 to 8 in steps of 0.25 (default 1;\n"
        "                           sets W2048_RES_SCALE). The window is 960M x 544M pixels, clamped to\n"
        "                           the desktop. auto: the largest step that fits the desktop (windowed)\n"
        "                           or the smallest that covers the screen (--fullscreen)\n"
        "  --fullscreen             Borderless desktop fullscreen, letterboxed (sets W2048_FULLSCREEN)\n"
        "  --audio-backend NAME     Audio backend: auto (default) | alsa | pulse | sdl | wasapi | coreaudio | null;\n"
        "                           only names built into this binary are accepted (sets W2048_AUDIO_BACKEND).\n"
        "                           null plays nothing but consumes at the device rate, so the guest's audio\n"
        "                           timing is unchanged. auto = the first of alsa, pulse, sdl that opens; a run\n"
        "                           with no window (headless) defaults to null\n"
        "  --audio-device NAME      alsa: the PCM name (list: aplay -L; default \"default\"); pulse: the sink name\n"
        "                           (list: pactl list short sinks; default @DEFAULT_SINK@). Ignored, with a\n"
        "                           warning, by sdl, wasapi, coreaudio and null (sets W2048_AUDIO_DEVICE)\n"
        "  --window-pos X,Y         Place the window's top-left at desktop X,Y (sets W2048_WINDOW_POS; X11/XWayland\n"
        "                           only - SDL_VIDEODRIVER=x11 on a Wayland desktop; a Wayland client cannot place itself,\n"
        "                           and some compositors (COSMIC) ignore it for XWayland windows too)\n"
        "  --frame-counter          Draw the frame number and vblanks since the last frame (7-segment, top-left) into\n"
        "                           the presented image and write build/logs/frames-<time>.csv (sets W2048_FRAME_COUNTER)\n"
        "  --frame-log PATH         Per-presented-frame CSV: frame,guest_us,host_ns,vblanks,dt_us (sets W2048_FRAME_LOG)\n"
        "  --screen-filter NAME     Nearest, Bilinear, Bicubic, FXAA or FSR (default Bilinear;\n"
        "                           sets W2048_SCREEN_FILTER)\n"
        "  --aniso N                Anisotropic filtering 1, 2, 4, 8 or 16 (default 1; sets W2048_ANISO)\n"
        "\n"
        "Live environment variables:\n"
        "  W2048_LIVE=1             Enable live Vulkan rendering session\n"
        "  W2048_PORT_NOMAP=1       Disable guest memory mapping (not needed; the default mapping is stable)\n"
        "  W2048_LIVE_WINDOW=1      Show live desktop window (hidden by default); keys: Space Cross,\n"
        "                           Backspace/Escape Circle, X Square, Y Triangle, arrows d-pad,\n"
        "                           Return Start, Tab Select, Q/E L1/R1, U/O L2/R2, P PS\n"
        "  W2048_LIVE_ASYNC=0|1     Renderer on its own submit thread. Default 1 for a realtime run with a window;\n"
        "                           off for --deterministic, --headless, capture and order-sensitive traces\n"
        "  W2048_LIVE_INPUT_PUSHKEYS=KEY@FIRST-LAST\n"
        "                           Press a key through the real event path for a frame range, so the\n"
        "                           window's input can be tested without a human (KEY: space, enter,\n"
        "                           escape, x, up, ... or a scancode; LAST may be omitted)\n"
        "  W2048_TRACE_INPUT=1      Print every change of the pad the live port reports\n"
        "  W2048_LIVE_DUMP_FRAME=N  Dump rendered images for frame N (comma-separated list)\n"
        "  W2048_LIVE_DUMP_DIR=DIR  Directory for dumped PPM images (e.g. work/dumps)\n"
        "  W2048_LIVE_ASSETS=DIR    Directory for shaders-builtin (default: cache/)\n"
        "  W2048_PAD=BUTTONS[@TIME] Script button inputs (e.g. 0x4000@1000 for CROSS)\n"
        "  W2048_SPIN_SKIP=0        Disable fast-forwarding of user-space busy-waits\n"
        "  W2048_SPIN_STEP_US=US    Grant step for busy-wait fast-forwarding (default: 1000)\n"
        "  W2048_TRACE_SPIN=1       Trace detected busy-waits and granted virtual time\n"
        "  W2048_TRACE_MODE_REGISTRY=<from>[-<to>]\n"
        "                           Print the game-mode registry (0x81965b28) when it changes in\n"
        "                           that block window: entry count, mode pointer and mode name\n"
        "  W2048_ENGINE_LOGS=1      Show engine debug logs (guest stdout/printf output; off by default)\n"
        "  W2048_PACING_LOG=PATH    Record frame pacing and stutter log to PATH (default: build/logs/pacing.log;\n"
        "                           'none' or 'off' disables logging)\n"
#endif
        "\n",
        progname);
}

static volatile sig_atomic_t g_sigint_received = 0;
static void handle_sigint(int sig) {
    (void)sig;
    g_sigint_received = 1;
}

/* `--watch ADDR LEN`: report every change to a stretch of guest memory, with the code that made it.
 *
 * One implementation, because this used to have two: the block loop's copy honoured
 * `W2048_WATCH_FROM` and the import path's did not, so every windowed watch was un-windowed for
 * writes made by an HLE import and the reader had no way to tell (GUARDRAILS 31, 54).
 *
 * `W2048_WATCH_VALUE=<hex>` narrows a watch to the change that matters: report only the transition
 * after which the range's first word holds that value, and keep reporting such transitions for the
 * whole run (the 24-change cap exists to stop a busy address flooding the log, and a filtered watch
 * is not busy). Naming *who writes one wrong value* is otherwise impossible on the stack, where a
 * slot is rewritten by every frame that passes through it: a watch windowed near the crash reports
 * nothing at all when the write happened millions of blocks earlier, and an un-windowed watch stops
 * after 24 unrelated frames. `W2048_WATCH_MAX=<n>` changes the unfiltered cap. */
typedef struct WatchState {
    u32 address;
    u32 length;
    u64 from;
    u32 max_reports;
    u32 value;
    int by_value;
    int valid;
    u32 count;
    u8 seen[256];
} WatchState;

static void watch_check(WatchState* const watch, const u8* const memory, const u64 blocks_run,
                        const int from_import, const u32 at, const char* const library,
                        const char* const name, const char* const thread) {
    if (!watch->valid) {
        return;
    }
    const u8* const now = memory + watch->address;
    if (blocks_run < watch->from) {
        memcpy(watch->seen, now, watch->length);
        return;
    }
    if (memcmp(watch->seen, now, watch->length) == 0) {
        return;
    }
    memcpy(watch->seen, now, watch->length);
    if (watch->by_value) {
        u32 word = 0;
        const u32 size = watch->length < 4 ? watch->length : 4;
        memcpy(&word, now, size);
        if (size == 4 ? (word != watch->value) : ((word & ((1u << (size * 8)) - 1u)) != watch->value)) {
            return;
        }
    }
    if (from_import) {
        fprintf(stderr, "watch: 0x%08x changed at block %llu after %s::%s (called from 0x%08x) "
                        "in %s:\n",
                watch->address, (unsigned long long)blocks_run, library, name, at, thread);
    } else {
        fprintf(stderr, "watch: 0x%08x changed at block %llu during the block at 0x%08x in %s:\n",
                watch->address, (unsigned long long)blocks_run, at, thread);
    }
    for (u32 index = 0; index < watch->length; index += 16) {
        fprintf(stderr, "  %08x: ", watch->address + index);
        for (u32 byte = 0; byte < 16 && index + byte < watch->length; byte++) {
            fprintf(stderr, "%02x ", now[index + byte]);
        }
        fprintf(stderr, "\n");
    }
    if (watch->by_value) {
        return;
    }
    if (++watch->count >= watch->max_reports) {
        watch->valid = 0;
        fprintf(stderr, "watch: too many changes, stopping (W2048_WATCH_MAX raises the cap; "
                        "W2048_WATCH_VALUE reports only one value)\n");
    }
}

/* ---- the guest dispatch loop (task-96, D71 option B step 1) --------------------------------------
 * `dispatch_run` is the loop that used to be the body of main(): it runs one runner group's guest
 * threads cooperatively until the budget or a stop reason. Today there is exactly one instance,
 * holding every guest thread. DispatchState holds everything the loop reads or writes, so a later
 * step can run a second instance for one thread group (Graphics::RenderThread alone).
 *
 * Per-group fields (a second instance needs its own): current, ctx, location, slice_started,
 * grace_used, next_quit_check, next_progress_at, history[]/history_at, stepping_over,
 * context_switches, stop_reason, the group's thread set (not modelled yet: guest_thread_schedule()
 * picks from every thread).
 * Shared fields (one value for the process, read-only in the loop): the configuration block
 * (budget, slice, grace, trace and snapshot switches, halt/missing paths), memory, main_thread.
 * Shared and mutated (need the future kernel lock or per-group copies): watch_state, the mode
 * registry trace state, missing_blocks and the missing_seen list, snapshot_* counters,
 * spin_just_warned, record_history. The file-scope counters (blocks_run, imports_called, the spin
 * table, fn_* counters) are globals today and stay that way in this step. */
typedef struct DispatchState {
    /* configuration (shared, read-only in the loop) */
    u64 block_budget;
    u32 halt_address;
    const char* missing_path;
    int carry_on;
    u64 trace_blocks;
    u64 trace_from;
    u64 spin_limit;
    u64 missing_budget;
    u64 trace_imports;
    int quiet;
    u64 thread_slice;
    u64 signal_grace;
    int trace_threads;
    int trace_modes;
    u64 trace_time;
    u32 snapshot_at;
    u32 snapshot_span;
    u64 snapshot_skip;
    int snapshot_on_spin;
    const char* snapshot_path;
    u64 snapshot_trail_blocks;
    u8* memory;
    u64 memory_size;
    GuestThread* main_thread;
    int record_history;
    u64 mode_registry_from;
    u64 mode_registry_to;
    /* per-group scheduler and position state */
    GuestThread* current;
    GuestCtx* ctx;
    u64 location;
    u64 slice_started;
    u64 grace_used;
    u64 next_quit_check;
    u64 next_progress_at;
    u32 history[8];
    u32 history_at;
    int stepping_over;
    u64 context_switches;
    const char* stop_reason;
    /* shared diagnostics state */
    WatchState watch_state;
    u32 mode_registry_begin;
    u32 mode_registry_end;
    u32 mode_registry_current;
    u32 mode_registry_id;
    u64 missing_blocks;
    size_t missing_seen_count;
    u64 snapshot_seen;
    u64 snapshot_matches;
    int snapshot_taken;
    int spin_just_warned;
} DispatchState;

static int dispatch_run(DispatchState* const d) {
    /* The loop below is the old main() body verbatim. The hot scalars are loaded into locals of
     * the same names (so the generated code is the one main() had) and the state that outlives the
     * call is stored back at the end. */
    const u64 block_budget = d->block_budget;
    const u32 halt_address = d->halt_address;
    const char* const missing_path = d->missing_path;
    const int carry_on = d->carry_on;
    const u64 trace_blocks = d->trace_blocks;
    const u64 trace_from = d->trace_from;
    const u64 spin_limit = d->spin_limit;
    const u64 missing_budget = d->missing_budget;
    const u64 trace_imports = d->trace_imports;
    const int quiet = d->quiet;
    const u64 thread_slice = d->thread_slice;
    const u64 signal_grace = d->signal_grace;
    const int trace_threads = d->trace_threads;
    const int trace_modes = d->trace_modes;
    const u64 trace_time = d->trace_time;
    const u32 snapshot_at = d->snapshot_at;
    const u32 snapshot_span = d->snapshot_span;
    const u64 snapshot_skip = d->snapshot_skip;
    const int snapshot_on_spin = d->snapshot_on_spin;
    const char* const snapshot_path = d->snapshot_path;
    const u64 snapshot_trail_blocks = d->snapshot_trail_blocks;
    u8* const memory = d->memory;
    const u64 memory_size = d->memory_size;
    GuestThread* const main_thread = d->main_thread;
    const int record_history = d->record_history;
    const u64 mode_registry_from = d->mode_registry_from;
    const u64 mode_registry_to = d->mode_registry_to;
    const int threaded = g_threads_on;       /* runner groups (D71): a stop request from the other runner ends this one too */
    GuestThread* current = d->current;
    GuestCtx* ctx = d->ctx;
    u64 location = d->location;
    u64 slice_started = d->slice_started;
    u64 grace_used = d->grace_used;
    u64 next_quit_check = d->next_quit_check;
    u64 next_progress_at = d->next_progress_at;
    u32* const history = d->history;
    u32 history_at = d->history_at;
    int stepping_over = d->stepping_over;
    u64 context_switches = d->context_switches;
    const char* stop_reason = d->stop_reason;
    u32 mode_registry_begin = d->mode_registry_begin;
    u32 mode_registry_end = d->mode_registry_end;
    u32 mode_registry_current = d->mode_registry_current;
    u32 mode_registry_id = d->mode_registry_id;
    u64 missing_blocks = d->missing_blocks;
    size_t missing_seen_count = d->missing_seen_count;
    u64 snapshot_seen = d->snapshot_seen;
    u64 snapshot_matches = d->snapshot_matches;
    int snapshot_taken = d->snapshot_taken;
    int spin_just_warned = d->spin_just_warned;
    /* Only distinct addresses count against the budget, otherwise a run spends it on the
     * same gap over and over. */
    static u32 missing_seen[4096];
    /* The window's close button was only asked about when `blocks_run & 0xFFFF == 0`, an exact
     * match: the block dispatcher advances one block per iteration and hits it, but a
     * function-dispatch chain advances `blocks_run` by hundreds, and a chain that straddles the
     * boundary steps straight over it - so clicking X did nothing until the budget ran out. Ask on a
     * *window* of blocks instead: the same rate of checks (one per 65,536 blocks, one compare per
     * block), and a stepped-over multiple cannot hide the request. */
    while (blocks_run < block_budget) {
        if (g_sigint_received) {
            stop_reason = "interrupted by user (SIGINT)";
            break;
        }
        if (blocks_run >= next_quit_check) {
            next_quit_check = blocks_run + 0x10000;
            if (gxm_live_should_quit()) {
                stop_reason = "window closed / quit requested";
                break;
            }
            if (threaded) {
                const char* const requested = guest_threads_stop_requested();
                if (requested != NULL) {
                    stop_reason = requested;
                    break;
                }
            }
        }
        /* Scheduling happens between blocks and only between blocks: a guest thread can only
         * block or yield in an import, which the dispatcher answers, so there is no
         * asynchronous switch to reason about. The slice makes a thread that never blocks
         * share the CPU with the others. */
        int slice_ended = thread_slice != 0 && blocks_run != 0 &&
                          (blocks_run - slice_started) >= thread_slice;
        /* Signal grace (workaround for docs/DECISIONS.md D71, ANOM-092; see `signal_grace` above): a
         * slice that ends after the running thread woke another does not switch to it yet. The
         * slice re-arms (GUARDRAILS 76) so the fn-dispatch chain limit below measures to the new
         * boundary. */
        if (slice_ended && signal_grace != 0 && current->state == GUEST_THREAD_RUNNING &&
            current->woke_other && grace_used < signal_grace) {
            grace_used++;
            current->woke_other = 0;
            slice_started = blocks_run;
            slice_ended = 0;
        }
        if (current->state != GUEST_THREAD_RUNNING || slice_ended) {
            if (trace_modes && location != 0 && ((location >> 32) & 1u) == 0) {
                fprintf(stderr, "  saving an arm location 0x%016llx for %s\n",
                        (unsigned long long)location, current->name);
            }
            current->resume_location = location;
            GuestThread* next = guest_thread_schedule();
            if (next == NULL) {
                if (g_sigint_received) {
                    stop_reason = "interrupted by user (SIGINT)";
                    break;
                }
                if (gxm_live_should_quit()) {
                    stop_reason = "window closed / quit requested";
                    break;
                }
                /* Nothing can run *now*: if something is sleeping until a moment, wait for it
                 * rather than calling the run over. */
                if (guest_threads_idle()) {
                    continue;
                }
                {
                    const char* const requested = threaded ? guest_threads_stop_requested() : NULL;
                    stop_reason = requested != NULL ? requested
                                                    : "no thread can run any more (all dormant, blocked or faulted)";
                }
                break;
            }
            if (next != current) {
                if (trace_threads) {
                    fprintf(stderr, "  thread switch -> %s (id 0x%08x), resuming at "
                                    "0x%08x%s", next->name, next->id,
                            (u32)(next->resume_location & 0xFFFFFFFFu),
                            ((next->resume_location >> 32) & 1) ? "/t" : "/a");
                    if (getenv("W2048_TRACE_THREADS_AT") != NULL) {   /* E1: where the switch fell */
                        fprintf(stderr, " [block %llu from %s]", (unsigned long long)blocks_run,
                                current->name);
                    }
                    fprintf(stderr, "\n");
                }
                current = next;
                location = current->resume_location;
                context_switches++;
                if (callgraph_active) {
                    callgraph_disarm(current->id);
                }
            }
            /* A slice that ended re-arms even when the same thread keeps the CPU: otherwise a
             * single runnable thread - the boot, for its first ~158M blocks - stays past its
             * first slice forever, `blocks_run >= slice_started + thread_slice` holds on every
             * block, and the chain branch below never starts one (ANOM-034, GUARDRAILS 76). */
            if (slice_ended) {
                slice_started = blocks_run;
            }
            grace_used = 0;
            current->woke_other = 0;
            ctx = &current->ctx;
        }
        /* The next block is either what the previous block returned, or - when it
         * returned 0 - wherever the guest's PC register now points. */
        if (location == 0) {
            location = ctx->r[15] | ((u64)ctx->t << 32);
            if (trace_modes && ctx->t == 0) {
                fprintf(stderr, "  arm state in %s from the pc: pc=0x%08x lr=0x%08x last 0x%08x\n",
                        current->name, ctx->r[15], ctx->r[14], history[(history_at - 1) % 8]);
            }
        }
        const u32 pc = (u32)(location & 0xFFFFFFFFu);
        const int thumb = (int)((location >> 32) & 1u);

        /* The reference trace of a capture: the state each block is entered with, recorded
         * before it runs, so a chain step in the differential can be checked against what
         * the run itself did. */
        if (snapshot_trail.file != NULL) {
            if (snapshot_trail_line(location, ctx)) {
                stop_reason = "snapshot taken (the state is in --snapshot-file)";
                break;
            }
        }

        if (pc == GUEST_THREAD_EXIT_ADDRESS && current != main_thread) {
            /* A thread returned to the address the runtime handed it: it has ended. */
            if (trace_threads) {
                fprintf(stderr, "  thread exit %s (id 0x%08x) after %llu blocks\n",
                        current->name, current->id, (unsigned long long)current->blocks_run);
            }
            guest_thread_exit((s32)ctx->r[0]);
            guest_bkl_lock();
            guest_gxm_lock();
            gxm_display_thread_exited(current->id);
            guest_gxm_unlock();
            guest_bkl_unlock();
            location = 0;
            continue;
        }
        if (pc == GUEST_THREAD_EXIT_ADDRESS) {
            /* The main thread's entry function returned: the module is done. */
            stop_reason = "the main thread returned (its entry function ended)";
            break;
        }
        if (pc == halt_address) {
            /* --halt asked for a stop at a specific address. */
            stop_reason = "the guest reached the address asked for with --halt";
            break;
        }

        /* The last eight blocks are printed by the diagnostics only - the no-lifted-block message
         * (suppressed by --quiet) and the trace-mode/thread messages - so a run that has none of
         * them on does not pay two stores and two increments per block. */
        if (record_history) {
            history[history_at % 8] = pc;
            history_at++;
            current->history[current->history_at % 8] = location;
            current->history_at++;
        }


        if (pc == led_import_address && led_import_address != 0 && trace_imports == 0 &&
            import_call_trace_limit == 0 && !trace_modes && !d->watch_state.valid) {
            /* `SceDebugLed::sceKernelSetGPO`: answer 0, touch nothing, return to the link register.
             * Counted exactly as the generic path counts it, so the import report and the spin
             * detector's signature see the same numbers. */
            ImportState* const led = led_import;
            if (led->calls == 0) {
                led->first_caller = ctx->r[14];
            }
            led->calls++;
            imports_called++;
            imports_by_hle++;
            ctx->hle_name = led->name;
            ctx->r[0] = 0;
            ctx->r[15] = ctx->r[14] & ~1u;
            ctx->t = (u8)(ctx->r[14] & 1u);
            blocks_run++;
            location = 0;
            continue;
        }

        ImportState* import = pc_in_import_window(pc) ? import_by_address(pc) : NULL;
        if (import) {
            /* An import stub: on hardware the loader patches this address to point at the
             * library, so the HLE layer answers here instead. An import the runtime cannot
             * answer gets what the stub's own body returns, -1, which is faithful to the
             * image but almost never what the game expects. */
            import->calls++;
            ctx->hle_name = import->name;
            const u32 imported_from = ctx->r[14];
            if (import->calls == 1) {
                import->first_caller = ctx->r[14];
            }
            if (trace_imports && imports_called < trace_imports) {
                fprintf(stderr, "  import %s::%s (from 0x%08x)\n", import->library,
                        import->name, ctx->r[14]);
            }
            imports_called++;
            /* W2048_TRACE_IMPORT_CALLS=<n>: when set to a positive integer, print one line per
             * import call - answered or not - for the first n calls, in call order. The caller's
             * link register is what separates the eboot's own calls from loader and firmware
             * calls when this list is diffed against Vita3K's (Phase B).
             *   import 0x<call_index> <library>::<name> [nid=0x<nid>] r0=<hex> r1=<hex> r2=<hex> r3=<hex> lr=<hex> */
            const int trace_limit = import_call_trace_limit;
            if (trace_limit > 0 && imports_called <= (u64)trace_limit) {
                fprintf(stderr, "import 0x%llx %s::%s [nid=0x%08x] r0=0x%08x r1=0x%08x r2=0x%08x r3=0x%08x lr=0x%08x\n",
                        (unsigned long long)imports_called, import->library, import->name, import->nid,
                        ctx->r[0], ctx->r[1], ctx->r[2], ctx->r[3], ctx->r[14]);
            }
            if (import->hle != NULL) {
                imports_by_hle++;
                hle_note_caller_lr(ctx->r[14]);
                current->in_hle = 1;
                const int tt_old = tt_push(import->tt_bucket);
                hle_run_locked(import, ctx);
                import_note_result(import, ctx->r[0]);
                tt_pop(tt_old);
                current->in_hle = 0;
                if (boot_tasks_trace_on && ctx->r[0] == 0xFFFFFFFFu) {
                    boot_tasks_note_import(import->library, import->name, ctx->r[0], 0, imported_from);
                }
            } else {
                ctx->r[0] = 0xFFFFFFFFu;
                import_note_result(import, ctx->r[0]);
                if (boot_tasks_trace_on) {
                    boot_tasks_note_import(import->library, import->name, ctx->r[0], 1, imported_from);
                }
            }
            ctx->r[15] = ctx->r[14] & ~1u;
            ctx->t = (u8)(ctx->r[14] & 1u);
            if (trace_modes && ctx->t == 0) {
                fprintf(stderr, "  import %s::%s returned to the link register in %s, which is "
                                "even: 0x%08x (called from 0x%08x)\n", import->library,
                        import->name, current->name, ctx->r[14], imported_from);
            }
            blocks_run++;
            /* A change made by an *import* is reported here rather than after the block, and
             * `watch_check` is the one implementation both sites use (GUARDRAILS 54). */
            watch_check(&d->watch_state, memory, blocks_run, 1, imported_from, import->library,
                        import->name, current->name);
            location = 0;
            continue;
        }

        if (trace_modes && thumb == 0) {
            fprintf(stderr, "  arm state at location 0x%016llx (t=%d, cpsr T=%d) in %s, whose "
                            "last blocks were:", (unsigned long long)location, ctx->t,
                    (ctx->cpsr >> 5) & 1, current->name);
            for (u32 step = (current->history_at > 6 ? current->history_at - 6 : 0);
                 step + 1 < current->history_at; step++) {
                const u64 past = current->history[step % 8];
                fprintf(stderr, " 0x%08x%s", (u32)(past & 0xFFFFFFFFu),
                        ((past >> 32) & 1) ? "/t" : "/a");
            }
            fprintf(stderr, "\n");
        }

        /* W2048_FN_DISPATCH=1: if this location belongs to a guest function emitted as one C
         * function, run the whole chain of blocks in one call. The chain is bounded by the same
         * budget and slice the block-by-block path checks between blocks, and it reports how
         * many blocks and import stubs it ran, so the run's counters stay exactly what they
         * were. `c->yielded` comes back set when an import left the thread not running, which
         * is the one case where the chain must unwind to the scheduler here. */
        if (fn_dispatch) {
            GuestFn const chain_fn = fn_lookup(location);
            if (chain_fn != NULL) {
                u64 chain = block_budget - blocks_run;
                if (thread_slice != 0) {
                    if (blocks_run < slice_started + thread_slice) {
                        const u64 left = slice_started + thread_slice - blocks_run;
                        if (left < chain) {
                            chain = left;
                        }
                    } else {
                        chain = 0;
                    }
                }
                if (next_progress_at > blocks_run && next_progress_at - blocks_run < chain) {
                    chain = next_progress_at - blocks_run;
                }
                /* The clock print fires only when `blocks_run` lands exactly on a multiple, so a
                 * chain that stepped over one would silently lose that line - an instrument
                 * that skips its own boundary is worse than none. */
                if (trace_time != 0) {
                    const u64 next_trace = (blocks_run / trace_time + 1) * trace_time;
                    if (next_trace - blocks_run < chain) {
                        chain = next_trace - blocks_run;
                    }
                }
                if (chain > fn_chain_max) {
                    chain = fn_chain_max;
                }
                if (chain != 0) {
                    const u64 entered = location;
                    const u64 before_blocks = ctx->blocks_run;
                    const u64 before_imports = ctx->import_blocks;
                    ctx->block_limit = ctx->blocks_run + ctx->import_blocks + chain;
                    ctx->yielded = 0;
                    const u64 returned = chain_fn(ctx, location);
                    const u64 ran = ctx->blocks_run - before_blocks;
                    const u64 answered = ctx->import_blocks - before_imports;
#if !W2048_RELEASE
                    if (__builtin_expect(hops_on, 0) && blocks_run >= hops_from && hle_display_count() >= hops_from_frame) {
                        /* flags: 1 yielded, 2 chain full (budget/slice/chain bound), 4 returned 0, 8 thumb target */
                        const u32 tgt = returned ? (u32)(returned & 0xFFFFFFFFu) : ctx->r[15];
                        hop_record((u32)(entered & 0xFFFFFFFFu), tgt, ctx->r[14],
                                   (ctx->yielded ? 1u : 0u) | (ir_chain_full(ctx) ? 2u : 0u) |
                                   (returned == 0 ? 4u : 0u), ran + answered);
                    }
#endif
                    ctx->block_limit = 0;
                    blocks_run += ran + answered;
                    current->blocks_run += ran;
                    fn_calls++;
                    tt_count(TTC_DISPATCH);
                    fn_blocks += ran + answered;
                    fn_imports += answered;
#if W2048_RELEASE
                    /* Release profile: the per-chain profile (W2048_PROFILE_FN) is a reference-only
                     * instrument; this drops one cross-unit call per chain. It reads and writes no
                     * guest state; the exit report would be empty, hence the warning at start-up. */
                    if (0) {
#else
                    if (profiler_is_active()) {
#endif
                        profiler_record_dispatch(location, ran + answered);
                    }
                    if (spin_limit != 0 && ran + answered != 0) {
                        tt_count(TTC_SPIN);
                        /* The chain stands for many blocks, and the hang detector samples one
                         * address per dispatch: its entry is the sample the loop takes below,
                         * and this is its exit, so a hang inside a chain is seen at both ends
                         * of it. The two samples together charge the chain's whole block count
                         * to `spin_limit`, which keeps the limit meaning blocks - not
                         * dispatches - in both dispatch shapes. */
                        spin_sample(current->id, ctx, (u32)(returned & 0xFFFFFFFFu),
                                    (u32)(ran + answered - 1), imports_called,
                                    context_switches);
                    }
                    if (ctx->yielded) {
                        fn_yields++;
                    }
                    if (trace_time != 0 && blocks_run % trace_time == 0) {
                        trace_clock();
                    }
                    if (trace_fn && blocks_run >= fn_trace_from && blocks_run <= fn_trace_to) {
                        fprintf(stderr, "chain at %llu: 0x%08x->0x%08x ran=%llu imports=%llu "
                                        "limit=%llu instr=%llu\n",
                                (unsigned long long)(blocks_run - ran - answered),
                                (u32)(entered & 0xFFFFFFFFu), (u32)(returned & 0xFFFFFFFFu),
                                (unsigned long long)ran, (unsigned long long)answered,
                                (unsigned long long)chain,
                                (unsigned long long)ctx->instructions_run);
                    }
                    if (callgraph_active) {
                        callgraph_disarm(current->id);
                    }
                    if (ctx->faulted) {
                        stop_reason = ctx->fault;
                        break;
                    }
                    /* A chain that ran no block at all and came back to where it started is
                     * the one shape that cannot make progress: the entry location is not in the
                     * function's switch, or it faulted on the way in. (A chain that *did* run a
                     * block and returns its own location is a self-loop handing back at the
                     * budget boundary, which is exactly what it should do.) */
                    if (ran == 0 && returned == entered) {
                        static char stuck[160];
                        snprintf(stuck, sizeof stuck,
                                 "guest_fn dispatch made no progress at 0x%08x", pc);
                        stop_reason = stuck;
                        break;
                    }
                    location = returned;
                    continue;
                }
            }
        }

        const char* function_name = NULL;
        u32 block_index = 0;
        GuestBlockFn function = block_lookup(location, &function_name, &block_index);
        if (!function) {
            if (ctx->faulted) {
                stop_reason = ctx->fault;
            } else {
                static char message[256];
                snprintf(message, sizeof message, "no lifted block at 0x%08x (%s)", pc,
                         thumb ? "thumb" : "arm");
                stop_reason = message;
                if (!quiet) {
                    fprintf(stderr, "  the last blocks were:");
                    for (u32 step = (history_at > 8 ? history_at - 8 : 0); step < history_at;
                         step++) {
                        fprintf(stderr, " 0x%08x", history[step % 8]);
                    }
                    fprintf(stderr, "\n");
                    /* A stop is the one place the guest's own registers are the evidence: which
                     * pointer was followed, and where it came from. A jump to an address that is
                     * inside the guest's *heap* is a call through a corrupted or fabricated
                     * object, and r0-r4 plus the return address name the caller. */
                    fprintf(stderr, "  registers:");
                    for (u32 index = 0; index < 13; index++) {
                        fprintf(stderr, " r%u=0x%08x", index, ctx->r[index]);
                    }
                    fprintf(stderr, " sp=0x%08x lr=0x%08x\n", ctx->r[13], ctx->r[14]);
                    fprintf(stderr, "  at sp:");
                    for (u32 index = 0; index < 16; index++) {
                        const u32 at = ctx->r[13] + index * 4;
                        fprintf(stderr, " %08x", (at + 4 <= GUEST_MEMORY_SIZE)
                                                     ? (unsigned)module_u32(ctx->mem, at) : 0u);
                    }
                    fprintf(stderr, "\n");
                    /* Say which kind of stop this is, because the two look identical in the
                     * "no lifted block" line and are debugged very differently: a target that is
                     * not code at all is an indirect branch through a bad pointer (a virtual call
                     * on a NULL or corrupted object), which `lr` names the caller of, while a
                     * target inside the image is a block nobody has lifted yet. */
                    if (!(pc >= code_low && pc < code_high)) {
                        fprintf(stderr,
                                "  not code: %s; lr=0x%08x is the call that took it (an earlier "
                                "frame in 'at sp' is its caller)\n",
                                pc == 0 ? "an indirect call through a NULL pointer"
                                        : "a branch to an address outside the code segment "
                                          "(a return through a corrupted frame does this)",
                                ctx->r[14]);
                    }
                }
                /* Record it: this is the feedback that decides what else to lift. An
                 * address execution reached is code by definition, which no static
                 * heuristic can promise. */
                int is_new = 1;
                for (size_t index = 0; index < missing_seen_count; index++) {
                    if (missing_seen[index] == pc) {
                        is_new = 0;
                        break;
                    }
                }
                if (is_new && missing_seen_count < 4096) {
                    missing_seen[missing_seen_count++] = pc;
                    /* Only addresses inside the image are worth recording. Once an
                     * unimplemented import has been answered with -1 the guest computes
                     * PCs out of it, and stepping forward from one of those walks through
                     * an address space that holds no code: a run once recorded 4000 of
                     * them, all noise, and they cost the next walk its time. An address
                     * outside the image cannot be lifted either way, so recording it only
                     * fills the roots file with junk. */
                    /* ...and only inside the *executable* segment: a branch through a pointer
                     * that is not code (a return through a corrupted frame, a data address) lands
                     * in the image's data half, cannot be lifted, and - because the roots file is
                     * a prerequisite of the IR dump - used to invalidate the whole generated build
                     * on the next `make`. */
                    const int inside_image = pc >= code_low && pc < code_high;
                    if (!stepping_over && inside_image && missing_path != NULL) {
                        FILE* missing = fopen(missing_path, "a");
                        if (missing) {
                            fprintf(missing, "0x%08x %s\n", pc, thumb ? "thumb" : "arm");
                            fclose(missing);
                        }
                    }
                }
                missing_blocks += (u64)is_new;
                if (carry_on && missing_blocks < missing_budget) {
                    /* Discovery mode: step over the gap as if it were nothing, so a single
                     * run reports a whole contiguous stretch of missing blocks instead of
                     * only the first. The state is knowingly wrong from here on: this is a
                     * survey of what to lift, not a run of the game. */
                    stepping_over = 1;
                    location = (u64)(pc + (thumb ? 2u : 4u)) | ((u64)thumb << 32);
                    blocks_run++;
                    continue;
                }
            }
            break;
        }

        if (hot_count != NULL) {
            hot_count[block_index]++;
        }
        if (callgraph_active) {
            callgraph_at_entry(current->id, pc, function_name, ctx);
        }

        /* A hang wears this shape: a thread stays inside one small stretch of code for far
         * longer than any legitimate loop could. A division by zero looks exactly like this
         * from the outside, and a hang that silently runs to the budget costs a whole run and
         * reports nothing - so name it here, with the registers. */
        const u32 spin_slot = current->id & (SPIN_SLOTS - 1);
        if (spin_limit != 0) {
            tt_count(TTC_SPIN);
            spin_sample(current->id, ctx, pc, 1, imports_called, context_switches);
        }
        /* W2048_TRACE_BLOCK=0x813ad0a0 dumps the registers each time that block runs (the
         * first 200 times). A wrong *value* is invisible in a block trace - the trace says which
         * code ran, not what it saw - and the answer to "why did it take this branch" is always
         * the registers that reached it.
         * W2048_TRACE_BLOCK_FROM=<block> ignores hits before that block, so a state that only
         * misbehaves after boot does not spend the budget on the same address early on;
         * W2048_TRACE_BLOCK_HITS=<n> changes the cap. */
        if (trace_block_active) {
            static u32 trace_blocks[4];
            static u32 trace_block_hits;
            static u64 trace_block_from;
            static u32 trace_block_limit = 200;
            static int trace_block_ready = 0;
            if (!trace_block_ready) {
                trace_block_ready = 1;
                const char* from = getenv("W2048_TRACE_BLOCK_FROM");
                if (from != NULL) {
                    trace_block_from = strtoull(from, NULL, 10);
                }
                const char* limit = getenv("W2048_TRACE_BLOCK_HITS");
                if (limit != NULL) {
                    trace_block_limit = (u32)strtoul(limit, NULL, 10);
                }
                const char* want = getenv("W2048_TRACE_BLOCK");
                if (want != NULL) {
                    char text[128];
                    snprintf(text, sizeof text, "%s", want);
                    char* cursor = text;
                    for (int slot = 0; slot < 4 && cursor != NULL && *cursor != 0; slot++) {
                        char* comma = strchr(cursor, ',');
                        if (comma != NULL) {
                            *comma = 0;
                        }
                        trace_blocks[slot] = (u32)strtoul(cursor, NULL, 16);
                        cursor = (comma != NULL) ? comma + 1 : NULL;
                    }
                }
            }
            int watched = -1;
            for (int slot = 0; slot < 4; slot++) {
                if (trace_blocks[slot] != 0 && pc == trace_blocks[slot]) {
                    watched = slot;
                    break;
                }
            }
            if (watched >= 0 && blocks_run >= trace_block_from &&
                trace_block_hits < trace_block_limit) {
                trace_block_hits++;
                fprintf(stderr, "  #%u block 0x%08x at %llu in %s (%s):", trace_block_hits, pc,
                        (unsigned long long)blocks_run,
                        function_name ? function_name : "?", current->name);
                for (int r = 0; r < 13; r++) {
                    fprintf(stderr, " r%d=0x%x", r, ctx->r[r]);
                }
                fprintf(stderr, " sp=0x%x lr=0x%x cpsr=0x%08x", ctx->r[13], ctx->r[14],
                        ctx->cpsr);
                /* The scalar registers as floats as well: a frame-time or geometry question is
                 * about s0..s31, and a register trace that only prints r0-r12 cannot answer "what
                 * dt did this block see" (which is how the frontend's dt==0 branch was found). */
                for (int v = 0; v < 4; v++) {
                    const u32 bits = (u32)ir_get_vector(ctx, v);
                    float as_float;
                    memcpy(&as_float, &bits, sizeof as_float);
                    fprintf(stderr, " s%d=0x%08x(%.6g)", v, bits, (double)as_float);
                }
                fprintf(stderr, "\n");
            }
        }

        /* W2048_TRACE_MATRIX=1: the ortho builder's inputs at FUN_812f2140 (01.00: FUN_812e8528)
         * and the two sides of its branch at 0x812f2182 (01.00: 0x812e856c): the fall-through
         * block 0x812f2184 (01.00: 0x812e856e) and the taken target 0x812f223c (01.00: 0x812e863a).
         * Used to compare the runtime with the emulator. */
        {
            static int matrix_trace = -1;
            static u32 matrix_hits;
            if (matrix_trace < 0) {
                const char* env = getenv("W2048_TRACE_MATRIX");
                matrix_trace = (env != NULL && *env != '\0' && env[0] != '0') ? 1 : 0;
                if (matrix_trace) {
                    /* FUN_812f2140 starts `push {lr}; vpush {s16-s17}; sub sp, #36` in 01.04. */
                    static const u8 expect[] = {0x00, 0xb5, 0x2d, 0xed, 0x02, 0x8a, 0x89, 0xb0};
                    matrix_trace = trace_image_ok(memory, "W2048_TRACE_MATRIX", 0x812f2140u,
                                                  expect, sizeof expect);
                }
            }
            if (matrix_trace && matrix_hits < 120 &&
                (pc == 0x812f2140u || pc == 0x812f2184u || pc == 0x812f223cu)) {
                matrix_hits++;
                const u32 base = ctx->r[0];
                const u32 s0_bits = (u32)ir_get_vector(ctx, 0);
                const u32 s1_bits = (u32)ir_get_vector(ctx, 1);
                float s0, s1;
                memcpy(&s0, &s0_bits, sizeof s0);
                memcpy(&s1, &s1_bits, sizeof s1);
                u32 width = 0, height = 0, dest = 0;
                u32 flag = 0;
                if (base != 0 && (u64)base + 0x64 <= GUEST_MEMORY_SIZE) {
                    memcpy(&width, memory + base + 0x1c, sizeof width);
                    memcpy(&height, memory + base + 0x20, sizeof height);
                    memcpy(&dest, memory + base + 0x30, sizeof dest);
                    flag = memory[base + 0x29];
                }
                fprintf(stderr, "matrix-trace: pc=0x%08x thread=%s r0=0x%08x "
                                "s0=%g/0x%08x s1=%g/0x%08x wh=0x%08x/0x%08x flag=%u "
                                "dest30=0x%08x\n",
                        pc, current->name, base, s0, s0_bits, s1, s1_bits, width, height,
                        flag, dest);
            }
        }

        /* W2048_TRACE_LOOKUP=1: the hash-table entry FUN_813c3f34 (01.00: FUN_813c0cc8), its two call
         * sites and the
         * count it reads. A count of -1 there turns a backwards scan into 4.29 billion steps
         * (ANOM-012), so this prints the caller and the words it was handed. */
        {
            static int lookup_trace = -1;
            static u32 lookup_hits;
            if (lookup_trace < 0) {
                const char* env = getenv("W2048_TRACE_LOOKUP");
                lookup_trace = (env != NULL && *env != '\0' && env[0] != '0') ? 1 : 0;
                if (lookup_trace) {
                    /* FUN_813c3f34 starts `stmdb sp!, {r4-fp, lr}; sub sp, #140` in 01.04. */
                    static const u8 expect[] = {0x2d, 0xe9, 0xf0, 0x4f, 0xa3, 0xb0};
                    lookup_trace = trace_image_ok(memory, "W2048_TRACE_LOOKUP", 0x813c3f34u,
                                                  expect, sizeof expect);
                }
            }
            if (lookup_trace && lookup_hits < 40 && pc == 0x813c3f34u) {
                lookup_hits++;
                u32 count = 0, table0 = 0, table1 = 0;
                const u32 key = ctx->r[1];
                const u32 table = ctx->r[0];
                if (key != 0) {
                    memcpy(&count, memory + key, sizeof count);
                }
                if ((u64)table + 8 <= GUEST_MEMORY_SIZE) {
                    memcpy(&table0, memory + table, sizeof table0);
                    memcpy(&table1, memory + table + 4, sizeof table1);
                }
                fprintf(stderr, "lookup-trace: caller=0x%08x table=0x%08x key=0x%08x count=0x%08x "
                                "table[0]=0x%08x table[4]=0x%08x thread=%s\n",
                        ctx->r[14], table, key, count, table0, table1, current->name);
            }
        }

        /* W2048_TRACE_STRINGTABLE=1: the localized-string registry (`StringTable.cpp`,
         * FUN_8106b690; 01.00: FUN_81069d8e) and the two calls that decide whether a lookup can work at all.
         * `setLanguage` (FUN_8106bb6e; 01.00: FUN_8106a298) is what fills `[registry + 0x80]`: it matches the loaded
         * tables by name hash against the language it was asked for, and leaves the field at the
         * NULL its constructor wrote when nothing matches. A lookup then builds a table at
         * `0 + 0x48` and probes 4.29 billion slots (ANOM-012), so this prints both sides of that
         * comparison: the language asked for, and every loaded table's name and hash. The registry
         * pointer global is 0x8151cdb0 and the loaded-table list head 0x8151d20c (01.00: 0x81508b64
         * and 0x81508fc0); ANOM-075. */
        {
            static int stringtable_trace = -1;
            static u32 stringtable_hits;
            if (stringtable_trace < 0) {
                const char* env = getenv("W2048_TRACE_STRINGTABLE");
                stringtable_trace = (env != NULL && *env != '\0' && env[0] != '0') ? 1 : 0;
                if (stringtable_trace) {
                    /* The constructor FUN_8106b690 starts `push {r4, lr}; adds r4, r0, #0`. */
                    static const u8 expect[] = {0x10, 0xb5, 0x04, 0x1c};
                    stringtable_trace = trace_image_ok(memory, "W2048_TRACE_STRINGTABLE",
                                                       0x8106b690u, expect, sizeof expect);
                }
            }
            /* The constructor is on the list too: it zeroes `+0x3c` and `+0x80`, so a *second*
             * construction of the same registry (the heap hands the same address back) undoes
             * whatever setLanguage stored. */
            if (stringtable_trace && pc == 0x8106b690u) {
                fprintf(stderr, "stringtable: registry constructed, object=0x%08x\n", ctx->r[0]);
            }
            if (stringtable_trace && stringtable_hits < 12 &&
                (pc == 0x8106bb6eu || pc == 0x8106b86eu)) {
                stringtable_hits++;
                u32 registry = 0;
                memcpy(&registry, memory + 0x8151cdb0u, sizeof registry);
                char language[64] = {0};
                u32 language_hash = 0, current = 0, fallback = 0;
                if (registry != 0 && (u64)registry + 0x88 <= GUEST_MEMORY_SIZE) {
                    for (u32 i = 0; i < sizeof language - 1u; i++) {
                        language[i] = (char)memory[registry + 0x3cu + i];
                        if (language[i] == 0) break;
                    }
                    memcpy(&language_hash, memory + registry + 0x7c, sizeof language_hash);
                    memcpy(&current, memory + registry + 0x80, sizeof current);
                    memcpy(&fallback, memory + registry + 0x84, sizeof fallback);
                }
                char argument[64] = {0};
                if (ctx->r[1] != 0 && (u64)ctx->r[1] + 1 <= GUEST_MEMORY_SIZE) {
                    for (u32 i = 0; i < sizeof argument - 1u; i++) {
                        argument[i] = (char)memory[ctx->r[1] + i];
                        if (argument[i] == 0) break;
                    }
                }
                fprintf(stderr,
                        "stringtable: pc=0x%08x obj=0x%08x arg=\"%s\" registry=0x%08x "
                        "language=\"%s\" language-hash=0x%08x table[+0x80]=0x%08x "
                        "default[+0x84]=0x%08x\n",
                        pc, ctx->r[0], argument, registry, language, language_hash, current,
                        fallback);
                if (ctx->r[0] != 0 && (u64)ctx->r[0] + 0x88 <= GUEST_MEMORY_SIZE) {
                    char own_language[64] = {0};
                    u32 own_current = 0;
                    for (u32 i = 0; i < sizeof own_language - 1u; i++) {
                        own_language[i] = (char)memory[ctx->r[0] + 0x3cu + i];
                        if (own_language[i] == 0) break;
                    }
                    memcpy(&own_current, memory + ctx->r[0] + 0x80, sizeof own_current);
                    fprintf(stderr, "stringtable:   obj+0x3c=\"%s\" obj[+0x80]=0x%08x\n",
                            own_language, own_current);
                }
                u32 node = 0;
                memcpy(&node, memory + 0x8151d20cu, sizeof node);
                for (int i = 0; i < 8 && node != 0 && (u64)node + 0x50 <= GUEST_MEMORY_SIZE; i++) {
                    char name[64] = {0};
                    u32 hash = 0;
                    memcpy(&hash, memory + node + 4, sizeof hash);
                    for (u32 c = 0; c < sizeof name - 1u; c++) {
                        name[c] = (char)memory[node + 8u + c];
                        if (name[c] == 0) break;
                    }
                    fprintf(stderr, "stringtable:   table[%d] node=0x%08x name=\"%s\" hash=0x%08x\n",
                            i, node, name, hash);
                    memcpy(&node, memory + node, sizeof node);
                }
            }
        }

        /* Long and stuck are not the same thing: a byte loop over a buffer the game just read
         * is legitimately millions of blocks in a handful of addresses - the splitter in
         * FUN_812d2c72 runs 5,265,312 of them over xml/SP.xml and then leaves (see
         * docs/notes/block-differential.md) - so a long loop only *warns*, and it is usually still
         * the most interesting thing in the log. What stops the run is the state repeating,
         * which means the thread cannot get anywhere new. */
        if (spin_limit && spin[spin_slot].blocks >= spin_limit && !spin[spin_slot].warned) {
            spin[spin_slot].warned = 1;
            spin_just_warned = 1;
            u32 warn_lo = 0xFFFFFFFFu, warn_hi = 0;
            for (u32 i = 0; i < SPIN_RING; i++) {
                if (spin[spin_slot].ring[i] < warn_lo) warn_lo = spin[spin_slot].ring[i];
                if (spin[spin_slot].ring[i] > warn_hi) warn_hi = spin[spin_slot].ring[i];
            }
            fprintf(stderr,
                    "  long loop: %s (id 0x%08x) has run %llu blocks inside 0x%08x-0x%08x"
                    " (%u bytes) in %s, last import %s\n"
                    "              (a long loop is not a hang by itself: the run stops only if "
                    "this thread's state comes back round)\n",
                    current->name, current->id, (unsigned long long)spin[spin_slot].blocks,
                    warn_lo, warn_hi, (unsigned)(warn_hi - warn_lo + 1u),
                    function_name ? function_name : "?",
                    ctx->hle_name ? ctx->hle_name : "(none yet)");
        }
        const int stuck = spin[spin_slot].repeats >= 2;
        const int backstop = spin_limit != 0 && spin[spin_slot].blocks >= spin_limit * SPIN_BACKSTOP;
        if (stuck || backstop) {
            const u64 spin_blocks = spin[spin_slot].blocks;
            u32 spin_lo = 0xFFFFFFFFu, spin_hi = 0;
            for (u32 i = 0; i < SPIN_RING; i++) {
                if (spin[spin_slot].ring[i] < spin_lo) spin_lo = spin[spin_slot].ring[i];
                if (spin[spin_slot].ring[i] > spin_hi) spin_hi = spin[spin_slot].ring[i];
            }
            fprintf(stderr,
                    "\n  %s: %s (id 0x%08x) has run %llu blocks inside 0x%08x-0x%08x "
                    "(%u bytes)\n",
                    stuck ? "STUCK" : "LONG LOOP", current->name, current->id,
                    (unsigned long long)spin_blocks, spin_lo, spin_hi,
                    (unsigned)(spin_hi - spin_lo + 1u));
            fprintf(stderr, "    in %s, last import %s\n",
                    function_name ? function_name : "?",
                    ctx->hle_name ? ctx->hle_name : "(none yet)");
            if (stuck) {
                fprintf(stderr,
                        "    and it has been in the same registers and flags at 0x%08x twice "
                        "over:\n    nothing it can do next is new, so it cannot leave this "
                        "loop.\n",
                        spin[spin_slot].hang_pc);
            } else {
                fprintf(stderr,
                        "    no state has repeated yet, so this may be a long walk rather "
                        "than a hang;\n    stopping because it passed %d x the %llu-block "
                        "warning (%llu blocks).\n",
                        SPIN_BACKSTOP, (unsigned long long)spin_limit,
                        (unsigned long long)(spin_limit * SPIN_BACKSTOP));
            }
            for (int r = 0; r < 16; r += 4) {
                fprintf(stderr, "    ");
                for (int k = 0; k < 4; k++) {
                    fprintf(stderr, "r%-2d 0x%08x  ", r + k, ctx->r[r + k]);
                }
                fprintf(stderr, "\n");
            }
            fprintf(stderr, "    cpsr 0x%08x   %s\n", ctx->cpsr,
                    (ctx->cpsr & 0xF0000000u) == 0xF0000000u ? "(no condition can hold)" : "");
            stop_reason = stuck ? "stuck (a loop that comes back to the same state)"
                                : "long loop (no state repeated, but it passed the backstop)";
            break;
        }

        /* The capture: the state *before* this block runs, which is the state a differential
         * step starts from. Taking it stops the run once the trail is recorded. */
        int snapshot_want = 0;
        if (snapshot_at != 0 &&
            (pc == snapshot_at ||
             (snapshot_span != 0 && pc >= snapshot_at && pc < snapshot_at + snapshot_span))) {
            snapshot_want = 1;
            /* Counting the matches is how a capture point is chosen: the N+1'th time a
             * loop block runs is a state the run reaches, and the count at the end of a run
             * says how many there were. */
            if (snapshot_taken == 0) {
                snapshot_matches++;
            }
        }
        if (snapshot_on_spin && spin_just_warned) {
            snapshot_want = 1;
        }
        spin_just_warned = 0;
        if (snapshot_want) {
            if (snapshot_seen < snapshot_skip) {
                snapshot_seen++;
            } else if (snapshot_trail.file == NULL) {
                snapshot_taken = 1;
                snapshot_take(snapshot_path, current, ctx, location, blocks_run, memory,
                              memory_size, snapshot_trail_blocks);
                fprintf(stderr, "  snapshot: 0x%08x in %s (%s), thread %s, block %llu, "
                                "%llu blocks in the loop\n",
                        pc, function_name ? function_name : "?", thumb ? "thumb" : "arm",
                        current->name, (unsigned long long)blocks_run,
                        (unsigned long long)spin[spin_slot].blocks);
            }
        }

        if (trace_blocks && blocks_run >= trace_from && blocks_run < trace_blocks) {
            fprintf(stderr, "  %6llu  %s 0x%08x  %s  %s\n", (unsigned long long)blocks_run,
                    thumb ? "thumb" : "arm  ", pc, function_name,
                    trace_threads ? current->name : "");
        }
        ctx->last_block = function_name;
        const u8 mode_before = ctx->t;
        const u64 returned = function(ctx);        /* A block should only ever change instruction set through the instructions that do
         * (bx/blx), so a return value whose mode differs from the block's own is a bug worth
         * naming - it is how a Thumb program ends up executing as ARM. */
        if (trace_modes && returned != 0 && (int)((returned >> 32) & 1u) != thumb &&
            import_by_address((u32)(returned & 0xFFFFFFFFu)) == NULL) {
            fprintf(stderr, "  block 0x%08x/%c in %s returned a %s location 0x%016llx\n", pc,
                    thumb ? 't' : 'a', current->name,
                    ((returned >> 32) & 1) ? "thumb" : "arm", (unsigned long long)returned);
        }
        if (trace_modes && mode_before == 1 && ctx->t == 0) {
            fprintf(stderr, "  block 0x%08x in %s cleared the thumb state (pc now 0x%08x, "
                            "returned 0x%016llx, lr 0x%08x)\n", pc, current->name, ctx->r[15],
                    (unsigned long long)returned, ctx->r[14]);
        }
        location = returned;
        ctx->blocks_run++;
        current->blocks_run++;
        stepping_over = 0;
        blocks_run++;
        if (trace_time != 0 && blocks_run % trace_time == 0) {
            trace_clock();
        }
        if (ctx->faulted) {
            stop_reason = ctx->fault;
            break;
        }
        watch_check(&d->watch_state, memory, blocks_run, 0, pc, NULL, NULL, current->name);
        if (mode_registry_to != 0 && blocks_run >= mode_registry_from &&
            blocks_run <= mode_registry_to) {
            /* The container at 0x81965b28 holds a vector at +0x24/+0x28 (begin/end) and the
             * current mode at +0x30 (FUN_812d9344 counts it, FUN_812d9354 indexes it). */
            const u32 begin = *(const u32*)(memory + 0x81965b4cu);
            const u32 end = *(const u32*)(memory + 0x81965b50u);
            const u32 current = *(const u32*)(memory + 0x81965b58u);
            const u32 current_id = *(const u32*)(memory + 0x8153fd24u);
            if (current_id != mode_registry_id) {
                mode_registry_id = current_id;
                fprintf(stderr, "mode id 0x%08x at block %llu (mode 0x%08x \"", current_id,
                        (unsigned long long)blocks_run, current);
                for (u32 byte = 0; current != 0 && byte < 96; byte++) {
                    const u8 value = memory[current + 0xc4u + byte];
                    if (value == 0) {
                        break;
                    }
                    fputc(value >= 32 && value < 127 ? value : '.', stderr);
                }
                fprintf(stderr, "\")\n");
            }
            if (begin != mode_registry_begin || end != mode_registry_end) {
                mode_registry_begin = begin;
                mode_registry_end = end;
                mode_registry_current = current;
                const long count = (end >= begin) ? (long)((end - begin) / 4u) : -1;
                fprintf(stderr, "mode registry at 0x81965b28: %ld entries at block %llu "
                                "(current mode 0x%08x, globals+0xe4 0x%08x)\n", count,
                        (unsigned long long)blocks_run, current, current_id);
                fprintf(stderr, "  current mode vptr 0x%08x name \"",
                        current != 0 ? *(const u32*)(memory + current) : 0);
                for (u32 byte = 0; current != 0 && byte < 96; byte++) {
                    const u8 value = memory[current + 0xc4u + byte];
                    if (value == 0) {
                        break;
                    }
                    fputc(value >= 32 && value < 127 ? value : '.', stderr);
                }
                fprintf(stderr, "\"\n");
                for (long index = 0; index < count && index < 200; index++) {
                    const u32 entry = ((const u32*)(memory + begin))[index];
                    const u32 mode = entry != 0 ? *(const u32*)(memory + entry + 4u) : 0;
                    /* The name is the bytes *at* mode+0xc4 (a std::string-like field, so a short
                     * name lives inline); FUN_812b5802 passes that address to the hasher. */
                    const u32 name = mode + 0xc4u;
                    const u32 vptr = mode != 0 ? *(const u32*)(memory + mode) : 0;
                    fprintf(stderr, "  [%ld] entry 0x%08x mode 0x%08x vptr 0x%08x name 0x%08x \"",
                            index, entry, mode, vptr, mode != 0 ? name : 0);
                    for (u32 byte = 0; mode != 0 && byte < 64; byte++) {
                        const u8 value = memory[name + byte];
                        if (value == 0) {
                            break;
                        }
                        fputc(value >= 32 && value < 127 ? value : '.', stderr);
                    }
                    fprintf(stderr, "\"\n");
                }
            }
        }
        /* A modulo per block is a 64-bit division per block at -O0; the boundary counter makes it a
         * compare, and the print itself still only happens on an exact multiple. */
        if (blocks_run >= next_progress_at) {
            next_progress_at += 1000000;
            if (blocks_run % 1000000 == 0 && !quiet) {
                fprintf(stderr, "  ... %llu blocks, pc 0x%08x, %llu imports\n",
                        (unsigned long long)blocks_run, ctx->r[15],
                        (unsigned long long)imports_called);
            }
        }
    }

    d->current = current;
    d->ctx = ctx;
    d->location = location;
    d->slice_started = slice_started;
    d->grace_used = grace_used;
    d->next_quit_check = next_quit_check;
    d->next_progress_at = next_progress_at;
    d->history_at = history_at;
    d->stepping_over = stepping_over;
    d->context_switches = context_switches;
    d->stop_reason = stop_reason;
    d->mode_registry_begin = mode_registry_begin;
    d->mode_registry_end = mode_registry_end;
    d->mode_registry_current = mode_registry_current;
    d->mode_registry_id = mode_registry_id;
    d->missing_blocks = missing_blocks;
    d->missing_seen_count = missing_seen_count;
    d->snapshot_seen = snapshot_seen;
    d->snapshot_matches = snapshot_matches;
    d->snapshot_taken = snapshot_taken;
    d->spin_just_warned = spin_just_warned;
    return 0;
}

/* ---- runner group 1 (D71 option B, step 4a; thread.h "runner groups") ---------------------------------
 * The second host thread: the same dispatch loop over a copy of the main runner's configuration, picking
 * only the guest threads of group 1 (the render thread). It starts with a placeholder (dormant) current
 * thread, so its first act is guest_thread_schedule() and then, with nothing to run, the group's condvar
 * sleep in guest_threads_idle(); the guest's first start of the render thread wakes it. */
typedef struct RunnerArg {
    DispatchState d;
    GuestThread placeholder;
    pthread_t thread;
    int started;
    volatile int ended;
} RunnerArg;

static void* runner_main(void* arg) {
    RunnerArg* const r = (RunnerArg*)arg;
    sigset_t block;
    sigemptyset(&block);
    sigaddset(&block, SIGINT);
    sigaddset(&block, SIGTERM);
    pthread_sigmask(SIG_BLOCK, &block, NULL);        /* the main thread takes SIGINT/SIGTERM and stops both runners */
    guest_threads_set_runner(1);
    guest_crash_thread_init();
    block_cache_init();
    dispatch_run(&r->d);
    __atomic_fetch_add(&rt_totals.blocks_run, blocks_run, __ATOMIC_RELAXED);
    __atomic_fetch_add(&rt_totals.imports_called, imports_called, __ATOMIC_RELAXED);
    __atomic_fetch_add(&rt_totals.imports_by_hle, imports_by_hle, __ATOMIC_RELAXED);
    __atomic_fetch_add(&rt_totals.fn_calls, fn_calls, __ATOMIC_RELAXED);
    __atomic_fetch_add(&rt_totals.fn_blocks, fn_blocks, __ATOMIC_RELAXED);
    __atomic_fetch_add(&rt_totals.fn_yields, fn_yields, __ATOMIC_RELAXED);
    __atomic_fetch_add(&rt_totals.fn_imports, fn_imports, __ATOMIC_RELAXED);
    fprintf(stderr, "threads: runner group 1 stopped: %s\n", r->d.stop_reason != NULL ? r->d.stop_reason : "(no reason)");
    guest_threads_request_stop(r->d.stop_reason);
    r->ended = 1;
    return NULL;
}

/* Why this run cannot take runner groups, or NULL. One chain, so a refusal names the first reason. */
static const char* threads_refusal(const DispatchState* d, int live_rendering, int realtime, int deterministic_flag,
                                   int headless_flag, int fn_dispatch_on) {
    (void)fn_dispatch_on;
#ifndef W2048_HAVE_LIVE
    (void)d; (void)live_rendering; (void)realtime; (void)deterministic_flag; (void)headless_flag;
    return "this is the plain build (no live renderer)";
#else
    const char* const window = getenv("W2048_LIVE_WINDOW");
    return deterministic_flag || !realtime                ? "the deterministic clock is in use (--deterministic)"
         : headless_flag || window == NULL || window[0] == '\0' || (window[0] == '0' && window[1] == '\0')
                                                          ? "no window (--headless / W2048_LIVE_WINDOW=0)"
         : !live_rendering                                ? "the live renderer is not running"
         : !gxm_live_async_on()                           ? "the async submit thread is not on (W2048_LIVE_ASYNC=0, or a capture / synchronous-sink instrument)"
         : getenv("W2048_CAPTURE") != NULL                ? "capture is on (W2048_CAPTURE)"
         : getenv("W2048_REPLAY") != NULL                 ? "replay is on (W2048_REPLAY)"
         : d->block_budget != ~(u64)0                     ? "a block budget is set (--blocks)"
         : (d->trace_blocks != 0 || d->trace_from != 0)   ? "a per-block trace is on (--trace-blocks / --trace-from)"
         : d->trace_modes                                 ? "--trace-mode is on"
         : trace_block_active                             ? "W2048_TRACE_BLOCK is on (needs a total order)"
         : d->watch_state.valid || getenv("W2048_WATCH_READ") != NULL
                                                          ? "a memory watch is on (needs a total order)"
         : callgraph_active                               ? "W2048_TRACE_CALLGRAPH is on"
         : hot_count != NULL                              ? "W2048_TRACE_HOT is on"
         : (d->snapshot_at != 0 || d->snapshot_on_spin || snapshot_trail.file != NULL) ? "a snapshot is on"
         : (d->trace_imports != 0 || import_call_trace_limit != 0) ? "an import trace is on"
         : d->trace_time != 0                             ? "--trace-time is on"
         : profiler_is_active()                           ? "W2048_PROFILE_FN is on"
         : g_tt_on                                        ? "W2048_TRACE_THREAD_TIME is on (its buckets are single-runner)"
         : d->halt_address != GUEST_THREAD_EXIT_ADDRESS   ? "--halt is set"
         : d->carry_on                                    ? "survey mode (--continue)"
         : NULL;
#endif
}

int main(int argc, char** argv) {
    signal(SIGINT, handle_sigint);
    signal(SIGTERM, handle_sigint);
    int online_alias = 0, online_ep_flag = 0;
    {   /* W2048_ONLINE=<endpoint>: harness alias for `--online --online-muis X --online-svo X` (the flags win); invalid = fatal, never silent */
        const char* online_env = getenv("W2048_ONLINE");
        char err[160];
        if (online_env != NULL && online_env[0] != '\0') {
            if (!net_online_endpoint(0, online_env, err, sizeof err) || !net_online_endpoint(1, online_env, err, sizeof err)) {
                fprintf(stderr, "error: W2048_ONLINE: %s\n", err);
                return 1;
            }
            net_online_enable(1);
            online_alias = 1;
        }
    }
    const char* elf_path = NULL;
    u32 entry = 0;
    u32 stack = 0x81F00000;          /* above the loaded segments, inside the region */
    /* What a thread returns to. It is the runtime's own sentinel, not a guess: every thread
     * the runtime starts (and the main one) has this in its link register, and the dispatcher
     * reads it as "this thread ended" rather than as an address to look up. */
    u32 halt_address = GUEST_THREAD_EXIT_ADDRESS;
    /* The roots file a survey run appends to (--continue, or an explicit --missing). Any other run records
     * nothing (NULL): a normal run never edits a tracked input. */
    const char* missing_path = NULL;
    int carry_on = 0;                /* keep going past a block we do not have */
    u64 trace_blocks = 0;            /* print block locations up to this count */
    u64 trace_from = 0;              /* ... starting at this one, so steady state is visible */
    u64 spin_limit = 200000;         /* blocks in one uncovered span before calling it a hang */
    u64 missing_budget = 500;
    u64 block_budget = 20000000;
    u64 trace_imports = 0;
    int quiet = 0;
    int have_entry = 0;
    int entry_from_elf = 0;
    int have_module_start = 0;
    /* Where the guest's `app0:` is. The development default is the extracted archive tree
     * (`tools/psarc.py`), because that is what this project has; a deliverable points the
     * same option at the user's own decrypted package. */
    const char* assets_root = NULL;  /* --assets, else <game dir>/data (resolved after the options) */
    const char* game_dir = NULL;     /* --game-dir: the tree with eboot.elf and data/ */
    /* --dump ADDR LEN: print guest memory after loading, for checking that what the guest
     * reads is what the image contains. */
    u32 dump_address = 0;
    u32 dump_length = 0;
    /* --watch ADDR LEN: report every change to a stretch of guest memory, with the import that
     * preceded it. Finding who wrote a wrong byte is otherwise guesswork. */
    u32 watch_address = 0;
    u32 watch_length = 0;
    u64 thread_slice = 100000;       /* blocks a thread runs before the scheduler looks again */
    /* Signal grace: WORKAROUND for docs/DECISIONS.md D71 (thread separation, parked). The Vita runs
     * its threads in parallel on separate cores, so a thread that has just woken another one
     * keeps running while the woken one starts. This scheduler is cooperative on one host
     * thread, so a slice that ends right after a wake hands the CPU to the woken thread ahead of
     * its waker (ANOM-092: main kicks the render thread, the slice ends before main queues the
     * ship, the render thread flushes an empty queue). The rule: when a slice ends and the running thread
     * woke another thread during that slice, it keeps the CPU for another slice, at most
     * `signal_grace` times in a row (3: a ~1.3 ms gap is far below one slice, and 4 slices
     * cap how long a waker that never blocks can hold the others). Blocking and yielding are
     * unchanged. 0 turns the rule off (--signal-grace 0, W2048_SIGNAL_GRACE=0). Real fix: D71. */
    u64 signal_grace = 3;
    int grace_explicit = 0;          /* given by flag or environment: runner groups then keep it (default 0 there) */
    {
        const char* const grace_env = getenv("W2048_SIGNAL_GRACE");
        if (grace_env != NULL && grace_env[0] != '\0') {
            signal_grace = strtoull(grace_env, NULL, 10);
            grace_explicit = 1;
        }
    }
    u64 grace_used = 0;
    int trace_threads = 0;
    /* --trace-mode: report every location that arrives in ARM state. The game is compiled as
     * Thumb, so an ARM location is not a fact about the game but a fact about a mistake - and
     * the block that produced it is the one to look at. */
    int trace_modes = 0;
    /* --trace-time N: report the guest-visible clock (time, vblank count, retired
     * instructions) every N blocks. With the deterministic clock these lines must be
     * identical across runs - which is the point of the option. */
    u64 trace_time = 0;
    /* --realtime-vblank: pace against the host's CLOCK_MONOTONIC instead of the deterministic
     * instruction clock. Off by default, so plain runs of one build match each other; a live build
     * turns it on (see the defaults below) and `--deterministic` turns it back off. */
    int realtime_vblank = 0;
#ifdef W2048_HAVE_LIVE
    /* The three ways to ask the live binary for something other than its defaults: no window, the
     * deterministic clock, and the legacy block-per-block dispatcher. Applied after the argument
     * loop because they are overrides and the loop may set the things they override. */
    int headless = 0;
    int deterministic = 0;
    int block_dispatch = 0;
#endif
    /* --snapshot-*: capture a guest state for the block-level differential
     * (tools/blockdiff, docs/notes/block-differential.md). See snapshot_take(). */
    u32 snapshot_at = 0;
    u32 snapshot_span = 0;
    u64 snapshot_skip = 0;
    int snapshot_on_spin = 0;
    const char* snapshot_path = w2048_build_path("snapshot.txt");
    u64 snapshot_trail_blocks = 64;
    u64 snapshot_seen = 0;
    u64 snapshot_matches = 0;
    int snapshot_taken = 0;
    int spin_just_warned = 0;
    u32 target_fps = 60;
    {
        const char* const env_fps = getenv("W2048_TARGET_FPS");
        if (env_fps != NULL && env_fps[0] != '\0') {
            char* end = NULL;
            unsigned long val = strtoul(env_fps, &end, 10);
            if (*end != '\0' || (val != 30 && val != 60 && val != 120)) {
                fprintf(stderr, "error: --target-fps must be 30, 60, or 120 (got %s)\n", env_fps);
                return 1;
            }
            target_fps = (u32)val;
        }
    }

#ifdef W2048_HAVE_LIVE
    /* The live binary is the one a person runs to look at the game, so its defaults are "the game
     * works": renderer on, window up, guest functions dispatched, presentation paced to 60 Hz, and
     * no block budget. The env-var form is still the switch - `setenv(..., 0)` does not overwrite
     * anything the caller already set, so `W2048_LIVE=0` or `W2048_FN_DISPATCH=0` still wins, and
     * the flags below are the readable way to say the same thing.
     *
     * What is deliberately *not* defaulted: the deterministic clock is, in effect, kept until
     * `--realtime-vblank`/the live default below turns it off, because a paced run is not
     * reproducible and every gate in this project compares two runs. `--deterministic` puts it
     * back, which is what a parity check on this binary needs. */
    setenv("W2048_LIVE", "1", 0);
    setenv("W2048_LIVE_WINDOW", "1", 0);
    setenv("W2048_FN_DISPATCH", "1", 0);
    realtime_vblank = 1;
    block_budget = ~(u64)0;
#endif
    /* No default seed (user ruling 2026-11-24, D63): the game seeds from its clock as on a console unless
     * `--rand-seed`/`W2048_RAND_SEED` is given. */
    int have_username_flag = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            print_help(argv[0]);
            return 0;
#ifdef W2048_HAVE_LIVE
        } else if (strcmp(argv[i], "--live") == 0) {
            setenv("W2048_LIVE", "1", 1);
        } else if (strcmp(argv[i], "--window") == 0) {
            setenv("W2048_LIVE", "1", 1);
            setenv("W2048_LIVE_WINDOW", "1", 1);
        } else if (strcmp(argv[i], "--headless") == 0) {
            headless = 1;
        } else if (strcmp(argv[i], "--deterministic") == 0 ||
                   strcmp(argv[i], "--no-pacing") == 0) {
            deterministic = 1;
        } else if (strcmp(argv[i], "--block-dispatch") == 0) {
            block_dispatch = 1;
        } else if (strcmp(argv[i], "--nomap") == 0) {
            setenv("W2048_PORT_NOMAP", "1", 1);
        } else if (strcmp(argv[i], "--dump-frames") == 0 && i + 1 < argc) {
            setenv("W2048_LIVE_DUMP_FRAME", argv[++i], 1);
        } else if (strcmp(argv[i], "--dump-dir") == 0 && i + 1 < argc) {
            setenv("W2048_LIVE_DUMP_DIR", argv[++i], 1);
        } else if (strcmp(argv[i], "--res-scale") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "error: --res-scale requires an argument (0.5 to 8, steps of 0.25)\n");
                return 1;
            }
            const char* val_str = argv[++i];
            if (strcmp(val_str, "auto") == 0) {
                setenv("W2048_RES_SCALE", "auto", 1);
                continue;
            }
            char* end = NULL;
            double val = strtod(val_str, &end);
            double q = val * 4.0;
            if (end == val_str || *end != '\0' || !(val >= 0.5 && val <= 8.0) ||
                q != (double)(long)q) {
                fprintf(stderr, "error: --res-scale must be 0.5 to 8 in steps of 0.25 (got %s)\n", val_str);
                return 1;
            }
            setenv("W2048_RES_SCALE", val_str, 1);
        } else if (strcmp(argv[i], "--fullscreen") == 0) {
            setenv("W2048_FULLSCREEN", "1", 1);
        } else if (strcmp(argv[i], "--audio-backend") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "error: --audio-backend requires a name\n");
                return 1;
            }
            if (!audio_backend_name_valid(argv[i + 1])) {
                return 1;
            }
            setenv("W2048_AUDIO_BACKEND", argv[++i], 1);
        } else if (strcmp(argv[i], "--audio-device") == 0) {
            if (i + 1 >= argc || argv[i + 1][0] == '\0') {
                fprintf(stderr, "error: --audio-device requires a name (ALSA PCM or Pulse sink)\n");
                return 1;
            }
            setenv("W2048_AUDIO_DEVICE", argv[++i], 1);
        } else if (strcmp(argv[i], "--window-pos") == 0) {
            int wx = 0, wy = 0;
            if (i + 1 >= argc || sscanf(argv[i + 1], "%d,%d", &wx, &wy) != 2) {
                fprintf(stderr, "error: --window-pos requires X,Y (desktop pixels of the window's top-left)\n");
                return 1;
            }
            setenv("W2048_WINDOW_POS", argv[++i], 1);
        } else if (strcmp(argv[i], "--frame-counter") == 0) {
            setenv("W2048_FRAME_COUNTER", "1", 1);
        } else if (strcmp(argv[i], "--frame-log") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "error: --frame-log requires a path\n");
                return 1;
            }
            setenv("W2048_FRAME_LOG", argv[++i], 1);
        } else if (strcmp(argv[i], "--screen-filter") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "error: --screen-filter requires an argument (Nearest, Bilinear, Bicubic, FXAA, FSR)\n");
                return 1;
            }
            const char* val_str = argv[++i];
            if (strcmp(val_str, "Nearest") != 0 && strcmp(val_str, "Bilinear") != 0 &&
                strcmp(val_str, "Bicubic") != 0 && strcmp(val_str, "FXAA") != 0 &&
                strcmp(val_str, "FSR") != 0) {
                fprintf(stderr, "error: --screen-filter must be Nearest, Bilinear, Bicubic, FXAA or FSR (got %s)\n", val_str);
                return 1;
            }
            setenv("W2048_SCREEN_FILTER", val_str, 1);
        } else if (strcmp(argv[i], "--aniso") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "error: --aniso requires an argument (1, 2, 4, 8 or 16)\n");
                return 1;
            }
            const char* val_str = argv[++i];
            char* end = NULL;
            unsigned long val = strtoul(val_str, &end, 10);
            if (end == val_str || *end != '\0' ||
                (val != 1 && val != 2 && val != 4 && val != 8 && val != 16)) {
                fprintf(stderr, "error: --aniso must be 1, 2, 4, 8 or 16 (got %s)\n", val_str);
                return 1;
            }
            setenv("W2048_ANISO", val_str, 1);
#endif
        } else if (strcmp(argv[i], "--entry") == 0 && i + 1 < argc) {
            entry = (u32)strtoul(argv[++i], NULL, 16);
            have_entry = 1;
        } else if (strcmp(argv[i], "--sp") == 0 && i + 1 < argc) {
            stack = (u32)strtoul(argv[++i], NULL, 16);
        } else if (strcmp(argv[i], "--blocks") == 0 && i + 1 < argc) {
            block_budget = strtoull(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--trace") == 0 && i + 1 < argc) {
            trace_imports = strtoull(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--missing") == 0 && i + 1 < argc) {
            missing_path = argv[++i];
        } else if (strcmp(argv[i], "--trace-blocks") == 0 && i + 1 < argc) {
            trace_blocks = strtoull(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--trace-from") == 0 && i + 1 < argc) {
            trace_from = strtoull(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--spin-limit") == 0 && i + 1 < argc) {
            spin_limit = strtoull(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--continue") == 0) {
            carry_on = 1;
        } else if (strcmp(argv[i], "--missing-budget") == 0 && i + 1 < argc) {
            missing_budget = strtoull(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--halt") == 0 && i + 1 < argc) {
            halt_address = (u32)strtoul(argv[++i], NULL, 16);
        } else if (strcmp(argv[i], "--watch") == 0 && i + 2 < argc) {
            watch_address = (u32)strtoul(argv[++i], NULL, 16);
            watch_length = (u32)strtoul(argv[++i], NULL, 16);
        } else if (strcmp(argv[i], "--dump") == 0 && i + 2 < argc) {
            dump_address = (u32)strtoul(argv[++i], NULL, 16);
            dump_length = (u32)strtoul(argv[++i], NULL, 16);
        } else if (strcmp(argv[i], "--assets") == 0 && i + 1 < argc) {
            assets_root = argv[++i];
        } else if (strcmp(argv[i], "--game-dir") == 0 && i + 1 < argc) {
            game_dir = argv[++i];
            w2048_set_game_dir(game_dir);
        } else if (strcmp(argv[i], "--savedata") == 0 && i + 1 < argc) {
            /* Point `savedata0:` at a directory, so a run can be given a save that already exists
             * (Vita3K's ux0/user/00/savedata/PCSA00015 has the same two files this runtime writes).
             * Read by fios_init. */
            setenv("W2048_SAVEDATA_DIR", argv[++i], 1);
        } else if (strcmp(argv[i], "--attract-timeout") == 0 && i + 1 < argc) {
            /* The frontend parses its own XML, so the value is moved where the guest reads it: the
             * runtime rewrites the `timeout="60"` attribute in the definition it is served (fios.c).
             * Same length, so no offset in the file moves. */
            const char* const seconds = argv[++i];
            if (atof(seconds) <= 0.0) {
                fprintf(stderr, "--attract-timeout: %s is not a positive number of seconds\n",
                        seconds);
                return 1;
            }
            setenv("W2048_ATTRACT_TIMEOUT", seconds, 1);
        } else if (strcmp(argv[i], "--adhoc-addr") == 0 && i + 1 < argc) {
            setenv("W2048_ADHOC_ADDR", argv[++i], 1);
        } else if (strcmp(argv[i], "--online") == 0 || strncmp(argv[i], "--online=", 9) == 0) {
            struct in_addr tmp;
            if (argv[i][8] == '=' || (i + 1 < argc && (inet_pton(AF_INET, argv[i + 1], &tmp) == 1 || strchr(argv[i + 1], ':') != NULL))) {
                fprintf(stderr, "error: --online no longer takes an address. Use --online (no argument) with --online-muis ENDPOINT and "
                                "--online-svo ENDPOINT, for example: --online --online-muis 127.0.0.1 --online-svo 127.0.0.1\n");
                return 1;
            }
            net_online_enable(1);
        } else if (strcmp(argv[i], "--online-muis") == 0 || strcmp(argv[i], "--online-svo") == 0) {
            char err[200];
            const int which = argv[i][9] == 's' && argv[i][10] == 'v';
            if (i + 1 >= argc) {
                fprintf(stderr, "error: %s requires an endpoint (dotted IPv4, optional :port)\n", argv[i]);
                return 1;
            }
            if (!net_online_endpoint(which, argv[i + 1], err, sizeof err)) {
                fprintf(stderr, "error: %s: %s\n", argv[i], err);
                return 1;
            }
            i++;
            online_ep_flag = 1;
        } else if (strcmp(argv[i], "--online-username") == 0) {
            char err[200];
            if (i + 1 >= argc) {
                fprintf(stderr, "error: --online-username requires a name\n");
                return 1;
            }
            if (!hle_set_user_name(argv[++i], err, sizeof err)) {
                fprintf(stderr, "error: %s\n", err);
                return 1;
            }
            have_username_flag = 1;
        } else if (strcmp(argv[i], "--online-test-finish") == 0 && i + 1 < argc) {
            setenv("W2048_ONLINE_TEST_FINISH", argv[++i], 1);
        } else if (strcmp(argv[i], "--online-event") == 0 && i + 1 < argc) {
            setenv("W2048_ONLINE_EVENT", argv[++i], 1);
        } else if (strcmp(argv[i], "--adhoc-peers") == 0 && i + 1 < argc) {
            net_set_peers(argv[++i]);
        } else if (strcmp(argv[i], "--rand-seed") == 0 && i + 1 < argc) {
            /* Pin the boot clock seeding (`srand` in FUN_81003dd2) to a fixed seed; every other guest
             * `srand(x)` keeps x. Opt-in, refused with --online (checked after the loop). Sets W2048_RAND_SEED. */
            const char* const seed = argv[++i];
            if (strcmp(seed, "none") == 0 || strcmp(seed, "random") == 0 || strcmp(seed, "clock") == 0) {
                unsetenv("W2048_RAND_SEED");
            } else {
                char* end = NULL;
                const unsigned long long value = strtoull(seed, &end, 0);
                if (end == NULL || *end != '\0' || seed[0] == '\0' || value > 0xFFFFFFFFULL) {
                    fprintf(stderr, "--rand-seed: %s is not a 32-bit unsigned seed\n", seed);
                    return 1;
                }
                setenv("W2048_RAND_SEED", seed, 1);
            }
#if 0 /* Disabled (ANOM-079): the flag hides the movie but the guest still waits its full duration.
       * Use the navigation harness; re-enable when ANOM-079 is fixed. Unknown flags are ignored. */
        } else if (strcmp(argv[i], "--skip-video") == 0) {
            setenv("W2048_SKIP_VIDEO", "1", 1);
#endif
        } else if (strcmp(argv[i], "--slice") == 0 && i + 1 < argc) {
            thread_slice = strtoull(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--threads") == 0 && i + 1 < argc) {
            setenv("W2048_THREADS", argv[++i], 1);
        } else if (strcmp(argv[i], "--signal-grace") == 0 && i + 1 < argc) {
            signal_grace = strtoull(argv[++i], NULL, 10);
            grace_explicit = 1;
        } else if (strcmp(argv[i], "--trace-mode") == 0) {
            trace_modes = 1;
        } else if (strcmp(argv[i], "--trace-threads") == 0) {
            trace_threads = 1;
        } else if (strcmp(argv[i], "--trace-time") == 0 && i + 1 < argc) {
            trace_time = strtoull(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--realtime-vblank") == 0) {
            realtime_vblank = 1;
        } else if (strcmp(argv[i], "--target-fps") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "error: --target-fps requires an argument (30, 60, or 120)\n");
                return 1;
            }
            const char* val_str = argv[++i];
            char* end = NULL;
            unsigned long val = strtoul(val_str, &end, 10);
            if (*end != '\0' || (val != 30 && val != 60 && val != 120)) {
                fprintf(stderr, "error: --target-fps must be 30, 60, or 120 (got %s)\n", val_str);
                return 1;
            }
            target_fps = (u32)val;
        } else if (strcmp(argv[i], "--pace-spin-us") == 0 && i + 1 < argc) {
            setenv("W2048_PACE_SPIN_US", argv[++i], 1);
        } else if (strcmp(argv[i], "--pacing-log") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "error: --pacing-log requires a PATH argument\n");
                return 1;
            }
            setenv("W2048_PACING_LOG", argv[++i], 1);
        } else if (strcmp(argv[i], "--snapshot-at") == 0 && i + 1 < argc) {
            snapshot_at = (u32)strtoul(argv[++i], NULL, 16);
        } else if (strcmp(argv[i], "--snapshot-span") == 0 && i + 1 < argc) {
            snapshot_span = (u32)strtoul(argv[++i], NULL, 16);
        } else if (strcmp(argv[i], "--snapshot-skip") == 0 && i + 1 < argc) {
            snapshot_skip = strtoull(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--snapshot-on-spin") == 0) {
            snapshot_on_spin = 1;
        } else if (strcmp(argv[i], "--snapshot-file") == 0 && i + 1 < argc) {
            snapshot_path = argv[++i];
        } else if (strcmp(argv[i], "--snapshot-trail") == 0 && i + 1 < argc) {
            snapshot_trail_blocks = strtoull(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--quiet") == 0) {
            quiet = 1;
        } else if (strcmp(argv[i], "--engine-logs") == 0 ||
                   strcmp(argv[i], "--show-engine-logs") == 0) {
            setenv("W2048_ENGINE_LOGS", "1", 1);
        } else if (strcmp(argv[i], "--no-engine-logs") == 0) {
            setenv("W2048_ENGINE_LOGS", "0", 1);
        } else if (strcmp(argv[i], "--trace-surfaces") == 0) {
            setenv("W2048_TRACE_SURFACES", "1", 1);
        } else if (strcmp(argv[i], "--trace-surface-cache") == 0) {
            setenv("W2048_TRACE_SURFACE_CACHE", "1", 1);
        } else if (strcmp(argv[i], "--skip-video") == 0) {
            /* Disabled (ANOM-079) but still accepted and ignored, so old command lines keep working. */
        } else if (argv[i][0] != '-') {
            elf_path = argv[i];
        } else {
            static const char* const needs_value[] = {
                "--dump-frames", "--dump-dir", "--res-scale", "--audio-backend", "--audio-device", "--window-pos",
                "--frame-log", "--screen-filter", "--aniso", "--entry", "--sp", "--blocks", "--trace", "--missing",
                "--trace-blocks", "--trace-from", "--spin-limit", "--missing-budget", "--halt", "--watch", "--dump",
                "--assets", "--game-dir", "--savedata", "--attract-timeout", "--adhoc-addr", "--online-muis",
                "--online-svo", "--online-username", "--online-test-finish", "--online-event", "--adhoc-peers",
                "--rand-seed", "--slice", "--threads", "--signal-grace", "--trace-time", "--target-fps",
                "--pace-spin-us", "--pacing-log", "--snapshot-at", "--snapshot-span", "--snapshot-skip",
                "--snapshot-file", "--snapshot-trail",
            };
            int known = 0;
            for (size_t k = 0; k < sizeof needs_value / sizeof needs_value[0]; k++)
                if (strcmp(argv[i], needs_value[k]) == 0) known = 1;
            if (known)
                fprintf(stderr, "error: option '%s' needs a value\n", argv[i]);
            else
                fprintf(stderr, "error: unknown option '%s'\nTry '%s --help' for options and usage.\n", argv[i], argv[0]);
            return 2;
        }
    }
    net_warn_deprecated_env(stderr);
    if (online_alias)
        fprintf(stderr, "[online] warning: W2048_ONLINE is deprecated; use --online --online-muis %s --online-svo %s (flags win)\n",
                getenv("W2048_ONLINE"), getenv("W2048_ONLINE"));
    if (online_ep_flag && !online_enabled())
        fprintf(stderr, "warning: --online-muis / --online-svo are ignored without --online\n");
    {   /* --online-username replaces W2048_USERNAME (kept as a harness alias; the flag wins) */
        const char* const un = getenv("W2048_USERNAME");
        if (un != NULL && un[0] != '\0' && !have_username_flag) {
            char err[200];
            if (!hle_user_name_check(un, err, sizeof err)) {
                fprintf(stderr, "error: W2048_USERNAME: %s\n", err);
                return 1;
            }
            fprintf(stderr, "[online] warning: W2048_USERNAME is deprecated; use --online-username %s\n", un);
        }
    }
    {   /* online-51: --online-event / W2048_ONLINE_EVENT is a test switch for an online session; validate it, ignore it offline */
        const char* const oe = getenv("W2048_ONLINE_EVENT");
        if (oe != NULL && oe[0] != '\0') {
            char* end = NULL;
            (void)strtoull(oe, &end, 0);
            if (end == oe || (*end != '\0' && *end != ':') || (*end == ':' && (end[1] == '\0' ||
                    (strtoull(end + 1, &end, 0), *end != '\0')))) {
                fprintf(stderr, "error: --online-event %s: expected ID[:SEED] (numbers, 0x prefix allowed)\n", oe);
                return 1;
            }
            if (!online_enabled()) {
                fprintf(stderr, "warning: --online-event / W2048_ONLINE_EVENT is ignored without --online\n");
            }
        }
    }
    {   /* online-54: --online-test-finish / W2048_ONLINE_TEST_FINISH, same rules as --online-event */
        const char* const tf = getenv("W2048_ONLINE_TEST_FINISH");
        if (tf != NULL && tf[0] != '\0') {
            char* end = NULL;
            const double v = strtod(tf, &end);
            if (end == tf || *end != '\0' || v <= 0.0) {
                fprintf(stderr, "error: --online-test-finish %s: expected SECS (a positive number)\n", tf);
                return 1;
            }
            if (!online_enabled()) {
                fprintf(stderr, "warning: --online-test-finish / W2048_ONLINE_TEST_FINISH is ignored without --online\n");
            } else {
                /* the local end-race (0x81174766) is a nested guest call of more than the default 4096 blocks (online-54) */
                setenv("W2048_SYNC_CALL_STEPS", "5000000", 0);
            }
        }
    }
    {   /* D63 (2026-11-24): a pinned seed makes every instance draw its own sequence, which an online session must not. */
        const char* const rs = getenv("W2048_RAND_SEED");
        if (rs != NULL && rs[0] != '\0' && online_enabled()) {
            fprintf(stderr, "error: --rand-seed / W2048_RAND_SEED is not allowed with --online / W2048_ONLINE "
                            "(the game must seed from its clock online; use --rand-seed none or drop it)\n");
            return 1;
        }
    }
#ifdef W2048_HAVE_LIVE
    if (headless) {
        setenv("W2048_LIVE_WINDOW", "0", 1);
    }
    if (deterministic) {
        realtime_vblank = 0;
    }
    if (block_dispatch) {
        setenv("W2048_FN_DISPATCH", "0", 1);
    }
    if (realtime_vblank && getenv("W2048_REALTIME_VBLANK") != NULL) {
        /* `W2048_REALTIME_VBLANK=0` is the environment's spelling of `--deterministic`; it exists
         * so a script can turn the pacing off without knowing the flag list. */
        const char* const value = getenv("W2048_REALTIME_VBLANK");
        realtime_vblank = !(value[0] == '0' && value[1] == '\0');
    }
    /* The async submit thread (D70, docs/notes/renderer-port.md "Async submit thread") is the default for
     * a realtime run with a window. It stays off for `--deterministic` (and `W2048_REALTIME_VBLANK=0`),
     * for `--headless` (and `W2048_LIVE_WINDOW=0`, which is how nav.py's headless runs say it), and
     * whenever a capture or an order-sensitive instrument is on (the renderer's own check in
     * `async_start` prints which). `setenv(..., 0)` keeps what the caller set, so
     * `W2048_LIVE_ASYNC=0` forces it off. */
    if (realtime_vblank) {
        const char* const window = getenv("W2048_LIVE_WINDOW");
        if (window != NULL && window[0] != '\0' && !(window[0] == '0' && window[1] == '\0')) {
            setenv("W2048_LIVE_ASYNC", "1", 0);
        }
    }
#endif
    if (assets_root == NULL) {
        char data[PATH_MAX + 8];
        snprintf(data, sizeof data, "%s/data", w2048_game_dir());
        assets_root = strdup(data);
    }
    if (missing_path == NULL && carry_on) {
        missing_path = w2048_installed() ? w2048_log_path("missing-blocks.txt") : w2048_path(W2048_REL_ROOTS);
    }
    if (!elf_path) {
        /* No <eboot.elf> given: the one `make setup` wrote (<game dir>/eboot.elf), if it is there. */
        char elf[PATH_MAX + 16];
        snprintf(elf, sizeof elf, "%s/eboot.elf", w2048_game_dir());
        if (access(elf, R_OK) == 0) elf_path = strdup(elf);
    }
    if (!elf_path) {
        fprintf(stderr, "error: missing <eboot.elf> (not given, and %s/eboot.elf does not exist; --game-dir DIR names the folder with eboot.elf and data/)\nTry '%s --help' for options and usage.\n", w2048_game_dir(), argv[0]);
        return 2;
    }

    tt_init();
    guest_bkl_prof_init();
    int imports_answered = 0;
    for (int i = 0; i < GUEST_IMPORT_COUNT; i++) {
        imports[i].address = guest_imports[i].address;
        imports[i].library = guest_imports[i].library;
        imports[i].name = guest_imports[i].name;
        imports[i].nid = guest_imports[i].nid;
        imports[i].hle = hle_lookup(guest_imports[i].library, guest_imports[i].name);
        {
            const char* const lib = guest_imports[i].library;
            imports[i].tt_bucket =
                (strcmp(lib, "SceGxm") == 0 || strcmp(lib, "SceDisplay") == 0) ? TT_GXM :
                (strncmp(lib, "SceNgs", 6) == 0 || strncmp(lib, "SceAudio", 8) == 0) ? TT_NGS :
                (strcmp(lib, "SceFios2") == 0 || strcmp(lib, "SceIofilemgr") == 0) ? TT_IO :
                (strcmp(lib, "SceLibKernel") == 0 || strcmp(lib, "SceThreadmgr") == 0) ? TT_SYNC :
                TT_OTHER;
        }
        imports[i].lock_class = import_lock_class(guest_imports[i].library, guest_imports[i].name);
        if (imports[i].hle != NULL) {
            imports_answered++;
        }
        if (strcmp(guest_imports[i].name, "sceKernelSetGPO") == 0 && led_import == NULL) {
            led_import = &imports[i];
            led_import_address = guest_imports[i].address;
        }
    }
    {
        /* guest_imports[] is sorted by address (the emitter writes it that way), but the window is
         * taken as the extremes so a reordered table cannot silently mis-gate every lookup. */
        u32 low = imports[0].address, high = imports[0].address;
        for (int i = 1; i < GUEST_IMPORT_COUNT; i++) {
            if (imports[i].address < low) low = imports[i].address;
            if (imports[i].address > high) high = imports[i].address;
        }
        import_window_low = low;
        import_window_span = high - low;
    }
    const u64 memory_size = GUEST_MEMORY_SIZE + GUEST_MEMORY_GUARD;
    /* With W2048_LIVE=1 the renderer owns the guest region and the run loads into it: a live
     * renderer reads guest memory through its own mapping, so a second region would be a
     * different memory that happens to hold the same bytes. Without it, the run maps its own,
     * with the guard page that catches a guest access past the end of the 4 GiB (the port's
     * region has no room for one). */
    u8* memory = gxm_live_start(getenv("W2048_LIVE_ASSETS"));
    const int live_rendering = memory != NULL;
    if (memory != NULL) {
        printf("live: guest region at %p, rendering live\n", (void*)memory);
    } else {
        memory = mmap(NULL, memory_size, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        if (memory == MAP_FAILED) {
            fprintf(stderr, "cannot map %llu bytes of guest memory: %s\n",
                    (unsigned long long)memory_size, strerror(errno));
            return 1;
        }
    }
    u32 image_low = 0xFFFFFFFFu;
    u32 image_high = 0;
    if (!load_elf(elf_path, memory, &entry, &entry_from_elf, &have_module_start, &image_low,
                  &image_high)) {
        return 1;
    }

    /* The image's *variable* imports are the loader's other half: their slots have to hold a
     * usable address before the guest reads them as data. Resolved here, once, after the image
     * is in memory and before any of it runs. */
    hle_data_imports_init(memory);
    u32 data_variables_resolved = 0;
    u32 data_literals_patched = 0;
    for (int i = 0; i < GUEST_IMPORT_COUNT; i++) {
        if (!guest_imports[i].is_variable) {
            continue;
        }
        const u32 value = hle_data_import_resolve(guest_imports[i].address,
                                                 guest_imports[i].library,
                                                 guest_imports[i].name);
        if (value == 0) {
            continue;
        }
        data_variables_resolved++;
        data_literals_patched += hle_data_import_patch_literals(image_low, image_high,
                                                               guest_imports[i].address, value);
    }
    /* Reported once, at load: a *name* that is answered under a different library is a mistake
     * the run would otherwise only reveal when the game happens to call it. */
    if (!quiet) {
        fprintf(stderr, "imports: %d declared (%u variables resolved, %u literals patched), "
                        "%d answered by the HLE layer, %d unanswered\n", GUEST_IMPORT_COUNT,
                data_variables_resolved, data_literals_patched, imports_answered,
                GUEST_IMPORT_COUNT - imports_answered);
    }
    if (!have_entry && !entry_from_elf) {
        fprintf(stderr, "elf: e_entry does not point into a segment; starting at the "
                        "lowest loaded address instead\n");
    }

    /* The synchronous guest-call primitive (for `qsort`'s comparator and, later, audio/video
     * callbacks) runs lifted blocks directly, so it is registered here once the image is
     * loaded and before the dispatcher runs anything. */
    hle_guest_call_sync = guest_call_sync;
    hle_guest_call3 = guest_call_sync3;

    /* Threads: the run is a scheduler over guest contexts. The kernel's first thread starts
     * at the module entry with the stack it was given, and its LR points at the exit address
     * so that the entry function returning ends the thread rather than jumping to zero. */
    guest_threads_init(memory);
    memory_init(memory);
    /* The image is guest memory the port never allocated through its own allocator; declaring it
     * keeps a protected read of it (a texture or shader straight out of the image) resolvable. */
    if (image_high > image_low) {
        gxm_live_reserve(image_low, image_high - image_low);
    }
    gxm_init(memory);
    fios_init(memory, assets_root);
    if (realtime_vblank) {
        guest_time_set_realtime_vblank(1);
    }
    guest_set_target_fps(target_fps);
    gxm_live_set_target_fps(target_fps);
    /* module_start is an offset without a Thumb bit, so which mode it is has to be asked
     * of the lifted blocks: the table knows, because the dump records each block's mode. */
    if (!have_entry && have_module_start) {
        const u64 as_thumb = (u64)(entry & ~1u) | (1ull << 32);
        if (block_by_location(as_thumb, NULL) != NULL) {
            entry = (entry & ~1u) | 1u;
        } else if (block_by_location(entry & ~1u, NULL) != NULL) {
            entry &= ~1u;
        } else {
            fprintf(stderr, "guest: no lifted block at module_start 0x%08x; "
                            "assuming Thumb\n", entry & ~1u);
            entry = (entry & ~1u) | 1u;
        }
    }
    if (dump_length != 0) {
        for (u32 index = 0; index < dump_length; index += 16) {
            fprintf(stderr, "  %08x:", dump_address + index);
            for (u32 byte = 0; byte < 16 && index + byte < dump_length; byte++) {
                fprintf(stderr, " %02x", memory[dump_address + index + byte]);
            }
            fprintf(stderr, "  ");
            for (u32 byte = 0; byte < 16 && index + byte < dump_length; byte++) {
                const u8 value = memory[dump_address + index + byte];
                fputc(value >= 32 && value < 127 ? value : '.', stderr);
            }
            fputc('\n', stderr);
        }
    }

    GuestThread* main_thread = guest_thread_create_main(entry | (entry & 1u), stack);
    if (main_thread == NULL) {
        fprintf(stderr, "cannot create the main thread\n");
        return 1;
    }
    GuestThread* current = main_thread;
    GuestCtx* ctx = &current->ctx;
    ctx->fpscr = 0;
    ctx->cpsr = ctx->t ? CPSR_T : 0;
    const int start_thumb = entry & 1;

    fprintf(stderr, "guest: entry 0x%08x (%s), sp 0x%08x, %u blocks, %d imports\n",
            entry & ~1u, start_thumb ? "thumb" : "arm", stack, guest_blocks.count,
            GUEST_IMPORT_COUNT);

    DispatchState d;
    memset(&d, 0, sizeof d);
    u64 location = (entry & ~1u) | ((u64)(entry & 1u) << 32);
    /* The watch's previous snapshot. The check runs after every block and every import, so the
     * report names the code that made the change - which is the whole point of watching. */
    memset(&d.watch_state, 0, sizeof d.watch_state);
    d.watch_state.max_reports = 24;
    if (watch_length > sizeof d.watch_state.seen) {
        watch_length = sizeof d.watch_state.seen;
    }
    /* `W2048_WATCH_READ=<hex>`: report the guest's reads of one address (guest.h's
     * `ir_read32_impl`). `--watch` covers writes; "does the layout read this field at all" is a
     * read-side question and this is the whole instrument. */
    {
        const char* const read_watch = getenv("W2048_WATCH_READ");
        if (read_watch != NULL && read_watch[0] != '\0') {
#if W2048_ENABLE_WATCH_READ
            w2048_watch_read = (u32)strtoul(read_watch, NULL, 16);
            const char* const colon = strchr(read_watch, ':');
            w2048_watch_read_size = (colon != NULL) ? (u32)strtoul(colon + 1, NULL, 0) : 4;
            fprintf(stderr, "watch-read: 0x%08x + 0x%x\n", w2048_watch_read,
                    w2048_watch_read_size);
#else
            fprintf(stderr, "warning: W2048_WATCH_READ is set, but binary was compiled without WATCH_READ=1 (W2048_ENABLE_WATCH_READ=1); read watching is disabled.\n");
#endif
        }
    }
    /* `W2048_WATCH_FROM=<block>`: stay silent, and keep re-baselining, until that block. Guest
     * memory is recycled, so an address watched across the whole boot shows whatever object last
     * lived there; the window is how a watch is kept on the object that matters (and the dump
     * includes the vptr word, so the object in the report can be identified). */
    {
        const char* from = getenv("W2048_WATCH_FROM");
        if (from != NULL && from[0] != 0) {
            d.watch_state.from = strtoull(from, NULL, 10);
        }
        const char* const by_value = getenv("W2048_WATCH_VALUE");
        if (by_value != NULL && by_value[0] != 0) {
            d.watch_state.by_value = 1;
            d.watch_state.value = (u32)strtoul(by_value, NULL, 16);
        }
        const char* const max_reports = getenv("W2048_WATCH_MAX");
        if (max_reports != NULL && max_reports[0] != 0) {
            const u32 value = (u32)strtoul(max_reports, NULL, 0);
            d.watch_state.max_reports = value != 0 ? value : d.watch_state.max_reports;
        }
    }
    d.watch_state.address = watch_address;
    d.watch_state.length = watch_length;
    if (watch_length != 0) {
        memcpy(d.watch_state.seen, memory + watch_address, watch_length);
        d.watch_state.valid = 1;
        fprintf(stderr, "watch: 0x%08x + 0x%x", watch_address, watch_length);
        if (d.watch_state.from != 0) {
            fprintf(stderr, ", from block %llu", (unsigned long long)d.watch_state.from);
        }
        if (d.watch_state.by_value) {
            fprintf(stderr, ", only when it becomes 0x%08x", d.watch_state.value);
        }
        fprintf(stderr, "\n");
    }
    /* `W2048_TRACE_MODE_REGISTRY=<from>[-<to>]`: print the game-mode registry in the window
     * whenever its bounds change. `FUN_812b5802(id)` resolves a mode id by hashing each registered
     * mode's name (`mode+0xc4`) and comparing with the id, so a mode that was never registered
     * cannot be resolved from its id however the id was computed - that is the question ANOM-043
     * asks, and it is answered by the contents of this container, not by changing the number. */
    {
        const char* const env = getenv("W2048_TRACE_MODE_REGISTRY");
        if (env != NULL && env[0] != '\0') {
            d.mode_registry_from = strtoull(env, NULL, 10);
            d.mode_registry_to = d.mode_registry_from + 1000000;
            const char* const dash = strchr(env, '-');
            if (dash != NULL) {
                d.mode_registry_to = strtoull(dash + 1, NULL, 10);
            }
        }
    }
    u64 missing_blocks = 0;
    /* Only distinct addresses count against the budget, otherwise a run spends it on the
     * same gap over and over. */
    /* Stepping over a gap walks forward a halfword at a time, and most of those halfwords
     * are the middle of an instruction, so recording each one would fill the root list
     * with addresses that are not instruction boundaries. Only the first address of a gap
     * stretch is evidence: after that the state is knowingly wrong until real code runs
     * again, and that is what clears this flag. */
    /* The last few blocks, so that a stop can say *who* asked for a location that does not
     * exist. A wrong target is usually the fault of the block before it. */
    int record_history = 1;
    /* How many times the scheduler has moved between threads: part of the spin detector's
     * judgement about whether a thread that looks stuck is waiting for something. */
    const char* stop_reason = "budget exhausted";

    hot_init();
    profiler_init(w2048_path("data/callgraph/functions.csv"));
    callgraph_init(image_low, image_high);
    per_block_switches_init();
    block_cache_init();
    /* The block history is read by three diagnostics: the no-lifted-block message (suppressed by
     * --quiet), --trace-mode and --trace-threads. A run with none of them on does not record it. */
    record_history = (!quiet || trace_modes || trace_threads) ? 1 : 0;

    /* W2048_FN_DISPATCH=1: run guest functions emitted as one C function each. It is a shape
     * change, not a semantics change, but it *is* invisible to everything that inspects the run
     * one block at a time, so every one of those instruments turns it off rather than quietly
     * seeing a third of the blocks. */
    {
        const char* const env = getenv("W2048_FN_DISPATCH");
        const char* const report = getenv("W2048_TRACE_FN");
#if !W2048_RELEASE
        {
            const char* const h = getenv("W2048_TRACE_HOPS");
            if (h != NULL && h[0] != '\0' && h[0] != '0') {
                hop_tab = calloc(HOP_SLOTS, sizeof(HopRec));
                hops_on = hop_tab != NULL;
                const char* const hf = getenv("W2048_TRACE_HOPS_FROM");
                hops_from = hf ? strtoull(hf, NULL, 10) : 0;
                const char* const hff = getenv("W2048_TRACE_HOPS_FROM_FRAME");
                hops_from_frame = hff ? (u32)strtoul(hff, NULL, 10) : 0;
                atexit(hops_dump);
            }
        }
#endif
        trace_fn = (report != NULL && report[0] != '\0' && report[0] != '0') ? 1 : 0;
        if (trace_fn) {
            const char* const from = getenv("W2048_TRACE_FN_FROM");
            const char* const to = getenv("W2048_TRACE_FN_TO");
            fn_trace_from = (from != NULL) ? strtoull(from, NULL, 10) : 0;
            fn_trace_to = (to != NULL) ? strtoull(to, NULL, 10) : ~(u64)0;
        }
        {
            const char* const limit = getenv("W2048_FN_LIMIT");
            if (limit != NULL && limit[0] != '\0') {
                fn_limit = (u32)strtoul(limit, NULL, 16);
            }
            const char* const chain = getenv("W2048_FN_CHAIN");
            if (chain != NULL && chain[0] != '\0') {
                const u64 value = strtoull(chain, NULL, 10);
                fn_chain_max = (value != 0) ? value : FN_CHAIN_MAX;
            }
            /* W2048_OVERLAY_LIMIT=<hex>: the semantic overlays whose entry address is below this
             * run, and no others. 0 turns them all off, the default is all of them, so bisecting a
             * divergence to one overlay is a run rather than a rebuild. */
            const char* const overlays = getenv("W2048_OVERLAY_LIMIT");
            if (overlays != NULL && overlays[0] != '\0') {
                overlay_limit = (u32)strtoul(overlays, NULL, 16);
#if W2048_RELEASE
                fprintf(stderr, "release profile: W2048_OVERLAY_LIMIT is ignored (all overlays live); "
                                "use the reference build to bisect\n");
#endif
            }
#if W2048_RELEASE
            {
                const char* const pf = getenv("W2048_PROFILE_FN");
                if (pf != NULL && pf[0] != '\0' && pf[0] != '0') {
                    fprintf(stderr, "release profile: W2048_PROFILE_FN records nothing; "
                                    "use the reference build\n");
                }
            }
#endif
        }
        if (env != NULL && env[0] != '\0' && env[0] != '0') {
            const char* const refuse =
                guest_fn_lookup == NULL                     ? "no function-level batch is linked in"
                : (trace_modes || trace_blocks != 0)         ? "a per-block trace is on"
                : (d.watch_state.valid || trace_block_active)  ? "a memory watch is on"
                : (snapshot_at != 0 || snapshot_on_spin ||
                   snapshot_trail.file != NULL)              ? "a snapshot is on"
                : hot_count != NULL                         ? "W2048_TRACE_HOT is on"
                : callgraph_active                          ? "W2048_TRACE_CALLGRAPH is on"
                : (trace_imports != 0 ||
                   import_call_trace_limit != 0)             ? "an import trace is on"
                : halt_address != GUEST_THREAD_EXIT_ADDRESS  ? "--halt is set"
                : d.stepping_over                             ? "the run is in survey mode"
                                                            : NULL;
            if (refuse != NULL) {
                fprintf(stderr, "W2048_FN_DISPATCH=1 ignored: %s; the block dispatcher runs\n",
                        refuse);
            } else {
                fn_dispatch = 1;
                /* Silent when it works and loud when it does not: this switch changes which
                 * instructions the dispatcher runs, and a run that claims one shape while
                 * running the other is exactly the kind of instrument lie this project keeps
                 * paying for. The counters are behind W2048_TRACE_FN=1 so that the two shapes
                 * produce byte-identical logs (`diff -u` is the acceptance check). */
                if (trace_fn) {
                    unsigned functions = 0, locations = 0;
                    if (guest_fn_table_stats != NULL) {
                        guest_fn_table_stats(&functions, &locations);
                    }
                    fprintf(stderr, "function dispatch: on (%u functions, %u block "
                                    "locations)\n", functions, locations);
                }
            }
        }
    }
    /* Hand the loop its state. Everything the loop reads or writes lives in `d`; the locals
     * above are copied in here and the few the summary needs are copied back after the run. */
    d.block_budget = block_budget;
    d.halt_address = halt_address;
    d.missing_path = missing_path;
    d.carry_on = carry_on;
    d.trace_blocks = trace_blocks;
    d.trace_from = trace_from;
    d.spin_limit = spin_limit;
    d.missing_budget = missing_budget;
    d.trace_imports = trace_imports;
    d.quiet = quiet;
    d.thread_slice = thread_slice;
    d.signal_grace = signal_grace;
    d.trace_threads = trace_threads;
    d.trace_modes = trace_modes;
    d.trace_time = trace_time;
    d.snapshot_at = snapshot_at;
    d.snapshot_span = snapshot_span;
    d.snapshot_skip = snapshot_skip;
    d.snapshot_on_spin = snapshot_on_spin;
    d.snapshot_path = snapshot_path;
    d.snapshot_trail_blocks = snapshot_trail_blocks;
    d.memory = memory;
    d.memory_size = memory_size;
    d.main_thread = main_thread;
    d.record_history = record_history;
    d.current = current;
    d.ctx = ctx;
    d.location = location;
    d.grace_used = grace_used;
    d.snapshot_seen = snapshot_seen;
    d.snapshot_matches = snapshot_matches;
    d.snapshot_taken = snapshot_taken;
    d.spin_just_warned = spin_just_warned;
    d.missing_blocks = missing_blocks;
    d.stop_reason = stop_reason;
    d.next_progress_at = 1000000;
    /* Runner groups (D71 option B, default ON in the live binary since 2026-11-22, step 5b): W2048_THREADS=off|0 / --threads off
     * opts out. A mode that needs a total order falls back to cooperative with one info line when threads were not asked for;
     * an explicit rt with such a mode is refused with a message, as before. The plain build never prints: it has no threads. */
    RunnerArg* runner = NULL;
    {
        const char* const mode_env = getenv("W2048_THREADS");
        const int threads_explicit = mode_env != NULL && mode_env[0] != '\0';
#ifdef W2048_HAVE_LIVE
        const char* const mode = threads_explicit ? mode_env : "rt";
#else
        const char* const mode = threads_explicit ? mode_env : "off";    /* the plain build is cooperative: nothing to say */
#endif
        if (strcmp(mode, "off") != 0 && strcmp(mode, "0") != 0) {
            const char* refuse = NULL;
            if (strcmp(mode, "rt") != 0) {
                refuse = "the only mode is rt (or off)";
            } else {
#ifdef W2048_HAVE_LIVE
                refuse = threads_refusal(&d, live_rendering, realtime_vblank, deterministic, headless, fn_dispatch);
#else
                refuse = threads_refusal(&d, live_rendering, realtime_vblank, 0, 0, fn_dispatch);
#endif
            }
            if (refuse != NULL && !threads_explicit) {
                fprintf(stderr, "threads: runner groups not used for this run (%s); running cooperative (one runner)\n", refuse);
            } else if (refuse != NULL) {
                fprintf(stderr, "threads: W2048_THREADS=%s refused: %s; running cooperative (one runner)\n", mode, refuse);
            } else {
                guest_threads_enable_groups();
                if (!grace_explicit) {
                    d.signal_grace = 0;      /* D74: a wake across groups needs no grace, and within one the guest is in order anyway */
                }
                runner = calloc(1, sizeof *runner);
                d.spin_limit = 0;            /* a guest spin on memory the other runner writes is not a hang; the watchdog watches */
                runner->d = d;
                runner->d.current = &runner->placeholder;
                runner->d.ctx = &runner->placeholder.ctx;
                runner->d.location = 0;
                runner->d.next_progress_at = ~(u64)0;
                runner->d.next_quit_check = 0;
                const char* const wd = getenv("W2048_THREADS_WATCHDOG_S");
                const unsigned wd_s = (wd != NULL && wd[0] != '\0') ? (unsigned)strtoul(wd, NULL, 10) : 15u;
                pthread_attr_t attr;
                pthread_attr_init(&attr);
                pthread_attr_setstacksize(&attr, 16u << 20);
                runner->started = pthread_create(&runner->thread, &attr, runner_main, runner) == 0;
                pthread_attr_destroy(&attr);
                if (!runner->started) {
                    fprintf(stderr, "threads: cannot start the group 1 host thread; running cooperative\n");
                }
                guest_threads_start_watchdog(wd_s);
                fprintf(stderr, "threads: runner groups ON (%s): group 0 = main host thread (every guest thread but "
                                "one), group 1 = \"%s\" on its own host thread; the signal grace applies within a group only; "
                                "the spin detector is off; signal grace %llu; stall watchdog %u s (prints, never stops)\n",
                        threads_explicit ? "W2048_THREADS=rt" : "default; --threads off opts out", GUEST_RT_THREAD_NAME,
                        (unsigned long long)d.signal_grace, wd_s != 0 ? wd_s : 15u);
                if (getenv("W2048_TRACE_DEFERRED") != NULL) {
                    fprintf(stderr, "threads: note: W2048_TRACE_DEFERRED lines from two runners interleave; #seq is not a total order "
                                    "(the q= at each FLUSH is still read at that moment)\n");
                }
            }
        }
    }
    guest_crash_install();           /* after the renderer session (its SIGSEGV handler is chained, not replaced) */
    dispatch_run(&d);
    stop_reason = d.stop_reason;
    if (runner != NULL && runner->started) {
        guest_threads_request_stop(stop_reason);
        struct timespec until;
        clock_gettime(CLOCK_REALTIME, &until);
        until.tv_sec += 3;
        if (pthread_timedjoin_np(runner->thread, NULL, &until) != 0) {
            fprintf(stderr, "threads: group 1 did not stop within 3 s; leaving it\n");
            guest_threads_dump_all(stderr);
        }
    }
    ctx = d.ctx;
    missing_blocks = d.missing_blocks;
    snapshot_matches = d.snapshot_matches;
    snapshot_taken = d.snapshot_taken;


    /* A second runner's totals join the main runner's (each runner counted its own: see blocks_run). */
    if (runner != NULL) {
        blocks_run += rt_totals.blocks_run;
        imports_called += rt_totals.imports_called;
        imports_by_hle += rt_totals.imports_by_hle;
        fn_calls += rt_totals.fn_calls;
        fn_blocks += rt_totals.fn_blocks;
        fn_yields += rt_totals.fn_yields;
        fn_imports += rt_totals.fn_imports;
    }
    fprintf(stderr, "\nstopped: %s\n", stop_reason);
    tt_report_exit(stderr);
    guest_bkl_prof_report(stderr);
    guest_diag_summary(stderr);
    fprintf(stderr, "blocks run      : %llu\n", (unsigned long long)blocks_run);
    fprintf(stderr, "IR instructions : %llu\n",
            (unsigned long long)guest_threads_total_instructions());
    fprintf(stderr, "imports called  : %llu (%llu answered by the HLE layer, %llu by the "
                    "image's own stub, which returns -1)\n",
            (unsigned long long)imports_called, (unsigned long long)imports_by_hle,
            (unsigned long long)(imports_called - imports_by_hle));
    fprintf(stderr, "missing blocks  : %llu\n", (unsigned long long)missing_blocks);
#if !W2048_RELEASE
    hops_dump();
#endif
    if (trace_fn) {
        fprintf(stderr, "function chains : %llu guest_fn_* calls, %llu blocks "
                        "(%.1f%% of the run), %llu import stubs, %llu unwound on a yield\n",
                (unsigned long long)fn_calls, (unsigned long long)fn_blocks,
                blocks_run != 0 ? 100.0 * (double)fn_blocks / (double)blocks_run : 0.0,
                (unsigned long long)fn_imports, (unsigned long long)fn_yields);
        /* The overlays, one line per registered entry with its count even when that count is
         * zero: a semantic body that has not run yet will first run on some later screen, and that
         * is the case worth seeing here rather than finding in a picture. */
        fprintf(stderr, "overlays        : %u registered, live below 0x%08x, %llu semantic "
                        "calls, %llu delegated to the emission\n",
                (unsigned)(guest_overlay_count + guest_overlay_private_count),
                (unsigned)overlay_limit,
                (unsigned long long)guest_overlay_calls,
                (unsigned long long)guest_overlay_delegated);
        for (unsigned i = 0; i < guest_overlay_count + guest_overlay_private_count; i++) {
            const GuestOverlayEntry* const e = i < guest_overlay_count
                ? &guest_overlays[i] : &guest_overlays_private[i - guest_overlay_count];
            fprintf(stderr, "  overlay 0x%08x  %-22s %2u blocks  calls %llu  delegated %llu\n",
                    (unsigned)e->entry_pc, e->name, (unsigned)e->blocks,
                    (unsigned long long)e->calls, (unsigned long long)e->delegated);
        }
    }
    hot_report(stderr);
    callgraph_report(stderr);
    if (profiler_is_active()) {
        profiler_report(stderr);
        profiler_shutdown();
    }
    if (snapshot_at != 0 || snapshot_on_spin) {
        fprintf(stderr, "snapshot        : %llu matches for 0x%08x, %s\n",
                (unsigned long long)snapshot_matches, snapshot_at,
                snapshot_taken ? "captured" : "not captured");
    }
    hle_report_state(stderr);
    gxm_report(stderr);
    memory_report(stderr);
    fios_report(stderr);
    hle_data_imports_report(stderr);
    fprintf(stderr, "final pc        : 0x%08x (%s)\n", ctx->r[15], ctx->t ? "thumb" : "arm");
    {
        u32 threads_created = 0, threads_exited = 0;
        u64 switches = 0;
        guest_threads_stats(&threads_created, &threads_exited, &switches);
        fprintf(stderr, "threads         : %u created, %u ended, %llu context switches, "
                        "%.0f virtual seconds\n", threads_created, threads_exited,
                (unsigned long long)switches, guest_time_us() / 1000000.0);
        if (threads_created > 1) {
            for (u32 index = 0; index < guest_thread_count(); index++) {
                const GuestThread* thread = guest_thread_at(index);
                if (thread == NULL || !thread->used) {
                    continue;
                }
                fprintf(stderr, "  %-24s id 0x%08x %-9s %llu blocks%s (pc=0x%08x deadline=%llu now=%llu)\n", thread->name,
                        thread->id, guest_thread_state_name(thread->state),
                        (unsigned long long)thread->blocks_run,
                        thread->state == GUEST_THREAD_WAITING
                            ? guest_wait_kind_name(thread->wait_kind) : "",
                        (u32)(thread->resume_location & 0xFFFFFFFFu),
                        (unsigned long long)thread->wait_deadline_us,
                        (unsigned long long)guest_time_us());
                if (thread->state == GUEST_THREAD_WAITING && thread->wait_key != 0 &&
                    thread->wait_kind != GUEST_WAIT_DELAY) {
                    /* A lock that names its object but not its holder is half a deadlock report. */
                    const u32 owner = guest_sync_owner(thread->wait_kind, thread->wait_key);
                    const GuestThread* holder = owner != 0 ? guest_thread_by_id(owner) : NULL;
                    const u32 site = guest_sync_owner_site(thread->wait_kind, thread->wait_key);
                    fprintf(stderr, "      on 0x%08x%s%s (id 0x%08x)%s0x%08x\n", thread->wait_key,
                            holder != NULL ? ", held by " : "", holder != NULL ? holder->name : "",
                            owner, site != 0 ? ", taken from " : "", site);
                    /* Where it was just before it blocked. A wait named only by its object says
                     * nothing about the loop that is holding the thread (GUARDRAILS 17). */
                    if (record_history && thread->history_at != 0) {
                        fprintf(stderr, "      last blocks:");
                        for (u32 back = 4; back >= 1; back--) {
                            const u32 at = (thread->history_at - back) % 8;
                            fprintf(stderr, " 0x%08x", (u32)(thread->history[at] & 0xFFFFFFFFu));
                        }
                        fprintf(stderr, "\n");
                    }
                }
                /* A thread waiting for another thread to end is the one wait whose *object* is
                 * not visible in this list, and it is the start of every deadlock this runtime
                 * can have: main waiting for a loader that is itself waiting for something. Say
                 * which thread it is, and what that thread is doing. */
                if (thread->state == GUEST_THREAD_WAITING &&
                    thread->wait_kind == GUEST_WAIT_THREAD_END) {
                    const GuestThread* target = guest_thread_by_id(thread->wait_key);
                    if (target == NULL) {
                        fprintf(stderr, "      waits for thread 0x%08x, which does not exist\n",
                                thread->wait_key);
                    } else {
                        fprintf(stderr,
                                "      waits for %s (id 0x%08x), which is %s%s%s\n",
                                target->name, target->id,
                                guest_thread_state_name(target->state),
                                target->state == GUEST_THREAD_WAITING
                                    ? " on" : "",
                                target->state == GUEST_THREAD_WAITING
                                    ? guest_wait_kind_name(target->wait_kind) : "");
                    }
                }
            }
        }
    }
    guest_sync_report(stderr);
    /* Not behind --quiet: this is the list of implementations the run is waiting for, and a
     * survey round is exactly when it is wanted. */
    if (imports_called != imports_by_hle) {
        fprintf(stderr, "imports with no implementation (the stub returned -1), most "
                        "called first:\n");
        report_imports(0, import_report_cap(15));
    }
    if (imports_called && !quiet) {
        fprintf(stderr, "imports answered by the HLE layer, most called first:\n");
        report_imports(1, import_report_cap(15));
    }
    /* The renderer's own shutdown order (create_session's counterpart): it has to run before the
     * region it reads goes away, which at this point is only the process exit. */
    gxm_live_stop();
    return 0;
}
