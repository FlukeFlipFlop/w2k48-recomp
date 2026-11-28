// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

/* Online-mode NP chain and gates (online-33): the NP auth ticket (sceNpAuth*), sceNpCheckCallback, NpBasic and
 * Http/Ssl Init/Term, sceNetTerm, sceNetCtlInetGetResult/GetInfo data, sceKernelGetOpenPsId.
 *
 * Every import here answers only with `--online` (online_enabled()); offline each returns -1, the answer the
 * image's own stub gave before this file existed, so the offline default is unchanged (tests/test_np.c proves it).
 *
 * ABI sources (layer: SDK header = local cross-check, V = vita-headers, 3K = Vita3K; all READ, none run against a real
 * console): np/np_auth.h (SDK) for SceNpAuthRequestParameter (0x24 bytes: size, version u16.u16, serviceId, cookie,
 * cookieSize, entitlementId, consumedCount, ticketCb, cbArg), SceNpTicketParam (256-byte union), the callback
 * `int cb(SceNpAuthRequestId id, int result, void* arg)` and the SCE_NP_AUTH_ERROR_* codes; libnetctl.h (SDK) for
 * SceNetCtlInfo; vita-headers kernel/openpsid.h for SceKernelOpenPsId (16 bytes). The game's usage (decompiled 01.04):
 * 0x81305568 builds the request parameter (cb 0x81305c33, cbArg 0), 0x813059c8 polls sceNpCheckCallback then
 * sceNpBasicCheckCallback each tick, 0x81305c32 is the ticket callback, 0x8130519a parses the ticket.
 *
 * The callback is delivered from sceNpCheckCallback on the calling guest thread (hle_guest_call3), as Vita3K does
 * (SceNpManager.cpp:70-100); no guest code runs on a host thread. Every copy into guest memory is a plain memcpy from a
 * host stage (GUARDRAILS: user-space stores). */
#include "np.h"

#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "net.h"

#define NP_AUTH_ERR_EINVAL        0x80550303u
#define NP_AUTH_ERR_ENOMEM        0x80550304u
#define NP_AUTH_ERR_ESRCH         0x80550305u
#define NP_AUTH_ERR_INVALID_ENT   0x8055030au
#define NP_AUTH_ERR_INVALID_LEN   0x8055030bu
#define NP_AUTH_ERR_PARAM_NOT_FOUND 0x8055030fu
#define NP_BASIC_ERR_INVALID_ARG  0x80551d02u
#define NETCTL_ERR_INVALID_CODE   0x80412106u
#define NETCTL_ERR_INVALID_ADDR   0x80412107u
#define NP_REQ_MAX 8
#define NP_PARAM_SIZE 256
#define DEFAULT_SERVICE_ID "UP9000-PCSA00015_00"

int online_trace(void) {
    static int cached = -1;
    if (cached < 0) cached = getenv("W2048_TRACE_ONLINE") != NULL;
    return cached;
}

static u32 arg(GuestCtx* c, int i) {
    if (i < 4) return c->r[i];
    u32 v;
    memcpy(&v, c->mem + c->r[13] + (u32)(i - 4) * 4u, sizeof v);
    return v;
}
static int span(u32 addr, u32 len) { return addr != 0 && (u64)addr + len <= GUEST_MEMORY_SIZE; }
static int ret(GuestCtx* c, u32 v) { c->r[0] = v; return 1; }
/* The offline answer: what the image's own stub returns for an import with no HLE entry. */
static int off(GuestCtx* c) { return ret(c, 0xFFFFFFFFu); }

/* ---------------------------------------------------------------- ticket (layout: tools/client/ticket.py) */

static void be16(u8* p, u32 v) { p[0] = (u8)(v >> 8); p[1] = (u8)v; }
static void be32(u8* p, u32 v) { be16(p, v >> 16); be16(p + 2, v); }
static void be64(u8* p, u64 v) { be32(p, (u32)(v >> 32)); be32(p + 4, (u32)v); }

static size_t put_field(u8* p, u32 dt, const void* data, size_t n) {
    be16(p, dt);
    be16(p + 2, (u32)n);
    memcpy(p + 4, data, n);
    return 4 + n;
}
static size_t put_padded(u8* p, u32 dt, const char* s, size_t width) {
    u8 tmp[0x20] = {0};
    if (width > sizeof tmp) width = sizeof tmp;
    size_t n = strlen(s);
    memcpy(tmp, s, n < width ? n : width);
    return put_field(p, dt, tmp, width);
}

/* DER SEQUENCE{INTEGER r, INTEGER s} of ticket.py's fixed (random-looking, invalid) signature. */
static const u8 ticket_sig[54] = {
    0x30, 0x34, 0x02, 0x18, 0x01, 0xd0, 0xe6, 0xb1, 0xf4, 0xa3, 0xc5, 0xd7, 0xe8, 0xf9, 0xa0, 0xb1, 0xc2, 0xd3, 0xe4, 0xf5,
    0x06, 0x17, 0x28, 0x39, 0x4a, 0x5b, 0x6c, 0x7d, 0x02, 0x18, 0x0f, 0x1e, 0x2d, 0x3c, 0x4b, 0x5a, 0x69, 0x78, 0x87, 0x96,
    0xa5, 0xb4, 0xc3, 0xd2, 0xe1, 0xf0, 0x01, 0x12, 0x23, 0x34, 0x45, 0x56, 0x67, 0x78};

