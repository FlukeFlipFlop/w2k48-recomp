// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

/* src/overlays/lobby_trace.c - W2048_TRACE_LOBBY=1 (online-46): why the online lobby never starts its countdown (ANOM-107).
 * Entry-only traces (GUARDRAILS 49/51/91: never read state after calling guest_fn_gen_X; every hooked address is a
 * function entry in data/callgraph/functions.csv). Output (stderr, off by default, one switch), prefix `[lobby]`:
 *   0x810ea7c2  per-frame lobby update (r0 = HUD obj, lobby = [r0+0xa94], r2 = arg): the tuple, printed on change only:
 *               online byte [0x8187dca4], local DME index cache [0x815211ec] (what 0x81256114 returns), mgr = [0x8152063c],
 *               [mgr+0x10c] (host index, 0x81235284 compares it with the local index), [mgr+0xf0] (player count of GameInfoMsg),
 *               hostflag [r0+0xf14], [lobby+0x90] countdown deadline (float bits; 0 = idle, 0x81246fc2), NetPlayerObj count
 *               ((end-begin)>>2 of [lobby+0x48],[lobby+0x4c]), [lobby+0x94]/[lobby+0x95].
 *   0x81247260  start the host countdown (s0 = seconds)   0x812470ba  host event-block re-push (player count changed)
 *   0x81253266  register/send the event block (r0 delegate, r1 block, r2 size, first 12 bytes at r1)
 *   0x812573ac  start the race (player obj r0)            0x8124783a  joiner-side event block application (first 12 bytes at r0)
 *   0x812ff946  ClientInfoMsg store (r2 = sender index, [mgr+0xf0])   0x812472b6  countdown cancel
 *   0x81247002  all-client per-frame countdown check: [lobby+0x90], now ([mgr+0x58] raw ticks), [lobby+0x95], [lobby+0x88]+0x1a0
 *               (what 0x812573b6 reads), on change only.
 * `nm build/w2048-recomp-live` shows guest_fn_<entry> as T. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "guest.h"
#include "overlays.h"
#include "thread.h"
#include "net.h"
#include "hle.h"
#include "guest_fn_c.h"

extern u32 gxm_get_display_callbacks(void);

#define RD8(c, a) (*((const u8*)(c)->mem + (a)))
#define RD32(c, a) (*(const u32*)((const u8*)(c)->mem + (a)))
#define OK(a) ((a) >= 0x80000000u && (a) < 0xf0000000u)
#define RDS(c, a) (OK(a) ? RD32(c, a) : 0xdeadbeefu)

/* online-51: `--online-event ID[:SEED]` (W2048_ONLINE_EVENT, only with --online; main.c validates it). The host's event roll
 * (0x81246d3e, r1 != 0) is replaced by the forced id/seed and the 12-byte block pushes (0x81253266: lobby entry, the player-count
 * re-push 0x812470ba, the countdown start 0x81247260 which rolls a NEW seed into [lobby+0xfc]) are rewritten before they are sent,
 * so the host's own apply (0x8124783a) and every joiner see the forced pair. Entry hooks only (GUARDRAILS 91).
 * online-53 rule: the switch forces ONLY the session's first event: never after the first RACE-START of the session (fe_raced), and
 * never a block whose flag byte (+0x100, word 2 low byte) != 0. The post-race vote (0x810ebfb6 -> 0x812477da) keeps [lobby+0xf8/+0xfc]
 * and sets the flag byte from the vote counts ([+0xda4] < [+0xda0]); the host's re-push then carries {vote id, seed, flag}, which the
 * joiners resolve through [obj] (flag 1) or [obj+0xc0] (flag 0). Rewriting that pair made the host and the joiners pick different events. */
static int fe_state = -1; static u32 fe_id, fe_seed; static int fe_raced;
static int forced_event(void) {
    if (fe_state < 0) {
        const char* e = getenv("W2048_ONLINE_EVENT"); fe_state = 0;
        if (e && e[0] && online_enabled()) {
            char* end = NULL; unsigned long long id = strtoull(e, &end, 0), sd = 1;
            if (end != e && (*end == '\0' || *end == ':')) {
                if (*end == ':') sd = strtoull(end + 1, &end, 0);
                fe_id = (u32)id; fe_seed = (u32)sd; fe_state = 1;
                fprintf(stderr, "[lobby] online-event: forcing event id=0x%x seed=0x%x\n", fe_id, fe_seed);
            }
        }
    }
    return fe_state > 0;
}

