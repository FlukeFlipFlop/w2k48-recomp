// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

/* FIOS2: see fios.h for the model. */
#include "fios.h"
#include "paths.h"
#include "thread.h"
#include "gxm_capture.h"
#include "gxm_live.h"
#include "hle.h"

#include <dirent.h>
#include <pthread.h>
#include <sys/stat.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#include "memory.h"

#define FIOS_MAX_FILES 64
#define FIOS_MAX_OPS 128
#define FIOS_PATH_MAX 512
#define FIOS_MOUNTS_MAX 8
#define FIOS_MISSES_MAX 24

typedef struct {
    int used;
    s32 handle;
    FILE* file;
    u64 size;
    char path[FIOS_PATH_MAX];
    /* A read runs outside the BKL (D71 part 0: a host read held it for the read's duration): `busy` counts readers
     * between their two BKL sections, `closing` is a close that arrived meanwhile (the last reader closes). */
    int busy;
    int closing;
} FiosFile;
/* Per slot: serialises the host stream's seek+read pair (a read, a seek or a write on one handle). Order:
 * the BKL first, then this; a reader never takes the BKL while holding it. */
static pthread_mutex_t file_mu[FIOS_MAX_FILES];
static pthread_once_t file_mu_once = PTHREAD_ONCE_INIT;
static void file_mu_init(void) {
    for (int i = 0; i < FIOS_MAX_FILES; i++) pthread_mutex_init(&file_mu[i], NULL);
}
#define FILE_MU(file) (&file_mu[(file) - files])

typedef struct {
    int used;
    s32 handle;
    s64 actual;
    s64 requested;
    s32 error;
} FiosOp;

static u8* memory;

static FiosFile files[FIOS_MAX_FILES];
static FiosOp ops[FIOS_MAX_OPS];
static char assets_root[FIOS_PATH_MAX];
static char savedata_root[FIOS_PATH_MAX];

/* One-time copy of "<assets>/../savedata" (the pre-2026-11-25 checkout location) to the per-user save
 * directory, when the new one does not exist yet. Copies, never moves: the old directory stays. */
static int copy_tree(const char* from, const char* to) {
    struct stat st;
    if (stat(from, &st) != 0) return -1;
    if (S_ISDIR(st.st_mode)) {
        if (mkdir(to, 0777) != 0 && errno != EEXIST) return -1;
        DIR* d = opendir(from);
        if (d == NULL) return -1;
        struct dirent* e;
        int rc = 0;
        while ((e = readdir(d)) != NULL) {
            if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
            char a[FIOS_PATH_MAX], b[FIOS_PATH_MAX];
            if (snprintf(a, sizeof a, "%s/%s", from, e->d_name) >= (int)sizeof a ||
                snprintf(b, sizeof b, "%s/%s", to, e->d_name) >= (int)sizeof b) { rc = -1; continue; }
            if (copy_tree(a, b) != 0) rc = -1;
        }
        closedir(d);
        return rc;
    }
    if (!S_ISREG(st.st_mode)) return 0;
    FILE* in = fopen(from, "rb");
    if (in == NULL) return -1;
    FILE* out = fopen(to, "wb");
    if (out == NULL) { fclose(in); return -1; }
    char buf[65536];
    size_t n;
    int rc = 0;
    while ((n = fread(buf, 1, sizeof buf, in)) > 0) {
        if (fwrite(buf, 1, n, out) != n) { rc = -1; break; }
    }
    if (ferror(in)) rc = -1;
    fclose(in);
    if (fclose(out) != 0) rc = -1;
    return rc;
}

static void make_parents(const char* path) {
    char tmp[FIOS_PATH_MAX];
    snprintf(tmp, sizeof tmp, "%s", path);
    for (char* p = tmp + 1; *p; p++) {
        if (*p == '/') { *p = 0; mkdir(tmp, 0777); *p = '/'; }
    }
}

static void migrate_old_savedata(const char* assets, const char* target) {
    struct stat st;
    char old[FIOS_PATH_MAX];
    if (snprintf(old, sizeof old, "%s/../savedata", assets) >= (int)sizeof old) return;
    if (stat(target, &st) == 0) return;                          /* the new place exists: nothing to do */
    if (stat(old, &st) != 0 || !S_ISDIR(st.st_mode)) return;     /* no old saves */
    make_parents(target);
    if (copy_tree(old, target) == 0) {
        fprintf(stderr, "[fios] save data copied from %s to %s (the old directory is kept)\n", old, target);
    } else {
        fprintf(stderr, "[fios] warning: copying save data from %s to %s failed partway: %s\n", old, target,
                strerror(errno));
    }
}
static char mounts[FIOS_MOUNTS_MAX][FIOS_PATH_MAX];
static int mount_count;
static s32 next_handle = 1;
static int opened_writable;
static u32 opens;
static u32 opens_failed;
static u32 reads;
static u32 bytes_read;
static u32 writes;
static u32 bytes_written;
/* Paths the game asked for and did not get, with how many times it asked. The list is the answer
 * to "what does it want"; the count is the answer to "what is it doing instead of working" - one
 * run spent 957,521 opens on 24 paths it was never going to get. */
typedef struct {
    char path[FIOS_PATH_MAX];
    u32 attempts;
} FiosMiss;

static FiosMiss misses[FIOS_MISSES_MAX];
static int miss_count;
/* The table above holds the first few distinct paths, and a game that asks for thousands of
 * them fills it early - so the run also remembers the path it is asking for *right now* and how
 * many times in a row it has failed, which is what a retry loop looks like. */
static char miss_streak_path[FIOS_PATH_MAX];
static u32 miss_streak;
static u32 miss_streak_best;
static char miss_streak_best_path[FIOS_PATH_MAX];

void fios_init(u8* guest_memory, const char* root) {
    memory = guest_memory;
    memset(files, 0, sizeof files);
    memset(ops, 0, sizeof ops);
    mount_count = 0;
    miss_count = 0;
    next_handle = 1;
    opened_writable = 0;
    opens = opens_failed = reads = bytes_read = writes = bytes_written = 0;
    assets_root[0] = '\0';
    savedata_root[0] = '\0';
    if (root == NULL) {
        return;
    }
    snprintf(assets_root, sizeof assets_root, "%s", root);
    /* Save data is the game's own, so it lives in a directory beside the assets rather than in
     * them (writing into the asset tree would make a run non-repeatable).
     *
     * `W2048_SAVEDATA_DIR` (`--savedata <path>`) replaces that with any directory - the point of it
     * is to hand the run a save that already exists, and the one that exists on this machine is
     * Vita3K's `ux0/user/00/savedata/PCSA00015`, whose layout is the same two files this runtime
     * writes (`SlotParam_0.bin` and `-AUTO-/DATA.BIN`). An absolute path is used as given; a
     * relative one is relative to the working directory, not to the assets. */
    const char* const override = getenv("W2048_SAVEDATA_DIR");
    if (override != NULL && override[0] != '\0') {
        snprintf(savedata_root, sizeof savedata_root, "%s", override);
    } else if (w2048_savedata_dir() != NULL) {
        /* The per-user data directory, whatever --assets says (paths.c). A checkout that still has saves in
         * the old place beside the assets gets them COPIED once (never moved) when the new place is absent. */
        snprintf(savedata_root, sizeof savedata_root, "%s", w2048_savedata_dir());
        migrate_old_savedata(root, savedata_root);
    } else {
        snprintf(savedata_root, sizeof savedata_root, "%s/../savedata", root);
    }
}

