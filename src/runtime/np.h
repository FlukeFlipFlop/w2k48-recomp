// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

/* Online-mode NP, NetCtl-info and ticket support (online-33). Everything here answers only with `--online`
 * (net.h online_enabled()); offline, each import below answers -1 exactly as the image's own stub did before (the
 * offline default must not change). Facts, ABI sources and the decompiled call sites: docs/notes/hle-abi.md "NP ticket
 * chain and online gates (online-33)". Tracing: W2048_TRACE_ONLINE=1 (all `[online]` lines). */
#ifndef NP_H
#define NP_H

#include "guest.h"
#include "hle.h"

/* Imports owned by np.c (sceNpCheckCallback, sceNpTerm, sceNpAuth*, sceNpBasic*, sceHttp/sceSsl Init/Term,
 * sceNetTerm, sceNetCtlInetGetResult, sceKernelGetOpenPsId). Terminated by a NULL name; consulted by hle_lookup. */
extern const HleEntry np_entries[];

/* 1 when W2048_TRACE_ONLINE is set: every `[online]` stderr line is behind it. */
int online_trace(void);

/* The console user name / NP online id (3-16 characters), --online-username, the harness alias W2048_USERNAME, or "W2048".
 * One source of truth: the sceNpManagerGetNpId answer, the ticket's online id and the OpenPsId derive from it. */
const char* hle_user_name(void);
/* PSN online-ID check (3-16 of [A-Za-z0-9_-]); 0 with a message in err. hle_set_user_name checks, then stores (call before
 * the first hle_user_name). */
int hle_user_name_check(const char* name, char* err, size_t errsz);
int hle_set_user_name(const char* name, char* err, size_t errsz);

/* Ticket layout: tools/client/ticket.py (XI5 ticket, version 4.0 by default = the PS Vita layout, 248 bytes for the default ids;
 * 2.1 = 258 bytes via W2048_NP_TICKET_VERSION=2.1). Writes the ticket into `out`
 * and returns its length, or 0 when `cap` is too small. `now_ms` is the host clock in
 * milliseconds since 1970: issued = now, expiry = now + 1 h (knobs above). `service_id` is "UP9000-<TITLE9>_00" (at most 23
 * characters), `country` at most 3. Deterministic for fixed arguments. */
#define NP_TICKET_MAX 512
/* Default timestamps (ticket_age policy, docs/notes/hle-abi.md "NP ticket"): issued = now + OFFSET, expiry = issued + VALIDITY. */
#define NP_TICKET_ISSUED_OFFSET_S 0
#define NP_TICKET_VALIDITY_S 3600
#define NP_TICKET_DEFAULT_VERSION 0x4000   /* online-61: what a real PS Vita sends; 0x2101 via W2048_NP_TICKET_VERSION=2.1 */
/* Explicit-times builder (version 0x2101 or 0x4000; 0 on any other or a short `cap`). np_ticket_build applies the defaults
 * and the W2048_NP_TICKET_* debug knobs, then prints the always-on "[online] NP ticket:" line. */
size_t np_ticket_build_at(u8* out, size_t cap, u32 version, const char* online_id, u64 user_id, u64 issued_ms, u64 expires_ms,
                          const char* service_id, const char* country);
size_t np_ticket_build(u8* out, size_t cap, const char* online_id, u64 user_id, u64 now_ms, const char* service_id,
                       const char* country);
/* The account id the HLE puts in its ticket: a stable 40-bit hash of the online id (never 0). */
u64 np_user_id(const char* online_id);
/* sceNpAuthGetTicketParam: fills out[256] (SceNpTicketParam) for `param_id` (0..11) from the ticket bytes. 0 or an
 * SCE_NP_AUTH_ERROR_* code. */
int np_ticket_param(const u8* ticket, u32 len, u32 param_id, u8* out);

/* sceKernelGetOpenPsId: 16 deterministic bytes derived from the user name. */
void np_open_psid(const char* name, u8 out[16]);

/* sceNetCtlInetGetInfo for online mode: fills `out` (a SceNetCtlInfo, 256 bytes) for `code` and returns the number of
 * bytes the code defines (the caller copies exactly that many), or 0 when the code is unknown (out untouched). */
u32 np_netctl_info(u32 code, u8* out);
/* The host's outbound IPv4 address and netmask towards the --online server (network order); 127.0.0.1 and
 * 255.0.0.0 for a loopback server. */
void np_host_ipv4(u32* ip, u32* mask);

/* Tests: pin the clock used when a ticket is issued (0 = host clock), drop all NP state. */
void np_test_set_now_ms(u64 now_ms);
void np_reset(void);

#endif
