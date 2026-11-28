// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

/* Tests for the online-35 additions to net.c: _sceLibcErrnoLoc, the SceNet resolver and sceNetEpoll*. Expected values come
 * from vita-headers (psp2/net/net.h, psp2common/net.h: SceNetEpollEvent 0x20 bytes, EPOLLIN 1 / OUT 2, resolver errors
 * 0x804101DC+) and the BSD errno numbers the SDK maps to 0x80410100 + errno, not from this runtime. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <arpa/inet.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

#include "guest.h"
#include "hle.h"
#include "net.h"

static GuestCtx ctx;
static u8* region;
static int dns_calls;
static char dns_last[256];
static int fake_dns(const char* name, u32* out) {   /* stands for getaddrinfo: counts and records the names that reach it */
    dns_calls++;
    snprintf(dns_last, sizeof dns_last, "%s", name);
    memcpy(out, "\x0a\x09\x08\x07", 4);
    return strstr(name, "nonexistent") == NULL;
}

static u32 call7(const char* lib, const char* name, u32 a0, u32 a1, u32 a2, u32 a3, u32 s0, u32 s1, u32 s2) {
    const HleEntry* e = hle_lookup(lib, name);
    assert(e != NULL);
    const u32 sp = 0x81eff000u;
    ctx.r[0] = a0; ctx.r[1] = a1; ctx.r[2] = a2; ctx.r[3] = a3; ctx.r[13] = sp;
    memcpy(region + sp, &s0, 4); memcpy(region + sp + 4, &s1, 4); memcpy(region + sp + 8, &s2, 4);
    assert(e->impl(&ctx) == 1);
    return ctx.r[0];
}
static u32 call(const char* lib, const char* name, u32 a0, u32 a1, u32 a2, u32 a3) { return call7(lib, name, a0, a1, a2, a3, 0, 0, 0); }
static u32 rd32(u32 at) { u32 v; memcpy(&v, region + at, 4); return v; }
static void wr32(u32 at, u32 v) { memcpy(region + at, &v, 4); }

