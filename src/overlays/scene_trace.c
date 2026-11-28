// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

/* src/overlays/scene_trace.c - Scene graph traversal instrumentation */
#include <stdio.h>
#include <stdlib.h>
#include <ctype.h>
#include "guest.h"
#include "overlays.h"
#include "guest_fn_c.h"
#include "thread.h"

extern u64 guest_fn_gen_812218e0(GuestCtx* c, u64 entry_loc);
extern u64 guest_fn_gen_8121bce2(GuestCtx* c, u64 entry_loc);
extern u64 guest_fn_gen_8102f6d0(GuestCtx* c, u64 entry_loc);
extern u64 guest_fn_gen_812888b0(GuestCtx* c, u64 entry_loc);
extern u64 guest_fn_gen_8129423e(GuestCtx* c, u64 entry_loc);
extern u64 guest_fn_gen_813dbaf0(GuestCtx* c, u64 entry_loc);
extern u64 guest_fn_gen_813dbb40(GuestCtx* c, u64 entry_loc);
extern u64 guest_fn_gen_8102bfdc(GuestCtx* c, u64 entry_loc);
extern u64 guest_fn_gen_8101bc7a(GuestCtx* c, u64 entry_loc);
extern u64 guest_fn_gen_813b7fc4(GuestCtx* c, u64 entry_loc);
extern u64 guest_fn_gen_813b6b74(GuestCtx* c, u64 entry_loc);
extern u64 guest_fn_gen_81041426(GuestCtx* c, u64 entry_loc);
extern u64 guest_fn_gen_8102d2d8(GuestCtx* c, u64 entry_loc);
extern u64 guest_fn_gen_8103f11e(GuestCtx* c, u64 entry_loc);
extern u64 guest_fn_gen_812f35d2(GuestCtx* c, u64 entry_loc);
extern u32 gxm_get_display_callbacks(void);

static int is_printable_str(const char* s, int min_len, int max_len) {
    if (!s) return 0;
    int len = 0;
    while (len < max_len && s[len] != 0) {
        if (!isprint((unsigned char)s[len])) return 0;
        len++;
    }
    return (len >= min_len);
}

static void dump_subtree(GuestCtx* c, u32 node, int depth, const char* label) {
    if (node == 0 || depth > 10) return;
    u32 vt = ir_read32_impl(c, node);
    u32 par = ir_read32_impl(c, node + 0x20);
    u32 ch = ir_read32_impl(c, node + 0x24);
    u32 sib = ir_read32_impl(c, node + 0x28);
    u32 fl = ir_read32_impl(c, node + 0x30);
    u32 m5 = (vt != 0) ? ir_read32_impl(c, vt + 0x14) : 0;
    u32 m6 = (vt != 0) ? ir_read32_impl(c, vt + 0x18) : 0;

    char name_buf[64] = "";
    for (u32 off = 4; off <= 0x40; off += 4) {
        u32 ptr = ir_read32_impl(c, node + off);
        if (ptr >= 0x81000000 && ptr < 0x81900000) {
            const char* s = (const char*)(c->mem + ptr);
            if (is_printable_str(s, 3, 40)) {
                snprintf(name_buf, sizeof(name_buf), " name=\"%s\"", s);
                break;
            }
        }
    }

    fprintf(stderr, "[tree:%s] d=%d node=0x%08x vt=0x%08x m5=0x%08x m6=0x%08x fl=0x%08x par=0x%08x ch=0x%08x sib=0x%08x%s%s\n",
            label, depth, node, vt, m5, m6, fl, par, ch, sib,
            (fl & 8) ? " [SKIP:bit3]" : "",
            name_buf);

    if (ch != 0) {
        u32 curr = ch;
        while (curr != 0) {
            dump_subtree(c, curr, depth + 1, label);
            curr = ir_read32_impl(c, curr + 0x28); /* next sibling */
        }
    }
}

