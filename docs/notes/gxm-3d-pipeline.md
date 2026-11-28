# The GXM 3D pipeline: what the runtime has to carry

The renderer port is Vita3K's, so the question this note answers is narrow and checkable: **does the
runtime's GXM layer hand the renderer everything a 3D scene needs, in the shape the renderer reads
it?** It was audited on 2026-10-24 (`callgraph-45`) against the vendored Vita3K sources, before the
game reaches ship or track geometry.

Three things were wrong or missing and are now fixed; everything else already matched. The complete
table is in the private notes; this note keeps
the durable facts.

## 1. Vertex streams and attributes - matched

- 16 streams (`SCE_GXM_MAX_VERTEX_STREAMS`), each with `stride` and `indexSource`; an attribute is
  `{streamIndex, offset, format, componentCount}` and the draw binds every stream the vertex program
  uses, by index.
- The stream size a draw snapshots is
  `max over attributes of (offset + passed + attribute_size)` where
  `passed = max_index * stride`, or `(instance_count - 1) * stride` for an instanced stream
  (`indexSource >= 2`), and `attribute_size = format_size * componentCount`. That is the same
  expression, term for term, as Vita3K's `bind_vertex_streams`, and `max_index` is the maximum of the
  index buffer in both (0 with no indices).
- The 11 attribute formats and their sizes are identical to `gxm::attribute_format_size`:
  U8/S8/U8N/S8N 1, U16/S16/U16N/S16N/F16 2, F32/UNTYPED 4. The Vulkan side is Vita3K's
  `translate_attribute_format`, which also widens an unsupported 3-component format to 4 and packs a
  `regformat` matrix attribute into an array of `vec4`.

## 2. Depth and stencil - matched, and the state ids verified

`SceGxmDepthStencilSurface` is 20 bytes and the runtime packs it bit for bit as the reference does:
word 0 = `unk1 | force_load | force_store | (stride/32 - 1) << 3 | type/format << 12`,
`depth_data`, `stencil_data`, `background_depth = 1.0f`, and `stencil | mask | unk2` in the last
word. `sceGxmDepthStencilSurfaceInit` now also refuses a zero or non-64-multiple stride with
`SCE_GXM_ERROR_INVALID_VALUE`, as the reference does, instead of clamping it to one tile.

`sceGxmBeginScene` hands both surfaces to the renderer (record kind 3), which copies them and picks
the render pass by the depth format. The depth *state* reaches the pipeline as `GXMState` commands
whose ids and payloads were checked field by field against `renderer::GXMState` and the
`cmd_set_state_*` handlers:

| state | id | emitted | note |
|---|---|---|---|
| RegionClip | 0 | yes | begin scene + `sceGxmSetRegionClip` |
| Program | 1 | yes | vertex and fragment |
| Viewport | 2 | yes | |
| DepthBias | 3 | **no** | this game imports no `sceGxmSetFrontDepthBias` |
| DepthFunc | 4 | yes | front and back |
| DepthWriteEnable | 5 | yes | front and back |
| PolygonMode | 6 | yes | front and back |
| PointLineWidth | 7 | **no** | not imported by this game |
| StencilFunc | 8 | **no** | not imported (`sceGxmSetFrontStencilFunc`) |
| Texture | 9 | yes | 16 vertex + 16 fragment units |
| StencilRef | 10 | **no** | not imported |
| VertexStream | 11 | yes | one per stream the draw uses |
| TwoSided | 12 | **no** | not imported (`sceGxmSetTwoSided`) |
| CullMode | 13 | yes | |
| UniformBuffer | 14 | yes | default + explicit, vertex and fragment |
| FragmentProgramEnable | 15 | yes | front |
| VisibilityBuffer | 16 | yes | see below |
| VisibilityIndex | 17 | yes | index, enable, increment |

The five that are not emitted are the five the eboot does not import (checked against
`data/imports-eboot.csv`), so they are gaps only if a future code path calls them.

## 3. Uniform blocks - one real defect, fixed

`sceGxmSetUniformDataF(buffer, parameter, componentOffset, componentCount, source)` must write the
**parameter's** layout, not a flat run:

- the component size comes from the parameter's type (F32 4, F16/U16/S16 2, U8/S8 1), and a
  *scalar* parameter is padded to four bytes;
- an **array** parameter pads every element to an 8-byte boundary (4 for integer types), so
  `float3 arr[4]` is four 16-byte elements holding 12 useful bytes each;
- the values are floats and are *converted*: half for F16, the integer types for U8/S8/U16/S16.

The runtime wrote one contiguous run of four-byte components. That is right for the shapes the
frontend uses (`float4[4]`, `float2[36]`, single vectors - measured: `W2048_TRACE_UNIFORMS=1` over
400M blocks sees only `type=0`, so no conversion), and wrong for an array of 3-component or half
vectors, where consecutive elements would be written into each other. The new implementation walks
element by element, with the reference's alignment rule and its conversions (clamping out-of-range
integers instead of the reference's undefined `static_cast`).