int fios_enabled(void) { return assets_root[0] != '\0'; }

/* A run's file requests are only useful if what the guest actually handed over is visible: a
 * path that is in the wrong encoding, or built wrongly by the guest, cannot be told apart from
 * one that is simply missing. W2048_TRACE_FIOS=1 prints the bytes. */
static void trace_path(const char* label, const char* path) {
    static int enabled = -1;
    if (enabled < 0) {
        enabled = getenv("W2048_TRACE_FIOS") != NULL;
    }
    if (!enabled || path == NULL) {
        return;
    }
    fprintf(stderr, "fios %s: \"", label);
    for (int index = 0; path[index] != 0 && index < 64; index++) {
        const unsigned char byte = (unsigned char)path[index];
        fputc(byte >= 32 && byte < 127 ? byte : '?', stderr);
    }
    fprintf(stderr, "at 0x%08x\n", (u32)((const u8*)path - memory));
    fprintf(stderr, "      bytes: ");
    for (int index = 0; index < 48; index++) {
        fprintf(stderr, "%02x ", (unsigned char)path[index]);
    }
    fprintf(stderr, "\n");
}

/* Three failures are worth saying out loud while they happen, because the run summary can only
 * report them after the fact and the *reason* is in the bytes:
 *
 *   - a request that cannot be a file name at all (a control byte, or `<`/`>`, usually means the
 *     guest handed over raw document text or an uninitialised buffer rather than a path);
 *   - a request with a `(null)` component, which is libc printing a NULL `%s`: the guest built the
 *     path from a pointer it did not have, and every such request is an upstream state bug wearing
 *     a missing-file costume (ANOM-038: `Data/XML/TrackProfiles/(null)_Profile.xml`, where the race
 *     descriptor was never set). Naming it here puts the report at the producer instead of at the
 *     loader's fallback, and the fallback usually hides it;
 *   - a request repeated often enough to be a stall: a state machine polling for a file it can
 *     never get (ANOM-033 was 52,397 requests of the same 66 bytes of XML, and nothing in the run
 *     said so until the end).
 *
 * All print once per distinct path, name the guest address the string came from, and change
 * nothing. */
static void note_name_shape(const char* path) {
    static char reported[FIOS_PATH_MAX];
    if (path == NULL || path[0] == 0 || strcmp(path, reported) == 0) {
        return;
    }
    int suspicious = 0;
    for (int index = 0; path[index] != 0 && index < FIOS_PATH_MAX; index++) {
        const unsigned char byte = (unsigned char)path[index];
        if (byte < 0x20u || byte == '<' || byte == '>') {
            suspicious = 1;
            break;
        }
    }
    if (!suspicious && strstr(path, "(null)") == NULL) {
        return;
    }
    if (suspicious) {
        fprintf(stderr, "fios: this is not a file name: \"");
    } else {
        fprintf(stderr, "fios: a path built from a NULL %%s (the guest formatted a pointer it does "
                        "not have): \"");
    }
    for (int index = 0; path[index] != 0 && index < 48; index++) {
        const unsigned char byte = (unsigned char)path[index];
        fputc(byte >= 32 && byte < 127 ? byte : '.', stderr);
    }
    snprintf(reported, sizeof reported, "%s", path);
    fprintf(stderr, "\" at 0x%08x, bytes:", (u32)((const u8*)path - memory));
    for (int index = 0; index < 32; index++) {
        fprintf(stderr, " %02x", (unsigned char)path[index]);
    }
    fprintf(stderr, "\n");
}

#define FIOS_STALL_STREAK 1000u

/* `W2048_TRACE_RACE=1`: one line per distinct track profile the engine opens, naming the selection
 * it is actually starting - which is the cheapest way to check that a traced button-press run
 * reached the intended race, and to abandon it immediately when it did not. The guest's own
 * `GameStateReport` (`FUN_81000f40`) names the same things plus the ships, but only if that function
 * runs; this line is produced by the loader and so cannot be silent.
 *
 * What it reads is the state the engine itself will consume, all documented in ANOM-038/043:
 * globals are at 0x8153fc40, so the mode id is globals+0xe4 (0x8153fd24) and the race descriptor is
 * `*(globals+0x1c0)` (0x8153fe00); the descriptor's +0x74 is the track name (the one the profile
 * path is built from), +0x1c4 the race name, +0x1d9 the reversed flag; the mode object's name is
 * inline at +0xc4. A NULL descriptor is the ANOM-038 failure and is reported as `[NO TRACK]`, which
 * is the signal to give up rather than read the picture. */
static void race_guest_string(u32 address, char* out, size_t cap, const char* fallback) {
    size_t used = 0;
    if (address < 0x81000000u || address >= 0x8A000000u) {
        snprintf(out, cap, "%s", fallback);
        return;
    }
    for (size_t index = 0; index < cap - 1; index++) {
        const unsigned char byte = memory[address + (u32)index];
        if (byte == 0) {
            break;
        }
        out[used++] = (byte >= 32 && byte < 127) ? (char)byte : '?';
    }
    out[used] = 0;
    if (used == 0) {
        snprintf(out, cap, "%s", fallback);
    }
}

static char fios_recent_opens[FIOS_NAV_RECENT_MAX][FIOS_NAV_STR_MAX];
static int fios_recent_head = 0;
static int fios_recent_total = 0;

static void fios_record_recent_open(const char* path) {
    if (path == NULL || path[0] == '\0') {
        return;
    }
    if (fios_recent_total > 0) {
        int prev = (fios_recent_head + FIOS_NAV_RECENT_MAX - 1) % FIOS_NAV_RECENT_MAX;
        if (strcmp(fios_recent_opens[prev], path) == 0) {
            return;
        }
    }
    snprintf(fios_recent_opens[fios_recent_head], FIOS_NAV_STR_MAX, "%s", path);
    fios_recent_head = (fios_recent_head + 1) % FIOS_NAV_RECENT_MAX;
    if (fios_recent_total < FIOS_NAV_RECENT_MAX) {
        fios_recent_total++;
    }
}

