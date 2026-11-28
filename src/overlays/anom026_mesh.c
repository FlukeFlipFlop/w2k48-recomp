// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

/* src/overlays/anom026_mesh.c - the BootFlowCanvas mesh builder family (ANOM-026)
 *
 * Lane B. This file is a *reading* of eight guest
 * functions, not code the runtime links: each function below is a hand-written reconstruction of
 * what the recompiled C does, with the guest calling convention removed and the value names put
 * back, so the pipeline can be read without decoding 10,000 lines of one-statement-per-instruction
 * C again.
 *
 * Provenance, for every claim in this file:
 *   - the function-level emission of the same translation the runtime executes
 *     (`src/recompiler/emit_fn_c.py --fold-temps --inline-calls --depth 2`);
 *   - the raw IR (`build/ir-eboot.txt`) for the operand order of the float operations; the
 *     `0x81......` comments name the guest block each claim comes from;
 *   - `data/callgraph/` for the call edges, and the measured 288 x 24-byte vertex buffer this family feeds.
 *
 * The family, in call order:
 *
 *      FUN_812f29ee  mesh_stream_reserve    - bump a cursor inside a per-stream region
 *        FUN_812f2d28 mesh_stream_append    - reserve N words, copy the payload into them
 *          FUN_812f2a50 mesh_submit         - bind programs/stream/texture, then sceGxmDraw
 *            FUN_812f2dac mesh_flush        - submit with nothing new appended
 *
 *      FUN_81022496  emit_quad               - one 6-vertex quad from (u0, v0, du, dv)
 *      FUN_810225f0  emit_atlas_cell_quad    - the same quad, its step taken from the texture
 *      FUN_81022db0  emit_atlas_grid         - the loop-driven builder around the same appends
 *      FUN_8103da80  boot_canvas_draw        - a screen's draw method; draws the fullscreen quad
 *
 * None of these is called during the first 20M blocks of the boot (the call graph's dynamic trace
 * has no edge into them), which is why ANOM-026 is a title-screen bug and not a loader bug.
 *
 * **Correction, task 31:** the 288-vertex mesh ANOM-026 measures is *not* built by
 * `emit_atlas_grid`/`emit_atlas_cell_quad`. `W2048_TRACE_ANOM026` prints the calling `r14` and all
 * 288 collinear appends come from `FUN_810387b4` at `0x8103b04b..0x8103b125` - 32 iterations of
 * nine vertices, the `BootFlowCanvas` ring (inner radius 1.5, outer 2.15, `pi/16` apart, centre
 * y = -0.885), read out of the function's disassembly (each ring vertex is the centre plus the
 * ring radius times a sine or cosine term). Both axes used the same `_FSin` result because the two calls per
 * iteration differ only in the tag in `r0`; see `docs/notes/hle-abi.md`, "`_FSin` takes a tag in `r0`".
 * The two emitters above are still not executed at any budget reached so far.
 *
 * Guest memory is addressed the way the runtime addresses it (PLAN D06: guest addresses index one
 * flat region, so no host pointer appears anywhere in a lifted block). The helpers below are the
 * accessors this file needs; they are for reading, not a runtime.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "guest.h"
#include "overlays.h"
#include "guest_fn_c.h"

/* A reading, compiled only for the syntax check that keeps it from drifting
 * (`gcc -DW2048_OVERLAY_READINGS=1 -Wall -Wextra -fsyntax-only -Isrc/runtime`). It is in the
 * link as an object with nothing in it, and deliberately so: this family does not execute in the
 * first 20M blocks, so an overlay here would be unverified code that first runs on the title
 * screen - the one screen ANOM-026 is about. When a run can reach the title screen, the eight
 * functions below are the shapes to transcribe into `overlay_fn_<entry>` and register in
 * `src/overlays/overlays.c`; the contract is in overlays.h and the delegation rule means an
 * overlay never has to know about interior blocks. */
#ifndef W2048_OVERLAY_READINGS
#define W2048_OVERLAY_READINGS 0
#endif

#if W2048_OVERLAY_READINGS

static u32 ld32(GuestCtx* c, u32 a) { return ir_read32_impl(c, a); }
static void st32(GuestCtx* c, u32 a, u32 v) { ir_write32_impl(c, a, v); }
static void st16(GuestCtx* c, u32 a, u16 v) { ir_write16_impl(c, a, v); }
static void copy(GuestCtx* c, u32 dst, u32 src, u32 bytes) {
    memcpy(c->mem + dst, c->mem + src, bytes);
}

/* ==========================================================================================
 * 1. The vertex streams
 * ==========================================================================================
 *
 * The object the whole family passes around (`obj`, `r0` in the guest) is one mesh's draw state.
 * The offsets this file relies on, each read or written by the code quoted beside it:
 *
 *      +0x04  the stream reservoir's state (the argument of mesh_stream_reserve, FUN_812f29ee)
 *      +0x08  this mesh's {charged, left} pair (FUN_812f29ee's cursor argument)
 *      +0x1c  viewport width  (u32)  - the runtime's W2048_TRACE_MATRIX reads this same word
 *      +0x20  viewport height (u32)
 *      +0x28  u16, cleared by mesh_flush
 *      +0x2a  u16, cleared by mesh_flush
 *      +0x30  u32, cleared by mesh_flush (the draw's target word)
 *
 * A vertex is three appends, one per attribute *stream* (the word `sceGxmSetVertexStream` takes),
 * and the measured 24-byte stride { F32x2 uv; F32x4 pos; } is
 *
 *      stream 0: 2 words = (u, v)          <- the pair ANOM-026 is about
 *      stream 1: 4 words = (x, y, z, w)    <- not derived by the shader: the guest writes it
 *      stream 2: 2 words = a constant      <- {0.0f, 1.0f}, from emit_quad's stack
 *
 * For the composite draw `pos` is `(2u-1, 1-2v, 0, flag)` (title-background-fonts/RESULT.md),
 * i.e. a second copy of the same uv pair in clip space. A uv mispairing therefore appears twice
 * in the buffer, which is why the two columns move together when it happens.
 */