static int scene_trace_enabled = -1;
static inline int scene_trace_active(void) {
    if (__builtin_expect(scene_trace_enabled < 0, 0)) {
        const char* e = getenv("W2048_TRACE_SCENE");
        scene_trace_enabled = (e && atoi(e) > 0) ? 1 : 0;
    }
    return scene_trace_enabled;
}

static u32 last_logged_frame = 0;

u64 guest_fn_812218e0(GuestCtx* c, u64 entry_loc) {
    if (__builtin_expect(!scene_trace_active(), 1)) {
        return guest_fn_gen_812218e0(c, entry_loc);
    }
    if (entry_loc != OVERLAY_ENTRY(0x812218e0u, 1)) {
        return guest_fn_gen_812218e0(c, entry_loc);
    }

    u32 frame = gxm_get_display_callbacks();

    if (frame >= 1300 && (frame % 200 == 0) && frame != last_logged_frame) {
        last_logged_frame = frame;
        u32 track_obj = ir_read32_impl(c, 0x818af8c8u);
        fprintf(stderr, "[periodic-check] f=%u DAT_818af8c8=0x%08x\n", frame, track_obj);
        if (track_obj >= 0x81000000 && track_obj < 0x8A000000) {
            dump_subtree(c, track_obj, 0, "TRACK");
        }
    }

    if (frame == 2100) {
        static int dumped_frame_2100 = 0;
        if (!dumped_frame_2100) {
            dumped_frame_2100 = 1;
            u32 root = ir_read32_impl(c, 0x8153fb10u); /* GameRoot */
            fprintf(stderr, "[frame-2100] DUMPING ROOT HIERARCHY from 0x8153fb10 (val=0x%08x)\n", root);
            dump_subtree(c, root, 0, "ROOT");

            u32 track_obj = ir_read32_impl(c, 0x818af8c8u);
            fprintf(stderr, "[frame-2100] DUMPING TRACK HIERARCHY from 0x818af8c8 (val=0x%08x)\n", track_obj);
            dump_subtree(c, track_obj, 0, "TRACK");
        }

        u32 node = c->r[0];
        u32 vtable = ir_read32_impl(c, node);
        u32 par = ir_read32_impl(c, node + 0x20);
        u32 child = ir_read32_impl(c, node + 0x24);
        u32 sib = ir_read32_impl(c, node + 0x28);
        u32 flags = ir_read32_impl(c, node + 0x30);
        u32 m5 = (vtable != 0) ? ir_read32_impl(c, vtable + 0x14) : 0;
        u32 m6 = (vtable != 0) ? ir_read32_impl(c, vtable + 0x18) : 0;

        char name_buf[64] = "";
        for (u32 off = 4; off <= 0x40; off += 4) {
            u32 ptr = ir_read32_impl(c, node + off);
            if (ptr >= 0x81000000 && ptr < 0x81900000) {
                const char* s = (const char*)(c->mem + ptr);
                if (is_printable_str(s, 3, 40)) {
                    snprintf(name_buf, sizeof(name_buf), " name=\"%s\"", s);
                    break;
                }
            }
        }

        fprintf(stderr, "[scene-2100] node=0x%08x vt=0x%08x m5=0x%08x m6=0x%08x fl=0x%08x par=0x%08x ch=0x%08x sib=0x%08x%s%s\n",
                node, vtable, m5, m6, flags, par, child, sib,
                (flags & 8) ? " [SKIP:bit3]" : "",
                name_buf);
    }

    return guest_fn_gen_812218e0(c, entry_loc);
}

