// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors
// Parts derived from Vita3K (https://github.com/Vita3K/Vita3K), GPL-2.0-or-later.

/* GXM bookkeeping: see gxm.h for what this layer is and why it exists.
 *
 * The state model is deliberately flat: one small table per kind of object, each keyed by
 * the guest address the API handed us. Nothing is hashed and nothing is hidden, so a lookup
 * that fails is a line in the report rather than a mystery - which matters while the game's
 * own logic is what is being tested.
 */
#include "gxm.h"
#include "gxm_live.h"
#include "memlife.h"
#include "hle.h"

#include <stdlib.h>
#include <string.h>

#include "gxm_capture.h"

#include "memory.h"
#include "thread.h"
#include "video.h"

#define GXM_MAX_CONTEXTS 4
#define GXM_MAX_RENDER_TARGETS 64
#define GXM_MAX_PATCHERS 4
/* The program table's *first* size; it grows (see `programs_reserve`). */
#define GXM_INITIAL_PROGRAMS 128
#define GXM_INITIAL_PRECOMPUTED 1024
#define GXM_INITIAL_TEXTURES 512
#define GXM_MAX_SURFACES 64
#define GXM_MAX_SYNC_OBJECTS 16
#define GXM_STREAMS 16
#define GXM_TEXTURE_UNITS 16
/* 1 default uniform buffer (slot 0) + 14 named uniform buffers (SCE_GXM_MAX_UNIFORM_BUFFERS).
 * Matches Vita3K's SCE_GXM_REAL_MAX_UNIFORM_BUFFER (15). Using 16 caused block index 15 to be
 * passed to Vita3K's UniformBufferSizes (std::array<uint32_t, 15>), throwing std::out_of_range. */
#define GXM_UNIFORM_BUFFERS 15

/* Objects this layer allocates live in the zone memory.h declares for them, past the heap, the
 * kernel memory blocks and the print scratch: the guest only ever holds them as opaque pointers,
 * and nothing else may hand that range out. It used to be 0x94000000, which sits *inside* the
 * kernel's memory-block region - so once the frontend had allocated 32 MB of blocks, the guest's
 * own memset over one of them zeroed every program object this layer had handed out (ANOM-013). */
#define GXM_OBJECT_BASE GUEST_GXM_OBJECT_BASE
#define GXM_OBJECT_SIZE GUEST_GXM_OBJECT_SIZE
/* A display-queue callback runs guest code, so it needs a stack of its own. */
#define GXM_CALLBACK_STACK 0x10000u

static u8* memory;
static u32 next_object = GXM_OBJECT_BASE;
/* The guest buffer, pitch and size of the most recent `begin scene` colour surface. A frame ends
 * with its composition pass, so this is the buffer the game is about to present - and it is the only
 * place that address exists, because neither `sceDisplaySetFrameBuf` nor the display queue's callback
 * data carries one (both have a zero base word). See `gxm_display_queue_add_entry`. */
static u32 last_scene_data;
static u32 last_scene_stride;
static u32 last_scene_width;
static u32 last_scene_height;
static int initialized;
static u32 display_queue_callback;
static u32 display_queue_data_size;
enum { DISPLAY_COPY_SLOTS = 16 };
static u32 display_copy_ring[DISPLAY_COPY_SLOTS];
static u32 display_copy_size;
static u32 display_copy_next;
static u64 display_retire_seq[DISPLAY_COPY_SLOTS];   /* async submit: the NewFrame job each queued entry waits for */
static u32 display_queue_max_pending;
static u32 display_queue_capacity; /* entries that may be in flight (Vita3K's rule) */
static u32 parameter_buffer_size;
static u32 notification_region;
static u32 display_callbacks;
static u32 display_thread_id;      /* the display queue's own thread, reused for every entry */
static u32 display_pending_data;   /* one entry waiting for the presenter (capacity 1, maxPending=2) */
static u32 display_blocked_data;   /* the entry of an AddEntry that is blocked behind a full queue (live pacing only) */
static u32 draw_boundary_calls;    /* draw calls entering through sceGxmDraw* imports */
static u32 draw_calls;
static u32 null_program_draws;
static u32 null_index_draws;   /* indexed draws with a NULL `indexData` (refused) */
static u32 empty_index_draws;
static u32 off_region_index_draws;   /* draws whose index buffer is in undeclared memory */  /* indexed draws with `indexCount == 0` (nothing to draw) */
static u32 scene_count;
static u32 programs_registered;
static u32 missing_lookups;

/* ------------------------------------------------------------- guest memory */

static int guest_ok(u32 address, u32 size) {
    return (u64)address + size <= GUEST_MEMORY_SIZE;
}

static u32 load32(u32 address) {
    u32 value = 0;
    if (memory != NULL && guest_ok(address, 4)) {
        memcpy(&value, memory + address, 4);
    }
    return value;
}

static u32 load_bytes32(const u8* bytes, u32 offset) {
    u32 value = 0;
    memcpy(&value, bytes + offset, 4);
    return value;
}

static void store32(u32 address, u32 value) {
    if (memory != NULL && guest_ok(address, 4)) {
        memcpy(memory + address, &value, 4);
    }
}

static void store_float(u32 address, float value) {
    if (memory != NULL && guest_ok(address, 4)) {
        memcpy(memory + address, &value, 4);
    }
}

/* Whether an environment variable is set, looked up once per call site: `getenv` scans the whole
 * environment, and these checks sit on per-bind and per-frame paths (7.7% of a race profile). */
#define ENV_FLAG(name) ({ static int cached_ = -1; if (cached_ < 0) cached_ = getenv(name) != NULL; cached_; })

/* `W2048_TRACE_FRAME_TIME` also prints "[dq] t=<CLOCK_MONOTONIC s> <event>" lines for the display queue and
 * scene boundaries (spike trigger follow-up): add outcome (run / pending /
 * parked / dropped), display callback start/end, BeginScene/EndScene, with the guest vblank count. */
#include <time.h>
#include <stdarg.h>
static void dq_trace(const char* fmt, ...) {
    if (!ENV_FLAG("W2048_TRACE_FRAME_TIME")) {
        return;
    }
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    char buf[200];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    fprintf(stderr, "[dq] t=%.6f vb=%u %s\n", (double)ts.tv_sec + (double)ts.tv_nsec / 1e9,
            (unsigned)guest_vblank_count(), buf);
}

/* `W2048_TRACE_GXM_CENSUS=1`: per-frame counts of the guest-visible renderer points an async submit
 * thread would have to drain at (design task 17, section 4.4): notification waits, Finish, display
 * queue finish, unmap/destroy/program release, notification-region fetches, and the default uniform
 * ring wraps. One "[gxm-census]" line per frame in which any counter moved, and totals at exit.
 * Counting only; no behaviour change. */
enum { CEN_NOTIF_WAIT, CEN_FINISH, CEN_DQ_FINISH, CEN_UNMAP, CEN_UNMAP_USSE, CEN_DESTROY_CTX,
       CEN_DESTROY_RT, CEN_PATCHER_RELEASE, CEN_PATCHER_UNREG, CEN_PATCHER_DESTROY,
       CEN_GET_NOTIF_REGION, CEN_RESERVE_VERT, CEN_WRAP_VERT, CEN_RESERVE_FRAG, CEN_WRAP_FRAG,
       CEN_COUNT };
static const char *const census_names[CEN_COUNT] = {
    "notif_wait", "finish", "dq_finish", "unmap", "unmap_usse", "destroy_ctx", "destroy_rt",
    "patcher_release", "patcher_unreg", "patcher_destroy", "get_notif_region", "reserve_vert",
    "wrap_vert", "reserve_frag", "wrap_frag" };
static u64 census_total[CEN_COUNT], census_last[CEN_COUNT];
static u64 census_frames, census_frames_with_barrier;
#define CENSUS(id) (census_total[id]++)
/* The barrier-class points (design task 17 section 4.4): the async submit thread drains here, so a
 * unmap/destroy/release/Finish never races a queued draw that still names the memory. Counted on this
 * side (`census_barriers_issued`) and on the thread (`gxm_live_async_barrier_count`); the exit report
 * compares them with the sum of the barrier-class census counters. */
static u64 census_barriers_issued;
/* The renderer waits below block this HOST thread until the submit thread has caught up. A lock held
 * across one would stop every other runner's kernel and gxm calls for the duration, and a renderer-side
 * callback that needs them would deadlock: the BKL and gxm mutex are dropped for the wait and taken again
 * after it (thread.h "locks"). With one runner nothing else can run meanwhile, so this changes nothing. */
static void gxm_blocking_barrier(void) {
    const u32 held = guest_lock_release_all();
    gxm_live_async_barrier();
    guest_lock_reacquire(held);
}
static void gxm_blocking_notification_wait(u32 address, u32 value) {
    const u32 held = guest_lock_release_all();
    gxm_live_async_notification_wait(address, value);
    guest_lock_reacquire(held);
}
static void gxm_blocking_wait(u64 seq, int kind) {
    const u32 held = guest_lock_release_all();
    gxm_live_async_wait(seq, kind);
    guest_lock_reacquire(held);
}
#define CENSUS_BARRIER(id) do { CENSUS(id); census_barriers_issued++; gxm_blocking_barrier(); } while (0)
/* `W2048_TRACE_GXM_CENSUS_FROM=<frame>`: the notification-wait / EndScene detail lines start at this frame. */
static u64 census_detail_from(void) {
    static long from = -1;
    if (from < 0) { const char *e = getenv("W2048_TRACE_GXM_CENSUS_FROM"); from = e ? atol(e) : 0; }
    return (u64)from;
}
void gxm_census_frame(unsigned frame) {
    if (!ENV_FLAG("W2048_TRACE_GXM_CENSUS")) return;
    census_frames++;
    int moved = 0, barrier = 0;
    char line[512]; int n = snprintf(line, sizeof line, "[gxm-census] frame %u:", frame);
    for (int k = 0; k < CEN_COUNT; k++) {
        const u64 d = census_total[k] - census_last[k];
        if (d) {
            moved = 1;
            if (k != CEN_RESERVE_VERT && k != CEN_RESERVE_FRAG && k != CEN_WRAP_VERT && k != CEN_WRAP_FRAG && k != CEN_GET_NOTIF_REGION) barrier = 1;
            if (n < (int)sizeof line - 40) n += snprintf(line + n, sizeof line - n, " %s=%llu", census_names[k], (unsigned long long)d);
        }
        census_last[k] = census_total[k];
    }
    if (barrier) census_frames_with_barrier++;
    if (moved) fprintf(stderr, "%s\n", line);
}
void gxm_census_report(void) {
    if (!ENV_FLAG("W2048_TRACE_GXM_CENSUS")) return;
    fprintf(stderr, "[gxm-census] totals over %llu frames (%llu with a barrier-class call):",
            (unsigned long long)census_frames, (unsigned long long)census_frames_with_barrier);
    for (int k = 0; k < CEN_COUNT; k++) fprintf(stderr, " %s=%llu", census_names[k], (unsigned long long)census_total[k]);
    fprintf(stderr, "\n");
    {
        const u64 expected = census_total[CEN_FINISH] + census_total[CEN_DQ_FINISH] + census_total[CEN_UNMAP] +
            census_total[CEN_UNMAP_USSE] + census_total[CEN_DESTROY_CTX] + census_total[CEN_DESTROY_RT] +
            census_total[CEN_PATCHER_RELEASE] + census_total[CEN_PATCHER_UNREG] + census_total[CEN_PATCHER_DESTROY];
        fprintf(stderr, "[gxm-census] barriers: census sum %llu, issued by the guest %llu, executed on the submit thread %llu (%s)\n",
                (unsigned long long)expected, (unsigned long long)census_barriers_issued,
                (unsigned long long)gxm_live_async_barrier_count(),
                gxm_live_async_on() ? (expected == census_barriers_issued && expected == gxm_live_async_barrier_count() ? "equal" : "MISMATCH") : "async off");
    }
}

static inline int trace_ubo_enabled(void) {
    static int enabled = -1;
    if (enabled < 0) {
        const char* val = getenv("W2048_TRACE_UBO");
        enabled = (val != NULL && val[0] != '\0' && val[0] != '0') ? 1 : 0;
    }
    return enabled;
}

/* ANOM-067: the zone was a bump allocator that nothing freed into; the shader patcher's register/create
 * calls (96 B + 128 B per program) exhausted it at the 10th track load. Blocks of <= 256 B are now
 * recycled through per-size FIFO free lists (link in the block's word 0, free-frame stamp in word 1).
 * A freed block only becomes reusable after object_quarantine_frames (8) presented frames: the GPU-side
 * records and the renderer thread name program objects by guest address, so an address must not be
 * handed to a new object while commands that name the old one can still be in flight. */
#define OBJECT_CLASSES 17u            /* aligned sizes 16..256 */
static u32 object_quarantine_frames = 8u;
void gxm_object_set_quarantine(u32 frames) { object_quarantine_frames = frames; }
static u32 object_free_head[OBJECT_CLASSES];
static u32 object_free_tail[OBJECT_CLASSES];
static u32 programs_deduped;
static u32 programs_released;
static u32 object_free_count;         /* blocks currently on a free list (census/test) */

void gxm_object_zone_reset(void) {
    memset(object_free_head, 0, sizeof object_free_head);
    memset(object_free_tail, 0, sizeof object_free_tail);
    object_free_count = 0;
}

static void object_free(u32 address, u32 size) {
    const u32 aligned = (size + 15u) & ~15u;
    const u32 cls = aligned >> 4;
    if (address < GXM_OBJECT_BASE || address + aligned > GXM_OBJECT_BASE + GXM_OBJECT_SIZE || cls >= OBJECT_CLASSES) {
        return;
    }
    memset(memory + address, 0, aligned);
    store32(address + 4, (u32)hle_display_count());
    if (object_free_tail[cls] != 0) {
        store32(object_free_tail[cls], address);
    } else {
        object_free_head[cls] = address;
    }
    object_free_tail[cls] = address;
    object_free_count++;
}

u32 gxm_object_zone_used(void) {
    return next_object - GXM_OBJECT_BASE;
}

u32 gxm_object_zone_free_blocks(void) {
    return object_free_count;
}

static u32 object_alloc(u32 size) {
    const u32 aligned = (size + 15u) & ~15u;
    const u32 cls = aligned >> 4;
    if (cls < OBJECT_CLASSES && object_free_head[cls] != 0) {
        const u32 head = object_free_head[cls];
        if ((u32)hle_display_count() - load32(head + 4) >= object_quarantine_frames) {
            const u32 next = load32(head);
            object_free_head[cls] = next;
            if (next == 0) {
                object_free_tail[cls] = 0;
            }
            object_free_count--;
            memset(memory + head, 0, aligned);
            return head;
        }
    }
    if (next_object + aligned > GXM_OBJECT_BASE + GXM_OBJECT_SIZE) {
        /* ANOM-067: the zone is a bump allocator and nothing frees into it; say so once (log only). */
        static int reported;
        if (!reported) {
            reported = 1;
            fprintf(stderr, "gxm: [CRITICAL] object zone exhausted (%u of %u bytes used) at frame %u: object_alloc(%u) -> 0, "
                            "programs_registered=%u (every later register/create answers id 0 / OUT_OF_MEMORY)\n",
                    next_object - GXM_OBJECT_BASE, (u32)GXM_OBJECT_SIZE, (unsigned)hle_display_count(), size, programs_registered);
        }
        return 0;
    }
    const u32 address = next_object;
    next_object += aligned;
    memset(memory + address, 0, aligned);
    return address;
}

/* ------------------------------------------------------------------ objects */

typedef struct {
    int used;
    u32 address;
    u32 vertex_program;
    u32 fragment_program;
    u32 precomputed_vertex;
    u32 precomputed_fragment;
    u32 streams[GXM_STREAMS];
    u32 vertex_textures[GXM_TEXTURE_UNITS];
    u32 fragment_textures[GXM_TEXTURE_UNITS];
    /* The 16-byte `SceGxmTexture` each bound unit described *when it was bound*. The guest keeps
     * these records in its own stack frames and returns before the draw happens, so re-reading
     * guest memory at draw time reads whatever the frame holds then - matrices or the previous
     * material's descriptors (GUARDRAILS 67). The reference snapshots the struct at bind time and
     * so do we; `vertex_textures[]`/`fragment_textures[]` still hold the address that names the
     * slot for the binding cache and the traces. */
    u8 vertex_texture_data[GXM_TEXTURE_UNITS][16];
    u8 fragment_texture_data[GXM_TEXTURE_UNITS][16];
    u32 vertex_uniforms[GXM_UNIFORM_BUFFERS];
    u32 fragment_uniforms[GXM_UNIFORM_BUFFERS];
    u32 bound_vertex_uniforms[GXM_UNIFORM_BUFFERS];
    u32 bound_fragment_uniforms[GXM_UNIFORM_BUFFERS];
    u32 bound_vertex_textures[GXM_TEXTURE_UNITS];
    u32 bound_fragment_textures[GXM_TEXTURE_UNITS];
    u32 vertex_default_uniform;
    u32 fragment_default_uniform;
    u32 render_target;
    u32 color_surface;
    u32 depth_surface;
    int in_scene;
    u32 draws;
    u64 vertices;
    u32 viewport[6];
    u32 region_clip[5];
    u32 target_id;
    u32 vertex_ring_buffer;
    u32 vertex_ring_buffer_size;
    u32 vertex_ring_buffer_used;
    u32 fragment_ring_buffer;
    u32 fragment_ring_buffer_size;
    u32 fragment_ring_buffer_used;
    u32 was_vert_default_uniform_reserved;
    u32 was_frag_default_uniform_reserved;
    u32 vert_default_uniform_size;
    u32 frag_default_uniform_size;
    u16 vert_textures_dirty;
    u16 frag_textures_dirty;
    u16 vert_uniforms_dirty;
    u16 frag_uniforms_dirty;
    u32 last_precomputed_vertex;
    u32 last_precomputed_fragment;
    int last_was_precomputed;
    /* The program last handed to the renderer for this context. A draw resolves the program from
     * the precomputed state when one is set (see `resolve_program`), so "the program has not
     * changed" is a fact about the *resolved* value, not about the guest's last setter call. */
    u32 emitted_vertex_program;
    u32 emitted_fragment_program;
    u32 visibility_enable;
    u32 visibility_index;
    u32 visibility_is_increment;
    u32 fragment_sync;
    /* The draw counter's value when the current scene began, so `W2048_TRACE_SURFACES` can report
     * how many draws each pass issued. A frame is several passes into different buffers, and "the
     * world is missing" is a statement about one pass, not about the frame. */
    u32 draws_at_scene_start;
} GxmContext;

typedef struct {
    int used;
    u32 address;
    u32 width;
    u32 height;
    u32 scenes_per_frame;
    u32 multisample;
    u32 mem_size;
    u32 target_id;
    u32 capture_id;   /* id inside the capture being recorded, or 0xFFFFFFFF when it is not in it */
} GxmRenderTarget;

/* The patched-program tables grow with `realloc`; a fixed limit does not fail loudly here. Both
 * creates below take the first free slot and still return success when there is none, so an
 * exhausted table makes `find_patched_*` miss, the Program state command is never emitted, and the
 * draw goes out with whatever program was bound before - the wrong shader and the wrong blend
 * record. Measured on one navigation to the race: 520 vertex and 253 fragment program creates. */
#define GXM_INITIAL_PATCHED_PROGRAMS 256

typedef struct {
    int used;
    u32 object_address;
    u32 gxp_address;
    u32 program_id;   /* the registered-program id this was created from (dedupe key) */
    u32 attribute_count;
    u32 stream_count;
    u64 key_hash;
    u8 attributes[32 * 8];
    u8 streams[16 * 4];
} GxmPatchedVertexProgram;

typedef struct {
    int used;
    u32 object_address;
    u32 gxp_address;
    u32 program_id;
    int blend_info_present;
    u32 blend_info;
    u8 blend_state[32];
} GxmPatchedFragmentProgram;

static GxmPatchedVertexProgram* patched_vertex_programs;
static int patched_vertex_capacity;
static GxmPatchedFragmentProgram* patched_fragment_programs;
static int patched_fragment_capacity;

#define PROGRAM_CACHE_SIZE 1024
static struct {
    u32 addr;
    GxmPatchedVertexProgram* prog;
} s_vp_cache[PROGRAM_CACHE_SIZE];

static struct {
    u32 addr;
    GxmPatchedFragmentProgram* prog;
} s_fp_cache[PROGRAM_CACHE_SIZE];

static void clear_program_cache(void) {
    memset(s_vp_cache, 0, sizeof(s_vp_cache));
    memset(s_fp_cache, 0, sizeof(s_fp_cache));
}

/* The first free slot, growing the table when every one of them is used. NULL only when the
 * allocation itself fails, which is reported rather than hidden. */
static GxmPatchedVertexProgram* patched_vertex_slot(void) {
    for (int index = 0; index < patched_vertex_capacity; index++) {
        if (!patched_vertex_programs[index].used) {
            return &patched_vertex_programs[index];
        }
    }
    const int grown = patched_vertex_capacity > 0 ? patched_vertex_capacity * 2 : GXM_INITIAL_PATCHED_PROGRAMS;
    GxmPatchedVertexProgram* table = (GxmPatchedVertexProgram*)realloc(
        patched_vertex_programs, (size_t)grown * sizeof *table);
    if (table == NULL) {
        fprintf(stderr, "gxm: out of memory growing the patched vertex program table (%d entries)\n",
                patched_vertex_capacity);
        return NULL;
    }
    clear_program_cache();
    memset(table + patched_vertex_capacity, 0,
           (size_t)(grown - patched_vertex_capacity) * sizeof *table);
    const int slot = patched_vertex_capacity;
    patched_vertex_programs = table;
    patched_vertex_capacity = grown;
    return &patched_vertex_programs[slot];
}

static GxmPatchedFragmentProgram* patched_fragment_slot(void) {
    for (int index = 0; index < patched_fragment_capacity; index++) {
        if (!patched_fragment_programs[index].used) {
            return &patched_fragment_programs[index];
        }
    }
    const int grown = patched_fragment_capacity > 0 ? patched_fragment_capacity * 2 : GXM_INITIAL_PATCHED_PROGRAMS;
    GxmPatchedFragmentProgram* table = (GxmPatchedFragmentProgram*)realloc(
        patched_fragment_programs, (size_t)grown * sizeof *table);
    if (table == NULL) {
        fprintf(stderr, "gxm: out of memory growing the patched fragment program table (%d entries)\n",
                patched_fragment_capacity);
        return NULL;
    }
    clear_program_cache();
    memset(table + patched_fragment_capacity, 0,
           (size_t)(grown - patched_fragment_capacity) * sizeof *table);
    const int slot = patched_fragment_capacity;
    patched_fragment_programs = table;
    patched_fragment_capacity = grown;
    return &patched_fragment_programs[slot];
}
static u32 next_target_id = 0;
/* Ids *inside the capture*, which is what a replay resolves them against: a target created before the
 * capture window is not in it, and naming its global id made the replay look up a different object (or
 * none). */
static u32 capture_next_target_id = 0;

typedef struct {
    int used;
    u32 address;                 /* the SceGxmProgram the game registered */
    u32 id;                      /* the shader patcher id handed back */
    u32 patcher;
    u32 key;                     /* the 64-byte key object allocated at register time (freed at unregister) */
    u32 size;                    /* SceGxmProgram::size at register time (ANOM-074 observer) */
    u64 hash;                    /* FNV-1a over [address, address+size) at register time; 0 = not hashed */
    int hash_checked;            /* the first create has re-hashed it */
} GxmProgram;

typedef struct {
    int used;
    u32 address;
    u32 kind;                    /* 0 = colour, 1 = depth-stencil */
    u32 format;
    u32 type;
    u32 scale_mode;
    u32 output_register_size;
    u32 width;
    u32 height;
    u32 stride;
    u32 data;
    u32 depth_data;
    u32 stencil_data;
    u32 background_depth_bits;
    u32 background_stencil;
    u32 force_load;
    u32 force_store;
} GxmSurface;

typedef struct {
    int used;
    u32 address;
    u32 data;
    u32 format;
    u32 width;
    u32 height;
    u32 mip_count;
    u32 type;
    u32 gamma_mode;
    u32 palette;
    u32 stride;
    u32 min_filter;
    u32 mag_filter;
    u32 mip_filter;
    u32 u_mode;
    u32 v_mode;
    u32 aniso;
    u32 lod_bias;
    u32 unnormalized;
} GxmTexture;

typedef struct {
    int used;
    u32 address;
    u32 kind;                    /* 0 = vertex, 1 = fragment */
    u32 vertex_program;
    u32 fragment_program;
    u32 mem;
    u32 uniform_buffers[GXM_UNIFORM_BUFFERS];
    u32 textures[GXM_TEXTURE_UNITS];
    /* Snapshotted by value at `...SetAllTextures` time, for the same reason as the context's own
     * slots: `FUN_813f10c4` fills the array on its stack and only the units the material uses. */
    u8 texture_data[GXM_TEXTURE_UNITS][16];
    u16 textures_dirty;
    /* The precomputed *draw*'s parameters (kind 2). The SDK calls `SceGxmPrecomputedDraw` opaque and
     * only our own calls write and read it, so the layout is ours - but it has to keep everything
     * `sceGxmDrawPrecomputed` needs: `...SetParams` supplies the primitive type, index format, index
     * data and count, `...SetAllVertexStreams` the streams. Throwing them away made every precomputed
     * draw a zero-count draw: 74 % of a race's draws rendered nothing (see gxm_draw_precomputed). */
    u32 primitive_type;
    u32 index_type;
    u32 index_data;
    u32 index_count;
    u32 instance_count;
    u32 streams[GXM_STREAMS];
} GxmPrecomputed;

typedef struct {
    int used;
    u32 address;
    u32 user_data;
    u32 buffer_mem;
    u32 buffer_mem_size;
} GxmPatcher;

static GxmContext contexts[GXM_MAX_CONTEXTS];
static GxmRenderTarget render_targets[GXM_MAX_RENDER_TARGETS];
/* The program table grows: the shader patcher hands out one id per registered shader and the game
 * keeps every one for the life of the process (the reference keeps them in an unbounded map). A
 * fixed 128 filled up on the frontend - 203 registrations by the ship preview - and every later one
 * answered OUT_OF_MEMORY, which the caller stores as the *material's* shader handle: eleven of the
 * ship's twenty-four parts were then drawn with no program at all (ANOM-046, GUARDRAILS 56). */
static GxmProgram* programs;
static int programs_capacity;

static int programs_reserve(int needed);
static GxmSurface surfaces[GXM_MAX_SURFACES];
static GxmTexture* textures;
static int textures_capacity;
static u32 texture_generation = 1;      /* advances when the texture table gains an entry or resets */
static int textures_reserve(int needed);
static void textures_heap_free(u32 address, u32 size);
static u32 texture_page_bits[(1u << 20) / 32];    /* one bit per 4 KB guest page that may hold a table entry */
static unsigned texture_entries_dropped;
static unsigned texture_entries_swept;
static int textures_sweep_stale(void);
static GxmPrecomputed* precomputed;
static int precomputed_capacity;
static u32 precomputed_count;
static u64 precomputed_lookups;
static u64 precomputed_misses;
static int precomputed_reserve(int needed);
static GxmPatcher patchers[GXM_MAX_PATCHERS];
static u32 sync_objects[GXM_MAX_SYNC_OBJECTS];
static int sync_object_count;
/* Destroyed sync objects keep their 256-byte block here for the next create: the object zone is a
 * bump allocator that never gives memory back (REVIEW-1 A1). */
static u32 sync_free[GXM_MAX_SYNC_OBJECTS];
static int sync_free_count;

static u64 local_hash(const void* data, u32 size) {
    const u8* const bytes = (const u8*)data;
    u64 hash = 0xcbf29ce484222325ull;
    for (u32 i = 0; i < size; i++) {
        hash ^= bytes[i];
        hash *= 0x100000001b3ull;
    }
    return hash;
}

static GxmPatchedVertexProgram* find_patched_vertex_program(u32 object_address) {
    if (object_address == 0) return NULL;
    u32 slot = (object_address >> 2) & (PROGRAM_CACHE_SIZE - 1);
    if (s_vp_cache[slot].addr == object_address && s_vp_cache[slot].prog != NULL) {
        return s_vp_cache[slot].prog;
    }
    for (int i = 0; i < patched_vertex_capacity; i++) {
        if (patched_vertex_programs[i].used && patched_vertex_programs[i].object_address == object_address) {
            s_vp_cache[slot].addr = object_address;
            s_vp_cache[slot].prog = &patched_vertex_programs[i];
            return &patched_vertex_programs[i];
        }
    }
    return NULL;
}

static GxmPatchedFragmentProgram* find_patched_fragment_program(u32 object_address) {
    if (object_address == 0) return NULL;
    u32 slot = (object_address >> 2) & (PROGRAM_CACHE_SIZE - 1);
    if (s_fp_cache[slot].addr == object_address && s_fp_cache[slot].prog != NULL) {
        return s_fp_cache[slot].prog;
    }
    for (int i = 0; i < patched_fragment_capacity; i++) {
        if (patched_fragment_programs[i].used && patched_fragment_programs[i].object_address == object_address) {
            s_fp_cache[slot].addr = object_address;
            s_fp_cache[slot].prog = &patched_fragment_programs[i];
            return &patched_fragment_programs[i];
        }
    }
    return NULL;
}

static void translate_blend_attachment(bool blend_present, u32 blend_info, u32 is_native_color, u8 state_out[32]) {
    memset(state_out, 0, 32);
    if (blend_present && !is_native_color) {
        u32 colorMask = blend_info & 0xFFu;
        u32 colorFunc = (blend_info >> 8) & 0xFu;
        u32 alphaFunc = (blend_info >> 12) & 0xFu;
        u32 colorSrc  = (blend_info >> 16) & 0xFu;
        u32 colorDst  = (blend_info >> 20) & 0xFu;
        u32 alphaSrc  = (blend_info >> 24) & 0xFu;
        u32 alphaDst  = (blend_info >> 28) & 0xFu;

        u32 vk_color_mask = 0;
        if (colorMask & 0x2) vk_color_mask |= 0x1; /* R */
        if (colorMask & 0x4) vk_color_mask |= 0x2; /* G */
        if (colorMask & 0x8) vk_color_mask |= 0x4; /* B */
        if (colorMask & 0x1) vk_color_mask |= 0x8; /* A */

        /* SceGxmBlendFactor in declaration order to VkBlendFactor: the two differ from SRC_ALPHA on
         * (Vulkan puts DST_COLOR/DST_ALPHA at 4..5 and 8..9, SRC_ALPHA at 6..7), and
         * DST_ALPHA_SATURATE has no Vulkan equivalent - Vita3K maps it to DST_ALPHA too.
         * SRC_ALPHA_SATURATE (GXM 10) maps to VK_BLEND_FACTOR_SRC_ALPHA_SATURATE (14). */
        static const u32 factor_map[12] = {
            0, 1, 2, 3, 6, 7, 4, 5, 8, 9, 14, 8
        };
        static const u32 func_map[6] = {
            0, 0, 1, 2, 3, 4
        };

        u32 blend_enable = (colorFunc != 0 || alphaFunc != 0) ? 1 : 0;
        u32 src_color = (colorSrc < 12) ? factor_map[colorSrc] : 1;
        u32 dst_color = (colorDst < 12) ? factor_map[colorDst] : 0;
        u32 color_op  = (colorFunc < 6) ? func_map[colorFunc] : 0;
        u32 src_alpha = (alphaSrc < 12) ? factor_map[alphaSrc] : 1;
        u32 dst_alpha = (alphaDst < 12) ? factor_map[alphaDst] : 0;
        u32 alpha_op  = (alphaFunc < 6) ? func_map[alphaFunc] : 0;

        memcpy(state_out + 0, &blend_enable, 4);
        memcpy(state_out + 4, &src_color, 4);
        memcpy(state_out + 8, &dst_color, 4);
        memcpy(state_out + 12, &color_op, 4);
        memcpy(state_out + 16, &src_alpha, 4);
        memcpy(state_out + 20, &dst_alpha, 4);
        memcpy(state_out + 24, &alpha_op, 4);
        memcpy(state_out + 28, &vk_color_mask, 4);
    } else {
        u32 blend_enable = 0;
        u32 one = 1;
        u32 zero = 0;
        u32 add = 0;
        u32 mask = 0xF;

        memcpy(state_out + 0, &blend_enable, 4);
        memcpy(state_out + 4, &one, 4);
        memcpy(state_out + 8, &zero, 4);
        memcpy(state_out + 12, &add, 4);
        memcpy(state_out + 16, &one, 4);
        memcpy(state_out + 20, &zero, 4);
        memcpy(state_out + 24, &add, 4);
        memcpy(state_out + 28, &mask, 4);
    }
}

static u32 get_attribute_format_size(u32 format) {
    switch (format) {
    case 0: /* U8 */
    case 1: /* S8 */
    case 4: /* U8N */
    case 5: /* S8N */
        return 1;
    case 2: /* U16 */
    case 3: /* S16 */
    case 6: /* U16N */
    case 7: /* S16N */
    case 8: /* F16 (SCE_GXM_ATTRIBUTE_FORMAT_F16; 9 is F32, not the other way round) */
        return 2;
    case 9: /* F32 */
    case 10: /* UNTYPED */
    default:
        return 4;
    }
}

#define SCE_GXM_TEXTURE_SWIZZLED 0x00000000u
#define SCE_GXM_TEXTURE_CUBE 0x40000000u
#define SCE_GXM_TEXTURE_LINEAR 0x60000000u
#define SCE_GXM_TEXTURE_TILED 0x80000000u
#define SCE_GXM_TEXTURE_SWIZZLED_ARBITRARY 0xA0000000u
#define SCE_GXM_TEXTURE_LINEAR_STRIDED 0xC0000000u
#define SCE_GXM_TEXTURE_CUBE_ARBITRARY 0xE0000000u

typedef struct {
    uint32_t unk0 : 3;
    uint32_t vaddr_mode : 3;
    uint32_t uaddr_mode : 3;
    uint32_t mip_filter : 1;
    uint32_t min_filter : 2;
    uint32_t mag_filter : 2;
    uint32_t unk1 : 3;
    uint32_t mip_count : 4;
    uint32_t lod_bias : 6;
    uint32_t gamma_mode : 2;
    uint32_t unk2 : 2;
    uint32_t format0 : 1;

    union {
        struct {
            uint32_t height : 12;
            uint32_t width : 12;
            uint32_t base_format : 5;
            uint32_t type : 3;
        };
        struct {
            uint32_t height_base2 : 4;
            uint32_t unknown1 : 12;
            uint32_t width_base2 : 4;
            uint32_t unknown2 : 4;
            uint32_t base_format_swiz : 5;
            uint32_t type_swiz : 3;
        };
    };

    uint32_t lod_min0 : 2;
    uint32_t data_addr : 30;

    uint32_t palette_addr : 26;
    uint32_t lod_min1 : 2;
    uint32_t swizzle_format : 3;
    uint32_t normalize_mode : 1;
} SceGxmTextureGuest;
_Static_assert(sizeof(SceGxmTextureGuest) == 16, "SceGxmTextureGuest size");

/* A colour surface's background texture does not take the surface's *colour* format as a texture
 * format: the two enums number their base formats differently (U8U8U8U8 is 0x00000000 as a colour and
 * 0x0C000000 as a texture, and their swizzles sit at different bits), so Vita3K carries an explicit
 * table of the 50 legal pairs (`convert_color_format_to_texture_format`) and so do we. A colour format
 * that is not in it is not a legal GXM colour format at all. */