/* online-51 mapping instrument (test only): W2048_ONLINE_EVENT_SWEEP=ID,ID,...:PERIOD (hex/decimal ids, PERIOD display frames,
 * default 240), --online only. From the first per-frame lobby update (0x810ea7c2) the lobby's event is replaced by each id in turn
 * every PERIOD frames through a synchronous call of 0x81246d3e(lobby, 0) (lookup + definition + panel update), so one lone-host run
 * shows every id's panel in the periodic dumps. Printed as `[lobby] SWEEP f=<frame> id=<id>` (match the frame in the dump name). */
static int sw_n = -1, sw_period = 240; static u32 sw_ids[64]; static unsigned sw_last = ~0u; static u32 sw_f0;
static void sweep_tick(GuestCtx* c, u32 lobby) {
    if (sw_n < 0) {
        const char* e = getenv("W2048_ONLINE_EVENT_SWEEP"); sw_n = 0;
        if (e && e[0] && online_enabled()) {
            char* end = (char*)e;
            while (sw_n < 64 && *end) {
                sw_ids[sw_n++] = (u32)strtoull(end, &end, 0);
                if (*end == ',') end++; else break;
            }
            if (*end == ':') sw_period = (int)strtol(end + 1, NULL, 0);
            if (sw_period < 30) sw_period = 30;
        }
    }
    if (sw_n <= 0 || !OK(lobby) || !hle_guest_call_sync) return;
    u32 f = gxm_get_display_callbacks();
    if (sw_f0 == 0) sw_f0 = f;
    unsigned idx = (f - sw_f0) / (unsigned)sw_period;
    if (idx == sw_last || idx >= (unsigned)sw_n) return;
    sw_last = idx;
    *(u32*)((u8*)c->mem + lobby + 0xf8) = sw_ids[idx]; *(u32*)((u8*)c->mem + lobby + 0xfc) = 1; *((u8*)c->mem + lobby + 0x100) = 0;
    hle_guest_call_sync(c, 0x81246d3fu, lobby, 0);
    fprintf(stderr, "[lobby] SWEEP f=%u id=0x%x (%u of %d) [f8]=0x%08x\n", f, sw_ids[idx], idx + 1, sw_n, RD32(c, lobby + 0xf8));
}

/* online-54: `--online-test-finish SECS` (W2048_ONLINE_TEST_FINISH, only with --online; main.c validates it). SECS display frames/60 after the
 * race state machine (0x811672e2, r1 = race object) first sees state [race+0x11d50] == 2 (racing = this instance's GO), the LOCAL player's
 * lap-time table is filled through the game's own SetLapTime (0x81228f04: r0 player id = [ship+0x58d8], r1 lap, r2 time; it stores the table
 * entry [G+p*0x18c+i*4+0x6dc], the net object copy and sends the 0xc message to the others), G = 0x8153fc40, laps = [G+0xc], ship = [race+0xfb88].
 * The game's per-frame IsRaceFinished (0x81165dd4: 0x81171238 = every lap time non-zero) then starts its own end-of-race deadline
 * ([race+0x2b904] = race clock + 0x9c40 ms = 40 s), the HUD countdown 0x811658f2 runs and the local end-race 0x81174766 follows; the others
 * receive the lap times and start their own 40 s deadline. Combat (mode [G+0xe4] 0x14/0x15, score target [G+0x24] vs float [ship+0x65c4]):
 * * the score is raised to the target instead (UNTESTED; [G+0xe4] read 0xffffffff in the online Race). Entry hook + nested guest call from the game's own thread (GUARDRAILS 91). */
