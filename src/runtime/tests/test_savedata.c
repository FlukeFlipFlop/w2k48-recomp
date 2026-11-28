// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

/* Test for the save-data path: sceIo*, the SceAppUtil slot calls and the message dialog.
 *
 * This is the frontend's boot step after the logos - enumerate the slots, find none, create a
 * profile, write it, read it back, then redirect to the title screen - and every part of it used
 * to answer -1. What matters is not "does it return 0" but the *sequence of answers* the guest's
 * state machine branches on:
 *
 *   - sceAppUtilSaveDataSlotGetParam must answer SCE_APPUTIL_ERROR_SAVEDATA_SLOT_NOT_FOUND
 *     (0x80100641) on a fresh run, because that is the branch that creates a profile;
 *   - sceAppUtilSaveDataDataSave must actually write the bytes and report requiredSizeKiB = 0
 *     ("enough space") - a non-zero value is a *request* the frontend treats as failure;
 *   - a save that was written must be readable again through sceIoOpen/sceIoRead, because the
 *     next boot reads the profile back through the classic sceIo API, not through Fios;
 *   - sceMsgDialogGetStatus must say FINISHED (2): "none" is not a status the boot waits for,
 *     and answering -1 left it polling 1,943 times in one run.
 *
 * The test runs against the real fios layer with a temporary asset root, so the save data lands
 * in that root's sibling `savedata` directory - the same place a run writes.
 * Run it with `make test`. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "fios.h"
#include "guest.h"
#include "hle.h"
#include "memory.h"

static GuestCtx ctx;

/* A guest stack for the arguments after the fourth: the AAPCS puts them at [sp], [sp+4], ...
 * and a test that leaves sp at 0 is testing the HLE layer against a stack that is not there. */
#define TEST_STACK 0x00090000u

static u32 run_stack(const char* library, const char* name, u32 r0, u32 r1, u32 r2, u32 r3,
                     u32 a4, u32 a5) {
    const HleEntry* entry = hle_lookup(library, name);
    assert(entry != NULL);
    memset(ctx.r, 0, sizeof ctx.r);
    ctx.r[0] = r0;
    ctx.r[1] = r1;
    ctx.r[2] = r2;
    ctx.r[3] = r3;
    ctx.r[13] = TEST_STACK;
    memcpy(ctx.mem + TEST_STACK + 0, &a4, sizeof a4);
    memcpy(ctx.mem + TEST_STACK + 4, &a5, sizeof a5);
    entry->impl(&ctx);
    return ctx.r[0];
}

static u32 run(const char* library, const char* name, u32 r0, u32 r1, u32 r2, u32 r3) {
    return run_stack(library, name, r0, r1, r2, r3, 0, 0);
}

/* A guest string, at a guest address: the HLE layer reads strings out of the guest's own
 * region, so a test that puts them at address 0 is testing nothing (GUARDRAILS rule 18). */
static u32 guest_string(const char* text) {
    static u32 at = 0x00080000;
    const u32 address = at;
    memcpy(ctx.mem + address, text, strlen(text) + 1);
    at += 0x100;
    return address;
}

/* A DataSave record (SceAppUtilSaveDataFile, 0x40 bytes): where the bytes come from, how many,
 * the offset in the file they belong at, and the mode. The offset is a SceOff - 8 bytes at +0xC,
 * which puts `mode` at +0x14. */
static void save_record(u32 at, u32 path, u32 buf, u32 bytes, u64 offset, u32 mode) {
    memset(ctx.mem + at, 0, 0x40);
    memcpy(ctx.mem + at + 0x00, &path, sizeof path);
    memcpy(ctx.mem + at + 0x04, &buf, sizeof buf);
    memcpy(ctx.mem + at + 0x08, &bytes, sizeof bytes);
    memcpy(ctx.mem + at + 0x0C, &offset, sizeof offset);
    memcpy(ctx.mem + at + 0x14, &mode, sizeof mode);
}