static const struct {
    u32 colour;
    u32 texture;
} colour_to_texture_formats[] = {
    { 0x00000000u, 0x0C000000u }, /* U8U8U8U8_ABGR */
    { 0x00100000u, 0x0C001000u }, /* U8U8U8U8_ARGB */
    { 0x00200000u, 0x0C002000u }, /* U8U8U8U8_RGBA */
    { 0x00300000u, 0x0C003000u }, /* U8U8U8U8_BGRA */
    { 0x10000000u, 0x98000000u }, /* U8U8U8_BGR */
    { 0x10100000u, 0x98001000u }, /* U8U8U8_RGB */
    { 0x30000000u, 0x05000000u }, /* U5U6U5_BGR */
    { 0x30100000u, 0x05001000u }, /* U5U6U5_RGB */
    { 0x40000000u, 0x04000000u }, /* U1U5U5U5_ABGR */
    { 0x40100000u, 0x04001000u }, /* U1U5U5U5_ARGB */
    { 0x40200000u, 0x04002000u }, /* U5U5U5U1_RGBA */
    { 0x40300000u, 0x04003000u }, /* U5U5U5U1_BGRA */
    { 0x50000000u, 0x02000000u }, /* U4U4U4U4_ABGR */
    { 0x50100000u, 0x02001000u }, /* U4U4U4U4_ARGB */
    { 0x50200000u, 0x02002000u }, /* U4U4U4U4_RGBA */
    { 0x50300000u, 0x02003000u }, /* U4U4U4U4_BGRA */
    { 0x60000000u, 0x03000000u }, /* U8U3U3U2_ARGB */
    { 0xF0000000u, 0x0B000000u }, /* F16_R */
    { 0x00800000u, 0x11000000u }, /* F16F16_GR */
    { 0x10800000u, 0x12000000u }, /* F32_R */
    { 0x20800000u, 0x0A000000u }, /* S16_R */
    { 0x30800000u, 0x10000000u }, /* S16S16_GR */
    { 0x40800000u, 0x09000000u }, /* U16_R */
    { 0x50800000u, 0x0F000000u }, /* U16U16_GR */
    { 0x60800000u, 0x0E000000u }, /* U2U10U10U10_ABGR */
    { 0x60900000u, 0x0E001000u }, /* U2U10U10U10_ARGB */
    { 0x60A00000u, 0x0E002000u }, /* U10U10U10U2_RGBA */
    { 0x60B00000u, 0x0E003000u }, /* U10U10U10U2_BGRA */
    { 0x80800000u, 0x00000000u }, /* U8_R */
    { 0x90800000u, 0x01000000u }, /* S8_R */
    { 0xA0900000u, 0x06001000u }, /* S5S5U6_RGB */
    { 0xB0800000u, 0x07000000u }, /* U8U8_GR */
    { 0xC0800000u, 0x08000000u }, /* S8S8_GR */
    { 0xE0B00000u, 0x0D003000u }, /* S8S8S8S8_BGRA */
    { 0xE0A00000u, 0x0D002000u }, /* S8S8S8S8_RGBA */
    { 0xE0800000u, 0x0D000000u }, /* S8S8S8S8_ABGR */
    { 0xE0900000u, 0x0D001000u }, /* S8S8S8S8_ARGB */
    { 0x01000000u, 0x1B000000u }, /* F16F16F16F16_ABGR */
    { 0x01100000u, 0x1B001000u }, /* F16F16F16F16_ARGB */
    { 0x01200000u, 0x1B002000u }, /* F16F16F16F16_RGBA */
    { 0x01300000u, 0x1B003000u }, /* F16F16F16F16_BGRA */
    { 0x11000000u, 0x1E000000u }, /* F32F32_GR */
    { 0x21100000u, 0x1A001000u }, /* F11F11F10_RGB */
    { 0x21000000u, 0x1A000000u }, /* F10F11F11_BGR */
    { 0x31000000u, 0x19000000u }, /* SE5M9M9M9_BGR */
    { 0x31100000u, 0x19001000u }, /* SE5M9M9M9_RGB */
    { 0x41000000u, 0x9A000000u }, /* U2F10F10F10_ABGR */
    { 0x41100000u, 0x9A001000u }, /* U2F10F10F10_ARGB */
    { 0x41200000u, 0x9A002000u }, /* F10F10F10U2_RGBA */
    { 0x41300000u, 0x9A003000u }, /* F10F10F10U2_BGRA */
};

#define COLOUR_FORMAT_NOT_A_TEXTURE 0xFFFFFFFFu

static u32 color_format_to_texture_format(u32 colour_format) {
    for (size_t i = 0; i < sizeof colour_to_texture_formats / sizeof colour_to_texture_formats[0]; i++) {
        if (colour_to_texture_formats[i].colour == colour_format) return colour_to_texture_formats[i].texture;
    }
    return COLOUR_FORMAT_NOT_A_TEXTURE;
}

/* Bits per pixel of a *colour* format: it has its own base-format numbering and mask (and a 24-bit
 * entries that the texture enum has no equivalent for), which is what sizes a linear-strided surface. */
static u32 color_format_bits_per_pixel(u32 colour_format) {
    switch (colour_format & 0xF1800000u) {
    case 0x80800000u: /* U8 */
    case 0x90800000u: /* S8 */
        return 8;
    case 0x30000000u: /* U5U6U5 */
    case 0x40000000u: /* U1U5U5U5 */
    case 0x50000000u: /* U4U4U4U4 */
    case 0x60000000u: /* U8U3U3U2 */
    case 0xF0000000u: /* F16 */
    case 0x20800000u: /* S16 */
    case 0x40800000u: /* U16 */
    case 0xA0800000u: /* S5S5U6 */
    case 0xB0800000u: /* U8U8 */
    case 0xC0800000u: /* S8S8 */
        return 16;
    case 0x10000000u: /* U8U8U8 */
        return 24;
    case 0x00000000u: /* U8U8U8U8 */
    case 0x00800000u: /* F16F16 */
    case 0x10800000u: /* F32 */
    case 0x30800000u: /* S16S16 */
    case 0x50800000u: /* U16U16 */
    case 0x60800000u: /* U2U10U10U10 */
    case 0xD0800000u: /* U8S8S8U8 */
    case 0xE0800000u: /* S8S8S8S8 */
    case 0x21000000u: /* F11F11F10 */
    case 0x31000000u: /* SE5M9M9M9 */
    case 0x41000000u: /* U2F10F10F10 */
        return 32;
    case 0x01000000u: /* F16F16F16F16 */
    case 0x11000000u: /* F32F32 */
        return 64;
    default:
        return 0;
    }
}

/* `W2048_TRACE_TEXTURE_INIT=1`: every texture the *guest* declared, as it declared it. This is the
 * authoritative record of what a descriptor is supposed to say - the runtime writes these fields
 * itself, so a descriptor read back at bind time that disagrees with its declaration is an address
 * problem or an overwrite, and never a question about how a bitfield decodes. */
static void trace_texture_init(u32 texture, u32 data, u32 tex_format, u32 width, u32 height,
                               u32 mip_count, u32 texture_type) {
    static int enabled = -1;
    if (enabled < 0) {
        const char* const env = getenv("W2048_TRACE_TEXTURE_INIT");
        enabled = (env != NULL && *env != '\0' && env[0] != '0') ? 1 : 0;
    }
    if (!enabled) return;
    static u32 reported[4096];
    static int reported_count = 0;
    for (int seen = 0; seen < reported_count; seen++) {
        if (reported[seen] == texture) return;
    }
    if (reported_count < 4096) reported[reported_count++] = texture;
    fprintf(stderr, "texture-init: 0x%08x data 0x%08x type %u format 0x%08x %ux%u mips %u\n",
            texture, data, texture_type >> 29, tex_format, width, height, mip_count);
}

static void init_texture_guest(u32 texture, u32 data, u32 tex_format, u32 width, u32 height,
                               u32 mip_count, u32 texture_type) {
    if (!guest_ok(texture, sizeof(SceGxmTextureGuest))) return;
    trace_texture_init(texture, data, tex_format, width, height, mip_count, texture_type);
    SceGxmTextureGuest* t = (SceGxmTextureGuest*)(memory + texture);
    memset(t, 0, sizeof(*t));

    t->mip_count = (mip_count - 1u) < 15u ? (mip_count - 1u) : 15u;
    t->format0 = (tex_format & 0x80000000) >> 31;
    t->lod_bias = 31;
    t->gamma_mode = 0;

    if (texture_type == SCE_GXM_TEXTURE_SWIZZLED || texture_type == SCE_GXM_TEXTURE_CUBE) {
        t->height_base2 = (height > 0) ? (31 - __builtin_clz(height)) : 0;
        t->width_base2 = (width > 0) ? (31 - __builtin_clz(width)) : 0;
    } else {
        t->height = height > 0 ? height - 1 : 0;
        t->width = width > 0 ? width - 1 : 0;
    }

    t->uaddr_mode = 2; /* SCE_GXM_TEXTURE_ADDR_CLAMP */
    t->vaddr_mode = 2; /* SCE_GXM_TEXTURE_ADDR_CLAMP */
    t->base_format = (tex_format & 0x1F000000) >> 24;
    t->type = texture_type >> 29;
    t->data_addr = data >> 2;
    t->swizzle_format = (tex_format & 0x7000) >> 12;
    t->normalize_mode = 1;
    t->min_filter = 0; /* SCE_GXM_TEXTURE_FILTER_POINT */
    t->mag_filter = 0; /* SCE_GXM_TEXTURE_FILTER_POINT */
    t->mip_filter = 0;
    t->lod_min0 = 0;
    t->lod_min1 = 0;
}

static void init_texture_linear_strided_guest(u32 texture, u32 data, u32 tex_format,
                                              u32 width, u32 height, u32 byte_stride) {
    if (!guest_ok(texture, sizeof(SceGxmTextureGuest))) return;
    SceGxmTextureGuest* t = (SceGxmTextureGuest*)(memory + texture);
    memset(t, 0, sizeof(*t));

    u32 stride_compressed = (byte_stride >> 2) > 0 ? ((byte_stride >> 2) - 1) : 0;
    t->mip_filter = stride_compressed & 1;
    t->min_filter = (stride_compressed >> 1) & 3;
    t->mip_count = (stride_compressed >> 3) & 0xF;
    t->lod_bias = (stride_compressed >> 7) & 0x3F;
    t->base_format = (tex_format & 0x1F000000) >> 24;
    t->type = SCE_GXM_TEXTURE_LINEAR_STRIDED >> 29;
    t->data_addr = data >> 2;
    t->swizzle_format = (tex_format & 0x7000) >> 12;
    t->normalize_mode = 1;
    t->format0 = (tex_format & 0x80000000) >> 31;
    t->uaddr_mode = 2; /* SCE_GXM_TEXTURE_ADDR_CLAMP */
    t->vaddr_mode = 2;
    t->height = height > 0 ? height - 1 : 0;
    t->width = width > 0 ? width - 1 : 0;
    t->mag_filter = 0;
    t->gamma_mode = 0;
    t->lod_min0 = 0;
    t->lod_min1 = 0;
}

static void pack_color_surface_guest(u32 surface, u32 format, u32 type, u32 scale_mode,
                                     u32 output_register_size, u32 width, u32 height,
                                     u32 stride, u32 data) {
    if (!guest_ok(surface, 48)) return;
    memset(memory + surface, 0, 48);
    /* Word 0 is `{ disabled:1; downscale:1; }`, and Vita3K sets the downscale bit from
     * `scaleMode == SCE_GXM_COLOR_SURFACE_SCALE_MSAA_DOWNSCALE` - which is **1**, not 2. With it
     * clear on an MSAA render target the renderer emulates the missing downscale by doubling the
     * target (960x544 -> 1920x1088) and scaling every viewport and scissor with it, and the surface
     * later sampled as a 960x544 texture no longer matches: that is the GPU fault the live run hit. */
    u32 w0 = (scale_mode == 1 ? 2 : 0);
    if (ENV_FLAG("W2048_TRACE_GXM")) {
        /* One line per distinct (surface, size, scale mode). */
        static u32 seen[512][4];
        static int nseen;
        int found = 0;
        for (int k = 0; k < nseen; k++) {
            if (seen[k][0] == surface && seen[k][1] == width && seen[k][2] == height &&
                seen[k][3] == scale_mode) { found = 1; break; }
        }
        if (!found && nseen < 512) {
            seen[nseen][0] = surface; seen[nseen][1] = width;
            seen[nseen][2] = height; seen[nseen][3] = scale_mode; nseen++;
            fprintf(stderr, "gxm: colour surface init surface=0x%08x data=0x%08x size=%ux%u scale=%u\n",
                    surface, data, width, height, scale_mode);
        }
    }
    store32(surface + 0, w0);
    store32(surface + 4, width);
    store32(surface + 8, height);
    store32(surface + 12, stride);
    store32(surface + 16, data);
    store32(surface + 20, format);
    store32(surface + 24, type);
    store32(surface + 28, output_register_size);

    u32 tex_format = color_format_to_texture_format(format);
    if (tex_format == COLOUR_FORMAT_NOT_A_TEXTURE) {
        if (ENV_FLAG("W2048_TRACE_GXM")) {
            fprintf(stderr, "gxm: colour surface format 0x%08x has no texture format\n", format);
        }
        return;
    }

    if (type == 0x08000000u /* SWIZZLED */) {
        init_texture_guest(surface + 32, data, tex_format, width, height, 1, SCE_GXM_TEXTURE_SWIZZLED);
    } else if (type == 0x04000000u /* TILED */) {
        init_texture_guest(surface + 32, data, tex_format, width, height, 1, SCE_GXM_TEXTURE_TILED);
    } else {
        if (((width + 7) & ~7u) == stride) {
            init_texture_guest(surface + 32, data, tex_format, width, height, 1, SCE_GXM_TEXTURE_LINEAR);
        } else {
            u32 byte_stride = (color_format_bits_per_pixel(format) >> 3) * stride;
            init_texture_linear_strided_guest(surface + 32, data, tex_format, width, height, byte_stride);
        }
    }
}

static void pack_depth_surface_guest(u32 surface, u32 format, u32 type, u32 stride,
                                     u32 depth_data, u32 stencil_data) {
    if (!guest_ok(surface, 20)) return;
    memset(memory + surface, 0, 20);
    u32 _stride = (stride >> 5) > 0 ? ((stride >> 5) - 1) : 0;
    u32 _type_and_format = (((type >> 12) & 0x11) | 0x100) | ((format >> 12) & 0x7EEE);
    u32 w0 = 1u | (_stride << 3) | (_type_and_format << 12);
    store32(surface + 0, w0);
    store32(surface + 4, depth_data);
    store32(surface + 8, stencil_data);
    store_float(surface + 12, 1.0f);
    store32(surface + 16, (1u << 8) | (1u << 9));
}

void gxm_init(u8* guest_memory) {
    memory = guest_memory;
    memset(contexts, 0, sizeof contexts);
    memset(render_targets, 0, sizeof render_targets);
    programs_reserve(programs_capacity > 0 ? programs_capacity : GXM_INITIAL_PROGRAMS);
    if (programs != NULL) {
        memset(programs, 0, (size_t)programs_capacity * sizeof programs[0]);
    }
    precomputed_count = 0;
    precomputed_lookups = 0;
    precomputed_misses = 0;
    if (precomputed != NULL) {
        free(precomputed);
        precomputed = NULL;
        precomputed_capacity = 0;
    }
    precomputed_reserve(GXM_INITIAL_PRECOMPUTED);
    memset(surfaces, 0, sizeof surfaces);
    textures_reserve(textures_capacity > 0 ? textures_capacity : GXM_INITIAL_TEXTURES);
    if (textures != NULL) {
        memset(textures, 0, (size_t)textures_capacity * sizeof textures[0]);
    }
    texture_generation++;
    memset(texture_page_bits, 0, sizeof texture_page_bits);
    guest_free_hook = textures_heap_free;
    memset(patchers, 0, sizeof patchers);
    memset(sync_objects, 0, sizeof sync_objects);
    if (patched_vertex_programs != NULL) {
        memset(patched_vertex_programs, 0, (size_t)patched_vertex_capacity * sizeof *patched_vertex_programs);
    }
    if (patched_fragment_programs != NULL) {
        memset(patched_fragment_programs, 0, (size_t)patched_fragment_capacity * sizeof *patched_fragment_programs);
    }
    clear_program_cache();
    next_target_id = 0;
    capture_next_target_id = 0;
    sync_object_count = 0;
    sync_free_count = 0;
    initialized = 0;
    display_queue_callback = 0;
    display_queue_data_size = 0;
    display_copy_size = 0;
    memset(display_copy_ring, 0, sizeof display_copy_ring);
    display_queue_max_pending = 0;
    display_queue_capacity = 0;
    display_callbacks = 0;
    display_thread_id = 0;
    display_pending_data = 0;
    display_blocked_data = 0;
    parameter_buffer_size = 0;
    next_object = GXM_OBJECT_BASE;
    gxm_object_zone_reset();
    notification_region = object_alloc(0x1000);
    if (ENV_FLAG("W2048_TRACE_NOTIF_REGION")) {
        gxm_live_trap_region(notification_region, 0x1000, "notification region");
    }
    gxm_capture_init(guest_memory);
}

/* Every table entry in this file begins with `int used; u32 address;`, and that is what lets
 * one pair of helpers serve all of them - which keeps a table from being a place where
 * behaviour can quietly differ between object kinds. */
static void* table_find(void* table, int count, size_t entry_size, u32 address) {
    for (int index = 0; index < count; index++) {
        u8* entry = (u8*)table + (size_t)index * entry_size;
        if (*(int*)entry != 0 && *(u32*)(entry + 4) == address) {
            return entry;
        }
    }
    return NULL;
}

static void* table_alloc(void* table, int count, size_t entry_size, u32 address) {
    for (int index = 0; index < count; index++) {
        u8* entry = (u8*)table + (size_t)index * entry_size;
        if (*(int*)entry == 0) {
            memset(entry, 0, entry_size);
            *(int*)entry = 1;
            *(u32*)(entry + 4) = address;
            return entry;
        }
    }
    return NULL;
}

static GxmContext* find_context(u32 address) {
    return (GxmContext*)table_find(contexts, GXM_MAX_CONTEXTS, sizeof contexts[0], address);
}

static GxmRenderTarget* find_render_target(u32 address) {
    return (GxmRenderTarget*)table_find(render_targets, GXM_MAX_RENDER_TARGETS,
                                        sizeof render_targets[0], address);
}

/* ANOM-074 observer: is the GXP at `program` sane?  Layout from Vita3K SceGxmProgram (types.h):
 * size @+8, parameter_count @+0x24, parameters_offset @+0x28 (relative to its own field);
 * SceGxmProgramParameter is 16 bytes, name_offset (s32) @+0 relative to its own field.
 * Returns 0 when sane, else 1 and a reason in `why`. Never changes behaviour. */
int gxp_program_check(u32 program, char* why, size_t why_size) {
    if (memory == NULL || !guest_ok(program, 0x40)) {
        snprintf(why, why_size, "program address outside guest memory");
        return 1;
    }
    const u32 size = load32(program + 8);
    if (size < 0x40 || size > 0x100000u || !guest_ok(program, size)) {
        snprintf(why, why_size, "size 0x%x out of range", size);
        return 1;
    }
    const u32 count = load32(program + 0x24);
    const u32 poff = load32(program + 0x28);
    const u64 table = (u64)program + 0x28 + poff;
    if (count > 0 && (table < program || table + (u64)count * 16 > (u64)program + size)) {
        snprintf(why, why_size, "parameter table 0x%x+%u*16 outside size", poff, count);
        return 1;
    }
    for (u32 i = 0; i < count; i++) {
        const u32 param = (u32)table + i * 16;
        const u64 name = (u64)param + (u32)(int32_t)load32(param);
        if (name < program || name >= (u64)program + size) {
            snprintf(why, why_size, "param %u name offset outside program", i);
            return 1;
        }
        const u8* text = memory + (u32)name;
        const u64 room = (u64)program + size - name;
        u64 len = 0;
        while (len < room && text[len] != 0) {
            if (text[len] < 0x20 || text[len] > 0x7e) {
                snprintf(why, why_size, "param %u name has non-printable byte", i);
                return 1;
            }
            len++;
        }
        if (len == 0 && load32(param) == 0 && load32(param + 4) == 0 && load32(param + 8) == 0 &&
            load32(param + 12) == 0) {
            /* A fully zeroed 16-byte entry: a truncated table. An unnamed parameter is legitimate
             * (name_offset 0 pointing at its own entry, e.g. the last parameter of 24 real
             * programs in the bridge materials) but its other fields are non-zero. */
            snprintf(why, why_size, "param %u zeroed entry (zero-tail)", i);
            return 1;
        }
        if (len == 0) {
            continue;   /* unnamed parameter: tolerated */
        }
        if (len == room) {
            snprintf(why, why_size, "param %u name not NUL-terminated", i);
            return 1;
        }
    }
    u32 zeros = 0;
    while (zeros < size && memory[program + size - 1 - zeros] == 0) {
        zeros++;
    }
    if (zeros >= 64) {
        snprintf(why, why_size, "trailing zero run of %u bytes inside size (zero-tail)", zeros);
        return 1;
    }
    return 0;
}

static u64 gxp_program_hash(u32 program, u32 size) {
    if (memory == NULL || size == 0 || !guest_ok(program, size)) {
        return 0;
    }
    return local_hash(memory + program, size);
}

static void anom074_check_register(u32 program, GxmProgram* entry) {
    char why[160];
    entry->size = load32(program + 8);
    entry->hash = 0;
    entry->hash_checked = 0;
    if (entry->size >= 0x40 && entry->size <= 0x100000u) {
        entry->hash = gxp_program_hash(program, entry->size);
    }
    if (gxp_program_check(program, why, sizeof why) == 0) {
        return;
    }
    static u32 warned[256];
    static int warned_count;
    for (int i = 0; i < warned_count; i++) {
        if (warned[i] == program) {
            return;
        }
    }
    if (warned_count < 256) {
        warned[warned_count++] = program;
    }
    fprintf(stderr, "gxm: [ANOM-074] truncated/invalid GXP at register: program=0x%08x size=0x%x "
                    "params=%u why=%s lr=0x%08x\n", program, entry->size,
            load32(program + 0x24), why, hle_caller_lr());
}

static void anom074_check_create(GxmProgram* entry) {
    if (entry->hash_checked || entry->hash == 0) {
        return;
    }
    entry->hash_checked = 1;
    const u64 now = gxp_program_hash(entry->address, entry->size);
    if (now == entry->hash) {
        return;
    }
    char why[160];
    const int bad = gxp_program_check(entry->address, why, sizeof why);
    fprintf(stderr, "gxm: [ANOM-074] program bytes changed since register: program=0x%08x "
                    "(was %016llx now %016llx), check now %s\n", entry->address,
            (unsigned long long)entry->hash, (unsigned long long)now, bad ? why : "pass");
}

static GxmProgram* find_program(u32 address) {
    return (GxmProgram*)table_find(programs, programs_capacity, sizeof programs[0], address);
}

static GxmSurface* find_surface(u32 address) {
    return (GxmSurface*)table_find(surfaces, GXM_MAX_SURFACES, sizeof surfaces[0], address);
}

/* `find_texture` runs on every texture bind and in ~25 getter/setter imports, and the table holds every
 * texture the game ever initialised (thousands), so the linear scan was 3% of a race. A small
 * direct-mapped cache sits in front of it: each slot remembers the table index for an address (or "not
 * in the table") and the table's generation. A hit is checked against the table (used, same address),
 * so it can never be wrong; a "not found" is trusted only while the generation is unchanged, and the
 * generation advances whenever the table gains an entry or is reset. */
static struct { u32 address; u32 generation; int index; } texture_lookup_cache[1024];

static GxmTexture* find_texture(u32 address) {
    const u32 slot = (address >> 4) & 1023u;
    if (texture_lookup_cache[slot].address == address && texture_lookup_cache[slot].generation != 0) {
        const int index = texture_lookup_cache[slot].index;
        if (index >= 0) {
            if (index < textures_capacity && textures[index].used && textures[index].address == address) {
                return &textures[index];
            }
        } else if (texture_lookup_cache[slot].generation == texture_generation) {
            return NULL;
        }
    }
    GxmTexture* const found =
        (GxmTexture*)table_find(textures, textures_capacity, sizeof textures[0], address);
    texture_lookup_cache[slot].address = address;
    texture_lookup_cache[slot].generation = texture_generation;
    texture_lookup_cache[slot].index = found != NULL ? (int)(found - textures) : -1;
    return found;
}

/* A texture entry is a host mirror of a descriptor the game keeps in its own memory (Vita3K keeps none, and
 * `sceGxmTextureInit*` has no destroy call). When the guest frees the C-heap block holding the descriptor the
 * entry describes dead memory, and the address is soon reused for something else (ANOM-069: ~300 stale entries
 * per track load). Drop every entry inside the freed payload range; the bitmap makes the common free (no
 * descriptor inside) a few word tests. Draw state copies the 16 descriptor bytes at set time, so no entry is
 * read after its memory is gone. */
static void textures_heap_free(u32 address, u32 size) {
    if (size == 0 || address + size < address) {
        return;
    }
    const u32 first = address >> 12;
    const u32 last = (address + size - 1) >> 12;
    int any = 0;
    for (u32 g = first; g <= last && !any; g++) {
        any = (texture_page_bits[g >> 5] >> (g & 31)) & 1u;
    }
    if (!any) {
        return;
    }
    /* Reached from heap_free / mspace_free on any host thread, outside the allocator lock (memory.c), so
     * it takes the outer locks itself, in order (thread.h: BKL, then gxm). Free of a block that holds no
     * descriptor, the common case, never gets here. */
    guest_bkl_lock();
    guest_gxm_lock();
    for (int i = 0; i < textures_capacity; i++) {
        if (textures[i].used && textures[i].address >= address && textures[i].address - address < size) {
            memset(&textures[i], 0, sizeof textures[i]);
            texture_entries_dropped++;
        }
    }
    /* Pages wholly inside the range hold no entry now; the edge pages may still hold a neighbour's. */
    for (u32 g = (address + 0xFFFu) >> 12; g < ((address + size) >> 12); g++) {
        texture_page_bits[g >> 5] &= ~(1u << (g & 31));
    }
    guest_gxm_unlock();
    guest_bkl_unlock();
}

/* An entry mirrors the descriptor the game keeps at `address`. When the guest's own allocator (the game carves
 * descriptors out of pools our HLE never sees freed) hands that memory to something else, the descriptor's data
 * pointer no longer matches what the entry recorded: the entry is dead. A descriptor still in place always
 * matches (every init writes `data >> 2`, and sceGxmTextureSetData updates both). */
static const SceGxmTextureGuest* guest_texture(u32 texture);
static int texture_entry_is_stale(const GxmTexture* e) {
    const SceGxmTextureGuest* const t = guest_texture(e->address);
    return t == NULL || (t->data_addr << 2) != e->data;
}

static int textures_sweep_stale(void) {
    int dropped = 0;
    for (int i = 0; i < textures_capacity; i++) {
        if (textures[i].used && texture_entry_is_stale(&textures[i])) {
            memset(&textures[i], 0, sizeof textures[i]);
            dropped++;
        }
    }
    texture_entries_swept += (unsigned)dropped;
    return dropped;
}

u32 gxm_texture_entry_count(void) {
    u32 n = 0;
    for (int i = 0; i < textures_capacity; i++) n += textures[i].used != 0;
    return n;
}

/* Grow the texture table to hold at least `needed` entries, zeroing what it adds. */
static int textures_reserve(int needed) {
    if (needed <= textures_capacity) {
        return 1;
    }
    int capacity = textures_capacity > 0 ? textures_capacity : GXM_INITIAL_TEXTURES;
    while (capacity < needed) {
        capacity *= 2;
    }
    GxmTexture* grown = (GxmTexture*)realloc(textures, (size_t)capacity * sizeof *grown);
    if (grown == NULL) {
        return 0;
    }
    memset(grown + textures_capacity, 0, (size_t)(capacity - textures_capacity) * sizeof *grown);
    textures = grown;
    textures_capacity = capacity;
    return 1;
}

/* Grow the program table to hold at least `needed` entries, zeroing what it adds. Returns 0 when
 * the allocator refuses, which the caller turns into the API's own OUT_OF_MEMORY - but it is the
 * *host* allocator, not a console limit, so it is not the answer the guest should ever see. */
static int programs_reserve(int needed) {
    if (needed <= programs_capacity) {
        return 1;
    }
    int capacity = programs_capacity > 0 ? programs_capacity : GXM_INITIAL_PROGRAMS;
    while (capacity < needed) {
        capacity *= 2;
    }
    GxmProgram* grown = (GxmProgram*)realloc(programs, (size_t)capacity * sizeof *grown);
    if (grown == NULL) {
        return 0;
    }
    memset(grown + programs_capacity, 0, (size_t)(capacity - programs_capacity) * sizeof *grown);
    programs = grown;
    programs_capacity = capacity;
    return 1;
}

static inline u32 precomputed_hash(u32 address) {
    u32 h = address;
    h ^= h >> 16;
    h *= 0x85ebca6bu;
    h ^= h >> 13;
    h *= 0xc2b2ae35u;
    h ^= h >> 16;
    return h;
}

static int precomputed_rehash(int new_capacity) {
    if (new_capacity < GXM_INITIAL_PRECOMPUTED) {
        new_capacity = GXM_INITIAL_PRECOMPUTED;
    }
    int cap = 1;
    while (cap < new_capacity) {
        cap *= 2;
    }
    new_capacity = cap;

    GxmPrecomputed* new_table = (GxmPrecomputed*)calloc((size_t)new_capacity, sizeof(GxmPrecomputed));
    if (new_table == NULL) {
        return 0;
    }
    const u32 new_mask = (u32)(new_capacity - 1);
    if (precomputed != NULL) {
        for (int i = 0; i < precomputed_capacity; i++) {
            if (precomputed[i].used) {
                u32 idx = precomputed_hash(precomputed[i].address) & new_mask;
                while (new_table[idx].used) {
                    idx = (idx + 1) & new_mask;
                }
                new_table[idx] = precomputed[i];
            }
        }
        free(precomputed);
    }
    precomputed = new_table;
    precomputed_capacity = new_capacity;
    return 1;
}

static int precomputed_reserve(int needed) {
    if (needed <= precomputed_capacity && precomputed != NULL) {
        return 1;
    }
    int cap = precomputed_capacity > 0 ? precomputed_capacity : GXM_INITIAL_PRECOMPUTED;
    while (cap < needed) {
        cap *= 2;
    }
    return precomputed_rehash(cap);
}

static GxmPrecomputed* find_precomputed(u32 address) {
    precomputed_lookups++;
    if (precomputed == NULL || precomputed_capacity == 0 || address == 0) {
        precomputed_misses++;
        return NULL;
    }
    const u32 mask = (u32)(precomputed_capacity - 1);
    u32 idx = precomputed_hash(address) & mask;
    for (int probe = 0; probe < precomputed_capacity; probe++) {
        GxmPrecomputed* const entry = &precomputed[idx];
        if (!entry->used) {
            precomputed_misses++;
            return NULL;
        }
        if (entry->address == address) {
            return entry;
        }
        idx = (idx + 1) & mask;
    }
    precomputed_misses++;
    return NULL;
}

static GxmPrecomputed* alloc_precomputed(u32 address) {
    if (address == 0) {
        return NULL;
    }
    if (precomputed == NULL || (precomputed_count + 1) * 10 >= (u32)precomputed_capacity * 7) {
        int new_capacity = precomputed_capacity > 0 ? precomputed_capacity * 2 : GXM_INITIAL_PRECOMPUTED;
        if (!precomputed_rehash(new_capacity)) {
            return NULL;
        }
    }
    const u32 mask = (u32)(precomputed_capacity - 1);
    u32 idx = precomputed_hash(address) & mask;
    for (int probe = 0; probe < precomputed_capacity; probe++) {
        GxmPrecomputed* const entry = &precomputed[idx];
        if (!entry->used) {
            memset(entry, 0, sizeof(*entry));
            entry->used = 1;
            entry->address = address;
            precomputed_count++;
            return entry;
        }
        if (entry->address == address) {
            memset(entry, 0, sizeof(*entry));
            entry->used = 1;
            entry->address = address;
            return entry;
        }
        idx = (idx + 1) & mask;
    }
    return NULL;
}

/* Defined next to `record_draw`; the scene-start state re-push needs them earlier. */
static u32 resolve_program(const GxmContext* context, int fragment, int is_precomputed);
static void emit_resolved_programs(GxmContext* context, u32 vertex_program, u32 fragment_program);

static GxmPatcher* find_patcher(u32 address) {
    return (GxmPatcher*)table_find(patchers, GXM_MAX_PATCHERS, sizeof patchers[0], address);
}

/* ------------------------------------------------------------------- shaders */

/* The layout below is the .gxp container as the game's own data has it, checked by parsing
 * carved programs (work/gxp-samples): `parameters = program + 40 + parameters_offset`, each
 * parameter a 16-byte record whose name is at `record + name_offset`, whose category/type/
 * component count/container index are the four nibbles of the word at +4, and whose resource
 * index is the word at +12 - a float offset into the uniform buffer for a uniform, and a
 * register index for a vertex attribute. */
#define GXP_PARAMETERS_OFFSET_FIELD 40
#define GXP_PARAMETER_SIZE 16
#define GXP_PARAMETER_MAX 512
/* `SceGxmProgram::default_uniform_buffer_count`: the 32-bit words the program's default uniform
 * block needs. It sits after `data_buffer_count`/`texture_buffer_count` in the GXP header. */
#define GXP_DEFAULT_UNIFORM_COUNT_FIELD 0x64

static u32 gxp_magic(u32 program) { return load32(program); }
static u32 gxp_parameter_count(u32 program) { return load32(program + 36); }
static u32 gxp_parameter_table(u32 program) {
    return program + GXP_PARAMETERS_OFFSET_FIELD + load32(program + GXP_PARAMETERS_OFFSET_FIELD);
}

u32 gxm_program_get_type(u32 program) {
    /* 0 = vertex, 1 = fragment: the word after the two guids. */
    return load32(program + 24) & 1u;
}

u32 gxm_program_get_default_uniform_buffer_size(u32 program) {
    /* The container states the size itself: `default_uniform_buffer_count` at +0x64 is the number
     * of 32-bit words the default uniform block needs, which is what the reference implementation
     * reads. Deriving it from the parameter table was wrong for matrices - a float4x4 is one
     * parameter with four components and an array size of four, so the derivation sized it as one
     * vector (16 bytes instead of 64). That also spaced the reserved slots 16 bytes apart, so each
     * draw's block overwrote the previous one's. */
    if (program == 0 || gxp_magic(program) != 0x00505847u) {
        return 0;
    }
    const u32 words = load32(program + GXP_DEFAULT_UNIFORM_COUNT_FIELD);
    if (words != 0 && words < 0x10000u) {
        return words * 4u;
    }

    const u32 table = gxp_parameter_table(program);
    const u32 count = gxp_parameter_count(program);
    u32 size = 0;
    for (u32 index = 0; index < count && index < GXP_PARAMETER_MAX; index++) {
        const u32 record = table + index * GXP_PARAMETER_SIZE;
        const u32 bits = load32(record + 4);
        const u32 category = bits & 0xFu;
        const u32 components = (bits >> 8) & 0xFu;
        const u32 array_size = load32(record + 8);
        const u32 resource = load32(record + 12);
        if (category == 1 /* uniform */ || category == 4 /* uniform buffer */) {
            const u32 columns = (array_size != 0) ? array_size : 1u;
            const u32 end = (resource + components * columns) * 4u;
            if (end > size) {
                size = end;
            }
        }
    }
    return (size + 15u) & ~15u;
}

u32 gxm_program_find_parameter_by_name(u32 program, u32 name) {
    if (gxp_magic(program) != 0x00505847u) {          /* 'GXP\0' little endian */
        return 0;
    }
    const u32 table = gxp_parameter_table(program);
    const u32 count = gxp_parameter_count(program);
    for (u32 index = 0; index < count && index < GXP_PARAMETER_MAX; index++) {
        const u32 record = table + index * GXP_PARAMETER_SIZE;
        const s32 name_offset = (s32)load32(record);
        const u32 candidate = (u32)(record + name_offset);
        const char* theirs = (const char*)(memory + candidate);
        const char* wanted = (const char*)(memory + name);
        if (guest_ok(candidate, 1) && guest_ok(name, 1) && strcmp(theirs, wanted) == 0) {
            return record;
        }
    }
    return 0;
}

u32 gxm_program_find_parameter_by_semantic(u32 program, u32 semantic, u32 semantic_index) {
    if (gxp_magic(program) != 0x00505847u) {
        return 0;
    }
    const u32 table = gxp_parameter_table(program);
    const u32 count = gxp_parameter_count(program);
    for (u32 index = 0; index < count && index < GXP_PARAMETER_MAX; index++) {
        const u32 record = table + index * GXP_PARAMETER_SIZE;
        /* SceGxmProgramParameter: semantic u8 @+6, semantic_index u8 @+7 (array_size is @+8). */
        if (memory[record + 6] == (u8)semantic && memory[record + 7] == (u8)semantic_index) {
            return record;
        }
    }
    return 0;
}

u32 gxm_program_parameter_get_resource_index(u32 parameter) {
    return load32(parameter + 12);
}

/* ------------------------------------------------------------- shader patcher */

u32 gxm_shader_patcher_create(u32 params, u32 patcher_out) {
    if (patcher_out == 0) {
        return GXM_ERROR_INVALID_POINTER;
    }
    GxmPatcher* patcher = (GxmPatcher*)table_alloc(patchers, GXM_MAX_PATCHERS,
                                                  sizeof patchers[0], object_alloc(64));
    if (patcher == NULL) {
        return GXM_ERROR_OUT_OF_MEMORY;
    }
    patcher->user_data = load32(params + 0);
    patcher->buffer_mem = load32(params + 20);
    patcher->buffer_mem_size = load32(params + 24);
    store32(patcher_out, patcher->address);
    return 0;
}

/* `W2048_TRACE_GXM_PROGRAMS=1`: the program objects the patcher hands out, the ones the game
 * then sets, and the ones it sets without the patcher ever having created them. A program object
 * whose first two words are zero when it is set is either a stale address or one this runtime
 * never wrote (ANOM-013). */
static int trace_programs(void) {
    static int enabled = -1;
    if (enabled < 0) {
        enabled = getenv("W2048_TRACE_GXM_PROGRAMS") != NULL;
    }
    return enabled;
}