static u64 env_u64(const char* name, u64 dflt, int* set) {
    const char* e = getenv(name);
    if (e == NULL || *e == 0) return dflt;
    char* end = NULL;
    const long long v = strtoll(e, &end, 0);
    if (end == e || *end != 0) { fprintf(stderr, "[online] %s=%s ignored (not a number)\n", name, e); return dflt; }
    if (set) *set = 1;
    return (u64)v;
}

/* Version 2.1 (0x2101, 8-byte header) or 4.0 (0x4000, 10-byte header, PSH XI5Ticket.cs ParseTicketV4_0 / ParseTicketV3_0
 * for the section layout). Both carry the same nine body fields; 2.1 ends with the 16-byte status block, 4.0 puts a u16
 * before the fields, a DOB section (0x3011) and an age section (0x3010) after them and a 48-byte footer. */
size_t np_ticket_build_at(u8* out, size_t cap, u32 version, const char* online_id, u64 user_id, u64 issued_ms, u64 expires_ms,
                          const char* service_id, const char* country) {
    enum { DT_UINT = 1, DT_ULONG = 2, DT_STRING = 4, DT_TIME = 7, DT_BINARY = 8, DT_BODY = 0x3000, DT_FOOTER = 0x3002,
           DT_DOB = 0x3011, DT_AGE = 0x3010 };
    u8 body[256], footer[96], serial[0x20], b8[8], b4[4];
    size_t n = 0, f = 0;
    const int v4 = version == 0x4000;
    if (!v4 && version != 0x2101) return 0;
    for (int i = 0; i < 0x20; i++) serial[i] = (u8)(0x10 + i);
    if (v4) { be16(body, 0); n += 2; }                             /* UnkHeader */
    n += put_field(body + n, DT_BINARY, serial, sizeof serial);
    be32(b4, 0x100);
    n += put_field(body + n, DT_UINT, b4, 4);                      /* issuer */
    be64(b8, issued_ms);
    n += put_field(body + n, DT_TIME, b8, 8);
    be64(b8, expires_ms);
    n += put_field(body + n, DT_TIME, b8, 8);
    be64(b8, user_id);
    n += put_field(body + n, DT_ULONG, b8, 8);
    n += put_padded(body + n, DT_STRING, online_id, 0x20);
    n += put_padded(body + n, DT_BINARY, country, 4);
    n += put_padded(body + n, DT_STRING, "a1", 4);                 /* domain */
    n += put_padded(body + n, DT_BINARY, service_id, 0x18);
    if (v4) {
        be16(body + n, DT_DOB); be16(body + n + 2, 4); be32(body + n + 4, 0x07d00101u);   /* dob 2000-01-01 */
        n += 8;
        be32(body + n, 0);          /* status header */
        be16(body + n + 4, 20);     /* age */
        be16(body + n + 6, 0);      /* status */
        n += 8;
        be16(body + n, DT_AGE); be16(body + n + 2, 4); be32(body + n + 4, 0);            /* age section + empty field */
        n += 8;
        f += put_field(footer + f, DT_BINARY, "SCEA", 4);
        f += put_field(footer + f, DT_BINARY, ticket_sig + 8, 32);                       /* 0x30-byte footer in all */
    } else {
        be32(body + n, 0);          /* status header */
        be16(body + n + 4, 20);     /* age */
        be16(body + n + 6, 0);      /* status */
        be32(body + n + 8, 0);      /* status duration */
        be32(body + n + 12, 0x07d00101u); /* dob 2000-01-01 */
        n += 16;
        f += put_field(footer + f, DT_BINARY, "SCEA", 4);
        f += put_field(footer + f, DT_BINARY, ticket_sig, sizeof ticket_sig);
    }
    const size_t hdr = v4 ? 10 : 8;
    const size_t total = hdr + (4 + n) + (4 + f);
    if (total > cap) return 0;
    be16(out, version);
    be32(out + 2, 0);
    if (v4) be32(out + 6, (u32)(total - hdr)); else be16(out + 6, (u32)(total - hdr));
    size_t p = hdr;
    p += put_field(out + p, DT_BODY, body, n);
    p += put_field(out + p, DT_FOOTER, footer, f);
    return p;
}

