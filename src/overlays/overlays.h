// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

/* src/overlays/overlays.h - semantic C implementations that replace the mechanical emission of
 * one guest function, at *run time*.
 *
 * A single binary carries three shapes of the same guest code:
 *
 *   1. the block-by-block emission (`build/generated/`, always runs when
 *      `W2048_FN_DISPATCH` is off) - the differential's reference;
 *   2. the mechanical function-level emission (`build/generated-fn/`, `guest_fn_<entry>`,
 *      weak so an overlay can take its place at link time - DECISIONS D40);
 *   3. the overlays here (`overlay_fn_<entry>`), chosen instead of (2) for the same location.
 *
 * 1 and 2 are generated from the dump; 3 is hand-written C that says what the function *means*
 * (Phase 2). Because (3) shares nothing with the emission, a bug in it is caught by the same
 * `diff -u` gate that proves (2), and `W2048_OVERLAY_LIMIT=<hex>` bisects *which* overlays are
 * active without recompiling: an overlay is consulted only when its entry address is below the
 * limit, so `0` turns them all off and `0x812e5824` turns on exactly the ones below that address.
 *
 * ---------------------------------------------------------------------------------------------
 * The contract
 * ---------------------------------------------------------------------------------------------
 *
 *   u64 overlay_fn_<entry>(GuestCtx* c, u64 entry_loc);
 *
 * Same signature and same return value as `guest_fn_<entry>`: `entry_loc` is the block to start
 * at (`(address & ~1) | (thumb << 32)`), and the result is a location for the dispatcher to carry
 * on from, or 0 for "from the PC" (`c->r[15]`), which is what a call that returned normally looks
 * like. An overlay must:
 *
 *   1. **Delegate anything but its own entry.** `entry_loc` is a *block* of the function, not just
 *      its start: the dispatcher hands back an interior block whenever a chain was cut mid-way (a
 *      budget boundary, an import that yielded) or an interior branch left the chain. So
 *      `if (entry_loc != OVERLAY_ENTRY(<entry>, thumb)) return guest_fn_<entry>(c, entry_loc);`
 *      - and that is the whole of the rule: an overlay needs **no** label for every interior
 *      block, only a meaning for the function entered at its start.
 *   2. **Check the budget before *every* block, and return that block's own location.** The
 *      dispatcher's budget and thread slice are measured to the block, and an import stub counts
 *      against them too, so "the function needs N blocks" is not a safe pre-computation: the first
 *      version of the first two overlays asked once, for two blocks, and at a
 *      chain boundary the *second* block still ran - one block past where the mechanical shape
 *      stopped, which moved a block from one thread to another and changed the run's instruction
 *      total by 18. `if (ir_chain_full(c)) { return OVERLAY_ENTRY(<that block>, thumb); }` before
 *      each `ov_block` is exactly the emission's own check, and the dispatcher then continues from
 *      the block the overlay handed back.
 *   3. **Keep the counters.** `ov_block(c, instructions)` per executed block: `blocks_run += 1`
 *      and `instructions_run += the block's IR instruction count`. The instruction count is in
 *      the emission (`c->instructions_run += 22;`) and in the run summary's total, so getting it
 *      wrong is visible in `diff -u` immediately.
 *   4. **Do what the block does**, including the guest-visible side effects the reads and writes
 *      express - stack traffic, flags a later block reads, `c->r[15]`/`c->t` for a return. Flags
 *      the function sets and no block reads are the one thing worth taking literally anyway: the
 *      emission sets them, so reproducing them keeps the two shapes interchangeable under a
 *      register-level differential and not only under the counter log.
 *   5. **Stop where the mechanical code stops.** An import that blocks or yields leaves the thread
 *      not running; the chain must give control back to the dispatcher the same way the emission
 *      does (`if (c->yielded) return 0;` after the call, with the return address already in
 *      `c->r[15]`). The next dispatch re-enters at that block, i.e. through rule 1.
 *
 * What an overlay does *not* have to do: register itself with the dispatcher (that is
 * `guest_overlays[]` in overlays.c), know anything about chains, or handle a mid-function entry
 * point. Those three are the reason an overlay is a page of readable C instead of a re-emission.
 *
 * ---------------------------------------------------------------------------------------------
 * Verifying one
 * ---------------------------------------------------------------------------------------------
 *
 *     make -j4                       # the overlay is linked into build/w2048-recomp
 *     W2048_FN_DISPATCH=1 W2048_TRACE_FN=1 ./build/w2048-recomp ... --blocks 20000000 \
 *         --spin-limit 0 --quiet 2> /tmp/on.log
 *     ./build/w2048-recomp ... --blocks 20000000 --spin-limit 0 --quiet 2> /tmp/off.log
 *     diff -u /tmp/off.log /tmp/on.log        # must be empty
 *
 * and `W2048_TRACE_FN=1` prints the overlay counters: how many times a semantic body ran, and how
 * many times one was entered and delegated to the mechanical code. A registered overlay that
 * never ran is the dangerous case (it will first execute on some later screen), so the report
 * prints every table entry with its count, zero included.
 */
#ifndef W2048_OVERLAYS_H
#define W2048_OVERLAYS_H

#include "guest.h"

/* The location of a function's entry block: `(address & ~1) | (thumb << 32)`, the encoding the
 * IR dump and the emitted `switch (entry_loc)` use. */
#define OVERLAY_ENTRY(address, thumb) \
    (((u64)((address) & ~1u)) | ((u64)((thumb) ? 1u : 0u) << 32))