static void trace_program_object(const char* what, u32 object) {
    if (!trace_programs()) {
        return;
    }
    u32 refcount = 0, gxp = 0;
    if (guest_ok(object, 8)) {
        refcount = load32(object + 0);
        gxp = load32(object + 4);
    }
    fprintf(stderr, "gxm: %-22s object=0x%08x refcount=%u gxp=0x%08x\n", what, object, refcount, gxp);
}

u32 gxm_shader_patcher_destroy(u32 patcher) {
    CENSUS_BARRIER(CEN_PATCHER_DESTROY);
    GxmPatcher* found = find_patcher(patcher);
    if (found != NULL) {
        found->used = 0;
    }
    return 0;
}

u32 gxm_shader_patcher_register_program(u32 patcher, u32 program, u32 id_out) {
    if (id_out == 0) {
        return GXM_ERROR_INVALID_POINTER;
    }
    const u32 magic = gxp_magic(program);
    if (magic != 0x00505847u) {
        /* Registering something that is not a compiled program means the data the game read
         * is not what it thinks it is (a failed file read, most likely), and playing along
         * would hide that. */
        fprintf(stderr, "gxm: shader program at 0x%08x is not a GXP container (magic "
                        "0x%08x)\n", program, magic);
        return GXM_ERROR_INVALID_VALUE;
    }
    /* Hands out a handle or does not, and the *caller stores whichever it got*: this engine keeps
     * the returned id in the material's shader field and later passes that field back to
     * `...CreateVertexProgram`. A refusal here does not surface as an error - it surfaces as a
     * material whose shader is NULL, drawn anyway, which is how eleven of the ship's parts went
     * missing. So the table grows and the only refusal left is the host allocator's. */
    const u32 key = object_alloc(64);
    if (key == 0) {
        return GXM_ERROR_OUT_OF_MEMORY;
    }
    GxmProgram* entry = (GxmProgram*)table_alloc(programs, programs_capacity, sizeof programs[0],
                                                key);
    if (entry == NULL && programs_reserve(programs_capacity + 1)) {
        entry = (GxmProgram*)table_alloc(programs, programs_capacity, sizeof programs[0], key);
    }
    if (entry == NULL) {
        fprintf(stderr, "gxm: cannot grow the shader patcher program table past %d entries: "
                        "registering 0x%08x failed, and the caller will store the error as its "
                        "handle\n", programs_capacity, program);
        object_free(key, 64);
        return GXM_ERROR_OUT_OF_MEMORY;
    }
    /* The registered program's *own* address is what names it from here on: the id is what
     * the game passes back, and it is the entry's, not the container's. */
    entry->address = program;
    entry->id = object_alloc(32);
    if (entry->id == 0) {
        object_free(key, 64);
        entry->used = 0;
        return GXM_ERROR_OUT_OF_MEMORY;
    }
    entry->key = key;
    entry->patcher = patcher;
    programs_registered++;
    anom074_check_register(program, entry);
    store32(id_out, entry->id);
    if (trace_programs()) {
        /* The id is the handle every later create/call carries. Printing it next to the caller is
         * what separates "the game never registered this shader" from "it registered one and kept
         * the wrong handle" (task 62's six `create FAILED: id 0x00000000`). */
        fprintf(stderr, "gxm: registered program   object=0x%08x gxp=0x%08x id=0x%08x "
                        "caller=0x%08x\n", entry->id, program, entry->id, hle_caller_lr());
    }
    return 0;
}

u32 gxm_shader_patcher_unregister_program(u32 patcher, u32 id) {
    CENSUS_BARRIER(CEN_PATCHER_UNREG);
    (void)patcher;
    for (int index = 0; index < programs_capacity; index++) {
        if (programs[index].used && programs[index].id == id) {
            /* The reference frees the id object (SceGxm.cpp sceGxmShaderPatcherUnregisterProgram); the 64-byte
             * key is this runtime's own bookkeeping object and goes with it. Programs already created from
             * the id keep their own copy of the GXP address, so they are unaffected. */
            programs[index].used = 0;
            object_free(programs[index].id, 32);
            object_free(programs[index].key, 64);
            programs[index].id = 0;
            programs[index].key = 0;
            return 0;
        }
    }
    return 0;
}

u32 gxm_shader_patcher_create_vertex_program(u32 patcher, u32 id, u32 attributes,
                                             u32 attribute_count, u32 streams, u32 stream_count,
                                             u32 program_out) {
    (void)patcher;
    if (program_out == 0) {
        return GXM_ERROR_INVALID_POINTER;
    }
    for (int index = 0; index < programs_capacity; index++) {
        if (programs[index].used && programs[index].id == id) {
            /* 128 bytes, not 64: the object is a Vita3K `SceGxmVertexProgram` in guest memory
             * (reference_count, program, two std::vector, renderer_data, key_hash, ...), and a
             * replay writes that structure with 64-bit offsets - about 80 bytes. A 64-byte slot
             * put the tail of one program over the head of the next, which zeroed the following
             * program's GXP pointer. */
            anom074_check_create(&programs[index]);
            const u32 gxp_addr = programs[index].address;
            /* The reference caches by (registered program, attribute/stream hash) and returns the same object
             * with ++reference_count (SceGxm.cpp sceGxmShaderPatcherCreateVertexProgram); compare the bytes,
             * not just the hash. */
            {
                const u32 ac = attribute_count < 32 ? attribute_count : 32;
                const u32 sc = stream_count < 16 ? stream_count : 16;
                const int a_ok = attributes != 0 && ac > 0 && guest_ok(attributes, ac * 8);
                const int s_ok = streams != 0 && sc > 0 && guest_ok(streams, sc * 4);
                for (int pi = 0; pi < patched_vertex_capacity; pi++) {
                    GxmPatchedVertexProgram* hit = &patched_vertex_programs[pi];
                    if (!hit->used || hit->program_id != id || hit->gxp_address != gxp_addr ||
                        hit->attribute_count != (a_ok ? ac : 0) || hit->stream_count != (s_ok ? sc : 0)) {
                        continue;
                    }
                    if ((a_ok && memcmp(hit->attributes, memory + attributes, ac * 8) != 0) ||
                        (s_ok && memcmp(hit->streams, memory + streams, sc * 4) != 0)) {
                        continue;
                    }
                    store32(hit->object_address, load32(hit->object_address) + 1);
                    store32(program_out, hit->object_address);
                    programs_deduped++;
                    return 0;
                }
            }
            const u32 object = object_alloc(128);
            if (object == 0) {
                return GXM_ERROR_OUT_OF_MEMORY;
            }
            memset(memory + object, 0, 128);
            store32(object + 0, 1);         /* reference_count = 1 */
            store32(object + 4, gxp_addr);  /* program = gxp_addr */

            GxmPatchedVertexProgram* vp = patched_vertex_slot();
            if (vp != NULL) {
                vp->used = 1;
                vp->program_id = id;
                vp->object_address = object;
                vp->gxp_address = gxp_addr;
                vp->attribute_count = attribute_count < 32 ? attribute_count : 32;
                vp->stream_count = stream_count < 16 ? stream_count : 16;
                if (attributes != 0 && vp->attribute_count > 0 && guest_ok(attributes, vp->attribute_count * 8)) {
                    memcpy(vp->attributes, memory + attributes, vp->attribute_count * 8);
                }
                if (streams != 0 && vp->stream_count > 0 && guest_ok(streams, vp->stream_count * 4)) {
                    memcpy(vp->streams, memory + streams, vp->stream_count * 4);
                }
                /* Only the program object's cache identity, which a replay recomputes anyway:
                 * FNV-1a keeps the runtime independent of the emulator's tree (the value used to
                 * come from Vita3K's vendored xxHash). */
                u64 hash = 0xcbf29ce484222325ull;
                if (attributes != 0 && vp->attribute_count > 0) {
                    hash = local_hash(vp->attributes, vp->attribute_count * 8);
                }
                if (streams != 0 && vp->stream_count > 0) {
                    hash ^= local_hash(vp->streams, vp->stream_count * 4);
                }
                vp->key_hash = hash;
            }

            if (gxm_live_active()) {
                gxm_live_notify_vertex_program_created(object, gxp_addr,
                    (attributes != 0 && vp != NULL) ? vp->attributes : NULL,
                    vp != NULL ? vp->attribute_count : 0,
                    (streams != 0 && vp != NULL) ? vp->streams : NULL,
                    vp != NULL ? vp->stream_count : 0,
                    vp != NULL ? vp->key_hash : 0);
            }

            store32(program_out, object);
            if (trace_programs()) {
                fprintf(stderr, "gxm: created vertex program   object=0x%08x id=0x%08x gxp=0x%08x "
                                "attrs=0x%08x/%u streams=0x%08x/%u",
                        object, id, gxp_addr, attributes, attribute_count, streams, stream_count);
                for (u32 index = 0; index < stream_count && index < 4; index++) {
                    u32 word = 0;
                    if (streams != 0 && guest_ok(streams + index * 4, 4)) {
                        word = load32(streams + index * 4);
                    }
                    fprintf(stderr, " s%u=%08x", (unsigned)index, word);
                }
                for (u32 index = 0; index < attribute_count && index < 8; index++) {
                    u32 lo = 0, hi = 0;
                    if (attributes != 0 && guest_ok(attributes + index * 8, 8)) {
                        lo = load32(attributes + index * 8);
                        hi = load32(attributes + index * 8 + 4);
                    }
                    fprintf(stderr, " a%u=%08x,%08x", (unsigned)index, lo, hi);
                }
                fprintf(stderr, "\n");
            }
            return 0;
        }
    }
    if (trace_programs()) {
        fprintf(stderr, "gxm: vertex program create FAILED: id 0x%08x is not registered "
                        "(caller 0x%08x)\n", id, hle_caller_lr());
    }
    return GXM_ERROR_INVALID_VALUE;
}

u32 gxm_shader_patcher_create_fragment_program(u32 patcher, u32 id, u32 output_format,
                                               u32 multisample_mode, u32 blend_info,
                                               u32 vertex_program, u32 program_out) {
    (void)patcher;
    (void)output_format;
    (void)multisample_mode;
    (void)vertex_program;
    if (program_out == 0) {
        return GXM_ERROR_INVALID_POINTER;
    }
    for (int index = 0; index < programs_capacity; index++) {
        if (programs[index].used && programs[index].id == id) {
            anom074_check_create(&programs[index]);
            const u32 gxp_addr = programs[index].address;
            /* Same cache and refcount as the reference: key (registered program, blend info), where a NULL
             * blend info equals the default one. Compared on the translated blend record, which is what
             * the renderer is given. */
            u32 blend_probe = 0;
            const int present = blend_info != 0 && guest_ok(blend_info, 4);
            if (present) {
                blend_probe = load32(blend_info);
            }
            u8 probe_state[32];
            {
                u32 native = 0;
                if (guest_ok(gxp_addr, 24)) {
                    native = (load32(gxp_addr + 20) >> 6) & 1;
                }
                translate_blend_attachment(present != 0, blend_probe, native, probe_state);
                for (int pi = 0; pi < patched_fragment_capacity; pi++) {
                    GxmPatchedFragmentProgram* hit = &patched_fragment_programs[pi];
                    if (!hit->used || hit->program_id != id || hit->gxp_address != gxp_addr ||
                        memcmp(hit->blend_state, probe_state, sizeof probe_state) != 0) {
                        continue;
                    }
                    store32(hit->object_address, load32(hit->object_address) + 1);
                    store32(program_out, hit->object_address);
                    programs_deduped++;
                    return 0;
                }
            }
            const u32 object = object_alloc(128); /* see create_vertex_program */
            if (object == 0) {
                return GXM_ERROR_OUT_OF_MEMORY;
            }
            memset(memory + object, 0, 128);
            store32(object + 0, 1);         /* reference_count = 1 */
            store32(object + 4, gxp_addr);  /* program = gxp_addr */

            GxmPatchedFragmentProgram* fp = patched_fragment_slot();
            if (fp != NULL) {
                fp->used = 1;
                fp->program_id = id;
                fp->object_address = object;
                fp->gxp_address = gxp_addr;
                u32 blend_val = 0;
                if (blend_info != 0 && guest_ok(blend_info, 4)) {
                    blend_val = load32(blend_info);
                    fp->blend_info_present = 1;
                } else {
                    fp->blend_info_present = 0;
                }
                fp->blend_info = blend_val;
                u32 is_native_color = 0;
                if (guest_ok(gxp_addr, 24)) {
                    is_native_color = (load32(gxp_addr + 20) >> 6) & 1;
                }
                translate_blend_attachment(fp->blend_info_present != 0, blend_val, is_native_color, fp->blend_state);
            }

            if (gxm_live_active()) {
                gxm_live_notify_fragment_program_created(object, gxp_addr,
                    fp != NULL ? fp->blend_state : NULL, vertex_program);
            }

            store32(program_out, object);
            if (trace_programs()) {
                /* The blend record is created here, once per patched program, and a draw can only
                 * inherit what this call was given - so the value belongs in this line. A program
                 * created with no blend info draws opaque; ANOM-027 is a question about whether
                 * that is the game's choice or this runtime's reading of the call. */
                u32 state[8];
                memset(state, 0, sizeof state);
                if (fp != NULL) {
                    memcpy(state, fp->blend_state, sizeof state);
                }
                fprintf(stderr, "gxm: created fragment program object=0x%08x id=0x%08x "
                                "gxp=0x%08x blend_ptr=0x%08x blend=0x%08x present=%d "
                                "native=%u enable=%u src=%u dst=%u op=%u asrc=%u adst=%u\n",
                        object, id, gxp_addr, blend_info,
                        fp != NULL ? fp->blend_info : 0, fp != NULL ? fp->blend_info_present : 0,
                        fp != NULL ? (u32)((load32(gxp_addr + 20) >> 6) & 1) : 0,
                        state[0], state[1], state[2], state[3], state[4], state[5], state[6]);
            }
            return 0;
        }
    }
    if (trace_programs()) {
        fprintf(stderr, "gxm: fragment program create FAILED: id 0x%08x is not registered "
                        "(caller 0x%08x)\n", id, hle_caller_lr());
    }
    return GXM_ERROR_INVALID_VALUE;
}

u32 gxm_shader_patcher_get_vertex_program_outputs(u32 vertex_program, u32 out) {
    /* The output mask is what the vertex program writes; without a shader analysis it is
     * reported as the common case (position + colour + fog + two texture coordinates), which
     * is what the game's own programs write. */
    if (out != 0) {
        store32(out, 0x0000003Fu);
    }
    (void)vertex_program;
    return 0;
}

u32 gxm_shader_patcher_set_vertex_program_outputs(u32 vertex_program, u32 outputs) {
    (void)vertex_program;
    (void)outputs;
    return 0;
}

u32 gxm_shader_patcher_get_uniform_buffer_base(u32 program, u32 out) {
    if (out != 0) {
        store32(out, 0);
    }
    (void)program;
    return 0;
}

/* Drop one reference to a program object created by Create{Vertex,Fragment}Program; at zero the object, its
 * patched-table slot and every runtime-side cached reference to its address go. The object is looked up in
 * both tables, so a fragment object released through the Vertex entry (or the reverse) frees correctly.
 * Contract: SDK sceGxmShaderPatcherRelease*Program(patcher, program); reference SceGxm.cpp 4801/4824
 * (--reference_count; at zero erase the cache entry and free). Returns INVALID_POINTER for a NULL argument,
 * as the reference does; an object that is not live (already freed) is ignored rather than freed twice. */
static void invalidate_program_address(u32 object) {
    for (int c = 0; c < GXM_MAX_CONTEXTS; c++) {
        if (!contexts[c].used) continue;
        if (contexts[c].emitted_vertex_program == object) contexts[c].emitted_vertex_program = 0;
        if (contexts[c].emitted_fragment_program == object) contexts[c].emitted_fragment_program = 0;
    }
    clear_program_cache();
}

static u32 release_program_object(u32 patcher, u32 program, int fragment_entry) {
    if (patcher == 0 || program == 0) {
        return GXM_ERROR_INVALID_POINTER;
    }
    GxmPatchedVertexProgram* vp = NULL;
    GxmPatchedFragmentProgram* fp = NULL;
    for (int i = 0; i < patched_vertex_capacity && vp == NULL; i++) {
        if (patched_vertex_programs[i].used && patched_vertex_programs[i].object_address == program) {
            vp = &patched_vertex_programs[i];
        }
    }
    for (int i = 0; vp == NULL && i < patched_fragment_capacity && fp == NULL; i++) {
        if (patched_fragment_programs[i].used && patched_fragment_programs[i].object_address == program) {
            fp = &patched_fragment_programs[i];
        }
    }
    if (trace_programs()) {
        fprintf(stderr, "gxm: release %s program 0x%08x via %s entry: %s refcount=%u caller=0x%08x\n",
                vp ? "vertex" : (fp ? "fragment" : "UNKNOWN"), program, fragment_entry ? "fragment" : "vertex",
                (vp || fp) ? "live" : "not live", (vp || fp) ? load32(program) : 0, hle_caller_lr());
    }
    if (vp == NULL && fp == NULL) {
        return 0;
    }
    const u32 count = load32(program);
    if (count > 1) {
        store32(program, count - 1);
        return 0;
    }
    if (vp != NULL) {
        vp->used = 0;
    } else {
        fp->used = 0;
    }
    invalidate_program_address(program);
    object_free(program, 128);
    programs_released++;
    return 0;
}

u32 gxm_shader_patcher_release_vertex_program(u32 patcher, u32 vertex_program) {
    CENSUS_BARRIER(CEN_PATCHER_RELEASE);
    return release_program_object(patcher, vertex_program, 0);
}

u32 gxm_shader_patcher_release_fragment_program(u32 patcher, u32 fragment_program) {
    CENSUS_BARRIER(CEN_PATCHER_RELEASE);
    return release_program_object(patcher, fragment_program, 1);
}

u32 gxm_shader_patcher_get_texture_unit(u32 program, u32 resource_index, u32 out) {
    if (out != 0) {
        store32(out, resource_index);
    }
    (void)program;
    return 0;
}

/* ------------------------------------------------------------------ lifecycle */

u32 gxm_initialize(u32 params) {
    if (initialized) {
        return GXM_ERROR_ALREADY_INITIALIZED;
    }
    initialized = 1;
    display_queue_callback = load32(params + 8);
    display_queue_data_size = load32(params + 12);
    display_queue_max_pending = load32(params + 4);
    /* Vita3K's SceGxm queue: max(min(maxPending, 3) - 1, 1), because the renderer keeps one
     * frame outside the queue. The game registers 2, which is one entry in flight. */
    const u32 capped = display_queue_max_pending < 3 ? display_queue_max_pending : 3;
    display_queue_capacity = capped > 1 ? capped - 1 : 1;
    if (display_queue_capacity != 1) {
        fprintf(stderr, "gxm: display queue maxPending %u asks for %u entries in flight; this "
                        "runtime runs one callback at a time\n",
                display_queue_max_pending, display_queue_capacity);
    }
    parameter_buffer_size = load32(params + 16);
    if (display_queue_callback != 0) {
        fprintf(stderr, "gxm: display queue callback at 0x%08x, %u bytes of callback data\n",
                display_queue_callback, display_queue_data_size);
    }
    return 0;
}

u32 gxm_terminate(void) {
    initialized = 0;
    return 0;
}

u32 gxm_get_parameter_buffer_threshold(u32 out) {
    if (out != 0) {
        store32(out, parameter_buffer_size != 0 ? parameter_buffer_size : 0x10000u);
    }
    return 0;
}

u32 gxm_is_debug_version(void) { return 0; }

u32 gxm_set_warning_enabled(u32 warning, u32 enable) {
    (void)warning;
    (void)enable;
    return 0;
}

u32 gxm_wait_event(void) { return 0; }

u32 gxm_notification_wait(u32 notification) {
    CENSUS(CEN_NOTIF_WAIT);
    if (ENV_FLAG("W2048_TRACE_GXM_CENSUS") && guest_ok(notification, 8)) {
        static unsigned shown;
        if (census_frames >= census_detail_from() && shown++ < 40) {
            fprintf(stderr, "[gxm-census] notif_wait #%u ptr=0x%08x addr=0x%08x value=0x%08x (region 0x%08x) lr=0x%08x\n",
                    shown, notification, load32(notification), load32(notification + 4), notification_region, (u32)0);
        }
    }
    /* A notification is the GPU writing a value into guest memory: with no GPU the write has
     * already happened by the time the guest looks, so waiting is a no-op. With the async submit
     * thread the wait drains only to the EndScene that carried this (address, value) - the game waits
     * on the notification of an EndScene three frames old, so this is normally already retired. */
    if (gxm_live_async_on() && notification != 0 && guest_ok(notification, 8)) {
        gxm_blocking_notification_wait(load32(notification), load32(notification + 4));
    }
    return 0;
}

u32 gxm_get_notification_region(void) {
    CENSUS(CEN_GET_NOTIF_REGION); return notification_region; }

u32 gxm_create_context(u32 params, u32 context_out) {
    if (!initialized) {
        return GXM_ERROR_UNINITIALIZED;
    }
    if (context_out == 0) {
        return GXM_ERROR_INVALID_POINTER;
    }
    GxmContext* context = (GxmContext*)table_alloc(contexts, GXM_MAX_CONTEXTS,
                                                  sizeof contexts[0], object_alloc(512));
    if (context == NULL) {
        return GXM_ERROR_OUT_OF_MEMORY;
    }
    memset(context->bound_vertex_uniforms, 0xFF, sizeof context->bound_vertex_uniforms);
    memset(context->bound_fragment_uniforms, 0xFF, sizeof context->bound_fragment_uniforms);
    memset(context->bound_vertex_textures, 0xFF, sizeof context->bound_vertex_textures);
    memset(context->bound_fragment_textures, 0xFF, sizeof context->bound_fragment_textures);
    /* Reference reset state (SceGxm.cpp gxmContextStateRestore): test off, index 0, INCREMENT op. */
    context->visibility_is_increment = 1;
    if (params != 0 && guest_ok(params, 32)) {
        context->vertex_ring_buffer = load32(params + 16);
        context->vertex_ring_buffer_size = load32(params + 20);
        context->fragment_ring_buffer = load32(params + 24);
        context->fragment_ring_buffer_size = load32(params + 28);
    }
    store32(context_out, context->address);

    if (gxm_emit_active()) {
        u8 data[32];
        memset(data, 0, sizeof data);
        gxm_capture_push_typed(0, 0, 1, data, NULL, 0);
    }
    return 0;
}

u32 gxm_destroy_context(u32 context) {
    CENSUS_BARRIER(CEN_DESTROY_CTX);
    GxmContext* found = find_context(context);
    if (found != NULL) {
        found->used = 0;
    }
    return 0;
}

/* The renderer hands ranges of guest memory to Vulkan for memory-mapped render targets, and
 * `SyncSurfaceData` (which EndScene sends) flushes them back: the emulator's GXM layer therefore
 * sends a MemoryMap command with the aligned range, and a replay that never saw one has nothing to
 * flush - the first SyncSurfaceData of a frame then waits for work that will never be queued. */
/* The guest declares which guest memory the GPU may read, and the ported renderer keeps its own
 * table of those declarations (`VKState::mapped_memories`) and resolves *every* vertex stream and
 * index buffer through it. Two things follow, and both were wrong before ANOM-047:
 *
 *   - A declared range has to arrive exactly once. A duplicate declaration would put two Vulkan
 *     buffers over one address (the renderer's lookup takes the first match at or after the
 *     address, so the second is unreachable), so a range already covered is not re-emitted.
 *   - `sceGxmMapVertexUsseMemory` / `...FragmentUsseMemory` are *also* declarations: the memory they
 *     name is the vertex/fragment USSE pool, which the GPU reads as vertex data. The reference
 *     stubs them out (it only stores an offset and returns), which is only harmless when the guest
 *     happens to place the pool inside a range it already mapped - WipEout 2048 places it at
 *     0x9ef54000 + 0x100000, 0x54000 bytes *past* the end of its own second region, so every draw
 *     reading it was dropped with "Buffer at address ... is not mapped" and the geometry with it. */
#define GXM_MAX_GPU_REGIONS 64
static struct {
    u32 base;
    u32 size;
} gpu_regions[GXM_MAX_GPU_REGIONS];
static int gpu_region_count;

static int gpu_region_covered(u32 base, u32 size) {
    for (int index = 0; index < gpu_region_count; index++) {
        if (base >= gpu_regions[index].base &&
            (u64)base + size <= (u64)gpu_regions[index].base + gpu_regions[index].size) {
            return 1;
        }
    }
    return 0;
}

/* Is [base, base+size) inside a range the guest declared as GPU-visible? A vertex stream or index
 * buffer outside every declaration is one the renderer cannot resolve - it drops the draw - so the
 * question "why is this buffer not mapped" is answered by the *address*, and a draw that carries one
 * names its caller. */
static int gpu_region_covers(u32 base, u32 size) {
    for (int index = 0; index < gpu_region_count; index++) {
        if (base >= gpu_regions[index].base &&
            (u64)base + size <= (u64)gpu_regions[index].base + gpu_regions[index].size) {
            return 1;
        }
    }
    return 0;
}

/* Forget a declared range. A region the guest unmaps must leave the table, or a later map at the
 * same address is dropped as "already declared" (`gpu_region_covered`) while the renderer has
 * already erased its own mapping - and then every vertex stream in it is unresolvable. The
 * renderer's `mapped_memories` is keyed by the exact address, so removal matches on the same
 * aligned base and nothing else: a partial overlap is not a region this table holds. */
static int gpu_region_forget(u32 aligned_base) {
    for (int index = 0; index < gpu_region_count; index++) {
        if (gpu_regions[index].base != aligned_base) {
            continue;
        }
        for (int move = index + 1; move < gpu_region_count; move++) {
            gpu_regions[move - 1] = gpu_regions[move];
        }
        gpu_region_count--;
        return 1;
    }
    return 0;
}

/* Declare [base, base+size) as GPU-visible: aligned, deduplicated, and emitted as the renderer's
 * `MemoryMap` command (opcode 2, `renderer::CommandOpcode::MemoryMap`) once per range. */
static void gpu_region_declare(const char* what, u32 base, u32 size) {
    if (base == 0 || size == 0) {
        return;
    }
    const u32 aligned_base = base & ~0xFFFu;
    const u32 aligned_size = ((base + size + 0xFFFu) & ~0xFFFu) - aligned_base;
    const int covered = gpu_region_covered(aligned_base, aligned_size);
    if (ENV_FLAG("W2048_TRACE_GXM")) {
        fprintf(stderr, "gxm: %s 0x%08x +0x%x -> aligned 0x%08x +0x%x (%s)\n", what, base, size,
                aligned_base, aligned_size, covered ? "already declared" : "declared");
    }
    memlife_map(what, base, size, aligned_base, aligned_size, !covered);
    if (covered) {
        return;
    }
    if (gpu_region_count < GXM_MAX_GPU_REGIONS) {
        gpu_regions[gpu_region_count].base = aligned_base;
        gpu_regions[gpu_region_count].size = aligned_size;
        gpu_region_count++;
    } else {
        fprintf(stderr, "gxm: [CRITICAL] gpu_regions table FULL (%d/%d)! Failed to declare 0x%08x +0x%x\n",
                gpu_region_count, GXM_MAX_GPU_REGIONS, aligned_base, aligned_size);
    }
    if (gxm_emit_active()) {
        u8 data[32];
        memset(data, 0, sizeof data);
        memcpy(data + 0, &aligned_base, 4);
        memcpy(data + 4, &aligned_size, 4);
        gxm_capture_push_raw(2, 0, data);
    }
}

u32 gxm_map_memory(u32 base, u32 size, u32 attributes) {
    (void)attributes;
    if (base == 0) {
        return GXM_ERROR_INVALID_POINTER;
    }
    gpu_region_declare("map memory", base, size);
    return 0;
}

/* Declare the zones *this runtime* owns as GPU-visible. The guest declares its own pools with
 * `sceGxmMapMemory`, but it never declares the memory our allocators invented for it - the C heap at
 * 0x82000000, the printf scratch, the per-thread TLS blocks and this file's GXM object zone - and
 * from the frontend's handover to the attract race the engine draws geometry out of the heap. The
 * renderer resolves every vertex stream and index buffer through the declarations, so an undeclared
 * heap means those draws are dropped: 816 `Buffer at address 0x82E.../0x82EC... is not mapped`
 * lines in a 60 s run, and the race rendered almost nothing (ANOM-047).
 *
 * This is GUARDRAILS 16 at the allocator level: the runtime owns a zone, so the runtime declares it.
 * `gxm_live_reserve` in memory.c already does that for the renderer's *page* validation; this is the
 * same list declared to the renderer's *buffer mapping* table, which is a different table.
 *
 * Called once, from the first `sceGxmBeginScene`: by then the sink exists (the port creates the
 * renderer before the guest runs), and a declaration before that would be emitted into nothing. */
void gxm_declare_runtime_zones(void) {
    static int done;
    if (done) {
        return;
    }
    done = 1;
    gpu_region_declare("runtime heap", GUEST_HLE_HEAP_BASE, GUEST_HLE_HEAP_SIZE);
    gpu_region_declare("runtime scratch", GUEST_HLE_SCRATCH_BASE, GUEST_HLE_SCRATCH_SIZE);
    gpu_region_declare("runtime tls", GUEST_TLS_BASE, GUEST_TLS_SIZE);
    gpu_region_declare("runtime gxm objects", GUEST_GXM_OBJECT_BASE, GUEST_GXM_OBJECT_SIZE);
}

int gxm_gpu_region_covers(u32 base, u32 size) {
    return gpu_region_covers(base, size);
}

u32 gxm_unmap_memory(u32 base) {
    CENSUS(CEN_UNMAP);
    if (base == 0) {
        return GXM_ERROR_INVALID_POINTER;
    }
    const u32 aligned_base = base & ~0xFFFu;
    const int known = gpu_region_forget(aligned_base);
    memlife_unmap(base, aligned_base, known, 0);
    if (ENV_FLAG("W2048_TRACE_GXM")) {
        fprintf(stderr, "gxm: unmap memory 0x%08x -> 0x%08x (%s)\n", base, aligned_base,
                known ? "forgotten" : "not declared");
    }
    /* One unmap per map: the renderer's `unmap_memory` looks the address up in its own table and
     * reports "Could not find mapped memory to erase" when it is not there, so a range this
     * runtime never declared is not forwarded. */
    if (known && gxm_emit_active()) {
        u8 data[32];
        memset(data, 0, sizeof data);
        memcpy(data + 0, &aligned_base, 4);
        gxm_capture_push_raw(3, 0, data);
    }
    census_barriers_issued++;
    gxm_blocking_barrier();           /* after the unmap record: the memory may go away once we return */
    return 0;
}

u32 gxm_map_vertex_usse_memory(u32 base, u32 size, u32 offset_out) {
    if (base == 0 || offset_out == 0) {
        return GXM_ERROR_INVALID_POINTER;
    }
    /* The offset is the mapping's place in the USSE address space, and this runtime models USSE
     * space as guest memory, so it is the guest address of the mapping - which is also what the
     * reference answers. Storing 0 here (the old "the whole area is available" invention) told the
     * guest its pool started at 0. */
    store32(offset_out, base);
    gpu_region_declare("map vertex usse", base, size);
    return 0;
}

u32 gxm_unmap_vertex_usse_memory(u32 base) {
    CENSUS_BARRIER(CEN_UNMAP_USSE);
    (void)base;
    return 0;
}

u32 gxm_map_fragment_usse_memory(u32 base, u32 size, u32 offset_out) {
    if (base == 0 || offset_out == 0) {
        return GXM_ERROR_INVALID_POINTER;
    }
    store32(offset_out, base);          /* see `gxm_map_vertex_usse_memory` */
    gpu_region_declare("map fragment usse", base, size);
    return 0;
}

u32 gxm_unmap_fragment_usse_memory(u32 base) {
    CENSUS_BARRIER(CEN_UNMAP_USSE);
    (void)base;
    return 0;
}

/* ----------------------------------------------------------- context state */

static void emit_vertex_program(u32 vertex_program) {
    GxmPatchedVertexProgram* vp = find_patched_vertex_program(vertex_program);
    if (vp == NULL || !gxm_emit_active()) {
        return;
    }
    u8 data[32];
    memset(data, 0, sizeof data);
    u16 state = 1; /* Program */
    u8 is_frag = 0;
    memcpy(data + 0, &state, 2);
    memcpy(data + 2, &vertex_program, 4);
    memcpy(data + 6, &is_frag, 1);

    u32 attr_cnt = vp->attribute_count;
    u32 strm_cnt = vp->stream_count;
    u32 attr_sz = 8;
    u32 strm_sz = 4;
    u32 aux_sz = 24 + attr_cnt * 8 + strm_cnt * 4;
    u8 aux[24 + 32 * 8 + 16 * 4];
    memcpy(aux + 0, &attr_cnt, 4);
    memcpy(aux + 4, &strm_cnt, 4);
    memcpy(aux + 8, &attr_sz, 4);
    memcpy(aux + 12, &strm_sz, 4);
    memcpy(aux + 16, &vp->key_hash, 8);
    if (attr_cnt > 0) memcpy(aux + 24, vp->attributes, attr_cnt * 8);
    if (strm_cnt > 0) memcpy(aux + 24 + attr_cnt * 8, vp->streams, strm_cnt * 4);

    gxm_capture_range(vertex_program, 64, 2);
    u32 gxp_sz = load32(vp->gxp_address + 8);
    if (gxp_sz == 0 || gxp_sz > 0x100000) gxp_sz = 4096;
    gxm_capture_range(vp->gxp_address, gxp_sz, 1);

    gxm_capture_push_typed(9, 0, 6, data, aux, aux_sz);
}

/* `sceGxmSetVertexProgram(context, NULL)` and its fragment twin.
 *
 * NULL *clears* the program, and the draw that follows it paints nothing: the SDK allows the NULL
 * set so that programs can be destroyed and says the context "will return an error if the user
 * attempts a draw call with a NULL vertex program" (gxm/context.h), and the reference returns
 * before touching the renderer (`gxmDrawElementGeneral`). This engine relies on exactly that to
 * skip a part it has no material for: `0x8127ebde` (the ship pass) is
 *
 *     sceGxmSetPrecomputedVertexState(context, NULL);
 *     sceGxmSetPrecomputedFragmentState(context, NULL);
 *     if (part->program_holder == NULL) sceGxmSetVertexProgram(context, NULL);
 *     else { sceGxmSetVertexProgram(context, part->vertex_program); ...reserve the UBO... }
 *     ... set the stream, cull mode, depth state ...
 *     if (part->fragment_holder == NULL) sceGxmSetFragmentProgram(context, NULL);
 *     else { sceGxmSetFragmentProgram(context, part->fragment_program); ... }
 *     sceGxmDraw(context, ...);
 *
 * so a NULL set here is "this part has no shader", not "keep the last one". The reference keeps
 * the previous program instead (both setters return early on a NULL argument), which paints the
 * part with the *previous* part's shader and vertex layout - the ship preview's dark stretched
 * triangles over the silhouette were eleven such parts, each read with a stride its buffer does
 * not have (28-byte records drawn as 40) (ANOM-046). */
u32 gxm_set_vertex_program(u32 context, u32 vertex_program) {
    GxmContext* found = find_context(context);
    trace_program_object("set vertex program", vertex_program);
    if (found != NULL) {
        found->vertex_program = vertex_program;
        /* The precomputed state is *not* cleared here: the SDK says it persists on the context
         * until a different state or NULL is set. */
        emit_vertex_program(vertex_program);
        if (vertex_program != 0) {
            found->emitted_vertex_program = vertex_program;
        }
    }
    return 0;
}

static void emit_fragment_program(u32 fragment_program) {
    GxmPatchedFragmentProgram* fp = find_patched_fragment_program(fragment_program);
    if (fp == NULL || !gxm_emit_active()) {
        return;
    }
    u8 data[32];
    memset(data, 0, sizeof data);
    u16 state = 1; /* Program */
    u8 is_frag = 1;
    memcpy(data + 0, &state, 2);
    memcpy(data + 2, &fragment_program, 4);
    memcpy(data + 6, &is_frag, 1);

    u8 aux[36];
    u32 state_pres = 1;
    memcpy(aux + 0, &state_pres, 4);
    memcpy(aux + 4, fp->blend_state, 32);

    gxm_capture_range(fragment_program, 64, 2);
    u32 gxp_sz = load32(fp->gxp_address + 8);
    if (gxp_sz == 0 || gxp_sz > 0x100000) gxp_sz = 4096;
    gxm_capture_range(fp->gxp_address, gxp_sz, 1);

    gxm_capture_push_typed(9, 0, 7, data, aux, 36);
}

u32 gxm_set_fragment_program(u32 context, u32 fragment_program) {
    GxmContext* found = find_context(context);
    trace_program_object("set fragment program", fragment_program);
    /* NULL clears: see `gxm_set_vertex_program`. */
    if (found != NULL) {
        found->fragment_program = fragment_program;
        emit_fragment_program(fragment_program);
        if (fragment_program != 0) {
            found->emitted_fragment_program = fragment_program;
        }
    }
    return 0;
}

