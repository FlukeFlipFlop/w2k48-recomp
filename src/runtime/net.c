// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors
// Parts derived from Vita3K (https://github.com/Vita3K/Vita3K), GPL-2.0-or-later.

/* SceNet sockets on host sockets (task-67, ANOM-082). See net.h and docs/notes/multiplayer-adhoc.md.
 *
 * Contracts from Vita3K (modules/SceNet/SceNet.cpp, net/src/posixsocket.cpp, p2psocket.cpp): a failing call
 * returns 0x80410100 + BSD errno and stores the low byte of that at sceNetErrnoLoc (the game's own error
 * mapper reads BSD numbers there: 0x23 EAGAIN). Layer: Vita3K-compatible on the wire, our runtime on the host.
 *
 * Guest memory is never written by a syscall (GUARDRAILS 74): receives are staged in host memory. */
#define _GNU_SOURCE
#include "net.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <netdb.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#include <poll.h>

#include "memory.h"
#include "thread.h"

#define SCE_NET_SOCK_STREAM 1
#define SCE_NET_SOCK_DGRAM 2
#define SCE_NET_SOCK_DGRAM_P2P 6
#define SCE_NET_SOCK_STREAM_P2P 10
#define SCE_SOL_SOCKET 0xFFFFu
#define SCE_SO_REUSEADDR 0x4
#define SCE_SO_BROADCAST 0x20
#define SCE_SO_REUSEPORT 0x200
#define SCE_SO_ONESBCAST 0x800
#define SCE_SO_SNDBUF 0x1001
#define SCE_SO_RCVBUF 0x1002
#define SCE_SO_SNDTIMEO 0x1005
#define SCE_SO_RCVTIMEO 0x1006
#define SCE_SO_ERROR 0x1007
#define SCE_SO_TYPE 0x1008
#define SCE_SO_NBIO 0x1100
#define SCE_MSG_PEEK 0x2
#define SCE_MSG_DONTWAIT 0x80
#define SCE_ERROR_BASE 0x80410100u
#define SCE_ERROR_EINTERNAL 0x804101CCu
#define BSD_EAGAIN 35
#define SCE_HOST_MAX 255   /* SCE_NET_RESOLVER_HOSTNAME_LEN_MAX */
#define NET_MAX_SOCKS 64
#define NET_MAX_PEERS 8
#define NET_STAGE 65536
#define NET_MAX_TWINS 4
#define NET_MAX_SEEN 16
#define NET_SILENT_SECS 5

typedef struct {
    int used, id, fd, type;
    int nbio, bcast, onesbcast;
    int ntw, tfd[NET_MAX_TWINS];      /* receive-only twin fds bound to subnet broadcast addresses (Linux) */
    u16 host_port;                    /* bound, folded; host order */
    u32 haddr;                        /* bound host address, network order (0: wildcard) */
    u64 sent, rcvd;
    int dns_pending;                  /* synthetic DNS replies looped back to this socket, not yet received (online-37) */
} NetSock;

static struct {
    int loaded;
    int have_addr;                    /* --adhoc-addr / W2048_ADHOC_ADDR given: sockets bind it (one rule, task-72) */
    u32 addr;                         /* host address of this instance, network order */
    u32 mask;                         /* its subnet mask, network order (0xffffffff: unknown) */
    char ifname[IF_NAMESIZE];         /* the interface that owns the subnet, "" when explicit or unknown */
    u32 peers[NET_MAX_PEERS];         /* --adhoc-peers: broadcasts are also sent as unicast to each */
    int npeers;
    u32 local[16];                    /* every IPv4 address of this host: a broadcast from one of them is our own */
    int nlocal;
    u32 bcast;                        /* broadcast address a send to 255.255.255.255 goes to; 0 = none, network order */
    int imitate;                      /* W2048_ADHOC_IMITATE_VITA3K (task-71, test only) */
    u32 twin_bcast[NET_MAX_TWINS];    /* broadcast addresses the receive-only twins bind, network order */
    int ntwin;
} cfg;
static char peers_arg[256];           /* --adhoc-peers, set by net_set_peers; survives cfg_load, cleared by net_reset */
static int dep_warned[2];
static struct { u32 addr; struct timespec last; int silent; } seen[NET_MAX_SEEN];
static int nseen;
static NetSock socks[NET_MAX_SOCKS];
static int next_id = 2;               /* Vita3K's resolver takes the first id */
static int warned_opt[8];
static int exit_hook;
static struct {
    u64 opened, sent, rcvd, own_dropped, would_block, blocking_recv;
    char from[8][24];
    u64 from_n[8];
} stat;

static int trace_on(void) {
    static int on = -1;
    if (on < 0) { const char* e = getenv("W2048_TRACE_NET"); on = (e && e[0] && e[0] != '0'); }
    return on;
}

u16 net_fold_port(u16 port, u16 vport) { return (u16)(port + vport); }

void net_unfold_port(u16 host_port, u16* port, u16* vport) {
    if (host_port > NET_ADHOC_PORT) { *port = NET_ADHOC_PORT; *vport = (u16)(host_port - NET_ADHOC_PORT); }
    else { *port = host_port; *vport = 0; }
}

/* ------------------------------------------------------------------------------- configuration */
static u32 parse_ip(const char* s, u32 fallback) {
    struct in_addr a;
    return (s != NULL && inet_pton(AF_INET, s, &a) == 1) ? a.s_addr : fallback;
}

static int env_on(const char* name) {
    const char* e = getenv(name);
    return e != NULL && e[0] != '\0' && e[0] != '0';
}

/* Always-on [adhoc] info lines (one line each; per-packet detail stays behind W2048_TRACE_NET). */
static void alog(const char* fmt, ...) {
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    fprintf(stderr, "[adhoc] %s\n", line);
}

static const char* ipstr(u32 addr, char* out) {
    inet_ntop(AF_INET, &addr, out, INET_ADDRSTRLEN);
    return out;
}

static const char* errname(int e) {
    const char* n = strerrorname_np(e);
    return n != NULL ? n : "E?";
}

/* One hint per errno that a bind or send can plausibly hit here. */
static const char* hint_for(int e, int is_bind) {
    switch (e) {
    case EADDRINUSE: return "port in use: another instance? give each instance its own --adhoc-addr (e.g. 127.0.0.2 / 127.0.0.3)";
    case EADDRNOTAVAIL: return "that address is not assigned to this host; check --adhoc-addr (127.0.0.0/8 works on Linux without setup)";
    case EACCES: return "permission denied; a broadcast needs SO_BROADCAST";
    case EINVAL: case ENETUNREACH: case EHOSTUNREACH:
        return is_bind ? "bad bind address" : "this source address cannot reach that destination; use --adhoc-peers for a peer on another subnet";
    default: return "see errno";
    }
}

/* ------------------------------------------------------------------------------- online endpoints (online-56)
 * `--online` only enables online mode. The two Sony names the game looks up (E1 MUIS, E13 SVO) go to the user's endpoints
 * (--online-muis / --online-svo) when given and to the host's DNS (getaddrinfo, IPv4) otherwise; any other name is refused
 * (net_online_lookup returns 0, one always-on warning line). docs/notes/hle-abi.md "Online mode". */
#define ONLINE_MUIS_NAME "wipeout2048.muis.online.scee.com"
#define ONLINE_SVO_NAME "wipeout2048.online.scee.com"
typedef struct {
    int set;               /* an endpoint was given */
    char host[256];        /* dotted IPv4 */
    u16 port;              /* 0 = the game's port */
    u16 def_port;          /* the game's port for this endpoint: the one a connect is rewritten from */
    int have_addr;         /* addr is resolved (literal, or a successful getaddrinfo) */
    u32 addr;              /* network order */
} OnlineEp;
static int online_on;
static OnlineEp online_ep[2] = {{0, "", 0, 10071, 0, 0}, {0, "", 0, 10062, 0, 0}};
static int (*online_host_resolver)(const char*, u32*);   /* test hook: replaces getaddrinfo */

static int host_dns(const char* name, u32* out) {
    if (online_host_resolver != NULL) return online_host_resolver(name, out);
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_INET; hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(name, NULL, &hints, &res) != 0 || res == NULL) return 0;
    *out = ((struct sockaddr_in*)res->ai_addr)->sin_addr.s_addr;
    freeaddrinfo(res);
    return 1;
}
void net_online_set_host_resolver(int (*fn)(const char*, u32*)) { online_host_resolver = fn; }

int net_endpoint_parse(const char* spec, char* host, size_t hostsz, u16* port, char* err, size_t errsize) {
    if (spec == NULL || spec[0] == '\0') { snprintf(err, errsize, "empty endpoint (expected IPv4 address, optional :port)"); return 0; }
    char buf[300];
    if (strlen(spec) >= sizeof buf) { snprintf(err, errsize, "endpoint too long"); return 0; }
    strcpy(buf, spec);
    u32 p = 0;
    char* colon = strrchr(buf, ':');
    if (colon != NULL) {
        char* e = NULL;
        if (strchr(buf, ':') != colon) { snprintf(err, errsize, "endpoint \"%.60s\": IPv6 is not supported", spec); return 0; }
        if (colon[1] < '0' || colon[1] > '9') { snprintf(err, errsize, "endpoint \"%.60s\": bad port (expected 1-65535)", spec); return 0; }
        const unsigned long v = strtoul(colon + 1, &e, 10);
        if (*e != '\0' || v < 1 || v > 65535) { snprintf(err, errsize, "endpoint \"%.60s\": bad port (expected 1-65535)", spec); return 0; }
        p = (u32)v;
        *colon = '\0';
    }
    if (buf[0] == '\0') { snprintf(err, errsize, "endpoint \"%.60s\": no host before the port", spec); return 0; }
    struct in_addr a;
    if (inet_pton(AF_INET, buf, &a) != 1) {
        snprintf(err, errsize, "endpoint \"%.60s\": a dotted IPv4 address is required (host names are not supported: the game sends the official name to whatever server it reaches)", spec);
        return 0;
    }
    if (a.s_addr == 0 || a.s_addr == 0xffffffffu) {
        snprintf(err, errsize, "endpoint %.40s is not a server address (0.0.0.0 and 255.255.255.255 are refused)", buf);
        return 0;
    }
    if (strlen(buf) >= hostsz) { snprintf(err, errsize, "endpoint host too long"); return 0; }
    strcpy(host, buf);
    *port = (u16)p;
    return 1;
}

void net_online_enable(int on) { online_on = on != 0; }
void net_online_reset(void) { memset(online_ep, 0, sizeof online_ep); online_ep[0].def_port = 10071; online_ep[1].def_port = 10062; online_on = 0; online_host_resolver = NULL; }