/* Prints the always-on line; the guest sees nothing of it. */
static void ticket_log(u32 version, u64 issued, u64 expires, size_t bytes) {
    char a[32], b[32];
    const time_t ti = (time_t)(issued / 1000u), te = (time_t)(expires / 1000u);
    struct tm tm;
    gmtime_r(&ti, &tm); strftime(a, sizeof a, "%Y-%m-%d %H:%M:%S", &tm);
    gmtime_r(&te, &tm); strftime(b, sizeof b, "%Y-%m-%d %H:%M:%S", &tm);
    fprintf(stderr, "[online] NP ticket: version %u.%u issued %s UTC expires %s UTC (%zu bytes)\n", version >> 12, version & 0xff, a, b, bytes);
}

/* Default: issued = now, valid for NP_TICKET_VALIDITY_S, version 4.0 (the PS Vita layout; 2.1 via the knob). Debug knobs (env): W2048_NP_TICKET_ISSUED_OFFSET_S
 * (signed seconds added to now), W2048_NP_TICKET_VALIDITY_S, W2048_NP_TICKET_VERSION (2.1 or 4.0). */
size_t np_ticket_build(u8* out, size_t cap, const char* online_id, u64 user_id, u64 now_ms, const char* service_id,
                       const char* country) {
    u32 version = NP_TICKET_DEFAULT_VERSION;
    const char* ve = getenv("W2048_NP_TICKET_VERSION");
    if (ve != NULL && *ve) {
        if (strcmp(ve, "4.0") == 0 || strcmp(ve, "4") == 0) version = 0x4000;
        else if (strcmp(ve, "2.1") == 0) version = 0x2101;
        else fprintf(stderr, "[online] W2048_NP_TICKET_VERSION=%s ignored (2.1 or 4.0)\n", ve);
    }
    const long long off = (long long)env_u64("W2048_NP_TICKET_ISSUED_OFFSET_S", (u64)NP_TICKET_ISSUED_OFFSET_S, NULL);
    const u64 validity = env_u64("W2048_NP_TICKET_VALIDITY_S", NP_TICKET_VALIDITY_S, NULL);
    const u64 issued = now_ms + (u64)(off * 1000ll);
    const u64 expires = issued + validity * 1000u;
    const size_t n = np_ticket_build_at(out, cap, version, online_id, user_id, issued, expires, service_id, country);
    if (n != 0) ticket_log(version, issued, expires, n);
    return n;
}

u64 np_user_id(const char* online_id) {
    u64 h = 0xcbf29ce484222325ull;
    for (const u8* s = (const u8*)online_id; *s; s++) { h ^= *s; h *= 0x100000001b3ull; }
    return (h & 0xFFFFFFFFFFull) | 1ull;
}

typedef struct { const u8* p; u32 n; } Fld;
typedef struct { Fld serial, issuer, issued, expiry, user, online, country, domain, service; const u8* raw; u8 rawbuf[16]; } TicketFields;

static u32 rd16(const u8* p) { return ((u32)p[0] << 8) | p[1]; }
static u32 rd32(const u8* p) { return (rd16(p) << 16) | rd16(p + 2); }
static u64 rd64(const u8* p) { return ((u64)rd32(p) << 32) | rd32(p + 4); }

/* Same structural reading as tools/client/ticket.py parse(), plus the 4.0 layout; `raw` is the 16-byte status block
 * (status header, age, status, duration, dob) in the 2.1 order for both. */
static int ticket_parse(const u8* t, u32 len, TicketFields* f) {
    if (t == NULL || len < 12) return 0;
    const u32 ver = rd16(t);
    const int v4 = ver == 0x4000;
    if (!v4 && ver != 0x2101) return 0;
    const u32 hdr = v4 ? 10 : 8;
    if (len < hdr + 4) return 0;
    if ((v4 ? rd32(t + 6) : rd16(t + 6)) != len - hdr) return 0;
    u32 p = hdr;
    if (rd16(t + p) != 0x3000) return 0;
    const u32 body_end = p + 4 + rd16(t + p + 2);
    if (body_end > len) return 0;
    p += 4;
    if (v4) p += 2;
    Fld* order[9] = {&f->serial, &f->issuer, &f->issued, &f->expiry, &f->user, &f->online, &f->country, &f->domain, &f->service};
    for (int i = 0; i < 9; i++) {
        if (p + 4 > body_end) return 0;
        const u32 n = rd16(t + p + 2);
        if (p + 4 + n > body_end) return 0;
        order[i]->p = t + p + 4;
        order[i]->n = n;
        p += 4 + n;
    }
    if (v4) {
        if (p + 8 + 8 + 8 != body_end || rd16(t + p) != 0x3011 || rd16(t + p + 8 + 8) != 0x3010) return 0;
        memcpy(f->rawbuf, t + p + 8, 8);                        /* status header, age, status */
        memset(f->rawbuf + 8, 0, 4);                            /* no duration */
        memcpy(f->rawbuf + 12, t + p + 4, 4);                   /* dob */
        f->raw = f->rawbuf;
        return 1;
    }
    if (p + 16 != body_end) return 0;
    f->raw = t + p;
    return 1;
}