/* FUN_812f29ee - 7 blocks, 0x812f29ee..0x812f2a34, 70 instructions. The reservoir's bump
 * allocator: `state` = { +0x04 limit, +0x08 cursor, +0x0c window }, `cursor` = { charged, left }.
 *
 * The guest computes `(cursor + align - 1) & ~(window - 1)` - an align-down of the last byte the
 * request touches - so `window` is a power-of-two granularity, and the two range checks that
 * follow decide whether the bump fits:
 *
 *      if (state->cursor >= state->window)   fits = (new_cursor < state->limit)
 *      else                                  fits = (new_cursor < state->window)
 *
 * A fit stores the new cursor, returns the old one (a guest address), and charges `cursor[0]`
 * against `cursor[1]`. Anything else returns 0 and changes nothing - which is the only failure
 * signal the pipeline has, and mesh_stream_append treats it as "drop this vertex".
 *
 * Verified block by block: the emitted C has `ir_cond_cs` on `cursor - window` first and then on
 * `new_cursor - limit` / `new_cursor - window`, and both success paths end in the same four
 * stores. */
static u32 mesh_stream_reserve(GuestCtx* c, u32 state, u32 cursor_pair, u32 bytes, u32 align) {
    const u32 limit = ld32(c, state + 0x4u);
    const u32 cursor = ld32(c, state + 0x8u);
    const u32 window = ld32(c, state + 0xcu);
    const u32 start = (cursor + align - 1u) & ~(window - 1u);
    const u32 end = start + bytes;
    const int fits = (cursor >= window) ? (end < limit) : (end < window);
    if (!fits) {
        return 0;
    }
    st32(c, state + 0x8u, end);
    st32(c, cursor_pair + 0x4u, ld32(c, cursor_pair + 0x4u) - ld32(c, cursor_pair));
    return start;
}

/* FUN_812f2d28 - 13 blocks, 0x812f2d28..0x812f2da8, 18 call sites' worth of appends.
 *
 *      u32 slot = mesh_stream_reserve(obj->reservoir, obj->cursor, words * 4, 1);
 *      if (slot) memcpy(slot, data, words * 4);
 *
 * `stream` selects *which* stream the payload belongs to; the destination comes from the shared
 * reservoir, so all three streams of a mesh interleave in one bump region. 6 vertices x 3 streams
 * is the 18 appends both quad builders make, and (2 + 4 + 2) words is the 24-byte stride. */
static void mesh_stream_append(GuestCtx* c, u32 obj, u32 stream, u32 data, u32 words) {
    const u32 slot = mesh_stream_reserve(c, ld32(c, obj + 0x4u), obj + 0x8u, words * 4u, 1u);
    (void)stream;                    /* the selector the guest tests before copying */
    if (slot == 0) {
        return;                      /* out of room: the vertex is silently dropped */
    }
    copy(c, slot, data, words * 4u);
}

/* ==========================================================================================
 * 2. Submitting what has been appended
 * ==========================================================================================
 */

/* FUN_812f2a50 - 54 blocks, 0x812f2a50..0x812f2d1e, 718 bytes. Bind and draw one mesh.
 *
 * The import sequence, in the order the function makes it (the `hle_call_import` sites, from
 * 0x812f2a50 upwards):
 *
 *      sceGxmSetVertexProgram(program[0])
 *      sceGxmProgramParameterGetResourceIndex / _sceGxmProgramFindParameterBySemantic  (N times)
 *      sceGxmReserveVertexDefaultUniformBuffer + memcpy of the vertex uniforms
 *      sceGxmSetFragmentProgram(program[1])
 *      sceGxmReserveFragmentDefaultUniformBuffer + memcpy of the fragment uniforms
 *      sceGxmSetVertexStream(index, data, stride)      - once per attribute stream
 *      sceGxmDraw(primitive, index_type, index_data, index_count)
 *
 * It is the only member of the family that talks to GXM; everything above it only fills a buffer.
 * The semantic lookups are how the source offset of each stream (0 and 8 in the 24-byte vertex) is
 * found at run time rather than hard-coded - which is why re-deriving the layout has to agree with
 * the *program* as well as with this function.
 *
 * Not reconstructed line by line: the uniform plumbing is 54 blocks of parameter lookups whose
 * detail adds nothing to the vertex question, and a wrong reconstruction would be worse than the
 * exact call list above. */
static void mesh_submit(GuestCtx* c, u32 obj) { (void)c; (void)obj; }

/* FUN_812f2dac - 2 blocks, 0x812f2dac..0x812f2dc0, 20 bytes. "Submit what is buffered, and clear."
 *
 *      mesh_submit(obj, NULL);
 *      *(u16*)(obj + 0x2a) = 0;
 *      *(u32*)(obj + 0x30) = 0;
 *      *(u16*)(obj + 0x28) = 0;
 *
 * The three stores make the object reusable: the counters and the target go with the submission,
 * so the next append begins a fresh mesh. FUN_8103da80 calls this immediately after its fullscreen
 * quad - the "draw one quad and hand it over" idiom. */
static void mesh_flush(GuestCtx* c, u32 obj) {
    mesh_submit(c, obj);
    st16(c, obj + 0x2au, 0);
    st32(c, obj + 0x30u, 0);
    st16(c, obj + 0x28u, 0);
}

/* ==========================================================================================
 * 3. The quad builders
 * ==========================================================================================
 */