int net_online_endpoint(int which, const char* spec, char* err, size_t errsize) {
    OnlineEp* e = &online_ep[which != 0];
    char host[256]; u16 port;
    if (!net_endpoint_parse(spec, host, sizeof host, &port, err, errsize)) return 0;
    strcpy(e->host, host); e->port = port; e->set = 1; e->have_addr = 0;
    struct in_addr a;
    if (inet_pton(AF_INET, host, &a) == 1) { e->addr = a.s_addr; e->have_addr = 1; }
    return 1;
}

/* The endpoint's IPv4 (network order; always a literal since online-56). */
static int ep_addr(OnlineEp* e, u32* out) {
    if (!e->have_addr) {
        u32 a;
        if (!host_dns(e->host, &a)) return 0;
        e->addr = a; e->have_addr = 1;
    }
    *out = e->addr;
    return 1;
}

int online_enabled(void) { return online_on; }
/* The first configured endpoint's address (network order), 0 when none is configured or it does not resolve. */
u32 online_server_addr(void) {
    u32 a;
    for (int i = 0; i < 2; i++) if (online_ep[i].set && ep_addr(&online_ep[i], &a)) return a;
    return 0;
}
u32 online_dns_addr(void) { const u32 a = online_server_addr(); return a != 0 ? a : htonl(INADDR_LOOPBACK); }

static const char* lower_name(const char* name, char* buf, size_t n) {
    size_t k = 0;
    for (; name[k] != '\0' && k + 1 < n; k++) buf[k] = (char)tolower((unsigned char)name[k]);
    while (k > 0 && buf[k - 1] == '.') k--;
    buf[k] = '\0';
    return buf;
}

int net_online_lookup(const char* name, u32* addr) {
    char nm[SCE_HOST_MAX + 1], ia[INET_ADDRSTRLEN];
    lower_name(name, nm, sizeof nm);
    int which = -1;
    if (strcmp(nm, ONLINE_MUIS_NAME) == 0) which = 0;
    else if (strcmp(nm, ONLINE_SVO_NAME) == 0) which = 1;
    if (which < 0) {
        fprintf(stderr, "[online] warning: lookup of \"%.100s\" refused (only %s and %s resolve in online mode)\n", nm, ONLINE_MUIS_NAME, ONLINE_SVO_NAME);
        return 0;
    }
    OnlineEp* e = &online_ep[which];
    u32 a = 0;
    if (e->set) {
        if (!ep_addr(e, &a)) {
            fprintf(stderr, "[online] warning: %s -> --online-%s %s: the host DNS does not know that name\n", nm, which ? "svo" : "muis", e->host);
            return 0;
        }
        fprintf(stderr, "[online] %s -> %s (--online-%s %s%s)\n", nm, ipstr(a, ia), which ? "svo" : "muis", e->host,
                e->port ? " with port override" : "");
    } else {
        if (!host_dns(nm, &a)) {
            fprintf(stderr, "[online] warning: %s: the host DNS does not know that name (use --online-%s ENDPOINT)\n", nm, which ? "svo" : "muis");
            return 0;
        }
        fprintf(stderr, "[online] %s -> %s (host DNS)\n", nm, ipstr(a, ia));
    }
    *addr = a;
    return 1;
}

/* The port a connect to addr:port really goes to: an endpoint with a port override replaces the game's default port for it
 * (MUIS 10071, SVO 10062) when the destination is its address. If both endpoints share an address the default ports tell them apart. */
u16 net_online_connect_port(u32 addr, u16 port) {
    if (!online_on) return port;
    for (int i = 0; i < 2; i++) {
        u32 a;
        OnlineEp* e = &online_ep[i];
        if (e->set && e->port != 0 && port == e->def_port && ep_addr(e, &a) && a == addr) return e->port;
    }
    return port;
}

/* Dotted quad with an optional /N prefix. Returns 1 on success; *prefix is -1 when absent. */
int net_parse_addr_spec(const char* spec, u32* addr, int* prefix) {
    char buf[64];
    if (spec == NULL || spec[0] == '\0') return 0;
    snprintf(buf, sizeof buf, "%s", spec);
    *prefix = -1;
    char* slash = strchr(buf, '/');
    if (slash != NULL) {
        char* end = NULL;
        const long n = strtol(slash + 1, &end, 10);
        if (end == slash + 1 || *end != '\0' || n < 0 || n > 32) return 0;
        *prefix = (int)n;
        *slash = '\0';
    }
    struct in_addr a;
    if (inet_pton(AF_INET, buf, &a) != 1) return 0;
    *addr = a.s_addr;
    return 1;
}

static u32 prefix_mask(int prefix) { return prefix <= 0 ? 0 : htonl(0xffffffffu << (32 - prefix)); }

/* Subnet inference (the platform part, one function). Linux: getifaddrs, the interface whose subnet contains
 * `addr` (an exact address match wins, then the longest mask). Vita3K does the same per platform
 * (util/src/net_utils.cpp:398-477: getifaddrs on Linux, GetAdaptersInfo on Windows; broadcast = addr | ~mask).
 * Returns 1 and fills *mask (network order) and ifname, 0 if no interface contains addr. */
int net_find_subnet(u32 addr, u32* mask, char ifname[IF_NAMESIZE]) {
    int found = 0, exact = 0;
    u32 best = 0;
    ifname[0] = '\0';
#ifdef _WIN32
    /* Windows (not built here): GetAdaptersInfo, walk IP_ADAPTER_INFO::IpAddressList for the entry whose
     * IpAddress/IpMask contains addr, as Vita3K's net_utils.cpp does. */
    (void)addr; (void)mask;
    return 0;
#else
    struct ifaddrs* list = NULL;
    if (getifaddrs(&list) != 0) return 0;
    for (struct ifaddrs* i = list; i != NULL; i = i->ifa_next) {
        if (i->ifa_addr == NULL || i->ifa_addr->sa_family != AF_INET || i->ifa_netmask == NULL) continue;
        const u32 a = ((struct sockaddr_in*)i->ifa_addr)->sin_addr.s_addr;
        const u32 m = ((struct sockaddr_in*)i->ifa_netmask)->sin_addr.s_addr;
        if ((a & m) != (addr & m)) continue;
        const int ex = (a == addr);
        if (found && (exact > ex || (exact == ex && ntohl(m) <= ntohl(best)))) continue;
        found = 1; exact = ex; best = m;
        snprintf(ifname, IF_NAMESIZE, "%s", i->ifa_name);
    }
    freeifaddrs(list);
    if (found) *mask = best;
    return found;
#endif
}

/* The subnet of `addr`: from /prefix when given, else from the host's interfaces. bcast is 0 when unknown.
 * Pure given an explicit prefix (tests). */
void net_subnet_for(u32 addr, int prefix, u32* mask, u32* bcast, char ifname[IF_NAMESIZE]) {
    ifname[0] = '\0';
    if (prefix >= 0) {
        *mask = prefix_mask(prefix);
        snprintf(ifname, IF_NAMESIZE, "(explicit /%d)", prefix);
    } else if (!net_find_subnet(addr, mask, ifname)) {
        *mask = 0xffffffffu;
        *bcast = 0;
        return;
    }
    *bcast = (*mask == 0xffffffffu) ? 0 : (addr | ~*mask);
}

static void load_peers(const char* peers) {
    char buf[256];
    snprintf(buf, sizeof buf, "%s", peers);
    for (char* save = NULL, *tok = strtok_r(buf, ", ", &save); tok != NULL && cfg.npeers < NET_MAX_PEERS;
         tok = strtok_r(NULL, ", ", &save)) {
        struct in_addr a;
        if (inet_pton(AF_INET, tok, &a) == 1) cfg.peers[cfg.npeers++] = a.s_addr;
        else alog("warning: --adhoc-peers entry '%s' is not an IPv4 address, ignored", tok);
    }
}

static void add_twin_bcast(u32 b) {
    if (b == 0 || cfg.ntwin >= NET_MAX_TWINS) return;
    for (int i = 0; i < cfg.ntwin; i++) if (cfg.twin_bcast[i] == b) return;
    cfg.twin_bcast[cfg.ntwin++] = b;
}

/* W2048_ADHOC_PEERS and W2048_ADHOC_COEXIST are replaced by --adhoc-addr (subnet inferred) and --adhoc-peers.
 * One warning each, then ignored. Returns the number of warnings printed by this call. */
int net_warn_deprecated_env(FILE* out) {
    static const char* const names[2] = {"W2048_ADHOC_PEERS", "W2048_ADHOC_COEXIST"};
    int n = 0;
    for (int i = 0; i < 2; i++) {
        if (getenv(names[i]) == NULL || dep_warned[i]) continue;
        dep_warned[i] = 1;
        fprintf(out, "[adhoc] warning: %s is deprecated and ignored; --adhoc-addr infers the subnet; --adhoc-peers for other subnets\n", names[i]);
        n++;
    }
    return n;
}

void net_set_peers(const char* peers) { snprintf(peers_arg, sizeof peers_arg, "%s", peers != NULL ? peers : ""); }

static void cfg_load(void) {
    if (cfg.loaded) return;
    memset(&cfg, 0, sizeof cfg);
    cfg.loaded = 1;
    net_warn_deprecated_env(stderr);
    cfg.addr = htonl(INADDR_LOOPBACK);
    cfg.mask = 0xffffffffu;
    cfg.bcast = htonl(INADDR_BROADCAST);
    cfg.imitate = env_on("W2048_ADHOC_IMITATE_VITA3K");
    int prefix = -1;
    const char* const spec = getenv("W2048_ADHOC_ADDR");
    if (spec != NULL && spec[0] != '\0') {
        if (net_parse_addr_spec(spec, &cfg.addr, &prefix)) cfg.have_addr = 1;
        else { alog("error: --adhoc-addr '%s' is not A.B.C.D[/N]; falling back to the default (no address)", spec); cfg.addr = htonl(INADDR_LOOPBACK); }
    }
    if (peers_arg[0] != '\0') load_peers(peers_arg);
    struct ifaddrs* list = NULL;
    if (getifaddrs(&list) == 0) {
        for (struct ifaddrs* i = list; i != NULL; i = i->ifa_next)
            if (i->ifa_addr != NULL && i->ifa_addr->sa_family == AF_INET && cfg.nlocal < 16)
                cfg.local[cfg.nlocal++] = ((struct sockaddr_in*)i->ifa_addr)->sin_addr.s_addr;
        freeifaddrs(list);
    }
    char a[INET_ADDRSTRLEN], b[INET_ADDRSTRLEN], plist[160] = "";
    for (int i = 0; i < cfg.npeers; i++) {
        char t[INET_ADDRSTRLEN];
        snprintf(plist + strlen(plist), sizeof plist - strlen(plist), "%s%s", i ? "," : "", ipstr(cfg.peers[i], t));
    }
    if (!cfg.have_addr) {
        /* No address: bind INADDR_ANY as Vita3K does; a send to 255.255.255.255 stays as it is. */
        alog("mode: no --adhoc-addr; sockets bind 0.0.0.0, broadcast 255.255.255.255, peers=%s (a second instance on this host needs its own --adhoc-addr)",
             cfg.npeers ? plist : "none");
    } else {
        u32 bc = 0;
        net_subnet_for(cfg.addr, prefix, &cfg.mask, &bc, cfg.ifname);
        cfg.bcast = bc;
        if (bc == 0) {
            alog("error: no interface contains %s and no /N given; using /32 with no broadcast (give --adhoc-addr A/N, or --adhoc-peers)", ipstr(cfg.addr, a));
        } else {
            alog("mode: addr=%s subnet=%s/%d (%s) broadcast=%s peers=%s%s", ipstr(cfg.addr, a), ipstr(cfg.addr & cfg.mask, b),
                 __builtin_popcount(ntohl(cfg.mask)), cfg.ifname, ipstr(bc, (char[INET_ADDRSTRLEN]){0}), cfg.npeers ? plist : "none",
                 cfg.imitate ? " [imitating Vita3K: wildcard bind]" : "");
        }
        if (!cfg.imitate) {
            add_twin_bcast(cfg.bcast);
            /* A peer on another subnet broadcasts to its own subnet's broadcast address; listen there too. */
            for (int i = 0; i < cfg.npeers; i++) {
                u32 pm, pb, pa = cfg.peers[i];
                char pif[IF_NAMESIZE];
                if (net_find_subnet(pa, &pm, pif)) pb = pa | ~pm; else pb = pa | htonl(0xffu);   /* unknown: its /24 */
                add_twin_bcast(pb);
            }
        }
    }
}

