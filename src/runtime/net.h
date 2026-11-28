// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors
// Parts derived from Vita3K (https://github.com/Vita3K/Vita3K), GPL-2.0-or-later.

/* SceNet sockets on host UDP/TCP sockets (ANOM-082, task-67; docs/notes/multiplayer-adhoc.md).
 *
 * The guest's socket ids index a table of host fds. Every host fd is O_NONBLOCK: a guest recv with no data
 * answers EAGAIN (0x80410123, BSD errno 0x23 at sceNetErrnoLoc) and never blocks the host thread.
 * SCE_NET_SOCK_DGRAM_P2P / STREAM_P2P are plain host UDP / TCP with the port and vport folded into one host
 * port exactly as Vita3K's p2psocket.cpp does (3658 + 3670 = 7328).
 *
 * Addressing (task-72), one rule derived from `--adhoc-addr A[/N]` (env W2048_ADHOC_ADDR):
 *  - A given: every P2P socket the guest binds to INADDR_ANY binds A:port; on Linux it also gets receive-only twins bound
 *    to the subnet broadcast address on the same port (merged into recv); a guest send to 255.255.255.255 goes to the
 *    subnet broadcast (unless SO_ONESBCAST, as Vita3K). The subnet is the one of the interface that contains A
 *    (127.0.0.2 -> lo /8 -> 127.255.255.255), or /N. No A: INADDR_ANY and 255.255.255.255, as Vita3K.
 *  - `--adhoc-peers X,Y` (net_set_peers): for peers outside our subnet (Vita3K on the LAN while we are on 127.0.0.2); each
 *    broadcast is also sent as unicast to each peer and a twin is added for each peer's subnet broadcast.
 *  - W2048_ADHOC_PEERS / W2048_ADHOC_COEXIST are deprecated: one warning each, then ignored.
 *  - W2048_ADHOC_IMITATE_VITA3K=1 (test only): bind and filter like an unmodified-but-REUSEADDR Vita3K.
 *  - Always-on `[adhoc]` info lines on stderr; W2048_TRACE_NET=1 for per-call traces. */
#ifndef NET_H
#define NET_H

#include <stdio.h>

#include "guest.h"
#include "hle.h"

/* The SceNet imports this layer answers; `hle_lookup` searches it after the main table. NULL-terminated. */
extern const HleEntry net_entries[];

#define NET_ADHOC_PORT 3658u

/* The port + vport fold of p2psocket.cpp: host port = port + vport; the inverse recovers (3658, host - 3658)
 * for a host port above 3658 and (host, 0) otherwise. Both are host byte order. */
u16 net_fold_port(u16 port, u16 vport);
void net_unfold_port(u16 host_port, u16* port, u16* vport);

/* True when a packet's source is one of our own sockets (address in network order, port in host order, folded). */
int net_is_own_source(u32 addr, u16 host_port);

#include <net/if.h>
/* "A.B.C.D[/N]" -> addr (network order) and prefix (-1 when absent). */
int net_parse_addr_spec(const char* spec, u32* addr, int* prefix);
/* The interface whose subnet contains addr (Linux getifaddrs; Windows would use GetAdaptersInfo): mask (network order). */
int net_find_subnet(u32 addr, u32* mask, char ifname[IF_NAMESIZE]);
/* Subnet of addr from /prefix (>= 0) or from the host's interfaces; *bcast = addr | ~mask, 0 when unknown (/32). */
void net_subnet_for(u32 addr, int prefix, u32* mask, u32* bcast, char ifname[IF_NAMESIZE]);
/* --adhoc-peers "a,b" (comma-separated IPv4). Call before the first socket (after net_reset in tests). */
void net_set_peers(const char* peers);
/* One warning per deprecated env var (W2048_ADHOC_PEERS, W2048_ADHOC_COEXIST) present; returns how many were printed. */
int net_warn_deprecated_env(FILE* out);
/* Logs the ad-hoc connect completing with the address reported to the guest. */
void net_log_connected(void);

/* Online mode (online-30, reshaped by online-56; docs/notes/hle-abi.md "Online mode"): off by default, as a console without the Online
 * Pass (and Vita3K without the W2048NETWORKPASS add-on). `--online` (net_online_enable) only enables it. The two names the game
 * looks up go where the user says: `--online-muis ENDPOINT` for wipeout2048.muis.online.scee.com, `--online-svo ENDPOINT` for
 * wipeout2048.online.scee.com; without one the name resolves through the host's DNS (getaddrinfo, IPv4). ENDPOINT is a dotted IPv4 with an
 * optional :port (host names are refused). Any other name is refused (net_online_lookup returns 0 and logs one warning line). */
void net_online_enable(int on);
int online_enabled(void);
/* which: 0 = MUIS, 1 = SVO. 1 and stored, or 0 and a message in `err` (size >= 128); state unchanged on failure. */
int net_online_endpoint(int which, const char* spec, char* err, size_t errsize);
/* Parses `IPV4[:PORT]`: host (<= hostsz) and port (0 = none). 0 with a message on an empty spec, a bad port (not 1-65535), IPv6,
 * a host name, 0.0.0.0 or 255.255.255.255. */
int net_endpoint_parse(const char* spec, char* host, size_t hostsz, u16* port, char* err, size_t errsize);
/* The decision for one name: 1 and *addr (network order), or 0 (refused: another name, or the host DNS does not know it). Logs it. */
int net_online_lookup(const char* name, u32* addr);
/* The port a connect to addr:port goes to: the endpoint's port override replaces the game's default port for it (MUIS 10071, SVO
 * 10062) when the destination is the endpoint's address; otherwise `port`. */
u16 net_online_connect_port(u32 addr, u16 port);
/* The first configured endpoint's address (network order), 0 if none; online_dns_addr() falls back to 127.0.0.1 (the address the
 * guest believes is its DNS server: a query to it is answered locally and never sent). */
u32 online_server_addr(void);
u32 online_dns_addr(void);
/* Tests: replace getaddrinfo (NULL restores it); net_online_reset clears the endpoints and the enable. */
void net_online_set_host_resolver(int (*fn)(const char*, u32*));
void net_online_reset(void);

/* Online DNS (online-37): the game's own resolver (FUN_81300eda, the MUIS/MAS host names) sends a UDP query to the
 * primary DNS that sceNetCtlInetGetInfo reports (the --online address, port 53). With --online a datagram sent to port 53
 * is answered here by net_online_lookup (the same rule as sceNetResolverStartNtoa), as an A record (addr 0: NXDOMAIN);
 * other query types get an empty NOERROR answer. `net_dns_qname` extracts the question name (returns its qtype, -1 if malformed). `net_dns_reply` builds the reply to a standard query (RFC 1035):
 * returns its length, or 0 when `q` is not a single-question query (or `cap` is too small). `addr` is network order. */
u32 net_dns_reply(const u8* q, u32 qlen, u32 addr, u8* out, u32 cap);
int net_dns_qname(const u8* q, u32 qlen, char* name, size_t cap);

/* Drops every socket and re-reads the environment (tests; nothing in a run calls it). */
void net_reset(void);
/* The guest address sceNetErrnoLoc answers for this thread. */
u32 net_errno_addr(const GuestCtx* c);

#endif
