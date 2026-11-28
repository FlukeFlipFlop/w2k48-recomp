// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

/* src/runtime/profiler.c - In-engine function profiler for W2048_FN_DISPATCH=1
 *
 * Implements low-overhead statistical CPU time sampling (SIGPROF) and function
 * dispatch tracking, allowing accurate hotspot attribution during live gameplay.
 */

#include "paths.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <sys/time.h>
#include <unistd.h>

#include "profiler.h"
#include "thread.h"

#define MAX_FUNCTIONS 65536

typedef struct {
    u32 entry;
    u32 size;
    char name[32];
    char category[32];
    char source_hint[48];
    u64 samples;
    u64 dispatch_calls;
    u64 dispatch_blocks;
} ProfileFn;

static ProfileFn* g_funcs = NULL;
static u32 g_func_count = 0;
static int g_active = 0;
static u32 g_top_rows = 30;
static int g_race_only = 0;
static volatile int g_race_active = 0;
static int g_race_started = 0;

static volatile u64 g_total_samples = 0;
static volatile u64 g_guest_samples = 0;
static volatile u64 g_host_samples = 0;
static volatile u64 g_unknown_samples = 0;

static int find_function(u32 pc) {
    if (g_func_count == 0 || g_funcs == NULL) return -1;
    if (pc < g_funcs[0].entry || pc >= 0x82000000u) return -1;

    int low = 0, high = (int)g_func_count - 1;
    int best = -1;
    while (low <= high) {
        int mid = low + (high - low) / 2;
        if (g_funcs[mid].entry <= pc) {
            best = mid;
            low = mid + 1;
        } else {
            high = mid - 1;
        }
    }
    if (best >= 0) {
        u32 sz = g_funcs[best].size;
        if (sz == 0) sz = 4;
        if (pc < g_funcs[best].entry + sz) {
            return best;
        }
    }
    return -1;
}

static __thread int t_host_thread;
void profiler_mark_host_thread(void) { t_host_thread = 1; }

static void sigprof_handler(int sig, siginfo_t* info, void* ucontext) {
    (void)sig; (void)info; (void)ucontext;
    if (g_race_only && !g_race_active) {
        return;
    }
    GuestThread* const thread = guest_thread_current();
    if (!t_host_thread && thread != NULL && !thread->in_hle) {
        u32 pc = thread->ctx.r[15];
        int idx = find_function(pc);
        if (idx >= 0) {
            __atomic_fetch_add(&g_funcs[idx].samples, 1, __ATOMIC_RELAXED);
        } else {
            __atomic_fetch_add(&g_unknown_samples, 1, __ATOMIC_RELAXED);
        }
        __atomic_fetch_add(&g_guest_samples, 1, __ATOMIC_RELAXED);
    } else {
        __atomic_fetch_add(&g_host_samples, 1, __ATOMIC_RELAXED);
    }
    __atomic_fetch_add(&g_total_samples, 1, __ATOMIC_RELAXED);
}

static void load_functions_csv(const char* path) {
    if (path == NULL) {
        path = "data/callgraph/functions.csv";
    }
    FILE* f = fopen(path, "r");
    if (f == NULL) {
        fprintf(stderr, "profiler: warning: cannot open %s; function names unavailable\n", path);
        return;
    }

    g_funcs = (ProfileFn*)calloc(MAX_FUNCTIONS, sizeof(ProfileFn));
    if (g_funcs == NULL) {
        fclose(f);
        return;
    }

    char line[512];
    /* Columns are found by their header names (entry_addr, name, size, and the optional category and
     * source_hint, which the public tree does not ship: they are notes, kept apart from this inventory),
     * so adding or dropping a column does not shift the others. Fields are split on every comma, empty
     * ones included. */
    int at_entry = -1, at_name = -1, at_size = -1, at_category = -1, at_hint = -1;
    if (!fgets(line, sizeof(line), f)) {
        fclose(f);
        return;
    }
    {
        char* rest = line;
        char* field;
        int col = 0;
        line[strcspn(line, "\r\n")] = 0;
        while ((field = strsep(&rest, ",")) != NULL) {
            if (strcmp(field, "entry_addr") == 0) at_entry = col;
            else if (strcmp(field, "name") == 0) at_name = col;
            else if (strcmp(field, "size") == 0) at_size = col;
            else if (strcmp(field, "category") == 0) at_category = col;
            else if (strcmp(field, "source_hint") == 0) at_hint = col;
            col++;
        }
    }
    if (at_entry < 0 || at_name < 0 || at_size < 0) {
        fprintf(stderr, "profiler: warning: %s has no entry_addr/name/size columns; function names unavailable\n", path);
        fclose(f);
        return;
    }

    u32 count = 0;
    while (fgets(line, sizeof(line), f) && count < MAX_FUNCTIONS) {
        const char* fields[32] = {0};
        char* rest = line;
        char* field;
        int col = 0;
        line[strcspn(line, "\r\n")] = 0;
        while (col < 32 && (field = strsep(&rest, ",")) != NULL) {
            fields[col++] = field;
        }
        if (at_entry >= col || at_name >= col || at_size >= col) continue;

        g_funcs[count].entry = (u32)strtoul(fields[at_entry], NULL, 16);
        g_funcs[count].size = (u32)strtoul(fields[at_size], NULL, 10);
        strncpy(g_funcs[count].name, fields[at_name], sizeof(g_funcs[count].name) - 1);
        if (at_category >= 0 && at_category < col) {
            strncpy(g_funcs[count].category, fields[at_category], sizeof(g_funcs[count].category) - 1);
        }
        if (at_hint >= 0 && at_hint < col) {
            strncpy(g_funcs[count].source_hint, fields[at_hint], sizeof(g_funcs[count].source_hint) - 1);
        }
        count++;
    }
    fclose(f);
    g_func_count = count;
}

