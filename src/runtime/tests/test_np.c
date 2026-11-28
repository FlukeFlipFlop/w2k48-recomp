// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

/* Tests for the online NP chain and gates (online-33). Expected values come from the SDK headers (np_auth.h,
 * libnetctl.h, netcheck_dialog.h), vita-headers (kernel/openpsid.h) and the independent Python ticket builder
 * w2048-online-server/tools/client/ticket.py, not from this runtime:
 *   python3 ticket.py --id w2048test01 --now 1700000000000 --version 2.1|4.0
 * Offline, every import np.c adds answers -1 exactly as the image's own stub did (the default must not change). */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <arpa/inet.h>
#include <sys/mman.h>

#include "guest.h"
#include "hle.h"
#include "net.h"
#include "np.h"

/* version 2.1: python3 ticket.py --id w2048test01 --now 1700000000000 --version 2.1 */
static const char vector_hex[] = "21010000000000fa300000b000080020101112131415161718191a1b1c1d1e1f202122232425262728292a2b2c2d2e2f0001000400000100000700080000018bcfae7980000700080000018bd01c568000020008000000123456789000040020773230343874657374303100000000000000000000000000000000000000000000080004676200000004000461310000000800185550393030302d5043534130303031355f3030000000000000000000001400000000000007d00101300200420008000453434541000800363034021801d0e6b1f4a3c5d7e8f9a0b1c2d3e4f5061728394a5b6c7d02180f1e2d3c4b5a69788796a5b4c3d2e1f00112233445566778";
/* version 4.0 (the default): python3 ticket.py --id w2048test01 --now 1700000000000 --version 4.0 */
static const char vector40_hex[] = "400000000000000000ee300000ba000000080020101112131415161718191a1b1c1d1e1f202122232425262728292a2b2c2d2e2f0001000400000100000700080000018bcfae7980000700080000018bd01c568000020008000000123456789000040020773230343874657374303100000000000000000000000000000000000000000000080004676200000004000461310000000800185550393030302d5043534130303031355f303000000000003011000407d00101000000000014000030100004000000003002002c000800045343454100080020f4a3c5d7e8f9a0b1c2d3e4f5061728394a5b6c7d02180f1e2d3c4b5a69788796";

static GuestCtx ctx;
static u8* region;

static u32 call4(const char* lib, const char* name, u32 a0, u32 a1, u32 a2, u32 a3) {
    const HleEntry* e = hle_lookup(lib, name);
    assert(e != NULL);
    ctx.r[0] = a0; ctx.r[1] = a1; ctx.r[2] = a2; ctx.r[3] = a3; ctx.r[13] = 0x81eff000u;
    assert(e->impl(&ctx) == 1);
    return ctx.r[0];
}
static u32 call(const char* lib, const char* name, u32 a0, u32 a1) { return call4(lib, name, a0, a1, 0, 0); }

/* the guest-call hook: records every callback; stands in for the game's ticket callback and netctl callbacks */
static struct { u32 entry, a0, a1, r2; } calls[16];
static int ncalls;
static u32 fake_call3(GuestCtx* c, u32 entry, u32 a0, u32 a1, u32 a2) {
    calls[ncalls].entry = entry; calls[ncalls].a0 = a0; calls[ncalls].a1 = a1; calls[ncalls].r2 = a2;
    ncalls++;
    return 0;
}

#define G 0x81a00000u
static u32 rd32(u32 at) { u32 v; memcpy(&v, region + at, 4); return v; }
static u64 rd64(u32 at) { u64 v; memcpy(&v, region + at, 8); return v; }

