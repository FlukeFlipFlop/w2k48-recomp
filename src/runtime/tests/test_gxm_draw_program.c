// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

/* Which program a draw resolves to, and what a NULL set means.
 *
 * Two contracts meet here, and the difference between them is a broken screen:
 *
 *   - `sceGxmSetVertexProgram(context, NULL)` / `...FragmentProgram(context, NULL)` *clear* the
 *     context's program. The SDK allows the NULL set only so that programs can be destroyed and
 *     says the context "will return an error if the user attempts a draw call with a NULL vertex
 *     program" (gxm/context.h). The reference implementation keeps the previous program instead
 *     (both setters return early on NULL); this runtime follows the SDK and clears. The guest
 *     reached that path eleven times a frame on the ship preview only because its shader
 *     registrations had failed, so a NULL set made *intent* is unverified (ANOM-046) - what is
 *     pinned here is that a cleared program refuses the draw rather than painting the part with
 *     the *previous* part's shader and vertex layout.
 *
 *   - A *precomputed* state stands in for the plain program on `sceGxmDrawPrecomputed` only, and
 *     that is the reference's shape too: `gxmDrawElementGeneral` never reads
 *     `precomputed_fragment_state` and answers NULL_PROGRAM, while `sceGxmDrawPrecomputed` resolves
 *     `fragment_state ? fragment_state->program : context->state.fragment_program`. The engine's
 *     frontend relies on the second half (it clears both plain programs and then draws), and the
 *     first half is what keeps a cleared program from silently inheriting a bound precomputed
 *     material.
 *
 * Run it with `make test`. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>

#include "guest.h"
#include "gxm.h"
#include "hle.h"

#define CONTEXT_ADDRESS 0x1000u
#define CONTEXT_PARAMS 0x2000u   /* SceGxmInitializeParams */
#define FRAGMENT_PROGRAM 0x3000u
#define VERTEX_PROGRAM 0x4000u
#define PRECOMPUTED_STATE 0x5000u
#define PRECOMPUTED_MEM 0x6000u
#define INDEX_DATA 0x7000u
#define PROGRAM_BASE 0x100000u
#define ID_OUT_BASE 0x200000u

/* A `SceGxmTexture` as the guest builds one: `LINEAR` (type 3), base format 12 (U8U8U8U8), the
 * width/height stored as `size - 1`, the data pointer in the 30-bit `data_addr` field (>> 2). */
static void put_texture(u8* region, u32 address, u32 data, u32 width, u32 height) {
    u32 words[4];
    words[0] = 0;
    words[1] = (3u << 29) | (12u << 24) | ((width - 1u) << 12) | (height - 1u);
    words[2] = data & ~3u;
    words[3] = 0;
    memcpy(region + address, words, sizeof words);
}