int np_ticket_param(const u8* t, u32 len, u32 id, u8* out) {
    TicketFields f;
    if (!ticket_parse(t, len, &f)) return (int)NP_AUTH_ERR_EINVAL;
    memset(out, 0, NP_PARAM_SIZE);
    const Fld* s = NULL;
    switch (id) {
    case 0: s = &f.serial; break;        /* SERIAL_ID: Binary */
    case 5: s = &f.online; break;        /* SUBJECT_ONLINE_ID: String */
    case 6: s = &f.country; break;       /* SUBJECT_REGION: Binary */
    case 7: s = &f.domain; break;        /* SUBJECT_DOMAIN: String */
    case 8: s = &f.service; break;       /* SERVICE_ID: String */
    case 1: if (f.issuer.n != 4) return (int)NP_AUTH_ERR_PARAM_NOT_FOUND;
            { const u32 v = rd32(f.issuer.p); memcpy(out, &v, 4); } return 0;          /* ISSUER_ID: u32 */
    case 2: if (f.issued.n != 8) return (int)NP_AUTH_ERR_PARAM_NOT_FOUND;
            { const u64 v = rd64(f.issued.p); memcpy(out, &v, 8); } return 0;          /* ISSUED_DATE: SceNpTime */
    case 3: if (f.expiry.n != 8) return (int)NP_AUTH_ERR_PARAM_NOT_FOUND;
            { const u64 v = rd64(f.expiry.p); memcpy(out, &v, 8); } return 0;          /* EXPIRE_DATE: SceNpTime */
    case 4: if (f.user.n != 8) return (int)NP_AUTH_ERR_PARAM_NOT_FOUND;
            { const u64 v = rd64(f.user.p); memcpy(out, &v, 8); } return 0;            /* SUBJECT_ACCOUNT_ID: u64 */
    case 9: { const u32 v = (rd16(f.raw + 4) << 24) | rd16(f.raw + 6); memcpy(out, &v, 4); return 0; } /* STATUS: age<<24|flags */
    case 10: { const u64 v = rd32(f.raw + 8); memcpy(out, &v, 8); return 0; }          /* STATUS_DURATION */
    case 11: { const u32 d = rd32(f.raw + 12); /* SceNpDate {u16 year, u8 month, u8 day}, little endian in the guest */
               const u16 year = (u16)(d >> 16); memcpy(out, &year, 2); out[2] = (u8)(d >> 8); out[3] = (u8)d; return 0; }
    default: return (int)NP_AUTH_ERR_EINVAL;
    }
    memcpy(out, s->p, s->n < NP_PARAM_SIZE ? s->n : NP_PARAM_SIZE);
    return 0;
}

/* ---------------------------------------------------------------- identity helpers */

void np_open_psid(const char* name, u8 out[16]) {
    for (int half = 0; half < 2; half++) {
        u64 h = 0xcbf29ce484222325ull ^ (u64)(half + 1) * 0x9e3779b97f4a7c15ull;
        static const char tag[] = "w2048-openpsid:";
        for (const char* s = tag; *s; s++) { h ^= (u8)*s; h *= 0x100000001b3ull; }
        for (const u8* s = (const u8*)name; *s; s++) { h ^= *s; h *= 0x100000001b3ull; }
        for (int i = 0; i < 8; i++) out[half * 8 + i] = (u8)(h >> (8 * i));
    }
}

static u64 test_now_ms;
void np_test_set_now_ms(u64 now_ms) { test_now_ms = now_ms; }
static u64 now_ms(void) {
    if (test_now_ms != 0) return test_now_ms;
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (u64)ts.tv_sec * 1000u + (u64)ts.tv_nsec / 1000000u;
}

/* ---------------------------------------------------------------- NetCtl info (sceNetCtlInetGetInfo, online) */

void np_host_ipv4(u32* ip, u32* mask) {
    const u32 server = online_server_addr() != 0 ? online_server_addr() : (online_enabled() ? htonl(0xC0000201u) : 0);   /* none: 192.0.2.1, only to pick the route */
    u32 addr = htonl(INADDR_LOOPBACK);
    if (server != 0) {   /* the source address the kernel would use towards the server (no packet is sent) */
        const int s = socket(AF_INET, SOCK_DGRAM, 0);
        if (s >= 0) {
            struct sockaddr_in to = {0};
            to.sin_family = AF_INET; to.sin_port = htons(9); to.sin_addr.s_addr = server;
            if (connect(s, (struct sockaddr*)&to, sizeof to) == 0) {
                struct sockaddr_in me; socklen_t len = sizeof me;
                if (getsockname(s, (struct sockaddr*)&me, &len) == 0 && me.sin_addr.s_addr != 0) addr = me.sin_addr.s_addr;
            }
            close(s);
        }
    }
    u32 nm = (ntohl(addr) >> 24) == 127 ? htonl(0xFF000000u) : htonl(0xFFFFFF00u);
    struct ifaddrs* ifa = NULL;
    if (getifaddrs(&ifa) == 0) {
        for (struct ifaddrs* i = ifa; i != NULL; i = i->ifa_next) {
            if (i->ifa_addr != NULL && i->ifa_netmask != NULL && i->ifa_addr->sa_family == AF_INET &&
                ((struct sockaddr_in*)i->ifa_addr)->sin_addr.s_addr == addr) {
                nm = ((struct sockaddr_in*)i->ifa_netmask)->sin_addr.s_addr;
                break;
            }
        }
        freeifaddrs(ifa);
    }
    *ip = addr;
    *mask = nm;
}