u32 gxm_reserve_vertex_default_uniform_buffer(u32 context, u32 out) {
    GxmContext* found = find_context(context);
    if (found == NULL || out == 0) {
        return GXM_ERROR_INVALID_POINTER;
    }
    GxmPatchedVertexProgram* vp = find_patched_vertex_program(found->vertex_program);
    u32 size = 0;
    if (vp != NULL) {
        size = gxm_program_get_default_uniform_buffer_size(vp->gxp_address);
    }
    /* A program with no default uniform block gets no buffer and no reservation, which is what
     * the reference implementation does (SceGxm.cpp's sceGxmReserveVertexDefaultUniformBuffer
     * returns null and leaves the "reserved" flag clear): a draw then carries no block 0 rather
     * than a bogus 4096-byte one. */
    if (size == 0) {
        store32(out, 0);
        if (trace_ubo_enabled()) {
            fprintf(stderr, "ubo-trace: reserve-vert ctx=0x%08x gxp=0x%08x size=%u used=0x%08x -> 0x00000000\n",
                    context, vp != NULL ? vp->gxp_address : 0, size, found->vertex_ring_buffer_used);
        }
        return 0;
    }
    if (found->vertex_ring_buffer != 0 && found->vertex_ring_buffer_size != 0) {
        found->vertex_ring_buffer_used = (found->vertex_ring_buffer_used + 3) & ~3u;
        CENSUS(CEN_RESERVE_VERT);
        if (found->vertex_ring_buffer_used + size > found->vertex_ring_buffer_size) {
            CENSUS(CEN_WRAP_VERT);
            found->vertex_ring_buffer_used = 0;
        }
        found->vertex_default_uniform = found->vertex_ring_buffer + found->vertex_ring_buffer_used;
        found->was_vert_default_uniform_reserved = 1;
    } else {
        if (found->vertex_default_uniform == 0) {
            found->vertex_default_uniform = object_alloc(4096);
        }
        found->was_vert_default_uniform_reserved = 1;
    }
    found->vertex_uniforms[0] = found->vertex_default_uniform;
    found->vert_uniforms_dirty |= (1u << 0);
    store32(out, found->vertex_default_uniform);
    if (trace_ubo_enabled()) {
        fprintf(stderr, "ubo-trace: reserve-vert ctx=0x%08x gxp=0x%08x size=%u used=0x%08x -> 0x%08x\n",
                context, vp != NULL ? vp->gxp_address : 0, size, found->vertex_ring_buffer_used, found->vertex_default_uniform);
    }
    return 0;
}

u32 gxm_reserve_fragment_default_uniform_buffer(u32 context, u32 out) {
    GxmContext* found = find_context(context);
    if (found == NULL || out == 0) {
        return GXM_ERROR_INVALID_POINTER;
    }
    GxmPatchedFragmentProgram* fp = find_patched_fragment_program(found->fragment_program);
    u32 size = 0;
    if (fp != NULL) {
        size = gxm_program_get_default_uniform_buffer_size(fp->gxp_address);
    }
    if (size == 0) {
        store32(out, 0);
        if (trace_ubo_enabled()) {
            fprintf(stderr, "ubo-trace: reserve-frag ctx=0x%08x gxp=0x%08x size=%u used=0x%08x -> 0x00000000\n",
                    context, fp != NULL ? fp->gxp_address : 0, size, found->fragment_ring_buffer_used);
        }
        return 0;
    }
    if (found->fragment_ring_buffer != 0 && found->fragment_ring_buffer_size != 0) {
        found->fragment_ring_buffer_used = (found->fragment_ring_buffer_used + 3) & ~3u;
        CENSUS(CEN_RESERVE_FRAG);
        if (found->fragment_ring_buffer_used + size > found->fragment_ring_buffer_size) {
            CENSUS(CEN_WRAP_FRAG);
            found->fragment_ring_buffer_used = 0;
        }
        found->fragment_default_uniform = found->fragment_ring_buffer + found->fragment_ring_buffer_used;
        found->was_frag_default_uniform_reserved = 1;
    } else {
        if (found->fragment_default_uniform == 0) {
            found->fragment_default_uniform = object_alloc(4096);
        }
        found->was_frag_default_uniform_reserved = 1;
    }
    found->fragment_uniforms[0] = found->fragment_default_uniform;
    found->frag_uniforms_dirty |= (1u << 0);
    store32(out, found->fragment_default_uniform);
    if (trace_ubo_enabled()) {
        fprintf(stderr, "ubo-trace: reserve-frag ctx=0x%08x gxp=0x%08x size=%u used=0x%08x -> 0x%08x\n",
                context, fp != NULL ? fp->gxp_address : 0, size, found->fragment_ring_buffer_used, found->fragment_default_uniform);
    }
    return 0;
}

u32 gxm_set_vertex_default_uniform_buffer(u32 context, u32 buffer) {
    if (trace_ubo_enabled()) {
        fprintf(stderr, "ubo-trace: set-vert-default ctx=0x%08x buffer=0x%08x\n", context, buffer);
    }
    GxmContext* found = find_context(context);
    if (found != NULL) {
        found->vertex_default_uniform = buffer;
        found->vertex_uniforms[0] = buffer;
        found->vert_uniforms_dirty |= (1u << 0);
    }
    return 0;
}

u32 gxm_set_fragment_default_uniform_buffer(u32 context, u32 buffer) {
    if (trace_ubo_enabled()) {
        fprintf(stderr, "ubo-trace: set-frag-default ctx=0x%08x buffer=0x%08x\n", context, buffer);
    }
    GxmContext* found = find_context(context);
    if (found != NULL) {
        found->fragment_default_uniform = buffer;
        found->fragment_uniforms[0] = buffer;
        found->frag_uniforms_dirty |= (1u << 0);
    }
    return 0;
}

u32 gxm_set_vertex_stream(u32 context, u32 index, u32 data) {
    GxmContext* found = find_context(context);
    if (found == NULL || index >= GXM_STREAMS) {
        return found == NULL ? GXM_ERROR_INVALID_POINTER : GXM_ERROR_INVALID_VALUE;
    }
    found->streams[index] = data;
    /* `W2048_TRACE_GXM=1`: a stream address the engine never declared with `sceGxmMapMemory` is
     * outside every range the renderer maps, and its draw is dropped with "not mapped". Printing
     * the address here says whether the engine is addressing its GPU pool (0x92../0x98..) or
     * somewhere else entirely (ANOM-047). */
    if (ENV_FLAG("W2048_TRACE_GXM")) {
        fprintf(stderr, "gxm: set vertex stream %u = 0x%08x\n", index, data);
    }
    return 0;
}

/* A bound texture is read straight out of guest memory by the renderer, which trusts what it finds:
 * a `SceGxmTexture` whose size fields are all-ones is 32768x16384, and the swizzled-to-linear
 * conversion then copies 512 MB out of a 4 GiB region that ends much sooner - the fault lands at
 * exactly guest 0x100000000 (ANOM-045).
 *
 * The decode below is `gxm::get_width`/`get_height` (`Vita3K/vita3k/gxm/src/textures.cpp:26`) written
 * out, not re-derived: only `SCE_GXM_TEXTURE_SWIZZLED` (type 0) and `SCE_GXM_TEXTURE_CUBE` (type 2)
 * carry `1 << base2` sizes, every other type carries `size - 1`. The first version of this check
 * assumed the tiled and linear-strided forms did too and reported a legitimate 2048x32768
 * `LINEAR_STRIDED` texture as the defect - the consumer's own accessor is the authority. */
/* Returns 1 when the texture must not be handed to the renderer. */
static int check_bound_texture(const char* stage, u32 index, u32 address) {
    static u32 reported[16];
    static int reported_count = 0;    if (address == 0) {
        return 0;
    }
    for (int seen = 0; seen < reported_count; seen++) {
        if (reported[seen] == address) {
            return 1;
        }
    }
    if (!guest_ok(address, sizeof(SceGxmTextureGuest))) {
        if (reported_count < 16) reported[reported_count++] = address;
        fprintf(stderr, "gxm: %s unit %u binds texture 0x%08x, which is not guest memory\n", stage,
                index, address);
        return 1;
    }
    const SceGxmTextureGuest* t = (const SceGxmTextureGuest*)(memory + address);
    const u32 type = t->type;
    {
        /* The runtime wrote this descriptor in `init_texture_guest`, so the game's declaration is
         * known: a bound `type`, width, height or format that differs from it means the address we
         * were handed is not the object we created (recycled memory, or a caller passing something
         * else). Reported once per address with both records, because "the field decodes to
         * something odd" and "this is not that texture" want different investigations. */
        GxmTexture* const entry = find_texture(address);
        if (entry != NULL) {
            const u32 declared_type = entry->type >> 29;
            const int declared_base2 = (declared_type == 0 || declared_type == 2);
            const u32 declared_width = entry->width;
            const u32 declared_height = entry->height;
            const u32 bound_base2 = (type == 0 || type == 2);
            const u32 bound_width = bound_base2 ? (1u << ((t->width_base2) & 0xF)) : (t->width + 1u);
            const u32 bound_height = bound_base2 ? (1u << ((t->height_base2) & 0xF)) : (t->height + 1u);
            const u32 declared_format = ((entry->format & 0x1Fu) << 24) |
                                        ((entry->format >> 31) << 31) |
                                        (((entry->format >> 12) & 7u) << 12);
            const u32 bound_format = ((t->base_format & 0x1Fu) << 24) | ((t->format0 & 1u) << 31) |
                                     ((t->swizzle_format & 7u) << 12);
            if (type != declared_type || bound_width != declared_width ||
                bound_height != declared_height || bound_format != declared_format) {
                static u32 mismatched[64];
                static int mismatched_count = 0;
                int seen = 0;
                for (; seen < mismatched_count; seen++) {
                    if (mismatched[seen] == address) break;
                }
                if (seen == mismatched_count && mismatched_count < 64) {
                    mismatched[mismatched_count++] = address;
                    fprintf(stderr,
                            "gxm: %s unit %u texture 0x%08x does not match its declaration: "
                            "bound type %u %ux%u 0x%08x, declared type %u %ux%u 0x%08x%s\n",
                            stage, index, address, type, bound_width, bound_height, bound_format,
                            declared_type, declared_width, declared_height, declared_format,
                            declared_base2 ? " (declared uses base-2 size fields)" : "");
                }
            }
        }
    }
    const int base2 = (type == 0 /* SWIZZLED */ || type == 2 /* CUBE */);
    const u32 width = base2 ? (1u << t->width_base2) : (t->width + 1u);
    const u32 height = base2 ? (1u << t->height_base2) : (t->height + 1u);
    const u64 texels = (u64)width * (u64)height;
    if (t->base_format == 0x10 /* YUV420P2 */) {
        static int yuv_trace_enabled = -1;
        if (yuv_trace_enabled < 0) {
            const char* const env = getenv("W2048_TRACE_VIDEO");
            yuv_trace_enabled = (env != NULL && *env != '\0' && env[0] != '0') ? 1 : 0;
        }
        if (yuv_trace_enabled) {
            static int yuv_bind_count = 0;
            if (yuv_bind_count++ < 20) {
                const u32 data_addr = t->data_addr << 2;
                const uint8_t* p = (const uint8_t*)(memory + data_addr);
                uint32_t min_y = 255, max_y = 0;
                uint64_t sum_y = 0;
                for (u32 i = 0; i < width * height; i++) {
                    uint8_t y = p[i];
                    if (y < min_y) min_y = y;
                    if (y > max_y) max_y = y;
                    sum_y += y;
                }
                uint32_t min_uv = 255, max_uv = 0;
                for (u32 i = width * height; i < width * height * 3 / 2; i++) {
                    uint8_t uv = p[i];
                    if (uv < min_uv) min_uv = uv;
                    if (uv > max_uv) max_uv = uv;
                }
                fprintf(stderr, "gxm: YUV bind #%d: tex 0x%08x data_addr 0x%08x (%ux%u): Y min %u max %u avg %u, UV min %u max %u\n",
                        yuv_bind_count, address, data_addr, width, height, min_y, max_y, (unsigned)(sum_y / (width * height)), min_uv, max_uv);
            }
        }
    }
    /* The console has 512 MB of RAM in total, so 16M texels or more cannot be one the game meant:
     * at the smallest base format that is already 16 MB, and the crash case is 1 GB. This is the
     * only test - a texture with no `TextureInit` call behind it is *normal* here, because the
     * renderer creates its own background textures for colour surfaces through its allocator and
     * writes the `SceGxmTexture` itself (addresses in the 0x88ffxxxx range are those). */
    if (texels < (16ull * 1024 * 1024)) {
        return 0;
    }
    if (reported_count < 16) reported[reported_count++] = address;
    const u32 words[4] = {((const u32*)(memory + address))[0], ((const u32*)(memory + address))[1],
                          ((const u32*)(memory + address))[2], ((const u32*)(memory + address))[3]};
    fprintf(stderr,
            "gxm: %s unit %u binds texture 0x%08x of %ux%u (%llu texels), type %u, %s: "
            "words %08x %08x %08x %08x - not bound (ANOM-045)\n",
            stage, index, address, width, height, (unsigned long long)texels, type,
            find_texture(address) != NULL ? "created by a TextureInit call"
                                           : "written by the renderer itself",
            words[0], words[1], words[2], words[3]);
    return 1;
}

/* The same sanity test as `check_bound_texture`, applied where the record is *produced*: the bytes
 * tested here are the ones the renderer will decode. They used to be read out of guest memory at
 * draw time, but the guest builds these records in stack frames that have returned by then
 * (GUARDRAILS 67), so the caller passes the snapshot taken at bind time.
 *
 * The bound in it is the SDK's (`gxm/texture.h` documents every `sceGxmTextureInit*` width and
 * height as 1..4096), and the decode is `gxm::get_width`/`get_height` written out - base-2 sizes for
 * `SWIZZLED` (0) and `CUBE` (2) only, `size - 1` for every other type. */
static int texture_plausible(const char* stage, u32 index, u32 address, const u8* bytes) {
    SceGxmTextureGuest t;
    memcpy(&t, bytes, sizeof t);
    const int base2 = (t.type == 0 || t.type == 2);
    const u32 width = base2 ? (1u << (t.width_base2 & 0xFu)) : (t.width + 1u);
    const u32 height = base2 ? (1u << (t.height_base2 & 0xFu)) : (t.height + 1u);
    if (width >= 1 && width <= 4096 && height >= 1 && height <= 4096) {
        return 1;
    }
    static u32 reported[16];
    static int reported_count = 0;
    for (int seen = 0; seen < reported_count; seen++) {
        if (reported[seen] == address) {
            return 0;
        }
    }
    if (reported_count < 16) reported[reported_count++] = address;
    u32 words[4];
    memcpy(words, bytes, sizeof words);
    fprintf(stderr,
            "gxm: %s unit %u reads texture 0x%08x for a draw: %ux%u, type %u, base format %u "
            "(words %08x %08x %08x %08x) - not a texture, so the record is not emitted "
            "(ANOM-045)\n",
            stage, index, address, width, height, t.type, t.base_format, words[0], words[1],
            words[2], words[3]);
    return 0;
}

/* Whether the 16-byte `SceGxmTexture` at `address` describes something the renderer can sample:
 * sizes inside the SDK's 1..4096, and a data pointer that is a guest address at all. This is the
 * test used to decide whether a slot in a `SetAllTextures` array was written by the guest or is
 * uninitialized stack bytes (`FUN_813f10c4` writes only the units its material uses). */
static int texture_descriptor_ok(u32 address) {
    if (address == 0 || !guest_ok(address, 16)) {
        return 0;
    }
    const SceGxmTextureGuest* t = (const SceGxmTextureGuest*)(memory + address);
    const int base2 = (t->type == 0 || t->type == 2);
    const u32 width = base2 ? (1u << (t->width_base2 & 0xFu)) : (t->width + 1u);
    const u32 height = base2 ? (1u << (t->height_base2 & 0xFu)) : (t->height + 1u);
    const u32 data = load32(address + 8) & ~3u;
    if (width < 1 || width > 4096 || height < 1 || height > 4096) {
        return 0;
    }
    /* The guest's own RAM starts at 0x81000000; anything below that is not a pointer this runtime
     * allocated or mapped. A stack-garbage descriptor's data word is usually 0 or a small integer. */
    if (data < 0x81000000u || (u64)data + 16 > GUEST_MEMORY_SIZE) {
        return 0;
    }
    return 1;
}

/* The texture units a program's GXP declares as samplers: `resource_index` of every parameter whose
 * category is `SCE_GXM_PARAMETER_CATEGORY_SAMPLER` (2), which is how the reference builds
 * `textures_used` (`gxp::get_textures_used`). Returns 0 when the container is not readable or names
 * no sampler, and the caller then falls back to the descriptor test alone. */
static u32 program_texture_mask(u32 program_object) {
    u32 mask = 0;
    const GxmPatchedFragmentProgram* fp = find_patched_fragment_program(program_object);
    if (fp == NULL || fp->gxp_address == 0 || !guest_ok(fp->gxp_address, 4)) {
        return 0;
    }
    const u32 program = fp->gxp_address;
    if (gxp_magic(program) != 0x00505847u) {
        return 0;
    }
    const u32 table = gxp_parameter_table(program);
    const u32 count = gxp_parameter_count(program);
    for (u32 index = 0; index < count && index < GXP_PARAMETER_MAX; index++) {
        const u32 record = table + index * GXP_PARAMETER_SIZE;
        const u32 bits = load32(record + 4);
        const u32 category = bits & 0xFu;
        if (category != 2 /* sampler */) {
            continue;
        }
        const u32 unit = load32(record + 12);
        if (unit < GXM_TEXTURE_UNITS) {
            mask |= (1u << unit);
        }
    }
    return mask;
}

u32 gxm_set_vertex_texture(u32 context, u32 index, u32 texture) {
    GxmContext* found = find_context(context);
    if (found == NULL || index >= GXM_TEXTURE_UNITS) {
        return found == NULL ? GXM_ERROR_INVALID_POINTER : GXM_ERROR_INVALID_VALUE;
    }
    /* A refused texture leaves the unit unbound rather than handing the renderer an object whose
     * swizzle loop walks 512 MB off the end of the guest region (the fault that killed the run and
     * the editor with it). The defect is named in the log, so nothing is hidden. */
    const int refuse = check_bound_texture("vertex", index, texture);
    found->vertex_textures[index] = refuse ? 0 : texture;
    if (!refuse && texture != 0 && guest_ok(texture, 16)) {
        memcpy(found->vertex_texture_data[index], memory + texture, 16);
    } else {
        memset(found->vertex_texture_data[index], 0, 16);
    }
    found->vert_textures_dirty |= (1u << index);
    return 0;
}

u32 gxm_set_fragment_texture(u32 context, u32 index, u32 texture) {
    GxmContext* found = find_context(context);
    if (found == NULL || index >= GXM_TEXTURE_UNITS) {
        return found == NULL ? GXM_ERROR_INVALID_POINTER : GXM_ERROR_INVALID_VALUE;
    }
    const int refuse = check_bound_texture("fragment", index, texture);
    found->fragment_textures[index] = refuse ? 0 : texture;
    if (!refuse && texture != 0 && guest_ok(texture, 16)) {
        memcpy(found->fragment_texture_data[index], memory + texture, 16);
    } else {
        memset(found->fragment_texture_data[index], 0, 16);
    }
    found->frag_textures_dirty |= (1u << index);
    return 0;
}

u32 gxm_set_vertex_uniform_buffer(u32 context, u32 index, u32 data) {
    if (trace_ubo_enabled()) {
        fprintf(stderr, "ubo-trace: set-vert-ub ctx=0x%08x index=%u data=0x%08x\n", context, index, data);
    }
    GxmContext* found = find_context(context);
    if (found == NULL || index + 1 >= GXM_UNIFORM_BUFFERS) {
        return found == NULL ? GXM_ERROR_INVALID_POINTER : GXM_ERROR_INVALID_VALUE;
    }
    found->vertex_uniforms[index + 1] = data;
    found->vert_uniforms_dirty |= (1u << (index + 1));
    return 0;
}

u32 gxm_set_fragment_uniform_buffer(u32 context, u32 index, u32 data) {
    if (trace_ubo_enabled()) {
        fprintf(stderr, "ubo-trace: set-frag-ub ctx=0x%08x index=%u data=0x%08x\n", context, index, data);
    }
    GxmContext* found = find_context(context);
    if (found == NULL || index + 1 >= GXM_UNIFORM_BUFFERS) {
        return found == NULL ? GXM_ERROR_INVALID_POINTER : GXM_ERROR_INVALID_VALUE;
    }
    found->fragment_uniforms[index + 1] = data;
    found->frag_uniforms_dirty |= (1u << (index + 1));
    return 0;
}

/* `sceGxmSetViewport(context, float xOffset, float xScale, float yOffset, float yScale,
 * float zOffset, float zScale)` - the arguments arrive as raw register bits and are in
 * offset/scale form already, x and y interleaved. The renderer wants them grouped
 * (offset.xyz then scale.xyz), which is the order the emulator's `set_viewport_real` pushes.
 * This used to record them as if they were x, y, w, h, near, far and re-emit them in that order,
 * so every slot held a different number than the renderer expected. */
u32 gxm_set_viewport(u32 context, u32 x_offset, u32 x_scale, u32 y_offset, u32 y_scale,
                     u32 z_offset, u32 z_scale) {
    GxmContext* found = find_context(context);
    if (found == NULL) {
        return GXM_ERROR_INVALID_POINTER;
    }
    found->viewport[0] = x_offset;
    found->viewport[1] = x_scale;
    found->viewport[2] = y_offset;
    found->viewport[3] = y_scale;
    found->viewport[4] = z_offset;
    found->viewport[5] = z_scale;

    if (gxm_emit_active()) {
        u8 data[32];
        memset(data, 0, sizeof data);
        u16 state = 2; /* Viewport */
        u8 flat = 0;
        memcpy(data + 0, &state, 2);
        memcpy(data + 2, &flat, 1);
        memcpy(data + 3, &x_offset, 4);
        memcpy(data + 7, &y_offset, 4);
        memcpy(data + 11, &z_offset, 4);
        memcpy(data + 15, &x_scale, 4);
        memcpy(data + 19, &y_scale, 4);
        memcpy(data + 23, &z_scale, 4);
        gxm_capture_push_raw(9, 0, data);
    }
    return 0;
}

u32 gxm_set_region_clip(u32 context, u32 mode, u32 x_min, u32 y_min, u32 x_max, u32 y_max) {
    GxmContext* found = find_context(context);
    if (found == NULL) {
        return GXM_ERROR_INVALID_POINTER;
    }
    found->region_clip[0] = mode;
    found->region_clip[1] = x_min;
    found->region_clip[2] = y_min;
    found->region_clip[3] = x_max;
    found->region_clip[4] = y_max;

    if (gxm_emit_active()) {
        u8 data[32];
        memset(data, 0, sizeof data);
        u16 state = 0; /* RegionClip */
        memcpy(data + 0, &state, 2);
        memcpy(data + 2, &mode, 4);
        memcpy(data + 6, &x_min, 4);
        memcpy(data + 10, &x_max, 4);
        memcpy(data + 14, &y_min, 4);
        memcpy(data + 18, &y_max, 4);
        gxm_capture_push_raw(9, 0, data);
    }
    return 0;
}

#define SCE_GXM_GPU_CORE_COUNT 4
/* 16 bytes, as the SDK (gxm/defs.h) and Vita3K (gxm/include/gxm/types.h:41) say. It was 0x400 until
 * ANOM-078: the game's per-core visibility buffers are 16-aligned, so every call failed. */
#define SCE_GXM_VISIBILITY_ALIGNMENT 16u

u32 gxm_set_visibility_buffer(u32 context, u32 buffer, u32 stride) {
    (void)context;
    if (stride == 0) {
        return GXM_ERROR_INVALID_VALUE;
    }
    if ((buffer & (SCE_GXM_VISIBILITY_ALIGNMENT - 1u)) != 0) {
        return GXM_ERROR_INVALID_ALIGNMENT;
    }
    /* The buffer holds one mask per GPU core and the hardware writes it as the visibility test
     * runs; before anything has been tested it reads "every sample visible". The reference
     * implementation fills it with 0xFF when the renderer is not mapping memory. Without a renderer
     * that writes results (headless, capture, replay) the guest reads these bytes itself, so leaving
     * them at whatever was in guest memory makes a conditional draw see "nothing visible" and skip
     * geometry. That is the kind of gap a 3D scene hits and a 2D screen never does. */
    const u32 bytes = SCE_GXM_GPU_CORE_COUNT * stride;
    /* Split as in the reference (SceGxm.cpp sceGxmSetVisibilityBuffer): when the live renderer runs the
     * queries it writes the counts into this memory itself, and a fill at every set would race its
     * write-back (the sun flare flickered, ANOM-090); then the buffer is handed over untouched. */
    if (!gxm_live_visibility_results() && guest_ok(buffer, bytes)) {
        memset(memory + buffer, 0xFF, bytes);
    }
    if (gxm_emit_active()) {
        u8 data[32];
        memset(data, 0, sizeof data);
        u16 state = 16; /* VisibilityBuffer */
        memcpy(data + 0, &state, 2);
        memcpy(data + 2, &buffer, 4);
        memcpy(data + 6, &stride, 4);
        gxm_capture_push_raw(9, 0, data);
    }
    return 0;
}

u32 gxm_set_yuv_profile(u32 context, u32 profile) {
    (void)context;
    (void)profile;
    return 0;
}

/* -------------------------------------------------------------- render target */

static u32 render_target_mem_size(u32 width, u32 height, u32 scenes, u32 multisample) {
    /* What a real target of this size needs, rounded up generously: the game allocates exactly
     * this much and hands it back to sceGxmCreateRenderTarget. */
    u32 samples = 1;
    if (multisample == 1 || multisample == 2) {
        samples = 2;
    } else if (multisample >= 3) {
        samples = 4;
    }
    const u32 tiles = ((width + 31) / 32) * ((height + 31) / 32);
    u32 size = tiles * 0x100 * samples * (scenes != 0 ? scenes : 1);
    size += 0x4000;                       /* the target's own control structures */
    return (size + 0xFFFu) & ~0xFFFu;
}

/* `sceGxmGetRenderTargetMemSize(const SceGxmRenderTargetParams*, unsigned int*)` - the size goes
 * through the out pointer and the call returns 0. It used to return the size in r0 and never write
 * the pointer, which reads as an error status to the caller. */
u32 gxm_get_render_target_mem_size(u32 params, u32 out) {
    if (out == 0) {
        return GXM_ERROR_INVALID_POINTER;
    }
    const u32 width = load32(params + 4) & 0xFFFFu;
    const u32 height = (load32(params + 4) >> 16) & 0xFFFFu;
    const u32 scenes = load32(params + 8) & 0xFFFFu;
    const u32 multisample = (load32(params + 8) >> 16) & 0xFFFFu;
    store32(out, render_target_mem_size(width, height, scenes, multisample));
    return 0;
}

/* `sceGxmCreateRenderTarget(const SceGxmRenderTargetParams*, SceGxmRenderTarget**)` - two
 * arguments. This used to take a third, invented one for the driver's memory block, and wrote the
 * target address through it: that is a write to whatever the caller happened to keep in r2, and in
 * the game it landed on the stack slot holding the next call's parameter block, which then came
 * back zeroed (960x544 became 0x0 and the renderer was asked for a zero-sized target). */
u32 gxm_create_render_target(u32 params, u32 render_target_out) {
    if (render_target_out == 0) {
        return GXM_ERROR_INVALID_POINTER;
    }
    GxmRenderTarget* target = (GxmRenderTarget*)table_alloc(render_targets,
                                                            GXM_MAX_RENDER_TARGETS,
                                                            sizeof render_targets[0],
                                                            object_alloc(64));
    if (target == NULL) {
        fprintf(stderr, "gxm: [CRITICAL] render_targets table FULL (%d)! gxm_create_render_target failed\n",
                GXM_MAX_RENDER_TARGETS);
        return GXM_ERROR_OUT_OF_MEMORY;
    }
    target->target_id = next_target_id++;
    target->capture_id = 0xFFFFFFFFu;
    target->width = load32(params + 4) & 0xFFFFu;
    target->height = (load32(params + 4) >> 16) & 0xFFFFu;
    target->scenes_per_frame = load32(params + 8) & 0xFFFFu;
    target->multisample = (load32(params + 8) >> 16) & 0xFFFFu;
    target->mem_size = render_target_mem_size(target->width, target->height,
                                             target->scenes_per_frame, target->multisample);
    store32(render_target_out, target->address);
    if (ENV_FLAG("W2048_TRACE_GXM")) {
        fprintf(stderr, "gxm: create render target: params=0x%08x w=%u h=%u scenes=%u ms=%u\n",
                params, target->width, target->height, target->scenes_per_frame, target->multisample);
    }

    if (gxm_emit_active()) {
        target->capture_id = capture_next_target_id++;
        u8 data[32];
        memset(data, 0, sizeof data);
        uint64_t params_val = params;
        memcpy(data + 8, &params_val, 8);

        u8 aux[24];
        u32 psize = 20;
        memcpy(aux, &psize, 4);
        if (params != 0 && guest_ok(params, 20)) {
            memcpy(aux + 4, memory + params, 20);
        } else {
            memset(aux + 4, 0, 20);
        }
        gxm_capture_push_typed(1, 0, 2, data, aux, 24);
    }
    return 0;
}

u32 gxm_destroy_render_target(u32 render_target) {
    CENSUS_BARRIER(CEN_DESTROY_RT);
    GxmRenderTarget* found = find_render_target(render_target);
    if (found != NULL) {
        found->used = 0;
    }
    return 0;
}

u32 gxm_render_target_get_driver_mem_block(u32 render_target, u32 out) {
    if (out != 0) {
        store32(out, 0x00000001u);
    }
    (void)render_target;
    return 0;
}

/* ---------------------------------------------------------------- surfaces */

u32 gxm_color_surface_init(u32 surface, u32 format, u32 type, u32 scale_mode,
                           u32 output_register_size, u32 width, u32 height, u32 stride,
                           u32 data) {
    if (surface == 0 || data == 0) {
        return GXM_ERROR_INVALID_POINTER;
    }
    if (width == 0 || width > 4096 || height == 0 || height > 4096) {
        return GXM_ERROR_INVALID_VALUE;
    }
    if ((stride & 1) != 0 || stride < width) {
        return GXM_ERROR_INVALID_VALUE;
    }
    GxmSurface* entry = find_surface(surface);
    if (entry == NULL) {
        entry = (GxmSurface*)table_alloc(surfaces, GXM_MAX_SURFACES, sizeof surfaces[0], surface);
    }
    if (entry == NULL) {
        fprintf(stderr, "gxm: [CRITICAL] surfaces table FULL (%d)! gxm_color_surface_init failed for 0x%08x\n",
                GXM_MAX_SURFACES, surface);
        return GXM_ERROR_OUT_OF_MEMORY;
    }
    entry->kind = 0;
    entry->format = format;
    entry->type = type;
    entry->scale_mode = scale_mode;
    entry->output_register_size = output_register_size;
    entry->width = width;
    entry->height = height;
    entry->stride = stride;
    entry->data = data;
    pack_color_surface_guest(surface, format, type, scale_mode, output_register_size, width, height, stride, data);
    /* `W2048_TRACE_SURFACES=1`: which guest buffer each colour surface names. A frame that presents
     * a buffer the game never drew into looks exactly like a correct frame of nothing (ANOM-016),
     * and the surface is the only place the buffer address appears. */
    {
        static int trace_surfaces = -1;
        if (trace_surfaces < 0) {
            trace_surfaces = getenv("W2048_TRACE_SURFACES") != NULL;
        }
        if (trace_surfaces) {
            fprintf(stderr, "gxm: colour surface 0x%08x data=0x%08x format=0x%08x %ux%u stride=%u\n",
                    surface, data, format, width, height, stride);
        }
    }
    return 0;
}

u32 gxm_color_surface_init_disabled(u32 surface) {
    GxmSurface* entry = find_surface(surface);
    if (entry == NULL) {
        entry = (GxmSurface*)table_alloc(surfaces, GXM_MAX_SURFACES, sizeof surfaces[0], surface);
    }
    if (entry != NULL) {
        entry->kind = 0;
        entry->data = 0;
    } else {
        fprintf(stderr, "gxm: [CRITICAL] surfaces table FULL (%d)! gxm_color_surface_init_disabled failed for 0x%08x\n",
                GXM_MAX_SURFACES, surface);
    }
    if (guest_ok(surface, 48)) {
        memset(memory + surface, 0, 48);
    }
    return 0;
}

/* Verify mode: 1 when `address` is inside a colour or depth/stencil buffer the game declared. A texture that names one is a
 * render target sampled by the GPU; the renderer reads its own image, not guest memory, so a "late read" check does not apply. */
static int verify_is_surface_data(u32 address) {
    for (int index = 0; index < GXM_MAX_SURFACES; index++) {
        const GxmSurface* entry = &surfaces[index];
        if (entry->used && entry->data != 0 && address >= entry->data
            && address < entry->data + entry->stride * entry->height * 4u) {
            return 1;
        }
    }
    return 0;
}

u32 gxm_color_surface_get_data(u32 surface) {
    const GxmSurface* entry = find_surface(surface);
    return entry != NULL ? entry->data : 0;
}

u32 gxm_color_surface_get_format(u32 surface) {
    const GxmSurface* entry = find_surface(surface);
    return entry != NULL ? entry->format : 0;
}

u32 gxm_color_surface_get_type(u32 surface) {
    const GxmSurface* entry = find_surface(surface);
    return entry != NULL ? entry->type : 0;
}

u32 gxm_color_surface_get_scale_mode(u32 surface) {
    const GxmSurface* entry = find_surface(surface);
    return entry != NULL ? entry->scale_mode : 0;
}

u32 gxm_color_surface_get_stride_in_pixels(u32 surface) {
    const GxmSurface* entry = find_surface(surface);
    return entry != NULL ? entry->stride : 0;
}

u32 gxm_color_surface_set_data(u32 surface, u32 data) {
    GxmSurface* entry = find_surface(surface);
    if (entry == NULL) {
        return GXM_ERROR_INVALID_POINTER;
    }
    entry->data = data;
    pack_color_surface_guest(surface, entry->format, entry->type, entry->scale_mode,
                             entry->output_register_size, entry->width, entry->height,
                             entry->stride, entry->data);
    return 0;
}

u32 gxm_color_surface_set_scale_mode(u32 surface, u32 scale_mode) {
    GxmSurface* entry = find_surface(surface);
    if (entry == NULL) {
        return GXM_ERROR_INVALID_POINTER;
    }
    entry->scale_mode = scale_mode;
    pack_color_surface_guest(surface, entry->format, entry->type, entry->scale_mode,
                             entry->output_register_size, entry->width, entry->height,
                             entry->stride, entry->data);
    return 0;
}

u32 gxm_color_surface_set_gamma_mode(u32 surface, u32 gamma_mode) {
    (void)gamma_mode;
    (void)surface;
    return 0;
}

u32 gxm_depth_stencil_surface_init(u32 surface, u32 format, u32 type, u32 stride,
                                   u32 depth_data, u32 stencil_data) {
    if (surface == 0) {
        return GXM_ERROR_INVALID_POINTER;
    }
    /* The stride is in samples and has to be a whole number of tiles: the reference implementation
     * refuses a zero or unaligned one, and a strided field of 0 or a fractional tile would put the
     * depth buffer's rows somewhere the guest does not expect (SCE_GXM_TILE_SIZEX = 64). Silently
     * clamping it to one tile, which is what this used to do, hides a guest bug rather than
     * reporting it. */
    if (stride == 0 || (stride % 64u) != 0) {
        return GXM_ERROR_INVALID_VALUE;
    }
    GxmSurface* entry = find_surface(surface);
    if (entry == NULL) {
        entry = (GxmSurface*)table_alloc(surfaces, GXM_MAX_SURFACES, sizeof surfaces[0], surface);
    }
    if (entry == NULL) {
        fprintf(stderr, "gxm: [CRITICAL] surfaces table FULL (%d)! gxm_depth_stencil_surface_init failed for 0x%08x\n",
                GXM_MAX_SURFACES, surface);
        return GXM_ERROR_OUT_OF_MEMORY;
    }
    entry->kind = 1;
    entry->format = format;
    entry->type = type;
    entry->stride = stride;
    entry->depth_data = depth_data;
    entry->stencil_data = stencil_data;
    pack_depth_surface_guest(surface, format, type, stride, depth_data, stencil_data);
    return 0;
}

u32 gxm_depth_stencil_surface_init_disabled(u32 surface) {
    GxmSurface* entry = find_surface(surface);
    if (entry == NULL) {
        entry = (GxmSurface*)table_alloc(surfaces, GXM_MAX_SURFACES, sizeof surfaces[0], surface);
    }
    if (entry != NULL) {
        entry->kind = 1;
        entry->depth_data = 0;
        entry->stencil_data = 0;
    } else {
        fprintf(stderr, "gxm: [CRITICAL] surfaces table FULL (%d)! gxm_depth_stencil_surface_init_disabled failed for 0x%08x\n",
                GXM_MAX_SURFACES, surface);
    }
    if (guest_ok(surface, 20)) {
        memset(memory + surface, 0, 20);
    }
    return 0;
}