int main(void) {
    u8* region = mmap(NULL, 0x100000000ull, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    assert(region != MAP_FAILED);
    gxm_init(region);
    assert(gxm_initialize(CONTEXT_PARAMS) == 0);

    u32 context = 0;
    assert(gxm_create_context(CONTEXT_PARAMS, CONTEXT_ADDRESS) == 0);
    memcpy(&context, region + CONTEXT_ADDRESS, sizeof context);  /* guest offsets address the region */
    assert(context != 0);

    /* No program has been set at all: the draw is refused with the error the SDK names. */
    assert(gxm_draw(context, 4 /* triangles */, 0 /* u16 */, INDEX_DATA, 3) ==
           GXM_ERROR_NULL_PROGRAM);

    /* A set program sticks, and the draw is allowed. */
    assert(gxm_set_vertex_program(context, VERTEX_PROGRAM) == 0);
    assert(gxm_set_fragment_program(context, FRAGMENT_PROGRAM) == 0);
    assert(gxm_draw(context, 4, 0, INDEX_DATA, 3) == 0);

    /* A NULL fragment set *clears* it, and the next draw is refused - this is the shape of the
     * engine's "no material for this part" path, and the whole point of the test. */
    assert(gxm_set_fragment_program(context, 0) == 0);
    assert(gxm_draw(context, 4, 0, INDEX_DATA, 3) == GXM_ERROR_NULL_PROGRAM);

    /* ...and setting it again re-enables the draw. */
    assert(gxm_set_fragment_program(context, FRAGMENT_PROGRAM) == 0);
    assert(gxm_draw(context, 4, 0, INDEX_DATA, 3) == 0);

    /* A precomputed state is *not* a stand-in on a regular draw. The SDK (gxm/context.h) says it
     * overrides the context's program "for future draw calls", and the reference only honours it in
     * `sceGxmDrawPrecomputed`: `gxmDrawElementGeneral` never looks at `precomputed_fragment_state`
     * and answers `SCE_GXM_ERROR_NULL_PROGRAM` when the context's own program is cleared. Both
     * halves are pinned here - the first attempt at this runtime resolved the precomputed program on
     * every draw, which made a cleared program look bound and let a regular draw inherit a
     * material that was never set on the context. */
    {
        enum { EARLY_DRAW = 0x8800u, EARLY_DRAW_MEM = 0x9800u, EARLY_STREAMS = 0xb800u };
        const u32 stream = ID_OUT_BASE;
        memcpy(region + EARLY_STREAMS, &stream, sizeof stream);

        assert(gxm_precomputed_fragment_state_init(PRECOMPUTED_STATE, FRAGMENT_PROGRAM, PRECOMPUTED_MEM) == 0);
        assert(gxm_set_precomputed_fragment_state(context, PRECOMPUTED_STATE) == 0);
        assert(gxm_set_fragment_program(context, 0) == 0);
        assert(gxm_draw(context, 4, 0, INDEX_DATA, 3) == GXM_ERROR_NULL_PROGRAM);

        /* A precomputed *draw* is the one the state is for. */
        assert(gxm_precomputed_draw_init(EARLY_DRAW, VERTEX_PROGRAM, EARLY_DRAW_MEM) == 0);
        assert(gxm_precomputed_draw_set_all_vertex_streams(EARLY_DRAW, EARLY_STREAMS) == 0);
        gxm_precomputed_draw_set_params(EARLY_DRAW, 4, 0, INDEX_DATA, 3);
        assert(gxm_draw_precomputed(context, EARLY_DRAW) == 0);

        /* ...and the precomputed draw wrote nothing back into the context: with the state cleared
         * the regular draw is refused again, exactly as it was before the precomputed draw. */
        assert(gxm_set_precomputed_fragment_state(context, 0) == 0);
        assert(gxm_draw(context, 4, 0, INDEX_DATA, 3) == GXM_ERROR_NULL_PROGRAM);
        assert(gxm_context_get_vertex_uniform(context, 0) == 0);
        assert(gxm_context_get_fragment_uniform(context, 0) == 0);
    }

    /* An indexed draw names its indices in guest memory, and the renderer resolves that address
     * through its own mappings: address 0 is the start of the region, so the index upload reads
     * whatever is there as geometry. The SDK answers a NULL pointer argument with an error
     * (gxm/context.h), and a zero count draws nothing - the runtime drops both, and counts them
     * (ANOM-047). */
    assert(gxm_set_fragment_program(context, FRAGMENT_PROGRAM) == 0);
    assert(gxm_draw(context, 4, 0, 0, 3) == GXM_ERROR_INVALID_POINTER);
    assert(gxm_draw(context, 4, 0, INDEX_DATA, 0) == 0);
    assert(gxm_draw_instanced(context, 4, 0, 0, 3, 0) == GXM_ERROR_INVALID_POINTER);
    assert(gxm_draw(context, 4, 0, INDEX_DATA, 3) == 0);
    assert(hle_lookup("SceGxm", "sceGxmDraw") != NULL);
    assert(hle_lookup("SceGxm", "sceGxmDrawInstanced") != NULL);

    /* `sceGxmMapVertexUsseMemory` / `...FragmentUsseMemory` answer the guest address of the mapping
     * and declare the range as GPU-visible. The old answer was offset 0 - an invention that told
     * the engine its USSE pool started at address 0 - and the declaration was dropped entirely, so
     * a pool outside the ranges `sceGxmMapMemory` had already covered was never mapped and every
     * draw reading it was dropped (ANOM-047). */
    {
        enum { USSE_BASE = 0x9ef54000u, USSE_SIZE = 0x100000u, OFFSET_OUT = 0x8000u };
        u32 offset = 0;
        memcpy(region + OFFSET_OUT, &offset, sizeof offset);
        assert(gxm_map_vertex_usse_memory(USSE_BASE, USSE_SIZE, OFFSET_OUT) == 0);
        memcpy(&offset, region + OFFSET_OUT, sizeof offset);
        assert(offset == USSE_BASE);
        offset = 0;
        memcpy(region + OFFSET_OUT, &offset, sizeof offset);
        assert(gxm_map_fragment_usse_memory(USSE_BASE, USSE_SIZE, OFFSET_OUT) == 0);
        memcpy(&offset, region + OFFSET_OUT, sizeof offset);
        assert(offset == USSE_BASE);
        assert(gxm_map_vertex_usse_memory(0, USSE_SIZE, OFFSET_OUT) == GXM_ERROR_INVALID_POINTER);
        assert(gxm_map_vertex_usse_memory(USSE_BASE, USSE_SIZE, 0) == GXM_ERROR_INVALID_POINTER);
    }

    /* The runtime's own zones are declared GPU-visible from the first `sceGxmBeginScene`: the engine
     * draws race geometry out of the C heap, which the guest never declares, and everything the
     * renderer does not find in the declarations is a draw it logs and drops (ANOM-047). */
    {
        enum { HEAP_BASE = 0x82000000u, HEAP_SIZE = 0x10000000u };
        assert(gxm_gpu_region_covers(HEAP_BASE + 0x1000, 0x100) == 0);
        gxm_declare_runtime_zones();
        assert(gxm_gpu_region_covers(HEAP_BASE + 0x1000, 0x100) == 1);
        assert(gxm_gpu_region_covers(HEAP_BASE + HEAP_SIZE - 0x100, 0x100) == 1);
        assert(gxm_gpu_region_covers(HEAP_BASE + HEAP_SIZE, 0x100) == 0);
        gxm_declare_runtime_zones();   /* idempotent */
    }

    /* `sceGxmDrawPrecomputed` must record the draw its handle describes.
     *
     * The handle is opaque to the guest (gxm.h: `SceGxmPrecomputedDraw { unsigned int data[11] }`),
     * so the parameters only exist because our own `...SetParams` and `...SetAllVertexStreams` stored
     * them. Both were `(void)`-ed and the draw itself was `record_draw(found, 0, 0, 0, 0, 1)`, which
     * is a legal draw with count 0 - so every precomputed draw rendered nothing. Measured on a race:
     * 1,177 of 1,530 draws were that shape (74 %), on both the attract and the campaign route, while
     * the reference's capture has 0 of 6,344. A world draw is exactly this call, which makes the
     * empty record a silent "the whole scene is missing" (2026-10-28). */
    {
        enum {
            PRECOMPUTED_DRAW = 0x9000u,
            PRECOMPUTED_DRAW_MEM = 0xa000u,
            STREAM_ARRAY = 0xb000u,
            STREAM_A = 0xc000u,
            STREAM_B = 0xd000u,
        };
        const u32 streams[2] = { STREAM_A, STREAM_B };
        memcpy(region + STREAM_ARRAY, streams, sizeof streams);

        assert(gxm_set_vertex_program(context, VERTEX_PROGRAM) == 0);
        assert(gxm_set_fragment_program(context, FRAGMENT_PROGRAM) == 0);

        /* Nothing set yet: the handle is not a draw, and the call says so instead of recording an
         * empty one. */
        const u32 before = gxm_draw_recorded_count();
        assert(gxm_draw_precomputed(context, PRECOMPUTED_DRAW) == GXM_ERROR_INVALID_POINTER);
        assert(gxm_draw_recorded_count() == before);

        assert(gxm_precomputed_draw_init(PRECOMPUTED_DRAW, VERTEX_PROGRAM, PRECOMPUTED_DRAW_MEM) == 0);
        assert(gxm_precomputed_draw_set_all_vertex_streams(PRECOMPUTED_DRAW, STREAM_ARRAY) == 0);
        gxm_precomputed_draw_set_params(PRECOMPUTED_DRAW, 4 /* triangles */, 0 /* u16 */, INDEX_DATA,
                                        48);

        /* The count reaches the draw: an empty record would leave the counter untouched. */
        assert(gxm_draw_precomputed(context, PRECOMPUTED_DRAW) == 0);
        assert(gxm_draw_recorded_count() == before + 1);

        /* A parameter set with no geometry draws nothing - and says so, rather than recording an
         * empty draw that looks like a program with nothing to do. */
        gxm_precomputed_draw_set_params(PRECOMPUTED_DRAW, 4, 0, INDEX_DATA, 0);
        assert(gxm_draw_precomputed(context, PRECOMPUTED_DRAW) == 0);
        assert(gxm_draw_recorded_count() == before + 1);

        /* A NULL index pointer is the SDK's INVALID_POINTER, as it is for the plain draw. */
        gxm_precomputed_draw_set_params(PRECOMPUTED_DRAW, 4, 0, 0, 48);
        assert(gxm_draw_precomputed(context, PRECOMPUTED_DRAW) == GXM_ERROR_INVALID_POINTER);
        assert(gxm_draw_recorded_count() == before + 1);

        /* Put it back, so the rest of the test sees a healthy context. */
        gxm_precomputed_draw_set_params(PRECOMPUTED_DRAW, 4, 0, INDEX_DATA, 48);
        assert(gxm_draw_precomputed(context, PRECOMPUTED_DRAW) == 0);
        assert(gxm_draw_recorded_count() == before + 2);
    }

    /* The two setters the engine calls most, through the import table the guest uses. */
    assert(hle_lookup("SceGxm", "sceGxmSetVertexProgram") != NULL);
    assert(hle_lookup("SceGxm", "sceGxmSetFragmentProgram") != NULL);
    assert(hle_lookup("SceGxm", "sceGxmSetPrecomputedFragmentState") != NULL);

    /* The table the id comes out of must keep handing ids out. The frontend registers 203 shaders
     * and the old fixed 128 answered OUT_OF_MEMORY for the rest, which the engine stored as the
     * *material's* shader handle - so a material's shader was an error code, the create that
     * followed asked for id 0, and eleven of the ship preview's parts were drawn with no program
     * (ANOM-046, GUARDRAILS 56). Register well past the initial capacity and require a distinct,
     * nonzero id for every one. */
    {
        enum { REGISTRATIONS = 400, PROGRAM_STRIDE = 0x100 };
        static u32 ids[REGISTRATIONS];
        for (u32 index = 0; index < REGISTRATIONS; index++) {
            const u32 program = PROGRAM_BASE + index * PROGRAM_STRIDE;
            const u32 gxp_magic = 0x00505847u;
            memcpy(region + program, &gxp_magic, sizeof gxp_magic);
            const u32 id_out = ID_OUT_BASE + index * 4;
            assert(gxm_shader_patcher_register_program(0, program, id_out) == 0);
            memcpy(&ids[index], region + id_out, sizeof ids[index]);
            assert(ids[index] != 0);
            for (u32 other = 0; other < index; other++) {
                assert(ids[other] != ids[index]);
            }
        }
    }

    /* Precomputed draw and state table must grow dynamically. A race loads thousands of
     * track and building chunk precomputed draws (exceeding initial capacity). */
    {
        enum { PRECOMPUTED_TEST_COUNT = 2500, PRECOMP_STRIDE = 0x40, STREAM_ARRAY = 0xb000u };
        for (u32 index = 0; index < PRECOMPUTED_TEST_COUNT; index++) {
            const u32 draw_addr = 0x300000u + index * PRECOMP_STRIDE;
            assert(gxm_precomputed_draw_init(draw_addr, VERTEX_PROGRAM, PRECOMPUTED_MEM) == 0);
            assert(gxm_precomputed_draw_set_all_vertex_streams(draw_addr, STREAM_ARRAY) == 0);
            gxm_precomputed_draw_set_params(draw_addr, 4, 0, INDEX_DATA, 48);
            assert(gxm_draw_precomputed(context, draw_addr) == 0);
        }
    }

    /* Precomputed vertex and fragment state lifecycle: register-everything-then-draw sequence.
     * All setters (default uniform buffer, all uniform buffers, indexed uniform buffer, textures)
     * must retain their arguments across table resizes, and when precomputed states are bound
     * to a context, their uniforms and textures must reach the context upon drawing. */
    {
        enum {
            STATE_COUNT = 1500,
            VSTATE_BASE = 0x2000000u,
            FSTATE_BASE = 0x2400000u,
            DRAW_BASE = 0x2800000u,
            UBO_PTR_BASE = 0x2c00000u,
            STRIDE = 0x400u,
            STREAM_ARRAY = 0xb000u
        };

        /* Step 1: Register all states and populate uniforms/textures. */
        for (u32 i = 0; i < STATE_COUNT; i++) {
            const u32 vstate = VSTATE_BASE + i * STRIDE;
            const u32 fstate = FSTATE_BASE + i * STRIDE;
            const u32 draw = DRAW_BASE + i * STRIDE;
            const u32 ubo_ptrs = UBO_PTR_BASE + i * 0x40u;

            assert(gxm_precomputed_vertex_state_init(vstate, VERTEX_PROGRAM, 0x1000u) == 0);
            assert(gxm_precomputed_fragment_state_init(fstate, FRAGMENT_PROGRAM, 0x1000u) == 0);
            assert(gxm_precomputed_draw_init(draw, VERTEX_PROGRAM, 0x1000u) == 0);
            assert(gxm_precomputed_draw_set_all_vertex_streams(draw, STREAM_ARRAY) == 0);
            gxm_precomputed_draw_set_params(draw, 4, 0, INDEX_DATA, 48);

            const u32 v_def = 0x3000000u + i * 0x100u;
            const u32 f_def = 0x4000000u + i * 0x100u;
            assert(gxm_precomputed_vertex_state_set_default_uniform_buffer(vstate, v_def) == 0);
            assert(gxm_precomputed_fragment_state_set_default_uniform_buffer(fstate, f_def) == 0);

            /* Fill 15 pointers in guest memory for set_all_uniform_buffers */
            for (u32 b = 0; b < 15; b++) {
                const u32 ubo_val = 0x5000000u + (i * 16 + b) * 0x40u;
                memcpy(region + ubo_ptrs + b * 4, &ubo_val, 4);
            }
            assert(gxm_precomputed_vertex_state_set_all_uniform_buffers(vstate, ubo_ptrs) == 0);
            assert(gxm_precomputed_fragment_state_set_all_uniform_buffers(fstate, ubo_ptrs) == 0);

            /* Override a specific uniform buffer */
            const u32 v_override = 0x77000000u + i;
            const u32 f_override = 0x88000000u + i;
            assert(gxm_precomputed_vertex_state_set_uniform_buffer(vstate, 2, v_override) == 0);
            assert(gxm_precomputed_fragment_state_set_uniform_buffer(fstate, 3, f_override) == 0);
        }

        /* Step 2: Verify all state getters return correct values post-table-growth. */
        for (u32 i = 0; i < STATE_COUNT; i++) {
            const u32 vstate = VSTATE_BASE + i * STRIDE;
            const u32 fstate = FSTATE_BASE + i * STRIDE;
            const u32 v_def = 0x3000000u + i * 0x100u;
            const u32 f_def = 0x4000000u + i * 0x100u;

            assert(gxm_precomputed_vertex_state_get_default_uniform_buffer(vstate) == v_def);
            assert(gxm_precomputed_fragment_state_get_default_uniform_buffer(fstate) == f_def);
        }

        /* Step 3: a precomputed draw uses the state's bindings without writing them back into the
         * context. The context's own uniform arrays stay what the last regular setter left them
         * (nothing here), so a regular draw that follows does not inherit a precomputed material -
         * the reference reads the state's buffers directly at draw time and never copies them onto
         * the context. */
        for (u32 i = 0; i < 20; i++) {
            const u32 idx = (i * 73) % STATE_COUNT;
            const u32 vstate = VSTATE_BASE + idx * STRIDE;
            const u32 fstate = FSTATE_BASE + idx * STRIDE;
            const u32 draw = DRAW_BASE + idx * STRIDE;

            assert(gxm_set_precomputed_vertex_state(context, vstate) == 0);
            assert(gxm_set_precomputed_fragment_state(context, fstate) == 0);
            assert(gxm_draw_precomputed(context, draw) == 0);

            const u32 expected_v_def = 0x3000000u + idx * 0x100u;
            const u32 expected_f_def = 0x4000000u + idx * 0x100u;

            /* The state still holds what its setters were given... */
            assert(gxm_precomputed_vertex_state_get_default_uniform_buffer(vstate) == expected_v_def);
            assert(gxm_precomputed_fragment_state_get_default_uniform_buffer(fstate) == expected_f_def);
            /* ...and the context was not touched by the precomputed draw. */
            assert(gxm_context_get_vertex_uniform(context, 0) == 0);
            assert(gxm_context_get_vertex_uniform(context, 1) == 0);
            assert(gxm_context_get_vertex_uniform(context, 3) == 0);
            assert(gxm_context_get_fragment_uniform(context, 0) == 0);
            assert(gxm_context_get_fragment_uniform(context, 4) == 0);
        }

        /* Step 4: Re-initialize states at the same address (simulating race exit and reload)
         * and verify all stale uniform buffers are cleared to 0. */
        const u32 test_vstate = VSTATE_BASE;
        assert(gxm_precomputed_vertex_state_get_default_uniform_buffer(test_vstate) != 0);
        assert(gxm_precomputed_vertex_state_init(test_vstate, VERTEX_PROGRAM, 0x1000u) == 0);
        assert(gxm_precomputed_vertex_state_get_default_uniform_buffer(test_vstate) == 0);

        const u32 test_fstate = FSTATE_BASE;
        assert(gxm_precomputed_fragment_state_get_default_uniform_buffer(test_fstate) != 0);
        assert(gxm_precomputed_fragment_state_init(test_fstate, FRAGMENT_PROGRAM, 0x1000u) == 0);
        assert(gxm_precomputed_fragment_state_get_default_uniform_buffer(test_fstate) == 0);
    }

    /* The `SceGxmTexture` record is snapshotted at bind time, not re-read at draw time.
     *
     * The guest builds these records in its own stack frames and returns before the draw happens:
     * `FUN_813f10c4` fills a 16-descriptor array on its stack, calls
     * `sceGxmPrecomputedFragmentStateSetAllTextures`, and its frame is gone by the time
     * `sceGxmDrawPrecomputed` runs. A runtime that stored the *address* and read it at draw time
     * read matrices and the previous material's descriptors - the `Unnormalized texture sampled
     * with texel coordinates (3542x3577...)` lines. The reference snapshots the 16-byte struct by
     * value; so does this runtime, and this block pins it.
     *
     * The descriptors sit above 0x81000000 because that is where the guest's own records live: a
     * test that puts them near address 0 tests a different routine (GUARDRAILS 18). */
    {
        enum {
            TEX_DESC = 0x81100000u,
            TEX_DATA = 0x91200000u,
            TEX_ARRAY = 0x91300000u,
            TEX_TMP = 0x91400000u,
        };
        u32 before[4];
        u32 after[4];

        /* A bound context unit keeps the bytes it was bound with. */
        put_texture(region, TEX_DESC, TEX_DATA, 4, 4);
        memcpy(before, region + TEX_DESC, sizeof before);
        assert(gxm_set_fragment_texture(context, 0, TEX_DESC) == 0);
        for (u32 word = 0; word < 4; word++) {
            assert(gxm_test_texture_snapshot_word(context, 1, 0, word) == before[word]);
        }

        /* The caller's frame is reused for something else - a different texture in the same slot. */
        put_texture(region, TEX_DESC, TEX_DATA, 8, 8);
        memcpy(after, region + TEX_DESC, sizeof after);
        assert(before[1] != after[1]);
        for (u32 word = 0; word < 4; word++) {
            assert(gxm_test_texture_snapshot_word(context, 1, 0, word) == before[word]);
        }

        /* `SetAllTextures` keeps only the units that hold a real descriptor. `FUN_813f10c4` writes
         * just the units its material uses and leaves the rest as uninitialized stack bytes, so the
         * unused slots must not be stored at all. */
        assert(gxm_precomputed_fragment_state_init(PRECOMPUTED_STATE, FRAGMENT_PROGRAM, PRECOMPUTED_MEM) == 0);
        memset(region + TEX_ARRAY, 0xFF, 16 * 16);   /* every slot garbage */
        put_texture(region, TEX_TMP, TEX_DATA, 16, 16);
        memcpy(region + TEX_ARRAY, region + TEX_TMP, 16);   /* ...except slot 0 */
        assert(gxm_precomputed_fragment_state_set_all_textures(PRECOMPUTED_STATE, TEX_ARRAY) == 0);
        u32 slot0[4];
        memcpy(slot0, region + TEX_ARRAY, sizeof slot0);
        for (u32 word = 0; word < 4; word++) {
            assert(gxm_test_precomputed_texture_word(PRECOMPUTED_STATE, 0, word) == slot0[word]);
        }
        for (u32 word = 0; word < 4; word++) {
            assert(gxm_test_precomputed_texture_word(PRECOMPUTED_STATE, 1, word) == 0);
        }
        /* ...and the snapshot survives the array being overwritten. */
        memset(region + TEX_ARRAY, 0x00, 16 * 16);
        for (u32 word = 0; word < 4; word++) {
            assert(gxm_test_precomputed_texture_word(PRECOMPUTED_STATE, 0, word) == slot0[word]);
        }

        /* Unbinding a unit drops both the address and the snapshot (`sceGxmSetFragmentTexture(ctx,
         * index, NULL)` is the engine's untextured-UI path). */
        assert(gxm_set_fragment_texture(context, 0, 0) == 0);
        for (u32 word = 0; word < 4; word++) {
            assert(gxm_test_texture_snapshot_word(context, 1, 0, word) == 0);
        }
        assert(gxm_set_precomputed_fragment_state(context, 0) == 0);
    }

    printf("gxm draw program test ok: a NULL set clears, the draw is refused with "
           "SCE_GXM_ERROR_NULL_PROGRAM, a precomputed state stands in only for a precomputed draw "
           "without writing back into the context, texture records are snapshotted at bind time, "
           "and the program table keeps handing out ids past its initial capacity\n");
    return 0;
}