static void put_str(u8* out, const char* s) { memcpy(out, s, strlen(s) + 1); }
static void put_ip(u8* out, u32 nbo) { char b[16]; inet_ntop(AF_INET, &nbo, b, sizeof b); put_str(out, b); }

/* Code numbers: SCE_NET_CTL_INFO_* (libnetctl.h). The sizes are the SceNetCtlInfo member sizes. */
u32 np_netctl_info(u32 code, u8* out) {
    u32 ip, mask;
    const u32 w = 1;
    switch (code) {
    case 1: put_str(out, "W2048"); return 65;                                    /* cnf_name[65] */
    case 2: { const u32 v = 0; memcpy(out, &v, 4); return 4; }                   /* device: WIRELESS */
    case 3: case 6: {                                                           /* ether_addr, bssid: locally administered */
        u8 psid[16]; np_open_psid(hle_user_name(), psid);
        out[0] = 0x02; memcpy(out + 1, psid, 5);
        if (code == 6) out[5] ^= 0x01;
        return 6; }
    case 4: { const u32 v = 1500; memcpy(out, &v, 4); return 4; }                /* mtu */
    case 5: memcpy(out, &w, 4); return 4;                                        /* link: CONNECTED */
    case 7: put_str(out, "w2048"); return 33;                                    /* ssid[33] */
    case 8: { const u32 v = 0; memcpy(out, &v, 4); return 4; }                   /* wifi_security: NOAUTH */
    case 9: { const u32 v = (u32)-50; memcpy(out, &v, 4); return 4; }            /* rssi_dbm */
    case 10: { const u32 v = 100; memcpy(out, &v, 4); return 4; }                /* rssi_percentage */
    case 11: memcpy(out, &w, 4); return 4;                                       /* channel */
    case 12: { const u32 v = 0; memcpy(out, &v, 4); return 4; }                  /* ip_config: DHCP */
    case 15: np_host_ipv4(&ip, &mask); put_ip(out, ip); return 16;               /* ip_address[16] */
    case 16: np_host_ipv4(&ip, &mask); put_ip(out, mask); return 16;             /* netmask */
    case 17: np_host_ipv4(&ip, &mask); put_ip(out, ip); return 16;               /* default_route (stand-in: the host) */
    case 18: put_ip(out, online_dns_addr()); return 16;                          /* primary_dns: answered locally (net.c) */
    case 19: put_ip(out, online_dns_addr()); return 16;                           /* secondary_dns */
    case 20: { const u32 v = 0; memcpy(out, &v, 4); return 4; }                  /* http_proxy_config: OFF */
    default: return 0;
    }
}

/* ---------------------------------------------------------------- auth requests */

typedef struct {
    int id;                   /* 0 = free */
    u32 cb, cb_arg;
    int pending;              /* callback not delivered yet */
    u32 ticket_len;
    u8 ticket[NP_TICKET_MAX];
} AuthReq;
static struct { AuthReq req[NP_REQ_MAX]; int next_id; } np;

void np_reset(void) { memset(&np, 0, sizeof np); test_now_ms = 0; }

static AuthReq* req_find(int id) {
    if (id <= 0) return NULL;
    for (int i = 0; i < NP_REQ_MAX; i++) if (np.req[i].id == id) return &np.req[i];
    return NULL;
}

static int service_id_ok(const char* s) {   /* "UP9000-PCSA00015_00": 6 [A-Z0-9], '-', 9 [A-Z0-9], '_', 2 digits */
    if (strlen(s) != 19 || s[6] != '-' || s[16] != '_') return 0;
    for (int i = 0; i < 19; i++) {
        if (i == 6 || i == 16) continue;
        if (!((s[i] >= 'A' && s[i] <= 'Z') || (s[i] >= '0' && s[i] <= '9'))) return 0;
    }
    return 1;
}

/* sceNpAuthCreateStartRequest(const SceNpAuthRequestParameter* param) -> request id > 0 or an SCE_NP_AUTH_ERROR_*.
 * Stores ticketCb/cbArg, builds the ticket now (issued/expiry from the host clock) and queues the callback for the next
 * sceNpCheckCallback. The serviceId string the game passes goes into the ticket when it has the SDK shape. */