static void check_offline_unchanged(void) {
    static const struct { const char* lib; const char* name; } imports[] = {
        {"SceNpManager", "sceNpCheckCallback"}, {"SceNpManager", "sceNpTerm"},
        {"SceNpCommon", "sceNpAuthCreateStartRequest"}, {"SceNpCommon", "sceNpAuthGetTicket"},
        {"SceNpCommon", "sceNpAuthGetTicketParam"}, {"SceNpCommon", "sceNpAuthGetEntitlementIdList"},
        {"SceNpCommon", "sceNpAuthGetEntitlementById"}, {"SceNpCommon", "sceNpAuthDestroyRequest"},
        {"SceNpCommon", "sceNpAuthTerm"}, {"SceNpBasic", "sceNpBasicInit"}, {"SceNpBasic", "sceNpBasicTerm"},
        {"SceNpBasic", "sceNpBasicCheckCallback"}, {"SceNpBasic", "sceNpBasicGetFriendListEntryCount"},
        {"SceHttp", "sceHttpInit"}, {"SceHttp", "sceHttpTerm"}, {"SceSsl", "sceSslInit"}, {"SceSsl", "sceSslTerm"},
        {"SceNet", "sceNetTerm"}, {"SceNetCtl", "sceNetCtlInetGetResult"}, {"SceLibKernel", "sceKernelGetOpenPsId"},
        {"SceNpManager", "sceNpManagerGetChatRestrictionFlag"}, {"SceNpManager", "sceNpManagerGetContentRatingFlag"},
        {"SceNpUtility", "sceNpLookupPollAsync"}, {"SceNpUtility", "sceNpLookupDeleteRequest"},
        {"SceNpUtility", "sceNpLookupDeleteTitleCtx"}, {"SceNpUtility", "sceNpLookupTerm"},
    };
    memset(region + G, 0xAA, 0x400);
    for (size_t i = 0; i < sizeof imports / sizeof imports[0]; i++) {
        assert(call4(imports[i].lib, imports[i].name, G, G + 0x100, G + 0x200, G + 0x300) == 0xFFFFFFFFu);
    }
    for (int i = 0; i < 0x400; i++) assert(region[G + i] == 0xAA);   /* nothing written offline */
    /* sceNetCtlInetGetInfo keeps writing four zero bytes (sceNetCtlInit first) */
    assert(call("SceNetCtl", "sceNetCtlInit", 0, 0) == 0);
    assert(call("SceNetCtl", "sceNetCtlInetGetInfo", 15, G) == 0);
    assert(rd32(G) == 0 && region[G + 4] == 0xAA);
    /* NetCheckDialog mode 3: result 0, psnModeSucceeded stays 0 */
    memset(region + G + 0x500, 0, 0xE0);
    const u32 mode3 = 3;
    memcpy(region + G + 0x500 + 0x50, &mode3, 4);
    assert(call("SceCommonDialog", "sceNetCheckDialogInit", G + 0x500, 0) == 0);
    memset(region + G + 0x600, 0xAA, 0x90);
    assert(call("SceCommonDialog", "sceNetCheckDialogGetResult", G + 0x600, 0) == 0);
    assert(rd32(G + 0x600) == 0 && rd32(G + 0x604) == 0 && region[G + 0x600 + 0x84] == 0xAA);
    assert(call("SceCommonDialog", "sceNetCheckDialogTerm", 0, 0) == 0);
    assert(call("SceNetCtl", "sceNetCtlTerm", 0, 0) == 0);
}

static int hexval(char ch) { return ch <= '9' ? ch - '0' : ch - 'a' + 10; }

