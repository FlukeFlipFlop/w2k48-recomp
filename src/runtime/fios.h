// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

/* FIOS2: the file I/O the game's assets and save data come through.
 *
 * The game does not read files by path into memory: it opens a file, keeps the handle, reads
 * at offsets, and does it from several threads at once through an asynchronous API. So this is
 * a real file layer, not a stub - and the handles are integers (`SceFiosFH` and `SceFiosOp` are
 * both `int32_t` in the SDK's own `fios2_types.h`), which makes the bookkeeping here simple:
 * two small tables, one for open files and one for operations.
 *
 * Where the bytes come from is a decision with two answers:
 *
 *   - during development, from the *extracted* game data, because the extraction is already
 *     done and reproducible (`tools/psarc.py`): the runtime is handed a root directory and
 *     the guest's paths are resolved into it. This is what makes the game's assets reachable
 *     without implementing the PSARC container as a filesystem;
 *   - for a deliverable, from the user's own decrypted package, which is the same code with a
 *     different root. Nothing here reads game data that is not the user's.
 *
 * The asynchronous forms complete synchronously and report themselves done, which the API
 * allows: an operation that has finished before the game looks is indistinguishable from one
 * that finished quickly. What matters is that the *counts* are right, because the game
 * advances its loading state machines on them.
 */
#ifndef FIOS_H
#define FIOS_H

#include <stdio.h>

#include "guest.h"

/* The error values are the SDK's (include_common/fios2/fios2_errors.h), not invented: the game
 * compares against them to decide whether a missing file is a failure or a normal absence. */
#define SCE_FIOS_OK 0
#define SCE_FIOS_ERROR_UNIMPLEMENTED 0x80820000u
#define SCE_FIOS_ERROR_BAD_PATH 0x80820005u
#define SCE_FIOS_ERROR_BAD_PTR 0x80820006u
#define SCE_FIOS_ERROR_BAD_OFFSET 0x80820007u
#define SCE_FIOS_ERROR_BAD_SIZE 0x80820008u
#define SCE_FIOS_ERROR_BAD_OP 0x8082000Au
#define SCE_FIOS_ERROR_BAD_FH 0x8082000Bu
#define SCE_FIOS_ERROR_ACCESS 0x80820013u

/* The extracted data root (the directory the guest's `app0:` maps to), or NULL to answer every
 * file operation with "not found" - which is what a run without assets should do, rather than
 * silently handing back zeroed memory. */
void fios_init(u8* memory, const char* assets_root);
int fios_enabled(void);
void fios_report(FILE* out);

/* Open flags, from the SDK. */
#define FIOS_O_READ 0x1u
#define FIOS_O_WRITE 0x2u
#define FIOS_O_APPEND 0x4u
#define FIOS_O_CREAT 0x8u
#define FIOS_O_TRUNC 0x10u

s32 fios_fh_open(const char* path, u32 flags);
s64 fios_fh_read(s32 handle, u32 buffer, u64 length, s64 offset);   /* offset < 0: current */

/* `--attract-timeout`: rewrite every `timeout="<digits>"` in a frontend definition the guest reads
 * to `seconds`, in place and without changing the length. Returns how many attributes were rewritten.
 * Separated from the read path so it can be tested on a buffer (tests/test_fios.c); the read path
 * only calls it for `*_Definition*.xml` and only when `W2048_ATTRACT_TIMEOUT` is set. */
u32 fios_apply_attract_timeout(u8* text, size_t length, float seconds);
s64 fios_fh_write(s32 handle, u32 buffer, u64 length);
/* Write at an absolute file offset (a save record's `offset`). `fios_fh_write` writes at the
 * handle's position, which is the console's behaviour for a plain write. */
s64 fios_fh_write_at(s32 handle, u32 buffer, u64 length, u64 offset);
/* Cut the file to `size` bytes (a save record with mode FILE_TRUNCATE ends at offset + bufSize). */
int fios_fh_truncate(s32 handle, u64 size);
s64 fios_fh_seek(s32 handle, s64 offset, u32 whence);
s64 fios_fh_size(s32 handle);
s32 fios_fh_close(s32 handle);
int fios_path_exists(const char* path);
/* 1 when the path exists, filling `size` and `is_dir`; searches the asset root and then save
 * data, the same order an open uses. */
int fios_stat(const char* path, s64* size, int* is_dir);
/* 1 when a save file was removed. Resolves like an open, so it cannot reach outside the roots. */
int fios_path_remove(const char* path);
s64 fios_path_size(const char* path, int* found);
void fios_mount(const char* archive_path, const char* mount_point);

/* Operations. Each one is already finished when it is created, and remembers what the caller
 * will ask it: whether it is done, how many bytes it moved, and whether it failed. */
s32 fios_op_create(s64 actual_count, s64 request_count, s32 error);
int fios_op_done(s32 op);
s64 fios_op_actual(s32 op);
s64 fios_op_requested(s32 op);
s32 fios_op_error(s32 op);
void fios_op_delete(s32 op);
int fios_op_valid(s32 op);

#define FIOS_NAV_RECENT_MAX 8
#define FIOS_NAV_STR_MAX 64

typedef struct FiosNavState {
    u32 mode_id;
    char mode_name[FIOS_NAV_STR_MAX];
    char track_name[FIOS_NAV_STR_MAX];
    char race_name[FIOS_NAV_STR_MAX];
    int reversed;
    int race_active;
    char recent_opens[FIOS_NAV_RECENT_MAX][FIOS_NAV_STR_MAX];
    int recent_count;
} FiosNavState;

void fios_get_nav_state(FiosNavState* state);

#endif
