// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

#ifndef W2048_PATHS_H
#define W2048_PATHS_H
/* Where the runtime finds and writes files.
 *
 * Every default path is relative to the *project root*, not to the current directory, so the binary
 * runs the same from any working directory. The root is, in order: $W2048_ROOT; the nearest ancestor
 * of the binary's directory that holds both a Makefile and a src/ directory; the current
 * directory. The defaults below are the layout of the tree the binary was built in; a project
 * checkout builds with W2048_REL_* set for its own (see the Makefile, PATH_CFLAGS).
 *
 * Existing flag and environment overrides (--assets, --missing, W2048_LOG_DIR, W2048_CORRUPT_DIR ...)
 * are untouched and win over these defaults.
 */

#ifndef W2048_REL_BUILD
#define W2048_REL_BUILD "build"                /* the build tree (snapshot.txt) */
#endif
#ifndef W2048_REL_GAME
#define W2048_REL_GAME "build/game"            /* the imported game (eboot.elf, data/), in a checkout (make setup) */
#endif
#ifndef W2048_REL_GAME_INSTALLED
#define W2048_REL_GAME_INSTALLED "game"        /* ... and below $XDG_DATA_HOME/w2k48-recomp when installed */
#endif
#ifndef W2048_REL_ASSETS
#define W2048_REL_ASSETS "build/game/data"           /* the guest's app0: tree (make setup) */
#endif
#ifndef W2048_REL_LOGS
#define W2048_REL_LOGS "build/logs"            /* diagnostic dumps; W2048_LOG_DIR overrides */
#endif
#ifndef W2048_REL_LIVE_ROOT
#define W2048_REL_LIVE_ROOT "cache"           /* the renderer's root: shaders-builtin, shader/pipeline caches */
#endif
#ifndef W2048_REL_ELF
#define W2048_REL_ELF "build/game/eboot.elf"         /* the decrypted eboot (make setup) */
#endif
#ifndef W2048_REL_ROOTS
#define W2048_REL_ROOTS "data/missing-blocks.txt" /* --missing default */
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* The project root as an absolute path (never NULL, never freed). */
const char *w2048_root(void);

/* `rel` resolved against the project root; an absolute `rel` is returned unchanged. The result is a
 * heap string that lives for the process. */
const char *w2048_path(const char *rel);

/* <log dir>/<name>, creating the log directory if needed. The log dir is $W2048_LOG_DIR (taken as
 * is when absolute, else relative to the root) or W2048_REL_LOGS. */
const char *w2048_log_path(const char *name);

/* 1 when the binary runs from an install prefix (no source tree around it): program data is read-only
 * under <prefix>/share/w2k48-recomp, the rest is per user (XDG_DATA_HOME, XDG_CACHE_HOME, XDG_STATE_HOME,
 * each with a w2k48-recomp directory). 0 in a source checkout (the layout above). In INSTALLED mode
 * w2048_root() is $XDG_DATA_HOME/w2k48-recomp, so the relative game defaults (W2048_REL_GAME_INSTALLED) land there. */
int w2048_installed(void);

/* The directory with the game's eboot.elf and data/: --game-dir, else $W2048_GAME_DIR, else <root>/build/game (<root>/game when installed). */
void w2048_set_game_dir(const char *dir);
const char *w2048_game_dir(void);

/* $XDG_DATA_HOME/w2k48-recomp/savedata (checkout and installed); NULL with an explicit W2048_ROOT
 * (fios then keeps "<assets>/../savedata"). */
const char *w2048_savedata_dir(void);

/* The directory that holds shaders-builtin/ (read-only program data): a checkout's cache/, the install's
 * <prefix>/share/w2k48-recomp. $W2048_LIVE_ASSETS wins. */
const char *w2048_builtin_dir(void);

/* The writable shader/pipeline cache root: a checkout's cache/, else $XDG_CACHE_HOME/w2k48-recomp (created).
 * $W2048_LIVE_ASSETS wins (the old single-root override). */
const char *w2048_cache_dir(void);

/* A default output file that used to sit in build/ (snapshot.txt): <root>/build/<name> in a checkout, the
 * log directory when installed. Does not create the directory. */
const char *w2048_build_path(const char *name);

#ifdef __cplusplus
}
#endif

#endif