static void check_ticket_vector(void) {
    const size_t n = strlen(vector_hex) / 2;
    u8 want[NP_TICKET_MAX], got[NP_TICKET_MAX];
    for (size_t i = 0; i < n; i++) want[i] = (u8)(hexval(vector_hex[2 * i]) * 16 + hexval(vector_hex[2 * i + 1]));
    assert(n == 258);
    assert(np_ticket_build_at(got, sizeof got, 0x2101, "w2048test01", 0x1234567890ull, 1700000000000ull - 3600000ull, 1700000000000ull + 3600000ull, "UP9000-PCSA00015_00", "gb") == n);
    assert(memcmp(got, want, n) == 0);
    assert(np_ticket_build(got, 100, "w2048test01", 1, 1, "UP9000-PCSA00015_00", "gb") == 0);   /* too small */
    /* the parser reads the Python ticket back */
    u8 p[256];
    assert(np_ticket_param(want, (u32)n, 4, p) == 0 && *(u64*)p == 0x1234567890ull);
    assert(np_ticket_param(want, (u32)n, 5, p) == 0 && strcmp((char*)p, "w2048test01") == 0);
    assert(np_ticket_param(want, (u32)n, 12, p) == 0x80550303u);
    assert(np_ticket_param(want, 100, 4, p) == 0x80550303u);
    /* version 4.0: byte-identical to the Python builder, and every param the game can ask for (0..11) reads back the same as from 2.1 */
    const size_t n4 = strlen(vector40_hex) / 2;
    u8 want4[NP_TICKET_MAX];
    for (size_t i = 0; i < n4; i++) want4[i] = (u8)(hexval(vector40_hex[2 * i]) * 16 + hexval(vector40_hex[2 * i + 1]));
    assert(n4 == 248);
    assert(np_ticket_build_at(got, sizeof got, 0x4000, "w2048test01", 0x1234567890ull, 1700000000000ull - 3600000ull, 1700000000000ull + 3600000ull, "UP9000-PCSA00015_00", "gb") == n4);
    assert(memcmp(got, want4, n4) == 0);
    for (u32 id = 0; id <= 11; id++) {
        u8 q[256];
        assert(np_ticket_param(want, (u32)n, id, p) == 0 && np_ticket_param(want4, (u32)n4, id, q) == 0);
        if (id != 10) assert(memcmp(p, q, 256) == 0);               /* 10 = status duration: 4.0 carries none (0) */
    }
    assert(np_ticket_param(want4, (u32)n4, 10, p) == 0 && *(u64*)p == 0);
    assert(np_ticket_param(want4, (u32)n4, 12, p) == 0x80550303u);
    assert(np_ticket_param(want4, 100, 4, p) == 0x80550303u);
}


static u64 be64at(const u8* p) { u64 v = 0; for (int i = 0; i < 8; i++) v = (v << 8) | p[i]; return v; }

/* Layouts and debug knobs: the default is 4.0 (10-byte header, the PS Vita layout), 2.1 (8-byte header) via W2048_NP_TICKET_VERSION. */
static void check_ticket_knobs(void) {
    u8 t[NP_TICKET_MAX], p[256];
    const u64 now = 1700000000000ull;
    unsetenv("W2048_NP_TICKET_ISSUED_OFFSET_S"); unsetenv("W2048_NP_TICKET_VALIDITY_S"); unsetenv("W2048_NP_TICKET_VERSION");
    /* default: 4.0, issued = now, expiry = now + 1 h; 40 00, u32 header, u32 length, 0x3000 body, u16 unk, serial 4+32, issuer 4+4: issued at 10+4+2+36+8+4 = 64 */
    size_t n = np_ticket_build(t, sizeof t, "w2048test01", 7, now, "UP9000-PCSA00015_00", "gb");
    assert(n == 248 && t[0] == 0x40 && t[1] == 0x00 && (((u32)t[6]<<24)|((u32)t[7]<<16)|((u32)t[8]<<8)|t[9]) == n - 10 && t[10] == 0x30 && t[11] == 0x00);
    assert(be64at(t + 64) == now && be64at(t + 76) == now + 3600000ull);
    assert(t[n - 48] == 0x30 && t[n - 47] == 0x02);                                   /* 0x30-byte footer, as PSH expects */
    /* 2.1 via the knob: serial field 4+32 at body start (offset 12), issuer 4+4, issued at 12+36+8+4 = 60 */
    setenv("W2048_NP_TICKET_VERSION", "2.1", 1);
    n = np_ticket_build(t, sizeof t, "w2048test01", 7, now, "UP9000-PCSA00015_00", "gb");
    assert(n == 258 && t[0] == 0x21 && t[1] == 0x01 && ((t[6]<<8)|t[7]) == n - 8);
    assert(be64at(t + 60) == now && be64at(t + 72) == now + 3600000ull);
    /* time knobs, on 2.1 */
    setenv("W2048_NP_TICKET_ISSUED_OFFSET_S", "-120", 1);
    setenv("W2048_NP_TICKET_VALIDITY_S", "900", 1);
    n = np_ticket_build(t, sizeof t, "w2048test01", 7, now, "UP9000-PCSA00015_00", "gb");
    assert(n == 258 && be64at(t + 60) == now - 120000ull && be64at(t + 72) == now - 120000ull + 900000ull);
    assert(np_ticket_param(t, (u32)n, 2, p) == 0 && *(u64*)p == now - 120000ull);
    /* the same on 4.0 (explicit knob value) */
    setenv("W2048_NP_TICKET_VERSION", "4.0", 1);
    n = np_ticket_build(t, sizeof t, "w2048test01", 7, now, "UP9000-PCSA00015_00", "gb");
    assert(n == 248 && be64at(t + 64) == now - 120000ull && be64at(t + 76) == now - 120000ull + 900000ull);
    assert(np_ticket_param(t, (u32)n, 3, p) == 0 && *(u64*)p == now - 120000ull + 900000ull);
    assert(np_ticket_param(t, (u32)n, 4, p) == 0 && *(u64*)p == 7);
    assert(np_ticket_param(t, (u32)n, 5, p) == 0 && strcmp((char*)p, "w2048test01") == 0);
    assert(np_ticket_param(t, (u32)n, 9, p) == 0 && *(u32*)p == (20u << 24));
    assert(np_ticket_param(t, (u32)n, 11, p) == 0 && *(u16*)p == 0x07d0 && p[2] == 1 && p[3] == 1);
    /* bad values keep the defaults (4.0, now, +1 h) */
    setenv("W2048_NP_TICKET_VERSION", "9.9", 1);
    setenv("W2048_NP_TICKET_VALIDITY_S", "x", 1);
    unsetenv("W2048_NP_TICKET_ISSUED_OFFSET_S");
    n = np_ticket_build(t, sizeof t, "w2048test01", 7, now, "UP9000-PCSA00015_00", "gb");
    assert(n == 248 && be64at(t + 64) == now && be64at(t + 76) == now + 3600000ull);
    unsetenv("W2048_NP_TICKET_ISSUED_OFFSET_S"); unsetenv("W2048_NP_TICKET_VALIDITY_S"); unsetenv("W2048_NP_TICKET_VERSION");
}