void fios_get_nav_state(FiosNavState* state) {
    GUEST_BKL_SCOPE;
    if (state == NULL) {
        return;
    }
    memset(state, 0, sizeof(*state));
    if (memory == NULL) {
        return;
    }
    const u32 mode_id = *(const u32*)(memory + 0x8153fd24u);
    const u32 mode_object = *(const u32*)(memory + 0x81965b58u);
    const u32 descriptor = *(const u32*)(memory + 0x8153fe00u);

    state->mode_id = mode_id;
    race_guest_string(mode_object + 0xc4u, state->mode_name, sizeof state->mode_name, "<none>");
    if (descriptor >= 0x81000000u && descriptor < 0x8A000000u) {
        const u32 name_pointer = *(const u32*)(memory + descriptor + 0x74u);
        race_guest_string(name_pointer, state->track_name, sizeof state->track_name, "<unset>");
        race_guest_string(descriptor + 0x1c4u, state->race_name, sizeof state->race_name, "<unset>");
        state->reversed = (int)(unsigned char)memory[descriptor + 0x1d9u];
        state->race_active = (mode_id != 0);
    } else {
        snprintf(state->track_name, sizeof state->track_name, "%s", "<unset>");
        snprintf(state->race_name, sizeof state->race_name, "%s", "<unset>");
        state->reversed = 0;
        state->race_active = (mode_id != 0);
    }

    state->recent_count = fios_recent_total;
    int start_idx = (fios_recent_total < FIOS_NAV_RECENT_MAX) ? 0 : fios_recent_head;
    for (int i = 0; i < fios_recent_total; i++) {
        int idx = (start_idx + i) % FIOS_NAV_RECENT_MAX;
        snprintf(state->recent_opens[i], FIOS_NAV_STR_MAX, "%s", fios_recent_opens[idx]);
    }
}

static void note_race_start(const char* path) {
    /* The capture trigger runs whether or not the banner is being traced: it is a capture decision,
     * not a diagnostic, and `W2048_CAPTURE_ON_RACE` is what asks for it. */
    if (path != NULL && strstr(path, "TrackProfiles") != NULL) {
        gxm_capture_note_race_start();
        gxm_live_note_race_start();
    }
    static int enabled = -1;
    static char reported[FIOS_PATH_MAX];
    if (enabled < 0) {
        const char* const env = getenv("W2048_TRACE_RACE");
        enabled = (env != NULL && env[0] != '\0' && env[0] != '0');
    }
    if (!enabled || path == NULL || strstr(path, "TrackProfiles") == NULL) {
        return;
    }
    if (strcmp(path, reported) == 0) {
        return;
    }
    snprintf(reported, sizeof reported, "%s", path);

    const u32 mode_id = *(const u32*)(memory + 0x8153fd24u);
    const u32 mode_object = *(const u32*)(memory + 0x81965b58u);
    const u32 descriptor = *(const u32*)(memory + 0x8153fe00u);
    char mode_name[64];
    char race_name[48];
    char track_name[64];
    race_guest_string(mode_object + 0xc4u, mode_name, sizeof mode_name, "<none>");
    if (descriptor >= 0x81000000u && descriptor < 0x8A000000u) {
        const u32 name_pointer = *(const u32*)(memory + descriptor + 0x74u);
        race_guest_string(name_pointer, track_name, sizeof track_name, "<unset>");
        race_guest_string(descriptor + 0x1c4u, race_name, sizeof race_name, "<unset>");
    } else {
        snprintf(track_name, sizeof track_name, "%s", "<unset>");
        snprintf(race_name, sizeof race_name, "%s", "<unset>");
    }
    const int have_track = descriptor >= 0x81000000u && descriptor < 0x8A000000u;
    if (strstr(path, "Default_Profile") == NULL) {   /* W2048_TRACE_LOADCENSUS: one snapshot per track load */
        static int load_index;
        extern void hle_load_census(int load) __attribute__((weak));   /* absent in the unit-test link */
        extern void gxm_load_census(int load) __attribute__((weak));
        load_index++;
        static int census_on = -1;
        if (census_on < 0) { const char* e = getenv("W2048_TRACE_LOADCENSUS"); census_on = (e && e[0] && e[0] != '0'); }
        if (census_on) {
            fprintf(stderr, "[loadcensus] load=%d frame=%u begin heap_used=%u heap_blocks=%u\n", load_index, (unsigned)hle_display_count(), heap_used(), heap_block_count());
            if (hle_load_census) hle_load_census(load_index);
            if (gxm_load_census) gxm_load_census(load_index);
        }
    }
    fprintf(stderr,
            "race: profile=\"%s\" mode=0x%08x \"%s\" race=\"%s\" track=\"%s\" reversed=%u %s\n",
            path, mode_id, mode_name, race_name, track_name,
            have_track ? (unsigned)memory[descriptor + 0x1d9u] : 0u,
            have_track ? "[ok]" : "[NO TRACK]");
    fflush(stderr);
}

static void note_miss(const char* path) {
    if (strcmp(path, miss_streak_path) == 0) {
        miss_streak++;
        if (miss_streak == FIOS_STALL_STREAK) {
            fprintf(stderr, "fios: stalled: %u requests in a row for \"", miss_streak);
            for (int index = 0; path[index] != 0 && index < 48; index++) {
                const unsigned char byte = (unsigned char)path[index];
                fputc(byte >= 32 && byte < 127 ? byte : '.', stderr);
            }
            fprintf(stderr, "\" at 0x%08x - a state machine is polling for a file it cannot get\n",
                    (u32)((const u8*)path - memory));
        }
    } else {
        snprintf(miss_streak_path, sizeof miss_streak_path, "%s", path);
        miss_streak = 1;
    }
    if (miss_streak > miss_streak_best) {
        miss_streak_best = miss_streak;
        snprintf(miss_streak_best_path, sizeof miss_streak_best_path, "%s", path);
    }
    note_name_shape(path);
    for (int index = 0; index < miss_count; index++) {
        if (strcmp(misses[index].path, path) == 0) {
            misses[index].attempts++;
            return;
        }
    }
    if (miss_count < FIOS_MISSES_MAX) {
        snprintf(misses[miss_count].path, FIOS_PATH_MAX, "%s", path);
        misses[miss_count].attempts = 1;
        miss_count++;
    }
}