int profiler_init(const char* functions_csv_path) {
    const char* const env = getenv("W2048_PROFILE_FN");
    if (env == NULL || env[0] == '\0' || env[0] == '0') {
        return 0;
    }
    u32 rows = (u32)strtoul(env, NULL, 10);
    if (rows > 1) {
        g_top_rows = (rows > 200) ? 200 : rows;
    } else {
        g_top_rows = 30;
    }

    load_functions_csv(functions_csv_path);

    /* Install SIGPROF timer at 1 kHz (1000 microseconds) */
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = sigprof_handler;
    sa.sa_flags = SA_SIGINFO | SA_RESTART;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGPROF, &sa, NULL) != 0) {
        fprintf(stderr, "profiler: failed to install SIGPROF handler\n");
        return 0;
    }

    struct itimerval it;
    it.it_interval.tv_sec = 0;
    it.it_interval.tv_usec = 1000; /* 1000 Hz sampling */
    it.it_value.tv_sec = 0;
    it.it_value.tv_usec = 1000;
    if (setitimer(ITIMER_PROF, &it, NULL) != 0) {
        fprintf(stderr, "profiler: failed to start ITIMER_PROF\n");
        return 0;
    }

    if (getenv("W2048_PROFILE_RACE_ONLY") != NULL) {
        g_race_only = 1;
        fprintf(stderr, "profiler: race-only mode active (will isolate samples during active race)\n");
    }

    g_active = 1;
    fprintf(stderr, "profiler: active (1 kHz SIGPROF sampling, %u functions indexed)\n", g_func_count);
    return 1;
}

int profiler_is_active(void) {
    return g_active;
}

void profiler_reset(void) {
    if (g_funcs == NULL) return;
    for (u32 i = 0; i < g_func_count; i++) {
        g_funcs[i].samples = 0;
        g_funcs[i].dispatch_calls = 0;
        g_funcs[i].dispatch_blocks = 0;
    }
    g_total_samples = 0;
    g_guest_samples = 0;
    g_host_samples = 0;
    g_unknown_samples = 0;
}

void profiler_set_race_active(int active) {
    if (!g_active) return;
    if (g_race_only) {
        if (active && !g_race_started) {
            fprintf(stderr, "profiler: race started, resetting sample counters to isolate race hotspots\n");
            profiler_reset();
            g_race_started = 1;
        } else if (!active && g_race_started) {
            fprintf(stderr, "profiler: race ended\n");
        }
    }
    g_race_active = active;
}

void profiler_record_dispatch(u64 location, u64 blocks) {
    if (!g_active || g_func_count == 0) return;
    if (g_race_only && !g_race_active) return;
    u32 pc = (u32)(location & 0xFFFFFFFFu);
    int idx = find_function(pc);
    if (idx >= 0) {
        g_funcs[idx].dispatch_calls++;
        g_funcs[idx].dispatch_blocks += blocks;
    }
}

static int compare_samples(const void* a, const void* b) {
    const ProfileFn* fa = *(const ProfileFn**)a;
    const ProfileFn* fb = *(const ProfileFn**)b;
    if (fb->samples != fa->samples) {
        return (fb->samples > fa->samples) ? 1 : -1;
    }
    return 0;
}

static int compare_blocks(const void* a, const void* b) {
    const ProfileFn* fa = *(const ProfileFn**)a;
    const ProfileFn* fb = *(const ProfileFn**)b;
    if (fb->dispatch_blocks != fa->dispatch_blocks) {
        return (fb->dispatch_blocks > fa->dispatch_blocks) ? 1 : -1;
    }
    return 0;
}