static void check_online(void) {
    char err[160];
    net_online_enable(1);
    assert(net_online_endpoint(0, "127.0.0.1", err, sizeof err) == 1);
    np_reset();
    np_test_set_now_ms(1700000000000ull);
    hle_guest_call3 = fake_call3;
    const u32 param = G + 0x1000, svc = G + 0x1100, ticket = G + 0x2000, tp = G + 0x3000;

    /* sceNpAuthCreateStartRequest: SceNpAuthRequestParameter, 0x24 bytes */
    memset(region + param, 0, 0x24);
    const u32 size = 0x24, ver = 3, cb1 = 0x81305c33u, cb2 = 0x81111111u, arg2 = 0xCAFE0002u;
    memcpy(region + param, &size, 4);
    memcpy(region + param + 4, &ver, 4);                 /* major 3, minor 0 */
    strcpy((char*)region + svc, "UP9000-PCSA00099_00");
    memcpy(region + param + 8, &svc, 4);
    memcpy(region + param + 0x1c, &cb1, 4);
    assert(call("SceNpCommon", "sceNpAuthCreateStartRequest", 0, 0) == 0x80550303u);          /* NULL */
    const u32 id1 = call("SceNpCommon", "sceNpAuthCreateStartRequest", param, 0);
    assert(id1 == 1);
    memcpy(region + param + 0x1c, &cb2, 4);
    memcpy(region + param + 0x20, &arg2, 4);
    memset(region + param + 8, 0, 4);                    /* no service id: the default is used */
    const u32 id2 = call("SceNpCommon", "sceNpAuthCreateStartRequest", param, 0);
    assert(id2 == 2);
    assert(ncalls == 0);                                 /* nothing is delivered from CreateStartRequest */

    /* delivery order: sceNpCheckCallback calls cb(id, ticket length, arg) in request order, once */
    assert(call("SceNpManager", "sceNpCheckCallback", 0, 0) == 0);
    assert(ncalls == 2);
    assert(calls[0].entry == cb1 && calls[0].a0 == id1 && calls[0].a1 == 248 && calls[0].r2 == 0);
    assert(calls[1].entry == cb2 && calls[1].a0 == id2 && calls[1].a1 == 248 && calls[1].r2 == arg2);
    assert(call("SceNpManager", "sceNpCheckCallback", 0, 0) == 0);
    assert(ncalls == 2);

    /* sceNpAuthGetTicket: copies exactly the ticket, returns its length; short buffer and bad id are errors */
    memset(region + ticket, 0xAA, 0x400);
    assert(call4("SceNpCommon", "sceNpAuthGetTicket", id1, ticket, 247, 0) == 0x8055030bu);
    assert(call4("SceNpCommon", "sceNpAuthGetTicket", 99, ticket, 0x400, 0) == 0x80550305u);
    assert(call4("SceNpCommon", "sceNpAuthGetTicket", id1, ticket, 0x400, 0) == 248);
    assert(region[ticket + 248] == 0xAA);
    u8 want[NP_TICKET_MAX];
    assert(strcmp(hle_user_name(), "w2048test01") == 0);             /* one source of truth for the online id */
    assert(np_ticket_build(want, sizeof want, "w2048test01", np_user_id("w2048test01"), 1700000000000ull, "UP9000-PCSA00099_00", "gb") == 248);
    assert(memcmp(region + ticket, want, 248) == 0);                 /* the guest got the builder's bytes */

    /* sceNpAuthGetTicketParam: ids the game reads (4, 5, 6, 9, 3, 8), a 256-byte union written whole */
    const char* const name = hle_user_name();
    memset(region + tp, 0xAA, 0x200);
    assert(call4("SceNpCommon", "sceNpAuthGetTicketParam", ticket, 248, 4, tp) == 0);
    assert(rd64(tp) == np_user_id(name) && region[tp + 256] == 0xAA);
    for (int i = 8; i < 256; i++) assert(region[tp + i] == 0);
    assert(call4("SceNpCommon", "sceNpAuthGetTicketParam", ticket, 248, 5, tp) == 0);
    assert(strcmp((char*)region + tp, name) == 0 && region[tp + 255] == 0);
    assert(call4("SceNpCommon", "sceNpAuthGetTicketParam", ticket, 248, 6, tp) == 0);
    assert(memcmp(region + tp, "gb\0\0\0", 5) == 0);                 /* the game reads 4+1 bytes */
    assert(call4("SceNpCommon", "sceNpAuthGetTicketParam", ticket, 248, 9, tp) == 0);
    assert(rd32(tp) == (20u << 24));                                 /* SCE_NP_SUBJECT_STATUS_GET_AGE = 20, no flags */
    assert(call4("SceNpCommon", "sceNpAuthGetTicketParam", ticket, 248, 3, tp) == 0);
    assert(rd64(tp) == 1700000000000ull + 3600000ull);               /* expiry in ticket milliseconds */
    assert(call4("SceNpCommon", "sceNpAuthGetTicketParam", ticket, 248, 2, tp) == 0);
    assert(rd64(tp) == 1700000000000ull);                            /* default: issued = now */
    assert(call4("SceNpCommon", "sceNpAuthGetTicketParam", ticket, 248, 8, tp) == 0);
    assert(strcmp((char*)region + tp, "UP9000-PCSA00099_00") == 0);  /* the service id the game asked for */
    assert(call4("SceNpCommon", "sceNpAuthGetTicketParam", ticket, 248, 12, tp) == 0x80550303u);
    assert(call4("SceNpCommon", "sceNpAuthGetTicketParam", ticket, 100, 4, tp) == 0x80550303u);

    /* entitlements: none */
    assert(call4("SceNpCommon", "sceNpAuthGetEntitlementIdList", ticket, 248, 0, 0) == 0);
    assert(call4("SceNpCommon", "sceNpAuthGetEntitlementById", ticket, 248, G + 0x1100, 0) == 0x8055030au);

    /* Destroy / Term */
    assert(call("SceNpCommon", "sceNpAuthDestroyRequest", id1, 0) == 0);
    assert(call4("SceNpCommon", "sceNpAuthGetTicket", id1, ticket, 0x400, 0) == 0x80550305u);
    assert(call("SceNpCommon", "sceNpAuthTerm", 0, 0) == 0);
    assert(call4("SceNpCommon", "sceNpAuthGetTicket", id2, ticket, 0x400, 0) == 0x80550305u);

    /* NpBasic and the init-only libraries */
    assert(call("SceNpBasic", "sceNpBasicInit", 0, 0) == 0);
    assert(call("SceNpBasic", "sceNpBasicCheckCallback", 0, 0) == 0);
    memset(region + G + 0x700, 0xAA, 16);
    assert(call("SceNpBasic", "sceNpBasicGetFriendListEntryCount", G + 0x700, 0) == 0);
    assert(rd32(G + 0x700) == 0 && region[G + 0x704] == 0xAA);
    assert(call("SceNpBasic", "sceNpBasicGetFriendListEntryCount", 0, 0) == 0x80551d02u);
    assert(call("SceNpBasic", "sceNpBasicTerm", 0, 0) == 0);
    /* parental-control flags: not restricted, age 21 (Vita3K values); a NULL pointer is an error and writes nothing */
    memset(region + G + 0x720, 0xAA, 16);
    assert(call("SceNpManager", "sceNpManagerGetChatRestrictionFlag", G + 0x720, 0) == 0 && rd32(G + 0x720) == 0 && region[G + 0x724] == 0xAA);
    assert(call("SceNpManager", "sceNpManagerGetChatRestrictionFlag", 0, 0) == 0x80550001u);
    assert(call("SceNpManager", "sceNpManagerGetContentRatingFlag", G + 0x730, G + 0x734) == 0 && rd32(G + 0x730) == 0 && rd32(G + 0x734) == 21);
    assert(call("SceNpManager", "sceNpManagerGetContentRatingFlag", G + 0x730, 0) == 0x80550001u);
    /* profile lookup poll (online-36): finished at once, result 0 written; NULL result pointer is an error */
    memset(region + G + 0x740, 0xAA, 16);
    assert(call("SceNpUtility", "sceNpLookupPollAsync", 1, G + 0x740) == 0 && rd32(G + 0x740) == 0 && region[G + 0x744] == 0xAA);
    assert(call("SceNpUtility", "sceNpLookupPollAsync", 1, 0) == 0x80550001u);
    assert(call("SceNpUtility", "sceNpLookupDeleteRequest", 1, 0) == 0 && call("SceNpUtility", "sceNpLookupDeleteTitleCtx", 1, 0) == 0);
    assert(call("SceNpUtility", "sceNpLookupTerm", 0, 0) == 0);
    assert(call("SceHttp", "sceHttpInit", 0x40000, 0) == 0 && call("SceHttp", "sceHttpTerm", 0, 0) == 0);
    assert(call("SceSsl", "sceSslInit", 0x40000, 0) == 0 && call("SceSsl", "sceSslTerm", 0, 0) == 0);
    assert(call("SceNpManager", "sceNpTerm", 0, 0) == 0);
    assert(call("SceNet", "sceNetTerm", 0, 0) == 0);

    /* sceNetCtlInetGetResult: *errorCode = 0 */
    memset(region + G + 0x800, 0xAA, 16);
    assert(call("SceNetCtl", "sceNetCtlInetGetResult", 1, G + 0x800) == 0);
    assert(rd32(G + 0x800) == 0 && region[G + 0x804] == 0xAA);

    /* sceKernelGetOpenPsId: exactly 16 bytes, deterministic */
    memset(region + G + 0x900, 0xAA, 32);
    assert(call("SceLibKernel", "sceKernelGetOpenPsId", G + 0x900, 0) == 0);
    assert(region[G + 0x910] == 0xAA && region[G + 0x90f] != 0xAA);
    u8 a[16]; memcpy(a, region + G + 0x900, 16);
    assert(call("SceLibKernel", "sceKernelGetOpenPsId", G + 0x920, 0) == 0);
    assert(memcmp(a, region + G + 0x920, 16) == 0);
    u8 other[16]; np_open_psid("someone-else", other);
    assert(memcmp(a, other, 16) != 0);

    /* sceNetCtlInetGetInfo: IP, netmask, DNS, MAC (sceNetCtlInit first); sizes are the SceNetCtlInfo members */
    assert(call("SceNetCtl", "sceNetCtlInit", 0, 0) == 0);
    memset(region + G + 0xA00, 0xAA, 0x200);
    assert(call("SceNetCtl", "sceNetCtlInetGetInfo", 15, G + 0xA00) == 0);
    assert(strcmp((char*)region + G + 0xA00, "127.0.0.1") == 0 && region[G + 0xA00 + 16] == 0xAA);
    assert(call("SceNetCtl", "sceNetCtlInetGetInfo", 16, G + 0xA00) == 0);
    assert(strcmp((char*)region + G + 0xA00, "255.0.0.0") == 0);
    assert(call("SceNetCtl", "sceNetCtlInetGetInfo", 18, G + 0xA00) == 0);
    assert(strcmp((char*)region + G + 0xA00, "127.0.0.1") == 0);
    memset(region + G + 0xA00, 0xAA, 0x20);
    assert(call("SceNetCtl", "sceNetCtlInetGetInfo", 3, G + 0xA00) == 0);
    assert(region[G + 0xA00] == 0x02 && region[G + 0xA00 + 6] == 0xAA);    /* 6-byte SceNetEtherAddr, locally administered */
    memset(region + G + 0xA00, 0xAA, 0x20);
    assert(call("SceNetCtl", "sceNetCtlInetGetInfo", 5, G + 0xA00) == 0);
    assert(rd32(G + 0xA00) == 1 && region[G + 0xA00 + 4] == 0xAA);         /* link CONNECTED */
    assert(call("SceNetCtl", "sceNetCtlInetGetInfo", 99, G + 0xA00) == 0x80412106u);
    assert(call("SceNetCtl", "sceNetCtlInetGetInfo", 15, 0) == 0x80412107u);

    /* NetCtl callback: IPOBTAINED (3) once per registered inet callback, never DISCONNECTED (1) */
    ncalls = 0;
    assert(call4("SceNetCtl", "sceNetCtlInetRegisterCallback", 0x813074a1u, 0x55, G + 0xB00, 0) == 0);
    assert(call("SceNetCtl", "sceNetCtlCheckCallback", 0, 0) == 0);
    assert(ncalls == 1 && calls[0].entry == 0x813074a1u && calls[0].a0 == 3 && calls[0].a1 == 0x55);   /* cb(event, arg) */
    assert(call("SceNetCtl", "sceNetCtlCheckCallback", 0, 0) == 0);
    assert(ncalls == 1);

    /* NetCheckDialog mode 3: psnModeSucceeded = 1 */
    memset(region + G + 0x500, 0, 0xE0);
    const u32 mode3 = 3;
    memcpy(region + G + 0x500 + 0x50, &mode3, 4);
    assert(call("SceCommonDialog", "sceNetCheckDialogInit", G + 0x500, 0) == 0);
    memset(region + G + 0x600, 0xAA, 0x90);
    assert(call("SceCommonDialog", "sceNetCheckDialogGetResult", G + 0x600, 0) == 0);
    assert(rd32(G + 0x600) == 0 && rd32(G + 0x604) == 1 && region[G + 0x600 + 0x84] == 0xAA);
    assert(call("SceCommonDialog", "sceNetCheckDialogTerm", 0, 0) == 0);
    assert(call("SceNetCtl", "sceNetCtlTerm", 0, 0) == 0);
    hle_guest_call3 = NULL;
}