u32 gxm_depth_stencil_surface_set_background_depth(u32 surface, u32 depth_bits) {
    GxmSurface* entry = find_surface(surface);
    if (entry == NULL) {
        return GXM_ERROR_INVALID_POINTER;
    }
    entry->background_depth_bits = depth_bits;
    if (guest_ok(surface + 12, 4)) {
        store32(surface + 12, depth_bits);
    }
    return 0;
}

u32 gxm_depth_stencil_surface_set_background_stencil(u32 surface, u32 stencil) {
    GxmSurface* entry = find_surface(surface);
    if (entry == NULL) {
        return GXM_ERROR_INVALID_POINTER;
    }
    entry->background_stencil = stencil;
    if (guest_ok(surface + 16, 4)) {
        u32 w = load32(surface + 16);
        store32(surface + 16, (w & ~0xFFu) | (stencil & 0xFFu));
    }
    return 0;
}

u32 gxm_depth_stencil_surface_set_force_load_mode(u32 surface, u32 mode) {
    GxmSurface* entry = find_surface(surface);
    if (entry == NULL) {
        return GXM_ERROR_INVALID_POINTER;
    }
    entry->force_load = mode;
    if (guest_ok(surface, 4)) {
        u32 w = load32(surface);
        if (mode) w |= (1u << 1); else w &= ~(1u << 1);
        store32(surface, w);
    }
    return 0;
}

u32 gxm_depth_stencil_surface_set_force_store_mode(u32 surface, u32 mode) {
    GxmSurface* entry = find_surface(surface);
    if (entry == NULL) {
        return GXM_ERROR_INVALID_POINTER;
    }
    entry->force_store = mode;
    if (guest_ok(surface, 4)) {
        u32 w = load32(surface);
        if (mode) w |= (1u << 2); else w &= ~(1u << 2);
        store32(surface, w);
    }
    return 0;
}

u32 gxm_depth_stencil_surface_get_background_depth(u32 surface) {
    const GxmSurface* entry = find_surface(surface);
    return entry != NULL ? entry->background_depth_bits : 0;
}

u32 gxm_depth_stencil_surface_get_background_stencil(u32 surface) {
    const GxmSurface* entry = find_surface(surface);
    return entry != NULL ? entry->background_stencil : 0;
}

/* -------------------------------------------------------- scenes and draws */

static int gxm_scene_3d_seen = 0;

int gxm_frame_has_scene_3d(void) {
    return gxm_scene_3d_seen;
}

void gxm_frame_reset_scene_3d(void) {
    gxm_scene_3d_seen = 0;
}

u32 gxm_begin_scene(u32 context, u32 flags, u32 render_target, u32 valid_region, u32 vertex_sync,
                    u32 fragment_sync, u32 color_surface, u32 depth_surface) {
    dq_trace("begin_scene ctx=0x%x", context);
    (void)flags;
    (void)vertex_sync;
    GxmContext* found = find_context(context);
    if (found == NULL) {
        return GXM_ERROR_INVALID_POINTER;
    }
    /* The first scene is the first moment the sink can accept a mapping, so it is where this
     * runtime's own memory zones are declared GPU-visible (see `gxm_declare_runtime_zones`). */
    gxm_declare_runtime_zones();
    /* A scene is real work whose cost is in this layer rather than in guest instructions, so it
     * ends a busy-wait streak the way retiring instructions would (thread.h). */
    guest_time_note_work();
    found->render_target = render_target;
    found->color_surface = color_surface;
    found->depth_surface = depth_surface;
    if (color_surface != 0) {
        GxmSurface* const surface = find_surface(color_surface);
        if (surface != NULL) {
            if ((surface->format & 0xF1800000u) == 0x41000000u) {
                gxm_scene_3d_seen = 1;
            }
            if (gxm_emit_active()) {
                gxm_capture_note_colour_format(surface->format);
            }
        }
    }
    if (color_surface != 0 && guest_ok(color_surface, 20)) {
        last_scene_data = load32(color_surface + 16);
        last_scene_width = load32(color_surface + 4);
        last_scene_height = load32(color_surface + 8);
        last_scene_stride = load32(color_surface + 12);
    } else {
        last_scene_data = 0;
        last_scene_stride = 0;
        last_scene_width = 0;
        last_scene_height = 0;
    }

    found->fragment_sync = fragment_sync;
    found->in_scene = 1;
    found->draws_at_scene_start = found->draws;
    scene_count++;

    if (ENV_FLAG("W2048_TRACE_GXM")) {
        /* The buffer the scene renders into, which is what a presentation bug is about: a frame
         * whose draws land in a different buffer than the one presented is a correct frame of
         * nothing (ANOM-016). */
        u32 surface_data = 0, surface_w = 0, surface_h = 0;
        if (color_surface != 0 && guest_ok(color_surface, 20)) {
            surface_data = load32(color_surface + 16);
            surface_w = load32(color_surface + 4);
            surface_h = load32(color_surface + 8);
        }
        fprintf(stderr, "gxm: begin scene vertex_sync=0x%08x fragment_sync=0x%08x colour=0x%08x depth=0x%08x data=0x%08x %ux%u\n",
                vertex_sync, fragment_sync, color_surface, depth_surface, surface_data, surface_w,
                surface_h);
    }

    /* `W2048_TRACE_SURFACES=1`: the pass structure, one line per scene. A frame is several passes
     * into different buffers (a preview into a texture, then a composite of it, then the HUD), so
     * "which surface is the scene colour target" is a question about a *pass*, not about the frame -
     * and the dump files are named by the buffer address this line prints. */
    {
        static int trace_scenes = -1;
        if (trace_scenes < 0) {
            trace_scenes = getenv("W2048_TRACE_SURFACES") != NULL;
        }
        if (trace_scenes) {
            u32 depth_data = 0;
            if (depth_surface != 0 && guest_ok(depth_surface, 20)) {
                depth_data = load32(depth_surface + 16);
            }
            fprintf(stderr,
                    "gxm: scene %u target=0x%08x colour=0x%08x data=0x%08x %ux%u depth=0x%08x "
                    "data=0x%08x\n",
                    scene_count, render_target, color_surface, last_scene_data, last_scene_width,
                    last_scene_height, depth_surface, depth_data);
        }
    }
    found->vert_textures_dirty = 0xFFFF;
    found->frag_textures_dirty = 0xFFFF;
    found->vert_uniforms_dirty = 0xFFFF;
    found->frag_uniforms_dirty = 0xFFFF;
    found->last_precomputed_vertex = 0;
    found->last_precomputed_fragment = 0;
    found->last_was_precomputed = 0;
    found->emitted_vertex_program = 0;
    found->emitted_fragment_program = 0;
    memset(found->bound_vertex_uniforms, 0xFF, sizeof found->bound_vertex_uniforms);
    memset(found->bound_fragment_uniforms, 0xFF, sizeof found->bound_fragment_uniforms);
    memset(found->bound_vertex_textures, 0xFF, sizeof found->bound_vertex_textures);
    memset(found->bound_fragment_textures, 0xFF, sizeof found->bound_fragment_textures);

    if (gxm_emit_active()) {
        GxmRenderTarget* target = find_render_target(render_target);
        /* No target means the id the scene names must not be guessed: 0 is a real id, and a scene
         * that silently renders into the first target created is worse than one that says so. */
        if (target == NULL && ENV_FLAG("W2048_TRACE_GXM")) {
            fprintf(stderr, "gxm: begin scene with render target 0x%08x that this layer never made\n",
                    render_target);
        }
        u32 target_id = target != NULL ? target->capture_id : 0xFFFFFFFFu;

        if (fragment_sync != 0) {
            u8 data[32];
            memset(data, 0, sizeof data);
            memcpy(data, &fragment_sync, 4);
            u32 ts = load32(fragment_sync + 8);
            memcpy(data + 4, &ts, 4);
            gxm_capture_push_raw(14, 0, data);
        }

        u8 sc_data[32];
        memset(sc_data, 0, sizeof sc_data);
        uint64_t tgt_val = target_id;
        uint64_t col_val = color_surface;
        uint64_t dep_val = depth_surface;
        memcpy(sc_data + 0, &tgt_val, 8);
        memcpy(sc_data + 8, &col_val, 8);
        memcpy(sc_data + 16, &dep_val, 8);

        u32 surf_flags = (color_surface != 0 ? 1 : 0) | (depth_surface != 0 ? 2 : 0);
        u32 color_size = 48;
        u32 depth_size = 20;

        u8 aux[16 + 48 + 20];
        memset(aux, 0, sizeof aux);
        memcpy(aux + 0, &target_id, 4);
        memcpy(aux + 4, &surf_flags, 4);
        memcpy(aux + 8, &color_size, 4);
        memcpy(aux + 12, &depth_size, 4);

        if (color_surface != 0 && guest_ok(color_surface, 48)) {
            memcpy(aux + 16, memory + color_surface, 48);
            u32 c_data = load32(color_surface + 16);
            u32 c_stride = load32(color_surface + 12);
            u32 c_height = load32(color_surface + 8);
            if (c_data != 0 && c_stride != 0 && c_height != 0) {
                gxm_capture_range(c_data, c_stride * c_height * 4, 1);
            }
        }
        if (depth_surface != 0 && guest_ok(depth_surface, 20)) {
            memcpy(aux + 16 + 48, memory + depth_surface, 20);
            u32 d_data = load32(depth_surface + 4);
            u32 d_w0 = load32(depth_surface + 0);
            u32 d_stride = (((d_w0 >> 3) & 0x1FF) + 1) << 5;
            u32 c_height = (color_surface != 0 && guest_ok(color_surface, 12)) ? load32(color_surface + 8) : 544;
            if (d_data != 0) {
                gxm_capture_range(d_data, d_stride * c_height, 1);
            }
        }

        gxm_capture_push_typed(10, 0, 3, sc_data, aux, sizeof aux);

        u32 width = target != NULL ? target->width : 960;
        u32 height = target != NULL ? target->height : 544;
        u32 xMin = 0;
        u32 yMin = 0;
        /* `SceGxmValidRegion` is two words - xMax then yMax - and the render target's size is the
         * default when the game passes none (the emulator's sceGxmSetDefaultRegionClipAndViewport).
         * Reading yMax at +12 read past the struct, which turned into a viewport scale of ~2e9 and
         * a frame with nothing on screen (and Vita3K's "viewport with negative width" once the value
         * wrapped). */
        u32 xMax = (valid_region != 0 && guest_ok(valid_region, 8)) ? load32(valid_region + 0) : (width - 1);
        u32 yMax = (valid_region != 0 && guest_ok(valid_region, 8)) ? load32(valid_region + 4) : (height - 1);

        u8 rc_data[32];
        memset(rc_data, 0, sizeof rc_data);
        u16 rc_state = 0;
        /* SCE_GXM_REGION_CLIP_OUTSIDE: the emulator's sceGxmSetDefaultRegionClipAndViewport uses
         * it for the clip a scene starts with, and a replay that starts from INSIDE clips every
         * draw against the wrong rectangle. */
        u32 rc_mode = 0x80000000u;
        memcpy(rc_data + 0, &rc_state, 2);
        memcpy(rc_data + 2, &rc_mode, 4);
        memcpy(rc_data + 6, &xMin, 4);
        memcpy(rc_data + 10, &xMax, 4);
        memcpy(rc_data + 14, &yMin, 4);
        memcpy(rc_data + 18, &yMax, 4);
        gxm_capture_push_raw(9, 0, rc_data);

        u8 vp_data[32];
        memset(vp_data, 0, sizeof vp_data);
        u16 vp_state = 2;
        u8 vp_flat = 0;
        float xOff = 0.5f * (1.0f + (float)xMin + (float)xMax);
        float yOff = 0.5f * (1.0f + (float)yMin + (float)yMax);
        float zOff = 0.5f;
        float xSc  = 0.5f * (1.0f + (float)xMax - (float)xMin);
        float ySc  = -0.5f * (1.0f + (float)yMax - (float)yMin);
        float zSc  = 0.5f;

        memcpy(vp_data + 0, &vp_state, 2);
        memcpy(vp_data + 2, &vp_flat, 1);
        memcpy(vp_data + 3, &xOff, 4);
        memcpy(vp_data + 7, &yOff, 4);
        memcpy(vp_data + 11, &zOff, 4);
        memcpy(vp_data + 15, &xSc, 4);
        memcpy(vp_data + 19, &ySc, 4);
        memcpy(vp_data + 23, &zSc, 4);
        gxm_capture_push_raw(9, 0, vp_data);

        /* The programs again, in this scene's command buffer. The game sets its state *before* it
         * begins a scene, so the program commands it produced went into the previous scene's buffer;
         * the emulator re-pushes every piece of state at scene start for exactly this reason
         * (`gxmContextStateRestore`), and the renderer resolves the pipeline when it next sees a
         * draw. Textures and uniforms are pushed at draw time already, so these two are the ones
         * that were missing. */
        {
            const u32 vertex_program = resolve_program(found, 0, 0);
            const u32 fragment_program = resolve_program(found, 1, 0);
            if (vertex_program != 0) {
                emit_vertex_program(vertex_program);
                found->emitted_vertex_program = vertex_program;
            }
            if (fragment_program != 0) {
                emit_fragment_program(fragment_program);
                found->emitted_fragment_program = fragment_program;
            }
        }
    }
    return 0;
}

u32 gxm_end_scene(u32 context, u32 vertex_sync, u32 fragment_sync) {
    dq_trace("end_scene ctx=0x%x", context);
    GxmContext* found = find_context(context);
    if (found == NULL) {
        return GXM_ERROR_INVALID_POINTER;
    }
    found->in_scene = 0;
    if (ENV_FLAG("W2048_TRACE_GXM_CENSUS")) {
        static unsigned shown;
        if (census_frames >= census_detail_from() && shown++ < 60) {
            fprintf(stderr, "[gxm-census] end_scene #%u vsync=0x%08x(%08x,%08x) fsync=0x%08x(%08x,%08x)\n", shown,
                    vertex_sync, vertex_sync && guest_ok(vertex_sync, 8) ? load32(vertex_sync) : 0, vertex_sync && guest_ok(vertex_sync, 8) ? load32(vertex_sync + 4) : 0,
                    fragment_sync, fragment_sync && guest_ok(fragment_sync, 8) ? load32(fragment_sync) : 0, fragment_sync && guest_ok(fragment_sync, 8) ? load32(fragment_sync + 4) : 0);
        }
    }

    /* The pass's own draw count, for the same reason the begin line exists: the reference frame is
     * 12 passes of ~114 draws, and a pass that issues a tenth of what the reference's does says
     * where the missing picture went. */
    {
        static int trace_scenes = -1;
        if (trace_scenes < 0) {
            trace_scenes = getenv("W2048_TRACE_SURFACES") != NULL;
        }
        if (trace_scenes) {
            fprintf(stderr, "gxm: scene %u end draws %u\n", scene_count,
                    found->draws - found->draws_at_scene_start);
        }
    }

    if (gxm_emit_active()) {
        /* The payload is the pair of `SceGxmNotification` the game passed ({u32 address; u32 value},
         * vertex first): the renderer writes `value` to `address` once the surfaces are in guest
         * memory again. Emitting zeros made it write to guest address 0, which the memory layer
         * reports as "Unhandled access to 0x0" and which loses the Vulkan device in a live run. */
        u8 sync_data[32];
        memset(sync_data, 0, sizeof sync_data);
        if (vertex_sync != 0 && guest_ok(vertex_sync, 8)) {
            memcpy(sync_data + 0, memory + vertex_sync, 8);
        }
        if (fragment_sync != 0 && guest_ok(fragment_sync, 8)) {
            memcpy(sync_data + 8, memory + fragment_sync, 8);
        }
        gxm_capture_push_raw(11, 0, sync_data);
        if (gxm_live_async_on()) {
            u32 note[4];
            memcpy(note, sync_data, sizeof note);
            gxm_live_async_note_notification(note[0], note[1]);
            gxm_live_async_note_notification(note[2], note[3]);
        }

        /* The sync object to signal is the one the scene *began* with: `sceGxmEndScene`'s
         * arguments are SceGxmNotification pointers, not sync objects, and signalling one of those
         * is what put a stack address into the capture where a SceGxmSyncObject* belongs - the
         * replay then locked the mutex bytes of a notification struct and never came back. */
        u32 sync_obj = found->fragment_sync;
        if (sync_obj != 0 && guest_ok(sync_obj, 16)) {
            u32 next_ts = load32(sync_obj + 4) + 1;
            store32(sync_obj + 4, next_ts);
            u8 sig_data[32];
            memset(sig_data, 0, sizeof sig_data);
            memcpy(sig_data + 0, &sync_obj, 4);
            memcpy(sig_data + 4, &next_ts, 4);
            gxm_capture_push_raw(13, 0, sig_data);
        }
    }
    return 0;
}

/* `W2048_SKIP_DRAW_PROGRAM=0xa4003f20[,0x...]`: record no draw that uses one of these fragment
 * program objects. A screen built from several passes of the same atlas (a flat vertex-colour quad, a
 * textured glyph quad and a coordinate-writing pass all exist for the frontend font) can only be
 * attributed by removing one pass at a time; the picture says which one painted what, which no state
 * dump can (ANOM-027). */
/* `W2048_SKIP_DRAW_INDICES=<n>[,<m>...]`: drop the draws whose index count is one of these.
 *
 * "Which pass painted this?" is the question a picture cannot answer (GUARDRAILS 57), and the
 * two switches that already exist answer it by *address*, which this image does not keep across
 * runs: the shader patcher hands out program objects from an allocator whose position depends on
 * everything allocated before them, so `W2048_SKIP_DRAW_PROGRAM` needs a value read from the same
 * run it is used in. An index count is guest content and is stable; the ship preview's chunks are
 * 42..4323 indices and no two of the interesting ones collide. */
static int skip_draw_index_count(u32 index_count) {
    static u32 skipped[32];
    static int count = -1;
    if (count < 0) {
        count = 0;
        const char* list = getenv("W2048_SKIP_DRAW_INDICES");
        if (list != NULL) {
            char text[512];
            snprintf(text, sizeof text, "%s", list);
            char* cursor = text;
            while (cursor != NULL && *cursor != 0 && count < 32) {
                char* comma = strchr(cursor, ',');
                if (comma != NULL) {
                    *comma = 0;
                }
                skipped[count++] = (u32)strtoul(cursor, NULL, 0);
                cursor = (comma != NULL) ? comma + 1 : NULL;
            }
        }
    }
    for (int index = 0; index < count; index++) {
        if (skipped[index] == index_count) {
            return 1;
        }
    }
    return 0;
}

static int skip_draw_program(u32 program) {
    static u32 skipped[8];
    static int count = -1;
    if (count < 0) {
        count = 0;
        const char* list = getenv("W2048_SKIP_DRAW_PROGRAM");
        if (list != NULL) {
            char text[256];
            snprintf(text, sizeof text, "%s", list);
            char* cursor = text;
            while (cursor != NULL && *cursor != 0 && count < 8) {
                char* comma = strchr(cursor, ',');
                if (comma != NULL) {
                    *comma = 0;
                }
                skipped[count++] = (u32)strtoul(cursor, NULL, 16);
                cursor = (comma != NULL) ? comma + 1 : NULL;
            }
        }
    }
    for (int index = 0; index < count; index++) {
        if (skipped[index] == program) {
            return 1;
        }
    }
    return 0;
}

/* `sceGxmSetPrecomputedFragmentState`/`...VertexState` put an object on the context that stands in
 * for the context's own program, uniform buffers and textures on a `sceGxmDrawPrecomputed` call:
 * the SDK's contract (gxm/context.h) is that a non-NULL state "overrides the fragment default
 * uniform buffer reservation, all fragment uniform buffers and all fragment textures set on the
 * context".
 *
 * That override belongs to the *precomputed* draw and only to it. The reference's plain
 * `gxmDrawElementGeneral` (`sceGxmDraw` / `sceGxmDrawInstanced`) never looks at
 * `precomputed_vertex_state` / `precomputed_fragment_state` and answers
 * `SCE_GXM_ERROR_NULL_PROGRAM` when the context's own program is cleared, while its
 * `sceGxmDrawPrecomputed` resolves `fragment_state ? fragment_state->program :
 * context->state.fragment_program`. So `is_precomputed` decides which of the two shapes a draw is:
 * a regular draw must not inherit a bound precomputed state, and a precomputed draw must not write
 * the state it borrowed back into the context. */
static GxmPrecomputed* context_precomputed(const GxmContext* context, int fragment) {
    const u32 state = fragment ? context->precomputed_fragment : context->precomputed_vertex;
    if (state == 0) {
        return NULL;
    }
    return find_precomputed(state);
}

static u32 resolve_program(const GxmContext* context, int fragment, int is_precomputed) {
    if (is_precomputed) {
        GxmPrecomputed* const state = context_precomputed(context, fragment);
        if (state != NULL) {
            const u32 program = fragment ? state->fragment_program : state->vertex_program;
            if (program != 0) {
                return program;
            }
        }
    }
    return fragment ? context->fragment_program : context->vertex_program;
}

/* Hand the renderer the program a draw will actually use, when it is not the one it already has.
 * `emit_*_program(0)` emits nothing, so a cleared plain program used to leave the renderer on the
 * previous pipeline; resolving here is what keeps that from mattering. */
static void emit_resolved_programs(GxmContext* context, u32 vertex_program, u32 fragment_program) {
    if (!gxm_emit_active()) {
        return;
    }
    if (vertex_program != context->emitted_vertex_program) {
        if (vertex_program != 0) {
            emit_vertex_program(vertex_program);
            context->emitted_vertex_program = vertex_program;
        }
    }
    if (fragment_program != context->emitted_fragment_program) {
        if (fragment_program != 0) {
            emit_fragment_program(fragment_program);
            context->emitted_fragment_program = fragment_program;
        }
    }
}

/* ---- The corruption detector, producer side (corrupt.h; docs/notes/renderer-port.md "The corruption
 * detector"). Log-only: it reads the state the draw is about to hand the renderer and counts what no
 * correct guest could have produced. The last 16 draws are kept as binary records and only formatted
 * when something fires (a renderer-side error arrives a few draws late with async submit on). */
#include "corrupt.h"

typedef struct {
    u32 frame, seq, lr, tid, vp, fp, prim, index_data, index_count, instances;
    u32 streams[4];
    u8 ntex;
    struct { u8 stage, unit; u32 addr; u32 w[4]; } tex[8];
} CorruptDraw;
#define CORRUPT_DRAWS 16
static CorruptDraw corrupt_ring[CORRUPT_DRAWS];
static u32 corrupt_draw_seq;

size_t gxm_corrupt_state_text(char* buf, size_t size, unsigned count) {
    size_t used = 0;
    if (size == 0) {
        return 0;
    }
    buf[0] = 0;
    if (count > CORRUPT_DRAWS) count = CORRUPT_DRAWS;
    if (count > corrupt_draw_seq) count = corrupt_draw_seq;
    for (u32 k = 0; k < count && used + 1 < size; k++) {
        const CorruptDraw* d = &corrupt_ring[(corrupt_draw_seq - count + k) % CORRUPT_DRAWS];
        used += (size_t)snprintf(buf + used, size - used,
            "[corrupt]   draw #%u frame %u thread %u lr 0x%08x prim %u idx 0x%08x x%u inst %u vp 0x%08x fp 0x%08x "
            "streams %08x %08x %08x %08x\n", d->seq, d->frame, d->tid, d->lr, d->prim, d->index_data,
            d->index_count, d->instances, d->vp, d->fp, d->streams[0], d->streams[1], d->streams[2],
            d->streams[3]);
        for (u32 t = 0; t < d->ntex && used + 1 < size; t++) {
            used += (size_t)snprintf(buf + used, size - used,
                "[corrupt]     %s tex%u desc 0x%08x words %08x %08x %08x %08x\n",
                d->tex[t].stage ? "vert" : "frag", d->tex[t].unit, d->tex[t].addr, d->tex[t].w[0],
                d->tex[t].w[1], d->tex[t].w[2], d->tex[t].w[3]);
        }
    }
    return used < size ? used : size - 1;
}

/* The base formats GXM defines: base_format is 5 bits, format0 the 0x80 bit of the SDK enum. */
static int corrupt_format_known(u32 format0, u32 base) {
    if (!format0) {
        return base != 0x16;
    }
    switch (base) {
    case 0: case 1: case 2: case 3: case 5: case 6: case 7: case 8: case 9: case 10: case 11:
    case 0x10: case 0x11: case 0x12: case 0x14: case 0x15: case 0x18: case 0x19: case 0x1A:
        return 1;
    default:
        return 0;
    }
}

/* One descriptor: the class it violates, or -1. `why` names the field. */
static int corrupt_check_texture(const u8* bytes, char* why, size_t why_size) {
    SceGxmTextureGuest t;
    memcpy(&t, bytes, sizeof t);
    const int base2 = (t.type == 0 || t.type == 2);
    const u32 width = base2 ? (1u << (t.width_base2 & 0xFu)) : (t.width + 1u);
    const u32 height = base2 ? (1u << (t.height_base2 & 0xFu)) : (t.height + 1u);
    if (!corrupt_format_known(t.format0, t.base_format)) {
        snprintf(why, why_size, "base format 0x%x (format0 %u) is not a GXM format", t.base_format, t.format0);
        return CC_TEX_FORMAT;
    }
    if (width < 1 || width > 4096 || height < 1 || height > 4096) {
        snprintf(why, why_size, "size %ux%u type %u outside 1..4096", width, height, t.type);
        return CC_TEX_DIMS;
    }
    if (t.type == 6 /* LINEAR_STRIDED */) {
        const u32 stride = ((t.mip_filter | (t.min_filter << 1) | (t.mip_count << 3) | (t.lod_bias << 7)) + 1u) * 4u;
        if (stride * 2u < width) {
            snprintf(why, why_size, "linear-strided stride %u bytes for width %u", stride, width);
            return CC_TEX_STRIDE;
        }
    } else {
        const u32 count = (t.mip_count + 1u) & 15u;
        u32 chain = 1;
        for (u32 m = width > height ? width : height; m > 1; m >>= 1) chain++;
        if (count > chain) {
            snprintf(why, why_size, "%u mip levels for a %ux%u texture (chain of %u)", count, width, height, chain);
            return CC_TEX_MIPS;
        }
    }
    const u32 data = t.data_addr << 2;
    if (data < 0x81000000u || (u64)data + 16 > GUEST_MEMORY_SIZE) {
        snprintf(why, why_size, "data address 0x%08x is not guest RAM", data);
        return CC_TEX_DATA;
    }
    return -1;
}

static void corrupt_fire(int cls, const char* detail) {
    const unsigned frame = gxm_live_get_frame();
    const int level = corrupt_hit_begin(cls, frame);
    if (level == CORRUPT_QUIET) {
        return;
    }
    char state[2400];
    gxm_corrupt_state_text(state, sizeof state, 1);
    corrupt_hit_emit(cls, level, frame, detail, state);
}

/* Called from record_draw once the programs are known. */
static void corrupt_check_draw(const GxmContext* context, const GxmPrecomputed* vstate,
                               const GxmPrecomputed* fstate, const u32* stream_source,
                               u32 vertex_program, u32 fragment_program, u32 primitive_type,
                               u32 index_type, u32 index_data, u32 index_count, u32 instance_count) {
    if (!corrupt_on()) {
        return;
    }
    CorruptDraw* d = &corrupt_ring[corrupt_draw_seq % CORRUPT_DRAWS];
    memset(d, 0, sizeof *d);
    d->seq = corrupt_draw_seq++;
    d->frame = gxm_live_get_frame();
    d->lr = hle_caller_lr();
    const GuestThread* const cur = guest_thread_current();
    d->tid = cur != NULL ? cur->id : 0;
    d->vp = vertex_program;
    d->fp = fragment_program;
    d->prim = primitive_type;
    d->index_data = index_data;
    d->index_count = index_count;
    d->instances = instance_count;
    for (int s = 0; s < 4; s++) d->streams[s] = stream_source[s];

    char why[160];
    u32 fmask = 0xFFFFFFFFu;
    int fmask_known = 0;
    for (int stage = 0; stage < 2; stage++) {
        for (u32 unit = 0; unit < GXM_TEXTURE_UNITS; unit++) {
            u32 texture;
            const u8* bytes;
            if (stage == 0) {
                const int from_state = fstate != NULL && fstate->kind == 1 && fstate->textures[unit] != 0;
                texture = from_state ? fstate->textures[unit] : context->fragment_textures[unit];
                bytes = from_state ? fstate->texture_data[unit] : context->fragment_texture_data[unit];
            } else {
                const int from_state = vstate != NULL && vstate->kind == 0 && vstate->textures[unit] != 0;
                texture = from_state ? vstate->textures[unit] : context->vertex_textures[unit];
                bytes = from_state ? vstate->texture_data[unit] : context->vertex_texture_data[unit];
            }
            if (texture == 0) {
                continue;
            }
            u8 copy[16];
            memcpy(copy, bytes, 16);
#if !W2048_RELEASE
            {   /* W2048_TEST_CORRUPT_AT=<frame>: the detector's own copy of the first bound fragment
                 * descriptor gets a base format GXM does not define; the render is not touched. */
                static int test_done;
                const unsigned test_frame = corrupt_test_frame();
                if (stage == 0 && !test_done && test_frame != 0 && d->frame >= test_frame) {
                    test_done = 1;
                    SceGxmTextureGuest t;
                    memcpy(&t, copy, sizeof t);
                    t.format0 = 0;
                    t.base_format = 0x16;
                    memcpy(copy, &t, sizeof t);
                    fprintf(stderr, "corrupt: TEST switch: the detector's copy of descriptor 0x%08x is made bad at frame %u\n",
                            texture, d->frame);
                }
            }
#endif
            if (d->ntex < 8) {
                d->tex[d->ntex].stage = (u8)stage;
                d->tex[d->ntex].unit = (u8)unit;
                d->tex[d->ntex].addr = texture;
                memcpy(d->tex[d->ntex].w, copy, 16);
                d->ntex++;
            }
            const int cls = corrupt_check_texture(copy, why, sizeof why);
            if (cls >= 0) {
                /* A unit the fragment program does not sample may hold stack garbage (GUARDRAILS 67:
                 * SetAllTextures writes only the units its material uses): not a defect. */
                if (stage == 0) {
                    if (!fmask_known) {
                        fmask = program_texture_mask(fragment_program);
                        if (fmask == 0) fmask = 0xFFFFFFFFu;
                        fmask_known = 1;
                    }
                    if (!(fmask & (1u << unit))) {
                        continue;
                    }
                }
                char detail[256];
                snprintf(detail, sizeof detail, "%s unit %u descriptor 0x%08x: %s",
                         stage ? "vertex" : "fragment", unit, texture, why);
                corrupt_fire(cls, detail);
            }
        }
    }

    if (index_count > 0x100000u || instance_count > 0x10000u) {
        char detail[160];
        snprintf(detail, sizeof detail, "index count %u, instance count %u", index_count, instance_count);
        corrupt_fire(CC_DRAW_COUNT, detail);
        return;                                   /* the buffers below would be scanned for nothing */
    }
    if (index_count != 0) {
        const u32 isize = (index_type == 0) ? 2u : 4u;
        if (!gpu_region_covers(index_data, (u64)index_count * isize)) {
            char detail[160];
            snprintf(detail, sizeof detail, "index buffer 0x%08x, %u indices of %u bytes is not in a declared GPU region",
                     index_data, index_count, isize);
            corrupt_fire(CC_DRAW_INDEX, detail);
        }
    }
    /* The vertex streams, with the renderer's own length formula (scene.cpp, as the capture branch of
     * record_draw writes it): offset + max_index * stride + attribute size. */
    const GxmPatchedVertexProgram* vp = find_patched_vertex_program(vertex_program);
    if (vp != NULL && vp->attribute_count > 0) {
        u32 max_index = 0;
        if (index_count != 0 && guest_ok(index_data, index_count * (index_type == 0 ? 2u : 4u))) {
            if (index_type == 0) {
                const u16* p = (const u16*)(memory + index_data);
                u32 m = 0;
                for (u32 i = 0; i < index_count; i++) m = p[i] > m ? p[i] : m;
                max_index = m;
            } else {
                const u32* p = (const u32*)(memory + index_data);
                u32 m = 0;
                for (u32 i = 0; i < index_count; i++) m = p[i] > m ? p[i] : m;
                max_index = m;
            }
        }
        size_t vlen[GXM_STREAMS];
        memset(vlen, 0, sizeof vlen);
        for (u32 a = 0; a < vp->attribute_count; a++) {
            const u8* attr = vp->attributes + a * 8;
            const u16 stream = *(const u16*)(attr + 0);
            const u16 offset = *(const u16*)(attr + 2);
            if (stream >= vp->stream_count || stream >= GXM_STREAMS) {
                continue;
            }
            const u8* sp = vp->streams + stream * 4;
            const u16 stride = *(const u16*)(sp + 0);
            const u16 source = *(const u16*)(sp + 2);
            const u32 attr_size = get_attribute_format_size(attr[4]) * attr[5];
            const size_t passed = (source >= 2) ? ((size_t)(instance_count > 0 ? instance_count - 1 : 0) * stride)
                                                : ((size_t)max_index * stride);
            const size_t len = offset + passed + attr_size;
            if (len > vlen[stream]) vlen[stream] = len;
        }
        for (u32 s = 0; s < GXM_STREAMS; s++) {
            if (vlen[s] == 0 || stream_source[s] == 0) {
                continue;
            }
            if (vlen[s] > (64u << 20) || !gpu_region_covers(stream_source[s], (u32)vlen[s])) {
                char detail[200];
                snprintf(detail, sizeof detail, "vertex stream %u at 0x%08x needs %zu bytes (max index %u of %u indices) "
                         "and is not in a declared GPU region", s, stream_source[s], vlen[s], max_index, index_count);
                corrupt_fire(CC_DRAW_VSTREAM, detail);
            }
        }
    }
}

