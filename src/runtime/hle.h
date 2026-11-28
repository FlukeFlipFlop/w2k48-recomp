// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

/* The HLE layer: the game's imported functions, answered by the runtime.
 *
 * An import in the image is a stub whose body is `return -1`; on hardware the loader patches
 * the call site to point at the library. This runtime instead intercepts the stub's address
 * in the dispatcher and calls an implementation here (see PLAN.md Phase 4).
 *
 * An implementation reads its arguments from the guest's registers and stack, writes its
 * result to r0 (and r1 for a 64-bit result), and returns 1 when it has answered. Returning 0
 * means "not implemented": the dispatcher then does what the stub itself would have done,
 * which is `r0 = -1`. The run's import report tells you which of the two happened, and in
 * which order the game asks.
 */
#ifndef HLE_H
#define HLE_H

#include <stdio.h>

#include "guest.h"

typedef int (*HleImpl)(GuestCtx* c);

typedef struct {
    const char* library;
    const char* name;
    HleImpl impl;
} HleEntry;

/* Resolved once per import at startup, then called in the dispatcher's hot path. */
const HleEntry* hle_lookup(const char* library, const char* name);

/* A synchronous guest-call primitive, registered by the driver (main.c) once the blocks are
 * loaded. It runs the guest function at `entry` with r0=a0, r1=a1 until that function returns,
 * and returns the guest's r0. NULL until registered, which is how the host-only tests stay
 * linkable and how `qsort` reports "not implemented" before the blocks exist. */
typedef u32 (*GuestCallSyncFn)(GuestCtx* c, u32 entry, u32 a0, u32 a1);
extern GuestCallSyncFn hle_guest_call_sync;
/* The three-argument form `fn(a0, a1, a2)` that also lets the callee call imports (online-33: NP ticket callback,
 * NetCtl events). NULL until registered, as above. */
typedef u32 (*GuestCallSync3Fn)(GuestCtx* c, u32 entry, u32 a0, u32 a1, u32 a2);
extern GuestCallSync3Fn hle_guest_call3;

/* State the HLE layer owns that belongs in the run's summary (display, for now). */
void hle_report_state(FILE* out);
u32 hle_display_count(void);

/* What reached `sceAudioOutOutput`: buffers, the bytes they covered, how many carried anything but
 * silence, and the loudest sample seen. The test suite uses it to pin the contract that broke once -
 * the length comes from the port's granularity, not from the buffer *pointer* the call passes. */
void hle_audio_out_stats(u64* buffers, u64* bytes, u64* non_silent, s32* peak);
s64 hle_audio_out_lag_us(void);
s64 hle_audio_out_lag_max_take(void);
u64 hle_audio_out_behind(u64* run_max);
u64 hle_audio_out_underruns(void);

/* Variable (data) imports. A function import is a stub the dispatcher intercepts; a variable
 * import is a *slot* whose contents the loader fills in with the address of the library's
 * variable, and which the guest reads as data. `..._init` must be called after the image is
 * loaded and before any of it runs; `..._resolve` is called once per imported variable with the
 * slot address the image declares. See dataimports.c for what the values are and why. */
void hle_data_imports_init(u8* memory);
u32 hle_data_import_resolve(u32 slot_address, const char* library, const char* name);
/* Rewrite the literals in the loaded image that name `slot` to point at `value`: the loader's
 * variable relocation. Returns how many were rewritten. */
u32 hle_data_import_patch_literals(u32 low, u32 high, u32 slot, u32 value);
void hle_data_imports_report(FILE* out);

/* The guest's own link register for the import call currently being answered.
 *
 * "Which guest function asked for this?" is the first question about any HLE call whose arguments
 * are zero - a NULL shader id, a NULL path, a NULL program - because the answer is either "nothing
 * wrote that field" or "something cleared it", and those are different bugs in different places.
 * Set once per dispatch in main.c, so no wrapper has to carry it. */
u32 hle_caller_lr(void);
/* Called by the dispatcher with the guest's link register before each import implementation. */
void hle_note_caller_lr(u32 lr);

/* Re-read `W2048_RAND_SEED`/`W2048_TRACE_RAND` and put `srand`/`rand` back to their initial state.
 * The generator's configuration is read once per process, so a test that varies the environment
 * calls this between cases; nothing in a run calls it. */
void hle_rand_state_reset(void);

u64 hle_get_ctrl_reads(void);

#endif