u64 guest_fn_8121bce2(GuestCtx* c, u64 entry_loc) {
    if (__builtin_expect(!scene_trace_active(), 1)) {
        return guest_fn_gen_8121bce2(c, entry_loc);
    }
    if (entry_loc != OVERLAY_ENTRY(0x8121bce2u, 1)) {
        return guest_fn_gen_8121bce2(c, entry_loc);
    }
    u32 frame = gxm_get_display_callbacks();
    fprintf(stderr, "[track-init] f=%u entry r0=0x%08x r1=0x%08x r2=0x%08x r3=0x%08x\n",
            frame, c->r[0], c->r[1], c->r[2], c->r[3]);
    u64 res = guest_fn_gen_8121bce2(c, entry_loc);
    u32 track_obj = ir_read32_impl(c, 0x818af8c8u);
    fprintf(stderr, "[track-init] f=%u returned res=%llu r0=0x%08x DAT_818af8c8=0x%08x\n",
            frame, (unsigned long long)res, c->r[0], track_obj);
    if (track_obj >= 0x81000000 && track_obj < 0x8A000000) {
        u32 vt = ir_read32_impl(c, track_obj);
        u32 par = ir_read32_impl(c, track_obj + 0x20);
        u32 ch = ir_read32_impl(c, track_obj + 0x24);
        u32 sib = ir_read32_impl(c, track_obj + 0x28);
        u32 fl = ir_read32_impl(c, track_obj + 0x30);
        fprintf(stderr, "[track-init] track_obj vt=0x%08x fl=0x%08x par=0x%08x ch=0x%08x sib=0x%08x\n",
                vt, fl, par, ch, sib);
    }
    return res;
}

u64 guest_fn_8102f6d0(GuestCtx* c, u64 entry_loc) {
    if (__builtin_expect(!scene_trace_active(), 1)) {
        return guest_fn_gen_8102f6d0(c, entry_loc);
    }
    if (entry_loc != OVERLAY_ENTRY(0x8102f6d0u, 1)) {
        return guest_fn_gen_8102f6d0(c, entry_loc);
    }
    u32 frame = gxm_get_display_callbacks();
    u32 arg0 = c->r[0];
    char arg0_str[64] = "";
    if (arg0 >= 0x81000000 && arg0 < 0x8A000000) {
        const char* s = (const char*)(c->mem + arg0);
        if (is_printable_str(s, 1, 60)) {
            snprintf(arg0_str, sizeof(arg0_str), " str=\"%s\"", s);
        }
    }
    fprintf(stderr, "[env-load] f=%u entry r0=0x%08x%s r1=0x%08x r2=0x%08x r3=0x%08x\n",
            frame, arg0, arg0_str, c->r[1], c->r[2], c->r[3]);
    u64 res = guest_fn_gen_8102f6d0(c, entry_loc);
    fprintf(stderr, "[env-load] f=%u return res=%llu r0=0x%08x\n",
            frame, (unsigned long long)res, c->r[0]);
    return res;
}

u64 guest_fn_812888b0(GuestCtx* c, u64 entry_loc) {
    if (__builtin_expect(!scene_trace_active(), 1)) {
        return guest_fn_gen_812888b0(c, entry_loc);
    }
    if (entry_loc != OVERLAY_ENTRY(0x812888b0u, 1)) {
        return guest_fn_gen_812888b0(c, entry_loc);
    }
    u32 frame = gxm_get_display_callbacks();
    u32 node = c->r[0];
    u32 path_ptr = c->r[1];
    char path_buf[128] = "";
    if (path_ptr >= 0x81000000 && path_ptr < 0x8A000000) {
        const char* s = (const char*)(c->mem + path_ptr);
        if (is_printable_str(s, 1, 120)) {
            snprintf(path_buf, sizeof(path_buf), " path=\"%s\"", s);
        }
    }
    fprintf(stderr, "[mesh-load] f=%u node=0x%08x%s r2=0x%08x r3=0x%08x\n",
            frame, node, path_buf, c->r[2], c->r[3]);
    return guest_fn_gen_812888b0(c, entry_loc);
}

