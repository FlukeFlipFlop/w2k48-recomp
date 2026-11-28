// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

#include "paths.h"

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int is_file(const char *dir, const char *name) {
    char path[PATH_MAX + 32];
    struct stat st;
    snprintf(path, sizeof path, "%s/%s", dir, name);
    return stat(path, &st) == 0;
}

/* Mode detection, once. CHECKOUT: $W2048_ROOT, or an ancestor of the binary holding Makefile + src/
 * (the layout of a source tree, unchanged). INSTALLED: anything else (<prefix>/bin/<binary>, e.g.
 * /app/bin in a Flatpak): program data is read-only under <prefix>/share/w2k48-recomp and the per-user
 * directories come from the XDG variables. */
static int mode_installed;
static char *exe_prefix;        /* the directory above the binary's directory ("/app" for /app/bin/x) */

static const char *xdg_dir(const char *variable, const char *home_relative) {
    const char *env = getenv(variable);
    const char *base;
    char tmp[PATH_MAX];
    if (env != NULL && env[0] == '/') {
        snprintf(tmp, sizeof tmp, "%s/w2k48-recomp", env);
    } else {
        base = getenv("HOME");
        if (base == NULL || base[0] != '/') base = "/tmp";
        snprintf(tmp, sizeof tmp, "%s/%s/w2k48-recomp", base, home_relative);
    }
    return strdup(tmp);
}

static int root_from_env;       /* W2048_ROOT given: an isolated root keeps everything, saves too, inside it */

static const char *w2048_data_dir(void) {
    static const char *dir;
    if (dir == NULL) dir = xdg_dir("XDG_DATA_HOME", ".local/share");
    return dir;
}

const char *w2048_root(void) {
    static char *root;
    if (root != NULL) return root;
    const char *env = getenv("W2048_ROOT");
    if (env != NULL && env[0] != 0) { root_from_env = 1; return root = strdup(env); }
    char exe[PATH_MAX];
    ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
    if (n > 0) {
        exe[n] = 0;
        char *slash = strrchr(exe, '/');
        char *bin_dir = NULL;
        while (slash != NULL && slash != exe) {
            *slash = 0;
            if (bin_dir == NULL) bin_dir = strdup(exe);
            if (is_file(exe, "Makefile") && is_file(exe, "src")) {
                free(bin_dir);
                return root = strdup(exe);
            }
            slash = strrchr(exe, '/');
        }
        if (bin_dir != NULL) {
            char *last = strrchr(bin_dir, '/');
            if (last != NULL && last != bin_dir) *last = 0; else strcpy(bin_dir, "/");
            exe_prefix = bin_dir;
        }
    }
    mode_installed = 1;
    /* INSTALLED: relative paths (w2048_path) resolve against the per-user data directory. */
    return root = strdup(w2048_data_dir());
}

int w2048_installed(void) {
    w2048_root();
    return mode_installed;
}

const char *w2048_path(const char *rel) {
    if (rel == NULL || rel[0] == '/') return rel;
    const char *root = w2048_root();
    size_t length = strlen(root) + strlen(rel) + 2;
    char *out = malloc(length);
    snprintf(out, length, "%s/%s", root, rel);
    return out;
}

static void make_dirs(char *path) {
    for (char *p = path + 1; *p; p++) {
        if (*p == '/') {
            *p = 0;
            mkdir(path, 0777);
            *p = '/';
        }
    }
    mkdir(path, 0777);
}

static const char *log_dir_nomake(void) {
    const char *env = getenv("W2048_LOG_DIR");
    if (env != NULL && env[0] != 0) return w2048_path(env);
    if (w2048_installed()) {
        static const char *dir;
        if (dir == NULL) {
            const char *state = xdg_dir("XDG_STATE_HOME", ".local/state");
            size_t length = strlen(state) + 8;
            char *out = malloc(length);
            snprintf(out, length, "%s/logs", state);
            dir = out;
        }
        return dir;
    }
    return w2048_path(W2048_REL_LOGS);
}

const char *w2048_log_path(const char *name) {
    const char *dir = log_dir_nomake();
    char *copy = strdup(dir);
    make_dirs(copy);
    free(copy);
    size_t length = strlen(dir) + strlen(name) + 2;
    char *out = malloc(length);
    snprintf(out, length, "%s/%s", dir, name);
    return out;
}

const char *w2048_build_path(const char *name) {
    if (!w2048_installed()) {
        char rel[256];
        snprintf(rel, sizeof rel, "%s/%s", W2048_REL_BUILD, name);
        return w2048_path(rel);
    }
    const char *dir = log_dir_nomake();
    size_t length = strlen(dir) + strlen(name) + 2;
    char *out = malloc(length);
    snprintf(out, length, "%s/%s", dir, name);
    return out;
}

static const char *game_dir_override;
void w2048_set_game_dir(const char *dir) { game_dir_override = dir; }

const char *w2048_game_dir(void) {
    if (game_dir_override != NULL && game_dir_override[0] != 0) return w2048_path(game_dir_override);
    const char *env = getenv("W2048_GAME_DIR");
    if (env != NULL && env[0] != 0) return w2048_path(env);
    return w2048_path(w2048_installed() ? W2048_REL_GAME_INSTALLED : W2048_REL_GAME);
}

const char *w2048_savedata_dir(void) {
    /* Saves belong to the user, not to a build: they survive removing or upgrading the program or the
     * checkout. Checkout and installed builds both use $XDG_DATA_HOME/w2k48-recomp/savedata. Only an explicit
     * W2048_ROOT (an isolated harness root) keeps them inside the root: fios uses "<assets>/../savedata". */
    w2048_root();
    if (root_from_env) return NULL;
    static char *dir;
    if (dir == NULL) {
        const char *data = w2048_data_dir();
        size_t length = strlen(data) + 10;
        dir = malloc(length);
        snprintf(dir, length, "%s/savedata", data);
    }
    return dir;
}

const char *w2048_builtin_dir(void) {
    const char *env = getenv("W2048_LIVE_ASSETS");
    if (env != NULL && env[0] != 0) return env;
    if (!w2048_installed()) return w2048_path(W2048_REL_LIVE_ROOT);
    size_t length = strlen(exe_prefix) + 24;
    char *out = malloc(length);
    snprintf(out, length, "%s/share/w2k48-recomp", strcmp(exe_prefix, "/") == 0 ? "" : exe_prefix);
    return out;
}

const char *w2048_cache_dir(void) {
    const char *env = getenv("W2048_LIVE_ASSETS");
    const char *dir;
    if (env != NULL && env[0] != 0) return env;
    if (!w2048_installed()) return w2048_path(W2048_REL_LIVE_ROOT);
    dir = xdg_dir("XDG_CACHE_HOME", ".cache");
    char *copy = strdup(dir);
    make_dirs(copy);
    free(copy);
    return dir;
}
