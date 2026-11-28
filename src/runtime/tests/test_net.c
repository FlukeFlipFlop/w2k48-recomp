// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

/* Test for the SceNet socket layer (net.c, task-67): the port + vport fold, a loopback UDP round trip through the
 * socket table with realistic guest addresses, loopback-mode broadcast fan-out, EAGAIN with the BSD errno at
 * sceNetErrnoLoc, and the byte-order helpers. The expectations come from Vita3K's p2psocket.cpp (3658 + 3670 =
 * 7328) and the SDK's sockaddr layout, not from this runtime. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

#include "guest.h"
#include "hle.h"
#include "net.h"

static GuestCtx ctx;
static u8* region;
static u32 sp_top = 0x81eff000u;

static u32 call(const char* name, u32 a0, u32 a1, u32 a2, u32 a3, u32 s0, u32 s1) {
    const HleEntry* e = hle_lookup("SceNet", name);
    assert(e != NULL);
    ctx.r[0] = a0; ctx.r[1] = a1; ctx.r[2] = a2; ctx.r[3] = a3;
    ctx.r[13] = sp_top;
    memcpy(region + sp_top, &s0, 4);
    memcpy(region + sp_top + 4, &s1, 4);
    assert(e->impl(&ctx) == 1);
    return ctx.r[0];
}

static void put_addr(u32 at, const char* ip, u16 port, u16 vport) {
    u8* m = region + at;
    memset(m, 0, 16);
    m[0] = 16; m[1] = 2;
    m[2] = port >> 8; m[3] = port & 0xff;
    unsigned a, b, c, d;
    sscanf(ip, "%u.%u.%u.%u", &a, &b, &c, &d);
    m[4] = a; m[5] = b; m[6] = c; m[7] = d;
    m[8] = vport >> 8; m[9] = vport & 0xff;
}

int main(void) {
    region = mmap(NULL, 0x100000000ull, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    assert(region != MAP_FAILED);
    ctx.mem = region;
    ctx.tls = 0xA3000000u;

    /* fold / unfold */
    assert(net_fold_port(3658, 3670) == 7328);
    assert(net_fold_port(3658, 0) == 3658);
    u16 p, v;
    net_unfold_port(7328, &p, &v); assert(p == 3658 && v == 3670);
    net_unfold_port(3658, &p, &v); assert(p == 3658 && v == 0);
    net_unfold_port(3000, &p, &v); assert(p == 3000 && v == 0);
    net_unfold_port(8531, &p, &v); assert(p == 3658 && v == 4873);   /* the keep-alive vport 0x1309 */

    /* byte order */
    assert(call("sceNetHtons", 0xe4a, 0, 0, 0, 0, 0) == 0x4a0e);
    assert(call("sceNetNtohs", 0x4a0e, 0, 0, 0, 0, 0) == 0xe4a);
    assert(call("sceNetHtonl", 0x01020304, 0, 0, 0, 0, 0) == 0x04030201);

    setenv("W2048_ADHOC_ADDR", "127.0.0.2", 1);
    net_reset();
    net_set_peers("127.0.0.3");          /* --adhoc-peers: the broadcast is also sent as unicast to 127.0.0.3 */

    const u32 name = 0x81a00000u, addr = 0x81a00100u, buf = 0x81a00200u, out = 0x81a00400u, from = 0x81a00600u,
              flen = 0x81a00700u, one = 0x81a00800u;
    strcpy((char*)region + name, "test");
    const u32 errno_addr = call("sceNetErrnoLoc", 0, 0, 0, 0, 0, 0);
    assert(errno_addr == 0xA3000000u + 0x10000u - 16);

    /* two P2P sockets: A on 127.0.0.2, B on 127.0.0.3 (the same folded port, different addresses) */
    const int a = (int)call("sceNetSocket", name, 2, 6, 0, 0, 0);
    assert(a > 0);
    u32 onev = 1; memcpy(region + one, &onev, 4);
    assert(call("sceNetSetsockopt", a, 0xffff, 0x1100, one, 4, 0) == 0);       /* SO_NBIO */
    assert(call("sceNetSetsockopt", a, 0xffff, 0x20, one, 4, 0) == 0);          /* SO_BROADCAST */
    put_addr(addr, "0.0.0.0", 3658, 3670);
    assert(call("sceNetBind", a, addr, 16, 0, 0, 0) == 0);

    /* EAGAIN on an empty non-blocking recv, BSD errno 0x23 at the ErrnoLoc address */
    memset(region + errno_addr, 0, 4);
    u32 r = call("sceNetRecvfrom", a, buf, 0x100, 0x80, from, flen);
    assert(r == 0x80410123u);
    u32 e; memcpy(&e, region + errno_addr, 4);
    assert(e == 0x23);

    /* getsockname unfolds the host port back to 3658 / 3670 */
    put_addr(from, "0.0.0.0", 0, 0);
    u32 l = 16; memcpy(region + flen, &l, 4);
    assert(call("sceNetGetsockname", a, from, flen, 0, 0, 0) == 0);
    assert(region[from + 2] == (3658 >> 8) && region[from + 3] == (3658 & 0xff));
    assert(region[from + 8] == (3670 >> 8) && region[from + 9] == (3670 & 0xff));

    /* the peer instance is modelled by a host socket on 127.0.0.3:7328 (a second guest socket in this process would see
     * A's packets as its own: the own-source filter is per process) */
    const int bh = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);
    { const int on1 = 1; setsockopt(bh, SOL_SOCKET, SO_REUSEADDR, &on1, sizeof on1); }
    struct sockaddr_in ba = {.sin_family = AF_INET, .sin_port = htons(7328), .sin_addr.s_addr = inet_addr("127.0.0.3")};
    assert(bind(bh, (struct sockaddr*)&ba, sizeof ba) == 0);

    /* a broadcast from A (--adhoc-peers 127.0.0.3) reaches the peer as unicast from A's address and folded port */
    memcpy(region + buf, "Adhoc-Ping\x01\x02", 12);
    put_addr(addr, "255.255.255.255", 3658, 3670);
    assert(call("sceNetSendto", a, buf, 12, 0, addr, 16) == 12);
    usleep(50000);
    char pk[32]; struct sockaddr_in psrc; socklen_t psl = sizeof psrc;
    assert(recvfrom(bh, pk, sizeof pk, 0, (struct sockaddr*)&psrc, &psl) == 12);
    assert(memcmp(pk, "Adhoc-Ping\x01\x02", 12) == 0);
    assert(psrc.sin_addr.s_addr == inet_addr("127.0.0.2") && ntohs(psrc.sin_port) == 7328);
    /* the subnet broadcast copy came back to A's own twin and is dropped, not delivered */
    memset(region + flen, 0, 4);
    r = call("sceNetRecvfrom", a, out, 0x100, 0x80, from, flen);
    assert(r == 0x80410123u);

    /* unicast from the peer -> A: delivered with the peer's address and unfolded ports; peek, then read */
    struct sockaddr_in aa = {.sin_family = AF_INET, .sin_port = htons(7328), .sin_addr.s_addr = inet_addr("127.0.0.2")};
    assert(sendto(bh, "hello", 5, 0, (struct sockaddr*)&aa, sizeof aa) == 5);
    usleep(50000);
    r = call("sceNetRecvfrom", a, out, 0x100, 2, from, flen);       /* MSG_PEEK */
    assert(r == 5);
    r = call("sceNetRecvfrom", a, out, 0x100, 0, from, flen);
    assert(r == 5);
    assert(region[from + 4] == 127 && region[from + 7] == 3);
    assert(region[from + 2] == (3658 >> 8) && region[from + 3] == (3658 & 0xff));
    assert(region[from + 8] == (3670 >> 8) && region[from + 9] == (3670 & 0xff));
    memcpy(&l, region + flen, 4); assert(l == 16);
    r = call("sceNetRecvfrom", a, out, 0x100, 0x80, from, flen);
    assert(r == 0x80410123u);
    /* guest unicast to the peer */
    put_addr(addr, "127.0.0.3", 3658, 3670);
    assert(call("sceNetSendto", a, buf, 5, 0, addr, 16) == 5);
    usleep(50000);
    assert(recvfrom(bh, pk, sizeof pk, 0, NULL, NULL) == 5);
    close(bh);

    /* SO_TYPE, close, bad id */
    u32 optlen = 0x81a00900u; u32 optval = 0x81a00a00u; u32 four = 4;
    memcpy(region + optlen, &four, 4);
    assert(call("sceNetGetsockopt", a, 0xffff, 0x1008, optval, optlen, 0) == 0);
    memcpy(&e, region + optval, 4); assert(e == 6);
    assert(call("sceNetSocketClose", a, 0, 0, 0, 0, 0) == 0);
    assert(call("sceNetSocketClose", a, 0, 0, 0, 0, 0) == 0x80410109u);   /* EBADF */

    /* coexist mode (task-71): a host socket modelling a patched Vita3K (0.0.0.0:7328, SO_REUSEADDR, SO_BROADCAST)
     * shares the folded port with the guest socket on 127.0.0.2. Linux facts, not this runtime: a broadcast reaches
     * the socket bound to the broadcast address, a unicast to 127.0.0.2 reaches only the specific bind. */
    {
        setenv("W2048_ADHOC_ADDR", "127.0.0.2", 1);
        net_reset();
        net_set_peers("127.0.0.1");
        const int vs = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);
        const int on = 1;
        setsockopt(vs, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);
        setsockopt(vs, SOL_SOCKET, SO_BROADCAST, &on, sizeof on);
        struct sockaddr_in va = {.sin_family = AF_INET, .sin_port = htons(7328), .sin_addr.s_addr = htonl(INADDR_ANY)};
        assert(bind(vs, (struct sockaddr*)&va, sizeof va) == 0);
        const int g = (int)call("sceNetSocket", name, 2, 6, 0, 0, 0);
        assert(g > 0);
        put_addr(addr, "0.0.0.0", 3658, 3670);
        assert(call("sceNetBind", g, addr, 16, 0, 0, 0) == 0);          /* needs SO_REUSEADDR set by coexist mode */
        assert(net_is_own_source(inet_addr("127.0.0.2"), 7328));
        assert(!net_is_own_source(inet_addr("127.0.0.1"), 7328));         /* Vita3K's address, same port */
        assert(!net_is_own_source(inet_addr("127.0.0.2"), 7329));
        struct sockaddr_in to = {.sin_family = AF_INET, .sin_port = htons(7328)};
        char hb[8];
        /* V broadcast -> guest (via the broadcast twin), reported from V's LAN identity (the peer address) */
        to.sin_addr.s_addr = inet_addr("127.255.255.255");
        assert(sendto(vs, "bcast", 5, 0, (struct sockaddr*)&to, sizeof to) == 5);
        usleep(50000);
        memset(region + from, 0, 16);
        r = call("sceNetRecvfrom", g, out, 0x100, 0x80, from, flen);
        assert(r == 5 && memcmp(region + out, "bcast", 5) == 0);
        assert(region[from + 4] == 127 && region[from + 7] == 1);
        while (recv(vs, hb, sizeof hb, 0) >= 0) {}                        /* V's own broadcast comes back to V */
        /* V unicast to the guest address -> guest only */
        to.sin_addr.s_addr = inet_addr("127.0.0.2");
        assert(sendto(vs, "uni", 3, 0, (struct sockaddr*)&to, sizeof to) == 3);
        usleep(50000);
        r = call("sceNetRecvfrom", g, out, 0x100, 0x80, from, flen);
        assert(r == 3 && memcmp(region + out, "uni", 3) == 0);
        assert(recv(vs, hb, sizeof hb, 0) < 0);                           /* V got nothing of it */
        while (recv(vs, hb, sizeof hb, 0) >= 0) {}
        /* guest broadcast -> fan-out unicast to the peer address -> V (on 7328), source 127.0.0.2 */
        memcpy(region + buf, "gb", 2);
        put_addr(addr, "255.255.255.255", 3658, 3670);
        assert(call("sceNetSendto", g, buf, 2, 0, addr, 16) == 2);
        usleep(50000);
        struct sockaddr_in src; socklen_t sl = sizeof src;
        assert(recvfrom(vs, hb, sizeof hb, 0, (struct sockaddr*)&src, &sl) == 2);
        assert(src.sin_addr.s_addr == inet_addr("127.0.0.2") && ntohs(src.sin_port) == 7328);
        /* guest unicast to the peer -> V */
        put_addr(addr, "127.0.0.1", 3658, 3670);
        assert(call("sceNetSendto", g, buf, 2, 0, addr, 16) == 2);
        usleep(50000);
        while (recv(vs, hb, sizeof hb, 0) >= 0) {}                        /* the subnet broadcast reaches V too */
        put_addr(addr, "127.0.0.1", 3658, 3670);
        assert(call("sceNetSendto", g, buf, 2, 0, addr, 16) == 2);
        usleep(50000);
        assert(recvfrom(vs, hb, sizeof hb, 0, NULL, NULL) == 2);
        assert(call("sceNetSocketClose", g, 0, 0, 0, 0, 0) == 0);
        close(vs);
        net_reset();
    }

    /* subnet inference (task-72): 127.0.0.2 lies in lo's 127.0.0.0/8; an explicit /N needs no interface */
    {
        u32 mask, bc, ad; int pre; char ifn[IF_NAMESIZE];
        assert(net_parse_addr_spec("127.0.0.2", &ad, &pre) && pre == -1 && ad == inet_addr("127.0.0.2"));
        assert(net_parse_addr_spec("10.1.2.3/24", &ad, &pre) && pre == 24);
        assert(!net_parse_addr_spec("10.1.2.3/40", &ad, &pre) && !net_parse_addr_spec("nope", &ad, &pre));
        net_subnet_for(inet_addr("127.0.0.2"), -1, &mask, &bc, ifn);
        assert(mask == inet_addr("255.0.0.0") && bc == inet_addr("127.255.255.255") && strcmp(ifn, "lo") == 0);
        assert(net_find_subnet(inet_addr("127.0.0.3"), &mask, ifn) && mask == inet_addr("255.0.0.0"));
        net_subnet_for(inet_addr("192.168.50.7"), 24, &mask, &bc, ifn);
        assert(mask == inet_addr("255.255.255.0") && bc == inet_addr("192.168.50.255"));
        net_subnet_for(inet_addr("127.0.0.2"), 8, &mask, &bc, ifn);
        assert(bc == inet_addr("127.255.255.255"));
        net_subnet_for(inet_addr("203.0.113.9"), 32, &mask, &bc, ifn);
        assert(bc == 0);                                                  /* /32: no broadcast */
    }

    /* --adhoc-addr alone (task-72): bind the alias, a guest broadcast goes to the subnet broadcast address, the
     * sender's own twin drops it, and a second instance on the same address fails with EADDRINUSE */
    {
        net_reset();
        setenv("W2048_ADHOC_ADDR", "127.0.0.2", 1);
        const int rs = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);     /* another instance's twin */
        const int on = 1;
        setsockopt(rs, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);
        struct sockaddr_in ra = {.sin_family = AF_INET, .sin_port = htons(7328), .sin_addr.s_addr = inet_addr("127.255.255.255")};
        assert(bind(rs, (struct sockaddr*)&ra, sizeof ra) == 0);
        const int g = (int)call("sceNetSocket", name, 2, 6, 0, 0, 0);
        put_addr(addr, "0.0.0.0", 3658, 3670);
        assert(call("sceNetBind", g, addr, 16, 0, 0, 0) == 0);
        memcpy(region + one, &onev, 4);
        assert(call("sceNetSetsockopt", g, 0xffff, 0x20, one, 4, 0) == 0);      /* SO_BROADCAST, as the game does */
        struct sockaddr_in sn; socklen_t sl = sizeof sn;
        assert(getsockname(rs, (struct sockaddr*)&sn, &sl) == 0);
        memcpy(region + buf, "bc", 2);
        put_addr(addr, "255.255.255.255", 3658, 3670);
        assert(call("sceNetSendto", g, buf, 2, 0, addr, 16) == 2);
        usleep(50000);
        char hb[8]; struct sockaddr_in src; sl = sizeof src;
        assert(recvfrom(rs, hb, sizeof hb, 0, (struct sockaddr*)&src, &sl) == 2);
        assert(src.sin_addr.s_addr == inet_addr("127.0.0.2") && ntohs(src.sin_port) == 7328);
        assert(call("sceNetRecvfrom", g, out, 0x100, 0x80, from, flen) == 0x80410123u);   /* own twin copy dropped */
        const int g2 = (int)call("sceNetSocket", name, 2, 6, 0, 0, 0);
        put_addr(addr, "0.0.0.0", 3658, 3670);
        assert(call("sceNetBind", g2, addr, 16, 0, 0, 0) == 0x80410130u);                 /* EADDRINUSE */
        close(rs);
        unsetenv("W2048_ADHOC_ADDR");
        net_reset();
    }

    /* deprecated env flags: one warning each, naming the replacement, then ignored */
    {
        net_reset();
        setenv("W2048_ADHOC_PEERS", "127.0.0.3", 1);
        setenv("W2048_ADHOC_COEXIST", "1", 1);
        FILE* f = tmpfile();
        assert(net_warn_deprecated_env(f) == 2);
        assert(net_warn_deprecated_env(f) == 0);
        rewind(f);
        char line[256], all[512] = "";
        while (fgets(line, sizeof line, f)) strcat(all, line);
        fclose(f);
        assert(strstr(all, "W2048_ADHOC_PEERS is deprecated") && strstr(all, "W2048_ADHOC_COEXIST is deprecated"));
        assert(strstr(all, "--adhoc-addr infers the subnet; --adhoc-peers for other subnets"));
        unsetenv("W2048_ADHOC_PEERS"); unsetenv("W2048_ADHOC_COEXIST");
        net_reset();
    }

    /* gmtime / localtime: 2001-09-09 01:46:40 UTC is 1000000000 (a Sunday, yday 251) */
    {
        const u32 tp = 0x81a00b00u;
        const int32_t secs = 1000000000;
        memcpy(region + tp, &secs, 4);
        const HleEntry* g = hle_lookup("SceLibc", "gmtime");
        const HleEntry* lt = hle_lookup("SceLibc", "localtime");
        assert(g && lt);
        ctx.r[0] = tp; assert(lt->impl(&ctx) == 1);
        const u32 tm = ctx.r[0];
        assert(tm >= 0xA3000000u && tm < 0xA3200000u);
        int32_t f[9];
        memcpy(f, region + tm, sizeof f);
        assert(f[0] == 40 && f[1] == 46 && f[2] == 1 && f[3] == 9 && f[4] == 8 && f[5] == 101 && f[6] == 0 && f[7] == 251 && f[8] == 0);
        ctx.r[0] = tp; g->impl(&ctx); assert(ctx.r[0] == tm);
        ctx.r[0] = 0; lt->impl(&ctx); assert(ctx.r[0] == 0);
    }

    printf("test_net: ok\n");
    return 0;
}