u64 guest_fn_8129423e(GuestCtx* c, u64 entry_loc) {
    if (__builtin_expect(!scene_trace_active(), 1)) {
        return guest_fn_gen_8129423e(c, entry_loc);
    }
    if (entry_loc != OVERLAY_ENTRY(0x8129423eu, 1)) {
        return guest_fn_gen_8129423e(c, entry_loc);
    }
    u32 frame = gxm_get_display_callbacks();
    u32 queue = c->r[0];
    u32 count = (queue >= 0x81000000 && queue < 0x8A000000) ? ir_read32_impl(c, queue + 0x43a0) : 0;
    if (frame >= 2000 && (frame % 50 == 0 || frame == 2100)) {
        fprintf(stderr, "[queue-disp] f=%u queue=0x%08x count=%u\n", frame, queue, count);
        for (u32 i = 0; i < count && i < 32; i++) {
            u32 item = ir_read32_impl(c, queue + 0x520 + 8 * i);
            u32 param = ir_read32_impl(c, queue + 0x524 + 8 * i);
            u32 vt = (item >= 0x81000000 && item < 0x8A000000) ? ir_read32_impl(c, item) : 0;
            u32 m7 = (vt >= 0x81000000 && vt < 0x8A000000) ? ir_read32_impl(c, vt + 0x1c) : 0;
            fprintf(stderr, "[queue-disp]   [%u] obj=0x%08x param=0x%08x vt=0x%08x m7=0x%08x\n",
                    i, item, param, vt, m7);
        }
    }
    return guest_fn_gen_8129423e(c, entry_loc);
}

u64 guest_fn_813dbaf0(GuestCtx* c, u64 entry_loc) {
    if (__builtin_expect(!scene_trace_active(), 1)) {
        return guest_fn_gen_813dbaf0(c, entry_loc);
    }
    if (entry_loc != OVERLAY_ENTRY(0x813dbaf0u, 1)) {
        return guest_fn_gen_813dbaf0(c, entry_loc);
    }
    u32 frame = gxm_get_display_callbacks();
    if (frame >= 2000 && (frame % 50 == 0 || frame == 2100)) {
        fprintf(stderr, "[livehook-m5] f=%u obj=0x%08x r1=0x%08x r2=0x%08x\n",
                frame, c->r[0], c->r[1], c->r[2]);
    }
    return guest_fn_gen_813dbaf0(c, entry_loc);
}

u64 guest_fn_813dbb40(GuestCtx* c, u64 entry_loc) {
    if (__builtin_expect(!scene_trace_active(), 1)) {
        return guest_fn_gen_813dbb40(c, entry_loc);
    }
    if (entry_loc != OVERLAY_ENTRY(0x813dbb40u, 1)) {
        return guest_fn_gen_813dbb40(c, entry_loc);
    }
    u32 frame = gxm_get_display_callbacks();
    if (frame >= 2000 && (frame % 50 == 0 || frame == 2100)) {
        fprintf(stderr, "[livehook-m7] f=%u obj=0x%08x r1=0x%08x r2=0x%08x\n",
                frame, c->r[0], c->r[1], c->r[2]);
    }
    return guest_fn_gen_813dbb40(c, entry_loc);
}

u64 guest_fn_8102bfdc(GuestCtx* c, u64 entry_loc) {
    if (__builtin_expect(!scene_trace_active(), 1)) {
        return guest_fn_gen_8102bfdc(c, entry_loc);
    }
    if (entry_loc != OVERLAY_ENTRY(0x8102bfdcu, 1)) {
        return guest_fn_gen_8102bfdc(c, entry_loc);
    }
    u32 frame = gxm_get_display_callbacks();
    if (frame >= 2000 && (frame % 50 == 0 || frame == 2100)) {
        fprintf(stderr, "[livehook-call-8101bc7a] f=%u r0=0x%08x r1=0x%08x\n",
                frame, c->r[0], c->r[1]);
    }
    return guest_fn_gen_8102bfdc(c, entry_loc);
}