static u32 record_draw(GxmContext* context, u32 primitive_type, u32 index_type, u32 index_data,
                       u32 index_count, u32 instance_count, int is_precomputed,
                       const GxmPrecomputed* draw_state) {
    context->draws++;
    context->vertices += index_count * instance_count;
    draw_calls++;

    const u32 vertex_program = resolve_program(context, 0, is_precomputed);
    const u32 fragment_program = resolve_program(context, 1, is_precomputed);
    /* Only a precomputed draw reads the borrowed state; a regular draw *never* inherits it, which is
     * the reference's `gxmDrawElementGeneral` (it answers NULL_PROGRAM instead). */
    const GxmPrecomputed* vstate =
        (is_precomputed && context->precomputed_vertex != 0) ? find_precomputed(context->precomputed_vertex) : NULL;
    const GxmPrecomputed* fstate =
        (is_precomputed && context->precomputed_fragment != 0) ? find_precomputed(context->precomputed_fragment) : NULL;
    /* Vertex streams belong to the draw: `...SetAllVertexStreams` stored them on the precomputed
     * draw handle, and copying them onto the context made a later regular draw read a precomputed
     * draw's buffers. */
    const u32* const stream_source = (is_precomputed && draw_state != NULL) ? draw_state->streams : context->streams;

    /* Any change of shape - in either direction - or of the borrowed state means the bindings the
     * renderer holds no longer describe this draw, so re-emit them. Nothing is copied into the
     * context's own arrays: the value a precomputed draw uses is read from `vstate`/`fstate` at the
     * point of use. */
    const int now_precomputed = is_precomputed != 0;
    const int state_changed =
        context->precomputed_vertex != context->last_precomputed_vertex ||
        context->precomputed_fragment != context->last_precomputed_fragment;
    if (context->last_was_precomputed != now_precomputed || (now_precomputed && state_changed)) {
        context->vert_uniforms_dirty = 0xFFFF;
        context->frag_uniforms_dirty = 0xFFFF;
        context->vert_textures_dirty = 0xFFFF;
        context->frag_textures_dirty = 0xFFFF;
        context->emitted_vertex_program = 0;
        context->emitted_fragment_program = 0;
    }
    context->last_precomputed_vertex = context->precomputed_vertex;
    context->last_precomputed_fragment = context->precomputed_fragment;
    context->last_was_precomputed = now_precomputed;

    if (vertex_program != context->emitted_vertex_program) {
        context->vert_uniforms_dirty = 0xFFFF;
        context->vert_textures_dirty = 0xFFFF;
    }
    if (fragment_program != context->emitted_fragment_program) {
        context->frag_uniforms_dirty = 0xFFFF;
        context->frag_textures_dirty = 0xFFFF;
    }

    /* `W2048_TRACE_DRAW_STATE=<n>`: for the first n draws, the state that decides whether a quad
     * blends or paints over what is behind it - the fragment program's blend record, the
     * `is_native_color` bit the blend translation keys on, the Vulkan attachment that came out of it,
     * and the texture the draw reads. ANOM-027 ("a glyph quad writes an opaque white box") is a
     * question about exactly this state, and the answer has to be the record's own numbers rather
     * than the picture's appearance (GUARDRAILS 3).
     *
     * `W2048_TRACE_DRAW_STATE_FROM=<us>` / `_TO=<us>` window it by guest time, which is what a
     * *late* screen needs: a screen reached after a thousand frames is thousands of draws in, and a
     * count from the start of the run spends the log on the boot (the same reason
     * `W2048_TRACE_BLOCK_FROM` exists). Every line already carries `t=` so the window and the frame
     * dumps can be lined up. */
    {
        static int trace_state_limit = -1;
        static int trace_state_unresolved = -1;
        static u64 trace_state_from = 0;
        static u64 trace_state_to = ~(u64)0;
        if (trace_state_limit < 0) {
            const char* value = getenv("W2048_TRACE_DRAW_STATE");
            trace_state_limit = (value != NULL && value[0] != '\0') ? (int)strtol(value, NULL, 0) : 0;
            const char* unresolved = getenv("W2048_TRACE_DRAW_STATE_UNRESOLVED");
            trace_state_unresolved =
                (unresolved != NULL && unresolved[0] != '\0' && unresolved[0] != '0') ? 1 : 0;
            const char* from = getenv("W2048_TRACE_DRAW_STATE_FROM");
            if (from != NULL && from[0] != '\0') trace_state_from = strtoull(from, NULL, 0);
            const char* to = getenv("W2048_TRACE_DRAW_STATE_TO");
            if (to != NULL && to[0] != '\0') trace_state_to = strtoull(to, NULL, 0);
        }
#if W2048_RELEASE
        /* Release profile: the clock is read only when the draw-state trace can print (it needs
         * trace_state_limit > 0); guest_time_us() has no side effect in either clock mode apart from
         * the W2048_TRACE_THREAD_TIME event count, so skipping it per draw changes no guest state. */
        const u64 now_us = trace_state_limit > 0 ? guest_time_us() : 0;
#else
        const u64 now_us = guest_time_us();
#endif
        const int in_window = now_us >= trace_state_from && now_us <= trace_state_to;
        /* `W2048_TRACE_DRAW_STATE_UNRESOLVED=1` keeps only the draws that reach the renderer with
         * no fragment program, which is the shape a "the geometry is there and the shader is not"
         * defect has: a count of them over a whole run costs a few lines instead of a million. */
        const int wanted = !trace_state_unresolved || vertex_program == 0 || fragment_program == 0;
        if (in_window && wanted && trace_state_limit > 0 && draw_calls <= (u32)trace_state_limit) {
            const GxmPatchedFragmentProgram* fp = find_patched_fragment_program(fragment_program);
            u32 state[8];
            u32 native = 0;
            memset(state, 0, sizeof state);
            if (fp != NULL) {
                memcpy(state, fp->blend_state, sizeof state);
                if (guest_ok(fp->gxp_address, 24)) {
                    native = (load32(fp->gxp_address + 20) >> 6) & 1;
                }
            }
            const u32 pre_vertex = context->precomputed_vertex;
            const u32 pre_fragment = context->precomputed_fragment;
            fprintf(stderr, "draw-state #%u scene=%u lr=0x%08x t=%llu us prim=%u indices=%u instances=%u "
                            "fp=0x%08x vp=0x%08x pre_v=0x%08x%s pre_f=0x%08x%s "
                            "blend_present=%d blend=0x%08x native=%u "
                            "enable=%u src=%u dst=%u op=%u asrc=%u adst=%u aop=%u mask=0x%x\n",
                    draw_calls, scene_count, hle_caller_lr(), (unsigned long long)now_us, primitive_type, index_count,
                    instance_count, fragment_program, vertex_program, pre_vertex,
                    pre_vertex == 0 ? "" : (find_precomputed(pre_vertex) != NULL ? "" : "(unresolved)"),
                    pre_fragment,
                    pre_fragment == 0 ? "" : (find_precomputed(pre_fragment) != NULL ? "" : "(unresolved)"),
                    (fp != NULL) ? fp->blend_info_present : 0, (fp != NULL) ? fp->blend_info : 0,
                    native, state[0], state[1], state[2], state[3], state[4], state[5], state[6],
                    state[7]);
            for (int unit = 0; unit < GXM_TEXTURE_UNITS; unit++) {
                const int from_state = fstate != NULL && fstate->kind == 1 && fstate->textures[unit] != 0;
                const u32 texture = from_state ? fstate->textures[unit] : context->fragment_textures[unit];
                if (texture == 0) {
                    continue;
                }
                /* The snapshot is what the draw will actually hand the renderer, so it is what the
                 * trace must print - the address may name a returned stack frame by now. */
                const u8* const bytes =
                    from_state ? fstate->texture_data[unit] : context->fragment_texture_data[unit];
                fprintf(stderr, "  draw-state tex%u desc=0x%08x words=%08x %08x %08x %08x\n",
                        (unsigned)unit, texture, load_bytes32(bytes, 0), load_bytes32(bytes, 4),
                        load_bytes32(bytes, 8), load_bytes32(bytes, 12));
            }
            for (int b = 0; b < GXM_UNIFORM_BUFFERS; b++) {
                const u32 ubo = (vstate != NULL && vstate->kind == 0) ? vstate->uniform_buffers[b]
                                                                     : context->vertex_uniforms[b];
                if (ubo != 0) {
                    fprintf(stderr, "  draw-state vert-ubo%d addr=0x%08x\n", b, ubo);
                }
            }
            for (int b = 0; b < GXM_UNIFORM_BUFFERS; b++) {
                const u32 ubo = (fstate != NULL && fstate->kind == 1) ? fstate->uniform_buffers[b]
                                                                     : context->fragment_uniforms[b];
                if (ubo != 0) {
                    fprintf(stderr, "  draw-state frag-ubo%d addr=0x%08x\n", b, ubo);
                }
            }
            /* The vertex layout the draw will be read with: a stretched triangle is this table or
             * the matrix in the uniform block, and the matrix is printed by `W2048_TRACE_UBO`. */
            const GxmPatchedVertexProgram* vprog = find_patched_vertex_program(vertex_program);
            if (vprog != NULL) {
                for (u32 index = 0; index < vprog->attribute_count; index++) {
                    const u8* record = vprog->attributes + index * 8;
                    fprintf(stderr, "  draw-state attr%u stream=%u offset=%u format=%u "
                                    "components=%u regformat=%u\n", (unsigned)index,
                            (unsigned)(record[0] | (record[1] << 8)),
                            (unsigned)(record[2] | (record[3] << 8)), (unsigned)record[4],
                            (unsigned)record[5], (unsigned)(record[6] | (record[7] << 8)));
                }
                for (u32 index = 0; index < vprog->stream_count; index++) {
                    const u8* record = vprog->streams + index * 4;
                    fprintf(stderr, "  draw-state stream%u stride=%u index_source=%u\n",
                            (unsigned)index, (unsigned)(record[0] | (record[1] << 8)),
                            (unsigned)(record[2] | (record[3] << 8)));
                }
            }
        }
    }

    /* `W2048_TRACE_TEX_RANGE=<lo>-<hi>` (hex guest addresses; task-83, ANOM-089): at each draw, every bound
     * fragment texture whose data address is in [lo, hi) prints one `texrange:` line with the guest time, the
     * draw index, the unit and descriptor, the data address, an FNV-1a hash of the first 0x8000 bytes split into
     * head (up to the first host page boundary), interior (whole 4 KB pages) and tail, the count of non-zero
     * bytes and the first 16 bytes. The bytes are read at record time on the guest thread, i.e. what the game
     * had written when it issued the draw. `W2048_TRACE_WRITE_RANGE=<addr>,<size>` (hex) arms a write trap over
     * a range (port_live.cpp) the first time a texture of the range is seen; it logs each writer's PC. */
    {
        static int tr_init = 0;
        static u32 tr_lo = 0, tr_hi = 0, tr_wr_addr = 0, tr_wr_size = 0;
        static int tr_armed = 0;
        if (!tr_init) {
            tr_init = 1;
            const char* range = getenv("W2048_TRACE_TEX_RANGE");
            if (range != NULL && range[0] != '\0') {
                char* end = NULL;
                tr_lo = (u32)strtoul(range, &end, 16);
                if (end != NULL && *end == '-') tr_hi = (u32)strtoul(end + 1, NULL, 16);
            }
            const char* wr = getenv("W2048_TRACE_WRITE_RANGE");
            if (wr != NULL && wr[0] != '\0') {
                char* end = NULL;
                tr_wr_addr = (u32)strtoul(wr, &end, 16);
                if (end != NULL && *end == ',') tr_wr_size = (u32)strtoul(end + 1, NULL, 16);
            }
        }
        if (tr_hi != 0) {
            for (int unit = 0; unit < GXM_TEXTURE_UNITS; unit++) {
                const int from_state = fstate != NULL && fstate->kind == 1 && fstate->textures[unit] != 0;
                const u32 texture = from_state ? fstate->textures[unit] : context->fragment_textures[unit];
                if (texture == 0) continue;
                const u8* const bytes = from_state ? fstate->texture_data[unit] : context->fragment_texture_data[unit];
                const u32 data = load_bytes32(bytes, 8) & 0xFFFFFFFCu;
                if (data < tr_lo || data >= tr_hi || !guest_ok(data, 0x8000)) continue;
                if (!tr_armed && tr_wr_size != 0) {
                    tr_armed = 1;
                    gxm_live_trap_writes(tr_wr_addr, tr_wr_size, "texrange");
                }
                const u32 page_end = (data + 0xFFFu) & ~0xFFFu;
                const u32 tail_begin = (data + 0x8000u) & ~0xFFFu;
                u64 hh = 1469598103934665603ull, hi = hh, ht = hh;
                u32 nonzero = 0;
                for (u32 o = 0; o < 0x8000; o++) {
                    const u8 b = memory[data + o];
                    nonzero += b != 0;
                    u64* h = (data + o) < page_end ? &hh : ((data + o) >= tail_begin ? &ht : &hi);
                    *h = (*h ^ b) * 1099511628211ull;
                }
                fprintf(stderr, "texrange: t=%llu draw=#%u fp=0x%08x unit=%d desc=0x%08x data=0x%08x head=%016llx mid=%016llx tail=%016llx nonzero=%u first=",
                        (unsigned long long)guest_time_us(), draw_calls, fragment_program, unit, texture, data,
                        (unsigned long long)hh, (unsigned long long)hi, (unsigned long long)ht, nonzero);
                for (u32 o = 0; o < 16; o++) fprintf(stderr, "%02x", memory[data + o]);
                fprintf(stderr, "\n");
            }
        }
    }

    /* `W2048_TRACE_UI_DRAW=1`: every draw with the guest time it happened at. The question this
     * answers is why a screen that runs its draw method thousands of times issues so few draws
     * (task 24 counted 109 draws over 5,249 frames): the draws either cluster in one screen and one
     * moment, or they are spread evenly and something else gates the items. Guest time, not blocks,
     * because the screens are XML-timed (`<Redirect delay>`), and a paced run and an unpaced one are
     * different runs (docs/notes/frame-pacing.md). */
    {
        static int trace_ui = -1;
        if (trace_ui < 0) {
            const char* value = getenv("W2048_TRACE_UI_DRAW");
            trace_ui = (value != NULL && value[0] != '\0' && value[0] != '0') ? 1 : 0;
        }
        if (trace_ui && draw_calls <= 4000) {
            fprintf(stderr, "ui-draw #%u t=%llu us prim=%u indices=%u instances=%u vp=0x%08x fp=0x%08x\n",
                    draw_calls, (unsigned long long)guest_time_us(), primitive_type, index_count,
                    instance_count, vertex_program, fragment_program);
        }
    }
    {
        static int trace_world = -1;
        if (trace_world < 0) {
            trace_world = getenv("W2048_TRACE_WORLD_DRAWS") != NULL;
        }
        if (trace_world && display_callbacks >= 3250 && display_callbacks <= 3252) {
            fprintf(stderr,
                    "frame-draw f=%u scene=%u surf=0x%08x #%u lr=0x%08x prim=%u idx=%u inst=%u "
                    "fp=0x%08x vp=0x%08x ibuf=0x%08x\n",
                    display_callbacks, scene_count, last_scene_data,
                    context->draws - context->draws_at_scene_start,
                    hle_caller_lr(), primitive_type, index_count, instance_count,
                    fragment_program, vertex_program, index_data);
        }
    }

    /* A draw with no program at all is not a draw: the SDK says `sceGxmDraw` fails with
     * `SCE_GXM_ERROR_NULL_PROGRAM` when the context has no vertex or fragment program
     * (gxm/context.h) and the reference returns before touching the renderer. This only ever
     * fires before the first program of a scene has been set. A *cleared* program counts as well:
     * the setters store a NULL set as "no program" (see `gxm_set_vertex_program`), so this fires
     * for the engine's no-material path too. Before accepting the count, find out *why* a program
     * was missing - eleven refusals a frame on the ship preview were a full program table, not
     * optional parts (ANOM-046). */
    if (vertex_program == 0 || fragment_program == 0) {
        null_program_draws++;
        return GXM_ERROR_NULL_PROGRAM;
    }

    /* A draw whose index buffer lies outside every region the guest declared GPU-visible cannot be
     * resolved by the renderer: its own table (`VKState::mapped_memories`) has no buffer covering
     * the address, so it logs "Buffer at address X is not mapped" and draws nothing for it. That is
     * a *guest* pointer question - the engine built an index list somewhere it never declared (a
     * heap address 0x10000000 below its own pool, in the attract race's first frames, ANOM-047) -
     * so the answer is the caller, not a workaround here. Counted and named, once per site. */
    {
        const u32 index_size = (index_type == 0) ? 2u : 4u;
        /* `index_count == 0` with a NULL pointer is the precomputed-draw path, not a buffer. */
        if (index_count != 0 && !gpu_region_covers(index_data, (u64)index_count * index_size)) {
            if (off_region_index_draws < 8) {
                fprintf(stderr, "gxm: draw with an index buffer outside the declared GPU regions: "
                                "0x%08x, %u indices (caller 0x%08x)\n", index_data, index_count,
                        hle_caller_lr());
            }
            off_region_index_draws++;
        }
    }

    if (skip_draw_program(fragment_program) || skip_draw_index_count(index_count)) {
        return 0;
    }

    /* `W2048_TRACE_VERTEX_DUMP=<index count>`: the first indices of the matching draw and the
     * vertices they name, decoded as the patched program's first attribute. A stretched triangle
     * that is not a matrix problem (that one `W2048_TRACE_UBO_FULL` prints) is a vertex the draw
     * reads from the wrong place, and the only way to tell is to look at the bytes it reads. The
     * draw is named by its index count for the reason `W2048_SKIP_DRAW_INDICES` states: addresses
     * move between runs, guest content does not. */
    {
        static long dump_indices = -2;
        static int dump_hits = 0;
        if (dump_indices == -2) {
            const char* value = getenv("W2048_TRACE_VERTEX_DUMP");
            dump_indices = (value != NULL && value[0] != '\0') ? strtol(value, NULL, 0) : -1;
        }
        if (dump_indices >= 0 && (u32)dump_indices == index_count && dump_hits < 3) {
            dump_hits++;
            const GxmPatchedVertexProgram* vprog = find_patched_vertex_program(vertex_program);
            fprintf(stderr, "vertex-dump: indices=0x%08x count=%u vertex_program=0x%08x\n",
                    index_data, index_count, vertex_program);
            if (vprog != NULL && vprog->attribute_count > 0) {
                u16 stride = (vprog->stream_count > 0)
                                 ? (u16)(vprog->streams[0] | (vprog->streams[1] << 8)) : 0;
                fprintf(stderr, "vertex-dump: stride=%u stream0=0x%08x\n", stride,
                        stream_source[0]);
                for (u32 index = 0; index < 12 && index < index_count; index++) {
                    u32 element = 0;
                    if (guest_ok(index_data + index * 2, 2)) {
                        element = (u32)((memory[index_data + index * 2]) |
                                        (memory[index_data + index * 2 + 1] << 8));
                    }
                    fprintf(stderr, "vertex-dump:   idx[%u]=%u", index, element);
                    if (index < 8 && stride > 0 && guest_ok(stream_source[0] + element * stride, stride)) {
                        const u8* vertex = memory + stream_source[0] + element * stride;
                        fprintf(stderr, " bytes=");
                        for (u32 byte = 0; byte < stride; byte++) {
                            fprintf(stderr, "%02x", vertex[byte]);
                        }
                    }
                    fprintf(stderr, "\n");
                }
                /* Which stride does the buffer actually have? For each candidate, the bounding box
                 * of the F32x3 at offset 0 over every vertex the indices name: the right stride is
                 * the one whose box is a mesh and whose positions are all finite. */
                for (u32 candidate = 12; candidate <= 64; candidate += 4) {
                    float lo[3] = {1e30f, 1e30f, 1e30f};
                    float hi[3] = {-1e30f, -1e30f, -1e30f};
                    u32 finite = 0, counted = 0;
                    for (u32 index = 0; index < index_count; index++) {
                        u32 element = 0;
                        if (guest_ok(index_data + index * 2, 2)) {
                            element = (u32)((memory[index_data + index * 2]) |
                                            (memory[index_data + index * 2 + 1] << 8));
                        }
                        const u32 at = stream_source[0] + element * candidate;
                        if (stride == 0 || !guest_ok(at, 12)) {
                            continue;
                        }
                        float v[3];
                        memcpy(v, memory + at, 12);
                        counted++;
                        int ok = 1;
                        for (int axis = 0; axis < 3; axis++) {
                            if (!(v[axis] > -1000.0f && v[axis] < 1000.0f)) {
                                ok = 0;
                            }
                        }
                        if (!ok) {
                            continue;
                        }
                        finite++;
                        for (int axis = 0; axis < 3; axis++) {
                            if (v[axis] < lo[axis]) lo[axis] = v[axis];
                            if (v[axis] > hi[axis]) hi[axis] = v[axis];
                        }
                    }
                    fprintf(stderr, "vertex-dump: stride=%2u sane=%u/%u box=(%.3f %.3f %.3f)\n",
                            candidate, finite, counted,
                            (double)(hi[0] - lo[0]), (double)(hi[1] - lo[1]),
                            (double)(hi[2] - lo[2]));
                }
            }
        }
    }

    corrupt_check_draw(context, vstate, fstate, stream_source, vertex_program, fragment_program,
                       primitive_type, index_type, index_data, index_count, instance_count);

    emit_resolved_programs(context, vertex_program, fragment_program);

    if (gxm_emit_active()) {
        GxmPatchedVertexProgram* vp = find_patched_vertex_program(vertex_program);
        GxmPatchedFragmentProgram* fp = find_patched_fragment_program(fragment_program);

        if (vp != NULL) {
            for (u32 b = 0; b < GXM_UNIFORM_BUFFERS; b++) {
                u32 ubo_addr = (vstate != NULL && vstate->kind == 0) ? vstate->uniform_buffers[b] : context->vertex_uniforms[b];
                if ((context->vert_uniforms_dirty & (1u << b)) || ubo_addr != context->bound_vertex_uniforms[b]) {
                    context->bound_vertex_uniforms[b] = ubo_addr;
                    if (ubo_addr != 0 && guest_ok(ubo_addr, 16)) {
                        u32 size = (b == 0) ? gxm_program_get_default_uniform_buffer_size(vp->gxp_address) : 4096;
                        if (size == 0) size = 4096;
                        u32 padded_size = (size + 15u) & ~15u;

                        if (b == 0 && trace_ubo_enabled()) {
                            u32 w0 = guest_ok(ubo_addr + 0, 4) ? load32(ubo_addr + 0) : 0;
                            u32 w1 = guest_ok(ubo_addr + 4, 4) ? load32(ubo_addr + 4) : 0;
                            u32 w2 = guest_ok(ubo_addr + 8, 4) ? load32(ubo_addr + 8) : 0;
                            u32 w3 = guest_ok(ubo_addr + 12, 4) ? load32(ubo_addr + 12) : 0;
                            fprintf(stderr, "ubo-trace: draw-vert-ubo addr=0x%08x size=%u w0=%08x w1=%08x w2=%08x w3=%08x\n",
                                    ubo_addr, padded_size, w0, w1, w2, w3);
                            static int trace_ubo_full = -1;
                            if (trace_ubo_full < 0) {
                                const char* value = getenv("W2048_TRACE_UBO_FULL");
                                trace_ubo_full = (value != NULL && value[0] != '\0' && value[0] != '0') ? 1 : 0;
                            }
                            if (trace_ubo_full) {
                                for (u32 offset = 0; offset + 4 <= padded_size && offset < 256; offset += 16) {
                                    fprintf(stderr, "ubo-trace:   +%02x:", offset);
                                    for (u32 word = 0; word < 4; word++) {
                                        u32 bits = guest_ok(ubo_addr + offset + word * 4, 4)
                                                       ? load32(ubo_addr + offset + word * 4) : 0;
                                        float as_float;
                                        memcpy(&as_float, &bits, 4);
                                        fprintf(stderr, " %08x(%.6g)", bits, (double)as_float);
                                    }
                                    fprintf(stderr, "\n");
                                }
                            }
                        }

                        u8 ubo_cmd[32];
                        memset(ubo_cmd, 0, sizeof ubo_cmd);
                        u16 ubo_state = 14; /* UniformBuffer */
                        u8 is_vert = 1;
                        s32 block = (s32)b;
                        memcpy(ubo_cmd + 0, &ubo_state, 2);
                        memcpy(ubo_cmd + 2, &ubo_addr, 4);
                        memcpy(ubo_cmd + 6, &is_vert, 1);
                        memcpy(ubo_cmd + 7, &block, 4);
                        memcpy(ubo_cmd + 11, &padded_size, 4);
                        gxm_capture_uniform_block(ubo_cmd, ubo_addr, padded_size);
                    }
                    context->vert_uniforms_dirty &= ~(1u << b);
                }
            }
            if (context->was_vert_default_uniform_reserved) {
                u32 size = gxm_program_get_default_uniform_buffer_size(vp->gxp_address);
                context->vertex_ring_buffer_used += (size != 0 ? size : 4096);
                context->was_vert_default_uniform_reserved = 0;
            }
        }

        if (fp != NULL) {
            for (u32 b = 0; b < GXM_UNIFORM_BUFFERS; b++) {
                u32 ubo_addr = (fstate != NULL && fstate->kind == 1) ? fstate->uniform_buffers[b] : context->fragment_uniforms[b];
                if ((context->frag_uniforms_dirty & (1u << b)) || ubo_addr != context->bound_fragment_uniforms[b]) {
                    context->bound_fragment_uniforms[b] = ubo_addr;
                    if (ubo_addr != 0 && guest_ok(ubo_addr, 16)) {
                        u32 size = (b == 0) ? gxm_program_get_default_uniform_buffer_size(fp->gxp_address) : 4096;
                        if (size == 0) size = 4096;
                        u32 padded_size = (size + 15u) & ~15u;

                        if (b == 0 && trace_ubo_enabled()) {
                            u32 w0 = guest_ok(ubo_addr + 0, 4) ? load32(ubo_addr + 0) : 0;
                            u32 w1 = guest_ok(ubo_addr + 4, 4) ? load32(ubo_addr + 4) : 0;
                            u32 w2 = guest_ok(ubo_addr + 8, 4) ? load32(ubo_addr + 8) : 0;
                            u32 w3 = guest_ok(ubo_addr + 12, 4) ? load32(ubo_addr + 12) : 0;
                            fprintf(stderr, "ubo-trace: draw-frag-ubo addr=0x%08x size=%u w0=%08x w1=%08x w2=%08x w3=%08x\n",
                                    ubo_addr, padded_size, w0, w1, w2, w3);
                        }

                        u8 ubo_cmd[32];
                        memset(ubo_cmd, 0, sizeof ubo_cmd);
                        u16 ubo_state = 14; /* UniformBuffer */
                        u8 is_vert = 0;
                        s32 block = (s32)b;
                        memcpy(ubo_cmd + 0, &ubo_state, 2);
                        memcpy(ubo_cmd + 2, &ubo_addr, 4);
                        memcpy(ubo_cmd + 6, &is_vert, 1);
                        memcpy(ubo_cmd + 7, &block, 4);
                        memcpy(ubo_cmd + 11, &padded_size, 4);
                        gxm_capture_uniform_block(ubo_cmd, ubo_addr, padded_size);
                    }
                    context->frag_uniforms_dirty &= ~(1u << b);
                }
            }
            if (context->was_frag_default_uniform_reserved) {
                u32 size = gxm_program_get_default_uniform_buffer_size(fp->gxp_address);
                context->fragment_ring_buffer_used += (size != 0 ? size : 4096);
                context->was_frag_default_uniform_reserved = 0;
            }
        }

        for (u32 idx = 0; idx < GXM_TEXTURE_UNITS; idx++) {
            const int from_vstate =
                vstate != NULL && vstate->kind == 0 && vstate->textures_dirty && vstate->textures[idx] != 0;
            u32 vtex_addr = from_vstate ? vstate->textures[idx] : context->vertex_textures[idx];
            if ((context->vert_textures_dirty & (1u << idx)) || vtex_addr != context->bound_vertex_textures[idx]) {
                context->bound_vertex_textures[idx] = vtex_addr;
                const u8* const vbytes = from_vstate ? vstate->texture_data[idx]
                                                     : context->vertex_texture_data[idx];
                if (vtex_addr != 0 && texture_plausible("vertex", 16 + idx, vtex_addr, vbytes)) {
                    u8 tex_cmd[32];
                    memset(tex_cmd, 0, sizeof tex_cmd);
                    u16 tex_state = 9; /* Texture */
                    u32 tex_idx = 16 + idx;
                    memcpy(tex_cmd + 0, &tex_state, 2);
                    memcpy(tex_cmd + 2, &tex_idx, 4);
                    memcpy(tex_cmd + 6, vbytes, 16);
                    gxm_capture_texture(tex_cmd + 6);
                    gxm_capture_push_raw(9, 0, tex_cmd);
                }
                context->vert_textures_dirty &= ~(1u << idx);
            }
            const int from_fstate =
                fstate != NULL && fstate->kind == 1 && fstate->textures_dirty && fstate->textures[idx] != 0;
            u32 ftex_addr = from_fstate ? fstate->textures[idx] : context->fragment_textures[idx];
            if ((context->frag_textures_dirty & (1u << idx)) || ftex_addr != context->bound_fragment_textures[idx]) {
                context->bound_fragment_textures[idx] = ftex_addr;
                const u8* const fbytes = from_fstate ? fstate->texture_data[idx]
                                                     : context->fragment_texture_data[idx];
                if (ftex_addr != 0 && texture_plausible("fragment", idx, ftex_addr, fbytes)) {
                    u8 tex_cmd[32];
                    memset(tex_cmd, 0, sizeof tex_cmd);
                    u16 tex_state = 9; /* Texture */
                    u32 tex_idx = idx;
                    memcpy(tex_cmd + 0, &tex_state, 2);
                    memcpy(tex_cmd + 2, &tex_idx, 4);
                    memcpy(tex_cmd + 6, fbytes, 16);
                    gxm_capture_texture(tex_cmd + 6);
                    gxm_capture_push_raw(9, 0, tex_cmd);
                }
                context->frag_textures_dirty &= ~(1u << idx);
            }
        }

        const bool need_capture_bytes = gxm_capture_is_active();
        if (!need_capture_bytes) {
            u32 stream_used = 0;
            if (vp != NULL) {
                for (u32 a = 0; a < vp->attribute_count; a++) {
                    u8* attr_ptr = vp->attributes + a * 8;
                    u16 streamIndex = *(u16*)(attr_ptr + 0);
                    if (streamIndex < vp->stream_count && streamIndex < GXM_STREAMS) {
                        stream_used |= (1u << streamIndex);
                    }
                }
            }
            for (u32 s = 0; s < GXM_STREAMS; s++) {
                if (stream_used & (1u << s)) {
                    u32 s_addr = stream_source[s];
                    if (s_addr != 0) {
                        u8 vs_cmd[32];
                        memset(vs_cmd, 0, sizeof vs_cmd);
                        u16 vs_state = 11; /* VertexStream */
                        uint64_t s_idx_64 = s;
                        uint64_t s_len_64 = 0;
                        memcpy(vs_cmd + 0, &vs_state, 2);
                        memcpy(vs_cmd + 2, &s_addr, 4);
                        memcpy(vs_cmd + 6, &s_idx_64, 8);
                        memcpy(vs_cmd + 14, &s_len_64, 8);
                        gxm_capture_push_raw(9, 0, vs_cmd);
                    }
                }
            }

            if (gxm_live_verify_on()) {
                /* Verify mode: declare what the renderer will read when this Draw executes (the stream
                 * lengths are the renderer's own formula, scene.cpp, as in the capture branch below). */
                u32 max_index = 0;
                if (index_data != 0 && index_count > 0) {
                    if (index_type == 0 /* U16 */ && guest_ok(index_data, index_count * 2)) {
                        const u16* idx_ptr = (const u16*)(memory + index_data);
                        for (u32 i = 0; i < index_count; i++) {
                            if (idx_ptr[i] > max_index) max_index = idx_ptr[i];
                        }
                    } else if (index_type != 0 && guest_ok(index_data, index_count * 4)) {
                        const u32* idx_ptr = (const u32*)(memory + index_data);
                        for (u32 i = 0; i < index_count; i++) {
                            if (idx_ptr[i] > max_index) max_index = idx_ptr[i];
                        }
                    }
                    const u32 idx_bytes = index_count * (index_type == 0 ? 2u : 4u);
                    if (guest_ok(index_data, idx_bytes)) {
                        gxm_live_verify_note(1, index_data, idx_bytes);
                    }
                }
                size_t vlen[GXM_STREAMS];
                memset(vlen, 0, sizeof vlen);
                if (vp != NULL) {
                    for (u32 a = 0; a < vp->attribute_count; a++) {
                        u8* attr_ptr = vp->attributes + a * 8;
                        u16 streamIndex = *(u16*)(attr_ptr + 0);
                        u16 offset = *(u16*)(attr_ptr + 2);
                        u8 format = attr_ptr[4];
                        u8 componentCount = attr_ptr[5];
                        if (streamIndex < vp->stream_count && streamIndex < GXM_STREAMS) {
                            u8* strm_ptr = vp->streams + streamIndex * 4;
                            u16 stride = *(u16*)(strm_ptr + 0);
                            u16 indexSource = *(u16*)(strm_ptr + 2);
                            u32 attr_size = get_attribute_format_size(format) * componentCount;
                            size_t passed = (indexSource >= 2) ? ((instance_count > 0 ? (instance_count - 1) : 0) * stride) : ((size_t)max_index * stride);
                            size_t len = offset + passed + attr_size;
                            if (len > vlen[streamIndex]) vlen[streamIndex] = len;
                        }
                    }
                }
                for (u32 s = 0; s < GXM_STREAMS; s++) {
                    if (vlen[s] != 0 && stream_source[s] != 0 && guest_ok(stream_source[s], (u32)vlen[s])) {
                        gxm_live_verify_note(0, stream_source[s], (u32)vlen[s]);
                    }
                }
                for (u32 idx = 0; idx < GXM_TEXTURE_UNITS; idx++) {
                    const int vfrom = vstate != NULL && vstate->kind == 0 && vstate->textures_dirty && vstate->textures[idx] != 0;
                    const u32 vtex = vfrom ? vstate->textures[idx] : context->vertex_textures[idx];
                    const u8* const vdesc = vfrom ? vstate->texture_data[idx] : context->vertex_texture_data[idx];
                    const int ffrom = fstate != NULL && fstate->kind == 1 && fstate->textures_dirty && fstate->textures[idx] != 0;
                    const u32 ftex = ffrom ? fstate->textures[idx] : context->fragment_textures[idx];
                    const u8* const fdesc = ffrom ? fstate->texture_data[idx] : context->fragment_texture_data[idx];
                    u32 taddr = 0, tbytes = 0;
                    if (vtex != 0 && vdesc != NULL && gxm_texture_range(vdesc, &taddr, &tbytes) && guest_ok(taddr, tbytes) && !verify_is_surface_data(taddr)) {
                        gxm_live_verify_note(2, taddr, tbytes);
                    }
                    if (ftex != 0 && fdesc != NULL && gxm_texture_range(fdesc, &taddr, &tbytes) && guest_ok(taddr, tbytes) && !verify_is_surface_data(taddr)) {
                        gxm_live_verify_note(2, taddr, tbytes);
                    }
                }
            }

            u8 draw_cmd[32];
            memset(draw_cmd, 0, sizeof draw_cmd);
            memcpy(draw_cmd + 0, &primitive_type, 4);
            memcpy(draw_cmd + 4, &index_type, 4);
            memcpy(draw_cmd + 8, &index_data, 4);
            memcpy(draw_cmd + 12, &index_count, 4);
            memcpy(draw_cmd + 16, &instance_count, 4);
            gxm_capture_push_raw(4, 0, draw_cmd);
        } else {
            u32 max_index = 0;
            if (index_data != 0 && index_count > 0) {
                if (index_type == 0 /* U16 */ && guest_ok(index_data, index_count * 2)) {
                    const u16* idx_ptr = (const u16*)(memory + index_data);
                    for (u32 i = 0; i < index_count; i++) {
                        if (idx_ptr[i] > max_index) max_index = idx_ptr[i];
                    }
                } else if (guest_ok(index_data, index_count * 4)) {
                    const u32* idx_ptr = (const u32*)(memory + index_data);
                    for (u32 i = 0; i < index_count; i++) {
                        if (idx_ptr[i] > max_index) max_index = idx_ptr[i];
                    }
                }
            }

            u32 stream_used = 0;
            size_t max_data_length[GXM_STREAMS];
            memset(max_data_length, 0, sizeof max_data_length);

            if (vp != NULL) {
                for (u32 a = 0; a < vp->attribute_count; a++) {
                    u8* attr_ptr = vp->attributes + a * 8;
                    u16 streamIndex = *(u16*)(attr_ptr + 0);
                    u16 offset = *(u16*)(attr_ptr + 2);
                    u8 format = attr_ptr[4];
                    u8 componentCount = attr_ptr[5];

                    if (streamIndex < vp->stream_count && streamIndex < GXM_STREAMS) {
                        u8* strm_ptr = vp->streams + streamIndex * 4;
                        u16 stride = *(u16*)(strm_ptr + 0);
                        u16 indexSource = *(u16*)(strm_ptr + 2);

                        u32 attr_size = get_attribute_format_size(format) * componentCount;
                        size_t data_passed_length = (indexSource >= 2) ? ((instance_count > 0 ? (instance_count - 1) : 0) * stride) : (max_index * stride);
                        size_t data_length = offset + data_passed_length + attr_size;
                        if (data_length > max_data_length[streamIndex]) {
                            max_data_length[streamIndex] = data_length;
                        }
                        stream_used |= (1u << streamIndex);
                    }
                }
            }

            for (u32 s = 0; s < GXM_STREAMS; s++) {
                if (stream_used & (1u << s)) {
                    u32 s_addr = stream_source[s];
                    size_t s_len = max_data_length[s];
                    if (s_addr != 0) {
                        u8 vs_cmd[32];
                        memset(vs_cmd, 0, sizeof vs_cmd);
                        u16 vs_state = 11; /* VertexStream */
                        uint64_t s_idx_64 = s;
                        uint64_t s_len_64 = s_len;
                        memcpy(vs_cmd + 0, &vs_state, 2);
                        memcpy(vs_cmd + 2, &s_addr, 4);
                        memcpy(vs_cmd + 6, &s_idx_64, 8);
                        memcpy(vs_cmd + 14, &s_len_64, 8);
                        gxm_capture_push_raw(9, 0, vs_cmd);
                    }
                }
            }

            if (index_data != 0 && index_count > 0) {
                u32 idx_bytes = index_count * (index_type == 0 ? 2 : 4);
                gxm_capture_range(index_data, idx_bytes, 1);
            }

            u32 active_count = 0;
            for (u32 s = 0; s < GXM_STREAMS; s++) {
                if ((stream_used & (1u << s)) && stream_source[s] != 0 && max_data_length[s] > 0) {
                    active_count++;
                }
            }

            u32 draw_aux_size = 4;
            for (u32 s = 0; s < GXM_STREAMS; s++) {
                if ((stream_used & (1u << s)) && stream_source[s] != 0 && max_data_length[s] > 0) {
                    draw_aux_size += 8 + (u32)max_data_length[s];
                }
            }

            u8* draw_aux = (u8*)malloc(draw_aux_size);
            if (draw_aux != NULL) {
                memcpy(draw_aux, &active_count, 4);
                u32 offset = 4;
                for (u32 s = 0; s < GXM_STREAMS; s++) {
                    if ((stream_used & (1u << s)) && stream_source[s] != 0 && max_data_length[s] > 0) {
                        u32 s_addr = stream_source[s];
                        u32 s_size = (u32)max_data_length[s];
                        memcpy(draw_aux + offset, &s_addr, 4);
                        memcpy(draw_aux + offset + 4, &s_size, 4);
                        offset += 8;
                        if (guest_ok(s_addr, s_size)) {
                            memcpy(draw_aux + offset, memory + s_addr, s_size);
                        } else {
                            memset(draw_aux + offset, 0, s_size);
                        }
                        offset += s_size;
                        gxm_capture_range(s_addr, s_size, 1);
                    }
                }

                u8 draw_cmd[32];
                memset(draw_cmd, 0, sizeof draw_cmd);
                memcpy(draw_cmd + 0, &primitive_type, 4);
                memcpy(draw_cmd + 4, &index_type, 4);
                memcpy(draw_cmd + 8, &index_data, 4);
                memcpy(draw_cmd + 12, &index_count, 4);
                memcpy(draw_cmd + 16, &instance_count, 4);

                gxm_capture_push_typed(4, 0, 8, draw_cmd, draw_aux, draw_aux_size);
                free(draw_aux);
            }
        }
    }
    return 0;
}

