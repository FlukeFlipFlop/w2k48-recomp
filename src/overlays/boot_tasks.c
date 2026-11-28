// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

/* src/overlays/boot_tasks.c - W2048_TRACE_BOOT_TASKS=1 (online-37): the boot online-task list.
 *
 * The frontend's boot object (seen 0x860a3d50) runs a list of tasks (WaitForTicket, TrophyInit, InitAvatar,
 * CheckAgeRestrictions, InitNP, Muis, RetrieveURIStore, ... - $S notes B19). Current task index at obj+0xa88,
 * its name inline at obj+0x1f0+idx*0x2c (private notes, "online-36 additions").
 *   0x8110ce22  task DONE (obj+0x1e4 |= 1)      0x8110ce14  task FAIL (obj+0x1e4 |= 2)
 *   0x8110e64e  Task_NetworkChecks(obj): the per-frame dispatcher while a task runs
 * Output (stderr, off by default; one switch):
 *   [task] DONE|FAIL f=<frame> idx=<n> name="..." ... lr=0x...   each transition (lr = the caller that finished/failed it)
 *   [task] CURRENT f=<frame> idx=<n> name="..."            at most once per wall-clock second while polled
 *   [task-import] <task>: <lib>::<name> -> -1 (answered|UNMAPPED) lr=0x...   first time per (import, task)
 * Interposed at link time (GUARDRAILS 49/51): `nm` must show guest_fn_8110ce22/ce14/e64e as T. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "guest.h"
#include "overlays.h"
#include "guest_fn_c.h"

extern u32 gxm_get_display_callbacks(void);
extern int boot_tasks_trace_on;

#define RD8(c, a) (*((const u8*)(c)->mem + (a)))
#define RD32(c, a) (*(const u32*)((const u8*)(c)->mem + (a)))

static int on = -1;
static int active(void) {
    if (on < 0) {
        const char* e = getenv("W2048_TRACE_BOOT_TASKS");
        on = (e && e[0] && e[0] != '0');
        boot_tasks_trace_on = on;
    }
    return on;
}

static char cur_name[32];
static u32 cur_frame;      /* frame of the last dispatcher call / transition; 0 = no task */

static void note_task(GuestCtx* c, u32 o) {
    u32 idx = RD32(c, o + 0xa88);
    if (idx > 64) { cur_name[0] = 0; return; }
    snprintf(cur_name, sizeof cur_name, "%.28s", (const char*)c->mem + o + 0x1f0 + idx * 0x2c);
    cur_frame = gxm_get_display_callbacks() + 1;
}

static void trans(GuestCtx* c, const char* why) {
    u32 o = c->r[0];
    note_task(c, o);
    fprintf(stderr, "[task] %s f=%u obj=0x%08x idx=%u name=\"%s\" +1e4=%u +1c8=%u +1e8=%u lr=0x%08x\n", why,
            gxm_get_display_callbacks(), o, RD32(c, o + 0xa88), cur_name, RD32(c, o + 0x1e4),
            RD8(c, o + 0x1c8), RD8(c, o + 0x1e8), c->r[14]);
}

u64 guest_fn_8110ce22(GuestCtx* c, u64 entry_loc) {
    if (!active() || entry_loc != OVERLAY_ENTRY(0x8110ce22u, 1)) return guest_fn_gen_8110ce22(c, entry_loc);
    trans(c, "DONE");
    return guest_fn_gen_8110ce22(c, entry_loc);
}

u64 guest_fn_8110ce14(GuestCtx* c, u64 entry_loc) {
    if (!active() || entry_loc != OVERLAY_ENTRY(0x8110ce14u, 1)) return guest_fn_gen_8110ce14(c, entry_loc);
    trans(c, "FAIL");
    return guest_fn_gen_8110ce14(c, entry_loc);
}

u64 guest_fn_8110e64e(GuestCtx* c, u64 entry_loc) {
    if (!active() || entry_loc != OVERLAY_ENTRY(0x8110e64eu, 1)) return guest_fn_gen_8110e64e(c, entry_loc);
    static time_t last;
    note_task(c, c->r[0]);
    time_t now = time(NULL);
    if (now != last) {
        last = now;
        fprintf(stderr, "[task] CURRENT f=%u idx=%u name=\"%s\"\n", gxm_get_display_callbacks(),
                RD32(c, c->r[0] + 0xa88), cur_name);
    }
    return guest_fn_gen_8110e64e(c, entry_loc);
}

/* Called from main.c's import dispatch for an import that answered -1 or has no implementation. */
void boot_tasks_note_import(const char* lib, const char* name, u32 r0, int unmapped, u32 lr) {
    (void)r0;
    /* a task is current if the dispatcher ran within the last 120 frames */
    if (!cur_name[0] || gxm_get_display_callbacks() > cur_frame + 120) return;
    enum { N = 512 };
    static struct { const char* name; char task[32]; } seen[N];
    static int nseen;
    for (int i = 0; i < nseen; i++)
        if (seen[i].name == name && strcmp(seen[i].task, cur_name) == 0) return;
    if (nseen < N) { seen[nseen].name = name; snprintf(seen[nseen].task, 32, "%s", cur_name); nseen++; }
    fprintf(stderr, "[task-import] %s: %s::%s -> -1 (%s) lr=0x%08x f=%u\n", cur_name, lib, name,
            unmapped ? "UNMAPPED" : "answered", lr, gxm_get_display_callbacks());
}
