// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

/* Tests for the auto-accepting IME dialog, sceNpManagerGetNpId and sceAppUtilSystemParamGetString (task-68).
 * Expectations from the SDK header layout (SceImeDialogParam: dialogMode 0x20, title 0x28, maxTextLength 0x2C,
 * initialText 0x30, inputTextBuffer 0x34; SceImeDialogResult 0x24 bytes, button ENTER = 2) and Vita3K
 * (SceNpId: name at 0, "psp2" at 0x18, isIdValid at 0x1C; user name id 3). */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#include "guest.h"
#include "hle.h"

static GuestCtx ctx;
static u8* region;

static u32 call(const char* lib, const char* name, u32 a0, u32 a1, u32 a2) {
    const HleEntry* e = hle_lookup(lib, name);
    assert(e != NULL);
    ctx.r[0] = a0; ctx.r[1] = a1; ctx.r[2] = a2; ctx.r[13] = 0x81eff000u;
    assert(e->impl(&ctx) == 1);
    return ctx.r[0];
}
static void put16(u32 at, const char* s) { u16 c; do { c = (unsigned char)*s++; memcpy(region + at, &c, 2); at += 2; } while (c); }
static void get16(u32 at, u16* out, int n) { memcpy(out, region + at, 2 * n); }

int main(void) {
    region = mmap(NULL, 0x100000000ull, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    assert(region != MAP_FAILED);
    ctx.mem = region;
    ctx.tls = 0xA3000000u;
    setenv("W2048_USERNAME", "TestUser", 1);
    unsetenv("W2048_IME_TEXT");

    /* NpId */
    const u32 id = 0x81a00100u;
    memset(region + id, 0xAA, 0x30);
    assert(call("SceNpManager", "sceNpManagerGetNpId", id, 0, 0) == 0);
    assert(strcmp((char*)region + id, "TestUser") == 0 && region[id + 8] == 0 && region[id + 0x13] == 0);
    assert(memcmp(region + id + 0x18, "psp2", 4) == 0 && region[id + 0x1C] == 1);
    assert(region[id + 0x24] == 0xAA);                       /* only 0x24 bytes written */
    assert(call("SceNpManager", "sceNpManagerGetNpId", 0, 0, 0) != 0);

    /* user name string, id 3 */
    const u32 nb = 0x81a00200u;
    assert(call("SceAppUtil", "sceAppUtilSystemParamGetString", 3, nb, 17) == 0 && strcmp((char*)region + nb, "TestUser") == 0);
    assert(call("SceAppUtil", "sceAppUtilSystemParamGetString", 3, nb, 5) == 0 && strcmp((char*)region + nb, "Test") == 0);
    assert(call("SceAppUtil", "sceAppUtilSystemParamGetString", 1, nb, 17) == 0x80100600u);
    assert(call("SceAppUtil", "sceAppUtilSystemParamGetString", 3, nb, 0) == 0x80100600u);

    /* IME dialog */
    const u32 prm = 0x81a00300u, init = 0x81a00400u, outb = 0x81a00500u, res = 0x81a00600u;
    put16(init, "Room Name");
    memset(region + prm, 0, 0xA8);
    u32 v = 0x81a00700u; memcpy(region + prm + 0x28, &v, 4); put16(v, "Title");
    v = 20; memcpy(region + prm + 0x2C, &v, 4);
    v = init; memcpy(region + prm + 0x30, &v, 4);
    v = outb; memcpy(region + prm + 0x34, &v, 4);
    memset(region + outb, 0xEE, 64);
    assert(call("SceCommonDialog", "sceImeDialogGetStatus", 0, 0, 0) == 0);
    assert(call("SceCommonDialog", "sceImeDialogInit", prm, 0, 0) == 0);
    assert(call("SceCommonDialog", "sceImeDialogInit", prm, 0, 0) == 0x80020401u);             /* BUSY */
    assert(call("SceCommonDialog", "sceImeDialogGetResult", res, 0, 0) == 0x80020410u);        /* not finished */
    assert(call("SceCommonDialog", "sceImeDialogGetStatus", 0, 0, 0) == 2);
    u16 got[10]; get16(outb, got, 10);
    assert(got[0] == 'R' && got[8] == 'e' && got[9] == 0);
    assert(call("SceCommonDialog", "sceImeDialogGetResult", res, 0, 0) == 0);
    int32_t rr[2]; memcpy(rr, region + res, 8); assert(rr[0] == 0 && rr[1] == 2);
    assert(call("SceCommonDialog", "sceImeDialogTerm", 0, 0, 0) == 0);
    assert(call("SceCommonDialog", "sceImeDialogGetStatus", 0, 0, 0) == 0);
    assert(call("SceCommonDialog", "sceImeDialogTerm", 0, 0, 0) == 0x80020411u);

    /* bound: maxTextLength 4 truncates, NUL after it, nothing beyond */
    v = 4; memcpy(region + prm + 0x2C, &v, 4);
    memset(region + outb, 0xEE, 64);
    assert(call("SceCommonDialog", "sceImeDialogInit", prm, 0, 0) == 0);
    call("SceCommonDialog", "sceImeDialogGetStatus", 0, 0, 0);
    get16(outb, got, 10);
    assert(got[3] == 'm' && got[4] == 0 && got[5] == 0xEEEE);
    call("SceCommonDialog", "sceImeDialogTerm", 0, 0, 0);

    /* W2048_IME_TEXT: UTF-8 with a 2-byte and a 4-byte sequence -> UTF-16 (U+00E9, U+1F600 as a surrogate pair) */
    setenv("W2048_IME_TEXT", "A\xC3\xA9\xF0\x9F\x98\x80", 1);
    v = 20; memcpy(region + prm + 0x2C, &v, 4);
    assert(call("SceCommonDialog", "sceImeDialogInit", prm, 0, 0) == 0);
    call("SceCommonDialog", "sceImeDialogGetStatus", 0, 0, 0);
    get16(outb, got, 6);
    assert(got[0] == 'A' && got[1] == 0xE9 && got[2] == 0xD83D && got[3] == 0xDE00 && got[4] == 0);
    call("SceCommonDialog", "sceImeDialogTerm", 0, 0, 0);

    printf("test_hle_ime: ok\n");
    return 0;
}