/* Emit the three appends of one vertex: stream 2's constant pair, stream 1's 4-word payload from
 * the caller, and stream 0's (u, v). The guest keeps both pairs in its own frame and passes their
 * addresses (that is the `scratch`/`const_pair` pair of addresses here): the uv pair is rewritten
 * for every vertex, the {0.0f, 1.0f} pair is built once per call in the entry block. */
static void emit_vertex(GuestCtx* c, u32 obj, u32 payload4, u32 const_pair, u32 scratch,
                        float u, float v) {
    u32 bits;
    memcpy(&bits, &u, sizeof bits);
    st32(c, scratch + 0x0u, bits);
    memcpy(&bits, &v, sizeof bits);
    st32(c, scratch + 0x4u, bits);
    mesh_stream_append(c, obj, 2u, const_pair, 2u);   /* {0.0f, 1.0f}, built in the entry block */
    mesh_stream_append(c, obj, 1u, payload4, 4u);     /* x, y, z, w - the caller's words */
    mesh_stream_append(c, obj, 0u, scratch, 2u);      /* uv */
}

/* FUN_81022496 - 19 blocks, 0x81022496..0x810225f0, 346 bytes, 18 appends. One quad (two
 * triangles) from an origin and a *delta*:
 *
 *      emit_quad(obj, payload4, u0, v0, du, dv)
 *
 * The six vertices, in emission order, each one the `emit_vertex` above:
 *
 *      (u0,      v0)        0x810224da
 *      (u0 + du, v0)        0x8102250a    <- s19 = s19 + s17, i.e. du + u0
 *      (u0 + du, v0 + dv)   0x8102253e    <- s18 = s18 + s16, i.e. dv + v0
 *      (u0,      v0)        0x81022572
 *      (u0 + du, v0 + dv)   0x810225a2
 *      (u0,      v0 + dv)   0x810225d2
 *
 * the standard two-triangle quad (0,1,2 / 0,2,3) in texture space.
 *
 * **This corrects an earlier reading of this function**, which took the arguments as
 * (u0, v0, u0+du, v0+dv) and therefore saw "a step where a position belongs" in the two sums
 * above. They are deltas: `s19 = du`, `s18 = dv`, and `s19 + s17` is `du + u0`. The quad is
 * correct, so the ANOM-026 collinearity is not a rounding artefact of these two adds.
 *
 * Register map, from the entry block (s0..s3 are the guest's float arguments):
 *      s17 = s0 = u0     s16 = s1 = v0     s19 = s2 = du     s18 = s3 = dv
 * and the one caller, 0x8103dfa4, passes (-1.0f, -1.0f, 2.0f, 2.0f) - a quad covering clip space.
 *
 * The payload is built in this function's own *saved-register area*: the prologue pushes
 * s16..s21, and each append stores the pair it wants to send into [sp+0]/[sp+4] and passes that
 * address as `data`. Two consequences worth knowing before debugging a mesh:
 *   - the values are right only because the store happens immediately before the append, so a
 *     reordering of the two streams changes the pairing without changing either value's set;
 *   - the second argument (`payload4`) is appended verbatim as stream 1's four words - it is the
 *     vertex's 4-float payload, not a colour, in every caller emitted here. */
static void emit_quad(GuestCtx* c, u32 obj, u32 payload4, u32 const_pair, u32 scratch,
                      float u0, float v0, float du, float dv) {
    emit_vertex(c, obj, payload4, const_pair, scratch, u0, v0);
    emit_vertex(c, obj, payload4, const_pair, scratch, u0 + du, v0);
    emit_vertex(c, obj, payload4, const_pair, scratch, u0 + du, v0 + dv);
    emit_vertex(c, obj, payload4, const_pair, scratch, u0, v0);
    emit_vertex(c, obj, payload4, const_pair, scratch, u0 + du, v0 + dv);
    emit_vertex(c, obj, payload4, const_pair, scratch, u0, v0 + dv);
}

/* FUN_810225f0 - 48 blocks, 0x810225f0..0x810228d2. The same quad, with its size taken from the
 * texture it is about to sample: the atlas-cell emitter.
 *
 * Block 0x81022618 turns the texture's dimensions into four floats (this is the block's own
 * operation order, from the IR):
 *
 *      s16 = (float) sceGxmTextureGetWidth (tex)        0x81022606
 *      s17 = (float) sceGxmTextureGetHeight(tex)        0x81022612
 *      s0  = s16 - 10.0f;  s0 = s0 - 512.0f;  s16 = s0 / s16      -> u0
 *      s1  = 10.0f;        s1 = s1 - s17;     s17 = s1 / s17      -> v0
 *      s18 = 256.0f / width                                      -> du  (256 texels across)
 *      s19 = 16.0f  / height                                     -> dv  (16 texels down)
 *
 * and the six appends then use `2.0f` (s20) to double each step (0x810227b0 / 0x810227ec):
 *
 *      (u0, v0)  (u0 + 2du, v0)  (u0 + 2du, v0 + 2dv)  (u0, v0)  (u0 + 2du, v0 + 2dv)  (u0, v0 + 2dv)
 *
 * u advances by multiples of **du** and v by multiples of **dv**; the two are not interchangeable,
 * and a builder that swapped them would put every vertex on the diagonal.
 *
 * The property that matters for ANOM-026: **a vertex's uv pair is two independent sums of constants
 * and the two texture dimensions.** There is no expression here from which `v = 1.4425 - u` can
 * follow. If the live run's pairs satisfy it, either the inputs (s16..s19) or the write order
 * differ; this function cannot produce it on its own. */