One deliberate difference from Vita3K: it applies the element padding after every chunk of at most
four components, which desynchronises for a matrix array whose element needs padding (a
`float3x3 arr[N]`). Here the padding is applied once per element - GUARDRAILS 9, the emulator is a
reference and not ground truth.

## 4. The visibility buffer - the second real defect, fixed

The game calls `sceGxmSetVisibilityBuffer` and the visibility-test state setters. On hardware the
buffer holds one mask per GPU core and the hardware writes it as the test runs; before anything has
been tested it reads **every sample visible (0xFF)**. The runtime only forwarded the state and left
the guest's bytes alone (zeros), i.e. "nothing visible" - a conditional draw would skip geometry.
It now fills `SCE_GXM_GPU_CORE_COUNT * stride` bytes with 0xFF when the buffer is set (which is what
the reference does when its renderer is not mapping the buffer), and validates the 0x400 alignment
and a non-zero stride.

Corrected 2026-11-21 (ANOM-090, task-87): the fill at every set raced the live renderer, which runs the
queries and writes the counts into the same guest memory (the sun lens flare flickered). The reference
does one or the other: with memory mapping on it hands the buffer to the renderer, otherwise it fills
0xFF. The runtime now does the same split through `gxm_live_visibility_results()`: no fill when the live
port maps memory, the 0xFF fill in every other mode. Two contract bugs had hidden the race: the test
enable was stored as `(u8)mode` (`SCE_GXM_VISIBILITY_TEST_ENABLED` is 0x4000, so every enable read 0
and no query ran), and the test op was inverted (`OP_INCREMENT` is 0). The alignment is 16 (ANOM-078).

## 4a. The draw-program contract, and the table behind it

Three rules decide which shader a draw runs, and the ship preview got all three wrong at once
(ANOM-046):

- **A context with no vertex or fragment program refuses the draw** with
  `SCE_GXM_ERROR_NULL_PROGRAM` (SDK `gxm/context.h`; the reference returns before touching the
  renderer). The runtime does the same and counts it: `gxm draws : N refused (no program)` in the run
  summary. An answered-but-refused draw is what "a part with no shader" looks like, so this counter
  is the first number to read when geometry is missing.
- **A NULL set clears** the plain program (`sceGxmSetVertexProgram(ctx, NULL)`). The SDK allows the
  NULL set only so programs can be destroyed, and warns that a draw with a NULL program errors. The
  reference instead keeps the previous program; both are defensible, and the picture is identical
  once every material has a shader, so the runtime follows the SDK.
- **A precomputed state stands in for a cleared plain program** (`sceGxmSetPrecomputed*State`
  overrides the program and the texture/uniform state for future draws). The frontend's ship pass
  only ever *clears* precomputed state, so this is inert there, but it is the contract.
- **The renderer only draws from memory the guest declared as GPU-visible.** Every vertex stream
  and index buffer is resolved through `VKState::mapped_memories`, which is built from
  `sceGxmMapMemory` and the two USSE maps; a miss logs `Buffer at address ... is not mapped` and the
  draw is dropped. So "why is this geometry missing/garbage" is answered by *the address*: the guest
  declares four ranges (0x92000000+96 MB, 0x98000000+111 MB and two USSE maps past their end), and
  this runtime adds the zones it invented - heap, printf scratch, TLS, GXM objects - through
  `gxm_declare_runtime_zones` from the first `sceGxmBeginScene` (D61). `W2048_TRACE_GXM=1` prints
  every declaration and every `sceGxmSetVertexStream`, and the run summary counts draws whose index
  buffer lies outside every declared range, with the guest caller. Two tables, two declarations:
  `gxm_live_reserve` (memory.c) declares the same zones to the renderer's page validation.
- **An index buffer is a pointer, and address 0 is not "empty".** `indexData` is a guest address the
  renderer resolves through its own mappings, so a zero one makes the index upload read the start of
  the region as geometry. `sceGxmDraw`/`...Instanced` refuse it with the SDK's
  `SCE_GXM_ERROR_INVALID_POINTER` and skip a zero count, both counted in the run summary
  (`gxm draws : N refused (no index buffer), N skipped (0 indices)`), and the ported `draw()`
  returns early on the same condition (D60, `src/renderer/patches/vita3k-null-index-buffer.patch`). The
  error *value* matters: `gxm.h`'s older `GXM_ERROR_*` family is `0x805F00xx`, which `gxm/error.h`
  does not declare - the new refusals use the SDK's `0x805B00xx` (ANOM-048).