int main(void) {
    region = mmap(NULL, 0x100000000ull, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    assert(region != MAP_FAILED);
    ctx.mem = region;
    char err[160];
    net_online_reset();
    net_reset();

    /* --- _sceLibcErrnoLoc: one cell per thread TLS block, distinct from sceNetErrnoLoc, stable across calls */
    ctx.tls = 0xA3000000u;
    const u32 e0 = call("SceLibc", "_sceLibcErrnoLoc", 0, 0, 0, 0);
    assert(e0 == 0xA3000000u + 0x10000u - 8);
    assert(call("SceLibc", "_sceLibcErrnoLoc", 0, 0, 0, 0) == e0);
    assert(e0 != call("SceNet", "sceNetErrnoLoc", 0, 0, 0, 0));
    ctx.tls = 0xA3010000u;
    const u32 e1 = call("SceLibc", "_sceLibcErrnoLoc", 0, 0, 0, 0);
    assert(e1 == 0xA3010000u + 0x10000u - 8 && e1 != e0);
    wr32(e1, 22);
    assert(rd32(e0) == 0 && rd32(e1) == 22);          /* writes through one thread's cell do not show in the other's */
    ctx.tls = 0xA3000000u;

    const u32 host = 0x81a00000u, out = 0x81a00100u, aton = 0x81a00200u, errp = 0x81a00300u;
    strcpy((char*)region + host, "wipeout2048.muis.online.scee.com");

    /* --- SceRtc ticks: u64 microseconds since 0001-01-01 (Unix time + 62135596800 s); SceDateTime = 6 x u16 + u32 */
    {
        const u32 tk = 0x81a02000u, dt = 0x81a02100u;
        assert(call("SceRtcUser", "sceRtcGetCurrentTick", 0, 0, 0, 0) == 0x80251001u);          /* NULL: INVALID_POINTER */
        assert(call("SceRtcUser", "sceRtcGetCurrentTick", tk, 0, 0, 0) == 0);
        u64 a, b;
        memcpy(&a, region + tk, 8);
        assert(a >= (62135596800ull + 1735689600ull) * 1000000ull);                              /* offline: 2025-01-01 + guest clock */
        assert(call("SceRtcUser", "sceRtcGetCurrentTick", tk, 0, 0, 0) == 0);
        memcpy(&b, region + tk, 8);
        assert(b >= a);
        /* known values: Unix 0 = 1970-01-01, Unix 1700000000.123456 = 2023-11-14 22:13:20.123456, 2024-02-29 12:00:00 */
        const struct { u64 unix_us; u16 y, mo, d, h, mi, s; u32 us; } v[] = {
            {0ull, 1970, 1, 1, 0, 0, 0, 0}, {1700000000123456ull, 2023, 11, 14, 22, 13, 20, 123456},
            {1709208000000000ull, 2024, 2, 29, 12, 0, 0, 0}, {1735689599999999ull, 2024, 12, 31, 23, 59, 59, 999999}};
        for (unsigned i = 0; i < sizeof v / sizeof v[0]; i++) {
            const u64 t = (62135596800ull * 1000000ull) + v[i].unix_us;
            memcpy(region + tk, &t, 8);
            assert(call("SceRtcUser", "sceRtcSetTick", dt, tk, 0, 0) == 0);
            u16 f[6]; u32 us;
            memcpy(f, region + dt, 12); memcpy(&us, region + dt + 12, 4);
            assert(f[0] == v[i].y && f[1] == v[i].mo && f[2] == v[i].d && f[3] == v[i].h && f[4] == v[i].mi && f[5] == v[i].s && us == v[i].us);
        }
        const u64 first = 0;                                                                      /* tick 0 = 0001-01-01 */
        memcpy(region + tk, &first, 8);
        assert(call("SceRtcUser", "sceRtcSetTick", dt, tk, 0, 0) == 0);
        { u16 f[3]; memcpy(f, region + dt, 6); assert(f[0] == 1 && f[1] == 1 && f[2] == 1); }
    }

    /* --- resolver offline: Create answers a non-zero id; names fail with RESOLVER_ENODNS (0x804101E1), nothing written */
    const u32 rid0 = call("SceNet", "sceNetResolverCreate", host, 0, 0, 0);
    assert((int)rid0 > 0);
    wr32(out, 0xdeadbeef);
    assert(call7("SceNet", "sceNetResolverStartNtoa", rid0, host, out, 10000, 5, 0, 0) == 0x804101E1u);
    assert(rd32(out) == 0);                                       /* the address is zeroed, never half-written */
    assert(call("SceNet", "sceNetResolverGetError", rid0, errp, 0, 0) == 0 && rd32(errp) == 0x804101E1u);
    assert(call7("SceNet", "sceNetResolverStartAton", rid0, out, aton, 64, 10000, 5, 0) == 0x804101E1u);
    assert(call("SceNet", "sceNetResolverDestroy", rid0, 0, 0, 0) == 0);
    assert(call("SceNet", "sceNetResolverDestroy", rid0, 0, 0, 0) == 0x80410109u);    /* EBADF once gone */
    assert(call7("SceNet", "sceNetResolverStartNtoa", rid0, host, out, 0, 0, 0, 0) == 0x80410109u);

    /* --- endpoint syntax (online-56) */
    {
        char hst[256]; u16 prt; char e2[160];
        assert(net_endpoint_parse("192.168.1.50", hst, sizeof hst, &prt, e2, sizeof e2) && strcmp(hst, "192.168.1.50") == 0 && prt == 0);
        assert(net_endpoint_parse("192.168.1.50:10071", hst, sizeof hst, &prt, e2, sizeof e2) && strcmp(hst, "192.168.1.50") == 0 && prt == 10071);
        assert(!net_endpoint_parse("my.server.net", hst, sizeof hst, &prt, e2, sizeof e2) && strstr(e2, "IPv4") != NULL);   /* host names are refused */
        assert(!net_endpoint_parse("my.server.net:10071", hst, sizeof hst, &prt, e2, sizeof e2));
        assert(!net_endpoint_parse("localhost", hst, sizeof hst, &prt, e2, sizeof e2));
        assert(!net_endpoint_parse("1.2.3", hst, sizeof hst, &prt, e2, sizeof e2) && !net_endpoint_parse("256.1.1.1", hst, sizeof hst, &prt, e2, sizeof e2));
        assert(net_endpoint_parse("127.0.0.1:65535", hst, sizeof hst, &prt, e2, sizeof e2) && prt == 65535);
        assert(!net_endpoint_parse("", hst, sizeof hst, &prt, e2, sizeof e2) && e2[0] != 0);
        assert(!net_endpoint_parse(NULL, hst, sizeof hst, &prt, e2, sizeof e2));
        assert(!net_endpoint_parse("1.2.3.4:0", hst, sizeof hst, &prt, e2, sizeof e2));
        assert(!net_endpoint_parse("1.2.3.4:65536", hst, sizeof hst, &prt, e2, sizeof e2));
        assert(!net_endpoint_parse("1.2.3.4:abc", hst, sizeof hst, &prt, e2, sizeof e2));
        assert(!net_endpoint_parse("1.2.3.4:", hst, sizeof hst, &prt, e2, sizeof e2));
        assert(!net_endpoint_parse(":10071", hst, sizeof hst, &prt, e2, sizeof e2));
        assert(!net_endpoint_parse("1.2.3.4:1:2", hst, sizeof hst, &prt, e2, sizeof e2));            /* IPv6 / two colons */
        assert(!net_endpoint_parse("1.2.3.4/24", hst, sizeof hst, &prt, e2, sizeof e2));
        assert(!net_endpoint_parse("0.0.0.0", hst, sizeof hst, &prt, e2, sizeof e2));
        assert(!net_endpoint_parse("255.255.255.255:1", hst, sizeof hst, &prt, e2, sizeof e2));
        assert(!net_endpoint_parse("http://x", hst, sizeof hst, &prt, e2, sizeof e2));
    }

    /* --- resolver online (online-56): the two Sony names -> their endpoints (--online-muis / --online-svo) or the host DNS (getaddrinfo;
     * a fake here, counted); every other name is refused (ENOHOST, address zeroed) and never reaches the host DNS */
    net_online_enable(1);
    assert(net_online_endpoint(0, "127.0.0.7", err, sizeof err) == 1);
    net_online_set_host_resolver(fake_dns);
    const u32 ra = call("SceNet", "sceNetResolverCreate", host, 0, 0, 0), rb = call("SceNet", "sceNetResolverCreate", host, 0, 0, 0);
    assert((int)ra > 0 && (int)rb > 0 && ra != rb);
    strcpy((char*)region + host, "wipeout2048.muis.online.scee.com");
    wr32(out, 0);
    assert(call7("SceNet", "sceNetResolverStartNtoa", ra, host, out, 0, 0, 0, 0) == 0);
    assert(memcmp(region + out, "\x7f\x00\x00\x07", 4) == 0 && dns_calls == 0);   /* an IPv4 endpoint: no host DNS at all */
    strcpy((char*)region + host, "WipEout2048.Online.Scee.Com.");                   /* SVO without --online-svo: the host DNS (fake 10.9.8.7) */
    assert(call7("SceNet", "sceNetResolverStartNtoa", ra, host, out, 0, 0, 0, 0) == 0);
    assert(memcmp(region + out, "\x0a\x09\x08\x07", 4) == 0 && dns_calls == 1 && strcmp(dns_last, "wipeout2048.online.scee.com") == 0);
    const char* names[] = {"svo.example.invalid", "bbc.co.uk", "localhost", "8.8.8.8", "x", "muis.online.scee.com"};
    for (unsigned i = 0; i < sizeof names / sizeof names[0]; i++) {
        strcpy((char*)region + host, names[i]);
        wr32(out, 0xdeadbeef);
        assert(call7("SceNet", "sceNetResolverStartNtoa", ra, host, out, 0, 0, 0, 0) == 0x804101E6u);   /* ENOHOST */
        assert(rd32(out) == 0);
    }
    assert(dns_calls == 1);                                                          /* the refused names never reached getaddrinfo */
    wr32(errp, 0xdeadbeef);
    assert(call("SceNet", "sceNetResolverGetError", ra, errp, 0, 0) == 0 && rd32(errp) == 0x804101E6u);
    wr32(errp, 0xdeadbeef);
    assert(net_online_endpoint(1, "10.9.8.7:10099", err, sizeof err) == 1);          /* an SVO endpoint with a port: resolves to it, no host DNS */
    strcpy((char*)region + host, "wipeout2048.online.scee.com");
    assert(call7("SceNet", "sceNetResolverStartNtoa", ra, host, out, 0, 0, 0, 0) == 0);
    assert(dns_calls == 1 && memcmp(region + out, "\x0a\x09\x08\x07", 4) == 0);
    strcpy((char*)region + host, "10.9.8.7");                                         /* the endpoint's own address as a name is just another name */
    assert(call7("SceNet", "sceNetResolverStartNtoa", ra, host, out, 0, 0, 0, 0) == 0x804101E6u && dns_calls == 1);
    strcpy((char*)region + host, "wipeout2048.online.scee.com");
    assert(call7("SceNet", "sceNetResolverStartNtoa", ra, host, out, 0, 0, 0, 0) == 0);
    /* connect-port rule: the endpoint's port replaces the game's default for that address only */
    assert(net_online_connect_port(htonl(0x0a090807u), 10062) == 10099);
    assert(net_online_connect_port(htonl(0x0a090807u), 10071) == 10071);             /* MUIS has no port override; also another address */
    assert(net_online_connect_port(htonl(0x0a090808u), 10062) == 10062);
    assert(net_online_connect_port(htonl(0x7f000007u), 10062) == 10062);
    assert(net_online_endpoint(0, "127.0.0.7:12345", err, sizeof err) == 1);
    assert(net_online_connect_port(htonl(0x7f000007u), 10071) == 12345 && net_online_connect_port(htonl(0x7f000007u), 10062) == 10062);
    net_online_endpoint(0, "127.0.0.7", err, sizeof err);
    net_online_set_host_resolver(NULL);
    assert(call("SceNet", "sceNetResolverGetError", ra, errp, 0, 0) == 0 && rd32(errp) == 0);
    assert(call7("SceNet", "sceNetResolverStartAton", ra, out, aton, 64, 0, 0, 0) == 0x804101E6u);   /* ENOHOST: no reverse names */
    assert(call("SceNet", "sceNetResolverDestroy", ra, 0, 0, 0) == 0 && call("SceNet", "sceNetResolverDestroy", rb, 0, 0, 0) == 0);

    /* --- online DNS (online-37): the guest's own resolver sends a standard query (RFC 1035) to <--online>:53; the answer is an A
     * record for the --online address, from <--online>:53. Query = id 0x1234, RD, 1 question "wipeout2048.muis.x" A IN. */
    {
        static const u8 q[] = {0x12, 0x34, 0x01, 0x00, 0, 1, 0, 0, 0, 0, 0, 0,
                               11, 'w', 'i', 'p', 'e', 'o', 'u', 't', '2', '0', '4', '8', 4, 'm', 'u', 'i', 's', 1, 'x', 0, 0, 1, 0, 1};
        u8 rep[128];
        const u32 n = net_dns_reply(q, sizeof q, htonl(0x7f000007u), rep, sizeof rep);
        assert(n == sizeof q + 16);
        assert(rep[0] == 0x12 && rep[1] == 0x34 && (rep[2] & 0x80) && (rep[2] & 1) && rep[3] == 0x80);   /* id, QR, RD, RA, NOERROR */
        assert(rep[4] == 0 && rep[5] == 1 && rep[6] == 0 && rep[7] == 1 && rep[8] == 0 && rep[9] == 0 && rep[10] == 0 && rep[11] == 0);
        assert(memcmp(rep + 12, q + 12, sizeof q - 12) == 0);                                                /* question echoed */
        assert(rep[sizeof q] == 0xc0 && rep[sizeof q + 1] == 0x0c && rep[sizeof q + 3] == 1 && rep[sizeof q + 5] == 1);   /* ptr, A, IN */
        assert(rep[sizeof q + 10] == 0 && rep[sizeof q + 11] == 4 && memcmp(rep + sizeof q + 12, "\x7f\x00\x00\x07", 4) == 0);
        u8 qa[sizeof q]; memcpy(qa, q, sizeof q); qa[sizeof q - 3] = 28;                                     /* AAAA: empty NOERROR */
        assert(net_dns_reply(qa, sizeof qa, htonl(0x7f000007u), rep, sizeof rep) == sizeof q && rep[7] == 0 && rep[3] == 0x80);
        assert(net_dns_reply(q, 10, htonl(1), rep, sizeof rep) == 0);                                        /* truncated */
        assert(net_dns_reply(q, sizeof q, htonl(1), rep, 20) == 0);                                          /* no room */
        assert(net_dns_reply(q, sizeof q, 0, rep, sizeof rep) == sizeof q && rep[3] == 0x83 && rep[7] == 0);   /* addr 0: NXDOMAIN, no answer */
        { char qn[64]; assert(net_dns_qname(q, sizeof q, qn, sizeof qn) == 1 && strcmp(qn, "wipeout2048.muis.x") == 0); }
        u8 resp[sizeof q]; memcpy(resp, q, sizeof q); resp[2] |= 0x80;
        assert(net_dns_reply(resp, sizeof resp, htonl(1), rep, sizeof rep) == 0);                            /* a response is not answered */
        /* through the socket layer: sendto 127.0.0.7:53, recvfrom answers the A record with source 127.0.0.7:53 */
        const u32 dn = 0x81a03000u, dsa = 0x81a03100u, dbuf = 0x81a03200u, dfrom = 0x81a03400u, dfl = 0x81a03440u;
        strcpy((char*)region + dn, "dns");
        const int ds = (int)call("SceNet", "sceNetSocket", dn, 2, 2, 0);                                    /* AF_INET, SOCK_DGRAM */
        assert(ds > 0);
        memset(region + dsa, 0, 16); region[dsa] = 16; region[dsa + 1] = 2;                                  /* 0.0.0.0:0 */
        assert(call("SceNet", "sceNetBind", ds, dsa, 16, 0) == 0);
        memset(region + dsa, 0, 16); region[dsa] = 16; region[dsa + 1] = 2; region[dsa + 3] = 53; memcpy(region + dsa + 4, "\x7f\x00\x00\x07", 4);
        /* the real MUIS name (muis endpoint 127.0.0.7 is still set) */
        u8 qm[96]; u32 ql = 0;
        memcpy(qm, q, 12); ql = 12;
        { const char* nm = "wipeout2048.muis.online.scee.com"; const char* p = nm;
          while (*p) { const char* d = strchr(p, '.'); const size_t l = d ? (size_t)(d - p) : strlen(p);
                       qm[ql++] = (u8)l; memcpy(qm + ql, p, l); ql += (u32)l; p += l + (d ? 1 : 0); } }
        qm[ql++] = 0; qm[ql++] = 0; qm[ql++] = 1; qm[ql++] = 0; qm[ql++] = 1;
        memcpy(region + dbuf, qm, ql);
        assert(call7("SceNet", "sceNetSendto", ds, dbuf, ql, 0, dsa, 16, 0) == ql);
        wr32(dfl, 16);
        const u32 got = call7("SceNet", "sceNetRecvfrom", ds, dbuf + 0x100, 512, 0, dfrom, dfl, 0);
        assert(got == ql + 16);
        assert(region[dbuf + 0x100] == 0x12 && region[dbuf + 0x100 + 3] == 0x80 && region[dbuf + 0x100 + 7] == 1);
        assert(memcmp(region + dbuf + 0x100 + got - 4, "\x7f\x00\x00\x07", 4) == 0);
        assert(region[dfrom + 2] == 0 && region[dfrom + 3] == 53 && memcmp(region + dfrom + 4, "\x7f\x00\x00\x07", 4) == 0);
        assert((int)call7("SceNet", "sceNetRecvfrom", ds, dbuf + 0x100, 512, 0, dfrom, dfl, 0) < 0);       /* nothing else queued */
        /* any other name: NXDOMAIN (rcode 3), no answer, and it never reaches the host DNS */
        const int before = dns_calls;
        memcpy(region + dbuf, q, sizeof q);                                                                 /* "wipeout2048.muis.x" */
        assert(call7("SceNet", "sceNetSendto", ds, dbuf, sizeof q, 0, dsa, 16, 0) == sizeof q);
        wr32(dfl, 16);
        assert(call7("SceNet", "sceNetRecvfrom", ds, dbuf + 0x100, 512, 0, dfrom, dfl, 0) == sizeof q);
        assert(region[dbuf + 0x100 + 3] == 0x83 && region[dbuf + 0x100 + 7] == 0 && dns_calls == before);
        call("SceNet", "sceNetSocketClose", ds, 0, 0, 0);
    }

    /* --- epoll on a loopback TCP pair */
    net_online_reset();
    net_reset();
    const u32 name = 0x81a01000u, sa = 0x81a01100u, sl = 0x81a01180u, evs = 0x81a01200u, cev = 0x81a01400u;
    strcpy((char*)region + name, "t");
    const int lsn = (int)call("SceNet", "sceNetSocket", name, 2, 1, 0);
    assert(lsn > 0);
    memset(region + sa, 0, 16); region[sa] = 16; region[sa + 1] = 2; memcpy(region + sa + 4, "\x7f\x00\x00\x01", 4);   /* 127.0.0.1:0 */
    assert(call("SceNet", "sceNetBind", lsn, sa, 16, 0) == 0);
    assert(call("SceNet", "sceNetListen", lsn, 4, 0, 0) == 0);
    wr32(sl, 16);
    assert(call("SceNet", "sceNetGetsockname", lsn, sa, sl, 0) == 0);
    assert(region[sa + 2] != 0 || region[sa + 3] != 0);                          /* an ephemeral port was assigned */
    const int cli = (int)call("SceNet", "sceNetSocket", name, 2, 1, 0);

    const int ep = (int)call("SceNet", "sceNetEpollCreate", name, 0, 0, 0);
    assert(ep > 0);
    /* control contract */
    memset(region + cev, 0, 0x20);
    wr32(cev, 1);                                                                  /* EPOLLIN */
    const u64 tag_l = 0x1111222233334444ull, tag_c = 0xaabbccdd11223344ull;
    memcpy(region + cev + 0x18, &tag_l, 8);
    assert(call("SceNet", "sceNetEpollControl", ep, 1, lsn, cev) == 0);
    assert(call("SceNet", "sceNetEpollControl", ep, 1, lsn, cev) == 0x80410111u);   /* EEXIST: added twice */
    assert(call("SceNet", "sceNetEpollControl", ep, 1, 9999, cev) == 0x80410109u);  /* EBADF: not a socket */
    assert(call("SceNet", "sceNetEpollControl", 77, 1, lsn, cev) == 0x80410109u);   /* EBADF: not an epoll */
    assert(call("SceNet", "sceNetEpollControl", ep, 3, 12345, 0) == 0x80410102u);   /* ENOENT: del of a stranger */
    assert(call("SceNet", "sceNetEpollControl", ep, 9, lsn, cev) == 0x80410116u);   /* EINVAL: bad op */

    /* nothing pending: zero timeout answers 0 at once, with and without a bounded timeout (no guest thread: bounded host poll) */
    assert((int)call("SceNet", "sceNetEpollWait", ep, evs, 8, 0) == 0);
    assert((int)call("SceNet", "sceNetEpollWait", ep, evs, 8, 20000) == 0);

    /* non-blocking connect -> EINPROGRESS (0x80410124); wait OUT on the client -> ready with SO_ERROR 0 */
    memcpy(region + sa + 4, "\x7f\x00\x00\x01", 4);
    assert(call("SceNet", "sceNetConnect", cli, sa, 16, 0) == 0x80410124u);
    wr32(cev, 2);                                                                  /* EPOLLOUT */
    memcpy(region + cev + 0x18, &tag_c, 8);
    assert(call("SceNet", "sceNetEpollControl", ep, 1, cli, cev) == 0);
    memset(region + evs, 0xee, 0x40);
    int n = (int)call("SceNet", "sceNetEpollWait", ep, evs, 8, 1000000);
    assert(n >= 1);
    int saw_l = 0, saw_c = 0;
    for (int i = 0; i < n; i++) {
        u32 ev = rd32(evs + 0x20u * i); u64 d; memcpy(&d, region + evs + 0x20u * i + 0x18, 8);
        if (d == tag_c) { assert(ev & 2u); saw_c = 1; }
        if (d == tag_l) { assert(ev & 1u); saw_l = 1; }
    }
    assert(saw_c);
    /* listener readable (the handshake completed in the kernel): wait IN with a zero timeout, then accept */
    for (int t = 0; t < 50 && !saw_l; t++) {
        n = (int)call("SceNet", "sceNetEpollWait", ep, evs, 8, 0);
        for (int i = 0; i < n; i++) { u64 d; memcpy(&d, region + evs + 0x20u * i + 0x18, 8); if (d == tag_l) { assert(rd32(evs + 0x20u * i) & 1u); saw_l = 1; } }
        if (!saw_l) usleep(2000);
    }
    assert(saw_l);
    assert(rd32(evs + 4) == 0);                                                    /* the reserved word is zero */
    const u32 acc_a = 0x81a01600u, acc_l = 0x81a01680u;
    wr32(acc_l, 16);
    const int srv = (int)call("SceNet", "sceNetAccept", lsn, acc_a, acc_l, 0);
    assert(srv > 0);
    /* after the accept the listener is quiet; data from the client makes the accepted socket IN-ready */
    assert(call("SceNet", "sceNetEpollControl", ep, 3, lsn, 0) == 0);
    assert(call("SceNet", "sceNetEpollControl", ep, 3, cli, 0) == 0);
    wr32(cev, 1);
    const u64 tag_s = 0x5555ull;
    memcpy(region + cev + 0x18, &tag_s, 8);
    assert(call("SceNet", "sceNetEpollControl", ep, 1, srv, cev) == 0);
    assert((int)call("SceNet", "sceNetEpollWait", ep, evs, 8, 0) == 0);
    strcpy((char*)region + name, "ping");
    assert((int)call("SceNet", "sceNetSend", cli, name, 4, 0) == 4);
    n = 0;
    for (int t = 0; t < 100 && n == 0; t++) { n = (int)call("SceNet", "sceNetEpollWait", ep, evs, 8, 0); if (!n) usleep(2000); }
    assert(n == 1 && (rd32(evs) & 1u));
    { u64 d; memcpy(&d, region + evs + 0x18, 8); assert(d == tag_s); }
    /* a timeout wait with data ready returns at once; MOD changes the data */
    wr32(cev, 1);
    const u64 tag_m = 0x77ull; memcpy(region + cev + 0x18, &tag_m, 8);
    assert(call("SceNet", "sceNetEpollControl", ep, 2, srv, cev) == 0);
    assert((int)call("SceNet", "sceNetEpollWait", ep, evs, 8, 500000) == 1);
    { u64 d; memcpy(&d, region + evs + 0x18, 8); assert(d == tag_m); }
    /* peer close: HUP/IN on the accepted side */
    assert(call("SceNet", "sceNetSocketClose", cli, 0, 0, 0) == 0);
    assert(call("SceNet", "sceNetEpollControl", ep, 3, srv, 0) == 0);
    assert(call("SceNet", "sceNetEpollDestroy", ep, 0, 0, 0) == 0);
    assert(call("SceNet", "sceNetEpollDestroy", ep, 0, 0, 0) == 0x80410109u);
    assert(call("SceNet", "sceNetEpollWait", ep, evs, 8, 0) == 0x80410109u);
    call("SceNet", "sceNetSocketClose", srv, 0, 0, 0);
    call("SceNet", "sceNetSocketClose", lsn, 0, 0, 0);
    puts("test_netres: ok");
    return 0;
}