static void emit_atlas_cell_quad(GuestCtx* c, u32 obj, u32 texture, u32 payload4, u32 const_pair,
                                 u32 scratch, u32 (*get_width)(GuestCtx*, u32),
                                 u32 (*get_height)(GuestCtx*, u32)) {
    const float width = (float)get_width(c, texture);
    const float height = (float)get_height(c, texture);
    const float u0 = ((width - 10.0f) - 512.0f) / width;
    const float v0 = (10.0f - height) / height;
    const float du = 256.0f / width;
    const float dv = 16.0f / height;
    emit_quad(c, obj, payload4, const_pair, scratch, u0, v0, 2.0f * du, 2.0f * dv);
}

/* FUN_81022db0 - 92 blocks, 0x81022db0..0x8102337a, four loops, 57 static appends. The loop-driven
 * version of the same thing: it starts identically (FUN_810362a0 at 0x81022db0, then
 * sceGxmTextureGetWidth and `s16 = 16.0f / width` at 0x81022dc6 as the *u* step), and then emits
 * quads inside nested loops - back edges 0x810230ca -> 0x81022f94, 0x81023346 -> 0x81023212,
 * 0x81023360 -> 0x81022f2e, 0x81023374 -> 0x81022ed6 - with one mesh_flush at 0x81023352.
 *
 * This is the shape a grid *has* to have: a per-cell loop around the appends, the cell's (u, v)
 * advanced by the texture-derived step each turn. Its static append count is therefore not a vertex
 * count - the vertex count is 6 x the trip count, which static reading cannot give. That is the one
 * number this file does not supply; see section 5. */
static void emit_atlas_grid(GuestCtx* c, u32 obj, u32 texture);

/* ==========================================================================================
 * 4. The caller: what a boot screen's draw method does with all this
 * ==========================================================================================
 */

/* FUN_8103da80 - 150 blocks, 74 direct callees: a screen's draw method, reached through
 * SYN_812ef3c4 (a one-block synthetic, i.e. a vtable slot). It draws everything the screen needs -
 * text, the logo, the background pass - and it is the only caller of emit_quad.
 *
 * The fullscreen background quad, at 0x8103dfa4, read straight out of the emitted C:
 *
 *      s0 = -1.0f; s1 = s0;                 // 0xbf800000 into s0 and s1
 *      s2 =  2.0f; s3 = s2;                 // 0x40000000 into s2 and s3
 *      obj     = sp + 0x1e4;                // the screen's mesh object
 *      payload = 0x816af3b4;                // four floats in the data segment
 *      emit_quad(obj, payload, -1.0f, -1.0f, 2.0f, 2.0f);
 *      mesh_flush(obj);
 *
 * One quad, clip space, drawn immediately: that is the *composite* pass ANOM-026 talks about, and
 * the reason a broken uv on it blanks the whole screen. It is not the grid - the grid is
 * emit_atlas_grid, reached from elsewhere in this method (0x8103dc7c reaches the atlas-cell quad,
 * 0x8103e302 reaches the grid through SYN_8103e2da).
 *
 * `0x816af3b4` is also written by the texture-state setup immediately before the quad
 * (0x8103df84, which stores 1.0f at +0x0..+0xc), so it is the caller's "white, opaque" vertex
 * payload. */
static void boot_canvas_draw(GuestCtx* c, u32 obj, u32 const_pair, u32 scratch) {
    emit_quad(c, obj, 0x816af3b4u, const_pair, scratch, -1.0f, -1.0f, 2.0f, 2.0f);
    mesh_flush(c, obj);
}

/* ==========================================================================================
 * 5. ANOM-026: the 288-vertex BootFlowCanvas mesh, and why its uv pairs are collinear
 * ==========================================================================================
 *
 * What is measured (title-background-fonts/RESULT.md, not re-measured here): the composite draw
 * reads a 6,912-byte vertex buffer, 288 vertices x 24 bytes, and
 *
 *   - the *set* of 33 u values and the set of 33 v values are identical between the live run and
 *     the emulator, and the u column's per-vertex assignment is the same;
 *   - the v column's assignment differs: in the live run all 288 vertices satisfy
 *     v = 0.9425 - (u - 0.5) (residual 0.0), in the emulator only 48 of 288 do;
 *   - `pos` is `(2u-1, 1-2v, 0, flag)` in both runs, so it inherits the same mispairing - which is
 *     why the buffer looks wrong twice and every triangle has zero area.
 *
 * 288 = 48 quads x 6, and only two members of the family emit exactly six vertices per call (both
 * with 18 appends): emit_quad and emit_atlas_cell_quad. Of those only the atlas-cell one derives
 * its step from the texture (256 texels across, 16 down) and is called from a loop, so it is the
 * one a grid background is built with. What static reading cannot give is the loop's trip count,
 * i.e. that it is 48 - see the check below.
 *
 * **Why the code alone does not explain the relation.** In every builder the six v values of a
 * quad are `v0` or `v0 + k*dv`, and the six u values are `u0` or `u0 + k*du`, computed from
 * different sources (u from the width and a 256-texel step, v from the height and a 16-texel
 * step). A relation `v = C - u` over all 288 vertices therefore cannot come out of these functions
 * unless u and v are related at their *inputs* - and the measured fact that the two value sets are
 * identical while the pairing differs says the values themselves are right.
 *
 * The two mechanisms the code does allow, in the order worth checking:
 *
 *   1. **The append payload is the builder's own saved-register area.** Both quad builders push
 *      s16..s21 and pass [sp+0]/[sp+4] (or [sp+8]/[sp+0xc]) as `data`, storing the pair
 *      immediately before each append. Every value in the buffer is then right by construction and
 *      only the *order* of the stores decides who is paired with whom - exactly the measured
 *      signature (same sets, different pairs). A stream whose u and v are written from slots one
 *      word apart pairs a vertex's u with its neighbour's v; if the v sequence is the mirror of the
 *      u sequence, *any* consistent shift still lies on one line, which is what "residual 0.0 for
 *      288/288" means.
 *   2. **The reservoir's cursor arithmetic.** mesh_stream_reserve is the only thing that decides
 *      where an append lands, and its two range checks are asymmetric (one branch compares against
 *      `window`, the other against `limit`). A guest that runs out of room drops vertices through
 *      the 0 return and the draw then uses whatever the buffer held. The measured buffer had all
 *      288 vertices, so this is *not* what happened in that run - but it is the first failure mode
 *      to rule out in any future mesh bug.
 *
 * The check that decides between them - and closes ANOM-026 - needs a run, not more reading: log
 * `(u0, v0, du, dv)` and the reservoir cursor at the emitter's entry, plus the (u, v) pair at each
 * stream-0 append, in the live run and in the emulator, and diff the two lists. If the tuples match
 * and the pairs do not, it is mechanism 1 and the fix is in the append order; if the tuples differ,
 * the diverging input is the answer.
 *
 * One further fact worth recording, because it bounds the search: these functions are not reached
 * in the first 20M blocks (`data/callgraph/edges.csv` has no dynamic edge into the family), so a
 * 20M-block `run` says nothing about this bug - the mesh is built around the title screen, and the
 * check above needs a run that reaches it.
 */