static float tf_secs = -1.f; static unsigned tf_go, tf_done;
static void test_finish_tick(GuestCtx* c, u32 race) {
    if (tf_secs < 0.f) {
        const char* e = getenv("W2048_ONLINE_TEST_FINISH"); tf_secs = 0.f;
        if (e && e[0] && online_enabled()) { tf_secs = strtof(e, NULL); if (tf_secs > 0.f) fprintf(stderr, "[test-finish] armed: %.1f s after GO\n", tf_secs); }
    }
    if (tf_secs <= 0.f || tf_done || !OK(race) || !OK(race + 0x11d54)) return;
    u32 f = gxm_get_display_callbacks();
    if (!tf_go) {
        if (RD32(c, race + 0x11d50) != 2) return;
        tf_go = f ? f : 1; fprintf(stderr, "[test-finish] GO seen f=%u race=0x%08x\n", f, race); return;
    }
    if ((float)(f - tf_go) < tf_secs * 60.f || !hle_guest_call3) return;
    tf_done = 1;
    const u32 G = 0x8153fc40u, laps = RD32(c, G + 0xc), mode = RD32(c, G + 0xe4);
    for (u32 i = 0; i < 8; i++) {   /* ship array [race+0xfb68+4i] (0x81172616 GetShip); [race+0xfb88] is what 0x811658f2 treats as the local ship */
        u32 sh = RD32(c, race + 0xfb68 + 4 * i);
        if (OK(sh) && OK(sh + 0x6e54)) fprintf(stderr, "[test-finish] ship[%u]=0x%08x pid=%u type[+58dc]=%u lap[+6e50]=%u\n", i, sh, RD32(c, sh + 0x58d8), RD32(c, sh + 0x58dc), RD32(c, sh + 0x6e50));
    }
    u32 ship = 0;   /* the local ship: type [+0x58dc] == 0 (the others, remote players, are 1; measured run online-54: ship[2] pid 0 on the host) */
    for (u32 i = 0; i < 8 && !ship; i++) { u32 sh = RD32(c, race + 0xfb68 + 4 * i); if (OK(sh) && OK(sh + 0x6e54) && RD32(c, sh + 0x58dc) == 0) ship = sh; }
    if (!OK(ship) || !OK(ship + 0x6e54)) { fprintf(stderr, "[test-finish] no local ship (type 0), skipped\n"); return; }
    const u32 pid = RD32(c, ship + 0x58d8);
    fprintf(stderr, "[test-finish] f=%u FINISH mode=0x%x laps=%u local ship=0x%08x pid=%u state=%u\n", f, mode, laps, ship, pid, RD32(c, race + 0x11d50));
    if (mode == 0x14 || mode == 0x15) {
        float target = (float)RD32(c, G + 0x24); memcpy((u8*)c->mem + ship + 0x65c4, &target, 4);
        fprintf(stderr, "[test-finish] combat: score field [ship+0x65c4] raised to the target %.0f\n", target);
    } else if (laps > 0 && laps <= 99) {
        for (u32 i = 0; i < laps; i++) hle_guest_call3(c, 0x81228f05u, pid, i, 60000u + 1000u * i);
        fprintf(stderr, "[test-finish] SetLapTime x%u done; calling the local end-race 0x81174766\n", laps);
        if (hle_guest_call_sync) hle_guest_call_sync(c, 0x81174767u, race, 0);
        fprintf(stderr, "[test-finish] end-race returned, state=%u\n", RD32(c, race + 0x11d50));
    }
}
u64 guest_fn_812aef3e(GuestCtx* c, u64 entry_loc) {   /* RaceManager per-frame update (r0 = race, s0 = dt); the vtable slot of 0x812ad888's class */
    if (entry_loc == OVERLAY_ENTRY(0x812aef3eu, 1)) test_finish_tick(c, c->r[0]);
    return guest_fn_gen_812aef3e(c, entry_loc);
}

static int on = -1;
static int active(void) {
    if (on < 0) { const char* e = getenv("W2048_TRACE_LOBBY"); on = (e && e[0] && e[0] != '0'); }
    return on;
}
static const char* tname(void) {
    GuestThread* t = guest_thread_current();
    return t ? t->name : "?";
}
#define HEAD(...) lobby_head(__VA_ARGS__)

