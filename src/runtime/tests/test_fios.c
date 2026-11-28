// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

/* The file layer's test: the path mapping is the risky part, so it is checked against the real
 * extracted asset tree, file by file.
 *
 * Run from the repository root (`make test`), because the paths below are the development
 * extraction's. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>

#include "fios.h"
#include "guest.h"
#include "hle.h"

#define ROOT "build/game/data"
#define SCRATCH 0x81000000u
#define SCRATCH_SIZE 0x10000u

static u8* region;

/* What `MemState`'s signal handler does for a write-trapped guest page, so the test below exercises
 * the same path the renderer relies on. */
static volatile sig_atomic_t faulting_stores;

static void unprotect_faulting_page(int signal_number, siginfo_t* info, void* context) {
    (void)signal_number;
    (void)context;
    const uintptr_t page = (uintptr_t)info->si_addr & ~(uintptr_t)0xFFF;
    if (mprotect((void*)page, 4096, PROT_READ | PROT_WRITE) != 0) {
        _exit(70);
    }
    faulting_stores++;
}

static int host_size(const char* path) {
    struct stat info;
    return stat(path, &info) == 0 ? (int)info.st_size : -1;
}

int main(void) {
    region = mmap(NULL, 0x100000000ull, PROT_READ | PROT_WRITE,
                  MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    assert(region != MAP_FAILED);
    /* The assets are the real build/game/data (read only); the save mount must be a scratch directory, never the
     * user's saves or the directory beside build/game/data. */
    static char save_dir[] = "/tmp/w2048-test-fios-XXXXXX";
    assert(mkdtemp(save_dir) != NULL);
    setenv("W2048_SAVEDATA_DIR", save_dir, 1);
    fios_init(region, ROOT);
    assert(fios_enabled());

    /* The three shapes of path the game uses for its own data all resolve to the same file. */
    const char* relative = "art/published/environments/bridge/AudioConfig.xml";
    char host_path[512];
    snprintf(host_path, sizeof host_path, "%s/%s", ROOT, relative);
    const int expected_size = host_size(host_path);
    assert(expected_size > 0);

    char guest_path[512];
    snprintf(guest_path, sizeof guest_path, "app0:data/%s", relative);
    assert(fios_path_exists(guest_path) == 1);
    int found = 0;
    assert(fios_path_size(guest_path, &found) == expected_size && found == 1);
    snprintf(guest_path, sizeof guest_path, "ux0:app/PCSA00015/data/%s", relative);
    assert(fios_path_exists(guest_path) == 1);
    snprintf(guest_path, sizeof guest_path, "/data/%s", relative);
    assert(fios_path_exists(guest_path) == 1);

    /* A file that is not there is reported as absent, and remembered so the run can say what
     * it wanted. */
    assert(fios_path_exists("app0:data/does/not/exist.xml") == 0);
    assert(fios_path_exists("app0:data/does/not/exist.xml") == 0);

    /* The bytes that come back are the file's bytes. */
    const s32 handle = fios_fh_open("app0:data/art/published/environments/bridge/AudioConfig.xml",
                                    FIOS_O_READ);
    assert(handle > 0);
    assert(fios_fh_size(handle) == expected_size);
    const s64 got = fios_fh_read(handle, SCRATCH, 16, -1);
    assert(got == 16);
    FILE* host = fopen(host_path, "rb");
    assert(host != NULL);
    char theirs[16];
    assert(fread(theirs, 1, 16, host) == 16);
    fclose(host);
    assert(memcmp(region + SCRATCH, theirs, 16) == 0);

    /* A read at an offset does not disturb the file's position, and the position moves with a
     * read from it. */
    assert(fios_fh_read(handle, SCRATCH + 0x100, 8, expected_size - 8) == 8);
    assert(fios_fh_seek(handle, 0, 0) == 0);
    assert(fios_fh_read(handle, SCRATCH + 0x200, 4, -1) == 4);
    assert(memcmp(region + SCRATCH + 0x200, theirs, 4) == 0);
    assert(fios_fh_seek(handle, 0, 1) == 4);

    /* Inside the address space versus inside servable guest memory: null pointers and
     * buffers crossing the 4 GB boundary are refused; the final 4 bytes are valid. */
    assert(fios_fh_read(handle, 0, 4, -1) == (s64)(s32)SCE_FIOS_ERROR_BAD_PTR);
    assert(fios_fh_read(handle, 0xFFFFFFF0u, 0x20, -1) == (s64)(s32)SCE_FIOS_ERROR_BAD_PTR);
    assert(fios_fh_read(handle, 0xFFFFFFFCu, 4, -1) == 4);

    assert(fios_fh_close(handle) == 0);
    assert(fios_fh_read(handle, SCRATCH, 4, -1) == (s64)(s32)SCE_FIOS_ERROR_BAD_FH);

    /* A path that tries to leave the root is refused: its bytes would be the host's. */
    assert(fios_path_exists("app0:../../etc/passwd") == 0);
    assert(fios_fh_open("app0:data/../../../etc/passwd", FIOS_O_READ) ==
           (s32)SCE_FIOS_ERROR_BAD_PATH);

    /* Save data is the game's own, so it can be created and read back - in its own directory,
     * not in the assets. */
    const s32 saved = fios_fh_open("savedata0:test-fios.bin", (FIOS_O_READ | FIOS_O_WRITE) | FIOS_O_CREAT |
                                                              FIOS_O_TRUNC);
    assert(saved > 0);
    memcpy(region + SCRATCH, "wipeout2048", 12);
    assert(fios_fh_write(saved, SCRATCH, 12) == 12);

    /* Inside the address space versus inside servable guest memory: null pointers and
     * buffers crossing the 4 GB boundary are refused. */
    assert(fios_fh_write(saved, 0, 12) == (s64)(s32)SCE_FIOS_ERROR_BAD_PTR);
    assert(fios_fh_write(saved, 0xFFFFFFF0u, 0x20) == (s64)(s32)SCE_FIOS_ERROR_BAD_PTR);

    assert(fios_fh_close(saved) == 0);
    const s32 reopened = fios_fh_open("savedata0:test-fios.bin", FIOS_O_READ);
    assert(reopened > 0);
    assert(fios_fh_size(reopened) == 12);
    memset(region + SCRATCH, 0, 12);
    assert(fios_fh_read(reopened, SCRATCH, 12, -1) == 12);
    assert(memcmp(region + SCRATCH, "wipeout2048", 12) == 0);
    fios_fh_close(reopened);

    /* A path through the archive's mount point, in the case the *game* uses rather than the
     * case the archive stores: the console's filesystem does not distinguish them, so neither
     * does this layer. */
    fios_mount("app0:PSP2/data.psarc", "app0:PSP2/");
    assert(fios_path_exists("app0:PSP2/Data/Tex/photomode_dots.gxt") == 1);
    assert(fios_path_exists("app0:PSP2/data/Tex/photomode_dots.gxt") == 1);
    assert(fios_path_exists("app0:PSP2/Data\\XML\\MjolnirData.xml") == 1);
    assert(fios_path_exists("app0:PSP2/Data/Tex/no-such-file.gxt") == 0);

    /* Operations are finished when they are handed over, and carry the counts the game's
     * loading state machines advance on. */
    const s32 op = fios_op_create(4096, 4096, 0);
    assert(fios_op_done(op));
    assert(fios_op_actual(op) == 4096);
    assert(fios_op_requested(op) == 4096);
    assert(fios_op_error(op) == 0);
    assert(fios_op_valid(op));
    fios_op_delete(op);
    assert(!fios_op_valid(op));

    /* The HLE layer's reading of the AAPCS argument slots, which is a different claim from the
     * file layer's own: `SceFiosSize` and `SceFiosOffset` are 64-bit, so AAPCS puts them in an even
     * register pair or on the 8-byte aligned stack, and r3 (or r1) is padding that holds whatever
     * the caller last put there. `01.04`'s read-ahead buffer passes its own address in r3 and the
     * count on the stack, so a handler that reads the count from r3 asks for `buffer + buffer`
     * bytes and gets `BAD_PTR` back without reading anything (ANOM-032).
     *
     * The stack below is laid out the way the guest lays it out: [sp + 0] is the first stack
     * argument slot, 8 bytes per 64-bit argument. */
    {
        const HleEntry* read_sync = hle_lookup("SceFios2", "sceFiosFHReadSync");
        const HleEntry* seek = hle_lookup("SceFios2", "sceFiosFHSeek");
        const HleEntry* io_lseek = hle_lookup("SceLibKernel", "sceIoLseek");
        assert(read_sync != NULL && seek != NULL && io_lseek != NULL);

        const u32 stack = 0x2000u;
        GuestCtx ctx;
        memset(&ctx, 0, sizeof ctx);
        ctx.mem = region;

        const s32 hle_handle =
            fios_fh_open("app0:data/art/published/environments/bridge/AudioConfig.xml",
                         FIOS_O_READ);
        assert(hle_handle > 0);

        /* sceFiosFHReadSync(pAttr = r0, fh = r1, pBuf = r2, length = [sp + 0..7]); r3 is padding
         * and is deliberately set to the buffer address, which is what the game leaves there. */
        memset(region + SCRATCH, 0, 16);
        *(u32*)(region + stack + 0) = 16;       /* length, low word */
        *(u32*)(region + stack + 4) = 0;        /* length, high word */
        ctx.r[13] = stack;
        ctx.r[0] = 0;
        ctx.r[1] = (u32)hle_handle;
        ctx.r[2] = SCRATCH;
        ctx.r[3] = SCRATCH;                     /* the trap: not the count */
        assert(read_sync->impl(&ctx) == 1);
        assert(ctx.r[0] == 16 && ctx.r[1] == 0);
        assert(memcmp(region + SCRATCH, theirs, 16) == 0);

        /* A 64-bit count whose high word matters: 0x100000000 bytes is more than the space. */
        *(u32*)(region + stack + 0) = 0;
        *(u32*)(region + stack + 4) = 1;
        ctx.r[0] = 0;
        ctx.r[1] = (u32)hle_handle;
        ctx.r[2] = SCRATCH;
        ctx.r[3] = SCRATCH;
        assert(read_sync->impl(&ctx) == 1);
        assert((s64)(((u64)ctx.r[1] << 32) | ctx.r[0]) == (s64)(s32)SCE_FIOS_ERROR_BAD_PTR);

        /* sceFiosFHSeek(fh = r0, offset = r2:r3, whence = [sp + 0]): r1 is the skipped slot. */
        *(u32*)(region + stack + 0) = 0;        /* SCE_FIOS_SEEK_SET */
        ctx.r[0] = (u32)hle_handle;
        ctx.r[1] = 0xdeadbeefu;                 /* padding, and it must stay unread */
        ctx.r[2] = 4;                            /* offset, low word */
        ctx.r[3] = 0;                            /* offset, high word */
        assert(seek->impl(&ctx) == 1);
        assert(ctx.r[0] == 4 && ctx.r[1] == 0);
        assert(fios_fh_read(hle_handle, SCRATCH + 0x300, 4, -1) == 4);
        assert(memcmp(region + SCRATCH + 0x300, theirs + 4, 4) == 0);
        assert(fios_fh_close(hle_handle) == 0);
    }

    /* `--attract-timeout`: the frontend's `<AttractModeController><Values timeout="60">` is the one
     * place the attract wait is declared, and the guest parses it out of the file it is served. The
     * rewrite has to (a) find the attribute, (b) put the requested number in it, (c) leave the
     * document's length alone so no offset moves, and (d) not touch an attribute whose name merely
     * ends in "timeout". */
    {
        char document[256];
        const char* const source =
            "<Screen><AttractModeController><Values timeout=\"60\"></Values>"
            "</AttractModeController><Other xtimeout=\"60\"></Other></Screen>";
        memcpy(document, source, strlen(source) + 1);
        const size_t length = strlen(document);
        assert(fios_apply_attract_timeout((u8*)document, length, 5.0f) == 1);
        assert(strlen(document) == length);
        assert(strstr(document, "timeout=\"05\"") != NULL);      /* zero-padded, same width */
        assert(strstr(document, "xtimeout=\"60\"") != NULL);     /* a different attribute */
        assert(fios_apply_attract_timeout((u8*)document, length, 5.0f) == 1);   /* idempotent */
        assert(strstr(document, "timeout=\"05\"") != NULL);

        /* A two-digit value fits a one-digit attribute only by changing its width - refused. */
        memcpy(document, "<Values timeout=\"9\"></Values>", 32);
        const size_t short_length = strlen(document);
        assert(fios_apply_attract_timeout((u8*)document, short_length, 120.0f) == 0);
        assert(strcmp(document, "<Values timeout=\"9\"></Values>") == 0);
        assert(fios_apply_attract_timeout((u8*)document, short_length, 7.0f) == 1);
        assert(strstr(document, "timeout=\"7\"") != NULL);

        /* A document with no such attribute is untouched, and so is a truncated one (no closing
         * quote): the scanner must not read past the buffer it was given. */
        memcpy(document, "<Values timeout=\"5", 20);
        assert(fios_apply_attract_timeout((u8*)document, 18, 3.0f) == 0);
        assert(memcmp(document, "<Values timeout=\"5", 18) == 0);
    }

    /* A read must land in guest memory through *user-space* stores. The renderer write-protects
     * the pages it is watching (`MemState::add_protect` -> `mprotect(PROT_READ)`) and learns that
     * the CPU wrote one from the SIGSEGV a user-space store raises; a `read(2)` the kernel performs
     * into such a page is answered from the kernel's exception table with `-EFAULT` instead, so
     * `fread` straight into guest memory returns a silent short read and the page keeps whatever
     * the previous menu left there (ANOM-052). The handler here is the one `MemState` installs:
     * un-protect the faulting page and continue. */
    {
        const uint32_t protect = 0x82000000u;
        memset(region + protect, 0xEE, 0x8000);
        assert(mprotect(region + protect, 4096, PROT_READ) == 0);

        struct sigaction unprotect;
        memset(&unprotect, 0, sizeof unprotect);
        unprotect.sa_sigaction = unprotect_faulting_page;
        unprotect.sa_flags = SA_SIGINFO;
        sigemptyset(&unprotect.sa_mask);
        struct sigaction previous;
        assert(sigaction(SIGSEGV, &unprotect, &previous) == 0);

        const char* const big = "app0:data/audio/sound/GlobalAudioConfig.xml";
        const s32 big_handle = fios_fh_open(big, FIOS_O_READ);
        assert(big_handle > 0);
        const s64 big_size = fios_fh_size(big_handle);
        assert(big_size > 8192 && big_size < 0x8000); /* above BUFSIZ: the shape that broke */
        faulting_stores = 0;
        assert(fios_fh_read(big_handle, protect, (u64)big_size, 0) == big_size);
        assert(faulting_stores >= 1);                /* the page was written in user space */

        char big_host[512];
        snprintf(big_host, sizeof big_host, "%s/audio/sound/GlobalAudioConfig.xml", ROOT);
        FILE* big_file = fopen(big_host, "rb");
        assert(big_file != NULL);
        char* theirs_big = malloc((size_t)big_size);
        assert(theirs_big != NULL);
        assert(fread(theirs_big, 1, (size_t)big_size, big_file) == (size_t)big_size);
        fclose(big_file);
        assert(memcmp(region + protect, theirs_big, (size_t)big_size) == 0);
        assert(region[protect + 0x7FFF] == (u8)0xEE); /* past the read: untouched */
        free(theirs_big);
        assert(fios_fh_close(big_handle) == 0);

        assert(sigaction(SIGSEGV, &previous, NULL) == 0);
    }

    /* A read longer than the staging chunk copies every byte, across chunk boundaries. */
    {
        const uint32_t large = 0x83000000u;
        const s32 large_handle = fios_fh_open("app0:data/audio/DLC1/weapons_zone.bnk", FIOS_O_READ);
        assert(large_handle > 0);
        const size_t length = 200000;                /* four 64 KB chunks */
        assert(fios_fh_read(large_handle, large, length, 0) == (s64)length);
        FILE* host_file = fopen(ROOT "/audio/DLC1/weapons_zone.bnk", "rb");
        assert(host_file != NULL);
        char* theirs_large = malloc(length);
        assert(theirs_large != NULL);
        assert(fread(theirs_large, 1, length, host_file) == length);
        fclose(host_file);
        assert(memcmp(region + large, theirs_large, length) == 0);
        free(theirs_large);
        assert(fios_fh_close(large_handle) == 0);
    }

    fios_report(stdout);
    char saved_path[sizeof save_dir + 32];
    snprintf(saved_path, sizeof saved_path, "%s/test-fios.bin", save_dir);
    remove(saved_path);
    rmdir(save_dir);
    printf("fios test ok\n");
    return 0;
}