#endif /* W2048_OVERLAY_READINGS */

/* ===============================================================================================
 * `ANOM-026`: the mesh append, and the one instrument that can answer it
 * ===============================================================================================
 *
 * The task asks for `FUN_81022db0` (the
 * 288-vertex grid builder) to be rewritten so its vertices span a 2D grid. That is not what this file
 * does, and the reason is the anomaly itself: the emulator draws the same page from the *same guest
 * code* and gets a grid, so a live run that does not is diverging from the guest, and a hand-written
 * grid would hide the divergence and could never be parity-checked (it changes what the guest
 * computes on purpose).
 *
 * What the guest computes is right, and this is checkable from the emission: `FUN_810225f0` (the atlas
 * cell emitter) computes, from the texture's width and height (constants decoded from the IR:
 * `0x41a00000` = 20.0f, `0x44000000` = 512.0f, `0x43800000` = 256.0f, `0x41800000` = 16.0f)
 *
 *      s0 = (width - 20) - 512      u0 = s0 / width
 *      s1 = 20 - height             v0 = s1 / height
 *      du = 256 / width             dv = 16 / height
 *
 * which are two independent sums - no expression in the family can produce `v = C - u`. So the
 * divergence is in how the pairs get *paired* on the way into the vertex stream, which is what
 * `FUN_812f2d28` (this overlay) is: the single chokepoint every vertex passes through, with the uv
 * pair at `[payload]` and `[payload+4]`.
 *
 * `W2048_TRACE_ANOM026=1` prints the first 4000 appends with the four float slots in use - stream, index, word count and the uv pair.
 * The overlay itself is the emission's own statements (script-extracted, movw/movt merged
 * arithmetically), so with the trace off it is block-for-block the mechanical function.
 */
static int anom026_trace(void) {
    static int enabled = -1;
    if (enabled < 0) {
        const char* value = getenv("W2048_TRACE_ANOM026");
        enabled = (value != NULL && value[0] != '\0' && value[0] != '0') ? 1 : 0;
    }
    return enabled;
}

static int anom026_steps_trace(void) {
    static int enabled = -1;
    if (enabled < 0) {
        const char* value = getenv("W2048_TRACE_ANOM026_STEPS");
        enabled = (value != NULL && value[0] != '\0' && value[0] != '0') ? 1 : 0;
    }
    return enabled;
}

