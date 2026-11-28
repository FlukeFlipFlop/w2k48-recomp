// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

/* In-engine function profiler for W2048_FN_DISPATCH=1.
 *
 * Provides low-overhead statistical CPU time sampling (SIGPROF at 1 kHz) and function
 * dispatch boundary tracking without disabling the 6.7x faster function dispatcher.
 */
#ifndef PROFILER_H
#define PROFILER_H

#include <stdio.h>
#include "guest.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Initialize the profiler if W2048_PROFILE_FN is set.
 * Returns 1 if active, 0 if disabled. */
int profiler_init(const char* functions_csv_path);

/* Returns 1 if profiler is actively running. */
int profiler_is_active(void);

/* Record a chain execution entered at `location` that ran `blocks`. */
void profiler_record_dispatch(u64 location, u64 blocks);

/* Reset all accumulated samples and chain tallies. */
void profiler_reset(void);

/* Update race active state (used by W2048_PROFILE_RACE_ONLY=1 to isolate race gameplay). */
void profiler_set_race_active(int active);
/* The calling thread is a host thread (the async submit thread): a SIGPROF sample that lands on it counts as host time. */
void profiler_mark_host_thread(void);

/* Print the profile report to `out` (and work/profile-fn.txt). */
void profiler_report(FILE* out);

/* Stop the timer and clean up. */
void profiler_shutdown(void);

#ifdef __cplusplus
}
#endif

#endif /* PROFILER_H */