/* `W2048_TRACE_DRAW_THREAD=1`: which guest thread issued each draw.
 *
 * The question it answers is whether a draw *order* difference between this build and the emulator can
 * be a real divergence or is expected reordering. Both builds run the same guest code, so the order of
 * `sceGxmDraw` calls is the guest's and must be identical given identical guest state - unless the game
 * issues draws from more than one thread, in which case interleaving may legitimately differ and only a
 * per-frame multiset (the per-draw digest) is comparable. One thread here means any difference is real,
 * and nothing has to be added to the emulator's recorder before its one-shot recording. */
static void trace_draw_thread(u32 index_count, u32 instances) {
    static int enabled = -1;
    if (enabled < 0) {
        const char* const env = getenv("W2048_TRACE_DRAW_THREAD");
        enabled = (env != NULL && *env != '\0' && env[0] != '0') ? 1 : 0;
    }
    if (!enabled) return;
    static unsigned long long ordinal = 0;
    GuestThread* const thread = guest_thread_current();
    fprintf(stderr, "draw-thread: draw %llu thread 0x%08x %s indices %u instances %u\n",
            ++ordinal, thread != NULL ? thread->id : 0,
            (thread != NULL && thread->name[0] != 0) ? thread->name : "(unnamed)",
            index_count, instances);
}

u32 gxm_draw(u32 context, u32 primitive_type, u32 index_type, u32 index_data, u32 index_count) {
    draw_boundary_calls++;
    GxmContext* found = find_context(context);
    if (found == NULL) {
        return GXM_ERROR_INVALID_POINTER;
    }
    /* `indexData` is a guest address, and the renderer resolves it through its own mappings: a zero
     * one reads as the start of the memory region, so the index upload treats whatever is there as
     * geometry (a live attract run with the race loop running and no track geometry faulted inside
     * Vita3K's `scene.cpp` on 0x0). The SDK names the answer for a NULL pointer argument
     * (`SCE_GXM_ERROR_INVALID_POINTER`, gxm/context.h) and a zero count draws nothing, so both are
     * dropped here - and counted, because on a screen that should draw this is a missing asset,
     * not an empty pass (ANOM-047). */
    if (index_data == 0) {
        null_index_draws++;
        return GXM_ERROR_INVALID_POINTER;
    }
    if (index_count == 0) {
        empty_index_draws++;
        return 0;
    }
    trace_draw_thread(index_count, 1);
    return record_draw(found, primitive_type, index_type, index_data, index_count, 1, 0, NULL);
}
u32 gxm_draw_instanced(u32 context, u32 primitive_type, u32 index_type, u32 index_data,
                       u32 index_count, u32 index_wrap) {
    draw_boundary_calls++;
    GxmContext* found = find_context(context);
    if (found == NULL) {
        return GXM_ERROR_INVALID_POINTER;
    }
    if (index_data == 0) {
        null_index_draws++;
        return GXM_ERROR_INVALID_POINTER;
    }
    if (index_count == 0) {
        empty_index_draws++;
        return 0;
    }
    u32 count = (index_wrap != 0 && index_wrap <= index_count) ? index_wrap : index_count;
    u32 instances = (index_wrap != 0 && index_wrap <= index_count) ? (index_count / index_wrap) : 1;
    trace_draw_thread(count, instances);
    return record_draw(found, primitive_type, index_type, index_data, count, instances, 0, NULL);
}

u32 gxm_draw_precomputed(u32 context, u32 precomputed_draw) {
    draw_boundary_calls++;
    GxmContext* found = find_context(context);
    if (found == NULL) {
        return GXM_ERROR_INVALID_POINTER;
    }
    GxmPrecomputed* const entry = find_precomputed(precomputed_draw);
    if (entry == NULL || entry->kind != 2) {
        return GXM_ERROR_INVALID_POINTER;
    }
    /* The handle carries the geometry: `...SetParams` put the primitive type, index format, index
     * data and count there and `...SetAllVertexStreams` the streams. Ignoring it recorded a draw with
     * count 0 - a legal no-op - which is exactly what the trace showed: 74 % of the race's draws were
     * empty, on both the attract and the campaign route, while the reference issued none. */
    if (entry->index_data == 0) {
        null_index_draws++;
        return GXM_ERROR_INVALID_POINTER;
    }
    if (entry->index_count == 0) {
        empty_index_draws++;
        return 0;
    }
    return record_draw(found, entry->primitive_type, entry->index_type, entry->index_data,
                       entry->index_count, entry->instance_count != 0 ? entry->instance_count : 1, 1,
                       entry);
}

u32 gxm_draw_recorded_count(void) { return draw_calls; }
u32 gxm_get_display_callbacks(void) { return display_callbacks; }

u32 gxm_finish(u32 context) {
    CENSUS_BARRIER(CEN_FINISH);
    (void)context;
    /* Everything is CPU-side here, so there is nothing outstanding to wait for. */
    return 0;
}

/* ------------------------------------------------------------------ textures */

/* SCE_GXM_TEXTURE_*_TYPE: what the accessors and the backend need to know about how the
 * pixels are laid out. */
/* W2048_TRACE_LOADCENSUS: per-load init calls that hit an existing key vs created a new one, by guest zone. */
static struct { unsigned hit, fresh; unsigned zone_fresh[6]; u32 sample[4]; } tex_census;
static void tex_census_note(u32 a, int hit) {
    if (hit) { tex_census.hit++; return; }
    tex_census.fresh++;
    int z = a >= GUEST_HLE_HEAP_BASE && a < GUEST_HLE_HEAP_BASE + GUEST_HLE_HEAP_SIZE ? 0
          : a >= GUEST_MEMBLOCK_BASE && a < GUEST_MEMBLOCK_BASE + GUEST_MEMBLOCK_SIZE ? 1
          : a >= GUEST_GXM_OBJECT_BASE && a < GUEST_GXM_OBJECT_BASE + GUEST_GXM_OBJECT_SIZE ? 2
          : a >= GUEST_TLS_BASE && a < GUEST_TLS_BASE + GUEST_TLS_SIZE ? 3 : 4;
    tex_census.zone_fresh[z]++;
    if (tex_census.fresh <= 4) tex_census.sample[tex_census.fresh - 1] = a;
}

u32 gxm_texture_init_linear(u32 texture, u32 data, u32 format, u32 width, u32 height,
                            u32 mip_count) {
    if (texture == 0) {
        return GXM_ERROR_INVALID_POINTER;
    }
    GxmTexture* entry = find_texture(texture);
    tex_census_note(texture, entry != NULL);
    if (entry == NULL) {
        entry = (GxmTexture*)table_alloc(textures, textures_capacity, sizeof textures[0],
                                         texture);
        if (entry == NULL && textures_sweep_stale() >= textures_capacity / 8) {
            entry = (GxmTexture*)table_alloc(textures, textures_capacity, sizeof textures[0], texture);
        }
        if (entry == NULL && textures_reserve(textures_capacity + 1)) {
            entry = (GxmTexture*)table_alloc(textures, textures_capacity, sizeof textures[0],
                                             texture);
        }
        texture_generation++;             /* a "not in the table" answer is stale now */
        if (entry != NULL) {
            const u32 g = texture >> 12;
            texture_page_bits[g >> 5] |= 1u << (g & 31);
        }
    }
    if (entry == NULL) {
        return GXM_ERROR_OUT_OF_MEMORY;
    }
    entry->data = data;
    entry->format = format;
    entry->width = width;
    entry->height = height;
    entry->mip_count = mip_count;
    entry->type = SCE_GXM_TEXTURE_LINEAR;
    entry->stride = 0;
    init_texture_guest(texture, data, format, width, height, mip_count, SCE_GXM_TEXTURE_LINEAR);
    return 0;
}

u32 gxm_texture_init_linear_strided(u32 texture, u32 data, u32 format, u32 width, u32 height,
                                    u32 stride_in_bytes) {
    const u32 result = gxm_texture_init_linear(texture, data, format, width, height, 1);
    GxmTexture* entry = find_texture(texture);
    if (entry != NULL) {
        entry->stride = stride_in_bytes;
        entry->type = SCE_GXM_TEXTURE_LINEAR_STRIDED;
    }
    init_texture_linear_strided_guest(texture, data, format, width, height, stride_in_bytes);
    return result;
}

u32 gxm_texture_init_swizzled(u32 texture, u32 data, u32 format, u32 width, u32 height,
                              u32 mip_count) {
    const u32 result = gxm_texture_init_linear(texture, data, format, width, height, mip_count);
    GxmTexture* entry = find_texture(texture);
    if (entry != NULL) {
        entry->type = SCE_GXM_TEXTURE_SWIZZLED;
    }
    init_texture_guest(texture, data, format, width, height, mip_count, SCE_GXM_TEXTURE_SWIZZLED);
    return result;
}

u32 gxm_texture_init_swizzled_arbitrary(u32 texture, u32 data, u32 format, u32 width,
                                        u32 height, u32 mip_count, u32 swizzle) {
    (void)swizzle;
    return gxm_texture_init_linear(texture, data, format, width, height, mip_count);
}

u32 gxm_texture_init_cube(u32 texture, u32 data, u32 format, u32 width, u32 mip_count) {
    const u32 result = gxm_texture_init_linear(texture, data, format, width, width, mip_count);
    GxmTexture* entry = find_texture(texture);
    if (entry != NULL) {
        entry->type = SCE_GXM_TEXTURE_CUBE;
    }
    init_texture_guest(texture, data, format, width, width, mip_count, SCE_GXM_TEXTURE_CUBE);
    return result;
}

u32 gxm_texture_init_cube_arbitrary(u32 texture, u32 data, u32 format, u32 width, u32 mip_count,
                                    u32 swizzle) {
    (void)swizzle;
    return gxm_texture_init_cube(texture, data, format, width, mip_count);
}

u32 gxm_texture_init_tiled(u32 texture, u32 data, u32 format, u32 width, u32 height,
                           u32 mip_count) {
    const u32 result = gxm_texture_init_linear(texture, data, format, width, height, mip_count);
    GxmTexture* entry = find_texture(texture);
    if (entry != NULL) {
        entry->type = SCE_GXM_TEXTURE_TILED;
    }
    init_texture_guest(texture, data, format, width, height, mip_count, SCE_GXM_TEXTURE_TILED);
    return result;
}

/* The descriptor in guest memory, for the getters. The SDK's texture-init functions are inline
 * in its headers, so a texture the game built itself never passes through this layer: the table
 * cannot answer for it, and the descriptor the game wrote is the only truth there is. This used to
 * return 0 for those, which is how the game came to build render targets sized from a texture it
 * believed was 0x0 (measured: 4,199 of these on one run). */
static const SceGxmTextureGuest* guest_texture(u32 texture) {
    if (memory == NULL || !guest_ok(texture, sizeof(SceGxmTextureGuest))) {
        return NULL;
    }
    return (const SceGxmTextureGuest*)(memory + texture);
}

static int texture_is_power_of_two_sized(const SceGxmTextureGuest* t) {
    /* Swizzled and cube textures store their dimensions as log2; every other type stores size-1. */
    return t->type == (SCE_GXM_TEXTURE_SWIZZLED >> 29) || t->type == (SCE_GXM_TEXTURE_CUBE >> 29);
}

u32 gxm_texture_get_data(u32 texture) {
    const GxmTexture* entry = find_texture(texture);
    if (entry != NULL) {
        return entry->data;
    }
    const SceGxmTextureGuest* const t = guest_texture(texture);
    return t != NULL ? (t->data_addr << 2) : 0;
}

u32 gxm_texture_get_format(u32 texture) {
    const GxmTexture* entry = find_texture(texture);
    if (entry != NULL) {
        return entry->format;
    }
    const SceGxmTextureGuest* const t = guest_texture(texture);
    if (t == NULL) {
        return 0;
    }
    return (t->base_format << 24) | (t->swizzle_format << 12) | (t->format0 ? 0x80000000u : 0);
}

u32 gxm_texture_get_width(u32 texture) {
    const GxmTexture* entry = find_texture(texture);
    if (entry != NULL) {
        return entry->width;
    }
    const SceGxmTextureGuest* const t = guest_texture(texture);
    if (t == NULL) {
        return 0;
    }
    return texture_is_power_of_two_sized(t) ? (1u << t->width_base2) : (t->width + 1);
}

u32 gxm_texture_get_height(u32 texture) {
    const GxmTexture* entry = find_texture(texture);
    if (entry != NULL) {
        return entry->height;
    }
    const SceGxmTextureGuest* const t = guest_texture(texture);
    if (t == NULL) {
        return 0;
    }
    return texture_is_power_of_two_sized(t) ? (1u << t->height_base2) : (t->height + 1);
}

u32 gxm_texture_get_mip_count(u32 texture) {
    const GxmTexture* entry = find_texture(texture);
    if (entry != NULL) {
        return entry->mip_count;
    }
    const SceGxmTextureGuest* const t = guest_texture(texture);
    return t != NULL ? ((t->mip_count + 1) & 0xF) : 0;
}

/* The four texture fields that a linear-strided texture reuses for its byte stride cannot be set (or
 * read) on one: Vita3K refuses, and so must we, or the setter silently rewrites the stride. */
static int texture_is_linear_strided(u32 texture) {
    const SceGxmTextureGuest* const t = guest_texture(texture);
    return t != NULL && t->type == (SCE_GXM_TEXTURE_LINEAR_STRIDED >> 29);
}

u32 gxm_texture_set_data(u32 texture, u32 data) {
    GxmTexture* entry = find_texture(texture);
    if (!guest_ok(texture, sizeof(SceGxmTextureGuest))) {
        return GXM_ERROR_INVALID_POINTER;
    }
    if (entry != NULL) entry->data = data;
    if (guest_ok(texture, sizeof(SceGxmTextureGuest))) {
        SceGxmTextureGuest* t = (SceGxmTextureGuest*)(memory + texture);
        t->data_addr = data >> 2;
    }
    return 0;
}

u32 gxm_texture_set_format(u32 texture, u32 format) {
    GxmTexture* entry = find_texture(texture);
    if (!guest_ok(texture, sizeof(SceGxmTextureGuest))) {
        return GXM_ERROR_INVALID_POINTER;
    }
    if (entry != NULL) entry->format = format;
    if (guest_ok(texture, sizeof(SceGxmTextureGuest))) {
        SceGxmTextureGuest* t = (SceGxmTextureGuest*)(memory + texture);
        t->base_format = (format & 0x1F000000) >> 24;
        t->swizzle_format = (format & 0x7000) >> 12;
        t->format0 = (format & 0x80000000) >> 31;
    }
    return 0;
}

u32 gxm_texture_set_width(u32 texture, u32 width) {
    GxmTexture* entry = find_texture(texture);
    if (!guest_ok(texture, sizeof(SceGxmTextureGuest))) {
        return GXM_ERROR_INVALID_POINTER;
    }
    if (entry != NULL) entry->width = width;
    if (guest_ok(texture, sizeof(SceGxmTextureGuest))) {
        SceGxmTextureGuest* t = (SceGxmTextureGuest*)(memory + texture);
        t->width = width > 0 ? width - 1 : 0;
    }
    return 0;
}

u32 gxm_texture_set_height(u32 texture, u32 height) {
    GxmTexture* entry = find_texture(texture);
    if (!guest_ok(texture, sizeof(SceGxmTextureGuest))) {
        return GXM_ERROR_INVALID_POINTER;
    }
    if (entry != NULL) entry->height = height;
    if (guest_ok(texture, sizeof(SceGxmTextureGuest))) {
        SceGxmTextureGuest* t = (SceGxmTextureGuest*)(memory + texture);
        t->height = height > 0 ? height - 1 : 0;
    }
    return 0;
}

u32 gxm_texture_set_mip_count(u32 texture, u32 mip_count) {
    if (texture_is_linear_strided(texture)) {
        return GXM_ERROR_UNSUPPORTED;
    }
    GxmTexture* entry = find_texture(texture);
    if (!guest_ok(texture, sizeof(SceGxmTextureGuest))) {
        return GXM_ERROR_INVALID_POINTER;
    }
    if (entry != NULL) entry->mip_count = mip_count;
    if (guest_ok(texture, sizeof(SceGxmTextureGuest))) {
        SceGxmTextureGuest* t = (SceGxmTextureGuest*)(memory + texture);
        t->mip_count = (mip_count - 1u) < 15u ? (mip_count - 1u) : 15u;
    }
    return 0;
}

u32 gxm_texture_set_min_filter(u32 texture, u32 filter) {
    if (texture_is_linear_strided(texture)) {
        return GXM_ERROR_UNSUPPORTED;
    }
    GxmTexture* entry = find_texture(texture);
    if (!guest_ok(texture, sizeof(SceGxmTextureGuest))) {
        return GXM_ERROR_INVALID_POINTER;
    }
    if (entry != NULL) entry->min_filter = filter;
    if (guest_ok(texture, sizeof(SceGxmTextureGuest))) {
        SceGxmTextureGuest* t = (SceGxmTextureGuest*)(memory + texture);
        t->min_filter = filter;
    }
    return 0;
}

u32 gxm_texture_set_mag_filter(u32 texture, u32 filter) {
    GxmTexture* entry = find_texture(texture);
    if (!guest_ok(texture, sizeof(SceGxmTextureGuest))) {
        return GXM_ERROR_INVALID_POINTER;
    }
    if (entry != NULL) entry->mag_filter = filter;
    if (guest_ok(texture, sizeof(SceGxmTextureGuest))) {
        SceGxmTextureGuest* t = (SceGxmTextureGuest*)(memory + texture);
        t->mag_filter = filter;
    }
    return 0;
}

u32 gxm_texture_set_mip_filter(u32 texture, u32 filter) {
    if (texture_is_linear_strided(texture)) {
        return GXM_ERROR_UNSUPPORTED;
    }
    GxmTexture* entry = find_texture(texture);
    if (!guest_ok(texture, sizeof(SceGxmTextureGuest))) {
        return GXM_ERROR_INVALID_POINTER;
    }
    if (entry != NULL) entry->mip_filter = filter;
    if (guest_ok(texture, sizeof(SceGxmTextureGuest))) {
        SceGxmTextureGuest* t = (SceGxmTextureGuest*)(memory + texture);
        t->mip_filter = (filter != 0);
    }
    return 0;
}

u32 gxm_texture_set_u_address_mode(u32 texture, u32 mode) {
    GxmTexture* entry = find_texture(texture);
    if (!guest_ok(texture, sizeof(SceGxmTextureGuest))) {
        return GXM_ERROR_INVALID_POINTER;
    }
    if (entry != NULL) entry->u_mode = mode;
    if (guest_ok(texture, sizeof(SceGxmTextureGuest))) {
        SceGxmTextureGuest* t = (SceGxmTextureGuest*)(memory + texture);
        t->uaddr_mode = mode;
    }
    return 0;
}

u32 gxm_texture_set_v_address_mode(u32 texture, u32 mode) {
    GxmTexture* entry = find_texture(texture);
    if (!guest_ok(texture, sizeof(SceGxmTextureGuest))) {
        return GXM_ERROR_INVALID_POINTER;
    }
    if (entry != NULL) entry->v_mode = mode;
    if (guest_ok(texture, sizeof(SceGxmTextureGuest))) {
        SceGxmTextureGuest* t = (SceGxmTextureGuest*)(memory + texture);
        t->vaddr_mode = mode;
    }
    return 0;
}

u32 gxm_texture_set_u_wrap(u32 texture, u32 wrap) {
    GxmTexture* entry = find_texture(texture);
    if (!guest_ok(texture, sizeof(SceGxmTextureGuest))) {
        return GXM_ERROR_INVALID_POINTER;
    }
    if (entry != NULL) entry->u_mode = wrap;
    return 0;
}

u32 gxm_texture_set_v_wrap(u32 texture, u32 wrap) {
    GxmTexture* entry = find_texture(texture);
    if (!guest_ok(texture, sizeof(SceGxmTextureGuest))) {
        return GXM_ERROR_INVALID_POINTER;
    }
    if (entry != NULL) entry->v_mode = wrap;
    return 0;
}

u32 gxm_texture_set_aniso_filter(u32 texture, u32 filter) {
    GxmTexture* entry = find_texture(texture);
    if (!guest_ok(texture, sizeof(SceGxmTextureGuest))) {
        return GXM_ERROR_INVALID_POINTER;
    }
    if (entry != NULL) entry->aniso = filter;
    return 0;
}

u32 gxm_texture_set_lod_bias(u32 texture, u32 bias_bits) {
    if (texture_is_linear_strided(texture)) {
        return GXM_ERROR_UNSUPPORTED;
    }
    GxmTexture* entry = find_texture(texture);
    if (!guest_ok(texture, sizeof(SceGxmTextureGuest))) {
        return GXM_ERROR_INVALID_POINTER;
    }
    if (entry != NULL) entry->lod_bias = bias_bits;
    return 0;
}

/* A texture is normalized unless the guest asks otherwise, and the request is a single bit in
 * control word 3 - the same bit the renderer reads back out of the descriptor when it builds the
 * sampler. It has to be written there, not only into the host entry: the port's renderer takes the
 * descriptor from guest memory (that is the ABI), so a setter that only touched our own copy would
 * be a plausible value that nothing consumes. The argument is the mode word, not a boolean:
 * `sceGxmTextureSetNormalizeMode(texture, 0)` means *unnormalized* (bit 31 clear). */
u32 gxm_texture_set_normalize_mode(u32 texture, u32 mode) {
    GxmTexture* entry = find_texture(texture);
    if (!guest_ok(texture, sizeof(SceGxmTextureGuest))) {
        return GXM_ERROR_INVALID_POINTER;
    }
    if (entry != NULL) entry->unnormalized = (mode >> 31) == 0;
    SceGxmTextureGuest* t = (SceGxmTextureGuest*)(memory + texture);
    t->normalize_mode = (mode >> 31) & 1;
    return 0;
}

u32 gxm_texture_get_normalize_mode(u32 texture) {
    const GxmTexture* entry = find_texture(texture);
    if (entry != NULL) {
        return (entry->unnormalized != 0 ? 0u : 1u) << 31;
    }
    /* No entry: the descriptor is the truth (SceGxm.cpp:5009-5013 `normalize_mode << 31`). */
    const SceGxmTextureGuest* const t = guest_texture(texture);
    return t != NULL ? ((u32)t->normalize_mode << 31) : 0x80000000u;
}

u32 gxm_texture_set_u_addr_mode_safe(u32 texture, u32 mode) {
    /* The "safe" forms are the same call when the texture is not a render target, which is
     * the only case this runtime has ever been handed. */
    return gxm_texture_set_u_address_mode(texture, mode);
}

u32 gxm_texture_set_v_addr_mode_safe(u32 texture, u32 mode) {
    return gxm_texture_set_v_address_mode(texture, mode);
}

u32 gxm_texture_get_type(u32 texture) {
    const GxmTexture* entry = find_texture(texture);
    if (entry != NULL) {
        return entry->type;
    }
    /* SceGxm.cpp:5031-5035 `type << 29`. */
    const SceGxmTextureGuest* const t = guest_texture(texture);
    return t != NULL ? ((u32)t->type << 29) : SCE_GXM_TEXTURE_LINEAR;
}

/* W2048_TRACE_TEXTYPE=1 (ANOM-071): one line per sceGxmTextureGetType call:
 * caller lr, texture address, whether a table entry exists, the entry's type,
 * the descriptor's own type<<29, and the answer returned. */
void gxm_texture_trace_get_type(u32 texture, u32 lr, u32 answer) {
    static int enabled = -1;
    if (enabled < 0) {
        enabled = getenv("W2048_TRACE_TEXTYPE") != NULL;
    }
    if (!enabled) {
        return;
    }
    const GxmTexture* const entry = find_texture(texture);
    const SceGxmTextureGuest* const t = guest_texture(texture);
    fprintf(stderr, "[textype] lr=0x%08x tex=0x%08x entry=%d entry_type=0x%08x desc_type=0x%08x answer=0x%08x\n",
            lr, texture, entry != NULL, entry != NULL ? entry->type : 0u,
            t != NULL ? ((u32)t->type << 29) : 0u, answer);
}

u32 gxm_texture_set_palette(u32 texture, u32 palette) {
    GxmTexture* entry = find_texture(texture);
    if (!guest_ok(texture, sizeof(SceGxmTextureGuest))) {
        return GXM_ERROR_INVALID_POINTER;
    }
    if (entry != NULL) entry->palette = palette;
    return 0;
}

u32 gxm_texture_set_gamma_mode(u32 texture, u32 mode) {
    GxmTexture* entry = find_texture(texture);
    if (!guest_ok(texture, sizeof(SceGxmTextureGuest))) {
        return GXM_ERROR_INVALID_POINTER;
    }
    if (entry != NULL) entry->gamma_mode = mode;
    if (guest_ok(texture, sizeof(SceGxmTextureGuest))) {
        SceGxmTextureGuest* t = (SceGxmTextureGuest*)(memory + texture);
        t->gamma_mode = (mode >> 27);
    }
    return 0;
}

u32 gxm_texture_get_gamma_mode(u32 texture) {
    const GxmTexture* entry = find_texture(texture);
    if (entry != NULL) {
        return entry->gamma_mode;
    }
    /* SceGxm.cpp:4934-4938 `gamma_mode << 27`. */
    const SceGxmTextureGuest* const t = guest_texture(texture);
    return t != NULL ? ((u32)t->gamma_mode << 27) : 0;
}

/* ---------------------------------------------------------- uniform data */

static u32 uniform_trace_lines;
static u32 uniform_refused_category;

/* IEEE-754 single to half, round to nearest, the encoding `util::float_to_half` produces on a CPU
 * without F16C (Vita3K's fallback path). A uniform declared half is a half in the block: writing
 * four bytes per component would overwrite the parameters that follow it. */
static u16 encode_flt16(float value) {
    u32 bits;
    memcpy(&bits, &value, sizeof bits);
    const u32 sign = (bits >> 16) & 0x8000u;
    const u32 raw_exponent = (bits >> 23) & 0xFFu;
    u32 mantissa = bits & 0x7FFFFFu;
    if (raw_exponent == 0xFFu) {
        return (u16)(sign | 0x7C00u | (mantissa != 0 ? 0x200u : 0u));
    }
    const s32 exponent = (s32)raw_exponent - 127 + 15;
    if (exponent >= 0x1F) {
        return (u16)(sign | 0x7C00u);
    }
    if (exponent <= 0) {
        if (exponent < -10) {
            return (u16)sign;
        }
        mantissa |= 0x800000u;
        const u32 shift = (u32)(14 - exponent);
        u32 half = mantissa >> shift;
        if (((mantissa >> (shift - 1)) & 1u) != 0) {
            half++;
        }
        return (u16)(sign | half);
    }
    u32 half = ((u32)exponent << 10) | (mantissa >> 13);
    if ((mantissa & 0x1000u) != 0) {
        half++;
    }
    return (u16)(sign | half);
}

/* One component of a uniform, converted from the float the API is given to the type the parameter
 * declares. The source is always float (`sceGxmSetUniformDataF`), so this is the same conversion
 * the reference implementation performs, with clamping instead of the reference's out-of-range
 * `static_cast` (which is undefined behaviour and never what a shader wants). */
static void store_uniform_component(u8* dest, u32 type, float value, u32 size) {
    switch (type) {
    case 1: {                                                       /* F16 */
        const u16 half = encode_flt16(value);
        memcpy(dest, &half, sizeof half);
        return;
    }
    case 7: {                                                       /* U8 */
        const u8 byte = (u8)(value <= 0.0f ? 0.0f : (value >= 255.0f ? 255.0f : value));
        *dest = byte;
        return;
    }
    case 8: {                                                       /* S8 */
        const s32 clamped = (s32)(value <= -128.0f ? -128.0f : (value >= 127.0f ? 127.0f : value));
        *dest = (u8)(s8)clamped;
        return;
    }
    case 5: {                                                       /* U16 */
        const u16 word = (u16)(value <= 0.0f ? 0.0f : (value >= 65535.0f ? 65535.0f : value));
        memcpy(dest, &word, sizeof word);
        return;
    }
    case 6: {                                                       /* S16 */
        const s32 clamped = (s32)(value <= -32768.0f ? -32768.0f : (value >= 32767.0f ? 32767.0f : value));
        const s16 word = (s16)clamped;
        memcpy(dest, &word, sizeof word);
        return;
    }
    case 3: {                                                       /* U32 */
        const u32 word = (u32)(value <= 0.0f ? 0.0f : value);
        memcpy(dest, &word, sizeof word);
        return;
    }
    case 4: {                                                       /* S32 */
        const s32 word = (s32)value;
        memcpy(dest, &word, sizeof word);
        return;
    }
    default: {                                                      /* F32 and anything unknown */
        memcpy(dest, &value, size < sizeof value ? size : sizeof value);
        return;
    }
    }
}

/* `sceGxmSetUniformDataF(buffer, parameter, componentOffset, componentCount, source)`.
 *
 * The destination layout is the parameter's, not the caller's: components are packed at the
 * parameter's own component size, a *scalar* parameter is padded to four bytes, and an **array**
 * parameter pads every element to an 8-byte boundary (4 for integer types) - so `float3 arr[4]` is
 * four 16-byte elements holding 12 useful bytes each. A flat copy of `componentCount` components is
 * only right for the single-vector case; with arrays of 3-component or half types it writes each
 * element where the next one belongs. The write may start inside an element and cross element
 * boundaries, which is why it walks element by element.
 *
 * Read out of Vita3K (`sceGxmSetUniformDataF`, `gxm::get_parameter_type_size`), with one
 * deliberate difference: the reference pads after every chunk of at most four components, which
 * desynchronises for a *matrix array* whose element size needs padding (a `float3x3 arr[N]`). Here
 * the padding is applied once per element, which is what the hardware's block layout is. */
u32 gxm_set_uniform_data_f(u32 buffer, u32 parameter, u32 component_offset, u32 component_count,
                           u32 source) {
    if (buffer == 0 || parameter == 0 || source == 0) {
        return GXM_ERROR_INVALID_POINTER;
    }
    if (!guest_ok(parameter, 16)) {
        return GXM_ERROR_INVALID_VALUE;
    }
    const u32 bits = load32(parameter + 4);
    const u32 category = bits & 0xFu;
    const u32 type = (bits >> 4) & 0xFu;
    const u32 components = (bits >> 8) & 0xFu;
    const u32 array_size = load32(parameter + 8);
    const u32 resource = load32(parameter + 12);
    if (category != 1 /* uniform */) {
        /* The reference rejects anything else, and the block layout of a *uniform buffer* parameter
         * is not this call's: it is memory the guest wrote itself. Say it once rather than writing
         * into a layout this layer only guesses at. */
        if (uniform_refused_category++ == 0) {
            fprintf(stderr, "gxm: sceGxmSetUniformDataF on a category-%u parameter (only uniform "
                            "parameters have this call's layout)\n", category);
        }
        return GXM_ERROR_INVALID_VALUE;
    }
    if (components == 0 || component_count == 0) {
        return 0;
    }
    u32 component_size = 4;
    if (type == 1 || type == 5 || type == 6) {          /* F16, U16, S16 */
        component_size = 2;
    } else if (type == 7 || type == 8) {                /* U8, S8 */
        component_size = 1;
    }
    if (components == 1) {
        component_size = 4;                             /* a scalar is padded to 32 bits */
    }
    const int is_float_type = (type == 0 || type == 1);
    const u32 element_size = components * component_size;
    u32 element_stride = element_size;
    if (array_size > 1 && components > 1) {
        const u32 alignment = is_float_type ? 8u : 4u;
        if ((element_size % alignment) != 0) {
            element_stride = element_size + (alignment - (element_size % alignment));
        }
    }
    const u32 first_element = component_offset / components;
    const u32 first_component = component_offset % components;
    const u32 start = resource * 4u + first_element * element_stride +
                      first_component * component_size;

    /* One conversion buffer and the walk: `effective` components still fit in the current element,
     * the rest spills into the next one at `element_stride`, which is the padding. */
    u8 converted[32 * sizeof(u32)];
    u32 written = 0;
    u32 destination_offset = start;
    u32 cursor = first_component;
    while (written < component_count) {
        u32 count = components - cursor;
        if (count > component_count - written) {
            count = component_count - written;
        }
        if (count > 32) {
            count = 32;
        }
        const u32 bytes = count * component_size;
        for (u32 index = 0; index < count; index++) {
            const u32 at = source + (written + index) * 4u;
            float value = 0.0f;
            if (!guest_ok(at, 4)) {
                return GXM_ERROR_INVALID_VALUE;
            }
            memcpy(&value, memory + at, sizeof value);
            store_uniform_component(converted + index * component_size, type, value,
                                    component_size);
        }
        if (!guest_ok(buffer + destination_offset, bytes)) {
            return GXM_ERROR_INVALID_VALUE;
        }
        memcpy(memory + buffer + destination_offset, converted, bytes);
        written += count;
        destination_offset += bytes + (count == components - cursor ? element_stride - element_size : 0u);
        cursor = 0;
    }

    /* `W2048_TRACE_UNIFORMS=1`: the parameter shape of every uniform write. A 3D pipeline's uniform
     * writes are the ones this layer can get wrong silently - an array of 3-component vectors has a
     * padded element stride, and an integer or half parameter is not four bytes per component - so
     * the census says which shapes the game actually uses (capped, most runs write the same shapes). */
    {
        static int trace = -1;
        if (trace < 0) {
            const char* value = getenv("W2048_TRACE_UNIFORMS");
            trace = (value != NULL && value[0] != '\0' && value[0] != '0') ? 1 : 0;
        }
        if (trace && uniform_trace_lines < 4000) {
            uniform_trace_lines++;
            fprintf(stderr, "uniform: category=%u type=%u components=%u array=%u resource=%u "
                            "offset=%u count=%u element=%u stride=%u\n", category, type,
                    components, array_size, resource, component_offset, component_count,
                    element_size, element_stride);
        }
    }
    if (trace_ubo_enabled()) {
        fprintf(stderr, "ubo-trace: uniform-dataf buffer=0x%08x resource=%u start=%u count=%u "
                        "type=%u components=%u array=%u\n",
                buffer, resource, start, component_count, type, components, array_size);
    }
    return 0;
}

/* Render state that only a backend that draws would act on. */
u32 gxm_set_cull_mode(u32 context, u32 mode) {
    (void)context;
    if (gxm_emit_active()) {
        u8 data[32];
        memset(data, 0, sizeof data);
        u16 state = 13; /* CullMode */
        memcpy(data + 0, &state, 2);
        memcpy(data + 2, &mode, 4);
        gxm_capture_push_raw(9, 0, data);
    }
    return 0;
}

u32 gxm_set_front_depth_func(u32 context, u32 func) {
    (void)context;
    if (gxm_emit_active()) {
        u8 data[32];
        memset(data, 0, sizeof data);
        u16 state = 4; /* DepthFunc */
        u8 is_front = 1;
        memcpy(data + 0, &state, 2);
        memcpy(data + 2, &is_front, 1);
        memcpy(data + 3, &func, 4);
        gxm_capture_push_raw(9, 0, data);
    }
    return 0;
}

u32 gxm_set_back_depth_func(u32 context, u32 func) {
    (void)context;
    if (gxm_emit_active()) {
        u8 data[32];
        memset(data, 0, sizeof data);
        u16 state = 4; /* DepthFunc */
        u8 is_front = 0;
        memcpy(data + 0, &state, 2);
        memcpy(data + 2, &is_front, 1);
        memcpy(data + 3, &func, 4);
        gxm_capture_push_raw(9, 0, data);
    }
    return 0;
}

u32 gxm_set_front_depth_write_enable(u32 context, u32 mode) {
    (void)context;
    if (gxm_emit_active()) {
        u8 data[32];
        memset(data, 0, sizeof data);
        u16 state = 5; /* DepthWriteEnable */
        u8 is_front = 1;
        memcpy(data + 0, &state, 2);
        memcpy(data + 2, &is_front, 1);
        memcpy(data + 3, &mode, 4);
        gxm_capture_push_raw(9, 0, data);
    }
    return 0;
}