int main(void) {
    u8* region = mmap(NULL, 0x100000000ull, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    assert(region != MAP_FAILED);
    memory_init(region);
    guest_threads_init(region);

    memset(&ctx, 0, sizeof ctx);
    ctx.mem = region;

    char root[] = "/tmp/w2048-save-XXXXXX";
    assert(mkdtemp(root) != NULL);
    char assets[512];
    snprintf(assets, sizeof assets, "%s/data", root);
    mkdir(assets, 0777);
    fios_init(region, assets);

    /* 1. A fresh run has no save: the answer that makes the frontend create one. */
    const u32 param = 0x00100000;
    memset(region + param, 0xA5, 0x34C);
    assert(run("SceAppUtil", "sceAppUtilSaveDataSlotGetParam", 0, param, 0, 0) ==
           0x80100641u);
    /* ... and it must not have written anything into the guest's buffer on failure. */
    assert(region[param] == 0xA5);

    /* 2. Creating the slot makes it exist, with the parameter block read back byte for byte. */
    memset(region + param, 0, 0x34C);
    const u32 status_ok = 0;
    memcpy(region + param + 0x00, &status_ok, sizeof status_ok);
    assert(run("SceAppUtil", "sceAppUtilSaveDataSlotCreate", 0, param, 0, 0) == 0);
    memset(region + param, 0xA5, 0x34C);
    assert(run("SceAppUtil", "sceAppUtilSaveDataSlotGetParam", 0, param, 0, 0) == 0);
    u32 status = 0xFFFFFFFFu;
    memcpy(&status, region + param + 0x00, sizeof status);
    assert(status == 0);

    /* 3. A data save writes the bytes, and requiredSizeKiB comes back 0 ("enough space"). */
    const u32 payload = 0x00110000;
    const u32 payload_size = 4096;
    for (u32 i = 0; i < payload_size; i++) {
        region[payload + i] = (u8)(i * 7 + 3);
    }
    const u32 record = 0x00120000;                 /* SceAppUtilSaveDataFile, 0x40 bytes */
    const u32 path = guest_string("-AUTO-/DATA.BIN");
    const u32 required = 0x00121000;
    const u32 required_seed = 0xFFFFFFFFu;
    memcpy(region + required, &required_seed, sizeof required_seed);
    memset(region + record, 0, 0x40);
    memcpy(region + record + 0x00, &path, sizeof path);
    memcpy(region + record + 0x04, &payload, sizeof payload);
    memcpy(region + record + 0x08, &payload_size, sizeof payload_size);
    const u32 slot_struct = 0x00122000;            /* SceAppUtilSaveDataFileSlot, 0x28 bytes */
    memset(region + slot_struct, 0, 0x28);
    assert(run_stack("SceAppUtil", "sceAppUtilSaveDataDataSave", slot_struct, record, 1, 0,
                     required, 0) == 0);
    u32 required_kb = 0xFFFFFFFFu;
    memcpy(&required_kb, region + required, sizeof required_kb);
    assert(required_kb == 0);

    /* 4. The file it wrote is a real file: stat it, open it with the classic sceIo API and read
     *    the same bytes back. The path is relative to the save mount, which is what the
     *    frontend passes (it builds `savedata0:/%s/%s` only for its own checks). */
    const u32 stat_buffer = 0x00123000;
    const u32 stat_path = guest_string("savedata0:/-AUTO-/DATA.BIN");
    assert(run("SceIofilemgr", "sceIoGetstat", stat_path, stat_buffer, 0, 0) == 0);
    s64 size = 0;
    memcpy(&size, region + stat_buffer + 0x08, sizeof size);
    assert(size == (s64)payload_size);
    u32 mode = 0;
    memcpy(&mode, region + stat_buffer + 0x00, sizeof mode);
    assert((mode & 0170000) == 0020000);           /* SCE_S_IFREG */

    const u32 handle = run("SceIofilemgr", "sceIoOpen", stat_path, 1 /* O_RDONLY */, 0, 0);
    assert((s32)handle > 0);
    const u32 read_buffer = 0x00124000;
    assert(run("SceIofilemgr", "sceIoRead", handle, read_buffer, payload_size, 0) ==
           payload_size);
    assert(memcmp(region + read_buffer, region + payload, payload_size) == 0);
    assert(run("SceIofilemgr", "sceIoClose", handle, 0, 0, 0) == 0);

    /* 5. The classic write path writes too (the profile is saved through it on some paths). */
    const u32 handle_w = run("SceIofilemgr", "sceIoOpen", guest_string("savedata0:/notes.txt"),
                             0x2u | 0x200u | 0x400u /* WRONLY|CREAT|TRUNC */, 0, 0);
    assert((s32)handle_w > 0);
    const u32 text = guest_string("hello save");
    assert(run("SceIofilemgr", "sceIoWrite", handle_w, text, 10, 0) == 10);
    assert(run("SceIofilemgr", "sceIoClose", handle_w, 0, 0, 0) == 0);
    const u32 stat_text = 0x00125000;
    assert(run("SceIofilemgr", "sceIoGetstat", guest_string("savedata0:/notes.txt"), stat_text, 0, 0) == 0);
    memcpy(&size, region + stat_text + 0x08, sizeof size);
    assert(size == 10);

    /* 6. A missing file is "not found", not success: the boot checks the error to decide
     *    whether a profile exists. */
    assert(run("SceIofilemgr", "sceIoGetstat", guest_string("savedata0:/-GHOST-/DATA.BIN"),
               0x00126000, 0, 0) == 0x80010002u);

    /* 7. The message dialog is shown and finished: a status the caller can act on. */
    assert(run("SceCommonDialog", "sceMsgDialogInit", 0, 0, 0, 0) == 0);
    assert(run("SceCommonDialog", "sceMsgDialogGetStatus", 0, 0, 0, 0) == 2);
    const u32 result = 0x00127000;
    memset(region + result, 0xA5, 0x2C);
    assert(run("SceCommonDialog", "sceMsgDialogGetResult", result, 0, 0, 0) == 0);
    s32 code = -1;
    memcpy(&code, region + result + 0x04, sizeof code);
    assert(code == 0);                             /* SCE_MSG_DIALOG_RESULT_OK */

    /* 8. The profile stays readable across an fios re-initialisation of the same root - which is
     *    what a second boot is: nothing is remembered in the runtime. */
    fios_init(region, assets);
    assert(run("SceAppUtil", "sceAppUtilSaveDataSlotGetParam", 0, param, 0, 0) == 0);

    /* 9. A save stamps the slot's parameter block: a modifiedTime that is a real date, patched in
     *    the caller's own slotParam block and in SlotParam_<id>.bin behind it. The console
     *    rewrites that file after every save and the next boot reads it to answer "a save exists,
     *    from when" - a stale block is a save that looks older than the data in it. The other
     *    fields are the application's, and `sizeKB` in particular is the guest's own arithmetic
     *    (floor of the byte count), so it must come back exactly as it went in. */
    const u32 slot2 = 0x00130000;                  /* SceAppUtilSaveDataFileSlot, 0x28 bytes */
    const u32 slot2_param = 0x00131000;            /* SceAppUtilSaveDataSlotParam, 0x34C bytes */
    memset(region + slot2_param, 0xA5, 0x34C);     /* status in the file is not 0 (see case 10) */
    assert(run("SceAppUtil", "sceAppUtilSaveDataSlotCreate", 1, slot2_param, 0, 0) == 0);
    memset(region + slot2, 0, 0x28);
    const u32 slot2_id = 1;
    memcpy(region + slot2 + 0, &slot2_id, sizeof slot2_id);
    memcpy(region + slot2 + 4, &slot2_param, sizeof slot2_param);
    const u32 small = 0x00132000;
    const u32 small_size = 3000;                   /* not a whole number of KiB */
    for (u32 i = 0; i < small_size; i++) {
        region[small + i] = (u8)i;
    }
    const u32 small_record = 0x00133000;
    save_record(small_record, guest_string("-AUTO-/SMALL.BIN"), small, small_size, 0, 0);
    const u32 required2 = 0x00134000;
    const u32 not_enough = 0xFFFFFFFFu;
    memcpy(region + required2, &not_enough, sizeof not_enough);
    assert(run_stack("SceAppUtil", "sceAppUtilSaveDataDataSave", slot2, small_record, 1, 0,
                     required2, 0) == 0);
    u32 size_kb = 0;
    memcpy(&size_kb, region + slot2_param + 0x308, sizeof size_kb);
    assert(size_kb == 0xA5A5A5A5u);                /* the guest's field, not this layer's */
    u16 date[6];
    memcpy(date, region + slot2_param + 0x30C, sizeof date);
    assert(date[0] >= 2024 && date[1] >= 1 && date[1] <= 12 && date[2] >= 1 && date[2] <= 31);
    u32 required2_kb = 0;
    memcpy(&required2_kb, region + required2, sizeof required2_kb);
    assert(required2_kb == 0);

    /* 10. ... and the file behind it, which is what the next boot actually reads. GetParam also
     *     clears the status word ("this slot is usable"), which is the one field the console and
     *     Vita3K both force to 0. */
    const u32 slot2_back = 0x00135000;
    memset(region + slot2_back, 0x5A, 0x34C);
    assert(run("SceAppUtil", "sceAppUtilSaveDataSlotGetParam", 1, slot2_back, 0, 0) == 0);
    memcpy(&size_kb, region + slot2_back + 0x308, sizeof size_kb);
    assert(size_kb == 0xA5A5A5A5u);
    memcpy(date, region + slot2_back + 0x30C, sizeof date);
    assert(date[0] >= 2024);
    u32 status_back = 0xFFFFFFFFu;
    memcpy(&status_back, region + slot2_back, sizeof status_back);
    assert(status_back == 0);

    /* 11. A record with offset > 0 appends where it says, without truncating what came before:
     *     a later block of the same file (or a progress update) must leave the earlier bytes
     *     alone. A wrong offset here silently deletes the front half of a save. */
    const u32 first = 0x00136000;
    const u32 second = 0x00137000;
    for (u32 i = 0; i < 16; i++) {
        region[first + i] = (u8)(0x10 + i);
    }
    for (u32 i = 0; i < 8; i++) {
        region[second + i] = (u8)(0xA0 + i);
    }
    const u32 append_path = guest_string("-AUTO-/APPEND.BIN");
    const u32 append_record = 0x00138000;
    save_record(append_record, append_path, first, 16, 0, 0);
    assert(run_stack("SceAppUtil", "sceAppUtilSaveDataDataSave", 0, append_record, 1, 0, 0, 0) == 0);
    save_record(append_record, append_path, second, 8, 16, 0);
    assert(run_stack("SceAppUtil", "sceAppUtilSaveDataDataSave", 0, append_record, 1, 0, 0, 0) == 0);
    const u32 append_stat = 0x00139000;
    assert(run("SceIofilemgr", "sceIoGetstat", guest_string("savedata0:/-AUTO-/APPEND.BIN"),
               append_stat, 0, 0) == 0);
    memcpy(&size, region + append_stat + 0x08, sizeof size);
    assert(size == 24);
    const u32 append_handle = run("SceIofilemgr", "sceIoOpen",
                                  guest_string("savedata0:/-AUTO-/APPEND.BIN"), 1, 0, 0);
    assert((s32)append_handle > 0);
    const u32 append_read = 0x0013A000;
    assert(run("SceIofilemgr", "sceIoRead", append_handle, append_read, 24, 0) == 24);
    assert(memcmp(region + append_read, region + first, 16) == 0);
    assert(memcmp(region + append_read + 16, region + second, 8) == 0);
    assert(run("SceIofilemgr", "sceIoClose", append_handle, 0, 0, 0) == 0);

    /* 11b. Mode FILE_TRUNCATE (1) is the record that says "the file ends here": the bytes are
     *      written at the offset and the file is cut to offset + bufSize. Without it a shrinking
     *      save keeps the tail of the older, longer one, and the size the next boot stats is
     *      wrong. */
    const u32 trunc_record = 0x0013C000;
    const u32 trunc_path = guest_string("-AUTO-/TRUNC.BIN");
    const u32 longer = 0x0013D000;
    for (u32 i = 0; i < 40; i++) {
        region[longer + i] = (u8)(0x40 + i);
    }
    save_record(trunc_record, trunc_path, longer, 40, 0, 0);
    assert(run_stack("SceAppUtil", "sceAppUtilSaveDataDataSave", 0, trunc_record, 1, 0, 0, 0) == 0);
    const u32 shorter = 0x0013E000;
    for (u32 i = 0; i < 20; i++) {
        region[shorter + i] = (u8)(0x80 + i);
    }
    save_record(trunc_record, trunc_path, shorter, 20, 0, 1);
    assert(run_stack("SceAppUtil", "sceAppUtilSaveDataDataSave", 0, trunc_record, 1, 0, 0, 0) == 0);
    const u32 trunc_stat = 0x0013F000;
    assert(run("SceIofilemgr", "sceIoGetstat", guest_string("savedata0:/-AUTO-/TRUNC.BIN"),
               trunc_stat, 0, 0) == 0);
    memcpy(&size, region + trunc_stat + 0x08, sizeof size);
    assert(size == 20);

    /* 12. A slot id outside the application's range is a parameter error, not a save into a file
     *     nobody will ever read. The SDK's limit is 16 slots (psp2/apputil.h). */
    const u32 bad_slot = 0x0013B000;
    memset(region + bad_slot, 0, 0x28);
    const u32 bad_id = 16;
    memcpy(region + bad_slot + 0, &bad_id, sizeof bad_id);
    save_record(append_record, append_path, second, 8, 0, 0);
    assert(run_stack("SceAppUtil", "sceAppUtilSaveDataDataSave", bad_slot, append_record, 1, 0, 0,
                     0) == 0x80100600u);

    /* 12b. Removing a slot's data with the default mode removes the slot's parameter file too,
     *      so the next boot finds no save rather than a slot pointing at data that is gone. */
    const u32 slot4 = 0x00140000;
    const u32 slot4_param = 0x00141000;
    memset(region + slot4_param, 0, 0x34C);
    assert(run("SceAppUtil", "sceAppUtilSaveDataSlotCreate", 4, slot4_param, 0, 0) == 0);
    assert(run("SceAppUtil", "sceAppUtilSaveDataSlotGetParam", 4, slot4_param, 0, 0) == 0);
    const u32 remove_record = 0x00142000;
    memset(region + remove_record, 0, 0x2C);
    const u32 remove_path = guest_string("-AUTO-/SMALL.BIN");
    memcpy(region + remove_record + 0x00, &remove_path, sizeof remove_path);
    const u32 remove_mode = 0;                     /* SCE_APPUTIL_SAVEDATA_DATA_REMOVE_MODE_DEFAULT */
    memcpy(region + remove_record + 0x04, &remove_mode, sizeof remove_mode);
    memset(region + slot4, 0, 0x28);
    const u32 slot4_id = 4;
    memcpy(region + slot4 + 0, &slot4_id, sizeof slot4_id);
    assert(run_stack("SceAppUtil", "sceAppUtilSaveDataDataRemove", slot4, remove_record, 1, 0, 0,
                     0) == 0);
    assert(run("SceAppUtil", "sceAppUtilSaveDataSlotGetParam", 4, slot4_param, 0, 0) ==
           0x80100641u);
    assert(run("SceIofilemgr", "sceIoGetstat", guest_string("savedata0:/-AUTO-/SMALL.BIN"),
               0x00143000, 0, 0) == 0x80010002u);

    /* 12c. ... and a slot id out of range is a parameter error there too. */
    memset(region + slot4, 0, 0x28);
    memcpy(region + slot4 + 0, &bad_id, sizeof bad_id);
    assert(run_stack("SceAppUtil", "sceAppUtilSaveDataDataRemove", slot4, remove_record, 1, 0, 0,
                     0) == 0x80100600u);

    /* 12d. The quota is the application's own declaration: `sce_sys/param.sfo` says
     *      SAVEDATA_MAX_SIZE = 0x2000, i.e. 8,192 KiB. The frontend only tests it for non-zero, so
     *      a round invented number would never have been caught by the boot. */
    const u32 quota_kb = 0x00144000;
    const u32 used_kb = 0x00145000;
    const u32 seed_kb = 0xFFFFFFFFu;
    memcpy(region + quota_kb, &seed_kb, sizeof seed_kb);
    memcpy(region + used_kb, &seed_kb, sizeof seed_kb);
    assert(run("SceAppUtil", "sceAppUtilSaveDataGetQuota", quota_kb, used_kb, 0, 0) == 0);
    u32 quota_value = 0;
    u32 used_value = 0;
    memcpy(&quota_value, region + quota_kb, sizeof quota_value);
    memcpy(&used_value, region + used_kb, sizeof used_value);
    assert(quota_value == 8192);
    assert(used_value == 0);

    /* 13. `W2048_SAVEDATA_DIR` (`--savedata <path>`) points the save mount anywhere, which is how
     *     a save written by another implementation - Vita3K's ux0 savedata directory - is handed
     *     to a run. Without it the mount is the assets' sibling directory. */
    char elsewhere[] = "/tmp/w2048-save-alt-XXXXXX";
    assert(mkdtemp(elsewhere) != NULL);
    setenv("W2048_SAVEDATA_DIR", elsewhere, 1);
    fios_init(region, assets);
    memset(region + slot2_param, 0, 0x34C);
    assert(run("SceAppUtil", "sceAppUtilSaveDataSlotCreate", 5, slot2_param, 0, 0) == 0);
    char created[600];
    snprintf(created, sizeof created, "%s/SlotParam_5.bin", elsewhere);
    assert(access(created, R_OK) == 0);
    char beside[600];
    snprintf(beside, sizeof beside, "%s/../savedata/SlotParam_5.bin", assets);
    assert(access(beside, R_OK) != 0);
    unsetenv("W2048_SAVEDATA_DIR");
    fios_init(region, assets);
    assert(run("SceAppUtil", "sceAppUtilSaveDataSlotGetParam", 5, slot2_param, 0, 0) ==
           0x80100641u);

    printf("savedata test ok: slot create/get, %u-byte save written and read back, modifiedTime "
           "stamped and sizeKB untouched, append at offset, mode-1 truncate, id range, "
           "remove with its slot param, --savedata override, dialog finished\n", payload_size);
    return 0;
}