u64 guest_fn_8101bc7a(GuestCtx* c, u64 entry_loc) {
    if (__builtin_expect(!scene_trace_active(), 1)) {
        return guest_fn_gen_8101bc7a(c, entry_loc);
    }
    if (entry_loc != OVERLAY_ENTRY(0x8101bc7au, 1)) {
        return guest_fn_gen_8101bc7a(c, entry_loc);
    }
    u32 frame = gxm_get_display_callbacks();
    u32 track_res_ptr = ir_read32_impl(c, 0x816a3b94u);
    u32 track_res = (track_res_ptr >= 0x81000000 && track_res_ptr < 0x8A000000) ? ir_read32_impl(c, track_res_ptr) : 0;
    u32 chunk_count = (track_res >= 0x81000000 && track_res < 0x8A000000) ? (ir_read16_impl(c, track_res + 0x28)) : 0;
    u32 vec_b_pre = ir_read32_impl(c, 0x816af3d0u);
    u32 vec_e_pre = ir_read32_impl(c, 0x816af3d4u);

    if (frame >= 2000 && (frame % 50 == 0 || frame == 2100)) {
        u8 mode_4d80 = ir_read8_impl(c, 0x816a4d80u);
        u8 mode_4d84 = ir_read8_impl(c, 0x816a4d84u);
        u32 pvs_ptr = ir_read32_impl(c, 0x816a3ef8u);
        u32 pvs_bits = (pvs_ptr >= 0x81000000 && pvs_ptr < 0x8A000000) ? ir_read32_impl(c, pvs_ptr + 8) : 0;
        u32 env_mgr = ir_read32_impl(c, 0x815247e0u);
        fprintf(stderr, "[fn-8101bc7a-entry] f=%u track_res_ptr=0x%08x (res=0x%08x chunks=%u) 4d80=%u 4d84=%u pvs_ptr=0x%08x(bits=0x%08x) env_mgr=0x%08x vec_pre=[0x%08x..0x%08x](%u)\n",
                frame, track_res_ptr, track_res, chunk_count, mode_4d80, mode_4d84, pvs_ptr, pvs_bits, env_mgr,
                vec_b_pre, vec_e_pre, (vec_e_pre >= vec_b_pre) ? (vec_e_pre - vec_b_pre) / 8 : 0);
    }

    u64 res = guest_fn_gen_8101bc7a(c, entry_loc);

    if (frame >= 2000 && (frame % 50 == 0 || frame == 2100)) {
        u32 vec_b_post = ir_read32_impl(c, 0x816af3d0u);
        u32 vec_e_post = ir_read32_impl(c, 0x816af3d4u);
        u32 vis_bits = 0;
        for (u32 i = 0; i < (chunk_count + 31) / 32 && i < 128; i++) {
            vis_bits += __builtin_popcount(ir_read32_impl(c, 0x815cd38cu + 4 * i));
        }
        fprintf(stderr, "[fn-8101bc7a-exit] f=%u vis_bits=%u vec_post=[0x%08x..0x%08x](count=%u)\n",
                frame, vis_bits, vec_b_post, vec_e_post,
                (vec_e_post >= vec_b_post) ? (vec_e_post - vec_b_post) / 8 : 0);
    }
    return res;
}

u64 guest_fn_813b7fc4(GuestCtx* c, u64 entry_loc) {
    if (__builtin_expect(!scene_trace_active(), 1)) {
        return guest_fn_gen_813b7fc4(c, entry_loc);
    }
    if (entry_loc != OVERLAY_ENTRY(0x813b7fc4u, 1)) {
        return guest_fn_gen_813b7fc4(c, entry_loc);
    }
    u32 frame = gxm_get_display_callbacks();
    if (frame >= 2000 && (frame % 50 == 0 || frame == 2100)) {
        fprintf(stderr, "[chunk-build-813b7fc4] f=%u r0=0x%08x r1=0x%08x r2=0x%08x r3=0x%08x\n",
                frame, c->r[0], c->r[1], c->r[2], c->r[3]);
    }
    return guest_fn_gen_813b7fc4(c, entry_loc);
}