/* One guest path -> one host path.
 *
 * The shapes that have to work:
 *
 *   app0:data/art/...            the application's data, which is where the extracted archive's
 *                                contents live (the archive stores them under `data/`)
 *   app0:PSP2/Data/Tex/x.gxt     the same, through the archive's *mount point* and with the
 *                                case the game happens to use
 *   ux0:app/PCSA00015/...        the same, addressed absolutely
 *   savedata0:SAVEDATA.BIN       the game's save data, which is writable
 *
 * Two of those deserve their own note, because they are console behaviour rather than path
 * trivia. First, a *mount point*: the game mounts `app0:PSP2/data.psarc` at `app0:PSP2/`, after
 * which a path under that prefix names a file *inside the archive*. The extracted tree already
 * holds the archive's contents, so the mount prefix is dropped and what remains is looked up
 * directly. Second, the console's filesystems are case-insensitive (they are FAT-based), which
 * is why the game asks for `Data/Tex/x.gxt` while the archive stores `data/Tex/x.gxt`. Both
 * spellings have to work, so the host lookup walks the path one component at a time and matches
 * each one without regard to case.
 *
 * Anything with a `..` in it is refused outright: the result of this function is joined to a
 * host directory, and a guest that could walk out of it could read the machine's files. */

static void strip_mount_prefix(const char** path) {
    for (int index = 0; index < mount_count; index++) {
        const char* mounted = mounts[index];
        const size_t length = strlen(mounted);
        if (length != 0 && strncmp(*path, mounted, length) == 0) {
            *path += length;
            while (**path == '/' || **path == '\\') {
                (*path)++;
            }
            return;
        }
    }
}

static int resolve(const char* guest_path, char* out, size_t out_size, int* writable) {
    if (guest_path == NULL) {
        return 0;
    }
    *writable = 0;
    const char* path = guest_path;

    /* A device prefix. `ux0:app/PCSA00015/` keeps its own directory, which the asset root
     * stands in for, so everything up to the last of those components is dropped. */
    const char* colon = strchr(path, ':');
    if (colon != NULL) {
        char device[16];
        const size_t length = (size_t)(colon - path);
        if (length >= sizeof device) {
            return 0;
        }
        memcpy(device, path, length);
        device[length] = '\0';
        path = colon + 1;
        if (strncmp(device, "savedata", 8) == 0) {
            *writable = 1;
        }
    }
    while (*path == '/' || *path == '\\') {
        path++;
    }
    if (strncasecmp(path, "app", 3) == 0 && (path[3] == '/' || path[3] == '\\')) {
        const char* slash = strchr(path + 4, '/');
        const char* backslash = strchr(path + 4, '\\');
        if (backslash != NULL && (slash == NULL || backslash < slash)) {
            slash = backslash;
        }
        path = (slash != NULL) ? slash + 1 : "";
    }
    /* Save data keeps its own directory, and its names are not archive members. */
    if (*writable) {
        strip_mount_prefix(&path);
        if (strstr(path, "..") != NULL) {
            return 0;
        }
        const int written = snprintf(out, out_size, "%s", path);
        return written > 0 && (size_t)written < out_size;
    }
    strip_mount_prefix(&path);
    if (strstr(path, "..") != NULL) {
        return 0;
    }
    /* The extracted tree's root is the archive's `data/` directory, so a path that starts with
     * it would otherwise look for a `data` directory inside the tree. Both separators count:
     * the game's own paths mix them, and the console does not care. */
    const char* relative = path;
    if (strncasecmp(relative, "data", 4) == 0 &&
        (relative[4] == '/' || relative[4] == '\\')) {
        relative += 5;
    }

    /* A path too long for the buffer is a path this layer cannot open, which is a miss rather
     * than something to truncate into a *different* file. */
    const int written = snprintf(out, out_size, "%s", relative);
    return written > 0 && (size_t)written < out_size;
}

/* The case-insensitive walk: each component is tried as written (which is what most paths are,
 * and costs one lookup) and then matched against the directory's entries. */
static int resolve_host(const char* root, const char* relative, char* out, size_t out_size) {
    if (snprintf(out, out_size, "%s", root) >= (int)out_size) {
        return 0;
    }
    const char* at = relative;
    while (*at != 0) {
        while (*at == '/' || *at == '\\') {
            at++;
        }
        if (*at == 0) {
            break;
        }
        const char* end = at;
        while (*end != 0 && *end != '/' && *end != '\\') {
            end++;
        }
        char component[FIOS_PATH_MAX];
        const size_t length = (size_t)(end - at);
        if (length == 0 || length >= sizeof component) {
            return 0;
        }
        memcpy(component, at, length);
        component[length] = '\0';

        char candidate[FIOS_PATH_MAX];
        const int written = snprintf(candidate, sizeof candidate, "%s/%s", out, component);
        if (written <= 0 || (size_t)written >= sizeof candidate) {
            return 0;
        }
        if (access(candidate, F_OK) != 0) {
            /* Not there as written: look for the same name in another case, which is what the
             * console's own filesystem would have done. */
            char directory[FIOS_PATH_MAX];
            snprintf(directory, sizeof directory, "%s", out);
            DIR* listing = opendir(directory);
            if (listing == NULL) {
                return 0;
            }
            struct dirent* entry;
            int found = 0;
            while ((entry = readdir(listing)) != NULL) {
                if (strcasecmp(entry->d_name, component) == 0) {
                    snprintf(candidate, sizeof candidate, "%s/%s", out, entry->d_name);
                    found = 1;
                    break;
                }
            }
            closedir(listing);
            if (!found) {
                return 0;
            }
        }
        if (snprintf(out, out_size, "%s", candidate) >= (int)out_size) {
            return 0;
        }
        at = end;
    }
    return 1;
}

/* Try the path as resolved (which is the archive's own layout) and then as given. Save data
 * resolves under its own root, which is the one directory this layer is allowed to write to.
 * A directory is not a file: fopen() opens one happily on the host, and the failure would then
 * arrive later as a read error, from the guest's point of view out of nowhere. */
static int is_directory(const char* host_path) {
    struct stat info;
    if (stat(host_path, &info) != 0) {
        return 0;
    }
    return S_ISDIR(info.st_mode);
}

static FILE* open_host(const char* guest_path, const char* mode, char* resolved,
                       size_t resolved_size, int* writable) {
    char relative[FIOS_PATH_MAX];
    if (!resolve(guest_path, relative, sizeof relative, writable)) {
        return NULL;
    }
    const char* root = *writable ? savedata_root : assets_root;
    if (*writable && opened_writable == 0) {
        /* Created on first use, so a run that never saves leaves nothing behind. */
        mkdir(savedata_root, 0777);
        opened_writable = 1;
    }
    if (resolve_host(root, relative, resolved, resolved_size)) {
        FILE* file = fopen(resolved, mode);
        if (file != NULL) {
            if (is_directory(resolved)) {
                fclose(file);
                return NULL;
            }
            return file;
        }
    }
    /* The case-insensitive walk above insists that every component exists, which is right for a
     * read and wrong for a *create*: the save layer writes a file into a directory that is
     * already there and does not contain it yet. So the resolved relative path is tried as
     * written, too - only after the walk, so a differently-cased existing name still wins. */
    char candidate[FIOS_PATH_MAX];
    if (snprintf(candidate, sizeof candidate, "%s/%s", root, relative) >=
        (int)sizeof candidate) {
        return NULL;
    }
    FILE* file = fopen(candidate, mode);
    if (file != NULL) {
        if (is_directory(candidate)) {
            fclose(file);
            return NULL;
        }
        snprintf(resolved, resolved_size, "%s", candidate);
    }
    return file;
}