static int h_auth_create_start(GuestCtx* c) {
    if (!online_enabled()) return off(c);
    const u32 param = arg(c, 0);
    if (!span(param, 0x24)) return ret(c, NP_AUTH_ERR_EINVAL);
    u32 size, svc_ptr, cb, cb_arg;
    memcpy(&size, c->mem + param, 4);
    memcpy(&svc_ptr, c->mem + param + 8, 4);
    memcpy(&cb, c->mem + param + 0x1c, 4);
    memcpy(&cb_arg, c->mem + param + 0x20, 4);
    if (size < 0x24) return ret(c, NP_AUTH_ERR_EINVAL);
    AuthReq* r = NULL;
    for (int i = 0; i < NP_REQ_MAX && r == NULL; i++) if (np.req[i].id == 0) r = &np.req[i];
    if (r == NULL) return ret(c, NP_AUTH_ERR_ENOMEM);
    char service[24] = {0};
    if (svc_ptr != 0) {
        for (int i = 0; i < 23 && span(svc_ptr + (u32)i, 1) && c->mem[svc_ptr + i] != 0; i++) service[i] = (char)c->mem[svc_ptr + i];
    }
    if (!service_id_ok(service)) snprintf(service, sizeof service, "%s", DEFAULT_SERVICE_ID);
    if (np.next_id <= 0) np.next_id = 1;
    memset(r, 0, sizeof *r);
    r->id = np.next_id++;
    r->cb = cb;
    r->cb_arg = cb_arg;
    r->pending = cb != 0;
    r->ticket_len = (u32)np_ticket_build(r->ticket, sizeof r->ticket, hle_user_name(), np_user_id(hle_user_name()), now_ms(),
                                         service, "gb");
    if (online_trace()) {
        fprintf(stderr, "[online] sceNpAuthCreateStartRequest -> %d (cb 0x%08x arg 0x%08x service %s ticket %u bytes lr 0x%08x)\n",
                r->id, cb, cb_arg, service, r->ticket_len, c->r[14]);
    }
    return ret(c, (u32)r->id);
}

/* sceNpCheckCallback(): delivers each pending ticket callback as cb(id, ticketLength, cbArg) on this guest thread. */
static int h_np_check_callback(GuestCtx* c) {
    if (!online_enabled()) return off(c);
    if (hle_guest_call3 != NULL) {
        for (int i = 0; i < NP_REQ_MAX; i++) {
            if (np.req[i].id == 0 || !np.req[i].pending) continue;
            const int id = np.req[i].id;
            const u32 cb = np.req[i].cb, cb_arg = np.req[i].cb_arg, len = np.req[i].ticket_len;
            np.req[i].pending = 0;
            if (online_trace()) fprintf(stderr, "[online] sceNpCheckCallback: ticket cb 0x%08x(%d, %u, 0x%08x)\n", cb, id, len, cb_arg);
            const u32 rc = hle_guest_call3(c, cb, (u32)id, len, cb_arg);   /* the callee calls sceNpAuthGetTicket: imports answered */
            if (online_trace()) fprintf(stderr, "[online] sceNpCheckCallback: ticket cb returned 0x%08x\n", rc);
        }
    }
    return ret(c, 0);
}

/* sceNpAuthGetTicket(id, void* buf, SceSize len) -> ticket length (>= 0) or error; copies the ticket (user-space store). */
static int h_auth_get_ticket(GuestCtx* c) {
    if (!online_enabled()) return off(c);
    const u32 id = arg(c, 0), buf = arg(c, 1), len = arg(c, 2);
    if (online_trace()) fprintf(stderr, "[online] sceNpAuthGetTicket(id %u, buf 0x%08x, len %u)\n", id, buf, len);
    AuthReq* r = req_find((int)id);
    if (r == NULL) return ret(c, NP_AUTH_ERR_ESRCH);
    if (!span(buf, len)) return ret(c, NP_AUTH_ERR_EINVAL);
    if (len < r->ticket_len) return ret(c, NP_AUTH_ERR_INVALID_LEN);
    u8 stage[NP_TICKET_MAX];
    memcpy(stage, r->ticket, r->ticket_len);
    memcpy(c->mem + buf, stage, r->ticket_len);
    if (online_trace()) fprintf(stderr, "[online] sceNpAuthGetTicket(%u) -> %u bytes\n", id, r->ticket_len);
    return ret(c, r->ticket_len);
}

/* sceNpAuthGetTicketParam(const uchar* ticket, SceSize size, int paramId, SceNpTicketParam* out) -> 0; the union is 256 bytes. */
static int h_auth_get_ticket_param(GuestCtx* c) {
    if (!online_enabled()) return off(c);
    const u32 t = arg(c, 0), size = arg(c, 1), id = arg(c, 2), outp = arg(c, 3);
    if (!span(t, size) || !span(outp, NP_PARAM_SIZE)) return ret(c, NP_AUTH_ERR_EINVAL);
    u8 stage[NP_PARAM_SIZE];
    const int rc = np_ticket_param(c->mem + t, size, id, stage);
    if (rc == 0) memcpy(c->mem + outp, stage, NP_PARAM_SIZE);
    if (online_trace()) fprintf(stderr, "[online] sceNpAuthGetTicketParam(id %u) -> 0x%08x\n", id, (u32)rc);
    return ret(c, (u32)rc);
}