u64 guest_fn_813b6b74(GuestCtx* c, u64 entry_loc) {
    if (__builtin_expect(!scene_trace_active(), 1)) {
        return guest_fn_gen_813b6b74(c, entry_loc);
    }
    if (entry_loc != OVERLAY_ENTRY(0x813b6b74u, 1)) {
        return guest_fn_gen_813b6b74(c, entry_loc);
    }
    u32 frame = gxm_get_display_callbacks();
    if (frame >= 2000 && (frame % 50 == 0 || frame == 2100)) {
        fprintf(stderr, "[chunk-build-813b6b74] f=%u r0=0x%08x r1=0x%08x r2=0x%08x r3=0x%08x\n",
                frame, c->r[0], c->r[1], c->r[2], c->r[3]);
    }
    return guest_fn_gen_813b6b74(c, entry_loc);
}

u64 guest_fn_81041426(GuestCtx* c, u64 entry_loc) {
    if (__builtin_expect(!scene_trace_active(), 1)) {
        return guest_fn_gen_81041426(c, entry_loc);
    }
    if (entry_loc != OVERLAY_ENTRY(0x81041426u, 1)) {
        return guest_fn_gen_81041426(c, entry_loc);
    }
    u32 frame = gxm_get_display_callbacks();
    if (frame >= 2000 && (frame % 50 == 0 || frame == 2100)) {
        fprintf(stderr, "[chunk-build-81041426] f=%u r0=0x%08x r1=0x%08x r2=0x%08x\n",
                frame, c->r[0], c->r[1], c->r[2]);
    }
    return guest_fn_gen_81041426(c, entry_loc);
}

u64 guest_fn_8102d2d8(GuestCtx* c, u64 entry_loc) {
    if (__builtin_expect(!scene_trace_active(), 1)) {
        return guest_fn_gen_8102d2d8(c, entry_loc);
    }
    if (entry_loc != OVERLAY_ENTRY(0x8102d2d8u, 1)) {
        return guest_fn_gen_8102d2d8(c, entry_loc);
    }
    u32 frame = gxm_get_display_callbacks();
    if (frame >= 2000 && (frame % 50 == 0 || frame == 2100)) {
        fprintf(stderr, "[chunk-build-8102d2d8] f=%u r0=0x%08x r1=0x%08x r2=0x%08x\n",
                frame, c->r[0], c->r[1], c->r[2]);
    }
    return guest_fn_gen_8102d2d8(c, entry_loc);
}

u64 guest_fn_8103f11e(GuestCtx* c, u64 entry_loc) {
    if (__builtin_expect(!scene_trace_active(), 1)) {
        return guest_fn_gen_8103f11e(c, entry_loc);
    }
    if (entry_loc != OVERLAY_ENTRY(0x8103f11eu, 1)) {
        return guest_fn_gen_8103f11e(c, entry_loc);
    }
    u32 frame = gxm_get_display_callbacks();
    if (frame >= 2000 && (frame % 50 == 0 || frame == 2100)) {
        u32 active_buf_idx = (ir_read32_impl(c, 0x8151c6c8u) + 1) % 2;
        u32 buf_base = 0x816af490u + active_buf_idx * 0xa578u;
        u32 num_sec = ir_read32_impl(c, buf_base + 0xa474u);
        fprintf(stderr, "[flusher-8103f11e] f=%u active_buf=%u num_sec=%u\n", frame, active_buf_idx, num_sec);
        for (u32 s = 0; s < num_sec && s < 16; s++) {
            u32 sec = buf_base + s * 0x40u + 0x9c74u;
            u32 sec_begin = ir_read32_impl(c, sec + 0xcu);
            u32 sec_end = ir_read32_impl(c, sec + 0x10u);
            u32 sec_cat = ir_read32_impl(c, sec + 0x24u);
            u32 sec_items = (sec_end >= sec_begin) ? (sec_end - sec_begin) / 8 : 0;
            fprintf(stderr, "[flusher-8103f11e]   sec[%u] cat=%u items=%u (0x%08x..0x%08x)\n",
                    s, sec_cat, sec_items, sec_begin, sec_end);
        }
    }
    return guest_fn_gen_8103f11e(c, entry_loc);
}