/* Save data is a tree the game creates as it goes (`savedata0:/MSC_PRODAT/DATA.BIN`), and a
 * console's save layer makes the slot directory when the slot is created. Nothing else here
 * creates directories, so a write into a slot would fail on the missing parent - and the caller
 * reads that failure as "the memory card is not there" (the frontend's status 0x11) and retries
 * the whole boot step. Called only when a writable path is being *created*: a read, or a write to
 * an existing file, never creates anything. */
static void ensure_savedata_parents(const char* relative) {
    if (savedata_root[0] == '\0' || relative == NULL || relative[0] == '\0') {
        return;
    }
    char path[FIOS_PATH_MAX];
    if (snprintf(path, sizeof path, "%s/%s", savedata_root, relative) >= (int)sizeof path) {
        return;
    }
    mkdir(savedata_root, 0777);
    for (size_t index = strlen(savedata_root) + 1; path[index] != '\0'; index++) {
        if (path[index] != '/' && path[index] != '\\') {
            continue;
        }
        const char separator = path[index];
        path[index] = '\0';
        mkdir(path, 0777);
        path[index] = separator;
    }
}

void fios_mount(const char* archive_path, const char* mount_point) {
    GUEST_BKL_SCOPE;
    trace_path("mount", archive_path);
    trace_path("mount point", mount_point);
    if (mount_count >= FIOS_MOUNTS_MAX || mount_point == NULL) {
        return;
    }
    /* What the lookup needs is the part of a path that names the mount: `app0:PSP2/` means
     * every path under `PSP2/` is inside the archive, so the device prefix is dropped here. */
    const char* colon = strchr(mount_point, ':');
    const char* keep = (colon != NULL) ? colon + 1 : mount_point;
    while (*keep == '/' || *keep == '\\') {
        keep++;
    }
    if (*keep == 0) {
        return;
    }
    snprintf(mounts[mount_count], FIOS_PATH_MAX, "%s", keep);
    mount_count++;
}

s32 fios_fh_open(const char* path, u32 flags) {
    GUEST_BKL_SCOPE;
    trace_path("open", path);
    fios_record_recent_open(path);
    note_race_start(path);
    /* No path is not a path. Without this an empty string resolves to the asset root itself,
     * and the host will happily fopen() a directory - so the guest would see an open succeed
     * and then every read of it fail. */
    if (path == NULL || path[0] == '\0') {
        note_miss(path != NULL ? path : "");
        opens_failed++;
        return (s32)SCE_FIOS_ERROR_BAD_PATH;
    }
    if (!fios_enabled()) {
        note_miss(path);
        opens_failed++;
        return (s32)SCE_FIOS_ERROR_BAD_PATH;
    }
    /* The open flags map onto the host's modes one for one, with the host's own rule that a
     * file opened for writing without SCE_FIOS_O_READ still has to be readable to be seeked
     * around in - which is how the engine uses it. */
    const int can_read = (flags & FIOS_O_READ) != 0 || (flags & FIOS_O_WRITE) == 0;
    const int can_write = (flags & (FIOS_O_WRITE | FIOS_O_CREAT | FIOS_O_TRUNC)) != 0;
    char mode[4] = "r";
    if (flags & FIOS_O_APPEND) {
        strcpy(mode, can_read ? "a+" : "a");
    } else if (can_write) {
        strcpy(mode, (flags & FIOS_O_TRUNC) ? (can_read ? "w+" : "w") : "r+");
    }

    char resolved[FIOS_PATH_MAX];
    int writable = 0;
    /* The host side of an open (a case-insensitive directory walk, fopen, a directory check: up to several ms) runs with the
     * BKL dropped (D71 part 0). It reads only the immutable roots and mounts and the guest's path string; every table is touched
     * after the lock is taken again. */
    const u32 held_locks = guest_lock_release_all();
    FILE* file = open_host(path, mode, resolved, sizeof resolved, &writable);
    if (file == NULL && (flags & FIOS_O_CREAT) && writable) {
        char relative[FIOS_PATH_MAX];
        int create_parents = 0;
        if (resolve(path, relative, sizeof relative, &create_parents) && create_parents) {
            ensure_savedata_parents(relative);
        }
        file = open_host(path, "w+", resolved, sizeof resolved, &writable);
    }
    guest_lock_reacquire(held_locks);
    if (file == NULL) {
        note_miss(path);
        opens_failed++;
        return (s32)SCE_FIOS_ERROR_BAD_PATH;
    }
    for (int index = 0; index < FIOS_MAX_FILES; index++) {
        if (files[index].used) {
            continue;
        }
        memset(&files[index], 0, sizeof files[index]);
        files[index].used = 1;
        files[index].handle = next_handle++;
        files[index].file = file;
        snprintf(files[index].path, FIOS_PATH_MAX, "%s", resolved);
        fseeko(file, 0, SEEK_END);
        files[index].size = (u64)ftello(file);
        fseeko(file, 0, SEEK_SET);
        opens++;
        return files[index].handle;
    }
    fclose(file);
    return (s32)SCE_FIOS_ERROR_UNIMPLEMENTED;
}

static FiosFile* find_file(s32 handle) {
    for (int index = 0; index < FIOS_MAX_FILES; index++) {
        if (files[index].used && !files[index].closing && files[index].handle == handle) {
            return &files[index];
        }
    }
    return NULL;
}

/* FIOS transfer argument tracing: the fault address alone cannot say
 * whether the guest buffer or the host pointer is wrong. */
static int trace_fios = -1;

static inline int trace_fios_enabled(void) {
    if (trace_fios < 0) {
        const char* val = getenv("W2048_TRACE_FIOS");
        trace_fios = (val != NULL && val[0] != '\0' && val[0] != '0') ? 1 : 0;
    }
    return trace_fios;
}

