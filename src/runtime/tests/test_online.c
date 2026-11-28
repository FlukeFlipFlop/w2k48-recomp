// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

/* Tests for online mode (online-30): the offline default answers of sceAppUtilDrmOpen/Close and sceNpGetServiceState
 * (Vita3K without the W2048NETWORKPASS add-on and with psn-signed-in off), the `--online` answers, and the IPv4
 * validator. Expected values come from the SDK / Vita3K, not this runtime: SCE_ERROR_ERRNO_ENOENT 0x80010002 (Vita3K
 * io.h:20), SCE_APPUTIL_ERROR_NOT_MOUNTED 0x80100604 (emuenv/app_util.h:161), SceNpServiceState SIGNED_OUT 1, ONLINE 3. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <arpa/inet.h>
#include <sys/mman.h>

#include "guest.h"
#include "hle.h"
#include "net.h"

static GuestCtx ctx;
static u8* region;

static u32 call(const char* lib, const char* name, u32 a0, u32 a1) {
    const HleEntry* e = hle_lookup(lib, name);
    assert(e != NULL);
    ctx.r[0] = a0; ctx.r[1] = a1; ctx.r[13] = 0x81eff000u;
    assert(e->impl(&ctx) == 1);
    return ctx.r[0];
}

static void put_id(u32 at, const char* name) { memset(region + at, 0, 19); strncpy((char*)region + at, name, 16); }

static void check_drm(int online) {
    const u32 pass = 0x81a00100u, d1 = 0x81a00200u, d3 = 0x81a00300u, st = 0x81a00400u;
    put_id(pass, "W2048NETWORKPASS"); /* exactly 16 chars, no NUL inside the 16 bytes */
    put_id(d1, "DLC1W2048PACKAGE");
    put_id(d3, "W2048DLC3PACKAGE");
    assert(call("SceAppUtil", "sceAppUtilDrmOpen", pass, 0) == (online ? 0u : 0x80010002u));
    assert(call("SceAppUtil", "sceAppUtilDrmClose", pass, 0) == (online ? 0u : 0x80100604u));
    assert(call("SceAppUtil", "sceAppUtilDrmOpen", d1, 0) == 0);
    assert(call("SceAppUtil", "sceAppUtilDrmOpen", d3, 0) == 0);
    assert(call("SceAppUtil", "sceAppUtilDrmClose", d1, 0) == 0);
    memset(region + st, 0xAA, 8);
    assert(call("SceNpManager", "sceNpGetServiceState", st, 0) == 0);
    u32 v; memcpy(&v, region + st, 4);
    assert(v == (online ? 3u : 1u));
    assert(region[st + 4] == 0xAA); /* writes exactly one u32 */
}

int main(void) {
    region = mmap(NULL, 0x100000000ull, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    assert(region != MAP_FAILED);
    ctx.mem = region;
    ctx.tls = 0xA3000000u;
    char err[160];

    /* default: disabled */
    assert(!online_enabled() && online_server_addr() == 0);
    check_drm(0);

    /* --online enables; the endpoints are separate (online-56) */
    net_online_enable(1);
    assert(online_enabled() && online_server_addr() == 0 && online_dns_addr() == inet_addr("127.0.0.1"));   /* no endpoint yet */
    check_drm(1);
    assert(net_online_endpoint(0, "127.0.0.1", err, sizeof err) == 1 && online_server_addr() == inet_addr("127.0.0.1"));
    assert(net_online_endpoint(0, "192.168.1.50:10071", err, sizeof err) == 1 && online_server_addr() == inet_addr("192.168.1.50"));

    /* invalid input: refused with a message, state unchanged */
    const char* bad[] = { "", "127.0.0.1.5:", "1.2.3.4/8", "1.2.3.4:0", "1.2.3.4:70000", "1.2.3.4:x", " 1.2.3.4", "1.2.3.4 ", "0.0.0.0",
                          "255.255.255.255", "a:b:c", "ho st", "http://h" };
    for (unsigned i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        err[0] = 0;
        assert(net_online_endpoint(0, bad[i], err, sizeof err) == 0);
        assert(err[0] != 0);
        assert(online_server_addr() == inet_addr("192.168.1.50"));
    }

    /* disable again */
    net_online_reset();
    assert(!online_enabled() && online_server_addr() == 0);
    check_drm(0);
    puts("test_online: ok");
    return 0;
}