static void check_username_rules(void) {
    char err[200];
    assert(hle_user_name_check("Bob", err, sizeof err));
    assert(hle_user_name_check("a-b_C9", err, sizeof err));
    assert(hle_user_name_check("0123456789abcdef", err, sizeof err));          /* 16 */
    assert(!hle_user_name_check("ab", err, sizeof err));                       /* too short */
    assert(!hle_user_name_check("0123456789abcdefg", err, sizeof err));        /* 17: refused, never truncated */
    assert(!hle_user_name_check("bad name", err, sizeof err));
    assert(!hle_user_name_check("caf\xc3\xa9x", err, sizeof err));
    assert(!hle_user_name_check("", err, sizeof err) && err[0]);
}

int main(void) {
    check_username_rules();
    setenv("W2048_USERNAME", "envalias01", 1);                                 /* the flag must win over the alias */
    { char e[200]; assert(hle_set_user_name("w2048test01", e, sizeof e)); }
    region = mmap(NULL, 0x100000000ull, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    assert(region != MAP_FAILED);
    ctx.mem = region;
    ctx.tls = 0xA3000000u;
    assert(!online_enabled());
    check_offline_unchanged();
    check_ticket_vector();
    check_ticket_knobs();
    check_online();
    puts("test_np: ok");
    return 0;
}