/* ------------------------------------------------------------------ data overrides
 *
 * `--attract-timeout <seconds>` (or `W2048_ATTRACT_TIMEOUT=<seconds>`) shortens the frontend's
 * attract-mode wait, which the game reads out of `Intro_Definition_<locale>.xml`:
 *
 *     <AttractModeController><Values timeout="60"></Values></AttractModeController>
 *
 * The value is parsed into the item at `+0xa0` by FUN_810764a2 and compared against the input
 * manager's idle time (`+0x6204`) in FUN_810763d8, so the *only* place the runtime can move it
 * without re-implementing the frontend's generic XML walk is the bytes the guest parses. That is
 * also the reason this is a data override and not an overlay: it reaches the value whichever way the
 * dispatcher runs, and the file on disk is untouched.
 *
 * The rewrite keeps the **length identical** (the number is re-formatted to the width its
 * replacement occupies, zero-padded), so no offset in the file moves and the guest parses exactly
 * the document it would have parsed. A request that does not fit the original width is refused
 * rather than padded into a different number: "999" cannot become 5 in two characters.
 *
 * What it deliberately only matches is the literal `timeout="<digits>"` in a `*_Definition*.xml`
 * read - the attribute the AttractModeController declares - so a `timeout` that means something else
 * in another file is not rewritten by accident. */
static float attract_timeout_override;
static int attract_timeout_loaded;

static int attract_timeout_seconds(void) {
    if (!attract_timeout_loaded) {
        attract_timeout_loaded = 1;
        const char* const value = getenv("W2048_ATTRACT_TIMEOUT");
        if (value != NULL && value[0] != '\0') {
            attract_timeout_override = (float)atof(value);
        }
    }
    return attract_timeout_override > 0.0f;
}

#define ATTRACT_ATTR "timeout=\""

/* Rewrites every `timeout="<digits>"` in [text, text + length) to the override, in place and without
 * changing the length. Returns how many attributes were rewritten. */
u32 fios_apply_attract_timeout(u8* text, size_t length, float seconds) {
    GUEST_BKL_SCOPE;
    const size_t key = sizeof ATTRACT_ATTR - 1;
    u32 rewritten = 0;
    for (size_t at = 0; at + key < length; at++) {
        if (memcmp(text + at, ATTRACT_ATTR, key) != 0) {
            continue;
        }
        /* An attribute name, not the tail of a longer one: `xtimeout="60"` is a different
         * attribute and must not be rewritten. */
        if (at != 0) {
            const u8 before = text[at - 1];
            const int word = (before >= 'a' && before <= 'z') || (before >= 'A' && before <= 'Z') ||
                             (before >= '0' && before <= '9') || before == '_' || before == '-';
            if (word) {
                continue;
            }
        }
        size_t digits = 0;
        while (at + key + digits < length && text[at + key + digits] >= '0' &&
               text[at + key + digits] <= '9') {
            digits++;
        }
        if (digits == 0 || at + key + digits >= length || text[at + key + digits] != '"') {
            continue;
        }
        /* The replacement has to fit the digits it replaces; zero-padding to the same width keeps
         * the document's length and is still the same number. */
        char formatted[32];
        const int written = snprintf(formatted, sizeof formatted, "%d", (int)seconds);
        if (written <= 0 || (size_t)written > digits) {
            if (trace_fios_enabled()) {
                fprintf(stderr, "fios: attract timeout %g needs %d digits, the file has %zu\n",
                        (double)seconds, written, digits);
            }
            continue;
        }
        memset(text + at + key, '0', digits - (size_t)written);
        memcpy(text + at + key + (digits - (size_t)written), formatted, (size_t)written);
        rewritten++;
        at += key + digits;
    }
    return rewritten;
}

/* 1 and the rewritten count when the guest's buffer was one this override applies to. */
static u32 attract_timeout_rewrite(const FiosFile* file, u8* text, size_t length) {
    if (!attract_timeout_seconds()) {
        return 0;
    }
    if (strstr(file->path, "_Definition") == NULL || strstr(file->path, ".xml") == NULL) {
        return 0;
    }
    const u32 rewritten = fios_apply_attract_timeout(text, length, attract_timeout_override);
    if (rewritten != 0 && trace_fios_enabled()) {
        fprintf(stderr, "fios: attract timeout %.1f s in %s (%u attribute%s)\n",
                (double)attract_timeout_override, file->path, rewritten,
                rewritten == 1 ? "" : "s");
    }
    return rewritten;
}

s64 fios_fh_read(s32 handle, u32 buffer, u64 length, s64 offset) {
    pthread_once(&file_mu_once, file_mu_init);
    /* Phase 1 (BKL): look the handle up, validate, pin it. */
    guest_bkl_lock();
    FiosFile* file = find_file(handle);
    if (file == NULL) {
        guest_bkl_unlock();
        return (s64)(s32)SCE_FIOS_ERROR_BAD_FH;
    }
    if (buffer == 0 || (u64)buffer + length > GUEST_MEMORY_SIZE) {
        guest_bkl_unlock();
        return (s64)(s32)SCE_FIOS_ERROR_BAD_PTR;
    }
    if (length == 0) {
        guest_bkl_unlock();
        return 0;
    }
    file->busy++;
    /* The caller's own hold (the HLE entry takes the BKL for the whole SceFios2 import) is dropped too, and restored in phase 3. */
    const u32 held_locks = guest_lock_release_all();

    /* Phase 2 (no BKL): the host I/O. Only this slot's stream (under its own mutex) and guest memory are touched; no
     * table state. */
    pthread_mutex_lock(FILE_MU(file));
    s64 result = -1;
    if (offset >= 0 && fseeko(file->file, (off_t)offset, SEEK_SET) != 0) {
        result = (s64)(s32)SCE_FIOS_ERROR_BAD_OFFSET;
    }
    size_t got = 0;
    if (result == -1) {
        if (trace_fios_enabled()) {
            fprintf(stderr, "fios-read: handle=%d buffer=0x%08x length=%llu size=%llu host=%p "
                            "offset=%lld path=%s\n",
                    (int)handle, buffer, (unsigned long long)length,
                    (unsigned long long)file->size, (void*)(memory + buffer), (long long)offset,
                    file->path);
        }
        /* Never let the kernel copy into guest memory directly. The renderer write-protects guest pages
         * (`MemState::add_protect` -> `mprotect(PROT_READ)`) to learn that the CPU changed a texture or a
         * trapped vertex buffer, and it learns that from the SIGSEGV a *user-space* store raises. A
         * `read(2)` the kernel performs touches those pages from kernel mode, where the exception table
         * answers `-EFAULT` instead of delivering the signal: `fread` into a protected page therefore
         * returns a silent short read and the rest of the page keeps whatever the previous menu or race
         * left there. Staging through host memory and copying with `memcpy` faults the way the renderer
         * expects, which is also what the guest's own FIOS dearchiver does (it decompresses in user
         * space). Thread-local rather than on the stack: a guest thread runs on a 256 KB fiber stack,
         * and one import call has no business spending a quarter of it. (ANOM-052) */
        static _Thread_local u8 staging[65536];
        while (got < (size_t)length) {
            size_t chunk = (size_t)length - got;
            if (chunk > sizeof staging) {
                chunk = sizeof staging;
            }
            const size_t n = fread(staging, 1, chunk, file->file);
            if (n == 0) {
                break;
            }
            memcpy(memory + buffer + got, staging, n);
            got += n;
            if (n < chunk) {
                break;
            }
        }
        if (ferror(file->file)) {
            fprintf(stderr, "fios: host read error on %s at offset %lld (%zu of %llu bytes): %s\n",
                    file->path, (long long)offset, got, (unsigned long long)length,
                    strerror(errno));
            clearerr(file->file);
        }
    }
    pthread_mutex_unlock(FILE_MU(file));

    /* Phase 3 (BKL): counters, the attract-timeout rewrite, and a close that arrived meanwhile. */
    guest_lock_reacquire(held_locks);
    if (result == -1) {
        reads++;
        bytes_read += (u32)got;
        attract_timeout_rewrite(file, memory + buffer, got);
        result = (s64)got;
    }
    if (--file->busy == 0 && file->closing) {
        fclose(file->file);
        file->used = 0;
        file->closing = 0;
    }
    guest_bkl_unlock();                 /* the phase-1 lock; the caller's own holds were restored by the reacquire above */
    return result;
}