static u32 f35d2_calls_in_frame = 0;
static u32 f35d2_frame = 0;
static u32 f35d2_branch_counts[4] = {0};

u64 guest_fn_812f35d2(GuestCtx* c, u64 entry_loc) {
    if (__builtin_expect(!scene_trace_active(), 1)) {
        return guest_fn_gen_812f35d2(c, entry_loc);
    }
    if (entry_loc != OVERLAY_ENTRY(0x812f35d2u, 1)) {
        return guest_fn_gen_812f35d2(c, entry_loc);
    }
    u32 frame = gxm_get_display_callbacks();
    if (frame != f35d2_frame) {
        if (f35d2_frame >= 2000 && (f35d2_frame % 50 == 0 || f35d2_frame == 2100)) {
            fprintf(stderr, "[f35d2-summary] f=%u total_calls=%u (b0_precomp=%u b1_draw=%u b2_inst=%u b3_skip=%u)\n",
                    f35d2_frame, f35d2_calls_in_frame,
                    f35d2_branch_counts[0], f35d2_branch_counts[1], f35d2_branch_counts[2], f35d2_branch_counts[3]);
        }
        f35d2_frame = frame;
        f35d2_calls_in_frame = 0;
        f35d2_branch_counts[0] = f35d2_branch_counts[1] = f35d2_branch_counts[2] = f35d2_branch_counts[3] = 0;
    }
    f35d2_calls_in_frame++;
    u32 item_ptr = c->r[1];
    u32 draw_param = (item_ptr >= 0x81000000 && item_ptr < 0x8A000000) ? ir_read32_impl(c, item_ptr + 4) : 0;
    u32 flags = (draw_param >= 0x81000000 && draw_param < 0x8A000000) ? ir_read32_impl(c, draw_param + 8) : 0;
    u32 branch = (flags >> 8) & 3;
    if (branch < 4) f35d2_branch_counts[branch]++;

    if (frame >= 2000 && (frame % 50 == 0 || frame == 2100) && f35d2_calls_in_frame <= 10) {
        u32 draw_obj = (item_ptr >= 0x81000000 && item_ptr < 0x8A000000) ? ir_read32_impl(c, item_ptr) : 0;
        fprintf(stderr, "[f35d2-sample] f=%u #%u item=0x%08x obj=0x%08x param=0x%08x flags=0x%08x branch=%u\n",
                frame, f35d2_calls_in_frame, item_ptr, draw_obj, draw_param, flags, branch);
    }
    return guest_fn_gen_812f35d2(c, entry_loc);
}

/* ---------------------------------------------------------------------------------------
 * W2048_TRACE_DEFERRED=1 (ANOM-092, task-92): the deferred model queue and its handshake.
 * One line per event: [deferred] #seq t=<guest us> f=<frame> T<id>:<name> <event> q=<DAT_81519600>
 * st=<ctx+0x84 render state> (0 idle, 1 render busy, 2 skip). Strong guest_fn_<addr> definitions
 * (no OV_HOOK): 8101ef64 (queue, deferred != 0 only), 8101f800 (flush), 8103d924 (kick).
 * Default off; the check is one predictable branch.
 * ------------------------------------------------------------------------------------- */
extern u64 guest_fn_gen_8101ef64(GuestCtx* c, u64 entry_loc);
extern u64 guest_fn_gen_8101f800(GuestCtx* c, u64 entry_loc);
extern u64 guest_fn_gen_8103d924(GuestCtx* c, u64 entry_loc);