/* A received packet is ours only if its source is one of our own sockets (address AND port). The wide
 * any-local-address broadcast filter would also drop a patched Vita3K on the same host. */
int net_is_own_source(u32 addr, u16 host_port) {
    for (int i = 0; i < NET_MAX_SOCKS; i++)
        if (socks[i].used && socks[i].host_port == host_port && host_port != 0 && socks[i].haddr == addr) return 1;
    return 0;
}

static void epoll_resolver_reset(void);

void net_reset(void) {
    epoll_resolver_reset();
    for (int i = 0; i < NET_MAX_SOCKS; i++)
        if (socks[i].used) { close(socks[i].fd); for (int t = 0; t < socks[i].ntw; t++) close(socks[i].tfd[t]); }
    memset(socks, 0, sizeof socks);
    memset(&cfg, 0, sizeof cfg);
    memset(&stat, 0, sizeof stat);
    memset(warned_opt, 0, sizeof warned_opt);
    memset(dep_warned, 0, sizeof dep_warned);
    memset(seen, 0, sizeof seen);
    nseen = 0;
    peers_arg[0] = '\0';
    next_id = 2;
}

/* The ad-hoc connect (Vita3K's adhoc_thread completion) finished: the address the guest is told. */
void net_log_connected(void) {
    cfg_load();
    char a[INET_ADDRSTRLEN];
    alog("ad-hoc connect complete: sceNetCtlAdhocGetInAddr reports %s", ipstr(cfg.have_addr ? cfg.addr : htonl(INADDR_LOOPBACK), a));
}

/* ------------------------------------------------------------------------------- helpers */
static u32 arg(GuestCtx* c, int i) {
    if (i < 4) return c->r[i];
    u32 v;
    memcpy(&v, c->mem + c->r[13] + (u32)(i - 4) * 4u, sizeof v);
    return v;
}

static int span(u32 addr, u32 len) { return addr != 0 && (u64)addr + len <= GUEST_MEMORY_SIZE; }

u32 net_errno_addr(const GuestCtx* c) {
    const u32 t = c->tls;
    const u32 base = (t >= GUEST_TLS_BASE && t < GUEST_TLS_BASE + GUEST_TLS_SIZE) ? t : GUEST_TLS_BASE;
    return base + GUEST_TLS_STRIDE - 16;
}

static int host_to_bsd(int e) {
    switch (e) {
    case EAGAIN: return BSD_EAGAIN;
    case EINPROGRESS: return 36; case EALREADY: return 37; case ENOTSOCK: return 38;
    case EDESTADDRREQ: return 39; case EMSGSIZE: return 40; case EPROTOTYPE: return 41;
    case ENOPROTOOPT: return 42; case EPROTONOSUPPORT: return 43; case EOPNOTSUPP: return 45;
    case EAFNOSUPPORT: return 47; case EADDRINUSE: return 48; case EADDRNOTAVAIL: return 49;
    case ENETDOWN: return 50; case ENETUNREACH: return 51; case ENETRESET: return 52;
    case ECONNABORTED: return 53; case ECONNRESET: return 54; case ENOBUFS: return 55;
    case EISCONN: return 56; case ENOTCONN: return 57; case ETIMEDOUT: return 60;
    case ECONNREFUSED: return 61; case ELOOP: return 62; case ENAMETOOLONG: return 63;
    case EHOSTUNREACH: return 65; case ENOTEMPTY: return 66;
    case EPERM: case ENOENT: case ESRCH: case EINTR: case EIO: case ENXIO: case E2BIG: case EBADF:
    case ENOMEM: case EACCES: case EFAULT: case EBUSY: case EEXIST: case EINVAL: case ENFILE:
    case EMFILE: case EPIPE: return e;
    default: return -1;
    }
}

static int last_bsd;
static int fail_bsd(GuestCtx* c, int bsd) {
    last_bsd = bsd;
    const u32 code = bsd < 0 ? SCE_ERROR_EINTERNAL : SCE_ERROR_BASE + (u32)bsd;
    const u32 loc = net_errno_addr(c);
    const int v = (int)(code & 0xff);
    memcpy(c->mem + loc, &v, sizeof v);
    c->r[0] = code;
    return 1;
}

static int fail_host(GuestCtx* c) { return fail_bsd(c, host_to_bsd(errno)); }
static int ret(GuestCtx* c, long v) { c->r[0] = (u32)v; return 1; }

static NetSock* find(int id) {
    for (int i = 0; i < NET_MAX_SOCKS; i++) if (socks[i].used && socks[i].id == id) return &socks[i];
    return NULL;
}

static int is_p2p(const NetSock* s) { return s->type == SCE_NET_SOCK_DGRAM_P2P || s->type == SCE_NET_SOCK_STREAM_P2P; }
static int is_dgram(const NetSock* s) { return s->type == SCE_NET_SOCK_DGRAM || s->type == SCE_NET_SOCK_DGRAM_P2P; }

typedef struct { u16 port, vport; u32 addr; } SceAddr;   /* host-order ports, network-order address */

static int read_addr(GuestCtx* c, u32 p, SceAddr* a) {
    if (!span(p, 16)) return 0;
    const u8* m = c->mem + p;
    a->port = (u16)((m[2] << 8) | m[3]);
    memcpy(&a->addr, m + 4, 4);
    a->vport = (u16)((m[8] << 8) | m[9]);
    return 1;
}

static void write_addr(GuestCtx* c, u32 p, const NetSock* s, const struct sockaddr_in* h) {
    u16 port = ntohs(h->sin_port), vport = 0;
    if (is_p2p(s)) net_unfold_port(port, &port, &vport);
    u8* m = c->mem + p;
    memset(m, 0, 16);
    m[0] = 16; m[1] = 2;
    m[2] = (u8)(port >> 8); m[3] = (u8)port;
    memcpy(m + 4, &h->sin_addr.s_addr, 4);
    m[8] = (u8)(vport >> 8); m[9] = (u8)vport;
}

static struct sockaddr_in host_addr(u32 addr, u16 port) {
    struct sockaddr_in h;
    memset(&h, 0, sizeof h);
    h.sin_family = AF_INET;
    h.sin_port = htons(port);
    h.sin_addr.s_addr = addr;
    return h;
}

static void ip_str(u32 addr, u16 port, char* out, size_t n) {
    const u8* b = (const u8*)&addr;
    snprintf(out, n, "%u.%u.%u.%u:%u", b[0], b[1], b[2], b[3], port);
}

static void trace(const char* call, const NetSock* s, const char* peer, u32 len, const u8* data, long result) {
    if (!trace_on()) return;
    char hex[2 * 1024 + 4] = "";
    static u32 nbytes;
    if (!nbytes) { const char* e = getenv("W2048_TRACE_NET_BYTES"); nbytes = e ? (u32)atoi(e) : 16; if (nbytes < 1) nbytes = 16; if (nbytes > 1024) nbytes = 1024; }
    for (u32 i = 0; data != NULL && i < len && i < nbytes; i++) snprintf(hex + i * 2, 3, "%02x", data[i]);
    char res[24];
    if (result < 0) snprintf(res, sizeof res, "err_bsd%d", host_to_bsd(errno)); else snprintf(res, sizeof res, "%ld", result);
    fprintf(stderr, "[net] %s sid=%d type=%d host_port=%u%s%s len=%u data=%s -> %s\n", call, s ? s->id : -1,
            s ? s->type : -1, s ? s->host_port : 0, peer ? " peer=" : "", peer ? peer : "", len, hex, res);
}

static void summary(void) {
    fprintf(stderr, "[net] summary: sockets opened %llu, packets sent %llu, received %llu, own broadcasts dropped %llu, "
            "would-block %llu, blocking recvs answered EAGAIN %llu\n",
            (unsigned long long)stat.opened, (unsigned long long)stat.sent, (unsigned long long)stat.rcvd,
            (unsigned long long)stat.own_dropped, (unsigned long long)stat.would_block,
            (unsigned long long)stat.blocking_recv);
    for (int i = 0; i < 8 && stat.from[i][0]; i++)
        fprintf(stderr, "[net] summary: received from %s x%llu\n", stat.from[i], (unsigned long long)stat.from_n[i]);
    for (int i = 0; i < NET_MAX_SOCKS; i++)
        if (socks[i].used)
            fprintf(stderr, "[net] summary: open sid=%d type=%d host_port=%u sent=%llu rcvd=%llu\n", socks[i].id,
                    socks[i].type, socks[i].host_port, (unsigned long long)socks[i].sent,
                    (unsigned long long)socks[i].rcvd);
}

static void note_from(u32 addr, u16 port) {
    char key[24];
    ip_str(addr, port, key, sizeof key);
    for (int i = 0; i < 8; i++) {
        if (!stat.from[i][0]) { snprintf(stat.from[i], sizeof stat.from[i], "%s", key); stat.from_n[i] = 1; return; }
        if (strcmp(stat.from[i], key) == 0) { stat.from_n[i]++; return; }
    }
}

static void warn_once(int slot, const char* what, u32 a, u32 b) {
    if (slot < 0 || slot >= 8 || warned_opt[slot] || !trace_on()) return;
    warned_opt[slot] = 1;
    fprintf(stderr, "[net] note: %s (0x%x, 0x%x), answered as documented\n", what, a, b);
}