s64 fios_fh_write(s32 handle, u32 buffer, u64 length) {
    GUEST_BKL_SCOPE;
    FiosFile* file = find_file(handle);
    if (file == NULL) {
        return (s64)(s32)SCE_FIOS_ERROR_BAD_FH;
    }
    if (buffer == 0 || (u64)buffer + length > GUEST_MEMORY_SIZE) {
        return (s64)(s32)SCE_FIOS_ERROR_BAD_PTR;
    }
    if (trace_fios_enabled()) {
        fprintf(stderr, "fios-write: handle=%d buffer=0x%08x length=%llu host=%p\n",
                (int)handle, buffer, (unsigned long long)length, (void*)(memory + buffer));
    }
    pthread_once(&file_mu_once, file_mu_init);
    pthread_mutex_lock(FILE_MU(file));
    const size_t put = fwrite(memory + buffer, 1, (size_t)length, file->file);
    fflush(file->file);
    pthread_mutex_unlock(FILE_MU(file));
    writes++;
    bytes_written += (u32)put;
    return (s64)put;
}

/* `fios_fh_write_at`: write at an absolute offset, which is what a save record carries
 * (`SceAppUtilSaveDataSaveItem.offset`). A plain write goes wherever the handle's position is; a
 * save that appends a second block needs the offset honoured or the blocks overwrite each other. */
s64 fios_fh_write_at(s32 handle, u32 buffer, u64 length, u64 offset) {
    GUEST_BKL_SCOPE;
    FiosFile* file = find_file(handle);
    if (file == NULL) {
        return (s64)(s32)SCE_FIOS_ERROR_BAD_FH;
    }
    if (buffer == 0 || (u64)buffer + length > GUEST_MEMORY_SIZE) {
        return (s64)(s32)SCE_FIOS_ERROR_BAD_PTR;
    }
    pthread_once(&file_mu_once, file_mu_init);
    pthread_mutex_lock(FILE_MU(file));
    if (fseeko(file->file, (off_t)offset, SEEK_SET) != 0) {
        pthread_mutex_unlock(FILE_MU(file));
        return (s64)(s32)SCE_FIOS_ERROR_BAD_OFFSET;
    }
    const size_t put = fwrite(memory + buffer, 1, (size_t)length, file->file);
    fflush(file->file);
    pthread_mutex_unlock(FILE_MU(file));
    writes++;
    bytes_written += (u32)put;
    return (s64)put;
}

/* `fios_fh_truncate`: cut the file to `size` bytes after a write. A save record with mode
 * FILE_TRUNCATE means "write at the offset, then the file ends there" (psp2/apputil.h), so the
 * truncation is part of the record, not a property of the open. */
int fios_fh_truncate(s32 handle, u64 size) {
    GUEST_BKL_SCOPE;
    FiosFile* file = find_file(handle);
    if (file == NULL) {
        return 0;
    }
    fflush(file->file);
    if (ftruncate(fileno(file->file), (off_t)size) != 0) {
        return 0;
    }
    clearerr(file->file);
    file->size = size;
    return 1;
}

s64 fios_fh_seek(s32 handle, s64 offset, u32 whence) {
    GUEST_BKL_SCOPE;
    FiosFile* file = find_file(handle);
    if (file == NULL) {
        return (s64)(s32)SCE_FIOS_ERROR_BAD_FH;
    }
    int origin = SEEK_SET;
    if (whence == 1) {
        origin = SEEK_CUR;
    } else if (whence == 2) {
        origin = SEEK_END;
    }
    pthread_once(&file_mu_once, file_mu_init);
    pthread_mutex_lock(FILE_MU(file));
    s64 seek_result = (s64)(s32)SCE_FIOS_ERROR_BAD_OFFSET;
    if (fseeko(file->file, (off_t)offset, origin) == 0) {
        seek_result = (s64)ftello(file->file);
    }
    pthread_mutex_unlock(FILE_MU(file));
    return seek_result;
}

s64 fios_fh_size(s32 handle) {
    GUEST_BKL_SCOPE;
    FiosFile* file = find_file(handle);
    return (file != NULL) ? (s64)file->size : (s64)(s32)SCE_FIOS_ERROR_BAD_FH;
}

s32 fios_fh_close(s32 handle) {
    GUEST_BKL_SCOPE;
    FiosFile* file = find_file(handle);
    if (file == NULL) {
        return (s32)SCE_FIOS_ERROR_BAD_FH;
    }
    if (file->busy != 0) {
        file->closing = 1;              /* the last reader closes it (fios_fh_read phase 3) */
        return 0;
    }
    fclose(file->file);
    file->used = 0;
    return 0;
}

/* A stat the guest asks for by path: existence, size and whether it is a directory. Directories
 * matter because the save boot asks for `savedata0:/MSC_PRODAT` before it asks for the file
 * inside it, and "not a directory" is a different answer from "not there".
 *
 * Both roots are tried, the assets first and then save data, which is the order `open_host`
 * uses - a `savedata...` device prefix selects the writable root outright. */