/* sceNpAuthGetEntitlementIdList(ticket, size, SceNpEntitlementId* list, SceSize num) -> number of entitlements in the ticket.
 * The synthetic ticket carries none. */
static int h_auth_get_ent_list(GuestCtx* c) {
    if (!online_enabled()) return off(c);
    const u32 t = arg(c, 0), size = arg(c, 1);
    TicketFields f;
    if (!span(t, size) || !ticket_parse(c->mem + t, size, &f)) return ret(c, NP_AUTH_ERR_EINVAL);
    if (online_trace()) fprintf(stderr, "[online] sceNpAuthGetEntitlementIdList -> 0\n");
    return ret(c, 0);
}

/* sceNpAuthGetEntitlementById(ticket, size, entId, SceNpEntitlement* ent): no entitlement exists. */
static int h_auth_get_ent_by_id(GuestCtx* c) {
    if (!online_enabled()) return off(c);
    const u32 t = arg(c, 0), size = arg(c, 1);
    TicketFields f;
    if (!span(t, size) || !ticket_parse(c->mem + t, size, &f)) return ret(c, NP_AUTH_ERR_EINVAL);
    return ret(c, NP_AUTH_ERR_INVALID_ENT);
}

/* sceNpAuthDestroyRequest(id) -> 0. */
static int h_auth_destroy(GuestCtx* c) {
    if (!online_enabled()) return off(c);
    AuthReq* r = req_find((int)arg(c, 0));
    if (r == NULL) return ret(c, NP_AUTH_ERR_ESRCH);
    memset(r, 0, sizeof *r);
    return ret(c, 0);
}

static int h_auth_term(GuestCtx* c) {            /* sceNpAuthTerm(void) -> 0 */
    if (!online_enabled()) return off(c);
    memset(np.req, 0, sizeof np.req);
    return ret(c, 0);
}

/* The rest of the gates the census listed. sceNpTerm(void), sceNpBasicInit(void* opt), sceNpBasicTerm(void),
 * sceNpBasicCheckCallback(void), sceHttpInit(uint poolSize), sceHttpTerm(void), sceSslInit(SceSize poolSize), sceSslTerm(void),
 * sceNetTerm(void): all 0. The game uses its own libcurl + CyaSSL over sceNetSocket, so Http/Ssl are init-only. */
static int h_zero(GuestCtx* c) {
    if (!online_enabled()) return off(c);
    return ret(c, 0);
}

/* sceNpBasicGetFriendListEntryCount(int* count): no friends (Vita3K SceNpBasic.cpp:48). */
static int h_basic_friend_count(GuestCtx* c) {
    if (!online_enabled()) return off(c);
    const u32 p = arg(c, 0);
    if (!span(p, 4)) return ret(c, NP_BASIC_ERR_INVALID_ARG);
    const u32 zero = 0;
    memcpy(c->mem + p, &zero, 4);
    return ret(c, 0);
}

/* sceNetCtlInetGetResult(int eventType, int* errorCode): no error. */
static int h_netctl_inet_get_result(GuestCtx* c) {
    if (!online_enabled()) return off(c);
    const u32 p = arg(c, 1);
    if (!span(p, 4)) return ret(c, NETCTL_ERR_INVALID_ADDR);
    const u32 zero = 0;
    memcpy(c->mem + p, &zero, 4);
    return ret(c, 0);
}

/* sceKernelGetOpenPsId(SceKernelOpenPsId* id): 16 bytes (the TicketLogin `signature` is their Base64, B14). */
static int h_get_open_psid(GuestCtx* c) {
    if (!online_enabled()) return off(c);
    const u32 p = arg(c, 0);
    if (!span(p, 16)) return ret(c, 0x80020006u);   /* SCE_KERNEL_ERROR_ILLEGAL_ADDR (vita-headers kernel/error.h) */
    u8 id[16];
    np_open_psid(hle_user_name(), id);
    memcpy(c->mem + p, id, 16);
    if (online_trace()) fprintf(stderr, "[online] sceKernelGetOpenPsId -> %02x%02x..%02x\n", id[0], id[1], id[15]);
    return ret(c, 0);
}

/* sceNpManagerGetChatRestrictionFlag(SceInt* isRestricted) and sceNpManagerGetContentRatingFlag(SceInt* isRestricted, SceInt* age):
 * the parental-control answers. Called once each from 0x81247b47 / 0x81247b93 after the NP init succeeds (online-35 run 3, the
 * first run past the ticket); the content-rating caller keeps the flag word at obj+0x10c as -1 when the import fails and then
 * compares obj+0x110 against the game's age limit, so a -1 reads as "restricted" and the frontend greys the Online Campaign tile
 * (INFERRED from the disassembly and the greyed tile; the live check is the next task). Values as Vita3K: not restricted, age 21
 * (SceNpManager.cpp:138-150, itself a stub; no SDK header declares them: vita-headers has them in db/360/SceNpManager.yml only). */