**The table behind the ids.** `sceGxmShaderPatcherRegisterProgram` hands the game an id and the game
keeps it - one per material shader, for the life of the process, 203 of them by the frontend's ship
screen. A fixed 128-entry table answered `OUT_OF_MEMORY` for the last 75, the engine stored *that
error code* as the material's shader handle, the create that followed asked for id 0, and eleven of
the twenty-four parts were drawn with no program. The table now grows (`programs_reserve`, doubling
from `GXM_INITIAL_PROGRAMS`), and the only refusal left is the host allocator's. This is GUARDRAILS
62 (the semaphore table) in a third table; size an id allocator the way the kernel does and publish
its occupancy.

**The instruments this left behind** (all `W2048_TRACE_*`, all cheap):

| switch | question |
|---|---|
| `W2048_TRACE_GXM_PROGRAMS=1` | every registration with its id and caller, every create with its raw attribute/stream words, and **the caller of every create failure** |
| `W2048_TRACE_DRAW_STATE=<n>` `_FROM`/`_TO` (guest us) | per draw: resolved programs, `pre_v`/`pre_f`, blend record, textures, and the vertex attribute/stream layout |
| `W2048_TRACE_DRAW_STATE_UNRESOLVED=1` | only the draws that reach the renderer with no program - the count the ship needed |
| `W2048_SKIP_DRAW_INDICES=<n>,...` | "which pass painted this?" by guest content. Prefer this to `W2048_SKIP_DRAW_PROGRAM`, whose key is a host-side program object address that moves between runs |
| `W2048_TRACE_VERTEX_DUMP=<index count>` | one draw's indices, raw vertices, and a **stride sweep** over its own vertices (bounding box per candidate stride) - this is what says whether a buffer is 28-byte or 40-byte records |
| `W2048_TRACE_UBO_FULL=1` | the default uniform block as words and floats, i.e. the matrices |

A mangled mesh is diagnosed in this order: the draw's resolved program (this section), then the
stride sweep (the buffer's own records), then the uniform block (the matrices). The shader itself has
not been the answer yet.

## 4b. Texture getters on a descriptor with no table entry (ANOM-071)

The guest copies and builds `SceGxmTexture` descriptors inline (stack copies by `FUN_812f756c`), so the HLE texture
table has no entry for them. A getter must then decode the guest descriptor, as Vita3K does (it has no table):
`sceGxmTextureGetType` returns `type << 29` (SceGxm.cpp:5031-5035: SWIZZLED 0, CUBE 0x40000000, LINEAR 0x60000000,
TILED 0x80000000, SWIZZLED_ARBITRARY 0xA0000000, LINEAR_STRIDED 0xC0000000, CUBE_ARBITRARY 0xE0000000);
`get_normalize_mode` and `get_gamma_mode` likewise. Only a NULL/out-of-range pointer falls back to LINEAR. The old
constant LINEAR was wrong for every tiled or strided inline descriptor: the frontend/post-process helpers
(`0x810387b4`, `0x8103b632`; private notes) test `type != LINEAR_STRIDED` to decide whether to call
SetMinFilter/SetMipFilter, so the old answer made them call two setters that refuse a strided texture anyway
(`texture_is_linear_strided`, returns UNSUPPORTED). Effect of the correction: two fewer import calls per strided
texture per frame, which shifts the deterministic guest clock (guest vblank 13097 vs 13112 at host frame 12000) and
so every later frame; the race still renders. `W2048_TRACE_TEXTYPE=1`
prints one `[textype] lr= tex= entry= entry_type= desc_type= answer=` line per call.

## 5. What is *not* verified

The frontend's ship preview is the first 3D screen to run - 24 chunks per frame, every one with a
shader, so the contract in 4a is exercised
there. The *track* rendering has not run: no 3D scene with depth-culled, lit geometry over a track
has been drawn yet. What was verified is that the current 2D flow is
byte-identical after the changes (400M fixed-budget summary unchanged, live frame 1100 unchanged at
515 colours in the text band) and that the new semantics are pinned by unit tests that fail when the
old behaviour is restored (`src/runtime/tests/test_libc.c`).

## 6. Re-auditing

```
W2048_TRACE_UNIFORMS=1 ... --blocks 400000000      # the parameter shapes the game writes
W2048_TRACE_GXM=1 ... --blocks 4000000000          # begin/end scene, targets, surfaces
W2048_TRACE_DRAW_STATE=<n> ...                     # per draw: programs, blend, textures
python3 - <<'PY'  # every GXM import vs what the runtime does with it
PY
```

The import classification scan (118 `SceGxm` imports in the eboot: 117 reach a `gxm_*` layer
function, 1 - `sceGxmPrecomputedVertexStateSetAllTextures` - is unanswered and never called) is the
first thing to re-run when a new area of the engine starts running.