static void lobby_head(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
#include <stdarg.h>
static void lobby_head(const char* fmt, ...) {
    fprintf(stderr, "[lobby] f=%u t=%s ", gxm_get_display_callbacks(), tname());
    va_list ap; va_start(ap, fmt); vfprintf(stderr, fmt, ap); va_end(ap);
}

static void plist_hook(GuestCtx* c, const char* w);
static void blk(GuestCtx* c, u32 a, char* out) {
    if (!OK(a) || !OK(a + 12)) { snprintf(out, 64, "(bad ptr)"); return; }
    snprintf(out, 64, "%08x %08x %08x", RD32(c, a), RD32(c, a + 4), RD32(c, a + 8));
}

u64 guest_fn_810ea7c2(GuestCtx* c, u64 entry_loc) {
    if (entry_loc == OVERLAY_ENTRY(0x810ea7c2u, 1) && forced_event()) sweep_tick(c, RDS(c, c->r[0] + 0xa94));
    if (!active() || entry_loc != OVERLAY_ENTRY(0x810ea7c2u, 1)) return guest_fn_gen_810ea7c2(c, entry_loc);
    u32 o = c->r[0], lobby = RDS(c, o + 0xa94), mgr = RD32(c, 0x8152063c);
    u32 vals[16];
    vals[0] = RD8(c, 0x8187dca4);
    vals[1] = RD32(c, 0x815211ec);
    vals[2] = mgr;
    vals[3] = mgr ? RDS(c, mgr + 0x10c) : 0xfffffff0u;
    vals[4] = mgr ? RDS(c, mgr + 0xf0) : 0xfffffff0u;
    vals[5] = RD8(c, o + 0xf14);
    vals[6] = lobby ? RDS(c, lobby + 0x90) : 0xfffffff0u;
    u32 b = lobby ? RDS(c, lobby + 0x48) : 0, e = lobby ? RDS(c, lobby + 0x4c) : 0;
    vals[7] = b ? (e - b) >> 2 : 0;
    vals[8] = lobby && OK(lobby) ? RD8(c, lobby + 0x94) : 0xff;
    vals[9] = lobby && OK(lobby) ? RD8(c, lobby + 0x95) : 0xff;
    vals[10] = c->r[2] & 0xff;
    vals[11] = lobby;
    vals[12] = lobby && OK(lobby) ? RD32(c, lobby + 0xf8) : 0;
    vals[13] = lobby && OK(lobby) ? RD32(c, lobby + 0xfc) : 0;
    vals[14] = lobby && OK(lobby) ? RD8(c, lobby + 0x100) : 0;
    vals[15] = lobby && OK(lobby) ? RD32(c, lobby + 0x104) : 0;
    static u32 last[16];
    static int first = 1;
    static u64 calls;
    calls++;
    if (first || memcmp(last, vals, sizeof vals)) {
        first = 0;
        memcpy(last, vals, sizeof vals);
        HEAD("update#%llu obj=0x%08x lobby=0x%08x online=%u localidx_cache=%d mgr=0x%08x host_idx[mgr+10c]=%d mgr+f0=%d hostflag=%u "
             "cd[+90]=0x%08x count=%u [+94]=%u [+95]=%u r2=%u ev[+f8]=0x%08x [+fc]=0x%08x [+100]=%u [+104]=0x%08x\n",
             (unsigned long long)calls, o, vals[11], vals[0], (int)vals[1], vals[2], (int)vals[3], (int)vals[4], vals[5],
             vals[6], vals[7], vals[8], vals[9], vals[10], vals[12], vals[13], vals[14], vals[15]);
    }
    return guest_fn_gen_810ea7c2(c, entry_loc);
}

u64 guest_fn_81247260(GuestCtx* c, u64 entry_loc) {
    if (!active() || entry_loc != OVERLAY_ENTRY(0x81247260u, 1)) return guest_fn_gen_81247260(c, entry_loc);
    u32 s0; memcpy(&s0, &c->ext[0], 4);
    HEAD("START-COUNTDOWN 0x81247260 lobby=0x%08x s0=0x%08x\n", c->r[0], s0);
    return guest_fn_gen_81247260(c, entry_loc);
}

u64 guest_fn_812470ba(GuestCtx* c, u64 entry_loc) {
    if (!active() || entry_loc != OVERLAY_ENTRY(0x812470bau, 1)) return guest_fn_gen_812470ba(c, entry_loc);
    static u32 lastcnt = ~0u, lastr0;
    u32 l = c->r[0], b = RDS(c, l + 0x48), e = RDS(c, l + 0x4c), n = b ? (e - b) >> 2 : 0;
    if (n != lastcnt || l != lastr0) { /* per-frame function: print on change only */
        lastcnt = n; lastr0 = l;
        HEAD("EVENT-REPUSH-CHECK 0x812470ba lobby=0x%08x count=%u [+f4]=%u [+98]=0x%08x\n", l, n, RDS(c, l + 0xf4), RDS(c, l + 0x98));
    }
    return guest_fn_gen_812470ba(c, entry_loc);
}

u64 guest_fn_81253266(GuestCtx* c, u64 entry_loc) {
    if (entry_loc != OVERLAY_ENTRY(0x81253266u, 1)) return guest_fn_gen_81253266(c, entry_loc);
    u32 lob = RD32(c, 0x81520b44);
    if (c->r[2] == 12 && OK(lob) && c->r[1] == lob + 0xf8 && forced_event() && !fe_raced && !(*((u8*)c->mem + c->r[1] + 8))) {
        u32* b = (u32*)((u8*)c->mem + c->r[1]);
        if (b[0] != fe_id || b[1] != fe_seed) {
            if (active()) HEAD("EVENT-FORCED push: block id=0x%08x seed=0x%08x -> id=0x%08x seed=0x%08x\n", b[0], b[1], fe_id, fe_seed);
            b[0] = fe_id; b[1] = fe_seed;
        }
    }
    if (active()) {
        char b[64];
        blk(c, c->r[1], b);
        HEAD("EVENT-SEND 0x81253266 r0=0x%08x r1=0x%08x r2=%u r3=0x%08x block=[%s] lr=0x%08x\n", c->r[0], c->r[1], c->r[2], c->r[3], b, c->r[14]);
    }
    return guest_fn_gen_81253266(c, entry_loc);
}

u64 guest_fn_812573ac(GuestCtx* c, u64 entry_loc) {
    if (entry_loc == OVERLAY_ENTRY(0x812573acu, 1)) fe_raced = 1; /* online-53: the first race has started; --online-event no longer rewrites */
    if (!active() || entry_loc != OVERLAY_ENTRY(0x812573acu, 1)) return guest_fn_gen_812573ac(c, entry_loc);
    HEAD("RACE-START 0x812573ac playerobj=0x%08x lr=0x%08x\n", c->r[0], c->r[14]);
    plist_hook(c, "race-start");
    return guest_fn_gen_812573ac(c, entry_loc);
}

u64 guest_fn_8124783a(GuestCtx* c, u64 entry_loc) {
    if (!active() || entry_loc != OVERLAY_ENTRY(0x8124783au, 1)) return guest_fn_gen_8124783a(c, entry_loc);
    char b[64];
    blk(c, c->r[0], b);
    HEAD("EVENT-APPLY 0x8124783a r0=0x%08x block=[%s] lr=0x%08x\n", c->r[0], b, c->r[14]);
    return guest_fn_gen_8124783a(c, entry_loc);
}

u64 guest_fn_812ff946(GuestCtx* c, u64 entry_loc) {
    if (!active() || entry_loc != OVERLAY_ENTRY(0x812ff946u, 1)) return guest_fn_gen_812ff946(c, entry_loc);
    u32 mgr = RD32(c, 0x8153aff8);
    HEAD("CLIENTINFO 0x812ff946 r0=0x%08x r1=0x%08x sender_idx=%d body=0x%08x [mgr=0x%08x]+f0=%d +274=0x%08x\n", c->r[0], c->r[1],
         (int)c->r[2], c->r[3], mgr, (int)RDS(c, mgr + 0xf0), RDS(c, mgr + 0x274));
    return guest_fn_gen_812ff946(c, entry_loc);
}

u64 guest_fn_812472b6(GuestCtx* c, u64 entry_loc) {
    if (!active() || entry_loc != OVERLAY_ENTRY(0x812472b6u, 1)) return guest_fn_gen_812472b6(c, entry_loc);
    HEAD("COUNTDOWN-CANCEL 0x812472b6 lobby=0x%08x lr=0x%08x\n", c->r[0], c->r[14]);
    return guest_fn_gen_812472b6(c, entry_loc);
}

u64 guest_fn_81247002(GuestCtx* c, u64 entry_loc) {
    if (!active() || entry_loc != OVERLAY_ENTRY(0x81247002u, 1)) return guest_fn_gen_81247002(c, entry_loc);
    u32 l = c->r[0], mgr = RD32(c, 0x8152063c), po = RDS(c, l + 0x88);
    u32 v[6] = { RDS(c, l + 0x90), RDS(c, l + 0x95) & 0xff, RDS(c, l + 0x94) & 0xff, po, OK(po) ? RD8(c, po + 0x1a0) : 0xff, l };
    static u32 last[6];
    static int first = 1;
    if (first || memcmp(last, v, sizeof v)) {
        first = 0; memcpy(last, v, sizeof v);
        HEAD("COUNTDOWN-CHECK 0x81247002 lobby=0x%08x cd[+90]=0x%08x now_raw[mgr+58]=%u [+95]=%u [+94]=%u playerobj[+88]=0x%08x started[+1a0]=%u\n",
             l, v[0], mgr ? RDS(c, mgr + 0x58) : 0, v[1], v[2], v[3], v[4]);
    }
    return guest_fn_gen_81247002(c, entry_loc);
}

/* ---- online-47 additions: the event the lobby shows vs the event block, the HUD's WAITING count, player state setters ---- */
static void words(GuestCtx* c, u32 a, int n, char* out, size_t sz) {
    out[0] = 0;
    if (!OK(a) || !OK(a + 4u * n)) { snprintf(out, sz, "(bad ptr)"); return; }
    size_t o = 0;
    for (int i = 0; i < n && o + 10 < sz; i++) o += snprintf(out + o, sz - o, "%08x ", RD32(c, a + 4u * i));
}
static void str16(GuestCtx* c, u32 a, char* out) {
    out[0] = 0;
    if (!OK(a) || !OK(a + 16)) return;
    int i;
    for (i = 0; i < 16; i++) { u8 ch = RD8(c, a + i); if (ch < 32 || ch > 126) break; out[i] = (char)ch; }
    out[i] = 0;
}
#define HOOK(A, ...) \
    u64 guest_fn_##A(GuestCtx* c, u64 entry_loc) { \
        if (!active() || entry_loc != OVERLAY_ENTRY(0x##A##u, 1)) return guest_fn_gen_##A(c, entry_loc); \
        __VA_ARGS__ \
        return guest_fn_gen_##A(c, entry_loc); \
    }

/* 0x81246d3e (lobby, flag): flag != 0 draws a random id/seed into [lobby+0xf8]/[+0xfc]; then looks the event up (0x812ba9b6) */
u64 guest_fn_81246d3e(GuestCtx* c, u64 entry_loc) {
    if (entry_loc != OVERLAY_ENTRY(0x81246d3eu, 1)) return guest_fn_gen_81246d3e(c, entry_loc);
    if (active()) HEAD("EVENT-SET-RANDOM 0x81246d3e lobby=0x%08x flag=%u lr=0x%08x was[f8]=0x%08x [fc]=0x%08x\n", c->r[0], c->r[1] & 0xff, c->r[14], RDS(c, c->r[0] + 0xf8), RDS(c, c->r[0] + 0xfc));
    if ((c->r[1] & 0xff) && forced_event() && !fe_raced && OK(c->r[0]) && OK(c->r[0] + 0x108)) {
        /* r1 = 0 skips the random draw and keeps the lookup that follows, which reads [lobby+0xf8]/[+0xfc]/[+0x100] */
        *(u32*)((u8*)c->mem + c->r[0] + 0xf8) = fe_id; *(u32*)((u8*)c->mem + c->r[0] + 0xfc) = fe_seed;
        *((u8*)c->mem + c->r[0] + 0x100) = 0; c->r[1] = 0;
        if (active()) HEAD("EVENT-FORCED roll -> id=0x%08x seed=0x%08x\n", fe_id, fe_seed);
    }
    return guest_fn_gen_81246d3e(c, entry_loc);
}
HOOK(812477da, { HEAD("EVENT-SET-FLAG 0x812477da lobby=0x%08x flag=%u lr=0x%08x [f8]=0x%08x [fc]=0x%08x\n", c->r[0], c->r[1] & 0xff, c->r[14], RDS(c, c->r[0] + 0xf8), RDS(c, c->r[0] + 0xfc)); })
/* 0x812ba9b6 (event id, flag): event lookup/selection in the campaign manager [0x81966098] */
HOOK(812ba9b6, { u32 m = RD32(c, 0x81966098); char w[96]; words(c, m + 0x48, 6, w, sizeof w);
    HEAD("EVENT-LOOKUP 0x812ba9b6 id=0x%08x flag=%u lr=0x%08x mgr[0x81966098]=0x%08x mgr+48=[%s]\n", c->r[0], c->r[1] & 0xff, c->r[14], m, w); })
/* 0x812b5af2 (event definition pointer, from the lookup result) and 0x8105114a (same, 0) */
HOOK(812b5af2, { char w[200], s[20]; words(c, c->r[0], 16, w, sizeof w); str16(c, RDS(c, c->r[0]), s);
    /* online-54: the class, not raw words. A C++ object's word 0 is its vptr, an address in the image's rodata/data (0x8150xxxx-0x819xxxxx) whose
     * first slots are code addresses; anything else (a float, ASCII, a small int, a heap pointer) is NOT an event definition object. */
    u32 d = c->r[0], vp = RDS(c, d), s0 = (vp >= 0x81400000u && vp < 0x81a00000u) ? RDS(c, vp) : 0, s1 = (vp >= 0x81400000u && vp < 0x81a00000u) ? RDS(c, vp + 4) : 0;
    int isobj = vp >= 0x81400000u && vp < 0x81a00000u && s0 >= 0x81000000u && s0 < 0x81400000u;
    HEAD("EVENT-DEF 0x812b5af2 def=0x%08x lr=0x%08x class=%s vptr=0x%08x vt[0]=0x%08x vt[1]=0x%08x [%s] str0='%s'\n", d, c->r[14],
         isobj ? "OBJECT" : "NOT-AN-OBJECT", vp, s0, s1, w, s); })
HOOK(8105114a, { HEAD("EVENT-UIDEF 0x8105114a def=0x%08x r1=%u lr=0x%08x\n", c->r[0], c->r[1], c->r[14]); })
/* the lobby HUD (draws WAITING FOR MORE PLAYERS): on change, the count it computes (0x81253728 of lobby+0x40) and the mode block */
HOOK(81055a16, { u32 l = RD32(c, 0x81520b44), b = OK(l) ? RD32(c, l + 0x48) : 0, e = OK(l) ? RD32(c, l + 0x4c) : 0, n = b ? (e - b) >> 2 : 0;
    u32 gm = RD32(c, 0x81521208), mode = OK(gm) ? RDS(c, gm + 0x1002c) : 0xdeadbeefu;
    static u32 lastn = ~0u, lastm = ~0u, lastl;
    if (n != lastn || mode != lastm || l != lastl) { lastn = n; lastm = mode; lastl = l;
        HEAD("HUD 0x81055a16 lobby[0x81520b44]=0x%08x count=%u mode-block=0x%08x [+1002c]=%u lr=0x%08x\n", l, n, gm, mode, c->r[14]); } })
/* player-object state setters (0x81257338 state 1, 0x8125734c state 3 + started 0, 0x81257330 state 0) */
static void pstate(GuestCtx* c, const char* what) {
    u32 o = c->r[0]; char nm[20];
    str16(c, o + 0x160, nm);
    HEAD("PLAYER-%s obj=0x%08x lr=0x%08x was state[+184]=%u started[+1a0]=%u name[+160]='%s'\n", what, o,
         c->r[14], OK(o) ? RD8(c, o + 0x184) : 0xff, OK(o) ? RD8(c, o + 0x1a0) : 0xff, nm);
}
HOOK(81257338, { pstate(c, "SET1"); })
HOOK(8125734c, { pstate(c, "SET3"); })
HOOK(81257330, { pstate(c, "SET0"); })
/* the lobby's player vector ([lobby+0x48..+0x4c], what the ModeManager gate walks): per player obj, state [+184], started [+1a0], name [+160] */
static void plist(GuestCtx* c, const char* what, int onchange) {
    u32 l = RD32(c, 0x81520b44);
    if (!OK(l)) return;
    u32 b = RD32(c, l + 0x48), e = RD32(c, l + 0x4c), n = b ? (e - b) >> 2 : 0;
    char buf[400]; size_t o = 0; u32 h = n;
    buf[0] = 0;
    for (u32 i = 0; i < n && i < 8; i++) {
        u32 p = RDS(c, b + 4 * i); char nm[20];
        str16(c, p + 0x160, nm);
        u32 st = OK(p) ? RD8(c, p + 0x184) : 0xff, sd = OK(p) ? RD8(c, p + 0x1a0) : 0xff;
        h = h * 31 + p + st * 7 + sd * 13;
        o += snprintf(buf + o, sizeof buf - o, " [%u]=0x%08x st=%u started=%u '%s'", i, p, st, sd, nm);
    }
    static u32 last; static const char* lw;
    if (onchange && h == last && lw == what) return;
    last = h; lw = what;
    HEAD("PLAYERS(%s) lobby=0x%08x n=%u local[+88]=0x%08x:%s\n", what, l, n, RDS(c, l + 0x88), buf);
}
HOOK(812acdc8, { static u32 lr0 = 0; static u64 n; n++; if (c->r[0] != lr0) { lr0 = c->r[0];
        HEAD("MODEMGR 0x812acdc8 r0=0x%08x r1=0x%08x call#%llu lr=0x%08x\n", c->r[0], c->r[1], (unsigned long long)n, c->r[14]); }
    plist(c, "modemgr", 1); })
static void plist_hook(GuestCtx* c, const char* w) { plist(c, w, 0); }

/* online-48: the Netify replication layer (strings NetifyStream/NetifyMutex; manager singleton [0x815211e0], per-source seen flags at mgr+0x34+src).
 *   0x81254a5a  send a Netify message (r0 this, r1 ?, r2 key, r3 data, [sp] length): the wire form is the sceNetSendmsg that follows
 *   0x81254d4c  DME receive callback (r2 = source DME index, r3 = data): the NetifyStream decode 0x81254166 starts with a type byte 0..5
 * plist(on change) runs at both entries, so a remote state change is printed right after the message that preceded it. */
static void hexat(GuestCtx* c, u32 a, int n, char* out, size_t cap) {
    size_t o = 0; out[0] = 0;
    if (!OK(a) || !OK(a + n)) { snprintf(out, cap, "(bad ptr)"); return; }
    for (int i = 0; i < n && o + 3 < cap; i++) o += snprintf(out + o, cap - o, "%02x", RD8(c, a + i));
}
HOOK(81254a5a, { char h[80]; u32 sp = c->r[13]; hexat(c, c->r[3], 24, h, sizeof h);
    HEAD("NETIFY-SEND this=0x%08x r1=0x%08x key=0x%08x len=%u data=%s lr=0x%08x\n", c->r[0], c->r[1], c->r[2], RDS(c, sp), h, c->r[14]);
    plist(c, "netify-tx", 1); })
HOOK(81254d4c, { char h[80]; hexat(c, c->r[3], 24, h, sizeof h);
    HEAD("NETIFY-RECV r0=0x%08x r1=0x%08x src=%u data=%s\n", c->r[0], c->r[1], c->r[2], h);
    plist(c, "netify-rx", 1); })