static int deferred_trace_enabled = -1;
static inline int deferred_trace_active(void) {
    if (__builtin_expect(deferred_trace_enabled < 0, 0)) {
        const char* e = getenv("W2048_TRACE_DEFERRED");
        deferred_trace_enabled = (e && atoi(e) > 0) ? 1 : 0;
    }
    return deferred_trace_enabled;
}
static u32 deferred_seq = 0;
static void deferred_log(GuestCtx* c, const char* ev, u32 a, u32 b) {
    GuestThread* th = guest_thread_current();
    fprintf(stderr, "[deferred] #%u t=%llu f=%u T%u:%s %s q=%u st=%u a=0x%08x b=0x%08x\n",
            deferred_seq++, (unsigned long long)guest_time_us(), gxm_get_display_callbacks(),
            th ? th->id : 0u, th ? th->name : "?", ev,
            ir_read32_impl(c, 0x81519600u), ir_read32_impl(c, 0x816ae290u + 0x84u), a, b);
}

/* A wrapper segment: the call may return before the function is done (slice end, yield, chain limit), and the
 * function is then re-entered at a later location through the same symbol, so every segment is logged:
 * "<tag>-in" with the entry location (low 32 bits + thumb) and "<tag>-out" with the returned location
 * (r15 / yielded flag), plus whether this is the function's first segment (entry) or a resume. */
static void deferred_seg(GuestCtx* c, const char* tag, int resume, int out, u64 loc, u64 res) {
    char ev[48];
    snprintf(ev, sizeof ev, "%s%s-%s", tag, resume ? "~resume" : "", out ? "out" : "in");
    deferred_log(c, ev, (u32)loc, out ? (u32)res | (c->yielded ? 0u : 0u) : c->r[0]);
    if (out) fprintf(stderr, "[deferred]    yielded=%d r15=0x%08x res=0x%llx\n", (int)c->yielded, c->r[15], (unsigned long long)res);
}

u64 guest_fn_8101ef64(GuestCtx* c, u64 entry_loc) {
    if (__builtin_expect(!deferred_trace_active(), 1)) return guest_fn_gen_8101ef64(c, entry_loc);
    int resume = entry_loc != OVERLAY_ENTRY(0x8101ef64u, 1);
    if (!resume && ir_read32_impl(c, c->r[13] + 12u) == 0) return guest_fn_gen_8101ef64(c, entry_loc);
    deferred_seg(c, "ENQ", resume, 0, entry_loc, 0);
    u64 res = guest_fn_gen_8101ef64(c, entry_loc);
    deferred_seg(c, "ENQ", resume, 1, entry_loc, res);
    return res;
}

u64 guest_fn_8101f800(GuestCtx* c, u64 entry_loc) {
    if (__builtin_expect(!deferred_trace_active(), 1)) return guest_fn_gen_8101f800(c, entry_loc);
    int resume = entry_loc != OVERLAY_ENTRY(0x8101f800u, 1);
    deferred_seg(c, "FLUSH", resume, 0, entry_loc, 0);
    u64 res = guest_fn_gen_8101f800(c, entry_loc);
    deferred_seg(c, "FLUSH", resume, 1, entry_loc, res);
    return res;
}

u64 guest_fn_8103d924(GuestCtx* c, u64 entry_loc) {
    if (__builtin_expect(!deferred_trace_active(), 1)) return guest_fn_gen_8103d924(c, entry_loc);
    int resume = entry_loc != OVERLAY_ENTRY(0x8103d924u, 1);
    deferred_seg(c, "KICK", resume, 0, entry_loc, 0);
    u64 res = guest_fn_gen_8103d924(c, entry_loc);
    deferred_seg(c, "KICK", resume, 1, entry_loc, res);
    return res;
}