static int h_np_chat_restriction(GuestCtx* c) {
    if (!online_enabled()) return off(c);
    const u32 p = arg(c, 0);
    if (!span(p, 4)) return ret(c, 0x80550001u);        /* SCE_NP_MANAGER_ERROR_INVALID_ARGUMENT as hle_np_manager_get_np_id */
    const u32 zero = 0;
    memcpy(c->mem + p, &zero, 4);
    if (online_trace()) fprintf(stderr, "[online] sceNpManagerGetChatRestrictionFlag -> 0 (not restricted)\n");
    return ret(c, 0);
}

static int h_np_content_rating(GuestCtx* c) {
    if (!online_enabled()) return off(c);
    const u32 p = arg(c, 0), a = arg(c, 1);
    if (!span(p, 4) || !span(a, 4)) return ret(c, 0x80550001u);
    const u32 zero = 0, age = 21;
    memcpy(c->mem + p, &zero, 4);
    memcpy(c->mem + a, &age, 4);
    if (online_trace()) fprintf(stderr, "[online] sceNpManagerGetContentRatingFlag -> 0 (not restricted), age 21\n");
    return ret(c, 0);
}

/* sceNpLookupPollAsync(reqId, SceInt32* result) and the teardown calls of the profile/avatar lookup (online-36, ANOM-106). The game's
 * profile loader (0x81009600, boot task "InitAvatar" at 0x8110e64e) runs Init / CreateTitleCtx / CreateRequest / UserProfileAsync (the
 * hle.c stubs, all 0) and then polls: PollAsync's return is 0 = finished with *result valid (result >= 0: success, DeleteRequest,
 * state 2), non-zero >= 0 = still pending, < 0 = error (state 3). The unmapped import answered -1 so the profile never loaded and the
 * boot task list sat in "InitAvatar" forever (no Muis step). Online: the request is finished at once with result 0 (the empty profile
 * the stubbed UserProfileAsync left: no avatar image, size 0); offline unchanged (-1, as before). INFERRED from the disassembly of
 * 0x812438a2/0x8124369a and the run; the SDK header (np_lookup.h) does not state the return value. */
static int h_lookup_poll(GuestCtx* c) {
    if (!online_enabled()) return off(c);
    const u32 p = arg(c, 1);
    if (!span(p, 4)) return ret(c, 0x80550001u);
    const u32 zero = 0;
    memcpy(c->mem + p, &zero, 4);
    if (online_trace()) fprintf(stderr, "[online] sceNpLookupPollAsync(req %u) -> 0, result 0\n", arg(c, 0));
    return ret(c, 0);
}
static int h_lookup_zero(GuestCtx* c) {
    if (!online_enabled()) return off(c);
    return ret(c, 0);
}

const HleEntry np_entries[] = {
    {"SceNpUtility", "sceNpLookupPollAsync", h_lookup_poll},
    {"SceNpUtility", "sceNpLookupDeleteRequest", h_lookup_zero},
    {"SceNpUtility", "sceNpLookupDeleteTitleCtx", h_lookup_zero},
    {"SceNpUtility", "sceNpLookupTerm", h_lookup_zero},
    {"SceNpManager", "sceNpCheckCallback", h_np_check_callback},
    {"SceNpManager", "sceNpTerm", h_zero},
    {"SceNpManager", "sceNpManagerGetChatRestrictionFlag", h_np_chat_restriction},
    {"SceNpManager", "sceNpManagerGetContentRatingFlag", h_np_content_rating},
    {"SceNpCommon", "sceNpAuthCreateStartRequest", h_auth_create_start},
    {"SceNpCommon", "sceNpAuthGetTicket", h_auth_get_ticket},
    {"SceNpCommon", "sceNpAuthGetTicketParam", h_auth_get_ticket_param},
    {"SceNpCommon", "sceNpAuthGetEntitlementIdList", h_auth_get_ent_list},
    {"SceNpCommon", "sceNpAuthGetEntitlementById", h_auth_get_ent_by_id},
    {"SceNpCommon", "sceNpAuthDestroyRequest", h_auth_destroy},
    {"SceNpCommon", "sceNpAuthTerm", h_auth_term},
    {"SceNpBasic", "sceNpBasicInit", h_zero},
    {"SceNpBasic", "sceNpBasicTerm", h_zero},
    {"SceNpBasic", "sceNpBasicCheckCallback", h_zero},
    {"SceNpBasic", "sceNpBasicGetFriendListEntryCount", h_basic_friend_count},
    {"SceHttp", "sceHttpInit", h_zero},
    {"SceHttp", "sceHttpTerm", h_zero},
    {"SceSsl", "sceSslInit", h_zero},
    {"SceSsl", "sceSslTerm", h_zero},
    {"SceNet", "sceNetTerm", h_zero},
    {"SceNetCtl", "sceNetCtlInetGetResult", h_netctl_inet_get_result},
    {"SceLibKernel", "sceKernelGetOpenPsId", h_get_open_psid},
    {NULL, NULL, NULL},
};