/* ------------------------------------------------------------------------------- imports */
static int h_socket(GuestCtx* c) {
    cfg_load();
    const int type = (int)arg(c, 2);
    const int dom = (int)arg(c, 1);
    if (dom != 2) return fail_bsd(c, 47);
    int host_type;
    switch (type) {
    case SCE_NET_SOCK_STREAM: case SCE_NET_SOCK_STREAM_P2P: host_type = SOCK_STREAM; break;
    case SCE_NET_SOCK_DGRAM: case SCE_NET_SOCK_DGRAM_P2P: host_type = SOCK_DGRAM; break;
    default: return fail_bsd(c, 43);
    }
    NetSock* s = NULL;
    for (int i = 0; i < NET_MAX_SOCKS && s == NULL; i++) if (!socks[i].used) s = &socks[i];
    if (s == NULL) return fail_bsd(c, 24);
    const int fd = socket(AF_INET, host_type | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return fail_host(c);
    if (host_type == SOCK_DGRAM) { const int one = 1; setsockopt(fd, IPPROTO_IP, IP_PKTINFO, &one, sizeof one); }
    /* SO_REUSEADDR on every P2P socket, as vita3k-adhoc-reuseaddr.patch does, so a patched Vita3K can share the port.
     * One exception: with --adhoc-addr and no --adhoc-peers there is no Vita3K to share with, and an exclusive bind
     * is what reports a second instance on the same address (UDP with REUSEADDR on both would bind silently). */
    if ((type == SCE_NET_SOCK_DGRAM_P2P || type == SCE_NET_SOCK_STREAM_P2P) && (!cfg.have_addr || cfg.npeers > 0 || cfg.imitate)) {
        const int one = 1;
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    }
    memset(s, 0, sizeof *s);
    s->used = 1; s->id = next_id++; s->fd = fd; s->type = type;
    stat.opened++;
    if (trace_on() && !exit_hook) { exit_hook = 1; atexit(summary); }
    trace("sceNetSocket", s, NULL, 0, NULL, s->id);
    return ret(c, s->id);
}

static int h_close(GuestCtx* c) {
    NetSock* s = find((int)arg(c, 0));
    if (s == NULL) return fail_bsd(c, 9);
    trace("sceNetSocketClose", s, NULL, 0, NULL, 0);
    close(s->fd);
    for (int t = 0; t < s->ntw; t++) close(s->tfd[t]);
    s->used = 0;
    return ret(c, 0);
}

static int h_bind(GuestCtx* c) {
    cfg_load();
    NetSock* s = find((int)arg(c, 0));
    SceAddr a;
    if (s == NULL) return fail_bsd(c, 9);
    if (!read_addr(c, arg(c, 1), &a)) return fail_bsd(c, 14);
    const u16 hp = is_p2p(s) ? net_fold_port(a.port, a.vport) : a.port;
    /* INADDR_ANY: with --adhoc-addr the socket binds that address (so two instances can share the folded port);
     * without it, INADDR_ANY as Vita3K, so a LAN broadcast reaches the socket. The imitation switch keeps the
     * wildcard. */
    const int alias = a.addr == 0 && cfg.have_addr && !cfg.imitate;
    const u32 haddr = alias ? cfg.addr : a.addr;
    struct sockaddr_in h = host_addr(haddr, hp);
    char gs[24], hs[24], ia[INET_ADDRSTRLEN];
    snprintf(gs, sizeof gs, "%s", ipstr(a.addr, ia));
    ip_str(haddr, hp, hs, sizeof hs);
    if (bind(s->fd, (struct sockaddr*)&h, sizeof h) < 0) {
        const int e = errno;
        alog("bind sid=%d guest %s:%u/%u -> host %s FAILED: %s (%s)", s->id, gs, a.port, a.vport, hs, errname(e), hint_for(e, 1));
        trace("sceNetBind", s, NULL, 0, NULL, -1);
        errno = e;
        return fail_host(c);
    }
    socklen_t n = sizeof h;
    s->host_port = (getsockname(s->fd, (struct sockaddr*)&h, &n) == 0) ? ntohs(h.sin_port) : hp;
    s->haddr = haddr;
    char twins[128] = "";
    if (alias && is_dgram(s)) {
        /* Receive-only twins on the subnet broadcast address(es): a socket bound to a unicast address gets no
         * broadcasts. Linux only (binding a broadcast address is not portable). */
        for (int i = 0; i < cfg.ntwin && s->ntw < NET_MAX_TWINS; i++) {
            const int bfd = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
            if (bfd < 0) continue;
            const int one = 1;
            setsockopt(bfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
            setsockopt(bfd, IPPROTO_IP, IP_PKTINFO, &one, sizeof one);
            struct sockaddr_in bh = host_addr(cfg.twin_bcast[i], s->host_port);
            char ts[24];
            ip_str(cfg.twin_bcast[i], s->host_port, ts, sizeof ts);
            if (bind(bfd, (struct sockaddr*)&bh, sizeof bh) == 0) {
                s->tfd[s->ntw++] = bfd;
                snprintf(twins + strlen(twins), sizeof twins - strlen(twins), "%s%s", twins[0] ? "," : "", ts);
            } else {
                const int e = errno;
                alog("bind sid=%d twin %s FAILED: %s (%s)", s->id, ts, errname(e), hint_for(e, 1));
                close(bfd);
            }
        }
    }
    char peer[24];
    ip_str(h.sin_addr.s_addr, s->host_port, peer, sizeof peer);
    alog("bind sid=%d guest %s:%u/%u -> host %s%s%s", s->id, gs, a.port, a.vport, peer, twins[0] ? ", twin " : "", twins);
    trace("sceNetBind", s, peer, 0, NULL, 0);
    return ret(c, 0);
}

/* A send to 255.255.255.255 goes to the subnet broadcast address (from --adhoc-addr; Vita3K: the interface's) unless
 * SO_ONESBCAST is set, in which case it is sent to 255.255.255.255 itself, as Vita3K's sceNetSendto does
 * (SceNet.cpp:585). With --adhoc-peers it is also sent as unicast to each peer on the same folded port. If the
 * subnet is unknown (no broadcast address), only the peers get it. */
static void send_fail_log(int e, const char* what, u32 dst, u16 hp) {
    const int slot = e & 7;
    static int count[8];
    if (count[slot]++ != 0 && (count[slot] & 0xff) != 0) return;   /* first, then once per 256 */
    char ia[INET_ADDRSTRLEN];
    alog("%s to %s:%u FAILED: %s (%s)", what, ipstr(dst, ia), hp, errname(e), hint_for(e, 0));
}

int net_dns_qname(const u8* q, u32 qlen, char* name, size_t cap) {
    if (qlen < 17 || (q[2] & 0x80) != 0 || ((q[2] >> 3) & 0xf) != 0 || q[4] != 0 || q[5] != 1) return -1;
    u32 i = 12; size_t n = 0;
    while (i < qlen && q[i] != 0) {
        const u32 l = q[i];
        if ((l & 0xc0) != 0 || i + l + 1 >= qlen || n + l + 2 > cap) return -1;
        if (n > 0) name[n++] = '.';
        memcpy(name + n, q + i + 1, l); n += l; i += l + 1;
    }
    if (i + 5 > qlen) return -1;
    name[n] = '\0';
    return (q[i + 1] << 8) | q[i + 2];
}

u32 net_dns_reply(const u8* q, u32 qlen, u32 addr, u8* out, u32 cap) {
    if (qlen < 17 || (q[2] & 0x80) != 0 || ((q[2] >> 3) & 0xf) != 0) return 0;   /* a response, or not a standard query */
    if (q[4] != 0 || q[5] != 1) return 0;                                          /* exactly one question */
    u32 i = 12;
    while (i < qlen && q[i] != 0) { if ((q[i] & 0xc0) != 0 || i + q[i] + 1 >= qlen) return 0; i += q[i] + 1u; }
    if (i + 5 > qlen) return 0;
    const u32 qend = i + 5;                                                        /* root label + qtype + qclass */
    const int is_a = q[i + 1] == 0 && q[i + 2] == 1 && q[i + 3] == 0 && q[i + 4] == 1;
    const int nx = is_a && addr == 0;                                              /* addr 0: NXDOMAIN (a refused name) */
    const u32 need = qend + ((is_a && !nx) ? 16u : 0u);
    if (need > cap) return 0;
    memcpy(out, q, qend);
    out[2] = (u8)(0x80 | 0x01 | (q[2] & 0x78)) ; out[3] = nx ? 0x83 : 0x80;           /* QR, RD echoed, RA; RCODE 0, or 3 (NXDOMAIN) */
    out[6] = 0; out[7] = (is_a && !nx) ? 1 : 0; out[8] = out[9] = out[10] = out[11] = 0;
    if (is_a && !nx) {
        static const u8 rr[] = {0xc0, 0x0c, 0, 1, 0, 1, 0, 0, 0, 60, 0, 4};       /* name ptr, A, IN, TTL 60, rdlen 4 */
        memcpy(out + qend, rr, sizeof rr);
        memcpy(out + qend + sizeof rr, &addr, 4);
    }
    return need;
}

static int online_trace_on(void);
/* Online DNS: a UDP send to port 53 never leaves the host; the reply is looped back through the socket's own host fd
 * (so poll/epoll/recv all see it) and recv_common restores the source (online address, port 53). */
static int dns_loopback(NetSock* s, const u8* data, u32 len, const SceAddr* to) {
    if (!online_enabled() || !is_dgram(s) || to->port != 53 || s->host_port == 0) return 0;
    u8 reply[512];
    char qn[256];
    const int qt = net_dns_qname(data, len, qn, sizeof qn);
    if (qt < 0) return 0;
    u32 addr = 1;                                      /* non-A queries: an empty NOERROR answer */
    if (qt == 1 && !net_online_lookup(qn, &addr)) addr = 0;   /* refused or unknown: NXDOMAIN */
    const u32 n = net_dns_reply(data, len, addr, reply, sizeof reply);
    if (n == 0) return 0;
    struct sockaddr_in h = host_addr(s->haddr != 0 ? s->haddr : htonl(INADDR_LOOPBACK), s->host_port);
    if (sendto(s->fd, reply, n, MSG_NOSIGNAL | MSG_DONTWAIT, (struct sockaddr*)&h, sizeof h) < 0) return 0;
    s->dns_pending++;
    return 1;
}

static int send_to(GuestCtx* c, NetSock* s, const u8* data, u32 len, int flags, const SceAddr* to, const char* call) {
    if (dns_loopback(s, data, len, to)) {
        char peer[24];
        ip_str(to->addr, to->port, peer, sizeof peer);
        s->sent++; stat.sent++;
        trace(call, s, peer, len, data, len);
        if (online_trace_on()) fprintf(stderr, "[online] DNS query on sid=%d answered locally\n", s->id);
        return ret(c, len);
    }
    const int hflags = MSG_NOSIGNAL | ((flags & SCE_MSG_DONTWAIT) ? MSG_DONTWAIT : 0);
    const u16 hp = is_p2p(s) ? net_fold_port(to->port, to->vport) : to->port;
    long res = -1;
    int err = 0;
    char peer[24];
    ip_str(to->addr, hp, peer, sizeof peer);
    if (to->addr == htonl(INADDR_BROADCAST)) {
        u32 dst = s->onesbcast ? to->addr : cfg.bcast;
        if (dst != 0) {
            struct sockaddr_in h = host_addr(dst, hp);
            const long r = sendto(s->fd, data, len, hflags, (struct sockaddr*)&h, sizeof h);
            if (r >= 0) res = r; else { err = errno; send_fail_log(err, "broadcast", dst, hp); }
        } else if (cfg.npeers == 0) {
            res = len;                    /* no broadcast address and no peers: nothing can receive it (logged at start) */
        }
        for (int i = 0; i < cfg.npeers; i++) {
            struct sockaddr_in h = host_addr(cfg.peers[i], hp);
            const long r = sendto(s->fd, data, len, hflags, (struct sockaddr*)&h, sizeof h);
            if (r >= 0) res = r; else if (res < 0) { err = errno; send_fail_log(err, "peer send", cfg.peers[i], hp); }
        }
    } else {
        struct sockaddr_in h = host_addr(to->addr, hp);
        res = sendto(s->fd, data, len, hflags, (struct sockaddr*)&h, sizeof h);
        if (res < 0) { err = errno; send_fail_log(err, "send", to->addr, hp); }
    }
    if (res < 0) {
        trace(call, s, peer, len, data, -1);
        errno = err;
        return fail_host(c);
    }
    s->sent++; stat.sent++;
    trace(call, s, peer, len, data, res);
    return ret(c, res);
}

static int h_sendto(GuestCtx* c) {
    cfg_load();
    NetSock* s = find((int)arg(c, 0));
    const u32 buf = arg(c, 1), len = arg(c, 2), flags = arg(c, 3), to = arg(c, 4);
    if (s == NULL) return fail_bsd(c, 9);
    if (len > NET_STAGE || (len != 0 && !span(buf, len))) return fail_bsd(c, 14);
    static u8 stage[NET_STAGE];
    memcpy(stage, c->mem + buf, len);
    if (to == 0) {
        const long r = send(s->fd, stage, len, MSG_NOSIGNAL);
        if (r < 0) { trace("sceNetSend", s, NULL, len, stage, -1); return fail_host(c); }
        s->sent++; stat.sent++;
        trace("sceNetSend", s, NULL, len, stage, r);
        return ret(c, r);
    }
    SceAddr a;
    if (!read_addr(c, to, &a)) return fail_bsd(c, 14);
    return send_to(c, s, stage, len, (int)flags, &a, "sceNetSendto");
}

static int h_send(GuestCtx* c) {
    NetSock* s = find((int)arg(c, 0));
    const u32 buf = arg(c, 1), len = arg(c, 2);
    if (s == NULL) return fail_bsd(c, 9);
    if (len > NET_STAGE || (len != 0 && !span(buf, len))) return fail_bsd(c, 14);
    static u8 stage[NET_STAGE];
    memcpy(stage, c->mem + buf, len);
    const long r = send(s->fd, stage, len, MSG_NOSIGNAL);
    if (r < 0) { trace("sceNetSend", s, NULL, len, stage, -1); return fail_host(c); }
    s->sent++; stat.sent++;
    trace("sceNetSend", s, NULL, len, stage, r);
    return ret(c, r);
}

/* sceNetSendmsg(sid, SceNetMsghdr*, flags): name, namelen, iov, iovlen, control... (7 words, 32-bit). */
static int h_sendmsg(GuestCtx* c) {
    cfg_load();
    NetSock* s = find((int)arg(c, 0));
    const u32 msg = arg(c, 1), flags = arg(c, 2);
    if (s == NULL) return fail_bsd(c, 9);
    if (!span(msg, 28)) return fail_bsd(c, 14);
    u32 name, iov, iovlen;
    memcpy(&name, c->mem + msg, 4);
    memcpy(&iov, c->mem + msg + 8, 4);
    memcpy(&iovlen, c->mem + msg + 12, 4);
    if (iovlen > 64 || (iovlen != 0 && !span(iov, iovlen * 8))) return fail_bsd(c, 14);
    static u8 stage[NET_STAGE];
    u32 total = 0;
    for (u32 i = 0; i < iovlen; i++) {
        u32 base, l;
        memcpy(&base, c->mem + iov + i * 8, 4);
        memcpy(&l, c->mem + iov + i * 8 + 4, 4);
        if (l == 0) continue;
        if (total + l > NET_STAGE || !span(base, l)) return fail_bsd(c, 40);
        memcpy(stage + total, c->mem + base, l);
        total += l;
    }
    if (name == 0) {
        const long r = send(s->fd, stage, total, MSG_NOSIGNAL);
        if (r < 0) { trace("sceNetSendmsg", s, NULL, total, stage, -1); return fail_host(c); }
        s->sent++; stat.sent++;
        trace("sceNetSendmsg", s, NULL, total, stage, r);
        return ret(c, r);
    }
    SceAddr a;
    if (!read_addr(c, name, &a)) return fail_bsd(c, 14);
    return send_to(c, s, stage, total, (int)flags, &a, "sceNetSendmsg");
}

static int is_own_addr(u32 a) {
    if (a == cfg.addr) return 1;
    for (int i = 0; i < cfg.nlocal; i++) if (cfg.local[i] == a) return 1;
    return 0;
}

static int is_bcast_dest(u32 dst) { return dst == htonl(INADDR_BROADCAST) || (cfg.bcast != htonl(INADDR_BROADCAST) && dst == cfg.bcast); }

/* [adhoc] peer lines: the first packet from each new source address, and a peer silent for more than 5 s. */
static void note_peer(const NetSock* s, u32 addr, u32 len) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    char ia[INET_ADDRSTRLEN];
    for (int i = 0; i < nseen; i++) {
        if (seen[i].addr != addr) continue;
        if (seen[i].silent) { alog("peer %s is talking again", ipstr(addr, ia)); seen[i].silent = 0; }
        seen[i].last = now;
        return;
    }
    if (nseen < NET_MAX_SEEN) { seen[nseen].addr = addr; seen[nseen].last = now; nseen++; }
    alog("first packet from peer %s (sid=%d, %u bytes)", ipstr(addr, ia), s->id, len);
}

static void check_silent(void) {
    if (nseen == 0) return;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    for (int i = 0; i < nseen; i++) {
        if (seen[i].silent || now.tv_sec - seen[i].last.tv_sec <= NET_SILENT_SECS) continue;
        char ia[INET_ADDRSTRLEN];
        alog("peer %s silent for more than %d s", ipstr(seen[i].addr, ia), NET_SILENT_SECS);
        seen[i].silent = 1;
    }
}

static int recv_common(GuestCtx* c, const char* call, int with_from) {
    cfg_load();
    check_silent();
    NetSock* s = find((int)arg(c, 0));
    const u32 buf = arg(c, 1), len = arg(c, 2), flags = arg(c, 3), from = with_from ? arg(c, 4) : 0, fromlen = with_from ? arg(c, 5) : 0;
    if (s == NULL) return fail_bsd(c, 9);
    if (len != 0 && !span(buf, len)) return fail_bsd(c, 14);
    static u8 stage[NET_STAGE];
    struct sockaddr_in src;
    long n = -1;
    int rfd = s->fd;
    for (int tries = 0; tries < 32; tries++) {
        char ctl[128];
        struct iovec iov = {stage, len > NET_STAGE ? NET_STAGE : len};
        struct msghdr m;
        memset(&m, 0, sizeof m);
        m.msg_name = &src; m.msg_namelen = sizeof src;
        m.msg_iov = &iov; m.msg_iovlen = 1;
        m.msg_control = ctl; m.msg_controllen = sizeof ctl;
        const int rflags = ((flags & SCE_MSG_PEEK) ? MSG_PEEK : 0) | ((flags & SCE_MSG_DONTWAIT) ? MSG_DONTWAIT : 0);
        rfd = s->fd;
        n = recvmsg(rfd, &m, rflags);
        for (int t = 0; n < 0 && errno == EAGAIN && t < s->ntw; t++) {     /* merge the broadcast twins */
            rfd = s->tfd[t];
            m.msg_namelen = sizeof src; m.msg_controllen = sizeof ctl;
            n = recvmsg(rfd, &m, rflags);
        }
        if (n < 0) break;
        if (s->dns_pending > 0 && src.sin_port == htons(s->host_port)) {
            if (!(flags & SCE_MSG_PEEK)) s->dns_pending--;                                  /* the looped-back DNS reply: its source is the DNS server */
            src.sin_addr.s_addr = online_dns_addr();
            src.sin_port = htons(53);
            break;
        }
        /* Our own broadcast comes back to us on a LAN: drop it (SceNetCtl.cpp:338 does the same for discovery). */
        int own_bcast = 0;
        if (is_dgram(s) && cfg.imitate) {
            own_bcast = (src.sin_addr.s_addr == cfg.addr);       /* SceNetCtl.cpp:338: drop our own netAddr */
        } else if (is_dgram(s) && cfg.have_addr) {
            own_bcast = net_is_own_source(src.sin_addr.s_addr, ntohs(src.sin_port));
            /* --adhoc-peers only: a unicast from a Vita3K on this host to our alias address leaves its socket with
             * the loopback source (route-chosen); its identity to the game is its LAN address (the one its
             * broadcasts carry). */
            if (!own_bcast && cfg.npeers > 0 && (src.sin_addr.s_addr & 0xffu) == 127u && src.sin_addr.s_addr != cfg.addr &&
                (cfg.peers[0] & 0xffu) != 127u)
                src.sin_addr.s_addr = cfg.peers[0];
        } else if (is_dgram(s) && is_own_addr(src.sin_addr.s_addr)) {
            for (struct cmsghdr* cm = CMSG_FIRSTHDR(&m); cm != NULL; cm = CMSG_NXTHDR(&m, cm)) {
                if (cm->cmsg_level == IPPROTO_IP && cm->cmsg_type == IP_PKTINFO) {
                    struct in_pktinfo pi;
                    memcpy(&pi, CMSG_DATA(cm), sizeof pi);
                    own_bcast = is_bcast_dest(pi.ipi_addr.s_addr);
                }
            }
        }
        if (!own_bcast) break;
        stat.own_dropped++;
        if (flags & SCE_MSG_PEEK) { char t[1]; recv(rfd, t, 1, 0); }   /* consume what was only peeked */
        n = -1; errno = EAGAIN;
    }
    if (n < 0) {
        const int e = errno;
        if (e == EAGAIN) {
            stat.would_block++;
            if (!s->nbio && !(flags & SCE_MSG_DONTWAIT)) {
                if (!stat.blocking_recv++ && trace_on())
                    fprintf(stderr, "[net] note: a blocking recv on sid=%d found no data; answered EAGAIN, not waiting\n", s->id);
            }
        }
        if (trace_on() && e != EAGAIN) trace(call, s, NULL, len, NULL, -1);
        else if (trace_on() && stat.would_block <= 8) trace(call, s, NULL, len, NULL, -1);
        errno = e;
        return fail_host(c);
    }
    if (n > 0) memcpy(c->mem + buf, stage, (size_t)n);
    char peer[24];
    ip_str(src.sin_addr.s_addr, ntohs(src.sin_port), peer, sizeof peer);
    if (from != 0 && span(from, 16) && (n > 0 || is_dgram(s))) write_addr(c, from, s, &src);
    if (from != 0 && fromlen != 0 && span(fromlen, 4)) { const u32 sixteen = 16; memcpy(c->mem + fromlen, &sixteen, 4); }
    if (!(flags & SCE_MSG_PEEK)) { s->rcvd++; stat.rcvd++; note_from(src.sin_addr.s_addr, ntohs(src.sin_port)); note_peer(s, src.sin_addr.s_addr, (u32)n); }
    trace(call, s, peer, (u32)n, stage, n);
    return ret(c, n);
}

static int h_recvfrom(GuestCtx* c) { return recv_common(c, "sceNetRecvfrom", 1); }
static int h_recv(GuestCtx* c) { return recv_common(c, "sceNetRecv", 0); }

static int h_setsockopt(GuestCtx* c) {
    NetSock* s = find((int)arg(c, 0));
    const u32 level = arg(c, 1), opt = arg(c, 2), val = arg(c, 3), vlen = arg(c, 4);
    if (opt == 0x40000) return ret(c, 0);
    if (s == NULL) return fail_bsd(c, 9);
    int v = 0;
    if (vlen >= 4 && span(val, 4)) memcpy(&v, c->mem + val, 4);
    int r = 0;
    if (level == SCE_SOL_SOCKET) {
        switch (opt) {
        case SCE_SO_NBIO: s->nbio = v != 0; break;       /* the host fd is O_NONBLOCK regardless */
        case SCE_SO_BROADCAST: s->bcast = v != 0; r = setsockopt(s->fd, SOL_SOCKET, SO_BROADCAST, &v, sizeof v); break;
        case SCE_SO_ONESBCAST: s->onesbcast = v != 0; r = setsockopt(s->fd, SOL_SOCKET, SO_BROADCAST, &v, sizeof v); break;
        case SCE_SO_REUSEADDR: r = setsockopt(s->fd, SOL_SOCKET, SO_REUSEADDR, &v, sizeof v); break;
        case SCE_SO_REUSEPORT: r = setsockopt(s->fd, SOL_SOCKET, SO_REUSEPORT, &v, sizeof v); break;
        case SCE_SO_SNDBUF: r = setsockopt(s->fd, SOL_SOCKET, SO_SNDBUF, &v, sizeof v); break;
        case SCE_SO_RCVBUF: r = setsockopt(s->fd, SOL_SOCKET, SO_RCVBUF, &v, sizeof v); break;
        case SCE_SO_RCVTIMEO: case SCE_SO_SNDTIMEO: break;   /* recv never blocks here */
        default: warn_once(0, "sceNetSetsockopt SOL_SOCKET option unhandled", opt, (u32)v); break;
        }
    } else if (level == 6 && opt == 1) {
        r = setsockopt(s->fd, IPPROTO_TCP, TCP_NODELAY, &v, sizeof v);
    } else {
        warn_once(1, "sceNetSetsockopt level/option unhandled", level, opt);
    }
    if (trace_on()) {
        char t[32];
        snprintf(t, sizeof t, "level=0x%x opt=0x%x", level, opt);
        trace("sceNetSetsockopt", s, t, 4, (const u8*)&v, r < 0 ? -1 : 0);
    }
    if (r < 0) return fail_host(c);
    return ret(c, 0);
}

static int h_getsockopt(GuestCtx* c) {
    NetSock* s = find((int)arg(c, 0));
    const u32 level = arg(c, 1), opt = arg(c, 2), val = arg(c, 3), lenp = arg(c, 4);
    if (s == NULL) return fail_bsd(c, 9);
    if (!span(val, 4) || !span(lenp, 4)) return fail_bsd(c, 14);
    int v = 0;
    if (level == SCE_SOL_SOCKET) {
        switch (opt) {
        case SCE_SO_TYPE: v = s->type; break;
        case SCE_SO_NBIO: v = s->nbio; break;
        case SCE_SO_BROADCAST: v = s->bcast; break;
        case SCE_SO_ONESBCAST: v = s->onesbcast; break;
        case SCE_SO_ERROR: {
            int e = 0; socklen_t n = sizeof e;
            getsockopt(s->fd, SOL_SOCKET, SO_ERROR, &e, &n);
            v = e == 0 ? 0 : host_to_bsd(e);
            break;
        }
        default: warn_once(2, "sceNetGetsockopt option unhandled", opt, 0); break;
        }
    } else {
        warn_once(3, "sceNetGetsockopt level unhandled", level, opt);
    }
    memcpy(c->mem + val, &v, 4);
    const u32 four = 4;
    memcpy(c->mem + lenp, &four, 4);
    trace("sceNetGetsockopt", s, NULL, 4, (const u8*)&v, 0);
    return ret(c, 0);
}

static int sockname(GuestCtx* c, int peer) {
    NetSock* s = find((int)arg(c, 0));
    const u32 addr = arg(c, 1), lenp = arg(c, 2);
    if (s == NULL) return fail_bsd(c, 9);
    if (!span(addr, 16) || !span(lenp, 4)) return fail_bsd(c, 22);
    struct sockaddr_in h;
    socklen_t n = sizeof h;
    const int r = peer ? getpeername(s->fd, (struct sockaddr*)&h, &n) : getsockname(s->fd, (struct sockaddr*)&h, &n);
    if (r < 0) return fail_host(c);
    write_addr(c, addr, s, &h);
    const u32 sixteen = 16;
    memcpy(c->mem + lenp, &sixteen, 4);
    char p[24];
    ip_str(h.sin_addr.s_addr, ntohs(h.sin_port), p, sizeof p);
    trace(peer ? "sceNetGetpeername" : "sceNetGetsockname", s, p, 0, NULL, 0);
    return ret(c, 0);
}
static int h_getsockname(GuestCtx* c) { return sockname(c, 0); }
static int h_getpeername(GuestCtx* c) { return sockname(c, 1); }

static int h_shutdown(GuestCtx* c) {
    NetSock* s = find((int)arg(c, 0));
    if (s == NULL) return fail_bsd(c, 9);
    const int r = shutdown(s->fd, (int)arg(c, 1));
    trace("sceNetShutdown", s, NULL, 0, NULL, r);
    return r < 0 ? fail_host(c) : ret(c, 0);
}

static int h_connect(GuestCtx* c) {
    cfg_load();
    NetSock* s = find((int)arg(c, 0));
    SceAddr a;
    if (s == NULL) return fail_bsd(c, 9);
    if (!read_addr(c, arg(c, 1), &a)) return fail_bsd(c, 14);
    struct sockaddr_in h = host_addr(a.addr, is_p2p(s) ? net_fold_port(a.port, a.vport) : net_online_connect_port(a.addr, a.port));
    const int r = connect(s->fd, (struct sockaddr*)&h, sizeof h);
    char p[24];
    ip_str(a.addr, ntohs(h.sin_port), p, sizeof p);
    trace("sceNetConnect", s, p, 0, NULL, r < 0 ? -1 : 0);
    return r < 0 ? fail_host(c) : ret(c, 0);
}

static int h_listen(GuestCtx* c) {
    NetSock* s = find((int)arg(c, 0));
    if (s == NULL) return fail_bsd(c, 9);
    const int r = listen(s->fd, (int)arg(c, 1));
    trace("sceNetListen", s, NULL, 0, NULL, r);
    return r < 0 ? fail_host(c) : ret(c, 0);
}

static int h_accept(GuestCtx* c) {
    NetSock* s = find((int)arg(c, 0));
    const u32 addr = arg(c, 1), lenp = arg(c, 2);
    if (s == NULL) return fail_bsd(c, 9);
    NetSock* n = NULL;
    for (int i = 0; i < NET_MAX_SOCKS && n == NULL; i++) if (!socks[i].used) n = &socks[i];
    if (n == NULL) return fail_bsd(c, 24);
    struct sockaddr_in h;
    socklen_t hl = sizeof h;
    const int fd = accept4(s->fd, (struct sockaddr*)&h, &hl, SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (fd < 0) { trace("sceNetAccept", s, NULL, 0, NULL, -1); return fail_host(c); }
    memset(n, 0, sizeof *n);
    n->used = 1; n->id = next_id++; n->fd = fd; n->type = s->type; n->host_port = s->host_port;
    if (addr != 0 && span(addr, 16)) write_addr(c, addr, n, &h);
    if (lenp != 0 && span(lenp, 4)) { const u32 sixteen = 16; memcpy(c->mem + lenp, &sixteen, 4); }
    trace("sceNetAccept", n, NULL, 0, NULL, n->id);
    return ret(c, n->id);
}

static int h_errno_loc(GuestCtx* c) { return ret(c, net_errno_addr(c)); }
static int h_htons(GuestCtx* c) { const u32 v = c->r[0] & 0xffff; return ret(c, ((v & 0xff) << 8) | (v >> 8)); }
static int h_htonl(GuestCtx* c) { return ret(c, __builtin_bswap32(c->r[0])); }

static int h_inet_pton(GuestCtx* c) {
    const u32 af = arg(c, 0), src = arg(c, 1), dst = arg(c, 2);
    if (af != 2) return fail_bsd(c, 47);
    if (!span(src, 1) || !span(dst, 4)) return fail_bsd(c, 14);
    char text[64];
    size_t i = 0;
    while (i + 1 < sizeof text && (u64)src + i < GUEST_MEMORY_SIZE && c->mem[src + i] != 0) { text[i] = (char)c->mem[src + i]; i++; }
    text[i] = 0;
    struct in_addr a;
    if (inet_pton(AF_INET, text, &a) != 1) return fail_bsd(c, 22);
    memcpy(c->mem + dst, &a, 4);
    return ret(c, 1);
}

static int h_inet_ntop(GuestCtx* c) {
    const u32 af = arg(c, 0), src = arg(c, 1), dst = arg(c, 2), size = arg(c, 3);
    if (af != 2 || !span(src, 4) || !span(dst, size)) { fail_bsd(c, 47); c->r[0] = 0; return 1; }
    if (inet_ntop(AF_INET, c->mem + src, (char*)c->mem + dst, size) == NULL) { fail_bsd(c, 47); c->r[0] = 0; return 1; }
    return ret(c, dst);
}

/* ------------------------------------------------------------------------------- libc errno (online-35)
 * `_sceLibcErrnoLoc()` (SceLibc, newlib's `__errno`): the address of the calling thread's `errno`. The guest's own libcurl
 * wrapper (0x81318436) stores the SceNet error it converted through it. One 4-byte cell per guest thread in the thread's TLS
 * block (the reserved tail of the 64 KB slot, 8 bytes below the top; sceNetErrnoLoc's own word is 16 below, gmtime's struct tm
 * below that), zeroed with the block, so threads never share one. No other SceLibc call sets errno, so this is the only writer. */
static int h_libc_errno_loc(GuestCtx* c) {
    const u32 t = c->tls;
    const u32 base = (t >= GUEST_TLS_BASE && t < GUEST_TLS_BASE + GUEST_TLS_SIZE) ? t : GUEST_TLS_BASE;
    return ret(c, base + GUEST_TLS_STRIDE - 8);
}

/* ------------------------------------------------------------------------------- resolver (online-35)
 * sceNetResolverCreate(name, param, flags) -> rid, StartNtoa(rid, host, SceNetInAddr*, timeout, retry, flags),
 * StartAton(rid, const SceNetInAddr*, host*, len, timeout, retry, flags), GetError(rid, int*), Destroy(rid) (vita-headers
 * psp2/net/net.h). Ruling (online-56): with `--online` the two Sony names resolve to --online-muis / --online-svo, or through the host
 * DNS without them; every other name is ENOHOST and logged (net_online_lookup); the answer is synchronous (the guest's flags are 0). Offline (no --online) a console without a link has no
 * DNS server: StartNtoa/StartAton fail with SCE_NET_ERROR_RESOLVER_ENODNS (0x804101E1, "no DNS server"; vita-headers
 * psp2common/net.h; INFERRED as the code a console without a network returns - Vita3K itself asks the host). Create still
 * answers a non-zero id (libcurl treats 0 as failure, and Vita3K's fake id is non-zero). Resolver ids start at 0x7000 so they
 * can be registered in an epoll set next to socket ids (the game's doResolverAton/Ntoa do) without colliding with them. */
#define RESOLVER_ID_BASE 0x7000
#define NET_MAX_RESOLVERS 16
#define SCE_NET_ERROR_RESOLVER_ENODNS 0x804101E1u
#define SCE_NET_ERROR_RESOLVER_ENOHOST 0x804101E6u
static struct { int used; u32 last; } resolvers[NET_MAX_RESOLVERS];
static int resolver_next;

static int online_trace_on(void) {
    static int on = -1;
    if (on < 0) on = getenv("W2048_TRACE_ONLINE") != NULL;
    return on;
}

static int resolver_slot(int rid) {
    const int i = rid - RESOLVER_ID_BASE;
    return (i >= 0 && i < NET_MAX_RESOLVERS && resolvers[i].used) ? i : -1;
}

static int h_resolver_create(GuestCtx* c) {
    for (int n = 0; n < NET_MAX_RESOLVERS; n++) {
        const int i = (resolver_next + n) % NET_MAX_RESOLVERS;
        if (resolvers[i].used) continue;
        resolvers[i].used = 1; resolvers[i].last = 0;
        resolver_next = i + 1;
        if (online_trace_on()) {
            char nm[32]; u32 p = c->r[0]; size_t k = 0;
            while (p != 0 && k + 1 < sizeof nm && (u64)p + k < GUEST_MEMORY_SIZE && c->mem[p + k]) { nm[k] = (char)c->mem[p + k]; k++; }
            nm[k] = 0;
            fprintf(stderr, "[online] sceNetResolverCreate(\"%s\") -> %d\n", nm, RESOLVER_ID_BASE + i);
        }
        return ret(c, RESOLVER_ID_BASE + i);
    }
    return fail_bsd(c, 24);
}

static int h_resolver_destroy(GuestCtx* c) {
    const int i = resolver_slot((int)c->r[0]);
    if (i < 0) return fail_bsd(c, 9);
    resolvers[i].used = 0;
    return ret(c, 0);
}

static int h_resolver_get_error(GuestCtx* c) {
    const int i = resolver_slot((int)c->r[0]);
    const u32 out = c->r[1];
    if (i < 0) return fail_bsd(c, 9);
    if (out != 0 && span(out, 4)) memcpy(c->mem + out, &resolvers[i].last, 4);   /* user-space store */
    return ret(c, 0);
}

static int h_resolver_start_ntoa(GuestCtx* c) {
    const int i = resolver_slot((int)arg(c, 0));
    const u32 host = arg(c, 1), out = arg(c, 2);
    if (i < 0) return fail_bsd(c, 9);
    char name[SCE_HOST_MAX + 1];
    size_t k = 0;
    while (host != 0 && k < SCE_HOST_MAX && (u64)host + k < GUEST_MEMORY_SIZE && c->mem[host + k]) { name[k] = (char)c->mem[host + k]; k++; }
    name[k] = 0;
    if (host == 0 || !span(out, 4)) { resolvers[i].last = SCE_ERROR_BASE + 22; return fail_bsd(c, 22); }
    if (!online_enabled()) {
        memset(c->mem + out, 0, 4);
        resolvers[i].last = SCE_NET_ERROR_RESOLVER_ENODNS;
        c->r[0] = SCE_NET_ERROR_RESOLVER_ENODNS;
        return 1;
    }
    u32 addr = 0;                               /* network order = the SceNetInAddr's bytes */
    if (!net_online_lookup(name, &addr)) {      /* any other name (or an unresolvable endpoint): not found; the warning is logged there */
        memset(c->mem + out, 0, 4);
        resolvers[i].last = SCE_NET_ERROR_RESOLVER_ENOHOST;
        c->r[0] = SCE_NET_ERROR_RESOLVER_ENOHOST;
        return 1;
    }
    memcpy(c->mem + out, &addr, 4);
    resolvers[i].last = 0;
    return ret(c, 0);
}

static int h_resolver_start_aton(GuestCtx* c) {
    const int i = resolver_slot((int)arg(c, 0));
    if (i < 0) return fail_bsd(c, 9);
    /* No reverse DNS exists in the server universe: there is no name to give back. */
    const u32 e = online_enabled() ? SCE_NET_ERROR_RESOLVER_ENOHOST : SCE_NET_ERROR_RESOLVER_ENODNS;
    resolvers[i].last = e;
    if (online_trace_on() && online_enabled()) fprintf(stderr, "[online] sceNetResolverStartAton -> ENOHOST\n");
    c->r[0] = e;
    return 1;
}

/* ------------------------------------------------------------------------------- epoll (online-35)
 * sceNetEpollCreate(name, flags) -> eid, Control(eid, op 1 ADD / 2 MOD / 3 DEL, id, SceNetEpollEvent*), Wait(eid, events*,
 * maxevents, timeout us; 0 = poll, -1 = forever) -> count, Destroy(eid). SceNetEpollEvent is 0x20 bytes: events u32 @0,
 * reserved @4, system[4] @8, data u64 @0x18 (vita-headers net.h); events IN 1, OUT 2, ERR 8, HUP 0x10. Level-triggered
 * over the host sockets (net.c's own table, always O_NONBLOCK). Errors are 0x80410100 + BSD errno: EBADF 9, EEXIST 17 (add
 * twice), ENOENT 2, EINVAL 22 (Vita3K epoll.cpp / SceNet.cpp). Ids in a set are socket ids or resolver ids; a resolver id is
 * accepted (synchronous answers, so it never becomes ready, as Vita3K's stub) and a socket that was closed is skipped.
 *
 * Wait never blocks the host thread: poll(0); if nothing is ready and the timeout allows, the guest thread sleeps in 1 ms
 * slices (guest_thread_delay, like sceKernelDelayThread) and re-polls until the deadline. Where the scheduler runs the
 * thread block by block (no fibers) the sleep ends the import: the guest sees a 0-event wait early (a spurious timeout its
 * caller's own deadline loop absorbs). With no guest thread at all (unit tests) a bounded host poll of at most 200 ms is used. */
#define NET_MAX_EPOLLS 16
#define NET_EPOLL_MAX_EVENTS 64
#define SCE_NET_EPOLLIN 1u
#define SCE_NET_EPOLLOUT 2u
#define SCE_NET_EPOLLERR 8u
#define SCE_NET_EPOLLHUP 0x10u
#define EPOLL_SLICE_US 1000u
typedef struct { int used, id; u32 events; u64 data; } EpollEntry;
typedef struct { int used; EpollEntry e[NET_MAX_SOCKS + NET_MAX_RESOLVERS]; } NetEpoll;
static NetEpoll epolls[NET_MAX_EPOLLS];
static int next_eid = 1;

static NetEpoll* find_epoll(int eid) {
    if (eid <= 0) return NULL;
    for (int i = 0; i < NET_MAX_EPOLLS; i++) if (epolls[i].used == eid) return &epolls[i];
    return NULL;
}
static EpollEntry* find_entry(NetEpoll* ep, int id) {
    for (size_t i = 0; i < sizeof ep->e / sizeof ep->e[0]; i++) if (ep->e[i].used && ep->e[i].id == id) return &ep->e[i];
    return NULL;
}

static int h_epoll_create(GuestCtx* c) {
    for (int i = 0; i < NET_MAX_EPOLLS; i++) {
        if (epolls[i].used) continue;
        memset(&epolls[i], 0, sizeof epolls[i]);
        epolls[i].used = next_eid++;
        return ret(c, epolls[i].used);
    }
    return fail_bsd(c, 24);
}

static int h_epoll_destroy(GuestCtx* c) {
    NetEpoll* ep = find_epoll((int)c->r[0]);
    if (ep == NULL) return fail_bsd(c, 9);
    ep->used = 0;
    return ret(c, 0);
}

static int h_epoll_control(GuestCtx* c) {
    NetEpoll* ep = find_epoll((int)arg(c, 0));
    const u32 op = arg(c, 1), evp = arg(c, 3);
    const int id = (int)arg(c, 2);
    if (ep == NULL) return fail_bsd(c, 9);
    u32 events = 0;
    u64 data = 0;
    if (op != 3) {
        if (!span(evp, 0x20)) return fail_bsd(c, 22);
        memcpy(&events, c->mem + evp, 4);
        memcpy(&data, c->mem + evp + 0x18, 8);
    }
    EpollEntry* en = find_entry(ep, id);
    switch (op) {
    case 1:
        if (find(id) == NULL && resolver_slot(id) < 0) return fail_bsd(c, 9);
        if (en != NULL) return fail_bsd(c, 17);
        for (size_t i = 0; i < sizeof ep->e / sizeof ep->e[0]; i++) {
            if (ep->e[i].used) continue;
            ep->e[i].used = 1; ep->e[i].id = id; ep->e[i].events = events; ep->e[i].data = data;
            if (trace_on()) fprintf(stderr, "[net] sceNetEpollControl eid=%d ADD id=%d events=0x%x\n", ep->used, id, events);
            return ret(c, 0);
        }
        return fail_bsd(c, 12);
    case 2:
        if (en == NULL) return fail_bsd(c, 2);
        en->events = events; en->data = data;
        return ret(c, 0);
    case 3:
        if (en == NULL) return fail_bsd(c, 2);
        en->used = 0;
        return ret(c, 0);
    default: return fail_bsd(c, 22);
    }
}

/* One level-triggered pass over the set into `out` (host-order 0x20-byte records); returns the count. */
static int epoll_scan(NetEpoll* ep, u8 (*out)[0x20], int maxevents, int host_timeout_ms) {
    struct pollfd pf[NET_MAX_SOCKS];
    const EpollEntry* who[NET_MAX_SOCKS];
    int n = 0;
    for (size_t i = 0; i < sizeof ep->e / sizeof ep->e[0] && n < NET_MAX_SOCKS; i++) {
        if (!ep->e[i].used) continue;
        const NetSock* s = find(ep->e[i].id);
        if (s == NULL) continue;                                  /* closed, or a resolver id */
        pf[n].fd = s->fd;
        pf[n].events = (short)(((ep->e[i].events & SCE_NET_EPOLLIN) ? POLLIN : 0) | ((ep->e[i].events & SCE_NET_EPOLLOUT) ? POLLOUT : 0));
        pf[n].revents = 0;
        who[n++] = &ep->e[i];
    }
    if (n == 0) return 0;
    if (poll(pf, (nfds_t)n, host_timeout_ms) <= 0) return 0;
    int count = 0;
    for (int i = 0; i < n && count < maxevents; i++) {
        u32 ev = 0;
        if (pf[i].revents & POLLIN) ev |= SCE_NET_EPOLLIN;
        if (pf[i].revents & POLLOUT) ev |= SCE_NET_EPOLLOUT;
        if (pf[i].revents & (POLLERR | POLLNVAL)) ev |= SCE_NET_EPOLLERR;
        if (pf[i].revents & POLLHUP) ev |= SCE_NET_EPOLLHUP;
        if (ev == 0) continue;
        memset(out[count], 0, 0x20);
        memcpy(out[count], &ev, 4);
        memcpy(out[count] + 0x18, &who[i]->data, 8);
        count++;
    }
    return count;
}

static int h_epoll_wait(GuestCtx* c) {
    NetEpoll* ep = find_epoll((int)arg(c, 0));
    const u32 evp = arg(c, 1);
    int maxevents = (int)arg(c, 2);
    const int timeout = (int)arg(c, 3);
    if (ep == NULL) return fail_bsd(c, 9);
    if (maxevents <= 0 || !span(evp, (u32)maxevents * 0x20u)) return fail_bsd(c, 22);
    if (maxevents > NET_EPOLL_MAX_EVENTS) maxevents = NET_EPOLL_MAX_EVENTS;
    u8 stage[NET_EPOLL_MAX_EVENTS][0x20];
    int n = epoll_scan(ep, stage, maxevents, 0);
    GuestThread* th = guest_thread_current();
    if (n == 0 && timeout != 0) {
        if (th == NULL) {
            n = epoll_scan(ep, stage, maxevents, timeout < 0 || timeout > 200000 ? 200 : (timeout + 999) / 1000);
        } else {
            const u64 deadline = timeout < 0 ? 0 : guest_time_us() + (u64)(u32)timeout;
            for (;;) {
                u32 slice = EPOLL_SLICE_US;
                if (timeout > 0) {
                    const u64 now = guest_time_us();
                    if (now >= deadline) break;
                    if (deadline - now < slice) slice = (u32)(deadline - now);
                }
                guest_thread_delay(slice);
                if (th->state != GUEST_THREAD_RUNNING) return ret(c, 0);   /* block-by-block scheduler: the sleep ended the import */
                n = epoll_scan(ep, stage, maxevents, 0);
                if (n > 0) break;
            }
        }
    }
    for (int i = 0; i < n; i++) memcpy(c->mem + evp + (u32)i * 0x20u, stage[i], 0x20);   /* user-space store */
    if (trace_on() && n > 0) fprintf(stderr, "[net] sceNetEpollWait eid=%d -> %d (first events 0x%x)\n", ep->used, n, *(u32*)stage[0]);
    return ret(c, n);
}

/* ------------------------------------------------------------------------------- SceRtc ticks (online-35)
 * The libcurl time wrapper FUN_81318436 (called from FUN_8131a228) is `sceRtcGetCurrentTick(&tick)` + `sceRtcSetTick(&datetime,
 * &tick)`; a -1 from the first sends it down its errno path (this, not a resolver error, was the online-33 trap: the census
 * of online-35 run 3 shows _sceLibcErrnoLoc and sceRtcGetCurrentTick first called from 0x813184cf / 0x81318443 and no
 * resolver call at all). SceRtcTick is one u64 of microseconds since 0001-01-01 00:00:00 UTC (vita-headers
 * psp2common/kernel/rtc.h; Vita3K SceRtc.cpp adds 62135596800 s to the Unix time). Online: the host wall clock (the ticket
 * and TLS see the date PSH sees); offline: a fixed epoch (2025-01-01) plus the guest clock, so runs stay repeatable.
 * SceDateTime (psp2common/types.h): u16 year, month, day, hour, minute, second, u32 microsecond (16 bytes). */
#define RTC_UNIX_EPOCH_US 62135596800000000ull
#define RTC_OFFLINE_BASE_US (1735689600ull * 1000000ull)         /* 2025-01-01T00:00:00Z */
static u64 rtc_now_tick(void) {
    u64 unix_us;
    if (online_enabled()) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        unix_us = (u64)ts.tv_sec * 1000000ull + (u64)ts.tv_nsec / 1000ull;
    } else {
        unix_us = RTC_OFFLINE_BASE_US + guest_time_us();
    }
    return RTC_UNIX_EPOCH_US + unix_us;
}

static int h_rtc_get_current_tick(GuestCtx* c) {
    const u32 out = c->r[0];
    if (!span(out, 8)) { c->r[0] = 0x80251001u; return 1; }           /* SCE_RTC_ERROR_INVALID_POINTER */
    const u64 t = rtc_now_tick();
    memcpy(c->mem + out, &t, 8);                                       /* user-space store */
    return ret(c, 0);
}

static int h_rtc_set_tick(GuestCtx* c) {
    const u32 dt = c->r[0], tk = c->r[1];
    if (!span(dt, 16) || !span(tk, 8)) { c->r[0] = 0x80251001u; return 1; }
    u64 t;
    memcpy(&t, c->mem + tk, 8);
    const u64 us = t % 1000000ull;
    u64 secs = t / 1000000ull;
    const u64 days = secs / 86400ull;
    secs %= 86400ull;
    /* civil-from-days (H. Hinnant), days counted from 0001-01-01 (day 0 = 0000-03-01 + 306) */
    const s64 z = (s64)days + 306;                                      /* days since 0000-03-01 */
    const s64 era = z / 146097;
    const s64 doe = z - era * 146097;
    const s64 yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const s64 doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const s64 mp = (5 * doy + 2) / 153;
    const s64 d = doy - (153 * mp + 2) / 5 + 1;
    const s64 m = mp < 10 ? mp + 3 : mp - 9;
    const s64 y = yoe + era * 400 + (m <= 2);
    u8 buf[16];
    const u16 f[6] = {(u16)y, (u16)m, (u16)d, (u16)(secs / 3600), (u16)(secs / 60 % 60), (u16)(secs % 60)};
    memcpy(buf, f, 12);
    const u32 usec = (u32)us;
    memcpy(buf + 12, &usec, 4);
    memcpy(c->mem + dt, buf, 16);
    return ret(c, 0);
}

static void epoll_resolver_reset(void) {
    memset(epolls, 0, sizeof epolls);
    memset(resolvers, 0, sizeof resolvers);
    next_eid = 1; resolver_next = 0;
}

const HleEntry net_entries[] = {
    {"SceNet", "sceNetSocket", h_socket},
    {"SceNet", "sceNetSocketClose", h_close},
    {"SceNet", "sceNetBind", h_bind},
    {"SceNet", "sceNetSendto", h_sendto},
    {"SceNet", "sceNetSend", h_send},
    {"SceNet", "sceNetSendmsg", h_sendmsg},
    {"SceNet", "sceNetRecvfrom", h_recvfrom},
    {"SceNet", "sceNetRecv", h_recv},
    {"SceNet", "sceNetSetsockopt", h_setsockopt},
    {"SceNet", "sceNetGetsockopt", h_getsockopt},
    {"SceNet", "sceNetGetsockname", h_getsockname},
    {"SceNet", "sceNetGetpeername", h_getpeername},
    {"SceNet", "sceNetShutdown", h_shutdown},
    {"SceNet", "sceNetConnect", h_connect},
    {"SceNet", "sceNetListen", h_listen},
    {"SceNet", "sceNetAccept", h_accept},
    {"SceNet", "sceNetErrnoLoc", h_errno_loc},
    {"SceNet", "sceNetHtons", h_htons},
    {"SceNet", "sceNetNtohs", h_htons},
    {"SceNet", "sceNetHtonl", h_htonl},
    {"SceNet", "sceNetNtohl", h_htonl},
    {"SceNet", "sceNetInetPton", h_inet_pton},
    {"SceNet", "sceNetInetNtop", h_inet_ntop},
    {"SceNet", "sceNetResolverCreate", h_resolver_create},
    {"SceNet", "sceNetResolverDestroy", h_resolver_destroy},
    {"SceNet", "sceNetResolverGetError", h_resolver_get_error},
    {"SceNet", "sceNetResolverStartNtoa", h_resolver_start_ntoa},
    {"SceNet", "sceNetResolverStartAton", h_resolver_start_aton},
    {"SceNet", "sceNetEpollCreate", h_epoll_create},
    {"SceNet", "sceNetEpollDestroy", h_epoll_destroy},
    {"SceNet", "sceNetEpollControl", h_epoll_control},
    {"SceNet", "sceNetEpollWait", h_epoll_wait},
    {"SceLibc", "_sceLibcErrnoLoc", h_libc_errno_loc},
    {"SceRtcUser", "sceRtcGetCurrentTick", h_rtc_get_current_tick},
    {"SceRtcUser", "sceRtcSetTick", h_rtc_set_tick},
    {NULL, NULL, NULL},
};