static void print_report_internal(FILE* out) {
    if (!g_active || g_funcs == NULL || g_func_count == 0) return;

    u64 total = g_total_samples;
    u64 guest = g_guest_samples;
    u64 host = g_host_samples;
    u64 unknown = g_unknown_samples;

    fprintf(out, "\n================================================================================\n");
    fprintf(out, "          W2048 FUNCTION-LEVEL PROFILE REPORT (W2048_PROFILE_FN)\n");
    fprintf(out, "================================================================================\n");
    fprintf(out, "Total Samples: %llu (~%.2f CPU-seconds @ 1 kHz)\n",
            (unsigned long long)total, (double)total / 1000.0);
    fprintf(out, "  Guest CPU Execution  : %llu (%5.2f%%)\n",
            (unsigned long long)guest, total ? (100.0 * (double)guest / (double)total) : 0.0);
    fprintf(out, "  Host/Renderer/Driver : %llu (%5.2f%%)\n",
            (unsigned long long)host, total ? (100.0 * (double)host / (double)total) : 0.0);
    if (unknown > 0) {
        fprintf(out, "  Unattributed Guest   : %llu (%5.2f%%)\n",
                (unsigned long long)unknown, total ? (100.0 * (double)unknown / (double)total) : 0.0);
    }
    fprintf(out, "--------------------------------------------------------------------------------\n");
    fprintf(out, "Top %u Functions by CPU Time (Statistical SIGPROF Sampling):\n", g_top_rows);
    fprintf(out, "Rank   Function     Samples   %%CPU   Category / Hint\n");
    fprintf(out, "----  ------------  -------  ------  -----------------------------------------\n");

    const ProfileFn** sorted = (const ProfileFn**)malloc(g_func_count * sizeof(ProfileFn*));
    if (sorted == NULL) return;
    for (u32 i = 0; i < g_func_count; i++) {
        sorted[i] = &g_funcs[i];
    }
    qsort(sorted, g_func_count, sizeof(ProfileFn*), compare_samples);

    for (u32 i = 0; i < g_top_rows && i < g_func_count; i++) {
        const ProfileFn* fn = sorted[i];
        if (fn->samples == 0) break;
        double pct = total ? (100.0 * (double)fn->samples / (double)total) : 0.0;
        char hint[64] = {0};
        if (fn->category[0] || fn->source_hint[0]) {
            snprintf(hint, sizeof(hint), "%s%s%s",
                     fn->category,
                     (fn->category[0] && fn->source_hint[0]) ? " / " : "",
                     fn->source_hint);
        }
        fprintf(out, "%3u   0x%08x  %7llu  %5.2f%%  %-14s %s\n",
                i + 1, fn->entry, (unsigned long long)fn->samples, pct, fn->name, hint);
    }

    fprintf(out, "--------------------------------------------------------------------------------\n");
    fprintf(out, "Top %u Functions by Dispatch Chains (Blocks Executed in Chained Calls):\n", g_top_rows);
    fprintf(out, "Rank   Function        Chains        Blocks   Category / Hint\n");
    fprintf(out, "----  ------------  ---------  ------------  -----------------------------------\n");

    qsort(sorted, g_func_count, sizeof(ProfileFn*), compare_blocks);
    for (u32 i = 0; i < g_top_rows && i < g_func_count; i++) {
        const ProfileFn* fn = sorted[i];
        if (fn->dispatch_blocks == 0) break;
        char hint[64] = {0};
        if (fn->category[0] || fn->source_hint[0]) {
            snprintf(hint, sizeof(hint), "%s%s%s",
                     fn->category,
                     (fn->category[0] && fn->source_hint[0]) ? " / " : "",
                     fn->source_hint);
        }
        fprintf(out, "%3u   0x%08x  %9llu  %12llu  %-14s %s\n",
                i + 1, fn->entry, (unsigned long long)fn->dispatch_calls,
                (unsigned long long)fn->dispatch_blocks, fn->name, hint);
    }
    fprintf(out, "================================================================================\n\n");
    free(sorted);
}

void profiler_report(FILE* out) {
    if (!g_active) return;
    print_report_internal(out);

    /* Also write to work/profile-fn.txt */
    FILE* file_out = fopen(w2048_log_path("profile-fn.txt"), "w");
    if (file_out != NULL) {
        print_report_internal(file_out);
        fclose(file_out);
        fprintf(stderr, "profiler: report written to work/profile-fn.txt\n");
    }
}

void profiler_shutdown(void) {
    if (!g_active) return;
    struct itimerval it;
    memset(&it, 0, sizeof(it));
    setitimer(ITIMER_PROF, &it, NULL);
    g_active = 0;
}