int fios_stat(const char* path, s64* size, int* is_dir) {
    GUEST_BKL_SCOPE;
    if (size != NULL) {
        *size = 0;
    }
    if (is_dir != NULL) {
        *is_dir = 0;
    }
    trace_path("stat", path);
    note_race_start(path);
    if (!fios_enabled() || path == NULL) {
        return 0;
    }
    char relative[FIOS_PATH_MAX];
    char resolved[FIOS_PATH_MAX];
    int writable = 0;
    if (!resolve(path, relative, sizeof relative, &writable)) {
        return 0;
    }
    const char* root = writable ? savedata_root : assets_root;
    /* The host walk and stat run with every lock dropped (D71 part 0); no table is touched. */
    const u32 held_locks = guest_lock_release_all();
    int found = resolve_host(root, relative, resolved, sizeof resolved) ||
                snprintf(resolved, sizeof resolved, "%s/%s", root, relative) < (int)sizeof resolved;
    struct stat info;
    if (found && stat(resolved, &info) != 0) {
        found = 0;
    }
    guest_lock_reacquire(held_locks);
    if (!found) {
        return 0;
    }
    if (size != NULL) {
        *size = (s64)info.st_size;
    }
    if (is_dir != NULL) {
        *is_dir = S_ISDIR(info.st_mode) ? 1 : 0;
    }
    return 1;
}

/* Remove a file the guest owns (save data). Deliberately narrow: it resolves exactly like an
 * open, so it can only ever reach the asset tree or the save directory, and a path that does
 * not resolve is a no-op rather than an error the caller has to interpret. */
int fios_path_remove(const char* path) {
    GUEST_BKL_SCOPE;
    trace_path("remove", path);
    if (!fios_enabled() || path == NULL) {
        return 0;
    }
    char resolved[FIOS_PATH_MAX];
    int writable = 0;
    FILE* file = open_host(path, "rb", resolved, sizeof resolved, &writable);
    if (file != NULL) {
        fclose(file);                       /* the path resolved to a real file */
    } else {
        char relative[FIOS_PATH_MAX];
        if (!resolve(path, relative, sizeof relative, &writable)) {
            return 0;
        }
        const char* root = writable ? savedata_root : assets_root;
        if (!resolve_host(root, relative, resolved, sizeof resolved)) {
            return 0;
        }
    }
    return remove(resolved) == 0;
}

int fios_path_exists(const char* path) {
    GUEST_BKL_SCOPE;
    trace_path("exists", path);
    note_race_start(path);
    if (!fios_enabled()) {
        note_miss(path);
        return 0;
    }
    char resolved[FIOS_PATH_MAX];
    int writable = 0;
    FILE* file = open_host(path, "rb", resolved, sizeof resolved, &writable);
    if (file == NULL) {
        note_miss(path);
        return 0;
    }
    fclose(file);
    return 1;
}

s64 fios_path_size(const char* path, int* found) {
    GUEST_BKL_SCOPE;
    *found = 0;
    if (!fios_enabled()) {
        note_miss(path);
        return 0;
    }
    char resolved[FIOS_PATH_MAX];
    int writable = 0;
    FILE* file = open_host(path, "rb", resolved, sizeof resolved, &writable);
    if (file == NULL) {
        note_miss(path);
        return 0;
    }
    fseeko(file, 0, SEEK_END);
    const s64 size = (s64)ftello(file);
    fclose(file);
    *found = 1;
    return size;
}

/* ------------------------------------------------------------- operations */

s32 fios_op_create(s64 actual_count, s64 request_count, s32 error) {
    GUEST_BKL_SCOPE;
    for (int index = 0; index < FIOS_MAX_OPS; index++) {
        if (ops[index].used) {
            continue;
        }
        memset(&ops[index], 0, sizeof ops[index]);
        ops[index].used = 1;
        ops[index].handle = next_handle++;
        ops[index].actual = actual_count;
        ops[index].requested = request_count;
        ops[index].error = error;
        return ops[index].handle;
    }
    return (s32)SCE_FIOS_ERROR_UNIMPLEMENTED;
}

static FiosOp* find_op(s32 handle) {
    for (int index = 0; index < FIOS_MAX_OPS; index++) {
        if (ops[index].used && ops[index].handle == handle) {
            return &ops[index];
        }
    }
    return NULL;
}

int fios_op_valid(s32 op) { return find_op(op) != NULL; }
int fios_op_done(s32 op) { return find_op(op) != NULL; }
s64 fios_op_actual(s32 op) {
    GUEST_BKL_SCOPE;
    const FiosOp* found = find_op(op);
    return (found != NULL) ? found->actual : 0;
}
s64 fios_op_requested(s32 op) {
    GUEST_BKL_SCOPE;
    const FiosOp* found = find_op(op);
    return (found != NULL) ? found->requested : 0;
}
s32 fios_op_error(s32 op) {
    GUEST_BKL_SCOPE;
    const FiosOp* found = find_op(op);
    return (found != NULL) ? found->error : (s32)SCE_FIOS_ERROR_BAD_OP;
}
void fios_op_delete(s32 op) {
    GUEST_BKL_SCOPE;
    FiosOp* found = find_op(op);
    if (found != NULL) {
        found->used = 0;
    }
}

void fios_report(FILE* out) {
    GUEST_BKL_SCOPE;
    if (assets_root[0] != '\0') {
        fprintf(out, "file root       : %s\n", assets_root);
    }
    if (opens != 0 || opens_failed != 0) {
        fprintf(out, "files           : %u opened, %u failed, %u reads (%u bytes), "
                     "%u writes (%u bytes)\n", opens, opens_failed, reads, bytes_read, writes,
                bytes_written);
    }
    for (int index = 0; index < mount_count; index++) {
        fprintf(out, "fios mount      : %s\n", mounts[index]);
    }
    if (miss_count != 0) {
        /* The counts below come from every probe that failed - open, stat, truncate - while
         * `opens_failed` counts only the handle opens. Reporting that as the total made the line
         * read "24 distinct, 12 attempts" above a path with 128 attempts (GUARDRAILS 54 shape). */
        u32 probes = 0;
        for (int index = 0; index < miss_count; index++) {
            probes += misses[index].attempts;
        }
        fprintf(out, "files not found : %d distinct%s, %u probes\n", miss_count,
                miss_count == FIOS_MISSES_MAX ? " (or more)" : "", probes);
        /* Most-asked first: the path the game keeps retrying is the one worth answering. */
        int order[FIOS_MISSES_MAX];
        for (int index = 0; index < miss_count; index++) {
            order[index] = index;
        }
        for (int a = 0; a < miss_count; a++) {
            for (int b = a + 1; b < miss_count; b++) {
                if (misses[order[b]].attempts > misses[order[a]].attempts) {
                    const int swap = order[a];
                    order[a] = order[b];
                    order[b] = swap;
                }
            }
        }
        for (int index = 0; index < miss_count; index++) {
            const FiosMiss* const miss = &misses[order[index]];
            fprintf(out, "  %7u  %s\n", miss->attempts, miss->path);
        }
        if (miss_streak_best > 1) {
            fprintf(out, "  longest retry streak: %u in a row on %s\n", miss_streak_best,
                    miss_streak_best_path);
        }
    }
}