u64 overlay_fn_812f2d28(GuestCtx* c, u64 entry_loc) {
    if (entry_loc != OVERLAY_ENTRY(0x812f2d28u, 1) || !OV_LIVE(0x812f2d28u)) {
        ov_delegate(0x812f2d28u);
        return guest_fn_gen_812f2d28(c, entry_loc);
    }
    ov_enter(0x812f2d28u);
    /* `W2048_TRACE_ANOM026=1`: every append, with the pair it is about to copy. `r0` is the stream
     * aggregate, `r1` the stream index, `r2` the payload address and `r3` its length in words. For the
     * vertex streams the payload is the uv pair (`+0`, `+4`) and then the position words, which is
     * exactly the pairing ANOM-026 is about: the value *sets* are the same in the emulator and in a
     * live run, but the live run's pairs satisfy `v = 1.4425 - u`, so the question is which append put
     * which u next to which v. */
    if (anom026_trace()) {
        static unsigned printed;
        if (printed < 4000) {
            ++printed;
            const u32 payload = c->r[2];
            const u32 words = c->r[3];
            float f[4];
            for (u32 i = 0; i < 4u; ++i) {
                const u32 bits = ir_read32_impl(c, payload + 4u * i);
                memcpy(&f[i], &bits, sizeof f[i]);
            }
            /* `r14` (the guest LR) names the emitter that made the append, and it is the column that
             * answered ANOM-026: 0x810224xx..0x810233xx is the family read in the first half of this
             * file, 0x81038cxx/0x81038fxx/0x81039xxx the full-screen quad, and `0x8103b04b..0x8103b125`
             * `FUN_810387b4`'s 32-iteration ring - which is where all 288 collinear appends came from,
             * not the atlas emitters. Printing the *caller* is deliberate: task 31's first attempt
             * printed s16..s19 alone and they were constant across all 288 appends, which a per-cell
             * step cannot be - they belonged to an outer frame (rule 17). */
            fprintf(stderr, "[MESH] n=%u lr=%08x stream=%u words=%u f=%.6f,%.6f,%.6f,%.6f\n",
                    printed, c->r[14], c->r[0], words, (double)f[0], (double)f[1], (double)f[2],
                    (double)f[3]);
        }
    }
    /* `W2048_TRACE_ANOM026_STEPS=1`: the four float slots the atlas-cell emitter works in. Kept
     * separate from the append trace because at this chokepoint they are usually an *outer* frame's
     * (task 31 measured them constant across all 288 collinear appends), and a reader has to be able
     * to tell which of the two questions a line answers. */
    if (anom026_steps_trace()) {
        static unsigned printed_steps;
        if (printed_steps < 4000) {
            ++printed_steps;
            float s16, s17, s18, s19;
            const u32 v16 = (u32)ir_get_vector(c, 16), v17 = (u32)ir_get_vector(c, 17);
            const u32 v18 = (u32)ir_get_vector(c, 18), v19 = (u32)ir_get_vector(c, 19);
            memcpy(&s16, &v16, sizeof s16);
            memcpy(&s17, &v17, sizeof s17);
            memcpy(&s18, &v18, sizeof s18);
            memcpy(&s19, &v19, sizeof s19);
            fprintf(stderr, "[MESH-STEPS] n=%u lr=%08x s16=%.6f s17=%.6f s18=%.6f s19=%.6f\n",
                    printed_steps, c->r[14], (double)s16, (double)s17, (double)s18, (double)s19);
        }
    }
    {
    if (ir_chain_full(c)) { return 0x00000001812f2d28ull; }
    ov_block(c, 70);
    u32 v1 = ir_sub32(c->r[13], 0x20u, 0x1u);
    ir_write32_impl(c, v1, c->r[4]);
    u32 v4 = (v1 + 0x4u + 0x0u);
    ir_write32_impl(c, v4, c->r[5]);
    u32 v7 = (v4 + 0x4u + 0x0u);
    ir_write32_impl(c, v7, c->r[6]);
    u32 v10 = (v7 + 0x4u + 0x0u);
    ir_write32_impl(c, v10, c->r[7]);
    u32 v13 = (v10 + 0x4u + 0x0u);
    ir_write32_impl(c, v13, c->r[8]);
    u32 v16 = (v13 + 0x4u + 0x0u);
    ir_write32_impl(c, v16, c->r[9]);
    u32 v19 = (v16 + 0x4u + 0x0u);
    ir_write32_impl(c, v19, c->r[10]);
    u32 v22 = (v19 + 0x4u + 0x0u);
    ir_write32_impl(c, v22, c->r[14]);
    c->r[13] = v1;
    u32 v28 = (c->r[3] + 0x0u + 0x0u);
    c->r[7] = v28;
    u32 v32 = c->r[0];
    u32 v33 = (v32 + 0x0u + 0x0u);
    c->r[4] = v33;
    u32 v35 = nzcv_add32(v32, 0x0u, 0x0u);
    c->cpsr = (c->cpsr & ~0xF0000000u) | (v35 & 0xF0000000u);
    c->r[0] = ir_read32_impl(c, (c->r[4] + 0x4u + 0x0u));
    u32 v43 = ir_lsl32(c->r[7], 0x2u, ((c->cpsr >> 29) & 1));
    c->r[8] = v43;
    c->r[9] = (c->r[4] + 0x8u + 0x0u);
    u32 v52 = (c->r[2] + 0x0u + 0x0u);
    c->r[6] = v52;
    u32 v56 = c->r[1];
    u32 v57 = (v56 + 0x0u + 0x0u);
    c->r[5] = v57;
    u32 v59 = nzcv_add32(v56, 0x0u, 0x0u);
    c->cpsr = (c->cpsr & ~0xF0000000u) | (v59 & 0xF0000000u);
    c->r[1] = c->r[9];
    c->r[2] = c->r[8];
    c->r[3] = 0x1u;
    u32 v66 = nz_of32(0x1u);
    c->cpsr = (c->cpsr & ~0xC0000000u) | (v66 & 0xC0000000u);
    c->r[14] = 0x812f2d49u;
    {
        const u64 next = guest_fn_812f29ee(c, 0x00000001812f29eeull);
        if (next == 0 && !c->yielded && c->r[15] == 0x812f2d48u && c->t == 1u) { goto ms_1812f2d48; }
        return next;
    }
    }

ms_1812f2d48:   /* 0x812f2d48/t FUN_812f2d28 */
    {
    if (ir_chain_full(c)) { return 0x00000001812f2d48ull; }
    ov_block(c, 4);
    u32 v0 = c->r[0];
    u32 v1 = ir_sub32(v0, 0x0u, 0x1u);
    u32 v2 = nzcv_sub32(v0, 0x0u, 0x1u);
    c->cpsr = (c->cpsr & ~0xF0000000u) | (v2 & 0xF0000000u);
    if (ir_cond_eq(c->cpsr)) { goto ms_1812f2d8e; } else { goto ms_1812f2d4c; }
    }

ms_1812f2d4c:   /* 0x812f2d4c/t FUN_812f2d28 */
    {
    if (ir_chain_full(c)) { return 0x00000001812f2d4cull; }
    ov_block(c, 9);
    u32 v0 = c->r[6];
    u32 v1 = (v0 + 0x0u + 0x0u);
    c->r[1] = v1;
    u32 v3 = nzcv_add32(v0, 0x0u, 0x0u);
    c->cpsr = (c->cpsr & ~0xF0000000u) | (v3 & 0xF0000000u);
    c->r[2] = c->r[8];
    c->r[14] = 0x812f2d55u;
    if (ir_chain_full(c)) { return 0x00000000813f38d0ull; }
    hle_call_import(c, 0x813f38d0u);   /* SceLibc::memcpy */
    if (!c->yielded && c->r[15] == 0x812f2d54u && c->t == 1u) { goto ms_1812f2d54; }
    return 0;
    }

ms_1812f2d54:   /* 0x812f2d54/t FUN_812f2d28 */
    {
    if (ir_chain_full(c)) { return 0x00000001812f2d54ull; }
    ov_block(c, 7);
    c->r[6] = ir_read32_impl(c, (c->r[4] + 0x30u + 0x0u));
    c->check_bit = (u8)((c->r[6] == 0) & 1);
    if (c->check_bit) { goto ms_1812f2d66; } else { goto ms_1812f2d58; }
    }

ms_1812f2d58:   /* 0x812f2d58/t FUN_812f2d28 */
    {
    if (ir_chain_full(c)) { return 0x00000001812f2d58ull; }
    ov_block(c, 6);
    c->r[0] = 0x0u;
    u32 v1 = nz_of32(0x0u);
    c->cpsr = (c->cpsr & ~0xC0000000u) | (v1 & 0xC0000000u);
    c->check_bit = (u8)((c->r[5] == 0) & 1);
    if (c->check_bit) { goto ms_1812f2d5c; } else { goto ms_1812f2d5e; }
    }

ms_1812f2d5c:   /* 0x812f2d5c/t FUN_812f2d28 */
    {
    if (ir_chain_full(c)) { return 0x00000001812f2d5cull; }
    ov_block(c, 41);
    c->r[0] = 0x1u;
    u32 v3 = c->r[0];
    u32 v4 = c->r[6];
    u32 v5 = (v4 + v3 + 0x0u);
    c->r[0] = v5;
    u32 v7 = nzcv_add32(v4, v3, 0x0u);
    c->cpsr = (c->cpsr & ~0xF0000000u) | (v7 & 0xF0000000u);
    ir_write32_impl(c, (c->r[4] + 0x30u + 0x0u), c->r[0]);
    u32 v13 = c->r[13];
    c->r[4] = ir_read32_impl(c, v13);
    u32 v17 = (v13 + 0x4u + 0x0u);
    c->r[5] = ir_read32_impl(c, v17);
    u32 v20 = (v17 + 0x4u + 0x0u);
    c->r[6] = ir_read32_impl(c, v20);
    u32 v23 = (v20 + 0x4u + 0x0u);
    c->r[7] = ir_read32_impl(c, v23);
    u32 v26 = (v23 + 0x4u + 0x0u);
    c->r[8] = ir_read32_impl(c, v26);
    u32 v29 = (v26 + 0x4u + 0x0u);
    c->r[9] = ir_read32_impl(c, v29);
    u32 v32 = (v29 + 0x4u + 0x0u);
    c->r[10] = ir_read32_impl(c, v32);
    u32 v35 = (v32 + 0x4u + 0x0u);
    c->r[13] = (v13 + 0x20u + 0x0u);
    c->r[15] = (ir_read32_impl(c, v35) & 0xfffffffeu);
    return 0;
    }

ms_1812f2d5e:   /* 0x812f2d5e/t FUN_812f2d28 */
    {
    if (ir_chain_full(c)) { return 0x00000001812f2d5eull; }
    ov_block(c, 38);
    u32 v0 = c->r[0];
    u32 v1 = c->r[6];
    u32 v2 = (v1 + v0 + 0x0u);
    c->r[0] = v2;
    u32 v4 = nzcv_add32(v1, v0, 0x0u);
    c->cpsr = (c->cpsr & ~0xF0000000u) | (v4 & 0xF0000000u);
    ir_write32_impl(c, (c->r[4] + 0x30u + 0x0u), c->r[0]);
    u32 v10 = c->r[13];
    c->r[4] = ir_read32_impl(c, v10);
    u32 v14 = (v10 + 0x4u + 0x0u);
    c->r[5] = ir_read32_impl(c, v14);
    u32 v17 = (v14 + 0x4u + 0x0u);
    c->r[6] = ir_read32_impl(c, v17);
    u32 v20 = (v17 + 0x4u + 0x0u);
    c->r[7] = ir_read32_impl(c, v20);
    u32 v23 = (v20 + 0x4u + 0x0u);
    c->r[8] = ir_read32_impl(c, v23);
    u32 v26 = (v23 + 0x4u + 0x0u);
    c->r[9] = ir_read32_impl(c, v26);
    u32 v29 = (v26 + 0x4u + 0x0u);
    c->r[10] = ir_read32_impl(c, v29);
    u32 v32 = (v29 + 0x4u + 0x0u);
    c->r[13] = (v10 + 0x20u + 0x0u);
    c->r[15] = (ir_read32_impl(c, v32) & 0xfffffffeu);
    return 0;
    }

ms_1812f2d66:   /* 0x812f2d66/t FUN_812f2d28 */
    {
    if (ir_chain_full(c)) { return 0x00000001812f2d66ull; }
    ov_block(c, 26);
    c->r[0] = 0x1u;
    u32 v1 = nz_of32(0x1u);
    c->cpsr = (c->cpsr & ~0xC0000000u) | (v1 & 0xC0000000u);
    c->r[1] = (u32)(s32)(s16)(((u32)(ir_read16_impl(c, (c->r[4] + 0x28u + 0x0u)))));
    u32 v8 = c->r[5];
    u32 v9 = (u8)(v8);
    u32 v10 = ((c->cpsr >> 29) & 1);
    u32 v11 = c->r[0];
    u32 v12 = ir_lsl32(v11, v9, v10);
    u32 v13 = ir_lsl32_carry(v11, v9, v10);
    c->r[0] = v12;
    u32 v15 = nz_of32((ir_lsl32(v11, v9, v10)));
    c->cpsr = (c->cpsr & ~0xE0000000u) | (v15 & 0xC0000000u) | ((v13 & 1) << 29);
    u32 v17 = ((c->cpsr >> 29) & 1);
    u32 v18 = c->r[1];
    u32 v19 = ir_lsl32(v18, 0x0u, v17);
    u32 v20 = ir_lsl32_carry(v18, 0x0u, v17);
    u32 v21 = c->r[0];
    u32 v22 = (v21 & v19);
    c->r[2] = v22;
    u32 v24 = nz_of32(((v21 & v19)));
    c->cpsr = (c->cpsr & ~0xE0000000u) | (v24 & 0xC0000000u) | ((v20 & 1) << 29);
    if (ir_cond_ne(c->cpsr)) { goto ms_1812f2d58; } else { goto ms_1812f2d74; }
    }

ms_1812f2d74:   /* 0x812f2d74/t FUN_812f2d28 */
    {
    if (ir_chain_full(c)) { return 0x00000001812f2d74ull; }
    ov_block(c, 46);
    u32 v0 = c->r[0];
    u32 v1 = c->r[1];
    u32 v2 = (v1 | v0);
    c->r[0] = v2;
    u32 v4 = nz_of32(((v1 | v0)));
    c->cpsr = (c->cpsr & ~0xC0000000u) | (v4 & 0xC0000000u);
    c->r[2] = (u32)(s32)(s16)(((u32)(ir_read16_impl(c, (c->r[4] + 0x2au + 0x0u)))));
    u32 v11 = ((c->cpsr >> 29) & 1);
    u32 v12 = c->r[8];
    u32 v13 = ir_lsl32(v12, 0x0u, v11);
    u32 v16 = (c->r[2] + v13 + 0x0u);
    c->r[1] = v16;
    ir_write16_impl(c, (c->r[4] + 0x28u + 0x0u), (u16)((u32)((u16)(c->r[0]))));
    u32 v25 = c->r[5];
    u32 v26 = c->r[4];
    u32 v27 = (v26 + v25 + 0x0u);
    c->r[0] = v27;
    u32 v29 = nzcv_add32(v26, v25, 0x0u);
    c->cpsr = (c->cpsr & ~0xF0000000u) | (v29 & 0xF0000000u);
    ir_write8_impl(c, (c->r[0] + 0x34u + 0x0u), (u8)((u32)((u8)(c->r[2]))));
    ir_write8_impl(c, (c->r[0] + 0x3cu + 0x0u), (u8)((u32)((u8)(c->r[7]))));
    ir_write16_impl(c, (c->r[4] + 0x2au + 0x0u), (u16)((u32)((u16)(c->r[1]))));
    goto ms_1812f2d58;
    }

ms_1812f2d8e:   /* 0x812f2d8e/t FUN_812f2d28 */
    {
    if (ir_chain_full(c)) { return 0x00000001812f2d8eull; }
    ov_block(c, 10);
    c->r[1] = 0x1u;
    u32 v3 = c->r[4];
    u32 v4 = (v3 + 0x0u + 0x0u);
    c->r[0] = v4;
    u32 v6 = nzcv_add32(v3, 0x0u, 0x0u);
    c->cpsr = (c->cpsr & ~0xF0000000u) | (v6 & 0xF0000000u);
    c->r[14] = 0x812f2d97u;
    {
        const u64 next = guest_fn_812f2a50(c, 0x00000001812f2a50ull);
        if (next == 0 && !c->yielded && c->r[15] == 0x812f2d96u && c->t == 1u) { goto ms_1812f2d96; }
        return next;
    }
    }

ms_1812f2d96:   /* 0x812f2d96/t FUN_812f2d28 */
    {
    if (ir_chain_full(c)) { return 0x00000001812f2d96ull; }
    ov_block(c, 13);
    c->r[0] = ir_read32_impl(c, (c->r[4] + 0x4u + 0x0u));
    c->r[1] = c->r[9];
    c->r[2] = c->r[8];
    c->r[3] = 0x1u;
    u32 v9 = nz_of32(0x1u);
    c->cpsr = (c->cpsr & ~0xC0000000u) | (v9 & 0xC0000000u);
    c->r[14] = 0x812f2da3u;
    {
        const u64 next = guest_fn_812f29ee(c, 0x00000001812f29eeull);
        if (next == 0 && !c->yielded && c->r[15] == 0x812f2da2u && c->t == 1u) { goto ms_1812f2da2; }
        return next;
    }
    }

ms_1812f2da2:   /* 0x812f2da2/t FUN_812f2d28 */
    {
    if (ir_chain_full(c)) { return 0x00000001812f2da2ull; }
    ov_block(c, 4);
    u32 v0 = c->r[0];
    u32 v1 = ir_sub32(v0, 0x0u, 0x1u);
    u32 v2 = nzcv_sub32(v0, 0x0u, 0x1u);
    c->cpsr = (c->cpsr & ~0xF0000000u) | (v2 & 0xF0000000u);
    if (ir_cond_eq(c->cpsr)) { goto ms_1812f2d8e; } else { goto ms_1812f2da6; }
    }

ms_1812f2da6:   /* 0x812f2da6/t FUN_812f2d28 */
    {
    if (ir_chain_full(c)) { return 0x00000001812f2da6ull; }
    c->blocks_run += 1;
    goto ms_1812f2d4c;
    }


    return 0;
}

u64 guest_fn_812f2d28(GuestCtx* c, u64 entry_loc) {
    if (OV_LIVE(0x812f2d28u)) {
        return overlay_fn_812f2d28(c, entry_loc);
    }
    ov_delegate(0x812f2d28u);
    return guest_fn_gen_812f2d28(c, entry_loc);
}