/* One registered overlay. `blocks` is the function's block count from
 * `data/callgraph/functions.csv` (`block_count`), used only for the budget test, and `name` is
 * what `W2048_TRACE_FN=1` prints. `calls` and `delegated` are written by `ov_enter` /
 * `ov_delegate`, which is why the table is not `const`: a registered overlay that never ran is the
 * case worth seeing, and it shows as a zero in the report. */
typedef struct {
    u32 entry_pc;          /* the even guest address of the entry block */
    const char* name;      /* for the counters */
    u32 blocks;            /* blocks the function has, for the report only: the budget is
                            * checked per block (see the contract), never from this number */
    u64 calls;             /* times the semantic body ran */
    u64 delegated;         /* times it was entered and handed to the mechanical code */
} GuestOverlayEntry;

/* Where the overlays are (src/overlays/overlays.c). Referenced weakly by the dispatcher, so a
 * build with an empty table links and simply reports nothing (the same pattern as
 * `guest_fn_lookup` in main.c). */
extern GuestOverlayEntry guest_overlays[];
extern const unsigned guest_overlay_count;
/* A second table for overlays built from the private companion repository (PRIVATE_DIR): weak,
 * empty by default, scanned by `overlay_entry` and the census in the same way. */
extern GuestOverlayEntry* guest_overlays_private;
extern unsigned guest_overlay_private_count;
/* The totals the dispatcher reports under `W2048_TRACE_FN=1`. */
extern u64 guest_overlay_calls;
extern u64 guest_overlay_delegated;

/* `W2048_OVERLAY_LIMIT=<hex>`: defined by the dispatcher (src/runtime/main.c) and read by every
 * overlay wrapper below. An overlay is live only when its entry address is below the limit, so 0
 * turns all of them off without recompiling. */
extern u32 overlay_limit;
#define OVERLAY_LIMIT_ALL 0xFFFFFFFFu

/* The table entry for an address, or NULL. Defined in overlays.c. */
GuestOverlayEntry* overlay_entry(u32 entry_pc);

/* One executed block: the same two counters the emission advances, in the same order. */
static inline void ov_block(GuestCtx* c, u32 instructions) {
    c->blocks_run += 1;
    c->instructions_run += instructions;
}

/* The release profile (`make PROFILE=release`, -DW2048_RELEASE=1; docs/notes/performance.md "Build
 * profiles") drops two instruments that cost something on every overlaid call and change no
 * guest-visible state:
 *   - the `W2048_OVERLAY_LIMIT` bisect: `OV_LIVE(pc)` is a constant 1, so a wrapper calls its
 *     overlay body directly and the delegation branch is dead code;
 *   - the per-call counters: `ov_enter` / `ov_delegate` do nothing, which also removes the linear
 *     scan of `guest_overlays[]` each one did (`overlay_entry`). `guest_overlay_calls`,
 *     `guest_overlay_delegated` and each row's `calls`/`delegated` stay 0, so the
 *     `W2048_TRACE_FN=1` overlay report and `perf_bench.sh race-offline --require-calls` are
 *     reference-profile tools. Nothing but that report reads them. */
#if W2048_RELEASE
#define OV_LIVE(pc) (1)

static inline void ov_enter(u32 entry_pc) { (void)entry_pc; }
static inline void ov_delegate(u32 entry_pc) { (void)entry_pc; }
#else
/* True when the overlay at `pc` is live: `W2048_OVERLAY_LIMIT` is 0xFFFFFFFF by default, 0 turns
 * every overlay off, and any other value keeps the ones below it. */
#define OV_LIVE(pc) (overlay_limit != 0 && (pc) < overlay_limit)

/* Bookkeeping: a semantic body ran, or it was entered and delegated. */
static inline void ov_enter(u32 entry_pc) {
    GuestOverlayEntry* const entry = overlay_entry(entry_pc);
    if (entry != NULL) {
        entry->calls += 1;
    }
    guest_overlay_calls += 1;
}

static inline void ov_delegate(u32 entry_pc) {
    GuestOverlayEntry* const entry = overlay_entry(entry_pc);
    if (entry != NULL) {
        entry->delegated += 1;
    }
    guest_overlay_delegated += 1;
}
#endif

/* ---------------------------------------------------------------------------------------------
 * The link an overlay needs - six lines, written out rather than macro-generated
 * ---------------------------------------------------------------------------------------------
 *
 * The mechanical emission defines `guest_fn_<entry>` weak and `guest_fn_gen_<entry>` as an alias of
 * it (src/recompiler/emit_fn_c.py). Defining `guest_fn_<entry>` here *strong* therefore replaces
 * the mechanical code at link time - for the dispatcher's table, for every direct call inside
 * another emitted function, and for every indirect call that lands on it - with no dispatcher
 * change and no cost at all when no overlay is linked. `guest_fn_gen_<entry>` still names the
 * mechanical body, which the wrapper falls back to and which the overlay delegates interior
 * entries to. The limit is read per call, so `W2048_OVERLAY_LIMIT` bisects without a rebuild:
 *
 *     u64 guest_fn_812e5824(GuestCtx* c, u64 entry_loc) {
 *         if (OV_LIVE(0x812e5824u)) {   // overlay_limit != 0 && 0x812e5824u < overlay_limit
 *             return overlay_fn_812e5824(c, entry_loc);
 *         }
 *         ov_delegate(0x812e5824u);
 *         return guest_fn_gen_812e5824(c, entry_loc);
 *     }
 *
 * Written out because a macro would have to paste the address into an identifier, and `812e5824`
 * is a floating constant to the preprocessor (`812e5824` = 812 x 10^5824), which makes
 * `guest_fn_##entry` expand to nonsense. Six lines that a reader can see are worth more than a
 * macro that works only for addresses that happen to be valid identifier fragments.
 */

#endif /* W2048_OVERLAYS_H */