u32 gxm_set_back_depth_write_enable(u32 context, u32 mode) {
    (void)context;
    if (gxm_emit_active()) {
        u8 data[32];
        memset(data, 0, sizeof data);
        u16 state = 5; /* DepthWriteEnable */
        u8 is_front = 0;
        memcpy(data + 0, &state, 2);
        memcpy(data + 2, &is_front, 1);
        memcpy(data + 3, &mode, 4);
        gxm_capture_push_raw(9, 0, data);
    }
    return 0;
}

u32 gxm_set_front_fragment_program_enable(u32 context, u32 mode) {
    (void)context;
    if (gxm_emit_active()) {
        u8 data[32];
        memset(data, 0, sizeof data);
        u16 state = 15; /* FragmentProgramEnable */
        u8 is_front = 1;
        memcpy(data + 0, &state, 2);
        memcpy(data + 2, &is_front, 1);
        memcpy(data + 3, &mode, 4);
        gxm_capture_push_raw(9, 0, data);
    }
    return 0;
}

u32 gxm_set_front_polygon_mode(u32 context, u32 mode) {
    (void)context;
    if (gxm_emit_active()) {
        u8 data[32];
        memset(data, 0, sizeof data);
        u16 state = 6; /* PolygonMode */
        u8 is_front = 1;
        memcpy(data + 0, &state, 2);
        memcpy(data + 2, &is_front, 1);
        memcpy(data + 3, &mode, 4);
        gxm_capture_push_raw(9, 0, data);
    }
    return 0;
}

u32 gxm_set_back_polygon_mode(u32 context, u32 mode) {
    (void)context;
    if (gxm_emit_active()) {
        u8 data[32];
        memset(data, 0, sizeof data);
        u16 state = 6; /* PolygonMode */
        u8 is_front = 0;
        memcpy(data + 0, &state, 2);
        memcpy(data + 2, &is_front, 1);
        memcpy(data + 3, &mode, 4);
        gxm_capture_push_raw(9, 0, data);
    }
    return 0;
}

u32 gxm_set_front_visibility_test_enable(u32 context, u32 mode) {
    GxmContext* found = find_context(context);
    if (found != NULL) {
        /* SCE_GXM_VISIBILITY_TEST_ENABLED is 0x4000: a (u8) cast made every enable read as disabled (ANOM-090). */
        found->visibility_enable = (mode != 0) ? 1u : 0u;
        if (gxm_emit_active()) {
            u8 data[32];
            memset(data, 0, sizeof data);
            u16 state = 17; /* VisibilityIndex */
            memcpy(data + 0, &state, 2);
            memcpy(data + 2, &found->visibility_index, 4);
            memcpy(data + 6, &found->visibility_enable, 1);
            memcpy(data + 7, &found->visibility_is_increment, 1);
            gxm_capture_push_raw(9, 0, data);
        }
    }
    return 0;
}

u32 gxm_set_front_visibility_test_index(u32 context, u32 index) {
    GxmContext* found = find_context(context);
    if (found != NULL) {
        found->visibility_index = index;
        if (gxm_emit_active()) {
            u8 data[32];
            memset(data, 0, sizeof data);
            u16 state = 17; /* VisibilityIndex */
            memcpy(data + 0, &state, 2);
            memcpy(data + 2, &found->visibility_index, 4);
            memcpy(data + 6, &found->visibility_enable, 1);
            memcpy(data + 7, &found->visibility_is_increment, 1);
            gxm_capture_push_raw(9, 0, data);
        }
    }
    return 0;
}

u32 gxm_set_front_visibility_test_op(u32 context, u32 op) {
    GxmContext* found = find_context(context);
    if (found != NULL) {
        /* SCE_GXM_VISIBILITY_TEST_OP_INCREMENT is 0, OP_SET is 0x40000 (SceGxm.cpp: is_increment = op == INCREMENT). */
        found->visibility_is_increment = (op == 0) ? 1u : 0u;
        if (gxm_emit_active()) {
            u8 data[32];
            memset(data, 0, sizeof data);
            u16 state = 17; /* VisibilityIndex */
            memcpy(data + 0, &state, 2);
            memcpy(data + 2, &found->visibility_index, 4);
            memcpy(data + 6, &found->visibility_enable, 1);
            memcpy(data + 7, &found->visibility_is_increment, 1);
            gxm_capture_push_raw(9, 0, data);
        }
    }
    return 0;
}

/* ------------------------------------------------------- display and sync */

/* The display queue runs its callback on a thread of its own - it is guest code that blocks
 * (it calls sceDisplaySetFrameBuf and then sceDisplayWaitSetFrameBuf), so it must not run on
 * the caller's stack, and it must be free to be descheduled while the rest of the game
 * carries on. libgxm has exactly one such thread and reuses it for every frame; so does this,
 * which matters because a stack per frame would leak a stack per frame.
 *
 * Hardware and Vita3K support maxPending=2: the game thread can enqueue a second entry while
 * the first is still running (presenting frame N), letting it prepare frame N+1 in parallel.
 * This runtime matches that: one entry runs on the display thread and one may wait in
 * display_pending_data.  AddEntry fills the pending slot and returns immediately (no wait)
 * when only the first slot is taken; it blocks only when both slots are full.  That keeps the
 * two threads' independent vblank waits overlapping rather than additive. */
static void display_queue_wait_idle(void) {
    GuestThread* thread = guest_thread_by_id(display_thread_id);
    if (thread == NULL || thread->state == GUEST_THREAD_DORMANT) {
        return;
    }
    if (thread == guest_thread_current()) {
        return;                        /* a callback asking for its own queue must not wait */
    }
    guest_thread_wait_end(thread, 0);
}

static int display_thread_busy(void) {
    GuestThread* thread = guest_thread_by_id(display_thread_id);
    return thread != NULL && thread->state != GUEST_THREAD_DORMANT;
}

static int run_display_callback(u32 argument) {
    GuestThread* thread = guest_thread_by_id(display_thread_id);
    if (thread == NULL) {
        thread = guest_thread_create(display_queue_callback, GXM_CALLBACK_STACK, "display-queue");
        if (thread == NULL) {
            return 0;
        }
        thread->stack_base = heap_alloc(GXM_CALLBACK_STACK, 16);
        if (thread->stack_base == 0) {
            return 0;
        }
        thread->stack_owned = 1;
        display_thread_id = thread->id;
    }
    if (thread->state != GUEST_THREAD_DORMANT) {
        return 0;                      /* the caller waited; a second entry is a bug */
    }
    /* The display gate (async submit, design 4.3): the callback for frame N is the game's "frame N's
     * buffers are free" signal, so it does not start until the submit thread has retired that frame's
     * NewFrame. A host block at this fixed point, no fiber switch. Vita3K gets the same ordering from
     * its sync objects. */
    if (gxm_live_async_on()) {
        for (int slot = 0; slot < DISPLAY_COPY_SLOTS; slot++) {
            if (display_copy_ring[slot] == argument && display_retire_seq[slot] != 0) {
                gxm_blocking_wait(display_retire_seq[slot], 0);
                break;
            }
        }
    }
    if (guest_thread_start_with_arg(thread, argument) != 0) {
        return 0;
    }
    display_callbacks++;
    dq_trace("cb_start n=%u arg=0x%x", (unsigned)display_callbacks, argument);
    return 1;
}

/* The driver calls this after a non-main guest thread returns. The display thread is the one
 * that matters here: its callback has finished, so the entry waiting behind it can start.
 * Starting it from this side is what makes AddEntry's wait a real one - code after a
 * cooperative block runs before the wake, so it cannot be the one to start the next entry. */
/* The frame limiter (task 5e): in a live (host-clock) run the display queue's back-pressure must
 * be real. AddEntry blocks when both slots are full; with the cooperative scheduler the code after
 * that block runs *before* the wake (GUARDRAILS 12), so the old path returned OUT_OF_MEMORY at once
 * and the blocked entry was dropped - its callback, and the vblank it waits in, never ran. 40-45 %
 * of a race's presents lost their vblank that way and the game ran at 65-76 fps. In a host-clock
 * run the entry is parked in display_blocked_data instead and the thread-exit hook queues it behind
 * the entry it starts. Deterministic and offline runs keep the old path (their transcript is the
 * G3 baseline). W2048_NO_FRAME_LIMIT=1 restores it live too, for free-running measurements. */
static int display_frame_limiter(void) {
    static int off = -1;
    if (off < 0) {
        off = ENV_FLAG("W2048_NO_FRAME_LIMIT") ? 1 : 0;
    }
    return !off && guest_time_is_realtime();
}

void gxm_display_thread_exited(u32 thread_id) {
    if (thread_id == display_thread_id) {
        dq_trace("cb_end pending=%d parked=%d", display_pending_data != 0, display_blocked_data != 0);
    }
    if (thread_id != display_thread_id || (display_pending_data == 0 && display_blocked_data == 0)) {
        return;
    }
    if (display_pending_data == 0) {                 /* only a parked entry: it runs next */
        display_pending_data = display_blocked_data;
        display_blocked_data = 0;
    }
    const u32 data = display_pending_data;
    display_pending_data = 0;
    if (!run_display_callback(data)) {
        display_pending_data = data;   /* keep it for the next AddEntry or Finish */
        return;
    }
    if (display_blocked_data != 0) {                 /* the parked entry becomes the pending one */
        display_pending_data = display_blocked_data;
        display_blocked_data = 0;
    }
}

u32 gxm_display_queue_add_entry(u32 old_buffer, u32 new_buffer, u32 callback_data) {
    if (display_queue_callback == 0) {
        return GXM_ERROR_UNINITIALIZED;
    }
    if (callback_data == 0) {
        return GXM_ERROR_INVALID_POINTER;
    }
    /* A presented frame is real work: a loop that presents is not a loop that is waiting. */
    guest_time_note_work();
    if (ENV_FLAG("W2048_TRACE_FRAME_TIME")) {
        /* Work done so far, in guest blocks (the per-thread counters lag by the chain in flight): total and
         * the calling thread's, to tell a frame that does more guest work from one that runs the same work slower. */
        unsigned long long total = 0;
        for (u32 i = 0; i < 256; i++) {
            const GuestThread* gt = guest_thread_by_id(i);
            if (gt != NULL) total += gt->blocks_run;
        }
        const GuestThread* cur = guest_thread_current();
        dq_trace("add_entry busy=%d pending=%d parked=%d mode=%u blocks=%llu cur=%llu disp=%llu sched=%llu", display_thread_busy(),
                 display_pending_data != 0, display_blocked_data != 0,
                 guest_ok(callback_data, 20) ? load32(callback_data + 16) : 99u, total,
                 cur != NULL ? (unsigned long long)cur->blocks_run : 0ull,
                 (unsigned long long)g_tt_cnt[TTC_DISPATCH], (unsigned long long)g_tt_cnt[TTC_SCHED]);
    }

    u64 newframe_seq = 0;
    if (gxm_emit_active()) {
        if (old_buffer != 0 && guest_ok(old_buffer, 16)) {
            u32 la = load32(old_buffer + 4) + 1;
            store32(old_buffer + 4, la);
            store32(old_buffer + 8, la);
        }
        if (new_buffer != 0 && new_buffer != old_buffer && guest_ok(new_buffer, 16)) {
            u32 la = load32(new_buffer + 4) + 1;
            store32(new_buffer + 4, la);
            store32(new_buffer + 8, la);
        }

        u8 nf_data[32];
        memset(nf_data, 0, sizeof nf_data);
        /* The aux is `{u32 context id; u32 info_size; DisplayFrameInfo}`. The port builds a
         * `DisplayFrameInfo` from it and hands it to the renderer's frame handler, which is what
         * tells the renderer *which* guest buffer to put on screen. Sending `info_size = 0` left
         * that to the renderer's default display state, so a live run presented a frame buffer the
         * game had only cleared while its composition went into another one (ANOM-016).
         *
         * `DisplayFrameInfo` is `{Ptr<const void> base; u32 pitch; u32 pixelformat;
         * SceIVector2 image_size}` - 20 bytes. Base, pitch and size come from the last scene's
         * colour surface, because that is the buffer the game just composed into; the format is
         * A8B8G8R8, which is what a 0-format GXM colour surface is. */
        u8 nf_aux[8 + 20];
        u32 ctx_id = 0;
        u32 info_size = last_scene_data != 0 ? 20u : 0u;
        memcpy(nf_aux + 0, &ctx_id, 4);
        memcpy(nf_aux + 4, &info_size, 4);
        if (info_size != 0) {
            u32 info[5];
            info[0] = last_scene_data;                      /* base */
            info[1] = last_scene_stride;                    /* pitch */
            info[2] = 0;                                    /* SCE_DISPLAY_PIXELFORMAT_A8B8G8R8 */
            info[3] = last_scene_width;                     /* image_size.x */
            info[4] = last_scene_height;                    /* image_size.y */
            memcpy(nf_aux + 8, info, sizeof info);
        }
        gxm_capture_push_typed(17, 0, 5, nf_data, nf_aux, 8 + info_size);
        newframe_seq = gxm_live_async_newframe_seq();
    }
    /* The callback data is the engine's frame descriptor - `frame base, pitch, width, height,
     * mode` - so it is also the one place the run records *which* buffer is being presented.
     * Tracing it is how the presentation path is checked end to end. */
    if (ENV_FLAG("W2048_TRACE_GXM")) {
        fprintf(stderr, "gxm: display entry base 0x%08x pitch %u %ux%u mode %u | words:",
                load32(callback_data), load32(callback_data + 4), load32(callback_data + 8),
                load32(callback_data + 12), load32(callback_data + 16));
        for (u32 index = 0; index < 12; index++) {
            fprintf(stderr, " %08x", load32(callback_data + index * 4));
        }
        fprintf(stderr, " | frame base=0x%08x %ux%u pitch=%u\n", last_scene_data, last_scene_width,
                last_scene_height, last_scene_stride);
    }
    /* libgxm copies the callback data; do the same, into the runtime's own memory, so a
     * guest buffer that is reused for the next frame cannot change a callback in flight. */
    const u32 size = display_queue_data_size != 0 ? display_queue_data_size : 16;
    /* A ring of copies, not a bump allocation per frame (that filled the 4 MB object zone after
     * ~131k frames). At most three entries are live at once (running, pending, this one), so 16
     * slots are never reused while in flight. */
    if (display_copy_size != size) {          /* first use, or gxm_init changed the size */
        memset(display_copy_ring, 0, sizeof display_copy_ring);
        display_copy_size = size;
        display_copy_next = 0;
    }
    u32 copy = display_copy_ring[display_copy_next];
    if (copy == 0) {
        copy = object_alloc(size);
        display_copy_ring[display_copy_next] = copy;
    } else {
        memset(memory + copy, 0, size);
    }
    display_retire_seq[display_copy_next] = newframe_seq;
    display_copy_next = (display_copy_next + 1) % DISPLAY_COPY_SLOTS;
    if (copy == 0) {
        return GXM_ERROR_OUT_OF_MEMORY;
    }
    if (guest_ok(callback_data, size)) {
        memcpy(memory + copy, memory + callback_data, size);
    }
    /* The mode reaches the callback through the copied entry's 5th word (copy + 16); 0x8152a9b8 was a 01.00 address (ANOM-075). */
    if (video_is_lockstep()) {
        /* Intro movie is a 29.97 fps stream. Enforce native mode 1 (2 vblanks = 30 fps)
         * so presentation locksteps with 29.97 fps video picture decoding and audio PTS. */
        if (size >= 20 && guest_ok(copy, size)) {
            *(u32*)(memory + copy + 16) = 1;
        }
    } else if (guest_get_target_fps() >= 60) {
        if (size >= 20 && guest_ok(copy, size)) {
            /* Collapse native 2-vblank mode 1 wait into 1-vblank wait (mode 0) */
            if (*(u32*)(memory + copy + 16) == 1) {
                *(u32*)(memory + copy + 16) = 0;
            }
        }
    }
    if (display_thread_busy()) {
        /* The queue supports maxPending=2: one entry in flight (the thread) and one waiting
         * in the pending slot.  When the slot is free main enqueues and returns immediately,
         * so main can prepare the next frame while the display thread finishes its vblank
         * waits - the two run in parallel rather than serially.  Only when both slots are
         * already occupied (the thread is running AND a pending entry is already queued)
         * does main block.  The thread-exit hook starts the pending entry, which is what
         * makes AddEntry's wait a real one (GUARDRAILS rule 12). */
        if (display_pending_data != 0) {
            /* Both slots taken: block until the display thread finishes and consumes
             * the pending entry, freeing the slot for this one. */
            display_queue_wait_idle();
            /* After the wait the pending entry may have started running (the exit hook
             * launched it).  If the thread is still busy a second time, we have already
             * waited long enough - just store and return; the exit hook will start us. */
            if (display_thread_busy()) {
                if (display_pending_data != 0) {
                    if (display_frame_limiter() && display_blocked_data == 0) {
                        display_blocked_data = copy;   /* the exit hook queues it; this thread is blocked */
                        dq_trace("add_result parked");
                        return 0;
                    }
                    dq_trace("add_result DROPPED");
                    return GXM_ERROR_OUT_OF_MEMORY;
                }
                display_pending_data = copy;
                dq_trace("add_result pending(after wait)");
                return 0;
            }
            /* Thread went dormant during our wait: fall through to run_display_callback. */
        } else {
            /* Slot free: enqueue and return without blocking. main continues to the next
             * frame while the display thread works in parallel. */
            display_pending_data = copy;
            dq_trace("add_result pending");
            return 0;
        }
    }
    dq_trace("add_result run");
    if (!run_display_callback(copy)) {
        return GXM_ERROR_OUT_OF_MEMORY;
    }
    return 0;
}

u32 gxm_display_queue_finish(void) {
    CENSUS_BARRIER(CEN_DQ_FINISH);
    /* Wait for the callback in flight. Its exit starts the entry waiting behind it, which is
     * the level of draining this runtime needs: the game calls Finish before teardown. */
    display_queue_wait_idle();
    return 0;
}

u32 gxm_sync_object_create(u32 out) {
    if (out == 0) {
        return GXM_ERROR_INVALID_POINTER;
    }
    if (sync_object_count >= GXM_MAX_SYNC_OBJECTS) {
        return GXM_ERROR_OUT_OF_MEMORY;
    }
    if (sync_free_count > 0) {
        const u32 reused = sync_free[--sync_free_count];
        memset(memory + reused, 0, 256);
        sync_objects[sync_object_count++] = reused;
        store32(out, reused);
        return 0;
    }
    /* 256 bytes, zeroed: this object is a Vita3K `SceGxmSyncObject` in guest memory (three
     * atomics, a bool and then a std::mutex and a std::condition_variable), and a replay locks
     * those bytes. A 32-byte uninitialised slot gave the replay a mutex full of garbage, and the
     * first SignalSyncObject of a frame never returned. */
    const u32 object = object_alloc(256);
    if (object == 0) {
        return GXM_ERROR_OUT_OF_MEMORY;
    }
    memset(memory + object, 0, 256);
    sync_objects[sync_object_count++] = object;
    store32(out, object);
    return 0;
}

u32 gxm_sync_object_destroy(u32 sync) {
    for (int index = 0; index < sync_object_count; index++) {
        if (sync_objects[index] == sync) {
            sync_objects[index] = sync_objects[--sync_object_count];
            sync_objects[sync_object_count] = 0;
            if (sync_free_count < GXM_MAX_SYNC_OBJECTS) {
                sync_free[sync_free_count++] = sync;
            }
            break;
        }
    }
    return 0;
}

u32 gxm_pad_heartbeat(u32 display_surface, u32 display_sync) {
    (void)display_surface;
    (void)display_sync;
    return 0;
}

/* ------------------------------------------------------------ precomputation */

u32 gxm_get_precomputed_vertex_state_size(u32 vertex_program) {
    (void)vertex_program;
    return 7 * 4;
}

u32 gxm_get_precomputed_fragment_state_size(u32 fragment_program) {
    (void)fragment_program;
    return 9 * 4;
}

u32 gxm_get_precomputed_draw_size(u32 vertex_program) {
    (void)vertex_program;
    return 11 * 4;
}

u32 gxm_precomputed_vertex_state_init(u32 state, u32 vertex_program, u32 mem) {
    GxmPrecomputed* entry = alloc_precomputed(state);
    if (entry == NULL) {
        return GXM_ERROR_OUT_OF_MEMORY;
    }
    memset(entry->uniform_buffers, 0, sizeof(entry->uniform_buffers));
    memset(entry->textures, 0, sizeof(entry->textures));
    entry->textures_dirty = 0;
    entry->kind = 0;
    entry->vertex_program = vertex_program;
    entry->fragment_program = 0;
    entry->mem = mem;
    for (int i = 0; i < GXM_MAX_CONTEXTS; i++) {
        if (contexts[i].last_precomputed_vertex == state) {
            contexts[i].last_precomputed_vertex = 0;
            contexts[i].vert_uniforms_dirty = 0xFFFF;
            contexts[i].vert_textures_dirty = 0xFFFF;
        }
    }
    return 0;
}

u32 gxm_precomputed_fragment_state_init(u32 state, u32 fragment_program, u32 mem) {
    GxmPrecomputed* entry = alloc_precomputed(state);
    if (entry == NULL) {
        return GXM_ERROR_OUT_OF_MEMORY;
    }
    memset(entry->uniform_buffers, 0, sizeof(entry->uniform_buffers));
    memset(entry->textures, 0, sizeof(entry->textures));
    entry->textures_dirty = 0;
    entry->kind = 1;
    entry->vertex_program = 0;
    entry->fragment_program = fragment_program;
    entry->mem = mem;
    for (int i = 0; i < GXM_MAX_CONTEXTS; i++) {
        if (contexts[i].last_precomputed_fragment == state) {
            contexts[i].last_precomputed_fragment = 0;
            contexts[i].frag_uniforms_dirty = 0xFFFF;
            contexts[i].frag_textures_dirty = 0xFFFF;
        }
    }
    return 0;
}

u32 gxm_precomputed_draw_init(u32 draw, u32 vertex_program, u32 mem) {
    GxmPrecomputed* entry = alloc_precomputed(draw);
    if (entry == NULL) {
        return GXM_ERROR_OUT_OF_MEMORY;
    }
    entry->kind = 2;
    entry->vertex_program = vertex_program;
    entry->fragment_program = 0;
    entry->mem = mem;
    entry->primitive_type = 0;
    entry->index_type = 0;
    entry->index_data = 0;
    entry->index_count = 0;
    entry->instance_count = 0;
    memset(entry->streams, 0, sizeof(entry->streams));
    return 0;
}

u32 gxm_precomputed_draw_set_all_vertex_streams(u32 draw, u32 streams) {
    GxmPrecomputed* entry = find_precomputed(draw);
    if (entry == NULL) {
        return GXM_ERROR_INVALID_POINTER;
    }
    if (streams == 0) {
        memset(entry->streams, 0, sizeof entry->streams);
        return 0;
    }
    /* The array is `SCE_GXM_MAX_VERTEX_STREAMS` guest pointers, one per stream - not a stride table:
     * `sceGxmPrecomputedDrawSetAllVertexStreams(precomputedDraw, const void *const *streamDataArray)`
     * (gxm.h). A stream the caller leaves NULL is simply not used by the draw. */
    for (u32 index = 0; index < GXM_STREAMS; index++) {
        entry->streams[index] =
            guest_ok(streams + index * 4, 4) ? load32(streams + index * 4) : 0;
    }
    return 0;
}

u32 gxm_precomputed_draw_set_params(u32 draw, u32 primitive_type, u32 index_type, u32 index_data,
                                    u32 index_count) {
    GxmPrecomputed* entry = find_precomputed(draw);
    if (entry == NULL) {
        return GXM_ERROR_INVALID_POINTER;
    }
    /* `void sceGxmPrecomputedDrawSetParams(draw, primType, indexType, indexData, indexCount)`
     * (gxm.h): the SDK says void, so the answer is always SCE_OK; what matters is that the values are
     * kept for the draw. They were `(void)`-ed, which is why every precomputed draw came out with
     * indexCount 0. */
    entry->primitive_type = primitive_type;
    entry->index_type = index_type;
    entry->index_data = index_data;
    entry->index_count = index_count;
    entry->instance_count = 1;
    return 0;
}

u32 gxm_precomputed_vertex_state_set_all_uniform_buffers(u32 state, u32 buffers) {
    GxmPrecomputed* entry = find_precomputed(state);
    if (entry == NULL) {
        return GXM_ERROR_INVALID_POINTER;
    }
    if (buffers == 0) {
        memset(entry->uniform_buffers + 1, 0, (GXM_UNIFORM_BUFFERS - 1) * sizeof(u32));
        return 0;
    }
    for (u32 i = 0; i + 1 < GXM_UNIFORM_BUFFERS; i++) {
        entry->uniform_buffers[i + 1] = guest_ok(buffers + i * 4, 4) ? load32(buffers + i * 4) : 0;
    }
    return 0;
}

u32 gxm_precomputed_fragment_state_set_all_uniform_buffers(u32 state, u32 buffers) {
    GxmPrecomputed* entry = find_precomputed(state);
    if (entry == NULL) {
        return GXM_ERROR_INVALID_POINTER;
    }
    if (buffers == 0) {
        memset(entry->uniform_buffers + 1, 0, (GXM_UNIFORM_BUFFERS - 1) * sizeof(u32));
        return 0;
    }
    for (u32 i = 0; i + 1 < GXM_UNIFORM_BUFFERS; i++) {
        entry->uniform_buffers[i + 1] = guest_ok(buffers + i * 4, 4) ? load32(buffers + i * 4) : 0;
    }
    return 0;
}

u32 gxm_precomputed_vertex_state_set_default_uniform_buffer(u32 state, u32 buffer) {
    GxmPrecomputed* entry = find_precomputed(state);
    if (entry == NULL) {
        return GXM_ERROR_INVALID_POINTER;
    }
    entry->uniform_buffers[0] = buffer;
    return 0;
}

u32 gxm_precomputed_fragment_state_set_default_uniform_buffer(u32 state, u32 buffer) {
    GxmPrecomputed* entry = find_precomputed(state);
    if (entry == NULL) {
        return GXM_ERROR_INVALID_POINTER;
    }
    entry->uniform_buffers[0] = buffer;
    return 0;
}

u32 gxm_precomputed_vertex_state_get_default_uniform_buffer(u32 state) {
    const GxmPrecomputed* entry = find_precomputed(state);
    return entry != NULL ? entry->uniform_buffers[0] : 0;
}

u32 gxm_precomputed_fragment_state_get_default_uniform_buffer(u32 state) {
    const GxmPrecomputed* entry = find_precomputed(state);
    return entry != NULL ? entry->uniform_buffers[0] : 0;
}

u32 gxm_precomputed_vertex_state_set_uniform_buffer(u32 state, u32 index, u32 buffer) {
    GxmPrecomputed* entry = find_precomputed(state);
    if (entry == NULL) {
        return GXM_ERROR_INVALID_POINTER;
    }
    if (index + 1 >= GXM_UNIFORM_BUFFERS) {
        return GXM_ERROR_INVALID_VALUE;
    }
    entry->uniform_buffers[index + 1] = buffer;
    return 0;
}

u32 gxm_precomputed_fragment_state_set_uniform_buffer(u32 state, u32 index, u32 buffer) {
    GxmPrecomputed* entry = find_precomputed(state);
    if (entry == NULL) {
        return GXM_ERROR_INVALID_POINTER;
    }
    if (index + 1 >= GXM_UNIFORM_BUFFERS) {
        return GXM_ERROR_INVALID_VALUE;
    }
    entry->uniform_buffers[index + 1] = buffer;
    return 0;
}

u32 gxm_precomputed_fragment_state_set_all_textures(u32 state, u32 textures_in) {
    GxmPrecomputed* entry = find_precomputed(state);
    if (entry == NULL) {
        return GXM_ERROR_INVALID_POINTER;
    }
    if (textures_in == 0) {
        memset(entry->textures, 0, sizeof(entry->textures));
        memset(entry->texture_data, 0, sizeof(entry->texture_data));
        entry->textures_dirty = 0;
        return 0;
    }
    /* `FUN_813f10c4` builds this array on its own stack and writes only the units its material
     * uses; the rest are uninitialized stack bytes. Copying all sixteen addresses and reading them
     * at draw time is what produced the `Unnormalized texture sampled with texel coordinates
     * (3542x3577...)` lines - the records were matrices and stale descriptors. Keep only units the
     * program declares as samplers (and whose record decodes as a texture), and snapshot the bytes
     * now, while the caller's frame is still alive. */
    const u32 mask = program_texture_mask(entry->fragment_program);
    u32 kept = 0;
    for (u32 i = 0; i < GXM_TEXTURE_UNITS; i++) {
        const u32 address = textures_in + i * 16;
        const int declared = mask == 0 || (mask & (1u << i)) != 0;
        if (declared && texture_descriptor_ok(address)) {
            entry->textures[i] = address;
            memcpy(entry->texture_data[i], memory + address, 16);
            kept++;
        } else {
            entry->textures[i] = 0;
            memset(entry->texture_data[i], 0, 16);
        }
    }
    entry->textures_dirty = kept != 0 ? 1 : 0;
    if (gxm_live_active() && entry->fragment_program != 0) {
        u32 tex_formats[GXM_TEXTURE_UNITS];
        for (u32 i = 0; i < GXM_TEXTURE_UNITS; i++) {
            if (entry->textures[i] != 0) {
                const u32 cw0 = load32(entry->textures[i] + 0);
                const u32 cw1 = load32(entry->textures[i] + 4);
                const u32 cw3 = load32(entry->textures[i] + 12);
                const u32 base_format = (cw1 >> 24) & 0x1F;
                const u32 format0 = (cw0 >> 31) & 0x1;
                const u32 swizzle = (cw3 >> 28) & 0x7;
                tex_formats[i] = (base_format << 24) | (format0 << 31) | (swizzle << 12);
            } else {
                tex_formats[i] = 0;
            }
        }
        gxm_live_notify_precomputed_fragment_textures(entry->fragment_program, tex_formats, GXM_TEXTURE_UNITS);
    }
    return 0;
}

u32 gxm_set_precomputed_vertex_state(u32 context, u32 state) {
    GxmContext* found = find_context(context);
    if (found == NULL) {
        return GXM_ERROR_INVALID_POINTER;
    }
    found->precomputed_vertex = state;
    return 0;
}

u32 gxm_set_precomputed_fragment_state(u32 context, u32 state) {
    GxmContext* found = find_context(context);
    if (found == NULL) {
        return GXM_ERROR_INVALID_POINTER;
    }
    found->precomputed_fragment = state;
    return 0;
}

u32 gxm_context_get_vertex_uniform(u32 context, u32 index) {
    const GxmContext* found = find_context(context);
    if (found == NULL || index >= GXM_UNIFORM_BUFFERS) {
        return 0;
    }
    return found->vertex_uniforms[index];
}

u32 gxm_context_get_fragment_uniform(u32 context, u32 index) {
    const GxmContext* found = find_context(context);
    if (found == NULL || index >= GXM_UNIFORM_BUFFERS) {
        return 0;
    }
    return found->fragment_uniforms[index];
}

u32 gxm_test_texture_snapshot_word(u32 context, u32 fragment, u32 unit, u32 word) {
    const GxmContext* found = find_context(context);
    if (found == NULL || unit >= GXM_TEXTURE_UNITS || word >= 4) {
        return 0;
    }
    const u8* const bytes = fragment ? found->fragment_texture_data[unit] : found->vertex_texture_data[unit];
    return load_bytes32(bytes, word * 4);
}

u32 gxm_test_precomputed_texture_word(u32 state, u32 unit, u32 word) {
    const GxmPrecomputed* entry = find_precomputed(state);
    if (entry == NULL || unit >= GXM_TEXTURE_UNITS || word >= 4) {
        return 0;
    }
    return load_bytes32(entry->texture_data[unit], word * 4);
}

/* ------------------------------------------------------------------ report */

/* W2048_TRACE_LOADCENSUS=1: GXM table occupancy (used/capacity) at a track-load boundary (called from fios.c). */
void gxm_load_census(int load) {
    static int on = -1;
    if (on < 0) { const char* e = getenv("W2048_TRACE_LOADCENSUS"); on = (e && e[0] && e[0] != '0'); }
    if (!on) return;
    int ctx = 0, rt = 0, prog = 0, surf = 0, tex = 0, pat = 0, pvp = 0, pfp = 0;
    for (int i = 0; i < GXM_MAX_CONTEXTS; i++) ctx += contexts[i].used;
    for (int i = 0; i < GXM_MAX_RENDER_TARGETS; i++) rt += render_targets[i].used;
    for (int i = 0; i < programs_capacity; i++) prog += programs[i].used;
    for (int i = 0; i < GXM_MAX_SURFACES; i++) surf += surfaces[i].used;
    for (int i = 0; i < textures_capacity; i++) tex += textures[i].used;
    for (int i = 0; i < GXM_MAX_PATCHERS; i++) pat += patchers[i].used;
    for (int i = 0; i < patched_vertex_capacity; i++) pvp += patched_vertex_programs[i].used;
    for (int i = 0; i < patched_fragment_capacity; i++) pfp += patched_fragment_programs[i].used;
    fprintf(stderr, "[loadcensus] load=%d gxm contexts=%d/%d rt=%d/%d programs=%d/%d surfaces=%d/%d textures=%d/%d "
            "patchers=%d/%d patched_vp=%d/%d patched_fp=%d/%d precomputed=%u/%d sync=%d/%d sync_free=%d gpu_regions=%d/%d "
            "programs_registered=%u scenes=%u draws=%u next_target_id=%u object_zone_used=%u/%u "
            "free_blocks=%u deduped=%u released=%u\n",
            load, ctx, GXM_MAX_CONTEXTS, rt, GXM_MAX_RENDER_TARGETS, prog, programs_capacity, surf, GXM_MAX_SURFACES,
            tex, textures_capacity, pat, GXM_MAX_PATCHERS, pvp, patched_vertex_capacity, pfp, patched_fragment_capacity,
            precomputed_count, precomputed_capacity, sync_object_count, GXM_MAX_SYNC_OBJECTS, sync_free_count,
            gpu_region_count, GXM_MAX_GPU_REGIONS, programs_registered, scene_count, draw_calls, next_target_id,
            next_object - GXM_OBJECT_BASE, (u32)GXM_OBJECT_SIZE, object_free_count, programs_deduped, programs_released);
    fprintf(stderr, "[loadcensus] load=%d texinit hit=%u fresh=%u fresh_by_zone heap=%u memblock=%u gxmobj=%u tls=%u other=%u "
            "sample=%08x,%08x,%08x,%08x\n", load, tex_census.hit, tex_census.fresh, tex_census.zone_fresh[0],
            tex_census.zone_fresh[1], tex_census.zone_fresh[2], tex_census.zone_fresh[3], tex_census.zone_fresh[4],
            tex_census.sample[0], tex_census.sample[1], tex_census.sample[2], tex_census.sample[3]);
    memset(&tex_census, 0, sizeof tex_census);
    {
        int stale = 0;
        for (int i = 0; i < textures_capacity; i++) stale += textures[i].used && texture_entry_is_stale(&textures[i]);
        fprintf(stderr, "[loadcensus] load=%d texdropped_free=%u texswept=%u stale_now=%d\n", load, texture_entries_dropped,
                texture_entries_swept, stale);
    }
}

void gxm_report(FILE* out) {
    corrupt_report(out);
    u32 in_use[8];
    memset(in_use, 0, sizeof in_use);
    for (int index = 0; index < GXM_MAX_CONTEXTS; index++) in_use[0] += contexts[index].used;
    for (int index = 0; index < GXM_MAX_RENDER_TARGETS; index++) in_use[1] += render_targets[index].used;
    for (int index = 0; index < programs_capacity; index++) in_use[2] += programs[index].used;
    for (int index = 0; index < GXM_MAX_SURFACES; index++) in_use[3] += surfaces[index].used;
    for (int index = 0; index < textures_capacity; index++) in_use[4] += textures[index].used;
    in_use[5] = precomputed_count;
    for (int index = 0; index < GXM_MAX_PATCHERS; index++) in_use[6] += patchers[index].used;
    in_use[7] = (u32)sync_object_count;

    fprintf(out, "gxm             : %u programs registered, %u scenes, %u draws, "
                 "%u display callbacks\n", programs_registered, scene_count, draw_calls,
            display_callbacks);
    fprintf(out, "gxm draws       : %u boundary calls, %u recorded, %u refused (no program), "
                 "%u refused (no index buffer), %u skipped (0 indices), "
                 "%u with an index buffer outside the declared GPU regions\n",
            draw_boundary_calls, draw_calls, null_program_draws, null_index_draws,
            empty_index_draws, off_region_index_draws);
    fprintf(out, "gxm objects     : %u contexts, %u render targets, %u programs, %u surfaces, "
                 "%u textures, %u precomputed, %u patchers, %u sync objects\n",
            in_use[0], in_use[1], in_use[2], in_use[3], in_use[4], in_use[5], in_use[6],
            in_use[7]);
    fprintf(out, "gxm precomputed : %u used (%d capacity), %llu lookups, %llu misses\n",
            precomputed_count, precomputed_capacity,
            (unsigned long long)precomputed_lookups,
            (unsigned long long)precomputed_misses);
    (void)missing_lookups;
    gxm_census_report();
    gxm_capture_finish();
}
